// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
//
// Declarations of the Eye of Providence Direct GX ABI (API v3) that the host
// and the lifted core use to exchange typed GX records. These are interface
// declarations written for this port (same GPL-3.0-only terms as EoP's
// public gx_api.h); no renderer code is included.
#ifndef TNRP_GC_GX_ABI_H
#define TNRP_GC_GX_ABI_H

#include <cstdint>
#include <cstring>

namespace tnrp {

constexpr uint32_t kGxApiVersion = 3u;

enum GxCmdType : uint16_t {
    kGxNop = 0,
    kGxBp = 1,
    kGxCp = 2,
    kGxXf = 3,
    kGxXfIndexed = 4,
    kGxDraw = 5,
    kGxCallDl = 6,
    kGxInvalidateVtx = 7,
    kGxFifoBytes = 8,
};

struct NimbusGxCmd {
    uint16_t type, flags;
    uint32_t a, b, c, d;
    uint32_t fifo_delta;
    uint64_t e;
};
static_assert(sizeof(NimbusGxCmd) == 32, "NimbusGxCmd ABI");

struct NimbusGxStream {
    NimbusGxCmd *cmd, *cmd_begin, *cmd_end;
    uint32_t *pay, *pay_begin, *pay_end;
    uint64_t fifo_pos;
    uint32_t delta, dedup, gen, bp_mask_full;
    uint64_t records, suppressed;
    void (*need)(NimbusGxStream* s, uint32_t words);
    void* renderer;
    uint32_t cp[256], cp_gen[256], bp[256], bp_gen[256];
    uint32_t xf[0x1100], xf_gen[0x1100];
};

typedef void (*NimbusGxTap)(void* user, uint64_t start, const NimbusGxCmd* cmds, uint32_t ncmds,
                            const uint32_t* words, uint32_t nwords);

struct NimbusGxApi {
    uint32_t version, size;
    NimbusGxStream* (*attach)(void* gx);
    void (*detach)(void* gx);
    void (*publish)(NimbusGxStream* s);
    void (*set_tap)(NimbusGxStream* s, NimbusGxTap tap, void* user);
    void (*invalidate)(NimbusGxStream* s);
};

// Producer-side record append (same layout/accounting as EoP's ngx__put) for
// a complete draw the host lifts out of the core's open-draw byte buffer.
inline void host_gx_put_draw(NimbusGxStream* s, uint32_t op, uint32_t count, const void* verts, uint32_t bytes) {
    const uint32_t words = (bytes + 3u) >> 2;
    if (s->cmd == s->cmd_end || uint64_t(s->pay_end - s->pay) < words) s->need(s, words);
    NimbusGxCmd* c = s->cmd++;
    c->type = kGxDraw;
    c->flags = 0;
    c->fifo_delta = s->delta + 3u + bytes;
    c->a = op & 0xFFu;
    c->b = bytes;
    c->c = count & 0xFFFFu;
    c->d = 0;
    c->e = uint64_t(s->pay - s->pay_begin);
    s->delta = 0;
    s->fifo_pos += 3u + bytes;
    s->records++;
    std::memcpy(s->pay, verts, bytes);
    s->pay += words;
}

} // namespace tnrp

#endif // TNRP_GC_GX_ABI_H
