// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
// Hashi GC Cheats: clean-room GameCube Action Replay engine.
// INI format: standard [ActionReplay] / [ActionReplay_Enabled] sections:
//   [ActionReplay]            $Name, then code lines (XXXXXXXX YYYYYYYY or XXXX-XXXX-XXXXX), * = note
//   [ActionReplay_Enabled]    $Name of each cheat that is on
#pragma once
#include <stdint.h>

typedef struct {
  uint8_t* ram; uint32_t ram_size;     // guest main RAM (host view)
  const uint32_t (*code)[2]; int ncode; // DOL code sections [start, end): writes there are skipped
  const uint32_t (*data)[2]; int ndata; // DOL initialised data sections: writes there are undone when the cheat goes off
} HashiCheatMem;

void hashi_cheats_load(const char* ini_path, const HashiCheatMem* mem);  // (re)parse the list; decrypts encrypted codes
void hashi_cheats_run(void);                                         // apply the enabled codes (once per video field)
void hashi_cheats_revert(int master_on);                             // undo static-data writes of cheats now off (every field)
void hashi_cheats_write_status(const char* status_path);             // "name<TAB>status" per cheat, for the menu
int hashi_cheats_count_active(void);
#include <stdio.h>
void hashi_cheats_dump(FILE* f);                                      // decrypted lines + status per cheat (CLI, debugging)
