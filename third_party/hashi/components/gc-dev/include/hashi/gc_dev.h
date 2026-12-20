// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
/* GameCube disc-streaming audio and memory-card helpers.
   Portable C11: fixed-width types only, no allocation, no platform calls. */
#ifndef HASHI_GC_DEV_H
#define HASHI_GC_DEV_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Per-stream DTK predictor state. Fill with zeros before the first frame. */
typedef struct { int32_t l1, l2, r1, r2; } HashiDtkHistory;

/* Expand one 32-byte DTK frame into 28 stereo samples.
   The result is interleaved: out[2*i] is left, out[2*i+1] is right. */
void hashi_dtk_decode(HashiDtkHistory *h, const uint8_t frame[32], int16_t out[56]);

/* Memory-card checksum of n bytes (n even), read as big-endian words.
   Writes four bytes: the two sums, each big-endian. */
void hashi_mc_checksum(const uint8_t *p, uint32_t n, uint8_t out[4]);

/* Build a factory card image. size is a multiple of 8 KiB with at least
   five blocks; os_time is the format time in OS ticks. */
void hashi_mc_format(uint8_t *image, uint32_t size, uint64_t os_time);

/* Derive the 12-byte SRAM flash ID, plus its checksum byte, from the
   first 20 bytes of a card header. */
void hashi_mc_flash_id(const uint8_t header[20], uint8_t flash_id[12], uint8_t *checksum);

/* Fill the 64-byte SRAM area of a new console (no RTC prefix). */
void hashi_sram_defaults(uint8_t sram[64]);

#ifdef __cplusplus
}
#endif

#endif
