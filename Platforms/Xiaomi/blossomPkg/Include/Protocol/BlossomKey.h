/** @file
  Direct key readout for the Blossom button driver.

  ConSplitter only aggregates a console input producer whose device path is in
  the ConIn variable, and BDS only fills that variable for handles carrying the
  MTK keypad GUID. To keep the menu navigable even if that plumbing fails, the
  driver also publishes this small protocol and the menu polls it directly,
  using ConIn only as a second source (USB keyboard, serial console).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef BLOSSOM_KEY_PROTOCOL_H_
#define BLOSSOM_KEY_PROTOCOL_H_

#include <Uefi.h>

#define BLOSSOM_KEY_PROTOCOL_GUID \
  { 0x2f6a91c4, 0x7d38, 0x4e55, { 0x9b, 0x0a, 0x4c, 0x61, 0x8f, 0x22, 0x5d, 0x37 } }

typedef struct _BLOSSOM_KEY_PROTOCOL BLOSSOM_KEY_PROTOCOL;

/**
  Return the next queued key without waiting.

  @param[in]  This  The protocol instance.
  @param[out] Key   Receives the key.

  @retval EFI_SUCCESS    A key was returned.
  @retval EFI_NOT_READY  Nothing is queued.
**/
typedef
EFI_STATUS
(EFIAPI *BLOSSOM_KEY_READ_KEY)(
  IN  BLOSSOM_KEY_PROTOCOL  *This,
  OUT EFI_INPUT_KEY         *Key
  );

/**
  Sample the buttons immediately. Lets a caller that is not driven by timer
  events (a menu redraw loop, say) stay responsive.

  @param[in] This  The protocol instance.
**/
typedef
VOID
(EFIAPI *BLOSSOM_KEY_POLL)(
  IN BLOSSOM_KEY_PROTOCOL  *This
  );

struct _BLOSSOM_KEY_PROTOCOL {
  BLOSSOM_KEY_READ_KEY    ReadKey;
  BLOSSOM_KEY_POLL        Poll;
};

#endif
