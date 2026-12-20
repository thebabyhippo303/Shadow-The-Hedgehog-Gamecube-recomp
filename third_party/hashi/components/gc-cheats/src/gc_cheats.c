// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
// RT-gcncrypt-0001: fresh implementation; license reserved for owner.
// Nimbus Host cheats: GameCube Action Replay codes (encrypted "XXXX-XXXX-XXXXX" or decrypted
// "XXXXXXXX YYYYYYYY"), applied to guest RAM once per video field. Standalone: no emulator needed.
//
// Code-type semantics follow the public GameCube AR code-type documentation (normal writes / fill,
// write-to-pointer, add, conditionals with 1/2/all/until-endif skips, zero codes end / endif / fill &
// slide / memory copy), matching the public AR format. The replacement decryption
// uses standard DES tables and separately documented AR compatibility facts.
//
// The native port runs recompiled code, not the instructions in RAM, so a write into the DOL's code
// sections cannot change behaviour: such writes are skipped and reported in the cheat's status.
#include "hashi/gc_cheats.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int32_t s32; typedef int16_t s16; typedef int8_t s8;

// ---------------------------------------------------------------------------------------------
// Decryption (GCNcrypt)
#include "cipher.inc"
// 13-character lines (dashes removed) -> decrypted address/value pairs. Returns pairs written, or
// -(line+1) when a line fails its parity check. *verified: the batch's verification code matched.
#include "batch.inc"

// ---------------------------------------------------------------------------------------------
// Cheat list
typedef struct { char name[96]; int on; int n; u32* ops; char status[160]; unsigned skipped_code, applied; int disabled; } Cheat;
static Cheat* list; static int nlist;
static HashiCheatMem M;

static void clear_list(void) { for (int i = 0; i < nlist; i++) free(list[i].ops); free(list); list = NULL; nlist = 0; }
static Cheat* add_cheat(const char* name) {
  list = realloc(list, sizeof(Cheat) * (size_t)(nlist + 1));
  Cheat* c = &list[nlist++]; memset(c, 0, sizeof *c);
  snprintf(c->name, sizeof c->name, "%s", name); snprintf(c->status, sizeof c->status, "ok");
  return c;
}
static void push_op(Cheat* c, u32 a, u32 v) { c->ops = realloc(c->ops, sizeof(u32) * 2 * (size_t)(c->n + 1)); c->ops[2 * c->n] = a; c->ops[2 * c->n + 1] = v; c->n++; }
static char* trim(char* s) { while (isspace((unsigned char)*s)) s++; char* e = s + strlen(s); while (e > s && isspace((unsigned char)e[-1])) *--e = 0; return s; }
static int hex8(const char* s, u32* v) {
  u32 r = 0;
  for (int i = 0; i < 8; i++) { const char ch = s[i]; int d = isdigit((unsigned char)ch) ? ch - '0' : (ch >= 'a' && ch <= 'f') ? ch - 'a' + 10 : (ch >= 'A' && ch <= 'F') ? ch - 'A' + 10 : -1; if (d < 0) return 0; r = r << 4 | (u32)d; }
  *v = r; return 1;
}
// finish a cheat: decrypt its pending encrypted lines as one batch
static void flush_encrypted(Cheat* c, char (*enc)[14], int* nenc) {
  if (!c || !*nenc) return;
  u32* out = malloc(sizeof(u32) * 2 * (size_t)*nenc); int ver = 0;
  const int m = decrypt_lines(enc, *nenc, out, &ver);
  if (m < 0) { snprintf(c->status, sizeof c->status, "code line %d is not a valid encrypted code (check for typos)", -m); c->disabled = 1; }
  else { for (int k = 0; k < m; k++) push_op(c, out[2 * k], out[2 * k + 1]); if (!ver && !c->disabled) snprintf(c->status, sizeof c->status, "ok (decrypted without a verification line)"); }
  free(out); *nenc = 0;
}

void hashi_cheats_load(const char* path, const HashiCheatMem* mem) {
  M = *mem;
  clear_list();
  FILE* f = fopen(path, "r");
  if (!f) return;
  char line[512]; int sect = 0; Cheat* cur = NULL;
  char (*enc)[14] = NULL; int nenc = 0, cap = 0;
  while (fgets(line, sizeof line, f)) {
    char* s = trim(line);
    if (!*s || *s == '#' || *s == ';') continue;
    if (*s == '[') {
      flush_encrypted(cur, enc, &nenc); cur = NULL;
      sect = !strncmp(s, "[ActionReplay]", 14) ? 1 : !strncmp(s, "[ActionReplay_Enabled]", 22) ? 2 : 0;
      continue;
    }
    if (sect == 1) {
      if (*s == '$') { flush_encrypted(cur, enc, &nenc); cur = add_cheat(trim(s + 1)); continue; }
      if (*s == '*' || !cur) continue;                       // note line
      char compact[32]; int n = 0;
      for (char* p = s; *p && n < 31; p++) if (!isspace((unsigned char)*p)) compact[n++] = *p;
      compact[n] = 0;
      u32 a, v;
      if (n == 16 && hex8(compact, &a) && hex8(compact + 8, &v)) { push_op(cur, a, v); continue; }
      if (n == 15 && compact[4] == '-' && compact[9] == '-') {  // XXXX-XXXX-XXXXX
        if (nenc == cap) { cap = cap ? cap * 2 : 16; enc = realloc(enc, sizeof *enc * (size_t)cap); }
        memcpy(enc[nenc], compact, 4); memcpy(enc[nenc] + 4, compact + 5, 4); memcpy(enc[nenc] + 8, compact + 10, 5); enc[nenc][13] = 0; nenc++;
        continue;
      }
      snprintf(cur->status, sizeof cur->status, "unreadable line \"%.40s\" (expected XXXXXXXX YYYYYYYY or XXXX-XXXX-XXXXX)", s); cur->disabled = 1;
    } else if (sect == 2 && *s == '$') {
      const char* nm = trim(s + 1);
      for (int i = 0; i < nlist; i++) if (!strcmp(list[i].name, nm)) list[i].on = 1;
    }
  }
  flush_encrypted(cur, enc, &nenc);
  free(enc); fclose(f);
  // [ActionReplay_Enabled] may come before [ActionReplay]: second pass for the enabled list
  f = fopen(path, "r"); sect = 0;
  while (f && fgets(line, sizeof line, f)) {
    char* s = trim(line);
    if (*s == '[') { sect = !strncmp(s, "[ActionReplay_Enabled]", 22); continue; }
    if (sect && *s == '$') { const char* nm = trim(s + 1); for (int i = 0; i < nlist; i++) if (!strcmp(list[i].name, nm)) list[i].on = 1; }
  }
  if (f) fclose(f);
}

// ---------------------------------------------------------------------------------------------
// Execution
static int in_code(u32 a, u32 len) {
  a &= 0x01FFFFFFu;
  for (int i = 0; i < M.ncode; i++) if (a + len > (M.code[i][0] & 0x01FFFFFFu) && a < (M.code[i][1] & 0x01FFFFFFu)) return 1;
  return 0;
}
static u8* ptr(u32 a, u32 len) {
  if ((a >> 28) != 0x8 && (a >> 28) != 0xC) return NULL;   // main RAM (cached / uncached) only
  a &= 0x01FFFFFFu;
  return a + len <= M.ram_size ? M.ram + a : NULL;
}
static u32 rd(u32 a, int sz) { u8* p = ptr(a, (u32)sz); if (!p) return 0; return sz == 1 ? p[0] : sz == 2 ? (u32)(p[0] << 8 | p[1]) : (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
// Undo for static data. A code that changes a game constant in the DOL's initialised data (the widescreen aspect
// ratio, a speed or price table...) is undone when the cheat is switched off, provided the game has not changed the
// byte since, so the game goes back to normal without a restart (as far as the game re-reads the value). Dynamic
// memory (heap, .bss: health, money, unlocks) keeps its value, as with a real Action Replay.
typedef struct { u32 a; u8 orig, last; char owner[96]; } Undo;
static Undo* undo; static int nundo, capundo;
static int in_data(u32 a, u32 len) {
  a &= 0x01FFFFFFu;
  for (int i = 0; i < M.ndata; i++) if (a >= (M.data[i][0] & 0x01FFFFFFu) && a + len <= (M.data[i][1] & 0x01FFFFFFu)) return 1;
  return 0;
}
static void note_undo(const Cheat* c, u32 a, const u8* p, int sz, const u8* nv) {
  for (int k = 0; k < sz; k++) {
    const u32 b = (a & 0x01FFFFFFu) + (u32)k; int i = 0;
    while (i < nundo && undo[i].a != b) i++;
    if (i == nundo) {
      if (nundo == capundo) { capundo = capundo ? capundo * 2 : 16; undo = realloc(undo, sizeof(Undo) * (size_t)capundo); }
      undo[nundo].a = b; undo[nundo].orig = p[k]; snprintf(undo[nundo].owner, sizeof undo[nundo].owner, "%s", c->name); nundo++;
    }
    undo[i].last = nv[k];
  }
}
void hashi_cheats_revert(int master_on) {
  for (int i = 0; i < nundo;) {
    int active = 0;
    if (master_on) for (int k = 0; k < nlist; k++) if (list[k].on && !list[k].disabled && !strcmp(list[k].name, undo[i].owner)) { active = 1; break; }
    if (active) { i++; continue; }
    u8* p = M.ram && undo[i].a < M.ram_size ? M.ram + undo[i].a : NULL;
    if (p && *p == undo[i].last) *p = undo[i].orig;
    undo[i] = undo[--nundo];
  }
}
static void wr(Cheat* c, u32 a, int sz, u32 v) {
  u8* p = ptr(a, (u32)sz); if (!p) return;
  if (in_code(a, (u32)sz)) { c->skipped_code++; return; }
  c->applied++;
  if (in_data(a, (u32)sz)) {
    const u8 nv[4] = {sz == 1 ? (u8)v : sz == 2 ? (u8)(v >> 8) : (u8)(v >> 24), sz == 2 ? (u8)v : (u8)(v >> 16), (u8)(v >> 8), (u8)v};
    note_undo(c, a, p, sz, nv);
  }
  if (sz == 1) p[0] = (u8)v; else if (sz == 2) { p[0] = (u8)(v >> 8); p[1] = (u8)v; } else { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
}
static int cmp(u32 x, u32 y, int type) {
  switch (type) {
  case 1: return x == y; case 2: return x != y; case 3: return (s32)x < (s32)y; case 4: return (s32)x > (s32)y;
  case 5: return x < y; case 6: return x > y; case 7: return (x & y) != 0; default: return 0;
  }
}
// one cheat; 0 = stop applying it (status says why)
static int run_one(Cheat* c) {
  int skip = 0, fill = 0, copy = 0; u32 last = 0;
  for (int i = 0; i < c->n; i++) {
    const u32 addr = c->ops[2 * i], data = c->ops[2 * i + 1];
    if (skip) {
      if (skip > 0) skip--;
      else if (skip == -3) return 1;                         // skip all remaining lines
      else if (addr == 0 && data == 0x40000000) skip = 0;   // until endif
      continue;
    }
    const u32 ga = (addr & 0x01FFFFFFu) | 0x80000000u; const int size = (addr >> 25) & 3, type = (addr >> 27) & 7, sub = (addr >> 30) & 3;
    const int bytes = size == 0 ? 1 : size == 1 ? 2 : 4;
#include "zero.inc"
    if (type == 0) {
      switch (sub) {
      case 0:                                                // RAM write (and fill)
        if (size == 0) for (u32 k = 0; k <= (data >> 8); k++) wr(c, ga + k, 1, data);
        else if (size == 1) for (u32 k = 0; k <= (data >> 16); k++) wr(c, ga + k * 2, 2, data);
        else wr(c, ga, 4, data);
        break;
      case 1: {                                              // write to pointer
        const u32 p = rd(ga, 4);
        if (size == 0) wr(c, p + (data >> 8), 1, data); else if (size == 1) wr(c, p + ((data >> 16) << 1), 2, data); else wr(c, p, 4, data);
        break;
      }
      case 2:                                                // add
        if (size == 3) { u32 x = rd(ga, 4); float f; memcpy(&f, &x, 4); f += (float)data; memcpy(&x, &f, 4); wr(c, ga, 4, x); }
        else wr(c, ga, bytes, rd(ga, bytes) + data);
        break;
      default: break;                                        // master code: not needed here, ignored
      }
      continue;
    }
    // conditionals: compare, on false skip 1 / 2 / all / until endif
    const u32 have = rd(ga, bytes), want = size == 0 ? (data & 0xFF) : size == 1 ? (data & 0xFFFF) : data;
    if (!cmp(have, want, type)) skip = sub <= 1 ? sub + 1 : -sub;
  }
  return 1;
}

void hashi_cheats_run(void) {
  for (int i = 0; i < nlist; i++) {
    Cheat* c = &list[i];
    if (!c->on || c->disabled) continue;
    if (!run_one(c)) c->disabled = 1;
  }
}

void hashi_cheats_write_status(const char* path) {
  FILE* f = fopen(path, "w");
  if (!f) return;
  for (int i = 0; i < nlist; i++) {
    const Cheat* c = &list[i];
    if (c->skipped_code && !c->applied && !c->disabled)
      fprintf(f, "%s\tnot applied: it patches the game's program code, which this native port does not run from memory\n", c->name);
    else if (c->skipped_code && !c->disabled)
      fprintf(f, "%s\tpartly applied: its data changes work, its program-code patches cannot run in this native port\n", c->name);
    else fprintf(f, "%s\t%s%s\n", c->name, c->disabled ? "not applied: " : "", c->status);
  }
  fclose(f);
}

int hashi_cheats_count_active(void) { int n = 0; for (int i = 0; i < nlist; i++) n += list[i].on && !list[i].disabled; return n; }

// Debug / CLI: every cheat with its decrypted lines and status
void hashi_cheats_dump(FILE* f) {
  for (int i = 0; i < nlist; i++) {
    const Cheat* c = &list[i];
    fprintf(f, "$%s  [%s%s]\n", c->name, c->on ? "on" : "off", c->disabled ? ", not applied" : "");
    for (int k = 0; k < c->n; k++) fprintf(f, "    %08X %08X\n", c->ops[2 * k], c->ops[2 * k + 1]);
    fprintf(f, "    -> %s\n", c->status);
  }
}
