// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
// RT-gcncrypt-0002: standard DES primitives written from NIST FIPS 46-3.
// Public bit tables: https://csrc.nist.gov/files/pubs/fips/46-3/final/docs/fips46-3.pdf
// No precombined S/P tables: each selection is followed by the specified P map.
static const char nc_des_substitution[8][4][17] = {
  { "e4d12fb83a6c5907", "0f74e2d1a6cb9538", "41e8d62bfc973a50", "fc8249175b3ea06d" },
  { "f18e6b34972dc05a", "3d47f28ec01a69b5", "0e7ba4d158c6932f", "d8a13f42b67c05e9" },
  { "a09e63f51dc7b428", "d709346a285ecbf1", "d6498f30b12c5ae7", "1ad069874fe3b52c" },
  { "7de3069a1285bc4f", "d8b56f03472c1ae9", "a690cb7df13e5284", "3f06a1d8945bc72e" },
  { "2c417ab6853fd0e9", "eb2c47d150fa3986", "421bad78f9c5630e", "b8c71e2d6f09a453" },
  { "c1af92680d34e75b", "af427c9561de0b38", "9ef528c3704a1db6", "432c95fabe17608d" },
  { "4b2ef08d3c975a61", "d0b7491ae35c2f86", "14bdc37eaf680592", "6bd814a7950fe23c" },
  { "d2846fb1a93e50c7", "1fd8a374c56b0e92", "7b419ce206adf358", "21e74a8dfc90356b" },
};

static inline uint64_t nc_des_select(uint64_t input, unsigned width,
                                      const u8 *positions, unsigned count) {
  uint64_t selected = 0;
  for (unsigned bit = 0; bit < count; ++bit)
    selected = (selected << 1) | ((input >> (width - positions[bit])) & 1);
  return selected;
}

static inline unsigned nc_des_ip_source(unsigned bit) {
  const unsigned row = bit / 8;
  return (row < 4 ? 58 + 2 * row : 57 + 2 * (row - 4)) - 8 * (bit % 8);
}

static inline uint64_t nc_des_permute(uint64_t input, int inverse) {
  uint64_t result = 0;
  for (unsigned bit = 0; bit < 64; ++bit) {
    const unsigned source = nc_des_ip_source(bit);
    if (inverse)
      result |= ((input >> (63 - bit)) & 1) << (64 - source);
    else
      result = (result << 1) | ((input >> (64 - source)) & 1);
  }
  return result;
}

static inline void nc_des_schedule(uint64_t key, uint64_t rounds[16]) {
  static const u8 remove_parity[] = {
    57,49,41,33,25,17,9, 1,58,50,42,34,26,18,
    10,2,59,51,43,35,27, 19,11,3,60,52,44,36,
    63,55,47,39,31,23,15, 7,62,54,46,38,30,22,
    14,6,61,53,45,37,29, 21,13,5,28,20,12,4
  };
  static const u8 choose_round[] = {
    14,17,11,24,1,5, 3,28,15,6,21,10, 23,19,12,4,26,8, 16,7,27,20,13,2,
    41,52,31,37,47,55, 30,40,51,45,33,48, 44,49,39,56,34,53, 46,42,50,36,29,32
  };
  const uint64_t selected = nc_des_select(key, 64, remove_parity, 56);
  u32 halves[2] = {(u32)(selected >> 28), (u32)(selected & UINT32_C(0x0fffffff))};
  for (unsigned round = 0; round < 16; ++round) {
    const unsigned distance = round == 0 || round == 1 || round == 8 || round == 15 ? 1 : 2;
    for (unsigned half = 0; half < 2; ++half)
      halves[half] = ((halves[half] << distance) | (halves[half] >> (28 - distance))) & UINT32_C(0x0fffffff);
    rounds[round] = nc_des_select(((uint64_t)halves[0] << 28) | halves[1], 56, choose_round, 48);
  }
}

static inline u32 nc_des_round(u32 right, uint64_t key) {
  static const u8 rearrange[] = {
    16,7,20,21, 29,12,28,17, 1,15,23,26, 5,18,31,10,
    2,8,24,14, 32,27,3,9, 19,13,30,6, 22,11,4,25
  };
  u32 substituted = 0;
  for (unsigned box = 0; box < 8; ++box) {
    unsigned group = 0;
    for (unsigned bit = 0; bit < 6; ++bit) {
      const unsigned from_msb = (4 * box + bit + 31) % 32;
      group = (group << 1) | ((right >> (31 - from_msb)) & 1);
    }
    group ^= (unsigned)((key >> (42 - 6 * box)) & 63);
    const unsigned row = ((group >> 4) & 2) | (group & 1);
    const unsigned column = (group >> 1) & 15;
    const char digit = nc_des_substitution[box][row][column];
    const unsigned nibble = digit <= '9' ? (unsigned)(digit - '0') : (unsigned)(digit - 'a' + 10);
    substituted = (substituted << 4) | nibble;
  }
  return (u32)nc_des_select(substituted, 32, rearrange, 32);
}

static inline uint64_t nc_des_apply(uint64_t input, const uint64_t rounds[16], int decrypt) {
  const uint64_t permuted = nc_des_permute(input, 0);
  u32 halves[2] = {(u32)(permuted >> 32), (u32)permuted};
  for (unsigned round = 0; round < 16; ++round) {
    const u32 next = halves[0] ^ nc_des_round(halves[1], rounds[decrypt ? 15 - round : round]);
    halves[0] = halves[1];
    halves[1] = next;
  }
  return nc_des_permute(((uint64_t)halves[1] << 32) | halves[0], 1);
}

// Character and parity rules from the redacted AR-format card; no locale state.
static inline int nc_ar_symbol(unsigned char character) {
  static const char symbols[] = "0123456789ABCDEFGHJKMNPQRTUVWXYZ";
  if (character >= 'a' && character <= 'z')
    character = (unsigned char)(character - 'a' + 'A');
  if (character == 'I' || character == 'L') character = '1';
  if (character == 'O') character = '0';
  if (character == 'S') character = '5';
  for (unsigned index = 0; index < 32; ++index)
    if (character == (unsigned char)symbols[index]) return (int)index;
  return -1;
}

static inline int nc_ar_unpack(const char line[14], u32 words[2]) {
  uint64_t packed = 0;
  unsigned parity = 0;
  for (unsigned character = 0; character < 13; ++character) {
    const int symbol = nc_ar_symbol((unsigned char)line[character]);
    if (symbol < 0) return 0;
    if (character != 12)
      packed = (packed << 5) | (unsigned)symbol;
    else {
      packed = (packed << 4) | ((unsigned)symbol >> 1);
      parity = (unsigned)symbol & 1;
    }
  }
  uint64_t parity_check = packed;
  parity_check ^= parity_check >> 32;
  parity_check ^= parity_check >> 16;
  parity_check ^= parity_check >> 8;
  parity_check ^= parity_check >> 4;
  parity_check ^= parity_check >> 2;
  parity_check ^= parity_check >> 1;
  if ((parity_check & 1) != parity) return 0;
  words[0] = (u32)(packed >> 32); words[1] = (u32)packed;
  return 1;
}

// AR key and byte ordering: measured compatibility facts supplied by Claude.
static inline u32 nc_reverse_bytes(u32 word) {
  return (word >> 24) | ((word >> 8) & UINT32_C(0x0000ff00)) |
         ((word << 8) & UINT32_C(0x00ff0000)) | (word << 24);
}

static inline void nc_ar_decrypt_pair(u32 words[2]) {
  static uint64_t key_rounds[16];
  static int initialized;
  if (!initialized) {
    nc_des_schedule(UINT64_C(0x341c849efda4b67b), key_rounds);
    initialized = 1;
  }
  const uint64_t ciphertext = ((uint64_t)nc_reverse_bytes(words[0]) << 32) |
                              nc_reverse_bytes(words[1]);
  const uint64_t plaintext = nc_des_apply(ciphertext, key_rounds, 1);
  words[0] = nc_reverse_bytes((u32)(plaintext >> 32));
  words[1] = nc_reverse_bytes((u32)plaintext);
}

static inline u16 nc_crc_byte(u16 crc, u8 byte) {
  crc ^= byte;
  for (unsigned bit = 0; bit < 8; ++bit)
    crc = (u16)((crc >> 1) ^ ((crc & 1) ? 0x8408 : 0));
  return crc;
}

static inline u16 nc_ar_crc(const u32 *words, size_t count) {
  u16 crc = 0;
  for (size_t word = 0; word < count; ++word)
    for (unsigned byte = 0; byte < 4; ++byte)
      crc = nc_crc_byte(crc, (u8)(words[word] >> (byte * 8)));
  return crc;
}
