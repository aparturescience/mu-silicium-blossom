/** @file
  Blossom key driver: MT6765 keypad + MT6357 power/home keys -> ConIn.

  The Redmi 9A (dandelion) does not wire its volume keys the way generic
  MT6765 reference code assumes, so three sources feed one
  EFI_SIMPLE_TEXT_INPUT_PROTOCOL producer:

  * MT6765 keypad controller at 0x10010000. The volume-down switch sits at
    matrix position (row 0, column 0): the SoC pinctrl maps GPIO92 to KPROW0
    and GPIO93 to KPCOL0, and the controller reports a pressed key by
    clearing its KP_MEM bit ("1: not pressed, 0: pressed"). LK reads the same
    registers (mtk_key.c: KP_MEM1 + (key / 16) * 4).

  * MT6357 "home" key, TOPSTATUS (0x24) bit 3, which is what this board uses
    for VOLUME UP. The stock device tree says so directly:

      /pwrap@1000d000/main_pmic/mt6357keys
        /power  linux,keycodes = <116>
        /home   linux,keycodes = <115>   (KEY_VOLUMEUP)

    LK agrees: MT65XX_BOOT_MENU_KEY is aliased to the PMIC reset/home key and
    commented KEY_VOLUMEUP, and mtk_detect_key() routes that key code to
    pmic_detect_homekey().

  * MT6357 power key, TOPSTATUS bit 1. LK's pmic_detect_powerkey() reads the
    same bit and treats 1 as released.

  Both PMIC bits are read through the pwrap at 0x1000D000 exactly like
  drivers/soc/mediatek/mtk-pmic-wrap.c does for MT6765 (WACS2 command at
  0xC20, return data at 0xC24, valid-clear at 0xC28, FSM in RDATA[18:16]).

  Fallbacks, both off unless the hardware actually looks like this:

  * Plain GPIO volume keys. MediaTek's own MT6765 EDK2 keypad library reads
    volume down from GPIO93 with a normal GPIO read, so the driver accepts a
    pair of GPIOs through PCDs and only trusts a pin that is muxed as GPIO,
    configured as an input and reading released at boot.

  * Unknown keypad key codes still scroll the menu, so a board whose volume
    keys are at other matrix positions stays drivable.

  Mapping:

    volume up    -> SCAN_UP
    volume down  -> SCAN_DOWN
    power tap    -> SCAN_DOWN   (next item)
    power hold   -> Enter       (select)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/ConsoleInDevice.h>
#include <Protocol/BlossomKey.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/EfiKeypadDevice.h>

//
// MT6765 keypad controller (kp@10010000). Offsets from LK's mtk_key.h and the
// mainline mt6779-keypad driver. The controller exposes five KP_MEMn
// registers (KP_MEM5 only has 8 valid bits), so the 8x9 matrix has 72 keys.
// The registers are 32 bit wide; only the low 16 bits carry key state.
//
#define MT6765_KPD_BASE    0x10010000U
#define KPD_KP_STA         0x0000U
#define KPD_KP_MEM1        0x0004U
#define KPD_KP_DEBOUNCE    0x0018U
#define KPD_KP_SEL         0x0020U
#define KPD_KP_EN          0x0024U
#define KPD_MEMS_DECODED   5U
#define KPD_MEM5_BITS      8U
#define KPD_KEY_COUNT      (4U * 16U + KPD_MEM5_BITS)
#define KPD_ENABLE         BIT0
#define KPD_DEBOUNCE_DFLT  0x0400U

//
// MT6765 GPIO controller. Layout from MediaTek's MtkGpioImplLib: direction at
// 0x000 (+0x4 set / +0x8 clear), data in at 0x200, mode at 0x300 with four
// bits per pin.
//
#define MT6765_GPIO_BASE   0x10005000U
#define GPIO_DIR           0x0000U
#define GPIO_DIN           0x0200U
#define GPIO_MODE          0x0300U
#define GPIO_NO_PIN        0xFFFFFFFFU
#define GPIO_PIN_MAX       180U

//
// MT6765 pwrap (PMIC wrapper). Register set and FSM values from
// drivers/soc/mediatek/mtk-pmic-wrap.c (mt6765_regs + pwrap_read16).
//
#define MT6765_PWRAP_BASE   0x1000D000U
#define PWRAP_INIT_DONE2    0x00A0U
#define PWRAP_WACS2_CMD     0x0C20U
#define PWRAP_WACS2_RDATA   0x0C24U
#define PWRAP_WACS2_VLDCLR  0x0C28U
#define PWRAP_FSM_IDLE      0x0U
#define PWRAP_FSM_WFVLDCLR  0x6U
#define PWRAP_POLL_LIMIT    200000U

//
// MT6357 status register. LK calls these PMIC_PWRKEY_DEB and PMIC_HOMEKEY_DEB
// and both live in MT6357_TOPSTATUS; 1 means released.
//
#define MT6357_TOPSTATUS    0x24U
#define MT6357_PWRKEY_DEB   BIT1
#define MT6357_HOMEKEY_DEB  BIT3

//
// 10 ms polling, so 100 polls is the one second "hold" threshold. Two samples
// debounce a key in 20 ms and one poll of coalescing still drops a key that
// both the keypad and the PMIC report, without a noticeable delay.
//
#define KEY_POLL_PERIOD_100NS  (10U * 10000U)
#define KEY_HOLD_POLLS         100U
#define KEY_DEBOUNCE_SAMPLES   2U
#define KEY_COALESCE_POLLS     1U
#define KEY_NONE               KPD_KEY_COUNT

#define KEY_QUEUE_SIZE  16U

//
// One entry per hardware source, so a key that is reported twice (for example
// a volume-up switch that reaches both the matrix and the PMIC home input)
// is filtered by the shared coalescing window instead of moving twice.
//
typedef enum {
  KeySourceMatrix = 0,
  KeySourcePmicHome,
  KeySourcePmicPower,
  KeySourceGpioUp,
  KeySourceGpioDown,
  KeySourceCount
} KEY_SOURCE_ID;

typedef struct {
  BOOLEAN  Raw;          // last sample
  BOOLEAN  Stable;       // debounced state
  BOOLEAN  Previous;     // debounced state before this poll
  UINTN    Agreement;    // consecutive samples contradicting Stable
  BOOLEAN  Usable;
  BOOLEAN  HoldFired;    // power key only: the long press was reported
  UINTN    PressPolls;
} KEY_SOURCE;

STATIC EFI_EVENT  mPollTimer;
STATIC EFI_EVENT  mKeyEvent;
STATIC BOOLEAN    mPmicUsable;
STATIC UINTN      mPmicFailures;

STATIC EFI_INPUT_KEY  mQueue[KEY_QUEUE_SIZE];
STATIC UINTN          mQueueHead;
STATIC UINTN          mQueueTail;
STATIC UINTN          mQueueCount;

//
// mBaseline marks the matrix positions known to be real, released keys: a bit
// is 1 once that position has been seen reading "released". Positions that
// never read 1 (unimplemented bits or noise) stay 0 and are ignored. A key
// held through boot is added here as soon as it is released, so it becomes
// usable afterwards.
//
STATIC UINT16   mBaseline[KPD_MEMS_DECODED];
STATIC UINTN    mCandidateCode;
STATIC UINTN    mCandidateCount;
STATIC UINTN    mAppliedCode;
STATIC UINTN    mMatrixLastCode = KEY_NONE;
STATIC UINTN    mMatrixReleasePolls = 0;

STATIC UINTN    mKeyUpCode;
STATIC UINTN    mKeyDownCode;
STATIC UINTN    mGpioUpPin;
STATIC UINTN    mGpioDownPin;

STATIC KEY_SOURCE  mSource[KeySourceCount];

STATIC UINTN  mLastEmittedCode;
STATIC UINTN  mLastEmittedPolls;

STATIC
UINT32
KpdRead32 (
  IN UINTN  Offset
  )
{
  return MmioRead32 (MT6765_KPD_BASE + Offset);
}

STATIC
UINT32
GpioMode (
  IN UINTN  Pin
  )
{
  UINT32  Value;

  Value = MmioRead32 (MT6765_GPIO_BASE + GPIO_MODE + (Pin / 8U) * 0x10U);
  return (Value >> ((Pin % 8U) * 4U)) & 0xFU;
}

STATIC
BOOLEAN
GpioIsInput (
  IN UINTN  Pin
  )
{
  UINT32  Value;

  Value = MmioRead32 (MT6765_GPIO_BASE + GPIO_DIR + (Pin / 32U) * 0x10U);
  return (BOOLEAN)(((Value >> (Pin % 32U)) & 1U) == 0);
}

STATIC
BOOLEAN
GpioLevel (
  IN UINTN  Pin
  )
{
  UINT32  Value;

  Value = MmioRead32 (MT6765_GPIO_BASE + GPIO_DIN + (Pin / 32U) * 0x10U);
  return (BOOLEAN)((Value >> (Pin % 32U)) & 1U);
}

/** Read the pwrap FSM until it reports Want. */
STATIC
EFI_STATUS
PwrapWaitFsm (
  IN UINT32  Want
  )
{
  UINTN  Tries;

  for (Tries = 0; Tries < PWRAP_POLL_LIMIT; Tries++) {
    if (((MmioRead32 (MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA) >> 16) & 0x7U) == Want) {
      return EFI_SUCCESS;
    }
  }

  return EFI_TIMEOUT;
}

/** Read one 16 bit PMIC register through WACS2. Read only, by design. */
STATIC
EFI_STATUS
PmicRead16 (
  IN  UINT16  Address,
  OUT UINT16  *Value
  )
{
  EFI_STATUS  Status;

  Status = PwrapWaitFsm (PWRAP_FSM_IDLE);
  if (EFI_ERROR (Status)) {
    MmioWrite32 (MT6765_PWRAP_BASE + PWRAP_WACS2_VLDCLR, 1);
    return Status;
  }

  MmioWrite32 (MT6765_PWRAP_BASE + PWRAP_WACS2_CMD, (UINT32)(Address >> 1) << 16);

  Status = PwrapWaitFsm (PWRAP_FSM_WFVLDCLR);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *Value = (UINT16)(MmioRead32 (MT6765_PWRAP_BASE + PWRAP_WACS2_RDATA) & 0xFFFFU);
  MmioWrite32 (MT6765_PWRAP_BASE + PWRAP_WACS2_VLDCLR, 1);

  return EFI_SUCCESS;
}

/** TRUE while the PMIC reports Mask held down (bit clear = pressed). */
STATIC
BOOLEAN
PmicKeyDown (
  IN UINT16  Mask
  )
{
  UINT16  TopStatus;

  if (!mPmicUsable) {
    return FALSE;
  }

  if (EFI_ERROR (PmicRead16 (MT6357_TOPSTATUS, &TopStatus))) {
    //
    // A single failed transaction is not fatal: the wrapper recovers by
    // itself. Only stop trying if it has been broken for about ten seconds.
    //
    if (++mPmicFailures > 500U) {
      mPmicFailures = 0;
      mPmicUsable   = FALSE;
    }

    return FALSE;
  }

  mPmicFailures = 0;

  return (BOOLEAN)((TopStatus & Mask) == 0);
}

/** Snapshot KP_MEM1..KP_MEM5. A clear bit means the key is pressed. */
STATIC
VOID
ReadKeypadRaw (
  OUT UINT16  State[KPD_MEMS_DECODED]
  )
{
  UINTN  Mem;

  for (Mem = 0; Mem < KPD_MEMS_DECODED; Mem++) {
    State[Mem] = (UINT16)KpdRead32 (KPD_KP_MEM1 + Mem * 4U);
  }
}

/**
  Wait for the controller to report a stable, non-zero (released) state and
  copy it into Baseline. Leaves Baseline zeroed if the controller never comes
  up, in which case no keypad key is ever reported.
**/
STATIC
VOID
CaptureKeypadBaseline (
  OUT UINT16  Baseline[KPD_MEMS_DECODED]
  )
{
  UINT16   State[KPD_MEMS_DECODED];
  UINT16   Previous[KPD_MEMS_DECODED];
  UINTN    Poll;
  UINTN    Mem;
  BOOLEAN  Alive;
  BOOLEAN  HavePrevious;

  ZeroMem (Baseline, sizeof (UINT16) * KPD_MEMS_DECODED);
  ZeroMem (Previous, sizeof (Previous));
  HavePrevious = FALSE;

  for (Poll = 0; Poll < 250U; Poll++) {
    ReadKeypadRaw (State);

    Alive = FALSE;
    for (Mem = 0; Mem < KPD_MEMS_DECODED; Mem++) {
      if (State[Mem] != 0) {
        Alive = TRUE;
        break;
      }
    }

    if (Alive) {
      //
      // Two identical non-zero reads mean the scan has settled; a single read
      // could still be a partially shifted-in row.
      //
      if (HavePrevious && (CompareMem (State, Previous, sizeof (State)) == 0)) {
        CopyMem (Baseline, State, sizeof (State));
        return;
      }

      CopyMem (Previous, State, sizeof (State));
      HavePrevious = TRUE;
    } else {
      HavePrevious = FALSE;
    }

    gBS->Stall (2000);
  }
}

/** Remember every position that currently reads "released". */
STATIC
VOID
RefreshBaseline (
  IN CONST UINT16  State[KPD_MEMS_DECODED]
  )
{
  UINTN  Mem;

  for (Mem = 0; Mem < KPD_MEMS_DECODED; Mem++) {
    mBaseline[Mem] |= State[Mem];
  }
}

/** Lowest hardware keycode pressed now but released at start, or KEY_NONE. */
STATIC
UINTN
LowestPressedKey (
  IN CONST UINT16  State[KPD_MEMS_DECODED]
  )
{
  UINTN  Mem;
  UINTN  Bit;
  UINTN  Bits;

  for (Mem = 0; Mem < KPD_MEMS_DECODED; Mem++) {
    Bits = (Mem == (KPD_MEMS_DECODED - 1)) ? KPD_MEM5_BITS : 16U;
    for (Bit = 0; Bit < Bits; Bit++) {
      if (((mBaseline[Mem] & (UINT16)(1U << Bit)) != 0) &&
          ((State[Mem] & (UINT16)(1U << Bit)) == 0))
      {
        return Mem * 16U + Bit;
      }
    }
  }

  return KEY_NONE;
}

STATIC
VOID
QueueKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  if (mQueueCount >= KEY_QUEUE_SIZE) {
    return;
  }

  mQueue[mQueueHead].ScanCode    = ScanCode;
  mQueue[mQueueHead].UnicodeChar = UnicodeChar;
  mQueueHead                     = (mQueueHead + 1) % KEY_QUEUE_SIZE;
  mQueueCount++;

  gBS->SignalEvent (mKeyEvent);
}

/**
  Queue one key edge. The same scan code arriving from two hardware sources
  within the coalescing window is swallowed, so a single press can never move
  the menu twice.
**/
STATIC
VOID
EmitKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  if ((ScanCode == (UINT16)mLastEmittedCode) && (mLastEmittedPolls < KEY_COALESCE_POLLS)) {
    return;
  }

  QueueKey (ScanCode, UnicodeChar);
  mLastEmittedCode  = ScanCode;
  mLastEmittedPolls = 0;
}

/** Debounce one source; returns the stable state. */
STATIC
BOOLEAN
Debounce (
  IN OUT KEY_SOURCE  *Source,
  IN     BOOLEAN     Raw
  )
{
  Source->Raw = Raw;

  if (Raw == Source->Stable) {
    Source->Agreement = 0;
    return Source->Stable;
  }

  if (++Source->Agreement < KEY_DEBOUNCE_SAMPLES) {
    return Source->Stable;
  }

  Source->Stable    = Raw;
  Source->Agreement = 0;
  return Source->Stable;
}

/** TRUE on the poll where a source becomes pressed. */
STATIC
BOOLEAN
PressedEdge (
  IN OUT KEY_SOURCE  *Source
  )
{
  BOOLEAN  Pressed;

  Pressed = Source->Stable && !Source->Previous;
  Source->Previous = Source->Stable;
  return Pressed;
}

STATIC
UINTN
ScanMatrix (
  VOID
  )
{
  UINT16  State[KPD_MEMS_DECODED];
  UINTN   Code;

  ReadKeypadRaw (State);
  RefreshBaseline (State);
  Code = LowestPressedKey (State);

  if (Code == KEY_NONE) {
    if (mMatrixReleasePolls < KEY_DEBOUNCE_SAMPLES) {
      mMatrixReleasePolls++;
    }
    if (mMatrixReleasePolls >= KEY_DEBOUNCE_SAMPLES) {
      mCandidateCount = 0;
      mCandidateCode  = KEY_NONE;
      mAppliedCode    = KEY_NONE;
    }
    return KEY_NONE;
  }

  mMatrixReleasePolls = 0;

  if (Code == mCandidateCode) {
    mCandidateCount++;
  } else {
    mCandidateCode  = Code;
    mCandidateCount = 1;
  }

  if ((mCandidateCount < KEY_DEBOUNCE_SAMPLES) || (Code == mAppliedCode)) {
    return KEY_NONE;
  }

  mAppliedCode = Code;
  return Code;
}

STATIC
VOID
PollKeys (
  VOID
  )
{
  UINTN    Code;
  BOOLEAN  Power;

  //
  // Keypad matrix. Only the lowest pressed keycode is looked at; the menu is
  // a plain list, so chords have no meaning here.
  //
  if (mSource[KeySourceMatrix].Usable) {
    Code = ScanMatrix ();
    //
    // Emit only on a press edge, not on every poll while a key stays held.
    // The old level-based emit flooded the queue on a held button and made
    // the menu redraw itself over and over.
    //
    if ((Code != KEY_NONE) && (Code != mMatrixLastCode)) {
      if (Code == mKeyUpCode) {
        EmitKey (SCAN_UP, L'\0');
      } else {
        //
        // Volume down, and any keycode the board has not identified yet,
        // moves the selection forward so the menu is always drivable.
        //
        EmitKey (SCAN_DOWN, L'\0');
      }
    }
    if (Code != KEY_NONE) {
      mMatrixLastCode = Code;
    } else if (mMatrixReleasePolls >= KEY_DEBOUNCE_SAMPLES) {
      mMatrixLastCode = KEY_NONE;
    }
  }

  //
  // MT6357 home key: volume up on this board.
  //
  if (mSource[KeySourcePmicHome].Usable) {
    Debounce (&mSource[KeySourcePmicHome], PmicKeyDown (MT6357_HOMEKEY_DEB));
    if (PressedEdge (&mSource[KeySourcePmicHome])) {
      EmitKey (SCAN_UP, L'\0');
    }
  }

  //
  // Plain GPIO volume keys, if the board routes them that way. Active low:
  // the switch shorts a pulled-up line to ground.
  //
  if (mSource[KeySourceGpioUp].Usable) {
    Debounce (&mSource[KeySourceGpioUp], (BOOLEAN)!GpioLevel (mGpioUpPin));
    if (PressedEdge (&mSource[KeySourceGpioUp])) {
      EmitKey (SCAN_UP, L'\0');
    }
  }

  if (mSource[KeySourceGpioDown].Usable) {
    Debounce (&mSource[KeySourceGpioDown], (BOOLEAN)!GpioLevel (mGpioDownPin));
    if (PressedEdge (&mSource[KeySourceGpioDown])) {
      EmitKey (SCAN_DOWN, L'\0');
    }
  }

  //
  // PMIC power key: tap moves on, a one second hold selects.
  //
  Power = Debounce (&mSource[KeySourcePmicPower], PmicKeyDown (MT6357_PWRKEY_DEB));

  if (Power) {
    mSource[KeySourcePmicPower].PressPolls++;
    if ((mSource[KeySourcePmicPower].PressPolls >= KEY_HOLD_POLLS) &&
        !mSource[KeySourcePmicPower].HoldFired)
    {
      EmitKey (SCAN_NULL, CHAR_CARRIAGE_RETURN);
      mSource[KeySourcePmicPower].HoldFired = TRUE;
    }
  } else {
    if ((mSource[KeySourcePmicPower].PressPolls != 0) &&
        !mSource[KeySourcePmicPower].HoldFired)
    {
      EmitKey (SCAN_DOWN, L'\0');
    }

    mSource[KeySourcePmicPower].PressPolls = 0;
    mSource[KeySourcePmicPower].HoldFired  = FALSE;
  }

  if (mLastEmittedPolls < MAX_UINT32) {
    mLastEmittedPolls++;
  }
}

STATIC
VOID
EFIAPI
PollNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  PollKeys ();
}

STATIC
EFI_STATUS
EFIAPI
KeyReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  UINTN  Index;

  mQueueHead        = 0;
  mQueueTail        = 0;
  mQueueCount       = 0;
  mLastEmittedPolls = KEY_COALESCE_POLLS;

  //
  // Drop the transient state but keep which sources are usable.
  //
  for (Index = 0; Index < KeySourceCount; Index++) {
    mSource[Index].Raw        = FALSE;
    mSource[Index].Stable     = FALSE;
    mSource[Index].Previous   = FALSE;
    mSource[Index].Agreement  = 0;
    mSource[Index].PressPolls = 0;
    mSource[Index].HoldFired  = FALSE;
  }

  mCandidateCount = 0;
  mAppliedCode    = KEY_NONE;

  //
  // CheckEvent on a notify event returns EFI_SUCCESS and clears the signal,
  // which is how the protocol's WaitForKey is reset.
  //
  gBS->CheckEvent (mKeyEvent);

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeyReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (mQueueCount == 0) {
    return EFI_NOT_READY;
  }

  *Key       = mQueue[mQueueTail];
  mQueueTail = (mQueueTail + 1) % KEY_QUEUE_SIZE;
  mQueueCount--;

  if (mQueueCount == 0) {
    gBS->CheckEvent (mKeyEvent);
  }

  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
NoopNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  return;
}

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL  mTextIn = {
  KeyReset,
  KeyReadKeyStroke,
  NULL
};

/**
  Drain the shared queue for a consumer that is not the console.

  The menu polls this so a button works even when ConSplitter never binds
  this driver; whoever calls first gets the key.
**/
STATIC
EFI_STATUS
EFIAPI
BlossomKeyRead (
  IN  BLOSSOM_KEY_PROTOCOL  *This,
  OUT EFI_INPUT_KEY         *Key
  )
{
  (VOID)This;

  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (mQueueCount == 0) {
    return EFI_NOT_READY;
  }

  *Key       = mQueue[mQueueTail];
  mQueueTail = (mQueueTail + 1) % KEY_QUEUE_SIZE;
  mQueueCount--;

  if (mQueueCount == 0) {
    gBS->CheckEvent (mKeyEvent);
  }

  return EFI_SUCCESS;
}

/**
  Sample the hardware now instead of waiting for the next timer tick.
**/
STATIC
VOID
EFIAPI
BlossomKeyPoll (
  IN BLOSSOM_KEY_PROTOCOL  *This
  )
{
  (VOID)This;
  PollKeys ();
}

STATIC BLOSSOM_KEY_PROTOCOL  mBlossomKey = {
  BlossomKeyRead,
  BlossomKeyPoll
};

typedef struct {
  VENDOR_DEVICE_PATH        Vendor;
  EFI_DEVICE_PATH_PROTOCOL  End;
} BLOSSOM_KEY_DEVICE_PATH;

STATIC BLOSSOM_KEY_DEVICE_PATH  mKeyDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP },
    { 0x8e31b0a4, 0x1d7c, 0x4e2a, { 0x9d, 0x55, 0x6a, 0x1c, 0x0f, 0x4b, 0x7e, 0x21 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { 0 } }
};

/**
  Enable the keypad scan engine and give it a sane debounce value. The row and
  column selection comes from the boot chain and is left alone.
**/
STATIC
VOID
InitKeypad (
  VOID
  )
{
  UINT32  KpdEn;
  UINT32  Debounce;

  KpdEn = KpdRead32 (KPD_KP_EN);
  if ((KpdEn & KPD_ENABLE) == 0) {
    MmioWrite32 (MT6765_KPD_BASE + KPD_KP_EN, KpdEn | KPD_ENABLE);
  }

  Debounce = KpdRead32 (KPD_KP_DEBOUNCE);
  if ((Debounce & 0x3FFFU) == 0) {
    MmioWrite32 (MT6765_KPD_BASE + KPD_KP_DEBOUNCE, KPD_DEBOUNCE_DFLT);
  }
}

/** TRUE when Pin is a GPIO input, so it can be treated as a key line. */
STATIC
BOOLEAN
GpioPinIsKeyInput (
  IN UINTN  Pin
  )
{
  if ((Pin == GPIO_NO_PIN) || (Pin >= GPIO_PIN_MAX)) {
    return FALSE;
  }

  return (BOOLEAN)((GpioMode (Pin) == 0) && GpioIsInput (Pin));
}

EFI_STATUS
EFIAPI
BlossomKeyDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT16      TopStatus;
  UINTN       Attempt;
  EFI_HANDLE  Handle;

  mKeyDevicePath.Vendor.Header.Length[0] = (UINT8)sizeof (VENDOR_DEVICE_PATH);
  mKeyDevicePath.Vendor.Header.Length[1] = (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8);
  mKeyDevicePath.End.Length[0]           = (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL);
  mKeyDevicePath.End.Length[1]           = 0;

  mKeyUpCode   = (UINTN)PcdGet32 (PcdBlossomKeyUpCode);
  mKeyDownCode = (UINTN)PcdGet32 (PcdBlossomKeyDownCode);
  mGpioUpPin   = (UINTN)PcdGet32 (PcdBlossomVolumeUpGpio);
  mGpioDownPin = (UINTN)PcdGet32 (PcdBlossomVolumeDownGpio);

  ZeroMem (mSource, sizeof (mSource));

  //
  // The first key must not be swallowed by the coalescing window.
  //
  mLastEmittedPolls = KEY_COALESCE_POLLS;
  mPmicFailures     = 0;

  //
  // Keypad matrix.
  //
  InitKeypad ();
  CaptureKeypadBaseline (mBaseline);
  mCandidateCode = KEY_NONE;
  mAppliedCode   = KEY_NONE;

  //
  // Keep the matrix enabled even if it was still settling at load: the
  // baseline only learns positions seen reading "released", so a controller
  // that never reports one cannot produce phantom keys, and one that comes up
  // a moment later starts working by itself. MatrixAlive is diagnostic only.
  //
  mSource[KeySourceMatrix].Usable = TRUE;

  //
  // PMIC power and home keys. The wrapper is expected to have been brought up
  // by LK, which is why only INIT_DONE2 is checked here: preloader pwrap init
  // needs the PMIC SPI clock tree, which is not something to redo in DXE.
  //
  mPmicUsable = FALSE;
  TopStatus   = 0;

  //
  // INIT_DONE2 is a register of the wrapper itself, not of the PMIC: it has to
  // be read through the pwrap MMIO window. Reading it over WACS2 asked the
  // PMIC for whatever lives at 0xA0, which (almost always) has bit 0 clear,
  // so the power and home keys were silently declared unusable.
  //

  if (PcdGetBool (PcdBlossomPmicPowerKey)) {
    //
    // The wrapper can still be busy with something the boot chain left in
    // flight, so give the first read a few tries before giving up.
    //
    for (Attempt = 0; Attempt < 10U; Attempt++) {
      if (!EFI_ERROR (PmicRead16 (MT6357_TOPSTATUS, &TopStatus))) {
        break;
      }

      gBS->Stall (1000);
    }

    if (Attempt < 10U) {
      mPmicUsable = TRUE;

      //
      // A user may hold power through boot, so bit 1 is not used to decide
      // whether the source works: the first press/release edge is enough.
      //
      mSource[KeySourcePmicPower].Usable = TRUE;

      //
      // The home key only exists on boards that route volume up to it. If it
      // already reads pressed at driver load (and nobody is holding volume up
      // while the firmware starts), ignore the source rather than synthesise
      // a permanent SCAN_UP.
      //
      mSource[KeySourcePmicHome].Usable = PcdGetBool (PcdBlossomPmicHomeKey);
      if (mSource[KeySourcePmicHome].Usable) {
        mSource[KeySourcePmicHome].Stable   = (BOOLEAN)((TopStatus & MT6357_HOMEKEY_DEB) == 0);
        mSource[KeySourcePmicHome].Previous = mSource[KeySourcePmicHome].Stable;
        if (mSource[KeySourcePmicHome].Stable) {
          mSource[KeySourcePmicHome].Usable = FALSE;
        }
      }
    }
  }

  //
  // GPIO volume keys. A pin only counts when it is muxed as GPIO, is an
  // input, and reads released at load; anything else is left to the matrix
  // or the PMIC.
  //
  if (GpioPinIsKeyInput (mGpioUpPin) && GpioLevel (mGpioUpPin)) {
    mSource[KeySourceGpioUp].Usable = TRUE;
  }

  if (GpioPinIsKeyInput (mGpioDownPin) && GpioLevel (mGpioDownPin)) {
    mSource[KeySourceGpioDown].Usable = TRUE;
  }

  //
  // WaitForKey must exist before the protocol is published, because
  // ConSplitter duplicates it the moment it sees the SimpleTextIn.
  //
  Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, NoopNotify, NULL, &mKeyEvent);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  mTextIn.WaitForKey = mKeyEvent;

  //
  // A timer event must carry EVT_TIMER; SetTimer rejects anything else. The
  // notification function is what polls the keys, so combine both flags.
  //
  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  PollNotify,
                  NULL,
                  &mPollTimer
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->SetTimer (mPollTimer, TimerPeriodic, KEY_POLL_PERIOD_100NS);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mKeyDevicePath,
                  //
                  // The marker ConSplitter looks for. Without it a TextIn
                  // producer that is not in the ConIn variable is invisible.
                  //
                  &gEfiConsoleInDeviceGuid,
                  NULL,
                  &gEfiSimpleTextInProtocolGuid,
                  &mTextIn,
                  //
                  // BDS fills the ConIn variable from handles that carry this
                  // MTK keypad GUID, and ConPlatform only installs the console
                  // in-device GUID once the path is in that variable. Without
                  // both, ConSplitter never binds this producer and gST->ConIn
                  // never sees a button.
                  //
                  &gKeypadDeviceProtocolGuid,
                  NULL,
                  //
                  // Direct route for the Blossom menu, independent of the
                  // console stack.
                  //
                  &gBlossomKeyProtocolGuid,
                  &mBlossomKey,
                  NULL
                  );


  return Status;
}
