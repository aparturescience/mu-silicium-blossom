##
#  Mu-Silicium platform for the Xiaomi Redmi 9A family (blossom, MT6765).
#
#  Boot path: LK loads BootShim, BootShim copies this FD to 0x50000000 and
#  jumps to it. SiliciumPkg/Sec builds the HOBs from MemoryMapLib, configures
#  the MMU and hands over to DXE.
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = blossom
  PLATFORM_GUID                  = 5d1c0b7a-6e2f-4a83-9a51-0c7d8e9f1a2b
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/blossomPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = blossomPkg/blossom.fdf

  #
  # The panel framebuffer needs the LK line stride, which the Silicium
  # SimpleFbDxe does not use. blossomPkg/Drivers/SimpleFbDxe does.
  #
  USE_CUSTOM_DISPLAY_DRIVER      = 1

!include MT6765Pkg/MT6765Pkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x40000000

  #
  # Match the reference build that boots WinRE: one core, correct timer freq,
  # and GICC base.
  #
  gArmPlatformTokenSpaceGuid.PcdCoreCount|1
  gArmPlatformTokenSpaceGuid.PcdClusterCount|1
  gArmTokenSpaceGuid.PcdGicInterruptInterfaceBase|0x0C400000

  #
  # UEFI Stack
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0x40C00000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x00040000

  #
  # Arch Timer. ArmTimerDxe registers all four PPIs, so each needs its own
  # GIC number: 0 in two of them makes the second register fail with
  # EFI_ALREADY_STARTED. The counter library uses the non-secure physical
  # timer (PPI 30); the other three are only register slots.
  #
  gArmTokenSpaceGuid.PcdArmArchTimerSecIntrNum|29
  gArmTokenSpaceGuid.PcdArmArchTimerIntrNum|30
  gArmTokenSpaceGuid.PcdArmArchTimerVirtIntrNum|27
  gArmTokenSpaceGuid.PcdArmArchTimerHypIntrNum|26

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Xiaomi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Redmi 9A"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"blossom"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"Redmi_9A_blossom"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"Redmi 9A"

  #
  # Panel framebuffer. LK leaves 720x1600 BGRA8888 at 0x7EC50000 with a
  # 2944-byte line stride (the 720 pixel line is padded to 736 pixels).
  #
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferAddress|0x7EC50000
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferWidth|720
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferHeight|1600
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferVisibleWidth|720
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferVisibleHeight|1600
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferPixelBpp|32
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferStride|2944
  # First text line below the panel top edge, clear of the camera hole.
  gBlossomPkgTokenSpaceGuid.PcdMipiFrameBufferTextTopOffset|48

  #
  # Storage
  #
  gMediaTekPkgTokenSpaceGuid.PcdStorageIsEMMC|TRUE

[PcdsFeatureFlag]
  #
  # Console text is painted by FrameBufferSerialPortLib, which honours the
  # panel stride. ConSplitterDxe asserts when this is FALSE, so keep it TRUE;
  # GraphicsConsoleDxe is left out of the FV instead, and it is the driver
  # that would draw a second, overlapping console through the GOP.
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutGopSupport|TRUE

[LibraryClasses]
  #
  # Memory Libraries
  #
  MemoryMapLib|blossomPkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # Console
  #
  SerialPortLib|blossomPkg/Library/FrameBufferSerialPortLib/FrameBufferSerialPortLib.inf

  #
  # Input Libraries
  #
  KeypadDeviceLib|blossomPkg/Library/KeypadDeviceLib/KeypadDeviceLib.inf

  #
  # Boot option
  #
  PlatformBootOptionsLib|blossomPkg/Library/PlatformBootOptionsLib/PlatformBootOptionsLib.inf

[Components]
  #
  # ACPI Tables (MT6768-derived; unvalidated for MT6765)
  #
  blossom/AcpiTables.inf

  #
  # Display
  #
  blossomPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf

  #
  # Input
  #
  blossomPkg/Drivers/BlossomKeyDxe/BlossomKeyDxe.inf
  blossomPkg/Drivers/SpiMapDxe/SpiMapDxe.inf

  #
  # Test menu: system, storage, keys, self test, and a way into the shell.
  #
  blossomPkg/Application/BlossomMenu/BlossomMenu.inf
