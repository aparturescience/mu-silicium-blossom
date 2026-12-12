/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * MT6765 linear OVL scanout format fix for the Xiaomi blossom panel.
 * Ported from the woablossom port. Register layout/CFMT2 byteswap checked
 * against MiCode dandelion-q-oss: video/mt6765/dispsys/ddp_ovl.c and ddp_info.h
 * (RGBA=swap1, BGRA=swap0).
 */
#ifndef BLOSSOM_WINDOWS_SCANOUT_H
#define BLOSSOM_WINDOWS_SCANOUT_H
#include <Library/IoLib.h>
#include <Library/DebugLib.h>

typedef struct { UINTN Base, Layer; UINT32 Pitch, Con, Sources; } BLOSSOM_SCANOUT;

STATIC inline BOOLEAN BlossomFindScanout (UINT32 Width, UINT32 Height, UINT32 OldPitch,
                                   UINT32 Framebuffer, BLOSSOM_SCANOUT *Found) {
  STATIC CONST UINTN Bases[] = {0x1400b000};
  UINTN Count = 0;
  for (UINTN B = 0; B < 1; B++) {
    UINTN Base = Bases[B];
    if (!(MmioRead32 (Base + 0x0c) & 1)) continue;
    UINT32 Enabled = MmioRead32 (Base + 0x2c);
    for (UINTN L = 0; L < 4; L++) {
      if (!(Enabled & (1U << L))) continue;
      UINTN Offset = L * 0x20;
      UINT32 Con = MmioRead32 (Base + 0x30 + Offset);
      UINT32 Pitch = MmioRead32 (Base + 0x44 + Offset);
      UINT32 Size = MmioRead32 (Base + 0x38 + Offset);
      if (Size != ((Height << 16) | Width) || MmioRead32 (Base + 0x3c + Offset) ||
          !Framebuffer || MmioRead32 (Base + 0xf40 + Offset) != Framebuffer ||
          ((Pitch & 0xffff) != OldPitch && (Pitch & 0xffff) != Width * 4) ||
          (Con & 0x30000600U) ||
          ((Con & 0xf000U) != 0x2000U && (Con & 0xf000U) != 0x3000U)) continue;
      /* Only known 32-bit, non-flipped memory sources at the actual FB PA. */
      if (Con & ((1U << 25) | (1U << 23))) continue;
      *Found = (BLOSSOM_SCANOUT){Base, L, Pitch, Con, Enabled}; Count++;
    }
  }
  return Count == 1;
}

#ifdef BLOSSOM_CONFIGURE_SCANOUT
#include <Library/TimerLib.h>
STATIC EFI_STATUS BlossomConfigureScanout (UINT32 Width, UINT32 Height, UINT32 OldPitch, UINT32 Framebuffer) {
  BLOSSOM_SCANOUT Surface;
  if (!Width || !Height ||
      !BlossomFindScanout (Width, Height, OldPitch, Framebuffer, &Surface)) return EFI_UNSUPPORTED;
  UINTN Offset = Surface.Layer * 0x20;
  /* BGRX ignores the reserved byte. Disable per-pixel alpha, not just R/B swap.
     Do not change the pitch: the firmware console draws at the LK stride, so a
     pitch change would shear the boot text. */
  UINT32 Con = (Surface.Con & ~((1U << 24) | (0xfU << 12) | (1U << 8))) | 0x2000;
  DEBUG ((EFI_D_ERROR,
          "BlossomScanout: base %lx layer %lu pitch %x con %x -> con %x size %x\n",
          Surface.Base, Surface.Layer, Surface.Pitch, Surface.Con, Con,
          MmioRead32 (Surface.Base + 0x38 + Offset)));
  if (Con == Surface.Con) return EFI_SUCCESS;
  MmioWrite32 (Surface.Base + 0x30 + Offset, Con);
  MicroSecondDelay (30000);
  if (MmioRead32 (Surface.Base + 0x30 + Offset) != Con) {
    MmioWrite32 (Surface.Base + 0x30 + Offset, Surface.Con);
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}
#endif
#endif
