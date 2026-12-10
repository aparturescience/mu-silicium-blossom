/**
  Platform boot options for the Redmi 9A.

  Mu registers only "Internal Storage" and "USB Storage" by default, and both
  need a bootable partition. An Android eMMC has none, so BDS found no option,
  printed the "no boot OS" logo, waited ten seconds and powered the phone off.
  This list puts the Blossom test menu in the boot order instead.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>

#include <Library/BaseMemoryLib.h>
#include <Library/PlatformBootOptionsLib.h>
#include <Library/MemoryAllocationLib.h>

//
// FILE_GUID of blossomPkg/Application/BlossomMenu/BlossomMenu.inf.
//
STATIC EFI_GUID  mBlossomMenuFileGuid = {
  0xc4a7f2d0, 0x58b3, 0x4b6e, { 0x8c, 0x19, 0x2f, 0x7d, 0x90, 0xab, 0x5e, 0x33 }
};

VOID
GetPlatformBootOptions (
  OUT EFI_PLATFORM_BOOT_OPTION  **BootOption,
  OUT UINT8                     *BootOptionCount
  )
{
  EFI_PLATFORM_BOOT_OPTION  *Options;

  //
  // The caller frees this buffer, so it must come from the pool.
  //
  Options = AllocatePool (sizeof (EFI_PLATFORM_BOOT_OPTION));
  if (Options == NULL) {
    *BootOption      = NULL;
    *BootOptionCount = 0;
    return;
  }

  Options[0].AppName        = L"Blossom Test Menu";
  Options[0].AppGuid        = &mBlossomMenuFileGuid;
  Options[0].LoadAttribute  = LOAD_OPTION_ACTIVE;

  *BootOption      = Options;
  *BootOptionCount = 1;
}
