##
#  MediaTek MT6765 (Helio G25 / Helio P35) SoC package for Mu-Silicium.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  #
  # Timer
  #
  USE_PHYSICAL_TIMER                         = 1

!include SiliciumPkg/SiliciumPkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # ACPI
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemId|"MTK   "
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemTableId|0x202035363736544D
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemRevision|0x6765

  #
  # CPU - LK hands over one core, start the others later.
  #
  gArmPlatformTokenSpaceGuid.PcdCoreCount|8
  gArmPlatformTokenSpaceGuid.PcdClusterCount|2

  #
  # GIC
  #
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x0C000000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x0C100000
  gArmTokenSpaceGuid.PcdGicInterruptInterfaceBase|0x0C100000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorModel|"MediaTek (TM) Helio G25 @ 2.00 GHz"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorPartNumber|"MT6765"

[LibraryClasses]
  #
  # SEC Libraries
  #
  PlatformSecLib|MT6765Pkg/Library/PlatformSecLib/PlatformSecLib.inf

  #
  # Custom Libraries
  #
  GpioImplLib|MT6765Pkg/Library/GpioImplLib/GpioImplLib.inf

  #
  # No MT6765 clock or PMIC driver yet: use the null clock table and the
  # storage library above, which leaves both alone.
  #
  ClockImplLib|MediaTekNullPkg/Library/ClockImplNullLib/ClockImplNullLib.inf
  MsdcImplLib|MT6765Pkg/Library/MsdcImplLib/MsdcImplLib.inf

  #
  # Memory Libraries
  #
  RamManagerLib|MediaTekPkg/Library/RamManagerLib/RamManagerLib.inf

[Components]
  #
  # Custom Drivers
  #
  MediaTekPkg/Drivers/GpioDxe/GpioDxe.inf
  MediaTekPkg/Drivers/ClockDxe/ClockDxe.inf
  MediaTekPkg/Drivers/MsdcDxe/MsdcDxe.inf
