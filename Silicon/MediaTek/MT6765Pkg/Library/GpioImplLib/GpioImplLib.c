#include <Library/GpioImplLib.h>

//
// MT6765 pinctrl register layout: the set/reset/dir/data/mode banks are the
// same as MT6768, only the pin count differs.
//
MTK_GPIO_PLATFORM_INFO gPlatformInfo = {
  .SetOffset     = 0x4,
  .ResetOffset   = 0x8,
  .DirOffset     = 0x0,
  .DataOutOffset = 0x100,
  .DataInOffset  = 0x200,
  .ModeOffset    = 0x300,
  .MaxPin        = 190,
};
