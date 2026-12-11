/** @file
  Blossom navigation menu: the platform's default boot target.

  Text only, drawn with ClearScreen + Print and no cursor addressing, because
  the console is TerminalDxe on top of FrameBufferSerialPortLib. Navigation is
  designed so that one working button is enough:

    volume up / power tap   -> move
    hold power              -> select

  "Keys / GPIO" is the interesting page: it shows the keypad MEM registers,
  the MT6357 power/home bits and the keypad pins, so a button press can be
  followed from the pad to the driver.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Protocol/BlossomKey.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/IoLib.h>
#include <Library/ArmLib.h>
#include <Library/ArmMmuLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include <IndustryStandard/Acpi10.h>
#include <IndustryStandard/Acpi20.h>
#include <Guid/Acpi.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/Bds.h>
#include <Protocol/BlockIo.h>
#include <Protocol/Capsule.h>
#include <Protocol/Cpu.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/Metronome.h>
#include <Protocol/MonotonicCounter.h>
#include <Protocol/RealTimeClock.h>
#include <Protocol/Reset.h>
#include <Protocol/Runtime.h>
#include <Protocol/Timer.h>
#include <Protocol/Variable.h>
#include <Protocol/VariableWrite.h>
#include <Protocol/WatchdogTimer.h>
#include <Protocol/LoadedImage.h>
#include <Pi/PiFirmwareFile.h>
#include <Pi/PiFirmwareVolume.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/SimpleTextIn.h>
#include <Guid/FileInfo.h>
#include <Protocol/SimpleTextOut.h>

//
// The 5x12 glyph table is a plain global in its header, and the same header
// is compiled into FrameBufferSerialPortLib, which this application already
// links. Keep a private copy under a distinct name.
//
#define font5x12  BlossomFont5x12
#include <Resources/font5x12.h>

#define MT6765_GPIO_BASE    0x10005000U
#define MTK_GPIO_DIR        0x000U
#define MTK_GPIO_DIN        0x200U
#define MTK_GPIO_MODE       0x300U
#define MT6765_GPIO_PIN_MAX 179U

//
// MT6765 keypad controller (kp@10010000), same layout as LK's mtk_key.h.
//
#define MT6765_KPD_BASE 0x10010000U
#define KPD_KP_STA      0x0000U
#define KPD_KP_MEM1     0x0004U
#define KPD_KP_DEBOUNCE 0x0018U
#define KPD_KP_SEL      0x0020U
#define KPD_KP_EN       0x0024U

#define MT6765_PWRAP_BASE      0x1000D000U
#define PWRAP_WACS2_CMD        0xC20U
#define PWRAP_WACS2_RDATA      0xC24U
#define PWRAP_WACS2_VLDCLR     0xC28U
#define PWRAP_FSM_IDLE         0x0U
#define PWRAP_FSM_WFVLDCLR     0x6U
#define PWRAP_POLL_LIMIT       200000U
#define MT6357_TOPSTATUS       0x24U
#define MT6357_PWRKEY_BIT      0x0002U

#define PAGE_REFRESH_MS  250U

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *mConIn;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *mConOut;
STATIC BLOSSOM_KEY_PROTOCOL             *mKeyDrv;
STATIC UINTN                            mSelection;
STATIC BOOLEAN                          mMenuNeedsRedraw;

STATIC EFI_EVENT  mTickEvent;
STATIC UINT64     mTickCount;

//
// Keypad rows as they read when the keypad page opened. Bits that are already
// clear then (unused matrix positions, a key held through boot) are ignored so
// the page only lists keys the user actually presses.
//
STATIC UINT16   mKpdBaseline[5];
STATIC BOOLEAN  mKpdBaselineValid;

STATIC EFI_INPUT_KEY  mLastKey;
STATIC BOOLEAN        mHaveLastKey;

STATIC CONST CHAR16  *mItems[] = {
  L"System",
  L"Files",
  L"Touch",
  L"Storage",
  L"Keys / GPIO",
  L"Self Test",
  L"Interrupts",
  L"XNU boot",
  L"Handoff test",
  L"SPI Test",
  L"Reboot"
};

#define ITEM_COUNT  (sizeof (mItems) / sizeof (mItems[0]))

//
// Item indexes, in the same order as mItems[]. This build has no shell, so the
// menu has no exit item: every selection opens a page or reboots the phone.
//
#define ITEM_FILES     1
#define ITEM_TOUCH     2
#define ITEM_STORAGE   3
#define ITEM_KEYS      4
#define ITEM_SELFTEST  5
#define ITEM_XNU       7
#define ITEM_HANDOFF   8
#define ITEM_SPITEST   9
#define ITEM_REBOOT    10

STATIC
UINT32
GpioBit (
  IN UINTN  Pin,
  IN UINTN  Register
  )
{
  return (MmioRead32 (MT6765_GPIO_BASE + Register + (Pin / 32) * 0x10) >> (Pin % 32)) & 1U;
}

STATIC
UINT32
GpioMode (
  IN UINTN  Pin
  )
{
  UINT32  Value;

  Value = MmioRead32 (MT6765_GPIO_BASE + MTK_GPIO_MODE + (Pin / 8) * 0x10);
  return (Value >> ((Pin % 8) * 4)) & 0xFU;
}

STATIC
UINT32
GpioDir (
  IN UINTN  Pin
  )
{
  return GpioBit (Pin, MTK_GPIO_DIR);
}

STATIC
UINT32
GpioIn (
  IN UINTN  Pin
  )
{
  return GpioBit (Pin, MTK_GPIO_DIN);
}

STATIC
UINT16
KpdRead16 (
  IN UINTN  Offset
  )
{
  return MmioRead16 (MT6765_KPD_BASE + Offset);
}

/** Read MT6357 TOPSTATUS through pwrap. *Valid is FALSE on a bus timeout. */
STATIC
UINT16
PmicTopStatus (
  OUT BOOLEAN  *Valid
  )
{
  UINTN   Tries;
  UINT32  Value;

  *Valid = FALSE;

  for (Tries = 0; Tries < PWRAP_POLL_LIMIT; Tries++) {
    if (((MmioRead32 (MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA) >> 16) & 0x7U) == PWRAP_FSM_IDLE) {
      break;
    }
  }

  if (Tries == PWRAP_POLL_LIMIT) {
    return 0;
  }

  MmioWrite32 (MT6765_PWRAP_BASE + PWRAP_WACS2_CMD, (UINT32)(MT6357_TOPSTATUS >> 1) << 16);

  for (Tries = 0; Tries < PWRAP_POLL_LIMIT; Tries++) {
    if (((MmioRead32 (MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA) >> 16) & 0x7U) == PWRAP_FSM_WFVLDCLR) {
      break;
    }
  }

  if (Tries == PWRAP_POLL_LIMIT) {
    return 0;
  }

  Value = MmioRead32 (MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA) & 0xFFFFU;
  MmioWrite32 (MT6765_PWRAP_BASE + PWRAP_WACS2_VLDCLR, 1);

  *Valid = TRUE;
  return (UINT16)Value;
}

/** TRUE when at least one key source exists. */
STATIC
BOOLEAN
HaveInput (
  VOID
  )
{
  return (BOOLEAN)((mKeyDrv != NULL) ||
                   ((mConIn != NULL) && (mConIn->ReadKeyStroke != NULL)));
}

/**
  Wait Ms milliseconds for a key. Returns EFI_TIMEOUT when nothing arrived.
  Ms == 0 waits until a key is pressed.

  The Blossom driver is polled directly, so navigation does not depend on
  ConSplitter having bound it; ConIn is still checked for a USB keyboard or
  the serial console.
**/
STATIC
EFI_STATUS
ReadKey (
  IN  UINTN         Milliseconds,
  OUT EFI_INPUT_KEY *Key
  )
{
  UINTN  Elapsed;

  if (!HaveInput ()) {
    gBS->Stall (Milliseconds * 1000);
    return EFI_NOT_READY;
  }

  Elapsed = 0;
  for (;;) {
    if (mKeyDrv != NULL) {
      //
      // Sample the buttons directly rather than waiting for the driver's own
      // timer, which the console loop can outrun on a slow panel.
      //
      if ((mKeyDrv->Poll != NULL) && (Elapsed != 0)) {
        mKeyDrv->Poll (mKeyDrv);
      }

      if (!EFI_ERROR (mKeyDrv->ReadKey (mKeyDrv, Key))) {
        return EFI_SUCCESS;
      }
    }

    if ((mConIn != NULL) && (mConIn->ReadKeyStroke != NULL) &&
        !EFI_ERROR (mConIn->ReadKeyStroke (mConIn, Key)))
    {
      return EFI_SUCCESS;
    }

    if ((Milliseconds != 0) && (Elapsed >= Milliseconds)) {
      return EFI_TIMEOUT;
    }

    gBS->Stall (20000);
    Elapsed += 20;
  }
}

STATIC
VOID
ClearScreen (
  VOID
  )
{
  mConOut->ClearScreen (mConOut);
  mConOut->SetCursorPosition (mConOut, 0, 0);
}

STATIC
VOID
DrawTitle (
  IN CONST CHAR16  *Page
  )
{
  Print (L"\r\n");
  Print (L"  Blossom UEFI   |  Xiaomi Redmi 9A (MT6765)\r\n");
  Print (L"  ====================================================\r\n");
  if (Page != NULL) {
    Print (L"  %s\r\n", Page);
    Print (L"  ----------------------------------------------------\r\n");
  }

  Print (L"\r\n");
}

STATIC
UINT64
UsableMemoryBytes (
  OUT UINTN  *DescriptorCount
  )
{
  EFI_STATUS             Status;
  UINTN                  Size;
  UINTN                  MapKey;
  UINTN                  DescriptorSize;
  UINT32                 DescriptorVersion;
  EFI_MEMORY_DESCRIPTOR  *Map;
  EFI_MEMORY_DESCRIPTOR  *Entry;
  UINT64                 Total;
  UINTN                  Count;

  Total = 0;
  Count = 0;

  Size = 0;
  Map  = NULL;
  Status = gBS->GetMemoryMap (&Size, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    return 0;
  }

  Size += 8 * DescriptorSize;
  Map   = AllocatePool (Size);
  if (Map == NULL) {
    return 0;
  }

  Status = gBS->GetMemoryMap (&Size, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (!EFI_ERROR (Status)) {
    for (Entry = Map;
         (UINT8 *)Entry < ((UINT8 *)Map + Size);
         Entry = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Entry + DescriptorSize))
    {
      Count++;
      if ((Entry->Type == EfiConventionalMemory) ||
          (Entry->Type == EfiBootServicesCode) ||
          (Entry->Type == EfiBootServicesData) ||
          (Entry->Type == EfiLoaderCode) ||
          (Entry->Type == EfiLoaderData))
      {
        Total += Entry->NumberOfPages * EFI_PAGE_SIZE;
      }
    }
  }

  FreePool (Map);
  *DescriptorCount = Count;
  return Total;
}

STATIC
UINTN
CountHandles (
  IN EFI_GUID  *Protocol
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Count = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, Protocol, NULL, &Count, &Handles))) {
    FreePool (Handles);
  }

  return Count;
}

STATIC
UINT64
PsciVersion (
  VOID
  )
{
  register UINT64  Fn asm("x0") = 0x84000000ULL;

  __asm__ volatile ("smc #0" : "+r"(Fn));
  return Fn;
}

STATIC
UINT64
MeasureCpuHz (
  VOID
  )
{
  UINT64  Start;
  UINT64  End;
  UINT64  Enable = (1ULL << 31);

  __asm__ volatile ("msr PMCNTENSET_EL0, %0" :: "r"(Enable));
  __asm__ volatile ("msr PMCR_EL0, %0" :: "r"(1ULL));
  __asm__ volatile ("isb");

  __asm__ volatile ("mrs %0, PMCCNTR_EL0" : "=r"(Start));
  gBS->Stall (100000);
  __asm__ volatile ("mrs %0, PMCCNTR_EL0" : "=r"(End));

  if (End <= Start) {
    return 0;
  }

  return (End - Start) * 10ULL;
}

STATIC
VOID
DrawSystemPage (
  VOID
  )
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  UINT64                        Frequency;
  UINT64                        Usable;
  UINTN                         Descriptors;

  ClearScreen ();
  DrawTitle (L"System");

  Frequency = GetPerformanceCounterProperties (NULL, NULL);
  Usable    = UsableMemoryBytes (&Descriptors);

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (!EFI_ERROR (Status) && (Gop->Mode != NULL) && (Gop->Mode->Info != NULL)) {
    Print (
      L"  Panel        : %u x %u, stride %u px\r\n",
      (UINT32)Gop->Mode->Info->HorizontalResolution,
      (UINT32)Gop->Mode->Info->VerticalResolution,
      (UINT32)Gop->Mode->Info->PixelsPerScanLine
      );
  } else {
    Print (L"  Panel        : GOP not available\r\n");
  }

  Print (L"  Timer        : %lu Hz system counter\r\n", Frequency);
  {
    UINT64  CpuHz;

    CpuHz = MeasureCpuHz ();
    if (CpuHz != 0) {
      Print (L"  CPU clock    : %lu.%lu GHz measured (PMCCNTR)\r\n", CpuHz / 1000000000ULL, (CpuHz / 10000000ULL) % 100ULL);
    } else {
      Print (L"  CPU clock    : cycle counter disabled by EL3/EL2\r\n");
    }
  }
  Print (L"  Cores started: 1 of 8 (PcdCoreCount 8; MP via ACPI MADT)\r\n");
  Print (L"  CPU speed set by: bootloader (firmware sets none)\r\n");
  {
    UINT64  Ver;

    Ver = PsciVersion ();
    if (Ver == 0xFFFFFFFFFFFFFFFFULL) {
      Print (L"  PSCI         : not supported\r\n");
    } else {
      Print (L"  PSCI         : v%u.%u\r\n", (UINT32)((Ver >> 16) & 0xFFFFU), (UINT32)(Ver & 0xFFFFU));
    }
  }
  Print (L"  Usable RAM   : %lu MiB in %u map entries\r\n", Usable / (1024ULL * 1024ULL), (UINT32)Descriptors);
  Print (L"  Block IO     : %u devices\r\n", (UINT32)CountHandles (&gEfiBlockIoProtocolGuid));
  Print (L"  Images       : %u loaded\r\n", (UINT32)CountHandles (&gEfiLoadedImageProtocolGuid));
  {
    UINTN  Columns;
    UINTN  Rows;

    Columns = 0;
    Rows    = 0;
    if ((mConOut->Mode != NULL) &&
        !EFI_ERROR (mConOut->QueryMode (mConOut, mConOut->Mode->Mode, &Columns, &Rows)))
    {
      Print (L"  Console      : %u x %u cells\r\n", (UINT32)Columns, (UINT32)Rows);
    }
  }

  Print (L"\r\n  Any key returns to the menu.\r\n");
}

STATIC
VOID
DrawStoragePage (
  VOID
  )
{
  EFI_STATUS        Status;
  EFI_HANDLE        *Handles;
  UINTN             Count;
  UINTN             Index;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINT64            Bytes;
  UINT8             *Buffer;
  UINT32            Sig;

  ClearScreen ();
  DrawTitle (L"Storage");

  Count = 0;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    Print (L"  No block devices.\r\n");
    return;
  }

  Print (L"  #    Block size   Last block        Size\r\n");
  Print (L"  ------------------------------------------------\r\n");

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Bytes = (UINT64)(BlockIo->Media->LastBlock + 1) * BlockIo->Media->BlockSize;

    Print (
      L"  %-3u  %-12u %-16lu %lu MB %a\r\n",
      (UINT32)Index,
      (UINT32)BlockIo->Media->BlockSize,
      (UINT64)(BlockIo->Media->LastBlock + 1),
      Bytes / (1024ULL * 1024ULL),
      BlockIo->Media->MediaPresent ? "" : "(no media)"
      );
  }

  Print (L"\r\n  Block IO handles: %u\r\n", (UINT32)Count);

  //
  // Read block 0 of the first device. A working path returns EFI_SUCCESS and
  // leaves the MBR signature 0xAA55 at the end of the block.
  //
  if (Count > 0) {
    Buffer = AllocateZeroPool (512);
    if (Buffer != NULL) {
      Status = gBS->HandleProtocol (Handles[0], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
      if (!EFI_ERROR (Status) && (BlockIo->Media->BlockSize == 512)) {
        Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, 512, Buffer);
        Sig    = (UINT32)Buffer[510] | ((UINT32)Buffer[511] << 8);
        Print (
          L"  LBA0 read: %r  mbr %04x  first %08x\r\n",
          Status,
          Sig,
          *(UINT32 *)Buffer
          );
      } else {
        Print (L"  LBA0 read: skipped\r\n");
      }

      FreePool (Buffer);
    }
  }

  //
  // Controller state, so a failure can be placed: a clock-gated or
  // unconfigured MSDC reads back as 0 or 0xffffffff even with no card.
  //
  Print (
    L"\r\n  MSDC0: CFG %08x  STS %08x  INT %08x\r\n",
    MmioRead32 (0x11230000 + 0x000),
    MmioRead32 (0x11230000 + 0x03c),
    MmioRead32 (0x11230000 + 0x00c)
    );
  Print (L"  MSDC0: TOP_CTRL %08x  SDC_CFG %08x\r\n",
    MmioRead32 (0x11C90000 + 0x000),
    MmioRead32 (0x11230000 + 0x030)
    );
  Print (L"  MSDC0: PS %08x  INTEN %08x\r\n",
    MmioRead32 (0x11230000 + 0x008),
    MmioRead32 (0x11230000 + 0x010)
    );

  FreePool (Handles);
  Print (L"\r\n  Any key returns to the menu.\r\n");
}

STATIC
VOID
DrawKeysPage (
  VOID
  )
{
  //
  // GPIO92/93 are KPROW0/KPCOL0 (the volume-down matrix key) and 41/42 are
  // the other keypad pins.
  //
  STATIC CONST UINTN  WatchPins[] = { 41, 42, 92, 93 };
  UINTN             Mem;
  UINTN             Bit;
  UINTN             Index;
  UINTN             Pin;
  UINT16            Value;
  UINT16            TopStatus;
  BOOLEAN           TopValid;
  BOOLEAN           Any;

  ClearScreen ();
  DrawTitle (L"Keypad  (press each button)");

  Print (
    L"  key driver %a   ConIn %a\r\n",
    (mKeyDrv != NULL) ? "found" : "NOT FOUND",
    ((mConIn != NULL) && (mConIn->ReadKeyStroke != NULL)) ? "present" : "absent"
    );

  if (!mKpdBaselineValid) {
    for (Mem = 0; Mem < 5; Mem++) {
      mKpdBaseline[Mem] = KpdRead16 (KPD_KP_MEM1 + Mem * 4U);
    }

    mKpdBaselineValid = TRUE;
  }

  Print (
    L"  KP_EN %04x  KP_SEL %04x  KP_STA %04x  DEB %04x\r\n",
    (UINT32)KpdRead16 (KPD_KP_EN),
    (UINT32)KpdRead16 (KPD_KP_SEL),
    (UINT32)KpdRead16 (KPD_KP_STA),
    (UINT32)KpdRead16 (KPD_KP_DEBOUNCE)
    );

  Print (L"  MEM ");
  for (Mem = 0; Mem < 5; Mem++) {
    Print (L"%u:%04x ", (UINT32)(Mem + 1), (UINT32)KpdRead16 (KPD_KP_MEM1 + Mem * 4U));
  }

  Print (L"\r\n  matrix pressed hw codes: ");
  Any = FALSE;
  for (Mem = 0; Mem < 5; Mem++) {
    Value = KpdRead16 (KPD_KP_MEM1 + Mem * 4U);
    for (Bit = 0; Bit < ((Mem == 4) ? 8U : 16U); Bit++) {
      //
      // Bits that were already clear when the page opened are unused or held
      // keys, not something the user just pressed.
      //
      if ((mKpdBaseline[Mem] & (UINT16)(1U << Bit)) == 0) {
        continue;
      }

      if ((Value & (UINT16)(1U << Bit)) != 0) {
        continue;
      }

      Print (L"%u ", (UINT32)(Mem * 16U + Bit));
      Any = TRUE;
    }
  }

  if (!Any) {
    Print (L"none");
  }

  Print (L"\r\n");

  TopStatus = PmicTopStatus (&TopValid);
  if (TopValid) {
    Print (
      L"  PMIC TOPSTATUS %04x  power %a  home %a\r\n",
      (UINT32)TopStatus,
      ((TopStatus & MT6357_PWRKEY_BIT) == 0) ? "DOWN" : "up",
      ((TopStatus & 0x0008U) == 0) ? "DOWN" : "up"
      );
  } else {
    Print (L"  PMIC TOPSTATUS unreadable (pwrap not ready)\r\n");
  }

  Print (L"  GPIO ");
  for (Index = 0; Index < sizeof (WatchPins) / sizeof (WatchPins[0]); Index++) {
    Pin = WatchPins[Index];
    Print (
      L"%u:m%u/d%u/i%u ",
      (UINT32)Pin,
      (UINT32)GpioMode (Pin),
      (UINT32)GpioDir (Pin),
      (UINT32)GpioIn (Pin)
      );
  }

  Print (L"\r\n  last key              : ");
  if (mHaveLastKey) {
    Print (L"scan %u char %04x", (UINT32)mLastKey.ScanCode, (UINT32)mLastKey.UnicodeChar);
  } else {
    Print (L"none yet");
  }

  Print (L"\r\n\r\n  Hold power 1 s to go back.\r\n");
}

STATIC
VOID
EFIAPI
TickNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mTickCount++;
}

STATIC
VOID
DrawInterruptsPage (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT64      Frequency;
  UINT64      Start;
  UINT64      Now;
  UINT64      Rate;
  UINT64      First;
  UINTN       Spins;

  ClearScreen ();
  DrawTitle (L"Interrupts");

  Frequency = GetPerformanceCounterProperties (NULL, NULL);
  if (Frequency == 0) {
    Print (L"  This platform reports no system counter; cannot measure ticks.\r\n");
    Print (L"\r\n  Any key returns to the menu.\r\n");
    return;
  }

  if (mTickEvent == NULL) {
    //
    // EVT_TIMER has to be part of the event type: EFI_EVENT.SetTimer rejects
    // any event without it with EFI_INVALID_PARAMETER. This page used to create
    // the event with EVT_NOTIFY_SIGNAL alone, so SetTimer always failed and the
    // page reported that the timer could not be armed.
    //
    Status = gBS->CreateEvent (
                     EVT_TIMER | EVT_NOTIFY_SIGNAL,
                     TPL_CALLBACK,
                     TickNotify,
                     NULL,
                     &mTickEvent
                     );
    if (EFI_ERROR (Status)) {
      Print (L"  Could not create the test timer event: %r\r\n", Status);
      return;
    }
  }

  // 10 ms in 100 ns units.
  Status = gBS->SetTimer (mTickEvent, TimerPeriodic, 100000);
  if (EFI_ERROR (Status)) {
    Print (L"  Could not arm the 10 ms test timer: %r\r\n", Status);
    return;
  }

  mTickCount = 0;

  First = mTickCount;
  Start = GetPerformanceCounter ();

  //
  // Spin on the performance counter while the periodic timer is armed. If the
  // GIC or TimerDxe were not delivering, this count would stay at zero.
  //
  for (Spins = 0; Spins < 200; Spins++) {
    Now = GetPerformanceCounter ();
    if ((Now - Start) >= (Frequency + (Frequency / 4))) {
      break;
    }

    gBS->Stall (10U * 1000U);
  }

  Now  = GetPerformanceCounter ();
  Rate = ((mTickCount - First) * Frequency) / ((Now - Start) + 1);

  // Leave the timer off again: only this measurement needs it running.
  gBS->SetTimer (mTickEvent, TimerCancel, 0);

  Print (L"  10 ms tick callbacks  : %lu total\r\n", mTickCount);
  Print (L"  Callbacks in the last : %lu\r\n", mTickCount - First);
  Print (L"  Measured rate         : %lu per second (expect 100)\r\n", Rate);
  Print (L"  Elapsed               : %lu ms\r\n", ((Now - Start) * 1000ULL) / (Frequency + 1));
  Print (L"  System counter        : %lu Hz\r\n", Frequency);

  if (Rate == 0) {
    Print (L"\r\n  Timer interrupts are NOT being delivered.\r\n");
  } else {
    Print (L"\r\n  Timer interrupts are being delivered.\r\n");
  }

  Print (L"\r\n  Any key returns to the menu.\r\n");
}

//
// Self test page. Every check prints [ok] or [FAIL] plus a detail line so a
// broken platform piece shows up here, on the panel, instead of much later.
//
STATIC UINTN  mSelfTestPass;
STATIC UINTN  mSelfTestFail;

STATIC
VOID
TestResult (
  IN BOOLEAN       Ok,
  IN CONST CHAR16  *Name
  )
{
  if (Ok) {
    mSelfTestPass++;
  } else {
    mSelfTestFail++;
  }

  Print (L"  [%s] %s\r\n", Ok ? L"ok  " : L"FAIL", Name);
}

STATIC UINT64  mSelfTestTicks;

STATIC
VOID
EFIAPI
SelfTestTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mSelfTestTicks++;
}

/** Arm a real periodic timer and count the callbacks the core delivers. */
STATIC
VOID
TestTimerInterrupt (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Event;
  UINT64      Frequency;
  UINT64      Start;
  UINT64      Now;
  UINT64      Rate;

  Event          = NULL;
  mSelfTestTicks = 0;
  Frequency      = GetPerformanceCounterProperties (NULL, NULL);
  Start          = GetPerformanceCounter ();

  if (Frequency == 0) {
    TestResult (FALSE, L"Timer interrupts (10 ms periodic)");
    Print (L"        no system counter reported\r\n");
    return;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  SelfTestTick,
                  NULL,
                  &Event
                  );
  if (!EFI_ERROR (Status)) {
    // 10 ms in 100 ns units.
    Status = gBS->SetTimer (Event, TimerPeriodic, 100000);
  }

  if (!EFI_ERROR (Status)) {
    do {
      gBS->Stall (20000);
      Now = GetPerformanceCounter ();
    } while ((Now - Start) < (Frequency / 5));

    gBS->SetTimer (Event, TimerCancel, 0);
  }

  Now = GetPerformanceCounter ();
  if (Event != NULL) {
    gBS->CloseEvent (Event);
  }

  if (EFI_ERROR (Status)) {
    TestResult (FALSE, L"Timer interrupts (10 ms periodic)");
    Print (L"        could not arm the timer: %r\r\n", Status);
    return;
  }

  Rate = (mSelfTestTicks * Frequency) / ((Now - Start) + 1);
  TestResult ((BOOLEAN)(mSelfTestTicks >= 8), L"Timer interrupts (10 ms periodic)");
  Print (
    L"        %lu callbacks in %lu ms, %lu/s (expect about 100)\r\n",
    mSelfTestTicks,
    ((Now - Start) * 1000ULL) / (Frequency + 1),
    Rate
    );
}

/** gBS->Stall must track the same counter the timers use. */
STATIC
VOID
TestStall (
  VOID
  )
{
  UINT64  Frequency;
  UINT64  Start;
  UINT64  Now;
  UINT64  ElapsedUs;

  Frequency = GetPerformanceCounterProperties (NULL, NULL);
  if (Frequency == 0) {
    TestResult (FALSE, L"Stall (100 ms) timing");
    return;
  }

  Start = GetPerformanceCounter ();
  gBS->Stall (100000);
  Now = GetPerformanceCounter ();

  ElapsedUs = ((Now - Start) * 1000000ULL) / Frequency;
  TestResult ((BOOLEAN)((ElapsedUs >= 70000) && (ElapsedUs <= 150000)), L"Stall (100 ms) timing");
  Print (L"        measured %lu us\r\n", ElapsedUs);
}

/** Allocate, write and read back 8 MiB of pages plus a 64 KiB pool block. */
STATIC
VOID
TestMemory (
  VOID
  )
{
  UINT64  *Pages;
  UINT8   *Pool;
  UINTN                 Index;
  BOOLEAN               Ok;

  Pages = AllocatePages (2048);
  Pool  = AllocatePool (64 * 1024);
  Ok    = (BOOLEAN)((Pages != NULL) && (Pool != NULL));

  if (Pages != NULL) {
    for (Index = 0; Index < (2048 * EFI_PAGE_SIZE / sizeof (UINT64)); Index++) {
      Pages[Index] = 0x0123456789ABCDEFULL ^ Index;
    }

    for (Index = 0; Index < (2048 * EFI_PAGE_SIZE / sizeof (UINT64)); Index++) {
      if (Pages[Index] != (0x0123456789ABCDEFULL ^ Index)) {
        Ok = FALSE;
        break;
      }
    }

    FreePages (Pages, 2048);
  }

  if (Pool != NULL) {
    SetMem (Pool, 64 * 1024, 0xA5);
    for (Index = 0; Index < (64 * 1024); Index++) {
      if (Pool[Index] != 0xA5) {
        Ok = FALSE;
        break;
      }
    }

    FreePool (Pool);
  }

  TestResult (Ok, L"Memory allocation + read back");
  Print (L"        8 MiB pages, 64 KiB pool\r\n");
}

/** The memory map must be sorted, non-overlapping and free of empty entries. */
STATIC
VOID
TestMemoryMap (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_MEMORY_DESCRIPTOR  *Map;
  EFI_MEMORY_DESCRIPTOR  *Entry;
  EFI_MEMORY_DESCRIPTOR  *Previous;
  UINTN                  Size;
  UINTN                  Key;
  UINTN                  DescriptorSize;
  UINT32                 DescriptorVersion;
  UINTN                  Count;
  UINTN                  Tries;
  UINT64                 Usable;
  UINT64                 PreviousEnd;
  BOOLEAN                Ok;

  Map           = NULL;
  Status        = EFI_OUT_OF_RESOURCES;
  Count         = 0;
  Usable        = 0;
  Ok            = TRUE;
  DescriptorSize = 0;

  //
  // Allocating the buffer can itself grow the map, so retry a few times.
  //
  for (Tries = 0; Tries < 4; Tries++) {
    Size   = 0;
    Map    = NULL;
    Status = gBS->GetMemoryMap (&Size, Map, &Key, &DescriptorSize, &DescriptorVersion);
    if (Status != EFI_BUFFER_TOO_SMALL) {
      break;
    }

    Size += 8 * DescriptorSize;
    Map   = AllocatePool (Size);
    if (Map == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
      break;
    }

    Status = gBS->GetMemoryMap (&Size, Map, &Key, &DescriptorSize, &DescriptorVersion);
    if (Status != EFI_BUFFER_TOO_SMALL) {
      break;
    }

    FreePool (Map);
    Map = NULL;
  }

  if (EFI_ERROR (Status) || (Map == NULL)) {
    TestResult (FALSE, L"Memory map");
    Print (L"        GetMemoryMap failed: %r\r\n", Status);
    return;
  }

  if ((DescriptorSize < sizeof (EFI_MEMORY_DESCRIPTOR)) || (DescriptorVersion != 1)) {
    Ok = FALSE;
  }

  Previous = NULL;
  for (Entry = Map;
       (UINT8 *)Entry < ((UINT8 *)Map + Size);
       Entry = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Entry + DescriptorSize))
  {
    Count++;

    if (Entry->NumberOfPages == 0) {
      Print (
        L"        zero-page entry at %lx, type %u\r\n",
        (UINT64)Entry->PhysicalStart,
        (UINT32)Entry->Type
        );
      Ok = FALSE;
    }

    if (Entry->Type > EfiMaxMemoryType) {
      Print (
        L"        invalid type %u at %lx\r\n",
        (UINT32)Entry->Type,
        (UINT64)Entry->PhysicalStart
        );
      Ok = FALSE;
    }

    if (Previous != NULL) {
      PreviousEnd = Previous->PhysicalStart +
                    Previous->NumberOfPages * EFI_PAGE_SIZE;
      if (Entry->PhysicalStart < PreviousEnd) {
        // Out of order or overlapping: either is a broken map.
        Print (
          L"        overlap: [%lx+%lx] then [%lx+%lx]\r\n",
          (UINT64)Previous->PhysicalStart,
          (UINT64)(Previous->NumberOfPages * EFI_PAGE_SIZE),
          (UINT64)Entry->PhysicalStart,
          (UINT64)(Entry->NumberOfPages * EFI_PAGE_SIZE)
          );
        Ok = FALSE;
      }
    }

    if ((Entry->Type == EfiConventionalMemory) ||
        (Entry->Type == EfiBootServicesCode) ||
        (Entry->Type == EfiBootServicesData) ||
        (Entry->Type == EfiLoaderCode) ||
        (Entry->Type == EfiLoaderData))
    {
      Usable += Entry->NumberOfPages * EFI_PAGE_SIZE;
    }

    Previous = Entry;
  }

  Print (
    L"        %u entries, descriptor %u bytes, version %u, %lu MiB usable\r\n",
    (UINT32)Count,
    (UINT32)DescriptorSize,
    (UINT32)DescriptorVersion,
    Usable / (1024ULL * 1024ULL)
    );
  TestResult (Ok, L"Memory map (sorted, no overlap)");

  FreePool (Map);
}

STATIC CONST struct {
  EFI_GUID      *Guid;
  CONST CHAR16  *Name;
} mArchProtocols[] = {
  { &gEfiCpuArchProtocolGuid,               L"Cpu"              },
  { &gEfiBdsArchProtocolGuid,               L"Bds"              },
  { &gEfiTimerArchProtocolGuid,             L"Timer"            },
  { &gEfiRealTimeClockArchProtocolGuid,     L"RealTimeClock"    },
  { &gEfiResetArchProtocolGuid,             L"Reset"            },
  { &gEfiCapsuleArchProtocolGuid,           L"Capsule"          },
  { &gEfiWatchdogTimerArchProtocolGuid,     L"Watchdog"         },
  { &gEfiVariableArchProtocolGuid,          L"Variable"         },
  { &gEfiVariableWriteArchProtocolGuid,     L"VariableWrite"    },
  { &gEfiMonotonicCounterArchProtocolGuid,  L"MonotonicCounter" },
  { &gEfiMetronomeArchProtocolGuid,         L"Metronome"        },
  { &gEfiRuntimeArchProtocolGuid,           L"Runtime"          }
};

/** Every architectural protocol DXE requires must have been produced. */
STATIC
VOID
TestArchProtocols (
  VOID
  )
{
  UINTN    Index;
  VOID     *Instance;
  UINTN    Missing;
  BOOLEAN  Ok;

  Missing = 0;
  Ok      = TRUE;

  for (Index = 0; Index < sizeof (mArchProtocols) / sizeof (mArchProtocols[0]); Index++) {
    Instance = NULL;
    //
    // Variable, VariableWrite, RTC, Reset, Capsule and MonotonicCounter are
    // installed with a NULL interface. A successful LocateProtocol is the
    // presence test; requiring Instance != NULL falsely reports them missing.
    //
    if (EFI_ERROR (gBS->LocateProtocol (mArchProtocols[Index].Guid, NULL, &Instance))) {
      Missing++;
      Ok = FALSE;
    }
  }

  TestResult (Ok, L"Architectural protocols");
  Print (
    L"        %u of %u present\r\n",
    (UINT32)(sizeof (mArchProtocols) / sizeof (mArchProtocols[0]) - Missing),
    (UINT32)(sizeof (mArchProtocols) / sizeof (mArchProtocols[0]))
    );

  if (Missing != 0) {
    Print (L"        missing:");
    for (Index = 0; Index < sizeof (mArchProtocols) / sizeof (mArchProtocols[0]); Index++) {
      Instance = NULL;
      if (EFI_ERROR (gBS->LocateProtocol (mArchProtocols[Index].Guid, NULL, &Instance))) {
        Print (L" %s", mArchProtocols[Index].Name);
      }
    }

    Print (L"\r\n");
  }
}

STATIC
UINT8
AcpiChecksum (
  IN UINT8  *Data,
  IN UINTN  Length
  )
{
  UINT8  Sum;
  UINTN  Index;

  Sum = 0;
  for (Index = 0; Index < Length; Index++) {
    Sum = (UINT8)(Sum + Data[Index]);
  }

  return Sum;
}

/** Validate the RSDP, the XSDT and the checksum of every table it points at. */
STATIC
VOID
TestAcpi (
  VOID
  )
{
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Table;
  UINTN                                         Index;
  UINTN                                         Count;
  UINT64                                        Address;
  BOOLEAN                                       Ok;

  Rsdp = NULL;
  for (Index = 0; Index < gST->NumberOfTableEntries; Index++) {
    if (CompareGuid (&gST->ConfigurationTable[Index].VendorGuid, &gEfiAcpi20TableGuid) ||
        CompareGuid (&gST->ConfigurationTable[Index].VendorGuid, &gEfiAcpiTableGuid))
    {
      Rsdp = (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)
             gST->ConfigurationTable[Index].VendorTable;
      break;
    }
  }

  if (Rsdp == NULL) {
    TestResult (FALSE, L"ACPI tables");
    Print (L"        no ACPI configuration table\r\n");
    return;
  }

  Ok = (BOOLEAN)(Rsdp->Signature == EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE);
  Ok = (BOOLEAN)(Ok && (AcpiChecksum ((UINT8 *)Rsdp, 20) == 0));

  if (!Ok || (Rsdp->XsdtAddress == 0)) {
    TestResult (FALSE, L"ACPI tables");
    Print (L"        RSDP signature or checksum is wrong\r\n");
    return;
  }

  Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
  Ok   = (BOOLEAN)(Xsdt->Signature == EFI_ACPI_2_0_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE);
  Ok   = (BOOLEAN)(Ok &&
                   (Xsdt->Length >= sizeof (EFI_ACPI_DESCRIPTION_HEADER)) &&
                   (Xsdt->Length <= 0x10000) &&
                   (AcpiChecksum ((UINT8 *)Xsdt, Xsdt->Length) == 0));

  if (!Ok) {
    TestResult (FALSE, L"ACPI tables");
    Print (L"        XSDT header or checksum is wrong\r\n");
    return;
  }

  Count = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
  Print (L"        XSDT %u tables:", (UINT32)Count);

  for (Index = 0; Index < Count; Index++) {
    CopyMem (
      &Address,
      (UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER) + Index * sizeof (UINT64),
      sizeof (UINT64)
      );

    if ((Address == 0) || ((Address & 0x3) != 0)) {
      Ok = FALSE;
      continue;
    }

    Table = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Address;
    Print (
      L" %c%c%c%c",
      (CHAR16)(Table->Signature & 0xFF),
      (CHAR16)((Table->Signature >> 8) & 0xFF),
      (CHAR16)((Table->Signature >> 16) & 0xFF),
      (CHAR16)((Table->Signature >> 24) & 0xFF)
      );

    if ((Table->Length < sizeof (EFI_ACPI_DESCRIPTION_HEADER)) ||
        (Table->Length > 0x100000) ||
        (AcpiChecksum ((UINT8 *)Table, Table->Length) != 0))
    {
      Ok = FALSE;
    }
  }

  Print (L"\r\n");
  TestResult (Ok, L"ACPI tables + checksums");
}

/** Read sector 0/1/2 of every block device: proves the eMMC path moves data. */
STATIC
VOID
TestBlockDevices (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count;
  UINTN                  Index;
  UINTN                  Present;
  UINTN                  ReadOk;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINT8                  *Buffer;
  UINT32                 BlockSize;
  BOOLEAN                Mbr;
  BOOLEAN                Gpt;
  BOOLEAN                Ext4;

  Present = 0;
  ReadOk  = 0;
  Count   = 0;
  Buffer  = (UINT8 *)AllocatePages (1);

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    if (Buffer != NULL) {
      FreePages (Buffer, 1);
    }

    TestResult (FALSE, L"Block device reads");
    Print (L"        no block devices\r\n");
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status) || (BlockIo->Media == NULL) || !BlockIo->Media->MediaPresent) {
      continue;
    }

    Present++;
    BlockSize = BlockIo->Media->BlockSize;
    Mbr       = FALSE;
    Gpt       = FALSE;
    Ext4      = FALSE;

    if ((Buffer == NULL) || (BlockSize < 512)) {
      Print (L"        dev %u: unusable block size %u\r\n", (UINT32)Index, BlockSize);
      continue;
    }

    Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, BlockSize, Buffer);
    if (!EFI_ERROR (Status)) {
      Mbr = (BOOLEAN)((Buffer[510] == 0x55) && (Buffer[511] == 0xAA));
      if (BlockIo->Media->LastBlock >= 1) {
        Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 1, BlockSize, Buffer);
        if (!EFI_ERROR (Status)) {
          Gpt = (BOOLEAN)(CompareMem (Buffer, "EFI PART", 8) == 0);
        }
      }

      if (BlockIo->Media->LastBlock >= 2) {
        Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 2, BlockSize, Buffer);
        // ext4 superblock starts at byte 1024, s_magic is at offset 0x38 in it.
        if (!EFI_ERROR (Status)) {
          Ext4 = (BOOLEAN)((Buffer[0x38] == 0x53) && (Buffer[0x39] == 0xEF));
        }
      }
    }

    Print (
      L"        dev %u: %u B blocks, %lu MB",
      (UINT32)Index,
      BlockSize,
      ((UINT64)(BlockIo->Media->LastBlock + 1) * BlockSize) / (1024ULL * 1024ULL)
      );

    if (EFI_ERROR (Status)) {
      Print (L", read failed: %r", Status);
    } else {
      ReadOk++;
      if (Mbr) {
        Print (L", MBR");
      }

      if (Gpt) {
        Print (L", GPT");
      }

      if (Ext4) {
        Print (L", ext4");
      }
    }

    Print (L"\r\n");
  }

  FreePool (Handles);
  if (Buffer != NULL) {
    FreePages (Buffer, 1);
  }

  TestResult ((BOOLEAN)((Present != 0) && (ReadOk == Present)), L"Block device reads");
}

/** Set, read back and delete a variable: exercises the variable services. */
STATIC
VOID
TestVariables (
  VOID
  )
{
  STATIC CONST EFI_GUID  TestGuid = {
    0x9a1f3c22, 0x6b57, 0x4d8e, { 0x81, 0x2a, 0x9f, 0x43, 0x10, 0x7c, 0x5e, 0x66 }
  };
  EFI_STATUS  Status;
  UINT64      Written;
  UINT64      Read;
  UINTN       Size;
  BOOLEAN     Ok;

  Written = 0x424C4F53534F4DULL; // "BLOSSOM"
  Read    = 0;
  Size    = sizeof (Read);
  Ok      = TRUE;

  Status = gRT->SetVariable (
                  L"BlossomSelfTest",
                  (EFI_GUID *)&TestGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_NON_VOLATILE,
                  sizeof (Written),
                  &Written
                  );
  if (EFI_ERROR (Status)) {
    Ok = FALSE;
    Print (L"        SetVariable failed: %r\r\n", Status);
  } else {
    Status = gRT->GetVariable (
                    L"BlossomSelfTest",
                    (EFI_GUID *)&TestGuid,
                    NULL,
                    &Size,
                    &Read
                    );
    if (EFI_ERROR (Status) || (Size != sizeof (Read)) || (Read != Written)) {
      Ok = FALSE;
      Print (L"        GetVariable mismatch: %r\r\n", Status);
    }

    // Remove it again so the store is not left with test data.
    Status = gRT->SetVariable (
                    L"BlossomSelfTest",
                    (EFI_GUID *)&TestGuid,
                    EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_NON_VOLATILE,
                    0,
                    NULL
                    );
    if (EFI_ERROR (Status)) {
      Ok = FALSE;
      Print (L"        delete failed: %r\r\n", Status);
    }
  }

  TestResult (Ok, L"Variable store (set/get/delete)");
}

STATIC
VOID
TestRtc (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_TIME    Time;
  BOOLEAN     Ok;

  ZeroMem (&Time, sizeof (Time));
  Status = gRT->GetTime (&Time, NULL);
  Ok     = (BOOLEAN)(!EFI_ERROR (Status) &&
                     (Time.Month >= 1) && (Time.Month <= 12) &&
                     (Time.Day >= 1) && (Time.Day <= 31) &&
                     (Time.Hour < 24) && (Time.Minute < 60) && (Time.Second < 60));

  TestResult (Ok, L"Real time clock");
  if (EFI_ERROR (Status)) {
    Print (L"        GetTime failed: %r\r\n", Status);
    return;
  }

  Print (
    L"        %04u-%02u-%02u %02u:%02u:%02u%s\r\n",
    (UINT32)Time.Year,
    (UINT32)Time.Month,
    (UINT32)Time.Day,
    (UINT32)Time.Hour,
    (UINT32)Time.Minute,
    (UINT32)Time.Second,
    (Time.Year < 2000) ? L"  (clock not set)" : L""
    );
}

STATIC
VOID
TestGraphics (
  VOID
  )
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  BOOLEAN                       Ok;

  Gop = NULL;
  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (EFI_ERROR (Status) || (Gop == NULL) || (Gop->Mode == NULL) || (Gop->Mode->Info == NULL)) {
    TestResult (FALSE, L"Graphics output");
    Print (L"        no GOP mode information: %r\r\n", Status);
    return;
  }

  Ok = (BOOLEAN)((Gop->Mode->Info->HorizontalResolution > 0) &&
                 (Gop->Mode->Info->VerticalResolution > 0) &&
                 (Gop->Mode->Info->PixelsPerScanLine >= Gop->Mode->Info->HorizontalResolution) &&
                 (Gop->Mode->FrameBufferBase != 0));
  TestResult (Ok, L"Graphics output");
  Print (
    L"        %u x %u, stride %u, %u B frame buffer at %lx\r\n",
    (UINT32)Gop->Mode->Info->HorizontalResolution,
    (UINT32)Gop->Mode->Info->VerticalResolution,
    (UINT32)Gop->Mode->Info->PixelsPerScanLine,
    (UINT32)Gop->Mode->FrameBufferSize,
    (UINT64)Gop->Mode->FrameBufferBase
    );
}

STATIC
VOID
TestWatchdog (
  VOID
  )
{
  EFI_STATUS  Status;

  // Disabling with a zero timeout must succeed; this is also what BDS does.
  Status = gBS->SetWatchdogTimer (0, 0, 0, NULL);
  TestResult (!EFI_ERROR (Status), L"Watchdog timer disable");
  if (EFI_ERROR (Status)) {
    Print (L"        SetWatchdogTimer failed: %r\r\n", Status);
  }
}

STATIC
VOID
DrawSelfTestPage (
  VOID
  )
{
  ClearScreen ();
  DrawTitle (L"Self Test");

  //
  // Re-run everything on every visit: this page is how a change is checked
  // after a rebuild, so it must always show the current state.
  //
  mSelfTestPass = 0;
  mSelfTestFail = 0;

  TestTimerInterrupt ();
  TestStall ();
  TestMemory ();
  TestMemoryMap ();
  TestArchProtocols ();
  TestAcpi ();
  TestBlockDevices ();
  TestVariables ();
  TestRtc ();
  TestGraphics ();
  TestWatchdog ();

  Print (L"\n  ----------------------------------------------------\r\n");
  Print (
    L"  %u passed, %u failed -- %s\r\n",
    (UINT32)mSelfTestPass,
    (UINT32)mSelfTestFail,
    (mSelfTestFail == 0) ? L"all checks passed" : L"see the FAIL lines"
    );
  Print (L"\n  Any key returns to the menu. Open this page again to re-run.\r\n");
}

STATIC
VOID
DrawPage (
  IN UINTN  Index
  )
{
  switch (Index) {
    case 0:
      DrawSystemPage ();
      break;
    case ITEM_TOUCH:
      DrawStoragePage ();  // placeholder, RunTouchPage handles itself
      break;
    case ITEM_STORAGE:
      DrawStoragePage ();
      break;
    case ITEM_KEYS:
      DrawKeysPage ();
      break;
    case ITEM_SELFTEST:
      DrawSelfTestPage ();
      break;
    default:
      DrawInterruptsPage ();
      break;
  }
}

/**
  Show a page until any key arrives. The Keys/GPIO page redraws itself on the
  refresh interval so pin changes show up while the user presses buttons.
**/
STATIC
VOID
RunPage (
  IN UINTN  Index
  )
{
  EFI_STATUS     Status;
  EFI_INPUT_KEY  Key;
  BOOLEAN        Live;

  Live = (Index == ITEM_KEYS);

  for (;;) {
    DrawPage (Index);

    Status = ReadKey (Live ? PAGE_REFRESH_MS : 0, &Key);
    if (!EFI_ERROR (Status)) {
      if (!Live) {
        return;
      }

      mLastKey     = Key;
      mHaveLastKey = TRUE;

      //
      // The keypad page exists to show what the buttons do, so only a select
      // (power hold) leaves it; volume key presses are what it reports.
      //
      if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
        return;
      }
    }
  }
}

//
// Boot services handoff test.
//
// ExitBootServices is one way: everything the console, the timer and the
// allocation helpers provide is destroyed with it, and a kernel loader has to
// survive that before it can jump anywhere. The test fetches the memory map,
// exits through the retry loop a loader needs (pool allocations move the map,
// so the map key from a previous call is stale), and then repaints the panel
// with nothing but a frame buffer pointer and the same 5x12 font the serial
// console uses. If the lines appear, the firmware handoff is sound.
//
STATIC UINT8    *mHandoffFb;
STATIC UINTN    mHandoffWidth;
STATIC UINTN    mHandoffHeight;
STATIC UINTN    mHandoffStride;
STATIC BOOLEAN  mHandoffSwapRedBlue;

#define HANDOFF_COLOR_WHITE  0x00FFFFFFU
#define HANDOFF_COLOR_GREEN  0x0000FF00U
#define HANDOFF_COLOR_GREY   0x00808080U

STATIC
UINT32
HandoffPixel (
  IN UINT32  Rgb
  )
{
  if (mHandoffSwapRedBlue) {
    return ((Rgb & 0x0000FF00U) |
            ((Rgb & 0x00FF0000U) >> 16) |
            ((Rgb & 0x000000FFU) << 16) |
            0xFF000000U);
  }

  return Rgb | 0xFF000000U;
}

STATIC
VOID
HandoffClear (
  VOID
  )
{
  UINT32  *Row;
  UINTN   X;
  UINTN   Y;

  for (Y = 0; Y < mHandoffHeight; Y++) {
    Row = (UINT32 *)(mHandoffFb + Y * mHandoffStride);
    for (X = 0; X < mHandoffWidth; X++) {
      Row[X] = 0xFF000000U;
    }
  }
}

STATIC
VOID
HandoffText (
  IN UINTN         Line,
  IN CONST CHAR8   *Text,
  IN UINT32        Rgb
  )
{
  UINT32  *Row;
  UINT32  Bits;
  UINT32  Pixel;
  UINTN   GlyphX;
  UINTN   RowY;
  UINTN   X;
  UINTN   Y;
  UINT8   Character;

  Pixel = HandoffPixel (Rgb);
  X     = 8;

  for (Y = 0; (Text[Y] != 0) && (X + 6 < mHandoffWidth); Y++) {
    Character = (UINT8)Text[Y];
    if ((Character >= 32) && (Character <= 126)) {
      for (RowY = 0; RowY < 12; RowY++) {
        if ((Line * 16 + 2 + RowY) >= mHandoffHeight) {
          return;
        }

        Bits = font5x12[(Character - 32) * 2 + RowY / 6] >> ((RowY % 6) * 5);
        Row  = (UINT32 *)(mHandoffFb + (Line * 16 + 2 + RowY) * mHandoffStride);
        for (GlyphX = 0; GlyphX < 5; GlyphX++) {
          if ((Bits & (1U << GlyphX)) != 0) {
            Row[X + GlyphX] = Pixel;
          }
        }
      }
    }

    X += 6;
  }
}

/**
  Warn about the one-way exit and let the user back out.

  @retval TRUE   Run the test.
  @retval FALSE  The user cancelled.
**/
STATIC
BOOLEAN
HandoffConfirm (
  VOID
  )
{
  EFI_STATUS     Status;
  EFI_INPUT_KEY  Key;
  UINTN          Index;
  UINTN          Left;

  ClearScreen ();
  DrawTitle (L"Exit boot services");
  Print (L"  ExitBootServices cannot be undone. This page proves the platform\r\n");
  Print (L"  survives it: memory map, exit, then a frame buffer write with no\r\n");
  Print (L"  console protocol left. The phone is left spinning afterwards.\r\n\r\n");
  Print (L"  Release the button to avoid cancelling, then any key cancels.\r\n\r\n");

  //
  // The menu was entered by holding power, so wait for that press to end
  // before a key can count as a cancel.
  //
  for (Index = 0; Index < 50; Index++) {
    if (EFI_ERROR (ReadKey (100, &Key))) {
      break;
    }
  }

  Print (L"  Starting in: ");
  for (Left = 5; Left != 0; Left--) {
    Print (L"%u ", (UINT32)Left);
    Status = ReadKey (1000, &Key);
    if (!EFI_ERROR (Status)) {
      Print (L"\r\n\r\n  Cancelled. Nothing was changed.\r\n");
      gBS->Stall (1500000);
      return FALSE;
    }
  }

  return TRUE;
}

/**
  Exit boot services and report the result on the panel directly.
**/
STATIC
VOID
RunHandoffTest (
  VOID
  )
{
  EFI_STATUS                    Status;
  EFI_LOADED_IMAGE_PROTOCOL     *Loaded;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  *Info;
  EFI_MEMORY_DESCRIPTOR         *Map;
  EFI_MEMORY_DESCRIPTOR         *Entry;
  UINTN                         MapSize;
  UINTN                         MapKey;
  UINTN                         DescriptorSize;
  UINT32                        DescriptorVersion;
  UINTN                         Attempt;
  UINTN                         Count;
  UINT64                        Conventional;
  UINT64                        Loader;
  UINT64                        BootServices;
  UINT64                        Runtime;
  UINT64                        Reserved;
  CHAR8                         Line[80];

  if (!HandoffConfirm ()) {
    return;
  }

  Loaded = NULL;
  Gop    = NULL;
  Status = gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded);
  if (EFI_ERROR (Status) || (Loaded == NULL)) {
    Print (L"  Loaded image protocol: %r\r\n", Status);
    gBS->Stall (3000000);
    return;
  }

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (EFI_ERROR (Status) || (Gop->Mode == NULL) || (Gop->Mode->Info == NULL) ||
      (Gop->Mode->FrameBufferBase == 0))
  {
    Print (L"  Graphics output protocol: %r\r\n", Status);
    gBS->Stall (3000000);
    return;
  }

  Info = Gop->Mode->Info;
  if ((Info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor) &&
      (Info->PixelFormat != PixelRedGreenBlueReserved8BitPerColor))
  {
    Print (L"  Unsupported pixel format %u, nothing was changed.\r\n", (UINT32)Info->PixelFormat);
    gBS->Stall (3000000);
    return;
  }

  //
  // Capture everything the post-exit drawing needs while boot services are
  // still available.
  //
  mHandoffFb          = (UINT8 *)(UINTN)Gop->Mode->FrameBufferBase;
  mHandoffWidth       = Info->HorizontalResolution;
  mHandoffHeight      = Info->VerticalResolution;
  mHandoffStride      = (UINTN)Info->PixelsPerScanLine * 4;
  mHandoffSwapRedBlue = (BOOLEAN)(Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor);

  Print (L"  Frame buffer %ux%u at %lx, exiting...\r\n",
    (UINT32)mHandoffWidth, (UINT32)mHandoffHeight, (UINT64)Gop->Mode->FrameBufferBase);

  gBS->SetWatchdogTimer (0, 0, 0, NULL);
  if (mTickEvent != NULL) {
    gBS->SetTimer (mTickEvent, TimerCancel, 0);
    gBS->CloseEvent (mTickEvent);
    mTickEvent = NULL;
  }

  Map    = NULL;
  MapKey = 0;
  Status = EFI_NOT_READY;

  for (Attempt = 0; Attempt < 8; Attempt++) {
    MapSize = 0;
    Status  = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
    if (Status != EFI_BUFFER_TOO_SMALL) {
      break;
    }

    //
    // The allocation below adds descriptors, so leave headroom; otherwise the
    // map key we have just been given is invalid again by the time we exit.
    //
    MapSize += 8 * DescriptorSize;
    Map      = AllocatePool (MapSize);
    if (Map == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
      break;
    }

    Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescriptorSize, &DescriptorVersion);
    if (EFI_ERROR (Status)) {
      FreePool (Map);
      Map = NULL;
      continue;
    }

    Status = gBS->ExitBootServices (gImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      break;
    }

    FreePool (Map);
    Map = NULL;
  }

  if (EFI_ERROR (Status)) {
    Print (L"\r\n  ExitBootServices failed: %r\r\n", Status);
    Print (L"  Boot services are still alive; nothing was changed.\r\n");
    gBS->Stall (5000000);
    return;
  }

  //
  // No boot services from here on. Only plain memory reads and frame buffer
  // writes are used.
  //
  Conventional = 0;
  Loader       = 0;
  BootServices = 0;
  Runtime      = 0;
  Reserved     = 0;
  Count        = 0;

  for (Entry = Map;
       (UINT8 *)Entry < ((UINT8 *)Map + MapSize);
       Entry = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Entry + DescriptorSize), Count++)
  {
    switch (Entry->Type) {
      case EfiConventionalMemory:
        Conventional += Entry->NumberOfPages * EFI_PAGE_SIZE;
        break;
      case EfiLoaderCode:
      case EfiLoaderData:
        Loader += Entry->NumberOfPages * EFI_PAGE_SIZE;
        break;
      case EfiBootServicesCode:
      case EfiBootServicesData:
        BootServices += Entry->NumberOfPages * EFI_PAGE_SIZE;
        break;
      case EfiRuntimeServicesCode:
      case EfiRuntimeServicesData:
        Runtime += Entry->NumberOfPages * EFI_PAGE_SIZE;
        break;
      default:
        Reserved += Entry->NumberOfPages * EFI_PAGE_SIZE;
        break;
    }
  }

  ArmDisableInterrupts ();
  HandoffClear ();

  HandoffText (0, "ExitBootServices: OK", HANDOFF_COLOR_GREEN);
  AsciiSPrint (
    Line,
    sizeof (Line),
    "memory map: %u descriptors, %u bytes each",
    Count,
    DescriptorSize
    );
  HandoffText (1, Line, HANDOFF_COLOR_WHITE);
  AsciiSPrint (
    Line,
    sizeof (Line),
    "free %u MB   loader %u MB",
    (UINT32)(Conventional >> 20),
    (UINT32)(Loader >> 20)
    );
  HandoffText (2, Line, HANDOFF_COLOR_WHITE);
  AsciiSPrint (
    Line,
    sizeof (Line),
    "boot services %u MB   runtime %u MB",
    (UINT32)(BootServices >> 20),
    (UINT32)(Runtime >> 20)
    );
  HandoffText (3, Line, HANDOFF_COLOR_WHITE);
  AsciiSPrint (
    Line,
    sizeof (Line),
    "reserved / firmware %u MB",
    (UINT32)(Reserved >> 20)
    );
  HandoffText (4, Line, HANDOFF_COLOR_WHITE);

  HandoffText (6, "This text was drawn with no boot services alive.", HANDOFF_COLOR_WHITE);
  HandoffText (7, "Console, timer and allocation protocols are gone.", HANDOFF_COLOR_WHITE);
  HandoffText (8, "The firmware side of the kernel handoff works.", HANDOFF_COLOR_GREEN);
  HandoffText (10, "Hold power to reset.", HANDOFF_COLOR_GREY);

  WriteBackInvalidateDataCacheRange (mHandoffFb, mHandoffStride * mHandoffHeight);
  MemoryFence ();

  //
  // Nothing sane is left to do; stay here so the result can be read off the
  // panel. Runtime ResetSystem would clear it immediately.
  //
  CpuDeadLoop ();
}

//
// File browser. Read only: it lists the FAT volumes the storage stack made and
// walks folders. Volume up/down (or a power tap) move, hold power opens a
// folder or shows the first bytes of a file, and the [ menu ] row leaves.
//
// A UEFI directory keeps its own read position, so every listing rewinds it
// with SetPosition before the first GetInfo call.
//
#define FILES_MAX_ENTRIES  200U
#define FILES_NAME_MAX     96U
#define FILES_MAX_DEPTH    8U
#define FILES_ROWS         14U
#define FILES_PREVIEW_BYTES  128U

typedef struct {
  CHAR16   Name[FILES_NAME_MAX];
  UINT64   Size;
  BOOLEAN  Directory;
} FILE_ENTRY;

STATIC FILE_ENTRY         mFileEntries[FILES_MAX_ENTRIES];
STATIC UINTN              mFileCount;
STATIC UINTN              mFileSelection;
STATIC UINTN              mFileTop;
STATIC EFI_FILE_PROTOCOL  *mFileRoot;
STATIC EFI_FILE_PROTOCOL  *mFileDir[FILES_MAX_DEPTH];
STATIC UINTN              mFileDepth;

STATIC
BOOLEAN
FileNameIs (
  IN CONST CHAR16  *Name,
  IN CONST CHAR16  *Text
  )
{
  UINTN  Index;

  for (Index = 0; ; Index++) {
    if (Name[Index] != Text[Index]) {
      return FALSE;
    }
    if (Text[Index] == 0) {
      return TRUE;
    }
  }
}

STATIC
VOID
FileCopyName (
  IN OUT CHAR16        *Dest,
  IN     CONST CHAR16  *Src
  )
{
  UINTN  Index;

  for (Index = 0; (Index < FILES_NAME_MAX - 1) && (Src[Index] != 0); Index++) {
    Dest[Index] = Src[Index];
  }

  Dest[Index] = 0;
}

STATIC
EFI_FILE_PROTOCOL *
FileCurrentDir (
  VOID
  )
{
  if (mFileDepth == 0) {
    return mFileRoot;
  }

  return mFileDir[mFileDepth - 1];
}

STATIC
VOID
FileCloseAll (
  VOID
  )
{
  while (mFileDepth > 0) {
    mFileDepth--;
    mFileDir[mFileDepth]->Close (mFileDir[mFileDepth]);
    mFileDir[mFileDepth] = NULL;
  }

  if (mFileRoot != NULL) {
    mFileRoot->Close (mFileRoot);
    mFileRoot = NULL;
  }
}

/** Open the first volume that has a FAT file system. */
STATIC
EFI_STATUS
FileSystemOpen (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;

  mFileRoot = NULL;
  Handles   = NULL;
  Status    = gBS->LocateHandleBuffer (
                     ByProtocol,
                     &gEfiSimpleFileSystemProtocolGuid,
                     NULL,
                     &Count,
                     &Handles
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&Fs
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = Fs->OpenVolume (Fs, &mFileRoot);
    if (!EFI_ERROR (Status) && (mFileRoot != NULL)) {
      break;
    }

    mFileRoot = NULL;
  }

  FreePool (Handles);
  return (mFileRoot != NULL) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/** Read the current folder into mFileEntries. */
STATIC EFI_GUID  mFileInfoGuid = EFI_FILE_INFO_ID;

STATIC
EFI_STATUS
FileListCurrent (
  VOID
  )
{
  EFI_STATUS     Status;
  EFI_FILE_INFO  *Info;
  VOID           *Buffer;
  UINTN          BufferSize;
  UINTN          Size;
  UINTN          Index;
  FILE_ENTRY     *Entry;

  mFileCount = 0;

  Status = FileCurrentDir ()->SetPosition (FileCurrentDir (), 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BufferSize = 1024;
  Buffer     = AllocatePool (BufferSize);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  for (;;) {
    Size   = BufferSize;
    Status = FileCurrentDir ()->GetInfo (
                                 FileCurrentDir (),
                                 &mFileInfoGuid,
                                 &Size,
                                 Buffer
                                 );
    if (Status == EFI_BUFFER_TOO_SMALL) {
      FreePool (Buffer);
      BufferSize = Size;
      Buffer     = AllocatePool (BufferSize);
      if (Buffer == NULL) {
        return EFI_OUT_OF_RESOURCES;
      }

      continue;
    }

    if (EFI_ERROR (Status)) {
      break;
    }

    Info = (EFI_FILE_INFO *)Buffer;
    if (Info->FileName[0] == 0) {
      Status = EFI_SUCCESS;
      break;
    }

    if (FileNameIs (Info->FileName, L".")) {
      continue;
    }

    if (mFileCount >= FILES_MAX_ENTRIES) {
      continue;
    }

    Entry            = &mFileEntries[mFileCount++];
    FileCopyName (Entry->Name, Info->FileName);
    Entry->Size      = Info->FileSize;
    Entry->Directory = (BOOLEAN)((Info->Attribute & EFI_FILE_DIRECTORY) != 0);
  }

  FreePool (Buffer);

  for (Index = 0; Index < mFileCount; Index++) {
    if (FileNameIs (mFileEntries[Index].Name, L"..")) {
      return EFI_SUCCESS;
    }
  }

  return EFI_SUCCESS;
}

STATIC
VOID
FileDraw (
  VOID
  )
{
  UINTN       Index;
  UINTN       Rows;
  UINTN       Selectable;
  FILE_ENTRY  *Entry;

  ClearScreen ();
  DrawTitle (L"Files");

  Selectable = mFileCount + 1;
  Print (
    L"  %u entries, folder depth %u\r\n",
    (UINT32)mFileCount,
    (UINT32)mFileDepth
    );
  Print (L"  ----------------------------------------------------\r\n");

  if (mFileSelection < mFileTop) {
    mFileTop = mFileSelection;
  }

  if (mFileSelection >= mFileTop + FILES_ROWS) {
    mFileTop = mFileSelection - FILES_ROWS + 1;
  }

  for (Rows = 0; (Rows < FILES_ROWS) && ((mFileTop + Rows) < Selectable); Rows++) {
    Index = mFileTop + Rows;
    if (Index == mFileCount) {
      Print (L"  %s[ menu ]\r\n", (Index == mFileSelection) ? L">" : L" ");
      continue;
    }

    Entry = &mFileEntries[Index];
    if (Entry->Directory) {
      Print (
        L"  %s %s\\\r\n",
        (Index == mFileSelection) ? L">" : L" ",
        Entry->Name
        );
    } else {
      Print (
        L"  %s %s   %u KiB\r\n",
        (Index == mFileSelection) ? L">" : L" ",
        Entry->Name,
        (UINT32)((Entry->Size + 1023) / 1024)
        );
    }
  }

  Print (L"\r\n");
  Print (L"  Volume +/-  move     Hold power  open / menu\r\n");
}

STATIC
VOID
FilePreview (
  IN EFI_FILE_PROTOCOL  *Dir,
  IN FILE_ENTRY         *Entry
  )
{
  EFI_STATUS     Status;
  EFI_FILE_PROTOCOL *File;
  EFI_INPUT_KEY  Key;
  UINT8          Buffer[FILES_PREVIEW_BYTES];
  UINTN          Size;
  UINTN          Row;
  UINTN          Column;

  Status = Dir->Open (Dir, &File, Entry->Name, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status) || (File == NULL)) {
    ClearScreen ();
    DrawTitle (L"File");
    Print (L"  %s\r\n", Entry->Name);
    Print (L"  cannot open: %r\r\n", Status);
    Print (L"\r\n  Any key returns.\r\n");
    ReadKey (0, &Key);
    return;
  }

  ZeroMem (Buffer, sizeof (Buffer));
  Size   = sizeof (Buffer);
  Status = File->Read (File, &Size, Buffer);
  File->Close (File);

  ClearScreen ();
  DrawTitle (L"File");
  Print (
    L"  %s\r\n  %u bytes, first %u shown\r\n",
    Entry->Name,
    (UINT32)Entry->Size,
    (UINT32)Size
    );
  Print (L"  ----------------------------------------------------\r\n");

  if (EFI_ERROR (Status)) {
    Print (L"  read failed: %r\r\n", Status);
  } else {
    for (Row = 0; (Row * 16) < Size; Row++) {
      Print (L"  %04x ", (UINT32)(Row * 16));
      for (Column = 0; (Column < 16) && (((Row * 16) + Column) < Size); Column++) {
        Print (L"%02x ", Buffer[(Row * 16) + Column]);
      }

      Print (L"\r\n");
    }
  }

  Print (L"\r\n  Any key returns.\r\n");
  ReadKey (0, &Key);
}

/** TRUE when the user leaves the browser. */
STATIC
BOOLEAN
FileOpenSelected (
  VOID
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *Next;
  FILE_ENTRY         *Entry;
  UINTN              Index;

  if (mFileSelection >= mFileCount) {
    return TRUE;
  }

  Entry = &mFileEntries[mFileSelection];

  if (FileNameIs (Entry->Name, L"..")) {
    if (mFileDepth > 0) {
      mFileDepth--;
      mFileDir[mFileDepth]->Close (mFileDir[mFileDepth]);
      mFileDir[mFileDepth] = NULL;
      FileListCurrent ();
    }

    return FALSE;
  }

  if (!Entry->Directory) {
    FilePreview (FileCurrentDir (), Entry);
    FileListCurrent ();
    return FALSE;
  }

  if (mFileDepth >= FILES_MAX_DEPTH) {
    return FALSE;
  }

  Next   = NULL;
  Status = FileCurrentDir ()->Open (
                                FileCurrentDir (),
                                &Next,
                                Entry->Name,
                                EFI_FILE_MODE_READ,
                                0
                                );
  if (EFI_ERROR (Status) || (Next == NULL)) {
    return FALSE;
  }

  mFileDir[mFileDepth++] = Next;
  FileListCurrent ();
  for (Index = 0; Index < mFileCount; Index++) {
    if (FileNameIs (mFileEntries[Index].Name, L"..")) {
      mFileSelection = Index;
      break;
    }
  }

  return FALSE;
}

STATIC
VOID
RunFilesPage (
  VOID
  )
{
  EFI_STATUS     Status;
  EFI_INPUT_KEY  Key;
  UINTN          Selectable;

  ClearScreen ();
  DrawTitle (L"Files");

  Status = FileSystemOpen ();
  if (!EFI_ERROR (Status)) {
    Status = FileListCurrent ();
  }

  if (EFI_ERROR (Status)) {
    Print (L"  no FAT volume found (%r)\r\n", Status);
    Print (L"\r\n  Any key returns to the menu.\r\n");
    ReadKey (0, &Key);
    FileCloseAll ();
    return;
  }

  mFileSelection = 0;
  mFileTop       = 0;

  for (;;) {
    FileDraw ();

    if (EFI_ERROR (ReadKey (0, &Key))) {
      continue;
    }

    Selectable = mFileCount + 1;

    if (Key.ScanCode == SCAN_UP) {
      mFileSelection = (mFileSelection == 0) ? Selectable - 1 : mFileSelection - 1;
      continue;
    }

    if (Key.ScanCode == SCAN_DOWN) {
      mFileSelection = (mFileSelection + 1) % Selectable;
      continue;
    }

    if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
      if (FileOpenSelected ()) {
        break;
      }

      mFileTop = 0;
    }
  }

  FileCloseAll ();
}

//
// Minimal SPI controller probe for the Novatek touch on SPI3 (0x11013000).
// Polling only; untested on device. Reads a small buffer and prints it.
//
#define SPI3_BASE  0x11013000UL
#define SPI_CFG0   0x00
#define SPI_CFG1   0x04
#define SPI_TXDATA 0x10
#define SPI_RXDATA 0x14
#define SPI_CMD    0x18
#define SPI_STAT0  0x1c
#define SPI_CMD_RST  (1U << 2)
#define SPI_CMD_ACT  (1U << 0)

STATIC
VOID
SpiInit (
  VOID
  )
{
  UINTN  Pin;

  // Configure SPI3 pins (GPIO 21-24) to SPI3 function (mode 1).
  for (Pin = 21; Pin <= 24; Pin++) {
    UINT32  ModeReg = MT6765_GPIO_BASE + MTK_GPIO_MODE + (Pin / 8) * 0x10;
    UINT32  Shift   = (Pin % 8) * 4;
    UINT32  Val     = MmioRead32 (ModeReg);
    Val &= ~(0xFU << Shift);
    Val |= (1U << Shift);
    MmioWrite32 (ModeReg, Val);
  }
  gBS->Stall (10);

  // Reset Novatek touch controller via GPIO 87.
  {
    UINTN  RstPin  = 87;
    UINTN  Group   = RstPin / 32;
    UINT32 Bit     = 1U << (RstPin % 32);
    MmioWrite32 (MT6765_GPIO_BASE + MTK_GPIO_DIR + Group * 0x10,
                 MmioRead32 (MT6765_GPIO_BASE + MTK_GPIO_DIR + Group * 0x10) | Bit);
    MmioWrite32 (MT6765_GPIO_BASE + 0x100 + Group * 0x10,
                 MmioRead32 (MT6765_GPIO_BASE + 0x100 + Group * 0x10) & ~Bit);
    gBS->Stall (20000);
    MmioWrite32 (MT6765_GPIO_BASE + 0x100 + Group * 0x10,
                 MmioRead32 (MT6765_GPIO_BASE + 0x100 + Group * 0x10) | Bit);
    gBS->Stall (100000);
  }

  // Power on mainpll (SYSPLL) per mtk_pll_prepare: power register 0x1000C248.
  // 1) set PWR_ON (bit 0), 2) clear ISO (bit 1), 3) enable (bit 0 of CON0),
  // 4) wait, 5) set reset bar (bit 23 of CON0).
  MmioWrite32 (0x1000C248UL, MmioRead32 (0x1000C248UL) | 0x00000001U);
  gBS->Stall (10);
  MmioWrite32 (0x1000C248UL, MmioRead32 (0x1000C248UL) & ~0x00000002U);
  gBS->Stall (10);
  MmioWrite32 (0x1000C23CUL, MmioRead32 (0x1000C23CUL) | 0x00000001U);
  gBS->Stall (100);
  MmioWrite32 (0x1000C23CUL, MmioRead32 (0x1000C23CUL) | 0x00800000U);
  gBS->Stall (50);
  // AP_PLL_CON3 HW mode (MPLL, CCIPLL, MAINPLL).
  MmioWrite32 (0x1000C00CUL, MmioRead32 (0x1000C00CUL) & 0xFFFFFFE1U);
  gBS->Stall (50);
  MmioWrite32 (0x1000C044UL, MmioRead32 (0x1000C044UL) & 0x01041041U);
  gBS->Stall (50);
  MmioWrite32 (0x1000C048UL, MmioRead32 (0x1000C048UL) & 0x01041041U);
  gBS->Stall (50);

  // Set SPI_SEL mux to index 1 (syspll3_d2): bits [24:25] = 01.
  MmioWrite32 (0x10000068UL, (3U << 24));
  gBS->Stall (10);
  MmioWrite32 (0x10000064UL, (1U << 24));
  gBS->Stall (10);
  // Clear topckgen spi_sel gate (bit 31 of CLK_CFG_2).
  MmioWrite32 (0x10000068UL, (1U << 31));
  gBS->Stall (50);
  // Trigger CLK_CFG_UPDATE bit 11 to apply mux change.
  MmioWrite32 (0x10000004UL, (1U << 11));
  gBS->Stall (50);

  // Enable the SPI3 infracfg CG (bit 10). MT6765 infracfg gates use
  // mtk_clk_gate_ops_setclr: enable = write bit to CLR reg (0xA8),
  // status bit (0xAC) == 0 means enabled. Writing SET (0xA4) disables.
  MmioWrite32 (0x100010A8UL, (1U << 10));
  gBS->Stall (100);
  // Fallback: if still disabled (status bit set), try SET register.
  if (MmioRead32 (0x100010ACUL) & (1U << 10)) {
    MmioWrite32 (0x100010A4UL, (1U << 10));
    gBS->Stall (100);
  }
  MmioWrite32 (SPI3_BASE + SPI_CMD, SPI_CMD_RST);
  gBS->Stall (50);
  MmioWrite32 (SPI3_BASE + SPI_CMD, 0);
  gBS->Stall (50);
  // Configure CMD register (MSB first, finish/pause IE); keep these bits.
  MmioWrite32 (SPI3_BASE + SPI_CMD,
               (1U << 16) | (1U << 17) | (1U << 12) | (1U << 13));
  gBS->Stall (50);
  // slow clock: high/low ~ 0x0f each
  MmioWrite32 (SPI3_BASE + SPI_CFG0, 0x0f0f0f0fU);
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + SPI_CFG1, 0x00000002U);
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + 0x24, 0x00000000U);
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + 0x28, 0x001f001fU);
  gBS->Stall (10);
}

STATIC
VOID
SpiTransfer (
  IN  UINT8  *Tx,
  OUT UINT8  *Rx,
  IN  UINTN  Len
  )
{
  UINTN   Index;
  UINTN   Tries;
  UINT32  Word;

  // Assert CS: reset controller, then clear PAUSE_EN (bit 4) => CS asserted.
  MmioWrite32 (SPI3_BASE + SPI_CMD, MmioRead32 (SPI3_BASE + SPI_CMD) | (1U << 2));
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + SPI_CMD, MmioRead32 (SPI3_BASE + SPI_CMD) & ~(1U << 2));
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + SPI_CMD, 0x00033000U);  // PAUSE_EN (bit4) cleared
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + 0x24, 0x00000000U);     // PAD_SEL
  gBS->Stall (10);
  MmioWrite32 (SPI3_BASE + 0x28, 0x001f001fU);     // CFG2 slow clock
  gBS->Stall (10);

  for (Index = 0; Index < Len; Index += 4) {
    Word = 0;
    if (Index + 3 < Len) {
      Word = (UINT32)Tx[Index] |
             ((UINT32)Tx[Index + 1] << 8) |
             ((UINT32)Tx[Index + 2] << 16) |
             ((UINT32)Tx[Index + 3] << 24);
    } else {
      for (Tries = 0; Tries < (Len - Index); Tries++) {
        Word |= (UINT32)Tx[Index + Tries] << (Tries * 8);
      }
    }

    MmioWrite32 (SPI3_BASE + SPI_TXDATA, Word);
  }

  MmioWrite32 (SPI3_BASE + SPI_CFG0, 0x0f0f0f0fU);
  MmioWrite32 (SPI3_BASE + SPI_CFG1,
               (UINT32)((Len - 1) << 16) | 0x00000002U);
  {
    UINT32 _cmd = MmioRead32 (SPI3_BASE + SPI_CMD);
    MmioWrite32 (SPI3_BASE + SPI_CMD, _cmd | SPI_CMD_ACT);
  }

  for (Tries = 0; Tries < 100000; Tries++) {
    if ((MmioRead32 (SPI3_BASE + SPI_CMD) & SPI_CMD_ACT) == 0) {
      break;
    }

    gBS->Stall (10);
  }
  gBS->Stall (1000);

  for (Index = 0; Index < Len; Index += 4) {
    Word = MmioRead32 (SPI3_BASE + SPI_RXDATA);

    if (Index + 3 < Len) {
      Rx[Index]     = (UINT8)(Word & 0xFF);
      Rx[Index + 1] = (UINT8)((Word >> 8) & 0xFF);
      Rx[Index + 2] = (UINT8)((Word >> 16) & 0xFF);
      Rx[Index + 3] = (UINT8)((Word >> 24) & 0xFF);
    } else {
      for (Tries = 0; Tries < (Len - Index); Tries++) {
        Rx[Index + Tries] = (UINT8)((Word >> (Tries * 8)) & 0xFF);
      }
    }
  }

  // Deassert CS: set PAUSE_EN (bit 4).
  MmioWrite32 (SPI3_BASE + SPI_CMD, MmioRead32 (SPI3_BASE + SPI_CMD) | (1U << 4));
  gBS->Stall (100);
}

STATIC
VOID
RunTouchPage (
  VOID
  )
{
  UINT8  Tx[8];
  UINT8  Rx[8];
  UINTN  Index;
  EFI_INPUT_KEY  Key;

  ClearScreen ();
  DrawTitle (L"Touch (SPI3 probe)");

  SpiInit ();

  // Novatek NT36xxx trim-ID sequence: page select then read.
  Tx[0] = 0xFF; Tx[1] = 0x03; Tx[2] = 0xEC;
  SpiTransfer (Tx, Rx, 3);

  Print (L"  SPI3 base 0x%lx\r\n", (UINT64)SPI3_BASE);
  Print (L"  page-sel TX: FF 03 EC  RX: ");
  for (Index = 0; Index < 3; Index++) {
    Print (L"%02x ", Rx[Index]);
  }
  Print (L"  STAT0: %08x", MmioRead32 (SPI3_BASE + 0x1c));

  Tx[0] = 0x4E;
  for (Index = 1; Index < 8; Index++) {
    Tx[Index] = 0x00;
  }
  SpiTransfer (Tx, Rx, 8);

  Print (L"\r\n  read TX: ");
  for (Index = 0; Index < 8; Index++) {
    Print (L"%02x ", Tx[Index]);
  }
  Print (L"\r\n  read RX: ");
  for (Index = 0; Index < 8; Index++) {
    Print (L"%02x ", Rx[Index]);
  }
  Print (L"\r\n  CMD: %08x  STAT0: %08x",
         MmioRead32 (SPI3_BASE + 0x18),
         MmioRead32 (SPI3_BASE + 0x1c));
  {
    UINTN MapSize = 0, MapKey, DescSize;
    UINT32 DescVer;
    EFI_MEMORY_DESCRIPTOR *Map = NULL;
    EFI_STATUS st = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
    MapSize += 2 * DescSize;
    Map = AllocatePool (MapSize);
    st = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
    Print (L"\r\n  GetMemoryMap: %r, size=%d", st, MapSize);
    // Check if SPI3 is in the map
    UINTN count = MapSize / DescSize;
    BOOLEAN found = FALSE;
    for (UINTN i = 0; i < count; i++) {
      EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + i * DescSize);
      if (d->PhysicalStart == SPI3_BASE) {
        found = TRUE;
        Print (L"  SPI3 found: type=%d attr=%lx", d->Type, d->Attribute);
        break;
      }
    }
    if (!found) Print (L"  SPI3 NOT in memory map");
  }
  {
    EFI_STATUS ast = ArmSetMemoryAttributes (SPI3_BASE, 0x1000, ARM_MEMORY_REGION_ATTRIBUTE_DEVICE, 0);
    Print (L"\r\n  ArmSetMemoryAttr SPI3: %r", ast);
    Print (L"\r\n  GPIO21 mode=%d 22 mode=%d 23 mode=%d 24 mode=%d",
           GpioMode (21), GpioMode (22), GpioMode (23), GpioMode (24));
    Print (L"\r\n  PAD_SEL: %08x  CFG2: %08x",
           MmioRead32 (SPI3_BASE + 0x24),
           MmioRead32 (SPI3_BASE + 0x28));
  }
  Print (L"  CFG1: %08x  TX_SRC: %08x  RX_DST: %08x",
         MmioRead32 (SPI3_BASE + 0x04),
         MmioRead32 (SPI3_BASE + 0x08),
         MmioRead32 (SPI3_BASE + 0x0c));
  Print (L"  TX_DATA: %08x  RX_DATA: %08x  STATUS1: %08x",
         MmioRead32 (SPI3_BASE + 0x10),
         MmioRead32 (SPI3_BASE + 0x14),
         MmioRead32 (SPI3_BASE + 0x20));
  MmioWrite32 (SPI3_BASE + 0x00, 0x12345678U);
  gBS->Stall (10);
  Print (L"\r\n  write-test CFG0: %08x",
         MmioRead32 (SPI3_BASE + 0x00));
  Print (L"\r\n  CLKCFG2: %08x  IFRSTAT: %08x  CFG0: %08x",
         MmioRead32 (0x10000060UL),
         MmioRead32 (0x100010ACUL),
         MmioRead32 (SPI3_BASE + 0x00));
  Print (L"\r\n  MAINPLL_CON0: %08x  MAINPLL_PWR: %08x  AP_PLL_CON3: %08x", MmioRead32 (0x1000C23CUL), MmioRead32 (0x1000C248UL), MmioRead32 (0x1000C00CUL));
  Print (L"\r\n  PLLON0: %08x  PLLON1: %08x", MmioRead32 (0x1000C044UL), MmioRead32 (0x1000C048UL));
  Print (L"\r\n  CLKCFG_UPD: %08x  TOPCKGEN_00: %08x  TOPCKGEN_60: %08x", MmioRead32 (0x10000004UL), MmioRead32 (0x10000000UL), MmioRead32 (0x10000060UL));
  Print (L"\r\n  SPI_COMMON_00: %08x  RESET_30: %08x  RESET_34: %08x", MmioRead32 (0x14002000UL), MmioRead32 (0x10001030UL), MmioRead32 (0x10001034UL));

  Print (L"\r\n\r\n  Any key returns to the menu.\r\n");
  ReadKey (0, &Key);
}

STATIC
VOID
RunSpiTestPage (
  VOID
  )
{
  UINT8  Tx[8];
  UINT8  Rx[8];
  UINTN  Index;
  UINTN  T;
  UINT8  First[8];
  BOOLEAN  AllSame;
  BOOLEAN  AnyZero;
  EFI_INPUT_KEY  Key;

  ClearScreen ();
  DrawTitle (L"SPI Test (temporary)");

  SpiInit ();
  gBS->Stall (500000);

  Print (L"  Test 1: repeatability (5 reads of Novatek trim ID)\r\n");

  // Warm-up read (discard): first read after reset is often invalid.
  Tx[0] = 0xFF; Tx[1] = 0x03; Tx[2] = 0xEC;
  SpiTransfer (Tx, Rx, 3);
  gBS->Stall (20000);
  Tx[0] = 0x4E;
  for (Index = 1; Index < 8; Index++) Tx[Index] = 0x00;
  SpiTransfer (Tx, Rx, 8);
  gBS->Stall (100000);

  AllSame = TRUE;
  AnyZero = FALSE;
  for (T = 0; T < 5; T++) {
    Tx[0] = 0xFF; Tx[1] = 0x03; Tx[2] = 0xEC;
    SpiTransfer (Tx, Rx, 3);
    gBS->Stall (20000);

    Tx[0] = 0x4E;
    for (Index = 1; Index < 8; Index++) Tx[Index] = 0x00;
    SpiTransfer (Tx, Rx, 8);

    Print (L"    read %d: ", (int)T + 1);
    for (Index = 0; Index < 8; Index++) Print (L"%02x ", Rx[Index]);
    Print (L"  STAT0=%08x\r\n", MmioRead32 (SPI3_BASE + SPI_STAT0));

    if (T == 0) {
      for (Index = 0; Index < 8; Index++) First[Index] = Rx[Index];
    } else {
      for (Index = 0; Index < 8; Index++) {
        if (Rx[Index] != First[Index]) AllSame = FALSE;
      }
    }
    {
      BOOLEAN  ThisZero = TRUE;
      for (Index = 0; Index < 8; Index++) if (Rx[Index] != 0) ThisZero = FALSE;
      if (ThisZero) AnyZero = TRUE;
    }
  }

  if (AnyZero) {
    Print (L"  Test 1: FAIL (at least one all-zero read)\r\n");
  } else if (!AllSame) {
    Print (L"  Test 1: FAIL (reads differ between transfers)\r\n");
  } else {
    Print (L"  Test 1: PASS (5 identical non-zero reads)\r\n");
  }

  Print (L"\r\n  Test 2: CS held (page-sel + read in one transfer)\r\n");
  {
    UINT8  Cx[11];
    UINT8  Cr[11];
    UINTN  I;
    for (I = 0; I < 11; I++) Cx[I] = 0x00;
    Cx[0] = 0xFF; Cx[1] = 0x03; Cx[2] = 0xEC;
    Cx[3] = 0x4E;
    SpiTransfer (Cx, Cr, 11);
    Print (L"    RX: ");
    for (I = 0; I < 11; I++) Print (L"%02x ", Cr[I]);
    Print (L"\r\n");
    {
      BOOLEAN  Differs = FALSE;
      for (I = 0; I < 8; I++) if (Cr[I + 3] != First[I]) Differs = TRUE;
      if (Differs) Print (L"    CS-hold read differs from normal read (CS toggle matters)\r\n");
      else Print (L"    CS-hold read equals normal read (unexpected)\r\n");
    }
  }

  Print (L"\r\n  Test 3: SPI register readback\r\n");
  MmioWrite32 (SPI3_BASE + SPI_CFG0, 0x12345678U);
  gBS->Stall (10);
  Print (L"    write CFG0=12345678 readback=%08x  %s\r\n",
         MmioRead32 (SPI3_BASE + SPI_CFG0),
         (MmioRead32 (SPI3_BASE + SPI_CFG0) == 0x12345678U) ? L"PASS" : L"FAIL");
  MmioWrite32 (SPI3_BASE + SPI_CFG0, 0x0f0f0f0fU);
  gBS->Stall (10);

  Print (L"\r\n  Test 4: GPIO mode check (SPI3 pins)\r\n");
  Print (L"    GPIO21=%d 22=%d 23=%d 24=%d (expect 1)\r\n",
         GpioMode (21), GpioMode (22), GpioMode (23), GpioMode (24));
  Print (L"    IFRSTAT=%08x (expect 0)\r\n", MmioRead32 (0x100010ACUL));

  Print (L"\r\n  Any key returns to the menu.\r\n");
  ReadKey (0, &Key);
}

STATIC
VOID
DrawMain (
  VOID
  )
{
  UINTN  Index;


  ClearScreen ();
  DrawTitle (NULL);

  for (Index = 0; Index < ITEM_COUNT; Index++) {
    Print (L"  %s %s\r\n", (Index == mSelection) ? L">" : L" ", mItems[Index]);
  }

  Print (L"\r\n");
  Print (L"  ====================================================\r\n");
  Print (L"  Volume +/-  move     Power tap  next     Hold power  select\r\n");
}

//
// Launch the standalone XnuBoot UEFI application that lives in this same
// firmware volume. This keeps a single copy of the XNU parser (in XnuBoot.c)
// and makes it reachable with the volume buttons + power button, since no
// keyboard is available on this device.
//
STATIC EFI_GUID  mXnuBootFileGuid = { 0x7a1b2c3d, 0x4e5f, 0x6071, { 0x82, 0x93, 0xa4, 0xb5, 0xc6, 0xd7, 0xe8, 0xf9 } };

STATIC VOID
LaunchXnuBoot (VOID)
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count, I;
  EFI_FIRMWARE_VOLUME2_PROTOCOL     *Fv;
  VOID                             *Buffer;
  UINTN                            Size;
  UINT32                           Auth;
  EFI_HANDLE                       ImageHandle;
  UINTN                            ExitDataSize;
  CHAR16                           *ExitData;

  Buffer = NULL;
  Size   = 0;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    Print (L"  no firmware volume protocol: %r\r\n", Status);
    return;
  }

  for (I = 0; I < Count; I++) {
    Status = gBS->HandleProtocol (Handles[I], &gEfiFirmwareVolume2ProtocolGuid, (VOID **)&Fv);
    if (EFI_ERROR (Status)) continue;
    Buffer = NULL; Size = 0;
    Status = Fv->ReadSection (Fv, &mXnuBootFileGuid, EFI_SECTION_PE32, 0, &Buffer, &Size, &Auth);
    if (!EFI_ERROR (Status) && Buffer != NULL && Size != 0) break;
    if (Buffer != NULL) FreePool (Buffer);
    Buffer = NULL; Size = 0;
  }
  FreePool (Handles);

  if (Buffer == NULL || Size == 0) {
    Print (L"  XnuBoot.efi not found in any firmware volume.\r\n");
    Print (L"\r\n  Press any button to return to the menu.\r\n");
    {
      EFI_INPUT_KEY  WaitKey;
      ReadKey (0, &WaitKey);
    }
    return;
  }

  Print (L"  Loading XnuBoot.efi (%lu bytes)...\r\n", (UINT64)Size);
  Status = gBS->LoadImage (FALSE, gImageHandle, NULL, Buffer, Size, &ImageHandle);
  FreePool (Buffer);
  if (EFI_ERROR (Status)) {
    Print (L"  LoadImage failed: %r\r\n", Status);
    Print (L"\r\n  Press any button to return to the menu.\r\n");
    {
      EFI_INPUT_KEY  WaitKey;
      ReadKey (0, &WaitKey);
    }
    return;
  }

  Status = gBS->StartImage (ImageHandle, &ExitDataSize, &ExitData);
  if (EFI_ERROR (Status)) {
    Print (L"  StartImage failed: %r\r\n", Status);
  } else {
    Print (L"  XnuBoot returned: %r\r\n", Status);
  }
  if (ExitData != NULL) FreePool (ExitData);
  
  Print (L"\r\n  Press any button to return to the menu.\r\n");
  {
    EFI_INPUT_KEY  WaitKey;
    ReadKey (0, &WaitKey);
  }
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_INPUT_KEY  Key;

  mConOut = gST->ConOut;
  mConIn  = gST->ConIn;
  mKeyDrv = NULL;


  //
  // Disable the watchdog so a long-running (or stuck) menu does not reset
  // the device. SetWatchdogTimer (0,...) disables it.
  //
  gBS->SetWatchdogTimer (0, 0, 0, NULL);

  if (mConOut == NULL) {
    return EFI_DEVICE_ERROR;
  }

  mConOut->ClearScreen (mConOut);

  //
  // Read the buttons through the driver's own protocol: ConSplitter only
  // aggregates producers that made it into the ConIn variable, which is not
  // something an application can rely on.
  //
  gBS->LocateProtocol (&gBlossomKeyProtocolGuid, NULL, (VOID **)&mKeyDrv);


  if (!HaveInput ()) {
    Print (L"  (no console input device detected)\r\n");
  }

  mMenuNeedsRedraw = TRUE;

  for (;;) {
    //
    // Draw only when the screen actually needs to change. Redrawing on every
    // pass made the panel flicker and painted over the boot text.
    //
    if (mMenuNeedsRedraw) {
      DrawMain ();
      mMenuNeedsRedraw = FALSE;
    }

    //
    // Stay here until a button is pressed. The menu used to return to the
    // shell after a minute without input, which looked like it simply
    // disappeared.
    //
    if (EFI_ERROR (ReadKey (0, &Key))) {
      if (!HaveInput ()) {
        gBS->Stall (250000);
      }

      continue;
    }

    switch (Key.ScanCode) {
      case SCAN_UP:
        mSelection = (mSelection == 0) ? ITEM_COUNT - 1 : mSelection - 1;
        mMenuNeedsRedraw = TRUE;
        break;

      case SCAN_DOWN:
        mSelection = (mSelection + 1) % ITEM_COUNT;
        mMenuNeedsRedraw = TRUE;
        break;

      default:
        break;
    }

    if (Key.UnicodeChar != CHAR_CARRIAGE_RETURN) {
      continue;
    }

    if (mSelection == ITEM_HANDOFF) {
      //
      // Irreversible: this one does not return on success.
      //
      RunHandoffTest ();
      mMenuNeedsRedraw = TRUE;
      continue;
    }

    if (mSelection == ITEM_REBOOT) {
      Print (L"\r\n  Rebooting...\r\n");
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      continue;
    }

    if (mSelection == ITEM_XNU) {
      //
      // XNU parser test: runs the standalone XnuBoot application from this
      // firmware volume. No keyboard needed - volume buttons navigate,
      // power selects, and XnuBoot returns to this menu when done.
      //
      LaunchXnuBoot ();
      mMenuNeedsRedraw = TRUE;
      continue;
    }

    if (mSelection == ITEM_FILES) {
      RunFilesPage ();
      mMenuNeedsRedraw = TRUE;
      continue;
    }

    if (mSelection == ITEM_TOUCH) {
      RunTouchPage ();
      mMenuNeedsRedraw = TRUE;
      continue;
    }

    if (mSelection == ITEM_SPITEST) {
      RunSpiTestPage ();
      mMenuNeedsRedraw = TRUE;
      continue;
    }

    RunPage (mSelection);
    mMenuNeedsRedraw = TRUE;
  }
}
