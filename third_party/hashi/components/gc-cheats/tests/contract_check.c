// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
// Compile the exact implementation once, with access to its internal contracts.
#include "../src/gc_cheats.c"
#include <assert.h>

static void des_contract(void) {
  uint64_t rounds[16];
  nc_des_schedule(UINT64_C(0x133457799bbcdff1), rounds);
  assert(nc_des_apply(UINT64_C(0x0123456789abcdef), rounds, 0) == UINT64_C(0x85e813540f0ab405));
  assert(nc_des_apply(UINT64_C(0x85e813540f0ab405), rounds, 1) == UINT64_C(0x0123456789abcdef));
  nc_des_schedule(0, rounds);
  assert(nc_des_apply(0, rounds, 0) == UINT64_C(0x8ca64de9c1b123a7));
  uint64_t value = UINT64_C(0x93ca7518bd0e4f26);
  for (unsigned trial = 0; trial < 128; ++trial) {
    value = value * UINT64_C(6364136223846793005) + 1;
    assert(nc_des_permute(nc_des_permute(value, 0), 1) == value);
    nc_des_schedule(value, rounds);
    const uint64_t encrypted = nc_des_apply(~value, rounds, 0);
    assert(nc_des_apply(encrypted, rounds, 1) == ~value);
  }
}

static void symbol_contract(void) {
  u32 words[2] = {0, 0};
  assert(nc_ar_symbol('i') == 1 && nc_ar_symbol('L') == 1);
  assert(nc_ar_symbol('o') == 0 && nc_ar_symbol('s') == 5);
  assert(nc_ar_symbol('!') == -1 && nc_ar_symbol(0) == -1);
  assert(nc_ar_unpack("0000000000000", words));
  assert(words[0] == 0 && words[1] == 0);
  assert(nc_ar_unpack("ZZZZZZZZZZZZY", words));
  assert(words[0] == UINT32_MAX && words[1] == UINT32_MAX);
  assert(!nc_ar_unpack("0000000000001", words));
  const char short_line[14] = "000000000000";
  assert(!nc_ar_unpack(short_line, words));
  assert(!nc_ar_unpack("000000000000!", words));
}

static void encrypted_contract(void) {
  static const struct { char line[14]; u32 packed[2], raw[2]; } vectors[] = {
    {"X4DK9RNKWQ7M1", {0xe91b34e2,0xb3e5cf40}, {0xb68e72ed,0x08000000}},
    {"357ZTHDWJJ0DH", {0x194ffcc5,0xbc9480d8}, {0x423dc3c0,0x0e370001}},
    {"ENX1V4D66HTZT", {0x757a1d91,0xa63473fc}, {0xa68e0e27,0x08000000}},
    {"AKXE9MQVDDD9E", {0x54fae4d2,0xfb6b5a97}, {0x00000000,0x8438aebc}},
    {"D3MTMEV3U467C", {0x68e99a3b,0x63d10c76}, {0x00000002,0x00130010}}
  };
  for (unsigned i = 0; i < sizeof vectors / sizeof vectors[0]; ++i) {
    u32 words[2]; assert(nc_ar_unpack(vectors[i].line, words));
    assert(memcmp(words, vectors[i].packed, sizeof words) == 0);
    nc_ar_decrypt_pair(words);
    assert(memcmp(words, vectors[i].raw, sizeof words) == 0);
  }
  u16 crc = 0;
  for (unsigned i = 0; i < 9; ++i) crc = nc_crc_byte(crc, (u8)"123456789"[i]);
  assert(crc == 0x2189);
  const u32 first_crc[] = {0x068e72ed,0x08000000,0x423dc3c0,0x0e370001};
  const u32 second_crc[] = {0x068e0e27,0x08000000,0,0x8438aebc,2,0x00130010};
  assert(nc_ar_crc(first_crc, 4) == 0x8223);
  assert(nc_ar_crc(second_crc, 6) == 0x622c);

  char lines[3][14] = {"X4DK9RNKWQ7M1", "357ZTHDWJJ0DH", ""};
  u32 output[6] = {0}; int verified = -1;
  assert(decrypt_lines(lines, 2, output, &verified) == 1 && verified == 1);
  assert(output[0] == 0x423dc3c0 && output[1] == 0x0e370001);
  strcpy(lines[0], "ENX1V4D66HTZT"); strcpy(lines[1], "AKXE9MQVDDD9E"); strcpy(lines[2], "D3MTMEV3U467C");
  assert(decrypt_lines(lines, 3, output, &verified) == 2 && verified == 1);
  assert(output[0] == 0 && output[1] == 0x8438aebc && output[2] == 2 && output[3] == 0x00130010);
  static const struct { char first[14], second[14]; u32 address, value; } batches[] = {
    {"MN331RA61H6QB", "WFBC5XCWCXGFF", 0x423b1e40,0x00784416},
    {"U0KGZUPTXNHXH", "ATC3NB8QCF7EQ", 0x0038b37f,0x00000063},
    {"39QWF2DVY28EX", "J4ZU8U39YHWNG", 0x0438b4fc,0x00000001},
    {"VNM5RVJ2UETKY", "P32BBVGUC9G3P", 0x0038b47f,0x000000ff},
    {"JJC3X1VCNTY5E", "XR3DZF30XHBHP", 0x043477a4,0x3fe38e39}
  };
  for (unsigned batch = 0; batch < sizeof batches / sizeof batches[0]; ++batch) {
    strcpy(lines[0], batches[batch].first); strcpy(lines[1], batches[batch].second);
    assert(decrypt_lines(lines, 2, output, &verified) == 1 && verified == 1);
    assert(output[0] == batches[batch].address && output[1] == batches[batch].value);
  }
  strcpy(lines[0], "x4dk9rnkwq7mI"); strcpy(lines[1], "357zthdwjjOdh");
  assert(decrypt_lines(lines, 2, output, &verified) == 1 && verified == 1);
  assert(output[0] == 0x423dc3c0 && output[1] == 0x0e370001);
  lines[0][12] = 'L';
  assert(decrypt_lines(lines, 2, output, &verified) == 1 && verified == 1);
  lines[0][12] = 'O'; assert(decrypt_lines(lines, 2, output, &verified) == -1 && verified == 0);
  lines[0][12] = 'S'; assert(decrypt_lines(lines, 2, output, &verified) == -1 && verified == 0);
  strcpy(lines[0], "X4DK9RNKWQ7M1"); strcpy(lines[1], "357ZTHDWJJ0DC");
  assert(decrypt_lines(lines, 2, output, &verified) == 2 && verified == 0);
  assert(output[0] == 0x068e72ed && output[1] == 0x08000000 && output[2] == 0xbae57d0c && output[3] == 0x5da1cc97);
  strcpy(lines[0], "357ZTHDWJJ0DH");
  assert(decrypt_lines(lines, 1, output, &verified) == 1 && verified == 0);
  assert(output[0] == 0x023dc3c0 && output[1] == 0x0e370001);
  strcpy(lines[0], "X4DK9RNKWQ7M1"); strcpy(lines[1], "357ZTHDWJJ0D@");
  assert(decrypt_lines(lines, 2, output, &verified) == -2 && verified == 0);
  lines[1][2] = 0; assert(decrypt_lines(lines, 2, output, &verified) == -2);
  assert(decrypt_lines(lines, 0, output, &verified) == 0 && verified == 0);
}

static u8 test_ram[4096];
static Cheat engine(u32 *words, int count) {
  Cheat cheat = {0};
  memset(test_ram, 0, sizeof test_ram);
  M = (HashiCheatMem){0}; M.ram = test_ram; M.ram_size = sizeof test_ram;
  cheat.n = count; cheat.ops = words;
  snprintf(cheat.name, sizeof cheat.name, "contract");
  snprintf(cheat.status, sizeof cheat.status, "ok");
  return cheat;
}

static void fill_contract(void) {
  for (unsigned width = 0; width < 3; ++width) {
    u32 words[] = {0, UINT32_C(0x80000300) | (width << 25),
                   UINT32_C(0xffff00ff), UINT32_C(0xff030001)};
    Cheat c = engine(words, 2);
    assert(run_one(&c));
    const unsigned size = 1u << width;
    const u32 mask = width == 0 ? 255 : width == 1 ? 65535 : UINT32_MAX;
    for (unsigned item = 0; item < 3; ++item)
      assert(rd(UINT32_C(0x80000300) + item * size, (int)size) == ((UINT32_C(0xffff00ff) - item) & mask));
    assert(c.applied == 3);
    words[3] = UINT32_C(0x0103ffff);
    c = engine(words, 2);
    assert(run_one(&c));
    for (unsigned item = 0; item < 3; ++item)
      assert(rd(UINT32_C(0x80000300) - item * size, (int)size) == ((UINT32_C(0xffff00ff) + item) & mask));
    assert(c.applied == 3);
    words[3] = UINT32_C(0x01000001);
    c = engine(words, 2);
    assert(run_one(&c) && c.applied == 0);
  }
}

static void store_word(unsigned at, u32 value) {
  test_ram[at] = (u8)(value >> 24); test_ram[at + 1] = (u8)(value >> 16);
  test_ram[at + 2] = (u8)(value >> 8); test_ram[at + 3] = (u8)value;
}

static void copy_contract(void) {
  u32 words[] = {0, UINT32_C(0x86000300), UINT32_C(0x00000100), 4};
  Cheat c = engine(words, 2);
  for (unsigned i = 0; i < 4; ++i) test_ram[0x100 + i] = (u8)(i + 10);
  assert(run_one(&c) && c.applied == 4);
  assert(memcmp(test_ram + 0x100, test_ram + 0x300, 4) == 0);
  words[3] = UINT32_C(0x01000004);
  c = engine(words, 2);
  store_word(0x300, UINT32_C(0x80000500));
  store_word(0x100, UINT32_C(0x80000700));
  memcpy(test_ram + 0x700, "ABCD", 4);
  assert(run_one(&c) && c.applied == 4);
  assert(memcmp(test_ram + 0x500, "ABCD", 4) == 0);
  words[3] = UINT32_C(0x00010004);
  c = engine(words, 2);
  assert(!run_one(&c) && c.applied == 0);
  assert(strcmp(c.status, "memory copy with an invalid value") == 0);
  words[1] = UINT32_C(0x86000101); words[3] = 4;
  c = engine(words, 2);
  memcpy(test_ram + 0x100, "ABCD", 4);
  assert(run_one(&c));
  assert(memcmp(test_ram + 0x100, "AAAAA", 5) == 0); // Ordered byte copies, including overlap.
}

static void zero_contract(void) {
  u32 words[] = {0, 0, UINT32_C(0x04000300), 42};
  Cheat c = engine(words, 2);
  assert(run_one(&c) && c.applied == 0);
  words[1] = UINT32_C(0x40000000);
  c = engine(words, 2);
  assert(run_one(&c) && rd(UINT32_C(0x80000300), 4) == 42);
  words[0] = 0x2000;
  c = engine(words, 2); assert(!run_one(&c));
  assert(strcmp(c.status, "modifies the Action Replay itself (not supported)") == 0);
  words[0] = 0; words[1] = UINT32_C(0x60000000);
  c = engine(words, 2); assert(!run_one(&c));
  assert(strcmp(c.status, "zero code 3 is not supported") == 0);
}

static void protection_and_undo(void) {
  u32 words[] = {0, UINT32_C(0x84000300), UINT32_C(0x12345678), UINT32_C(0x00030001)};
  static const u32 region[][2] = {{UINT32_C(0x80000300), UINT32_C(0x80000310)}};
  Cheat c = engine(words, 2);
  M.code = region; M.ncode = 1;
  assert(run_one(&c));
  assert(c.applied == 0 && c.skipped_code == 3);
  c = engine(words, 2); M.data = region; M.ndata = 1;
  memset(test_ram + 0x300, 0x7a, 12);
  assert(run_one(&c));
  assert(rd(UINT32_C(0x80000300), 4) == UINT32_C(0x12345678));
  hashi_cheats_revert(0);
  for (unsigned i = 0; i < 12; ++i) assert(test_ram[0x300 + i] == 0x7a);
  free(undo); undo = NULL; nundo = capundo = 0;
}

static void load_contract(const char *path) {
  memset(test_ram, 0, sizeof test_ram);
  HashiCheatMem memory = {0}; memory.ram = test_ram; memory.ram_size = sizeof test_ram;
  hashi_cheats_load(path, &memory);
  assert(hashi_cheats_count_active() == 2);
  hashi_cheats_run();
  const u8 expected[] = {42, 41, 40};
  assert(memcmp(test_ram + 0x300, expected, sizeof expected) == 0);
  assert(memcmp(test_ram + 0x400, expected, sizeof expected) == 0);
  assert(rd(UINT32_C(0x80000500), 4) == 0);
  FILE *dump = tmpfile(); assert(dump);
  hashi_cheats_dump(dump); rewind(dump);
  char text[2048] = {0};
  assert(fread(text, 1, sizeof text - 1, dump) > 0);
  assert(strstr(text, "$Slide  [on]") && strstr(text, "$Copy  [on]") && strstr(text, "$Off  [off]"));
  fclose(dump); clear_list();
}

static void encrypted_load_contract(const char *path) {
  HashiCheatMem memory = {0}; memory.ram = test_ram; memory.ram_size = sizeof test_ram;
  hashi_cheats_load(path, &memory);
  assert(hashi_cheats_count_active() == 3 && nlist == 5);
  assert(list[0].n == 1 && list[0].ops[0] == 0x423dc3c0 && list[0].ops[1] == 0x0e370001);
  assert(strcmp(list[0].status, "ok") == 0);
  assert(list[1].n == 1 && list[1].ops[0] == 0x023dc3c0);
  assert(strcmp(list[1].status, "ok (decrypted without a verification line)") == 0);
  assert(list[2].n == 2 && list[2].ops[2] == 0xbae57d0c);
  assert(strcmp(list[2].status, "ok (decrypted without a verification line)") == 0);
  assert(list[3].disabled && list[4].disabled);
  assert(strcmp(list[3].status, "code line 2 is not a valid encrypted code (check for typos)") == 0);
  assert(strcmp(list[4].status, "code line 1 is not a valid encrypted code (check for typos)") == 0);
  clear_list();
}

int main(int argc, char **argv) {
  assert(argc == 3);
  des_contract(); symbol_contract(); encrypted_contract(); fill_contract(); copy_contract(); zero_contract(); protection_and_undo();
  load_contract(argv[1]); encrypted_load_contract(argv[2]);
  puts("PASS: DES and AR known answers, CRC, batch verification/aliases/errors, inverse permutations, fill/slide, negative strides, copy/pointers/overlap, zero codes, code protection and static-data undo");
  return 0;
}
