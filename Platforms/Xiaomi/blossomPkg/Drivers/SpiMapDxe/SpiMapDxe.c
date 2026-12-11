#include <Uefi.h>
#include <Pi/PiDxeCis.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/ArmLib.h>
#include <Library/ArmMmuLib.h>

#define SPI3_BASE  0x11013000UL
#define SPI3_SIZE  0x1000
#define INFRACFG_BASE  0x10001000UL
#define INFRACFG_SIZE  0x1000
#define TOPCKGEN_BASE  0x10000000UL
#define TOPCKGEN_SIZE  0x1000

EFI_STATUS
EFIAPI
SpiMapDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS Status;

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, SPI3_BASE, SPI3_SIZE, 0xF);
  DEBUG ((DEBUG_ERROR, "SpiMapDxe: AddMemorySpace SPI3 = %r\n", Status));
  Status = ArmSetMemoryAttributes (SPI3_BASE, SPI3_SIZE, ARM_MEMORY_REGION_ATTRIBUTE_DEVICE, 0);
  DEBUG ((DEBUG_ERROR, "SpiMapDxe: ArmSetMemoryAttributes SPI3 = %r\n", Status));
  Status = gDS->SetMemorySpaceAttributes (SPI3_BASE, SPI3_SIZE, EFI_MEMORY_UC);
  DEBUG ((DEBUG_ERROR, "SpiMapDxe: SetMemorySpaceAttributes SPI3 = %r\n", Status));

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, INFRACFG_BASE, INFRACFG_SIZE, 0xF);
  if (EFI_ERROR (Status) && Status != EFI_ALREADY_STARTED) {
    DEBUG ((DEBUG_ERROR, "SpiMapDxe: AddMemorySpace infracfg failed %r\n", Status));
  }
  ArmSetMemoryAttributes (INFRACFG_BASE, INFRACFG_SIZE, ARM_MEMORY_REGION_ATTRIBUTE_DEVICE, 0);
  gDS->SetMemorySpaceAttributes (INFRACFG_BASE, INFRACFG_SIZE, EFI_MEMORY_UC);

  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, TOPCKGEN_BASE, TOPCKGEN_SIZE, 0xF);
  if (EFI_ERROR (Status) && Status != EFI_ALREADY_STARTED) {
    DEBUG ((DEBUG_ERROR, "SpiMapDxe: AddMemorySpace topckgen failed %r\n", Status));
  }
  ArmSetMemoryAttributes (TOPCKGEN_BASE, TOPCKGEN_SIZE, ARM_MEMORY_REGION_ATTRIBUTE_DEVICE, 0);
  gDS->SetMemorySpaceAttributes (TOPCKGEN_BASE, TOPCKGEN_SIZE, EFI_MEMORY_UC);

  // Map spi_common block (0x14002000).
  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, 0x14002000UL, 0x1000, 0xF);
  if (EFI_ERROR (Status) && Status != EFI_ALREADY_STARTED) {
    DEBUG ((DEBUG_ERROR, "SpiMapDxe: AddMemorySpace spi_common failed %r\n", Status));
  }
  ArmSetMemoryAttributes (0x14002000UL, 0x1000, ARM_MEMORY_REGION_ATTRIBUTE_DEVICE, 0);
  gDS->SetMemorySpaceAttributes (0x14002000UL, 0x1000, EFI_MEMORY_UC);

  return EFI_SUCCESS;
}
