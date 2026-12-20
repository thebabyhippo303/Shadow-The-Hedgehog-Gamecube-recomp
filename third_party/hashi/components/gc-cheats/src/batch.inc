// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
// RT-gcncrypt-0003. Validate text before publishing any decoded output.
static int decrypt_lines(char (*lines)[14], int count, u32 *out, int *verified) {
  if (verified) *verified = 0;
  if (count <= 0) return 0;
  if (!lines || !out || (size_t)count > SIZE_MAX / (2 * sizeof(u32))) return -1;
  const size_t word_count = (size_t)count * 2;
  u32 *decoded = malloc(word_count * sizeof *decoded);
  if (!decoded) return -1;
  for (int line = 0; line < count; ++line) {
    if (!nc_ar_unpack(lines[line], decoded + (size_t)line * 2)) {
      free(decoded);
      return -(line + 1);
    }
  }
  for (int line = 0; line < count; ++line)
    nc_ar_decrypt_pair(decoded + (size_t)line * 2);

  const unsigned expected = decoded[0] >> 28;
  decoded[0] &= UINT32_C(0x0fffffff);
  const unsigned crc = nc_ar_crc(decoded, word_count);
  const unsigned check = (crc ^ (crc >> 4) ^ (crc >> 8) ^ (crc >> 12)) & 15;
  const int matched = check == expected;
  const size_t skip = matched ? 2 : 0;
  memcpy(out, decoded + skip, (word_count - skip) * sizeof *out);
  free(decoded);
  if (verified) *verified = matched;
  return count - matched;
}
