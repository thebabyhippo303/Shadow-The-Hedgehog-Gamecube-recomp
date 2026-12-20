// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
//
// The AX DSP microcode's work, done by the host: one 5 ms frame per command
// list. Written for this port from the CPU side of the lists, as the public
// SDK (__AXNextFrame, the AXPB layout of this game's SDK: 0xEC bytes, no
// low-pass block) and the public MusyX runtime (salBuildCommandList: studios
// chained by SETUP / DL_AND_VOL_MIX / UPLOAD_LRS, lists chained by MORE)
// build them, not from any emulator. Voices are
// decoded from ARAM (DSP-ADPCM, PCM16, PCM8), resampled by their ratio,
// enveloped, mixed to the main and aux buses and written as the AI-DMA
// buffer (big-endian s16 R, L frames). The fields the DSP owns are written
// back to each PB, so the game sees voices advance, loop and stop.
#ifndef TNRP_GC_AX_H
#define TNRP_GC_AX_H

#include <cstdint>
#include <string>

namespace tnrp {

class AxFrame {
  public:
    // ram: guest main RAM (ram_size bytes, guest 0x80000000 = ram[0]);
    // aram: the ARAM. Runs the command list of at most `words` u16 at guest
    // address `list`. Returns false with `error` set on a command or address
    // this frame cannot honour (the host stops loudly).
    bool run(uint8_t* ram, uint32_t ram_size, const uint8_t* aram, uint32_t aram_size, uint32_t list, uint32_t words,
             std::string& error);

    uint64_t lists = 0, voice_frames = 0, stops = 0, loops = 0;

    static constexpr int kSamples = 160; // 5 ms at 32 kHz

  private:
    int32_t main_[3][kSamples]{}; // L, R, S
    int32_t aux_a_[3][kSamples]{}, aux_b_[3][kSamples]{};
    uint32_t pb_head_ = 0;
    bool opposite_ = false; // surround: S goes out of phase into R
    bool process_voices(uint8_t* ram, uint32_t ram_size, const uint8_t* aram, uint32_t aram_size, std::string& error);
};

} // namespace tnrp

#endif // TNRP_GC_AX_H
