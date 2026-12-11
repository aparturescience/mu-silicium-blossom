#include <Uefi.h>
#include <Pi/PiDxeCis.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>

#define SPI3_BASE  0x11013000UL
#define SPI3_SIZE  0x1000

EFI_STATUS
EFIAPI
SpiMapDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS Status;

  Status = gDS->AddMemorySpace (
                  EfiGcdMemoryTypeMemoryMappedIo,
                  SPI3_BASE,
                  SPI3_SIZE,
                  0xF
                  );
  if (EFI_ERROR (Status) && Status != EFI_ALREADY_STARTED) {
    DEBUG ((DEBUG_ERROR, "SpiMapDxe: AddMemorySpace failed %r\n", Status));
  }

  Status = gDS->SetMemorySpaceAttributes (SPI3_BASE, SPI3_SIZE, EFI_MEMORY_UC);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "SpiMapDxe: SetMemorySpaceAttributes failed %r\n", Status));
  }

  return EFI_SUCCESS;
}