#include <Uefi.h>

#include <Library/MsdcImplLib.h>

//
// MSDC0/MSDC1 source clock. LK has already brought the eMMC/SD card up and
// leaves the source clocks running, so this value only has to be an upper
// bound: MsdcDxe divides it down and the card runs slower, never faster.
//
#define MSDC_SOURCE_CLOCK_HZ  200000000U

MSDC_PLATFORM_INFO gPlatformInfo = {
  .NumberOfHosts  = 2,
  .UseTop         = TRUE,
  .MsdcPadTuneReg = 0xf0,
  .TuningStep     = {32, 64},
  .AsyncFifo      = TRUE,
  .BusyCheck      = TRUE,
  .StopClkFix     = TRUE,
  .EnhanceRx      = TRUE
};

VOID
GetSourceClockRate (
  UINT32 Index,
  UINTN *Hz)
{
  if (Hz != NULL) {
    *Hz = MSDC_SOURCE_CLOCK_HZ;
  }
}

//
// There is no MT6765 clock driver yet (the MT6768 clock table does not
// describe the MT6765 gates), so the source and gate clocks are left as LK
// programmed them.
//
VOID
SourceClockControl (
  UINT32 Index,
  BOOLEAN Enable)
{
}

VOID
ClockControl (
  UINT32 Index,
  BOOLEAN Enable)
{
}

//
// No MT6357 PMIC driver yet. LK leaves the eMMC regulator enabled, which is
// what the device boots from, so the firmware must not touch it.
//
VOID
PowerControl (
  UINT32 Index,
  BOOLEAN Enable)
{
}

//
// LK muxes the eMMC/SD pads. Re-muxing them with the MT6768 pin numbers would
// drive the wrong pads on this SoC.
//
VOID
InitGpio (
  UINT32 Index)
{
}

RETURN_STATUS
EFIAPI
MsdcLibConstructor (VOID)
{
  return RETURN_SUCCESS;
}
