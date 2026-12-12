/**
  Based on https://github.com/SamuelTulach/rainbow

  Copyright (c) 2021 Samuel Tulach
  Copyright (c) 2022-2023 DuoWoA authors
  Copyright (c) 2026 Project Silicium

  SPDX-License-Identifier: MIT
**/

#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/ErrataPatchesLib.h>
#include <Library/PerformanceLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/BaseLib.h>
#include <Library/MemoryAllocationLib.h>

#include <Guid/Acpi.h>

#include "KernelErrataPatcherLib.h"

//
// Print every ACPI table the firmware installed. A missing table here means
// Windows gets no interrupt controller and no timers, and it stops at the
// boot logo.
//
STATIC
VOID
PrintAcpiTables (
  VOID
  )
{
  UINTN   Index;
  UINT8   *Rsdp;
  UINT8   *Xsdt;
  UINT32  Length;
  UINTN   Count;
  UINT8   *Table;
  CHAR8   Signature[5];

  Rsdp = NULL;
  for (Index = 0; Index < gST->NumberOfTableEntries; Index++) {
    if (CompareGuid (&gST->ConfigurationTable[Index].VendorGuid, &gEfiAcpi20TableGuid)) {
      Rsdp = gST->ConfigurationTable[Index].VendorTable;
    }

    if (CompareGuid (&gST->ConfigurationTable[Index].VendorGuid, &gEfiAcpi10TableGuid)) {
      Rsdp = gST->ConfigurationTable[Index].VendorTable;
    }
  }

  if (Rsdp == NULL) {
    DEBUG ((EFI_D_ERROR, "[ACPI] No RSDP in the configuration table!\n"));
    return;
  }

  DEBUG ((EFI_D_ERROR, "[ACPI] RSDP %p rev %d\n", Rsdp, Rsdp[15]));

  Xsdt = (UINT8 *)(UINTN)ReadUnaligned64 ((UINT64 *)(Rsdp + 24));
  if (Xsdt == NULL) {
    Xsdt = (UINT8 *)(UINTN)ReadUnaligned32 ((UINT32 *)(Rsdp + 16));
  }

  if (Xsdt == NULL) {
    DEBUG ((EFI_D_ERROR, "[ACPI] No XSDT or RSDT address!\n"));
    return;
  }

  Length = ReadUnaligned32 ((UINT32 *)(Xsdt + 4));
  if (Length < 36) {
    DEBUG ((EFI_D_ERROR, "[ACPI] XSDT %p has a bad length %d\n", Xsdt, Length));
    return;
  }

  Count = (Length - 36) / 8;
  DEBUG ((EFI_D_ERROR, "[ACPI] XSDT %p len %d entries %d\n", Xsdt, Length, Count));

  for (Index = 0; Index < Count; Index++) {
    Table = (UINT8 *)(UINTN)ReadUnaligned64 ((UINT64 *)(Xsdt + 36 + (Index * 8)));
    if (Table == NULL) {
      DEBUG ((EFI_D_ERROR, "[ACPI] [%d] NULL entry\n", Index));
      continue;
    }

    CopyMem (Signature, Table, 4);
    Signature[4] = 0;
    DEBUG ((EFI_D_ERROR, "[ACPI] [%d] %p %a len %d\n", Index, Table, Signature, ReadUnaligned32 ((UINT32 *)(Table + 4))));
    if (Signature[0] == 'F' && Signature[1] == 'A' && Signature[2] == 'C' && Signature[3] == 'P') {
      DEBUG ((EFI_D_ERROR, "[ACPI] FADT DSDT32 %x X_DSDT %lx\n", ReadUnaligned32 ((UINT32 *)(Table + 0x28)), ReadUnaligned64 ((UINT64 *)(Table + 0x8C))));
    }
  }
}


//
// Print the UEFI memory map. This is the map the Windows kernel receives
// and uses to set up its page tables. A wrong entry here (for example a
// region marked available that is actually reserved) makes the kernel hang
// during early memory init, right after ExitBootServices.
//
STATIC
VOID
PrintMemoryMap (
  VOID
  )
{
  EFI_STATUS            Status;
  UINTN                 MemoryMapSize;
  EFI_MEMORY_DESCRIPTOR *MemoryMap;
  UINTN                 MapKey;
  UINTN                 DescriptorSize;
  UINT32                DescriptorVersion;
  UINTN                 Index;
  UINTN                 Count;
  EFI_MEMORY_DESCRIPTOR *Desc;
  CHAR8                 *TypeName;

  MemoryMapSize = 0;
  Status = gBS->GetMemoryMap (&MemoryMapSize, NULL, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    DEBUG ((EFI_D_ERROR, "[MEM] GetMemoryMap size query failed: %r\n", Status));
    return;
  }

  MemoryMapSize += 4 * DescriptorSize;
  Status = gBS->AllocatePool (EfiBootServicesData, MemoryMapSize, (VOID **)&MemoryMap);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[MEM] AllocatePool failed: %r\n", Status));
    return;
  }

  Status = gBS->GetMemoryMap (&MemoryMapSize, MemoryMap, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[MEM] GetMemoryMap failed: %r\n", Status));
    gBS->FreePool (MemoryMap);
    return;
  }

  Count = MemoryMapSize / DescriptorSize;
  DEBUG ((EFI_D_ERROR, "[MEM] MemoryMap: %d entries, DescriptorSize %d, DescriptorVersion %d\n", Count, DescriptorSize, DescriptorVersion));

  for (Index = 0; Index < Count; Index++) {
    Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)MemoryMap + (Index * DescriptorSize));
    switch (Desc->Type) {
      case EfiReservedMemoryType:       TypeName = "Reserved"; break;
      case EfiLoaderCode:               TypeName = "LoaderCode"; break;
      case EfiLoaderData:               TypeName = "LoaderData"; break;
      case EfiBootServicesCode:          TypeName = "BootCode"; break;
      case EfiBootServicesData:         TypeName = "BootData"; break;
      case EfiRuntimeServicesCode:       TypeName = "RuntimeCode"; break;
      case EfiRuntimeServicesData:       TypeName = "RuntimeData"; break;
      case EfiConventionalMemory:        TypeName = "Conventional"; break;
      case EfiUnusableMemory:            TypeName = "Unusable"; break;
      case EfiACPIReclaimMemory:         TypeName = "ACPIReclaim"; break;
      case EfiACPIMemoryNVS:             TypeName = "ACPINVS"; break;
      case EfiMemoryMappedIO:            TypeName = "MMIO"; break;
      case EfiMemoryMappedIOPortSpace:   TypeName = "MMIOPort"; break;
      case EfiPalCode:                   TypeName = "PalCode"; break;
      case EfiPersistentMemory:          TypeName = "Persistent"; break;
      default:                           TypeName = "Unknown"; break;
    }
    DEBUG ((EFI_D_ERROR, "[MEM] %02d: %a 0x%lx - 0x%lx (%lu pages) attr 0x%lx\n", Index, TypeName, Desc->PhysicalStart, Desc->PhysicalStart + EFI_PAGES_TO_SIZE (Desc->NumberOfPages), Desc->NumberOfPages, Desc->Attribute));
  }

  gBS->FreePool (MemoryMap);
}

//
// gBS Function Backups
//
STATIC EFI_ALLOCATE_PAGES     mOrigAllocatePages    = NULL;
STATIC EFI_EXIT_BOOT_SERVICES mOrigExitBootServices = NULL;

//
// Winload Memory
//
extern EFI_PHYSICAL_ADDRESS mWinloadBase;
extern EFI_PHYSICAL_ADDRESS mWinloadEnd;

STATIC
BOOLEAN
KepParseAllocatedMemory (
  IN EFI_PHYSICAL_ADDRESS Base,
  IN UINTN                Pages,
  IN EFI_MEMORY_TYPE      MemoryType)
{
  // Set Default Loader Range Details
  STATIC EFI_PHYSICAL_ADDRESS LoaderBase[MAX_LOADER_RANGES] = {0};
  STATIC EFI_PHYSICAL_ADDRESS LoaderEnd[MAX_LOADER_RANGES]  = {0};
  STATIC UINT8                LoaderCount                   = 0;

  // Save Memory Allocation
  if (MemoryType == EfiLoaderCode && LoaderCount < MAX_LOADER_RANGES) {
    LoaderBase[LoaderCount] = Base;
    LoaderEnd[LoaderCount]  = Base + EFI_PAGES_TO_SIZE (Pages);
    LoaderCount++;
  }

  // Go thru Saved Memory Allocations
  for (UINT8 i = 0; i < LoaderCount; i++) {
    // Check for Winload Memory
    if (IsWinloadMemory (LoaderBase[i], LoaderEnd[i])) {
      return TRUE;
    }
  }

  return FALSE;
}

EFI_STATUS
EFIAPI
KepAllocatePagesHook (
  IN     EFI_ALLOCATE_TYPE     Type,
  IN     EFI_MEMORY_TYPE       MemoryType,
  IN     UINTN                 Pages,
  IN OUT EFI_PHYSICAL_ADDRESS *Memory)
{
  EFI_STATUS Status;

  // Allocate Specified Pages
  Status = mOrigAllocatePages (Type, MemoryType, Pages, Memory);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Parse Allocated Memory
  if (!KepParseAllocatedMemory ((EFI_PHYSICAL_ADDRESS)(*Memory), Pages, MemoryType)) {
    return EFI_SUCCESS;
  }

  // Restore Original AllocatePages
  gBS->AllocatePages = mOrigAllocatePages;

  // Calculate new CRC32
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  // Show Winload .text Memory Range
  DEBUG ((EFI_D_WARN, "[KEP] Winload .text Memory Range = 0x%p - 0x%p\n", mWinloadBase, mWinloadEnd));

  // Unprotect Winload .text Section
  Status = SetWinloadProtection (FALSE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Unprotect Winload .text Section! Status = %r\n", Status));
    return EFI_SUCCESS;
  }

  // Apply Platform Specific Patches
  ApplyPlatformErrataPatches (mWinloadBase, mWinloadEnd);

  // Reprotect Winload .text Section
  Status = SetWinloadProtection (TRUE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Reprotect Winload .text Section! Status = %r\n", Status));
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
KepExitBootServicesHook (
  IN EFI_HANDLE ImageHandle,
  IN UINTN      MapKey)
{
  EFI_STATUS  Status;
  UINT8      *ShellCode;
  UINTN       ShellCodeSize;
  UINT64      CntFrq;

  //
  // Checkpoint: winload got past the boot logo, the drivers and the kernel
  // image, and it is now leaving the firmware.
  //
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (CntFrq));
  DEBUG ((EFI_D_ERROR, "[KEP] CHECKPOINT ExitBootServices entered, MapKey 0x%x CNTFRQ %lu", MapKey, CntFrq));

  //
  // Repeat the ACPI list here, because the Windows logo covers the early
  // copy of it. This copy is the last thing on the screen before Windows
  // takes over.
  //
  PrintMemoryMap ();
  PrintAcpiTables ();


  // Restore Original EBS
  gBS->ExitBootServices = mOrigExitBootServices;

  // Calculate new CRC32
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  // Verify Winload Memory Range
  if (mWinloadBase == 0 || mWinloadEnd == 0) {
    goto exit;
  }

  // Get Platform Shell Code
  GetPlatformShellCode (&ShellCode, &ShellCodeSize);
  if (ShellCode == NULL || ShellCodeSize == 0) {
    goto exit;
  }

  // Unprotect Winload .text Section
  Status = SetWinloadProtection (FALSE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Unprotect Winload .text Section! Status = %r\n", Status));
    goto exit;
  }

  // Patch Transfer to Kernel
  PatchWinloadTransferToKernel (ShellCode, ShellCodeSize);

  // Reprotect Winload .text Section
  Status = SetWinloadProtection (TRUE);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "[KEP] Failed to Reprotect Winload .text Section! Status = %r\n", Status));
  }

exit:
  //
  // Re-query the MapKey as the very last operation before ExitBootServices.
  // Every allocation above (winload patching, diagnostics) invalidated the
  // earlier keys. Do not free the map buffer here: freeing would change the
  // memory map again and make the captured key stale.
  //
  {
    UINTN                 FreshSize;
    EFI_MEMORY_DESCRIPTOR *FreshMap;
    UINTN                 FreshKey;
    UINTN                 FreshDescSize;
    UINT32                FreshDescVer;
    FreshSize = 0;
    gBS->GetMemoryMap (&FreshSize, NULL, &FreshKey, &FreshDescSize, &FreshDescVer);
    FreshSize += 4 * FreshDescSize;
    if (!EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, FreshSize, (VOID **)&FreshMap))) {
      if (!EFI_ERROR (gBS->GetMemoryMap (&FreshSize, FreshMap, &FreshKey, &FreshDescSize, &FreshDescVer))) {
        MapKey = FreshKey;
        DEBUG ((EFI_D_ERROR, "[KEP] Final MapKey 0x%x before EBS\n", MapKey));
      }
    }
  }

  // Call Original EBS
  Status = gBS->ExitBootServices (ImageHandle, MapKey);
  DEBUG ((EFI_D_ERROR, "[KEP] CHECKPOINT ExitBootServices returned %r\n", Status));
  return Status;
}

VOID
EFIAPI
ReadyToBootHandler (
  IN EFI_EVENT  Event,
  IN VOID      *Context)
{
  UINT64  CntFrq;
  UINT64  CurrentEl;

  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (CntFrq));
  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (CurrentEl));

  DEBUG ((EFI_D_ERROR, "[KEP] CNTFRQ_EL0 %lu (0x%lx) CurrentEL %lu", CntFrq, CntFrq, CurrentEl));

  // Show the ACPI tables Windows will get
  PrintAcpiTables ();

  // Show the memory map and ACPI tables Windows will get
  PrintMemoryMap ();
  PrintAcpiTables ();

  // Save Original gBS Functions
  mOrigExitBootServices = gBS->ExitBootServices;
  mOrigAllocatePages    = gBS->AllocatePages;

  // Hook into gBS
  gBS->AllocatePages    = KepAllocatePagesHook;
  gBS->ExitBootServices = KepExitBootServicesHook;

  // Calculate new CRC32
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, sizeof (EFI_BOOT_SERVICES), &gBS->Hdr.CRC32);

  // Close Event
  gBS->CloseEvent (Event);
}

EFI_STATUS
EFIAPI
KernelErrataPatcherLibConstructor (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS Status;
  EFI_EVENT  ReadyToBootEvent;

  // Create Ready To Boot Event
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ReadyToBootHandler, NULL, &gEfiEventReadyToBootGuid, &ReadyToBootEvent);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Create Ready To Boot Event! Status = %r\n", __FUNCTION__, Status));
    return EFI_SUCCESS;
  }

  // Locate Memory Attribute Protocol
  return LocateMemoryAttributeProtocol ();
}
