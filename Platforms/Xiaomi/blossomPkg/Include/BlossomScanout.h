/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * MT6765 linear OVL scanout for the Xiaomi blossom panel.
 * Ported from the woablossom port. Register layout/CFMT2 byteswap checked
 * against MiCode dandelion-q-oss: video/mt6765/dispsys/ddp_ovl.c and ddp_info.h
 * (RGBA=swap1, BGRA=swap0).
 */
#ifndef BLOSSOM_WINDOWS_SCANOUT_H
#define BLOSSOM_WINDOWS_SCANOUT_H
#include <Library/IoLib.h>

typedef struct { UINTN Base, Layer; UINT32 Pitch, Con, Sources; } BLOSSOM_SCANOUT;

STATIC inline BOOLEAN BlossomFindScanout (UINT32 Width, UINT32 Height, UINT32 OldPitch,
                                   UINT32 Framebuffer, BLOSSOM_SCANOUT *Found) {
  STATIC CONST UINTN Bases[] = {0x1400b000, 0x1400c000};
  UINTN Count = 0;
  for (UINTN B = 0; B < 2; B++) {
    UINTN Base = Bases[B];
    if (!(MmioRead32 (Base + 0x0c) & 1)) continue;
    UINT32 Enabled = MmioRead32 (Base + 0x2c);
    for (UINTN L = 0; L < (B ? 2 : 4); L++) {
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

STATIC inline UINTN BlossomScanoutStride (UINT32 Width, UINT32 Height, UINT32 OldPitch, UINT32 Framebuffer) {
  BLOSSOM_SCANOUT Surface;
  return BlossomFindScanout (Width, Height, OldPitch, Framebuffer, &Surface) ? (Surface.Pitch & 0xffff) / 4 : OldPitch / 4;
}

#ifdef BLOSSOM_CONFIGURE_SCANOUT
#include <Library/TimerLib.h>
STATIC EFI_STATUS BlossomConfigureScanout (UINT32 Width, UINT32 Height, UINT32 OldPitch, UINT32 Framebuffer) {
  BLOSSOM_SCANOUT Surface;
  if (!Width || !Height || Width * 4 > 0xffff || (Width * 4) % 16 ||
      !BlossomFindScanout (Width, Height, OldPitch, Framebuffer, &Surface)) return EFI_UNSUPPORTED;
  UINTN Offset = Surface.Layer * 0x20;
  UINT32 Pitch = (Surface.Pitch & 0xffff0000U) | (Width * 4);
  /* BGRX ignores the reserved byte. Disable per-pixel alpha, not just R/B swap. */
  UINT32 Con = (Surface.Con & ~((1U << 24) | (0xfU << 12) | (1U << 8))) | 0x2000;
  UINT32 Sources = (Surface.Sources & ~0xfU) | (1U << Surface.Layer);
  MmioWrite32 (Surface.Base + 0x44 + Offset, Pitch);
  MmioWrite32 (Surface.Base + 0x30 + Offset, Con);
  if (Sources != Surface.Sources) MmioWrite32 (Surface.Base + 0x2c, Sources);
  MicroSecondDelay (30000);
  if (MmioRead32 (Surface.Base + 0x44 + Offset) != Pitch ||
      MmioRead32 (Surface.Base + 0x30 + Offset) != Con ||
      MmioRead32 (Surface.Base + 0x2c) != Sources) {
    MmioWrite32 (Surface.Base + 0x44 + Offset, Surface.Pitch);
    MmioWrite32 (Surface.Base + 0x30 + Offset, Surface.Con);
    if (Sources != Surface.Sources) MmioWrite32 (Surface.Base + 0x2c, Surface.Sources);
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}
#endif
#endif
