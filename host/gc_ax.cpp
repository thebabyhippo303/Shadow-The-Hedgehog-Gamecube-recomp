// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
#include "gc_ax.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace tnrp {
namespace {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using s16 = int16_t;
using s32 = int32_t;

// AXPB field offsets (bytes) for this game's SDK: the block is 0xEC long.
enum : u32 {
    PB_SIZE = 0xEC,
    PB_NEXT_HI = 0x00, PB_NEXT_LO = 0x02,
    PB_SRC_SELECT = 0x08,
    PB_MIXER_CTRL = 0x0C,
    PB_STATE = 0x0E,
    PB_TYPE = 0x10,
    PB_MIX = 0x12,          // 18 halves: volume, delta pairs
    PB_UPD_NUM = 0x44,      // updNum[5]
    PB_UPD_DATA_HI = 0x4E, PB_UPD_DATA_LO = 0x50,
    PB_VE_VOL = 0x64, PB_VE_DELTA = 0x66,
    PB_LOOP_FLAG = 0x6E, PB_FORMAT = 0x70,
    PB_LOOP_HI = 0x72, PB_LOOP_LO = 0x74,
    PB_END_HI = 0x76, PB_END_LO = 0x78,
    PB_CUR_HI = 0x7A, PB_CUR_LO = 0x7C,
    PB_ADPCM_COEF = 0x7E,   // a[8][2]
    PB_ADPCM_PS = 0xA0, PB_ADPCM_YN1 = 0xA2, PB_ADPCM_YN2 = 0xA4,
    PB_RATIO_HI = 0xA6, PB_RATIO_LO = 0xA8, PB_FRAC = 0xAA,
    PB_LAST = 0xAC,         // last_samples[4]
    PB_LOOP_PS = 0xB4, PB_LOOP_YN1 = 0xB6, PB_LOOP_YN2 = 0xB8,
    // Later SDKs (Power Rangers: Dino Thunder's AX, Dec 2003) add a low-pass block here: on, yn1, a0, b0. Older
    // layouts have padding (zero) in its place. This frame does not apply the filter, so a voice that turns it on
    // is a loud stop, never a silent difference.
    PB_LPF_ON = 0xBA,
};

// Sample formats the accelerator decodes.
enum : u16 { FMT_ADPCM = 0x00, FMT_PCM16 = 0x0A, FMT_PCM8 = 0x19 };

// The nine mix volumes (AXPBMIX order: offset of the volume half; its
// delta follows) and the bus/channel they feed.
struct MixTap {
    u32 off;
    int bus; // 0 main, 1 aux A, 2 aux B
    int ch;  // 0 L, 1 R, 2 S
};
constexpr MixTap kTaps[] = {
    {0x00, 0, 0}, {0x04, 0, 1}, {0x08, 1, 0}, {0x0C, 1, 1}, {0x10, 2, 0},
    {0x14, 2, 1}, {0x18, 2, 2}, {0x1C, 0, 2}, {0x20, 1, 2},
};

u16 rd16(const u8* p) { return u16((p[0] << 8) | p[1]); }
void wr16(u8* p, u16 v) {
    p[0] = u8(v >> 8);
    p[1] = u8(v);
}
u32 rd32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
void wr32(u8* p, u32 v) {
    p[0] = u8(v >> 24);
    p[1] = u8(v >> 16);
    p[2] = u8(v >> 8);
    p[3] = u8(v);
}
s16 clamp16(s32 v) { return s16(std::clamp(v, -32768, 32767)); }

// Guest address (cached/uncached mirror or physical) to a RAM pointer for
// `n` bytes, or null when it is not in main RAM.
u8* guest(u8* ram, u32 ram_size, u32 addr, u32 n) {
    const u32 off = addr & 0x3FFFFFFFu;
    if (off >= ram_size || n > ram_size - off) return nullptr;
    return ram + off;
}

char hexbuf[96];
const char* hex(const char* what, u32 v) {
    std::snprintf(hexbuf, sizeof hexbuf, "%s %08x", what, v);
    return hexbuf;
}

// One voice's decoder: the accelerator side (ARAM address, ADPCM state,
// loop and end) for one frame.
struct Decoder {
    const u8* aram;
    u32 aram_mask;
    u16 format;
    bool loop;
    bool stream;
    u32 cur, end, loop_addr;
    u16 ps, loop_ps;
    s32 yn1, yn2, loop_yn1, loop_yn2;
    s16 coef[16];
    bool stopped = false;
    bool looped = false;

    s16 next() {
        if (stopped) return 0;
        s32 v = 0;
        switch (format) {
        case FMT_ADPCM: {
            if ((cur & 0xF) == 0) { // frame header: predictor and scale
                ps = aram[(cur >> 1) & aram_mask];
                cur += 2;
            }
            const u8 b = aram[(cur >> 1) & aram_mask];
            s32 nib = (cur & 1) ? (b & 0xF) : (b >> 4);
            if (nib >= 8) nib -= 16;
            const s32 scale = 1 << (ps & 0xF);
            const int ci = (ps >> 4) & 7;
            v = ((nib * scale) << 11) + 1024 + s32(coef[2 * ci]) * yn1 + s32(coef[2 * ci + 1]) * yn2;
            v = clamp16(v >> 11);
            yn2 = yn1;
            yn1 = v;
            break;
        }
        case FMT_PCM16: {
            const u32 a = (cur * 2) & aram_mask;
            v = s16(rd16(aram + a));
            break;
        }
        default: // FMT_PCM8
            v = s32(int8_t(aram[cur & aram_mask])) << 8;
            break;
        }
        if (cur == end) {
            if (loop) {
                cur = loop_addr;
                looped = true;
                if (format == FMT_ADPCM) {
                    ps = loop_ps;
                    if (!stream) {
                        yn1 = loop_yn1;
                        yn2 = loop_yn2;
                    }
                }
            } else {
                stopped = true;
            }
        } else {
            ++cur;
        }
        return s16(v);
    }
};

} // namespace

bool AxFrame::process_voices(u8* ram, u32 ram_size, const u8* aram, u32 aram_size, std::string& error) {
    u32 addr = pb_head_;
    for (int n = 0; addr && n < 64; ++n) {
        u8* pb = guest(ram, ram_size, addr, PB_SIZE);
        if (!pb) {
            error = std::string("AX: parameter block outside RAM: ") + hex("pb", addr);
            return false;
        }
        const u32 next = (u32(rd16(pb + PB_NEXT_HI)) << 16) | rd16(pb + PB_NEXT_LO);
        // Diagnostics: SHADOW_TRACE_AXPB=N[:LIST] dumps the first N parameter blocks this frame walks (raw halves),
        // from command list LIST on.
        if (const char* t = std::getenv("SHADOW_TRACE_AXPB")) {
            static long left = std::strtol(t, nullptr, 10);
            static unsigned long long from = std::strchr(t, ':') ? std::strtoull(std::strchr(t, ':') + 1, nullptr, 10) : 0;
            if (left > 0 && lists >= from) {
                --left;
                std::fprintf(stderr, "[axpb] list=%llu pb=%08x", (unsigned long long)lists, addr);
                for (u32 i = 0; i < 0x100; i += 2) std::fprintf(stderr, "%s%04x", (i % 32) ? " " : "\n[axpb]  ", rd16(pb + i));
                std::fprintf(stderr, "\n");
            }
        }

        // Parameter updates the CPU queued for each millisecond of the frame
        // (pairs of PB half index and value).
        u16 upd_num[5];
        u32 upd_total = 0;
        for (int k = 0; k < 5; ++k) upd_total += upd_num[k] = rd16(pb + PB_UPD_NUM + 2 * k);
        const u32 upd_addr = (u32(rd16(pb + PB_UPD_DATA_HI)) << 16) | rd16(pb + PB_UPD_DATA_LO);
        const u8* upd = upd_total ? guest(ram, ram_size, upd_addr, upd_total * 4) : nullptr;
        if (upd_total && !upd) {
            error = std::string("AX: parameter updates outside RAM: ") + hex("data", upd_addr);
            return false;
        }

        u32 upd_pos = 0;
        int32_t out[kSamples]{};
        bool any = false;
        Decoder d{};
        u32 frac = 0, ratio = 0;
        s16 hist[4]{};
        bool src_none = false;
        u32 ve = 0;
        s32 ve_delta = 0;
        bool running = false;

        auto load = [&]() {
            running = rd16(pb + PB_STATE) == 1;
            d.aram = aram;
            d.aram_mask = aram_size - 1;
            d.format = rd16(pb + PB_FORMAT);
            d.loop = rd16(pb + PB_LOOP_FLAG) != 0;
            d.stream = rd16(pb + PB_TYPE) != 0;
            d.cur = (u32(rd16(pb + PB_CUR_HI)) << 16) | rd16(pb + PB_CUR_LO);
            d.end = (u32(rd16(pb + PB_END_HI)) << 16) | rd16(pb + PB_END_LO);
            d.loop_addr = (u32(rd16(pb + PB_LOOP_HI)) << 16) | rd16(pb + PB_LOOP_LO);
            d.ps = rd16(pb + PB_ADPCM_PS);
            d.loop_ps = rd16(pb + PB_LOOP_PS);
            d.yn1 = s16(rd16(pb + PB_ADPCM_YN1));
            d.yn2 = s16(rd16(pb + PB_ADPCM_YN2));
            d.loop_yn1 = s16(rd16(pb + PB_LOOP_YN1));
            d.loop_yn2 = s16(rd16(pb + PB_LOOP_YN2));
            for (int i = 0; i < 16; ++i) d.coef[i] = s16(rd16(pb + PB_ADPCM_COEF + 2 * i));
            d.stopped = false;
            ratio = (u32(rd16(pb + PB_RATIO_HI)) << 16) | rd16(pb + PB_RATIO_LO);
            frac = rd16(pb + PB_FRAC);
            for (int i = 0; i < 4; ++i) hist[i] = s16(rd16(pb + PB_LAST + 2 * i));
            src_none = rd16(pb + PB_SRC_SELECT) == 2;
            ve = rd16(pb + PB_VE_VOL);
            ve_delta = s16(rd16(pb + PB_VE_DELTA));
        };
        auto store = [&]() {
            wr16(pb + PB_STATE, running ? 1 : 0);
            wr16(pb + PB_CUR_HI, u16(d.cur >> 16));
            wr16(pb + PB_CUR_LO, u16(d.cur));
            wr16(pb + PB_ADPCM_PS, d.ps);
            wr16(pb + PB_ADPCM_YN1, u16(d.yn1));
            wr16(pb + PB_ADPCM_YN2, u16(d.yn2));
            wr16(pb + PB_FRAC, u16(frac));
            for (int i = 0; i < 4; ++i) wr16(pb + PB_LAST + 2 * i, u16(hist[i]));
            wr16(pb + PB_VE_VOL, u16(ve));
        };

        load();
        for (int ms = 0; ms < 5; ++ms) {
            if (upd_num[ms]) { // apply this millisecond's updates, then reload
                store();
                for (u32 i = 0; i < upd_num[ms]; ++i, ++upd_pos) {
                    const u16 idx = rd16(upd + 4 * upd_pos), val = rd16(upd + 4 * upd_pos + 2);
                    if (u32(idx) * 2 + 2 > PB_SIZE) {
                        error = std::string("AX: parameter update past the block: ") + hex("half", idx);
                        return false;
                    }
                    wr16(pb + 2u * idx, val);
                }
                load();
            }
            if (!running) continue;
            if (rd16(pb + PB_LPF_ON) != 0) {
                error = std::string("AX: voice low-pass filter on (not applied by this frame): ") + hex("pb", addr);
                return false;
            }
            if (d.format != FMT_ADPCM && d.format != FMT_PCM16 && d.format != FMT_PCM8) {
                error = std::string("AX: voice sample format not decoded: ") + hex("format", d.format);
                return false;
            }
            any = true;
            for (int i = ms * 32; i < ms * 32 + 32; ++i) {
                s32 s;
                if (src_none) {
                    hist[0] = hist[1];
                    hist[1] = hist[2];
                    hist[2] = hist[3];
                    hist[3] = d.next();
                    s = hist[3];
                } else {
                    // Linear interpolation between the two newest samples
                    // at the 16.16 position; the ratio steps it.
                    u32 pos = frac + ratio;
                    for (u32 k = pos >> 16; k; --k) {
                        hist[0] = hist[1];
                        hist[1] = hist[2];
                        hist[2] = hist[3];
                        hist[3] = d.next();
                    }
                    frac = pos & 0xFFFF;
                    s = hist[2] + s32((int64_t(hist[3] - hist[2]) * s32(frac)) >> 16);
                }
                s = s32((int64_t(s) * s32(ve)) >> 15);
                ve = u32(std::clamp(s32(ve) + ve_delta, 0, 0xFFFF));
                out[i] = s;
            }
            if (d.stopped) {
                running = false;
                ++stops;
                for (int i = ms * 32 + 32; i < kSamples; ++i) out[i] = 0;
                store();
                break;
            }
        }
        if (any) {
            ++voice_frames;
            if (d.looped) ++loops;
            if (running) store();
            // Mix to the buses; volumes ramp by their deltas.
            for (const MixTap& t : kTaps) {
                u8* vp = pb + PB_MIX + t.off;
                s32 v = rd16(vp);
                const s32 dv = s16(rd16(vp + 2));
                if (!v && !dv) continue;
                int32_t* acc = t.bus == 0 ? main_[t.ch] : t.bus == 1 ? aux_a_[t.ch] : aux_b_[t.ch];
                for (int i = 0; i < kSamples; ++i) {
                    acc[i] += s32((int64_t(out[i]) * v) >> 15);
                    if (dv) v = std::clamp(v + dv, 0, 0xFFFF);
                }
                wr16(vp, u16(v));
            }
        }
        for (int k = 0; k < 5; ++k) wr16(pb + PB_UPD_NUM + 2 * k, 0); // updates consumed
        addr = next;
    }
    return true;
}

bool AxFrame::run(u8* ram, u32 ram_size, const u8* aram, u32 aram_size, u32 list, u32 words, std::string& error) {
    if (aram_size & (aram_size - 1)) {
        error = "AX: ARAM size is not a power of two";
        return false;
    }
    std::memset(main_, 0, sizeof main_);
    std::memset(aux_a_, 0, sizeof aux_a_);
    std::memset(aux_b_, 0, sizeof aux_b_);
    ++lists;
    (void)words; // the first chunk's length; MORE commands chain the rest

    u32 at = list; // guest address of the next command word
    u32 budget = 1u << 16;
    bool bad = false;
    auto word = [&]() -> u32 {
        const u8* p = guest(ram, ram_size, at, 2);
        if (!p) {
            bad = true;
            return 0;
        }
        at += 2;
        return rd16(p);
    };
    auto addr32 = [&]() -> u32 {
        const u32 hi = word(), lo = word();
        return (hi << 16) | (lo & 0xFFFF);
    };
    auto bus_ptr = [&](u32 a, const char* what) -> u8* {
        u8* q = guest(ram, ram_size, a, 3 * kSamples * 4);
        if (!q) error = std::string("AX: ") + what + " buffer outside RAM: " + hex("addr", a);
        return q;
    };
    // Mix a buffer of L, R, S (s32 each, as UPLOAD_LRS writes them) into
    // the buses with the given 1.15 volumes.
    auto mix_in = [&](const u8* q, s32 vol, s32 vol_a, s32 vol_b) {
        for (int c = 0; c < 3; ++c)
            for (int i = 0; i < kSamples; ++i) {
                const int64_t v = s32(rd32(q + 4 * (c * kSamples + i)));
                main_[c][i] += s32((v * vol) >> 15);
                if (vol_a) aux_a_[c][i] += s32((v * vol_a) >> 15);
                if (vol_b) aux_b_[c][i] += s32((v * vol_b) >> 15);
            }
    };
    // Aux bus: hand this frame's bus to the CPU (input buffer) and mix in
    // what its callback produced from an earlier one (output buffer).
    auto aux = [&](int32_t (*bus)[kSamples]) -> bool {
        const u32 in = addr32(), outa = addr32();
        u8* pi = bus_ptr(in, "aux input");
        const u8* po = bus_ptr(outa, "aux output");
        if (!pi || !po) return false;
        for (int c = 0; c < 3; ++c)
            for (int i = 0; i < kSamples; ++i) wr32(pi + 4 * (c * kSamples + i), u32(bus[c][i]));
        mix_in(po, 0x8000, 0, 0);
        return true;
    };

    while (budget--) {
        const u32 cmd_at = at;
        const u32 cmd = word();
        if (bad) break;
        switch (cmd) {
        case 0x00: // SETUP: a studio's frame starts (its depop block)
            addr32();
            std::memset(main_, 0, sizeof main_);
            std::memset(aux_a_, 0, sizeof aux_a_);
            std::memset(aux_b_, 0, sizeof aux_b_);
            break;
        case 0x01: { // DL_AND_VOL_MIX: another studio's L, R, S into this one
            const u32 a = addr32();
            const s32 vol = word(), vol_a = word(), vol_b = word();
            const u8* q = bus_ptr(a, "studio input");
            if (!q) return false;
            mix_in(q, vol, vol_a, vol_b);
            break;
        }
        case 0x02: // PB_ADDR: head of a chained voice list
            pb_head_ = addr32();
            break;
        case 0x03: // PROCESS
            if (!process_voices(ram, ram_size, aram, aram_size, error)) return false;
            break;
        case 0x04:
            if (!aux(aux_a_)) return false;
            break;
        case 0x05: // aux B
        case 0x10: // aux B of a surround studio
            if (!aux(aux_b_)) return false;
            break;
        case 0x06: { // UPLOAD_LRS: the studio's result to RAM; the bus is reused
            u8* q = bus_ptr(addr32(), "studio output");
            if (!q) return false;
            for (int c = 0; c < 3; ++c)
                for (int i = 0; i < kSamples; ++i) wr32(q + 4 * (c * kSamples + i), u32(main_[c][i]));
            std::memset(main_, 0, sizeof main_);
            break;
        }
        case 0x07: // surround buffer, stereo fold
            addr32();
            opposite_ = false;
            break;
        case 0x11: // surround buffer, surround matrix (S out of phase in R)
            addr32();
            opposite_ = true;
            break;
        case 0x09: { // a master studio's L, R, S into the output mix
            const u8* q = bus_ptr(addr32(), "master studio");
            if (!q) return false;
            mix_in(q, 0x8000, 0, 0);
            break;
        }
        case 0x0D: { // MORE: the list continues at another address
            const u32 next = addr32();
            word(); // its length
            at = next;
            break;
        }
        case 0x12: // compressor (gain table): the output is limited below
            word();
            word();
            addr32();
            break;
        case 0x0E: { // OUTPUT: the AI-DMA buffer, s16 R, L frames
            addr32();
            const u32 b = addr32();
            u8* po = guest(ram, ram_size, b, kSamples * 4);
            if (!po) {
                error = std::string("AX: output buffer outside RAM: ") + hex("buffer", b);
                return false;
            }
            for (int i = 0; i < kSamples; ++i) {
                const s32 sv = main_[2][i] / 2;
                wr16(po + 4 * i, u16(clamp16(main_[1][i] + (opposite_ ? -sv : sv))));
                wr16(po + 4 * i + 2, u16(clamp16(main_[0][i] + sv)));
            }
            break;
        }
        case 0x0F:
            return true;
        default:
            std::snprintf(hexbuf, sizeof hexbuf, "AX: command %04x at %08x (list %08x) not handled", cmd, cmd_at, list);
            error = hexbuf;
            return false;
        }
        if (bad) break;
    }
    if (bad)
        std::snprintf(hexbuf, sizeof hexbuf, "AX: command list runs outside RAM at %08x (list %08x)", at, list);
    else
        std::snprintf(hexbuf, sizeof hexbuf, "AX: command list %08x has no END", list);
    error = hexbuf;
    return false;
}

} // namespace tnrp
