# blossom - Xiaomi Redmi 9A / 9A Sport / Redmi 9i (MT6765)

Mu-Silicium platform for the Redmi 9A family, laid out like `lancelotPkg`.

> **RAM:** This UEFI assumes a Redmi 9A with 2 GB of RAM. It has not been
> tested on other RAM configurations.

## Build

Start from a fresh clone. The submodules are needed. The build applies the
Mu_Basecore patches from `Resources/MuPatches` automatically.

```sh
git clone --recursive https://github.com/aparturescience/mu-silicium-blossom.git
cd mu-silicium-blossom
./setup_env.sh -p apt
python3 build_uefi.py -d blossom -r DEBUG
```

`Resources/MuPatches/Clear-Screen.patch` carries the ClearScreen fix, so the
tree builds against the public `microsoft/mu_basecore` commit.

Outputs:

- `Build/blossomPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd` - the 2 MiB firmware.
- `Mu-blossom.img` - BootShim + firmware + device tree + ramdisk, ready for
  `fastboot boot Mu-blossom.img`.

The FD base is `0x50000000` (`Resources/Configs/blossom.toml`); BootShim copies
the firmware there before it jumps to it.

## What is in this port

- `SiliciumPkg/Sec` for the boot path (the old EDK II `PrePi` is gone).
- `MediaTekPkg` GPIO and MSDC drivers, `SiliciumPkg` RAM manager, SMBIOS,
  keypad and BDS.
- `MT6765Pkg/Library/PlatformSecLib` - watchdog off, display OVL constant
  blending on.
- `MT6765Pkg/Library/GpioImplLib` - MT6765 pinctrl register layout, 190 pins.
- `MT6765Pkg/Library/MsdcImplLib` - eMMC/SD host setup for MT6765.
- `blossomPkg/Library/MemoryMapLib` - 2 GiB DDR map, HLOS split around the MTK,
  ATF and display carve-outs, plus the register windows the drivers look up by
  name.
- `blossomPkg/Drivers/SimpleFbDxe` and `FrameBufferSerialPortLib` - the LK
  framebuffer at `0x7EC50000`, 720x1600, 2944-byte line stride.
- `blossomPkg/Library/KeypadDeviceLib` - volume up/down on GPIO 92/93, power
  key on the PMIC.

## What does not work yet

- **No MT6357 PMIC driver.** `MediaTekPkg` only has MT6358/MT6328. The PMIC
  drivers are left out of the FV, so the PMIC protocol is absent: there is no
  power-key input, and `MsdcImplLib` does not touch the eMMC regulator (LK
  leaves it on).
- **No MT6765 clock driver.** The null clock table is used, so `MsdcImplLib`
  reports a fixed 200 MHz source clock and does not program any gate. Storage
  depends on the clocks LK set up.
- **ACPI tables are MT6768-derived.** blossom now ships the MT6768 table set
  (APIC/GTDT/FACP/DSDT) so the ACPI self-test passes, but they have not been
  validated for MT6765 and the DSDT describes eight cores.
- **One core.** `PcdCoreCount` is 1, as in the EDK II build that boots on this
  phone.
- **Storage works on device, on 1 data line.** MSDC0 reads back CFG 0x0200019B
  (clock stable, 50 MHz) and TOP_CTRL 0x0000A000. Block 0 reads with
  EFI_SUCCESS and its MBR signature is 55 aa, and the page counts 46 block IO
  handles. SDC_CFG was 0x07080000, so the bus was 1 bit. `CardSetBusMode` now
  switches the eMMC to 8 data lines and falls back to 1 bit if the switch or
  the status check fails. On device SDC_CFG then reads 0x070A0000, so bits
  16-17 (bus width) are 2, and block 0 still reads with MBR 55 aa.
- **Keys work on device.** Volume up/down move the selection and the power key
  selects an item. The driver polls every 10 ms, accepts a key after two
  samples and drops a duplicate across one poll, so a press moves the menu
  without the delay that the old 20 ms / three sample / five poll window had.
- **No shell in this build.** The menu has no exit-to-shell item.
- **BlossomMenu.uni STR_MODULE_ABSTRACT not picked up (cosmetic).**

## Status

The image boots on the phone. The panel shows the console and the boot logo.
The Blossom test menu is the platform boot option, so BDS opens it instead of
shutting down. The redraw-under bug is fixed: ClearScreen now clears the
framebuffer. The OVL color format is now set to BGRX with per-pixel alpha off,
ported from woablossom. The pitch stays at the LK 2944 stride because
the firmware console paints with that stride. The display carve-out is
now mapped uncached, so Windows writes reach the panel without a cache
flush. The latest image md5 is db4377e70add34b74a59d6d81a79ed21.
Device self-test reports 11 passed, 0 failed.

Working (device-proven or reported):
- Boot to the Blossom test menu.
- Console text and boot logo on the panel.
- ClearScreen clears the framebuffer (redraw-under bug fixed).
- ACPI self-test passes.
- eMMC block reads: block 0 returns the MBR signature 55 aa.
- 8-line eMMC bus: SDC_CFG bus width field reads 2.
- Console top offset 48 px: the first text line is clear of the camera hole.
- Console scrolling at the last text line: the text moves up one row and still
  starts below the camera hole.
- Read-only file browser on the Files page: walks the FAT volumes, opens
  folders, shows the first 128 bytes of a file as hex.
- System page measures the CPU clock with PMCCNTR_EL0 and shows the core count.
- ACPI MADT now enables all 8 cores; SMBIOS reports 8 cores (PcdCoreCount 8).
- System page probes PSCI (SMC PSCI_VERSION) to check multi-core bring-up support.
- Touch menu page probes the Novatek touch controller on SPI3 (0x11013000).
