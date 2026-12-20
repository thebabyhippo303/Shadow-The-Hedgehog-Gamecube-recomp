// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
#include "hashi/gc_dev.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
  /* DTK silence frame stays zero */
  HashiDtkHistory h = {0, 0, 0, 0};
  uint8_t frame[32];
  int16_t out[56];
  memset(frame, 0, sizeof frame);
  hashi_dtk_decode(&h, frame, out);
  for (int i = 0; i < 56; i++) assert(out[i] == 0);

  /* DTK non-zero frame produces deterministic non-zero output */
  frame[0] = 0x10; /* filter 1, shift 0 */
  frame[1] = 0x10;
  for (int i = 4; i < 32; i++) frame[i] = 0x22;
  HashiDtkHistory h1 = {0, 0, 0, 0}, h2 = {0, 0, 0, 0};
  int16_t out1[56], out2[56];
  hashi_dtk_decode(&h1, frame, out1);
  hashi_dtk_decode(&h2, frame, out2);
  assert(memcmp(out1, out2, sizeof out1) == 0);
  int nonzero = 0;
  for (int i = 0; i < 56; i++) if (out1[i] != 0) nonzero++;
  assert(nonzero > 0);

  /* Memory-card format + checksum + flash id */
  const uint32_t card_bytes = 512u * 1024u;
  uint8_t* card = (uint8_t*)calloc(1, card_bytes);
  assert(card != NULL);
  hashi_mc_format(card, card_bytes, 0x0123456789abcdefULL);

  uint8_t hdr_sum[4];
  hashi_mc_checksum(card, 0x1fc, hdr_sum);
  assert(memcmp(hdr_sum, card + 0x1fc, 4) == 0);

  uint8_t fid[12];
  uint8_t fid_chk = 0;
  hashi_mc_flash_id(card, fid, &fid_chk);
  uint8_t fid2[12], fid_chk2 = 0;
  hashi_mc_flash_id(card, fid2, &fid_chk2);
  assert(memcmp(fid, fid2, sizeof fid) == 0 && fid_chk == fid_chk2);
  free(card);

  /* SRAM defaults (checksum covers bytes 0x0C..0x13, where byte 0x13 = 0x2C) */
  uint8_t sram[64];
  memset(sram, 0xaa, sizeof sram);
  hashi_sram_defaults(sram);
  assert(sram[0x13] == 0x2Cu);
  assert(sram[0] == 0x00u && sram[1] == 0x2Cu);
  assert(sram[2] == 0xFFu && sram[3] == 0xD0u);

  puts("hashi_gc_dev: PASS");
  return 0;
}
