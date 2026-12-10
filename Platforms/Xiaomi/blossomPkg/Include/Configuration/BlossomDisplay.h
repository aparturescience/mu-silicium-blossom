/** @file
  Display carve-out geometry for the Xiaomi blossom family.

  LK reserves this window at the top of the 2 GiB DDR range for the MIPI
  frame buffer. Kept in its own header so drivers can include it without
  dragging in the whole memory map.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _BLOSSOM_DISPLAY_H_
#define _BLOSSOM_DISPLAY_H_

#define BLOSSOM_DISPLAY_RESERVED_BASE 0x7EC50000ULL
#define BLOSSOM_DISPLAY_RESERVED_SIZE 0x013B0000ULL

#endif
