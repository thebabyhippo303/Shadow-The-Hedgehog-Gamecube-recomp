// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
//
// Shadow the Hedgehog (GameCube) -- native
// static-recompilation host.
//
// Architecture (TNRP method, see docs/PORTING.md):
//   * The game's PowerPC code is lifted ahead of time to C by Nimbus
//     Lifter Kit 07 and compiled to a native module (scripts/make_core.sh).
//     There is no emulator and no interpreter anywhere in this tree: a
//     guest address with no lifted function is a loud stop, not a fallback.
//   * This host supplies only what the lifted code asks for at run time:
//     guest RAM, the Flipper device registers the game polls, timing and
//     interrupts, the pad/memory-card/disc services, and the GX command
//     stream. Device behaviour is implemented from observed register
//     traffic (loud-stop logging first, then the real semantics); nothing
//     here invents an answer the hardware would not give.
//   * Graphics go only through Eye of Providence (EoP), the shared TNRP
//     renderer, opened as a GX window session. There is no other renderer
//     and no fallback path: if EoP cannot be loaded or opened, the host
//     stops.
//
// The SDK (OS/DVD/GX/AX/pad) is recompiled with the game, so there are no
// imported system calls to stub: the "gap list" for this title is the
// hardware below plus the DSP microcode the game uploads (handled in the
// DSP mailbox code) and the 0xC00 system-call vector (dispatch.root stub
// handling in host_call).

#define _POSIX_C_SOURCE 200809L
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <condition_variable>
#include <deque>
#include <dirent.h>
#ifndef _WIN32
#include <link.h>
#endif
#include <functional>
#ifndef _WIN32
#include <ucontext.h>
#endif
#include <signal.h>
#include <fcntl.h>
#ifndef _WIN32
#include <sched.h>
#include <sys/file.h>
#endif
#include <map>
#include <mutex>
#include <string>
#ifndef _WIN32
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

#include "cpu_abi.h"
#include "gc_ax.h"
#include "gc_disc.h"
#include "gc_lan.h"
#include "os.h"
#if defined(__ANDROID__)
#include <android/dlext.h>
#include <sys/sendfile.h>
extern "C" void shadow_android_renderer_loaded(const char* path);
#endif
#include "gx_abi.h"
#include "hashi/gc_dev.h"

namespace {

// ---------------------------------------------------------------- timing
constexpr u64 kCpuHz = 486000000ull;          // Gekko clock
constexpr u64 kVIFieldCycles = kCpuHz / 60;   // one video field
constexpr u32 kLcBase = 0xE0000000u;           // Gekko locked L1 cache (LCEnable), 16 KiB scratchpad
constexpr u32 kLcSize = 0x4000u;
constexpr u32 kVmemBase = 0x7E000000u;         // Dolphin OS virtual-memory window (VMInit), 32 MiB
constexpr u32 kVmemSize = 0x02000000u;
constexpr u64 kMmioAccessCycles = 60;          // an uncached Flipper register access stalls the CPU this long
constexpr u64 kTbRatio = 12;                  // timebase/decrementer tick = bus/4 = CPU/12 (40.5 MHz)
constexpr u64 kViHalfLineCycles = kCpuHz * 1001ull / (60000ull * 525ull); // one VI half-line
constexpr u32 kViHalfLinesPerFrame = 1050;
// A token becomes visible this long after the slice that published it. The GPU reaches a token only after the
// draws queued ahead of it, so it is never visible at once: Sagas's Gfx__EndFrame issues the new frame's token
// and then waits for the PREVIOUS frame's token, which only works while the GPU is behind the CPU.
constexpr u64 kTokenLagCycles = 100000;
constexpr u64 kSliceCycles = 4096;            // dispatch budget cap: the core's loops leave 4096 cycles past it

// A SHADOW_* diagnostic switch, read once per call site (these are checked in hot paths).
#define BENV(name) ([]() -> const char* { static const char* const v = std::getenv(name); return v; }())

[[noreturn]] void die(const char* what) {
    std::fprintf(stderr, "shadow-gc: %s\n", what);
    std::fflush(stderr);
    _Exit(2); // EoP worker threads abort on a normal exit path; a loud stop must stay readable
}
[[noreturn]] void die(const std::string& what) { die(what.c_str()); }

template <typename T>
T sym(void* lib, const char* name) {
    dlerror();
    T p = reinterpret_cast<T>(dlsym(lib, name));
    if (!p) die(std::string("missing symbol in module: ") + name);
    return p;
}

uint32_t rd32be(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t rd16be(const uint8_t* p) { return uint16_t((uint32_t(p[0]) << 8) | uint32_t(p[1])); }
void wr32be(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
void wr16be(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8); p[1] = uint8_t(v);
}

// Flipper block decode: blocks below the DVD window are 4 KiB apart;
// inside 0x6000..0x6FFF the DVD/SI/EXI/AI blocks are 1 KiB apart.
u32 flipper_block(u32 addr) {
    return addr < 0x6000 ? (addr & 0xF000u) : (addr & 0xFFC00u);
}

struct Options {
    std::string core;      // lifted module .so (required)
    std::vector<std::string> rel_cores;  // ID:BASE:BSS:PATH, one lifted core per REL module
    std::vector<std::string> rel_images; // ID:BASE:BSS:PREFIX, a REL image inside the main core (Kit 07 images)
    std::string idle;                    // ADDR:SDA, the OS idle loop (game profile)
    std::string disc;      // disc image or bare .dol (required)
    std::string eop;       // Eye of Providence library (required, no fallback)
    std::string eop_dir;   // session output directory
    std::string save_dir;  // memory-card images live here
    std::string mc_a;      // explicit card A image (created if missing)
    u64 frames = 0;        // stop after N video fields (0 = run until window closes)
    u64 max_seconds = 0;   // wall-clock stop for unattended runs (0 = none)
    bool uncapped = false; // do not pace to guest time
    int trace_mmio = 0;    // log first N accesses per address
    int trace_spr = 0;
    int trace_di = 0;
    int trace_si = 0;
    int trace_dsp = 0;
    u64 status_every = 0; // print pc/PI state every N fields (0 = off)
    int trace_exi = 0;
    std::string state_dir;  // save states (F5 / F7, the F1 menu); default <save-dir>/../states
    std::string load_state; // start from this state (after the renderer is up)
    // LAN play (gc_lan.h): host a game, or join one ("" with lan_join set: the first host of this game found)
    bool lan_host = false, lan_join = false;
    std::string lan_addr, lan_name;
    int lan_port = 52370, lan_delay = 3;
};

Options parse_options(int argc, char** argv) {
    Options o;
    o.eop_dir = "eop-session";
    o.save_dir = "saves";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) die(std::string("missing value for ") + flag);
            return argv[++i];
        };
        if (a == "--core") o.core = need("--core");
        else if (a == "--rel-core") o.rel_cores.push_back(need("--rel-core"));
        else if (a == "--rel-image") o.rel_images.push_back(need("--rel-image"));
        else if (a == "--idle") o.idle = need("--idle");
        else if (a == "--disc") o.disc = need("--disc");
        else if (a == "--eop") o.eop = need("--eop");
        else if (a == "--eop-dir") o.eop_dir = need("--eop-dir");
        else if (a == "--save-dir") o.save_dir = need("--save-dir");
        else if (a == "--card-a") o.mc_a = need("--card-a");
        else if (a == "--frames") o.frames = std::strtoull(need("--frames").c_str(), nullptr, 10);
        else if (a == "--seconds") o.max_seconds = std::strtoull(need("--seconds").c_str(), nullptr, 10);
        else if (a == "--uncapped") o.uncapped = true;
        else if (a == "--trace-mmio") o.trace_mmio = std::atoi(need("--trace-mmio").c_str());
        else if (a == "--trace-spr") o.trace_spr = std::atoi(need("--trace-spr").c_str());
        else if (a == "--trace-di") o.trace_di = std::atoi(need("--trace-di").c_str());
        else if (a == "--trace-si") o.trace_si = std::atoi(need("--trace-si").c_str());
        else if (a == "--trace-dsp") o.trace_dsp = std::atoi(need("--trace-dsp").c_str());
        else if (a == "--status-every") o.status_every = std::strtoull(need("--status-every").c_str(), nullptr, 10);
        else if (a == "--trace-exi") o.trace_exi = std::atoi(need("--trace-exi").c_str());
        else if (a == "--state-dir") o.state_dir = need("--state-dir");
        else if (a == "--load-state") o.load_state = need("--load-state");
        else if (a == "--lan-host") o.lan_host = true;
        else if (a == "--lan-join") { o.lan_join = true; o.lan_addr = need("--lan-join"); if (o.lan_addr == "auto") o.lan_addr.clear(); }
        else if (a == "--lan-port") o.lan_port = std::atoi(need("--lan-port").c_str());
        else if (a == "--lan-name") o.lan_name = need("--lan-name");
        else if (a == "--lan-delay") o.lan_delay = std::atoi(need("--lan-delay").c_str());
        else if (a == "--help" || a == "-h") {
            std::printf(
                "shadow-gc --core MODULE.so --disc GAME.iso --eop LIBSAGAS.so [options]\n"
                "  --eop-dir DIR     EoP session output directory (default eop-session)\n"
                "  --rel-core ID:BASE:BSS:PATH    a REL module's lifted core in its own file\n"
                "  --rel-image ID:BASE:BSS:PREFIX a REL module lifted into the main core (Kit 07 images, e.g. rel5_)\n"
                "  --idle ADDR:SDA   the SDK idle loop (SelectThread: lwz rD,SDA(r13); cmplwi rD,0; beq ADDR):\n"
                "                    guest time moves to the next event while it would spin on an empty run queue\n"
                "  --save-dir DIR    memory-card folder (default saves)\n"
                "  --card-a FILE     slot A memory-card image (default <save-dir>/<GAMEID>-A.raw)\n"
                "  --frames N        stop after N video fields\n"
                "  --seconds N       stop after N wall seconds\n"
                "  --uncapped        run as fast as possible (benchmarks)\n"
                "  --trace-mmio N    log the first N accesses per MMIO address\n"
                "  --trace-spr N     log the first N accesses per SPR number\n"
                "  --trace-di N      log the first N DVD commands\n"
                "  --trace-si N      log the first N serial (pad) transfers\n"
                "  --trace-dsp N     log the first N DSP mailboxes\n"
                "  --status-every N  print pc/interrupt state every N fields\n"
                "  --trace-exi N     log the first N EXI transfers\n"
                "  --state-dir DIR   save states (F5 saves, F7 loads the newest; default <save-dir>/../states)\n"
                "  --load-state FILE start from a save state\n"
                "  --lan-host        host a LAN game: wait for a player on the local network (player 1)\n"
                "  --lan-join ADDR   join a LAN game at ADDR[:PORT], or auto: the first host of this game found (player 2)\n"
                "  --lan-port N      the host's UDP port (default 52370; announcements go to N + 1)\n"
                "  --lan-name NAME   this device's name, shown to the other player\n"
                "  --lan-delay N     input delay in fields (host only, default 3)\n");
            std::exit(0);
        } else {
            die(std::string("unknown argument: ") + a);
        }
    }
    if (o.core.empty()) die("--core is required (build it with scripts/make_core.sh)");
    if (o.disc.empty()) die("--disc is required (your own dump of the game disc)");
    if (o.eop.empty()) die("--eop is required: Eye of Providence is the only renderer in this port");
    return o;
}

// ------------------------------------------------------- EoP GX session
// The renderer's window session (docs/gx-session.md in the Eye of
// Providence tree). Declared here from the installed public header so the
// host builds against any EoP install; loaded by dlopen at run time.
struct SagasLivePad {
    uint32_t port, buttons;
    int32_t x, y, cx, cy;
    uint32_t l, r;
    int32_t error;
};
typedef void (*SagasLiveInput)(const SagasLivePad*);
// Host statistics for the renderer's performance overlay (sagas_gx_host_stats).
struct SagasHostStats {
    double emu_seconds, speed, cpu_busy, gpu_wait, idle_skip; // the renderer's layout (gx_session.h)
    char scene[96];
    unsigned long long field;
    int rec_segment;
};
// Netplay statistics for the renderer's Online page (sagas_gx_netplay_stats; the renderer's layout, gx_session.h).
struct NpStats {
    int active, is_host, delay_fields, peers;
    double ping_ms, ping_p95_ms;
    unsigned long long field, stalls, stall_ms, bytes_in, bytes_out;
    char state[32];
    char peer_name[32];
    char message[96];
    char path[8];
    double relay_ms;
    char code4[8];
    int slot, slot_count;
    char peer_names[4][32];
    char peer_states[4][12];
    double peer_ping_ms[4];
    char relay_name[32];
};
// The head of the renderer's SagasControls (gx_session.h): the F1 menu's save / load requests. Only these leading
// fields are used; the renderer owns the struct.
struct SagasControlsHead {
    volatile double speed;
    volatile int paused;
    volatile int save_request; // 1: save a state now
    volatile int load_request; // 1: load load_path (empty: the newest)
    char load_path[512];
};
// The GX register file as the renderer was last handed it (BP, CP, XF), kept from the typed stream so that a loaded
// state can hand every register to the renderer again. ok[] marks the registers whose value is known.
struct GxShadow {
    u32 bp[256]{}, cp[256]{}, xf[0x1100]{};
    u8 bp_ok[256]{}, cp_ok[256]{}, xf_ok[0x1100]{};
    u32 bp_mask = 0xFFFFFFu; // BP 0xFE: the mask of the next BP write only
};
// BP registers whose write is an action, not state (the Direct GX producer's ngx_bp_action set): never replayed.
inline bool bp_is_action(u32 r) {
    return r == 0x44u || r == 0x45u || r == 0x46u || r == 0x47u || r == 0x48u || r == 0x52u || (r >= 0x60u && r <= 0x67u) ||
           r == 0xFEu;
}

class EopSession {
  public:
    bool open(const std::string& lib_path, const uint8_t* ram, uint32_t ram_bytes,
              const std::string& output_dir) {
        lib_ = dlopen(lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
#if defined(__ANDROID__)
        if (lib_) shadow_android_renderer_loaded(lib_path.c_str());   // android_main.cpp: the drawing surface's state so far
#endif
        if (!lib_) {
            std::fprintf(stderr, "shadow-gc: cannot load Eye of Providence (%s): %s\n",
                         lib_path.c_str(), dlerror());
            return false;
        }
        graphics_open_ = sym<void* (*)(const void*, unsigned, const char*, const char*)>(lib_, "sagas_gx_graphics_open");
        loading_wait_ = sym<int (*)(void*)>(lib_, "sagas_gx_loading_wait");
        closed_ = sym<int (*)(void*)>(lib_, "sagas_gx_graphics_closed");
        close_ = sym<void (*)(void*)>(lib_, "sagas_gx_graphics_close");
        stream_write_ = sym<void (*)(void*, const void*, unsigned)>(lib_, "sagas_gx_stream_write");
        stream_present_ = sym<void (*)(void*, unsigned)>(lib_, "sagas_gx_stream_present");
        stream_sync_ = sym<void (*)(void*)>(lib_, "sagas_gx_stream_sync");
        set_input_ = sym<void (*)(void*, SagasLiveInput)>(lib_, "sagas_gx_graphics_set_input");
        frame_count_ = sym<void (*)(void*, unsigned long long)>(lib_, "sagas_gx_graphics_frame_count");
        // Optional: the performance overlay's numbers (FPS, speed, CPU share).
        metrics_ = reinterpret_cast<void (*)(void*, double, double, double)>(dlsym(lib_, "sagas_gx_graphics_metrics"));
        host_stats_ = reinterpret_cast<void (*)(void*, const SagasHostStats*)>(dlsym(lib_, "sagas_gx_host_stats"));
        netplay_stats_ = reinterpret_cast<void (*)(void*, const NpStats*)>(dlsym(lib_, "sagas_gx_netplay_stats"));
        max_speed_ = reinterpret_cast<void (*)(void*, double)>(dlsym(lib_, "sagas_gx_graphics_max_speed"));
        audio_push_ = reinterpret_cast<void (*)(void*, int, const unsigned char*, unsigned, unsigned, unsigned, unsigned)>(
            dlsym(lib_, "sagas_gx_audio_push")); // may be absent in minimal builds; DTK then stays silent
        efb_peek_z_ = reinterpret_cast<int (*)(void*, unsigned, unsigned, unsigned*)>(
            dlsym(lib_, "sagas_gx_efb_peek_z")); // Eye of Providence 0.1.3 and later
        // Save states: window hotkeys, the F1 menu's save / load requests, and the stream reset a load needs.
        set_hotkey_ = reinterpret_cast<void (*)(void*, void (*)(void*, int, int), void*)>(
            dlsym(lib_, "sagas_gx_graphics_set_hotkey"));
        controls_ = reinterpret_cast<SagasControlsHead* (*)(void*)>(dlsym(lib_, "sagas_gx_graphics_controls"));
        stream_reset_ = reinterpret_cast<void (*)(void*)>(dlsym(lib_, "sagas_gx_stream_reset"));
        ram_ = ram;
        ram_bytes_ = ram_bytes;
        gx_ = graphics_open_(ram, ram_bytes, output_dir.c_str(), "vulkan");
        if (!gx_) {
            std::fprintf(stderr, "shadow-gc: Eye of Providence could not open a graphics session\n");
            return false;
        }
        if (!loading_wait_(gx_)) {
            std::fprintf(stderr, "shadow-gc: Eye of Providence session closed during initialisation\n");
            return false;
        }
        // Direct GX: the renderer's typed GX stream (no FIFO bytes path).
        {
            using GetGxApi = const tnrp::NimbusGxApi* (*)(uint32_t);
            GetGxApi get_api = reinterpret_cast<GetGxApi>(dlsym(lib_, "nimbus_gx_api"));
            gxapi_ = get_api ? get_api(tnrp::kGxApiVersion) : nullptr;
            if (!gxapi_ || gxapi_->version != tnrp::kGxApiVersion || gxapi_->size < sizeof(tnrp::NimbusGxApi)) {
                std::fprintf(stderr, "shadow-gc: Eye of Providence does not serve the Direct GX typed API v%u "
                                     "(this port has no FIFO path)\n", tnrp::kGxApiVersion);
                return false;
            }
            stream_ = gxapi_->attach(gx_);
            if (!stream_) {
                std::fprintf(stderr, "shadow-gc: Eye of Providence gave no typed GX stream\n");
                return false;
            }
            gxapi_->set_tap(stream_, &EopSession::tap_cb, this);
        }
        // GPU progress: the renderer reports each executed draw-done
        // (BP 0x45) and token (BP 0x47/0x48) on its own thread. The CPU loop
        // turns them into PE interrupts (pe_poll).
        {
            using SetSync = void (*)(void*, void (*)(void*, uint32_t, int, uint64_t), void (*)(void*), void*);
            SetSync set_sync = reinterpret_cast<SetSync>(dlsym(lib_, "sagas_gx_stream_set_sync"));
            if (!set_sync) {
                std::fprintf(stderr, "shadow-gc: Eye of Providence has no stream sync callbacks\n");
                return false;
            }
            set_sync(gx_, &EopSession::token_cb, &EopSession::finish_cb, this);
        }
        return true;
    }
    const tnrp::NimbusGxApi* gx_api() const { return gxapi_; }
    tnrp::NimbusGxStream* gx_stream() const { return stream_; }
    void publish() {
        // Only when records were added since the last batch.
        if (gxapi_ && stream_ && stream_->cmd != stream_->cmd_begin) gxapi_->publish(stream_);
    }
    u64 tap_fifo_records = 0, tap_draw_records = 0, tap_xf_records = 0, tap_bp_records = 0, tap_cp_records = 0,
        tap_other_records = 0, tap_fifo_bytes = 0;
    void set_input(SagasLiveInput cb) { set_input_(gx_, cb); }
    void write_fifo(const uint8_t* bytes, size_t n) {
        while (n) {
            const unsigned chunk = unsigned(std::min<size_t>(n, 1u << 20));
            stream_write_(gx_, bytes, chunk);
            bytes += chunk;
            n -= chunk;
        }
    }
    void present(uint32_t xfb) {
        publish();
        stream_present_(gx_, xfb & 0x1FFFFFFFu);
    }
    void sync() {
        publish();
        stream_sync_(gx_);
    }
    bool closed() const { return closed_(gx_) != 0; }
    void frame_count(u64 n) { frame_count_(gx_, n); }
    void metrics(double fps, double vps, double speed) {
        if (metrics_) metrics_(gx_, fps, vps, speed);
    }
    void host_stats(const SagasHostStats& st) {
        if (host_stats_) host_stats_(gx_, &st);
    }
    void netplay_stats(const NpStats& st) {
        if (netplay_stats_) netplay_stats_(gx_, &st);
    }
    void max_speed(double speed) {
        if (max_speed_) max_speed_(gx_, speed);
    }
    // GXPeekZ: the renderer's latest depth snapshot at EFB (x, y); false when it has none.
    bool efb_peek_z(unsigned x, unsigned y, unsigned& z) { return efb_peek_z_ && gx_ && efb_peek_z_(gx_, x, y, &z) != 0; }

    // ---- save states
    GxShadow shadow; // kept by the stream tap, on the CPU thread
    bool can_load_states() const { return stream_reset_ && gxapi_ && stream_; }
    void set_hotkey(void (*cb)(void*, int, int), void* user) {
        if (set_hotkey_ && gx_) set_hotkey_(gx_, cb, user);
    }
    SagasControlsHead* controls() { return controls_ && gx_ ? controls_(gx_) : nullptr; }
    // After a load: the renderer drops its stream state, then gets every register the loaded shadow knows (CP, XF,
    // then BP; BP actions never) as ordinary records in one batch. The tap sees them, so the shadow stays exact.
    void reload_registers() {
        sync();
        stream_reset_(gx_);
        gxapi_->invalidate(stream_);
        const GxShadow sh = shadow;
        for (u32 r = 0; r < 256; ++r)
            if (sh.cp_ok[r]) {
                tnrp::NimbusGxCmd* c = put(tnrp::kGxCp, 6u, 0u);
                c->a = r;
                c->b = sh.cp[r];
            }
        for (u32 a = 0; a < 0x1100u;) {
            if (!sh.xf_ok[a]) { ++a; continue; }
            u32 n = 0;
            while (n < 16u && a + n < 0x1100u && sh.xf_ok[a + n]) ++n;
            tnrp::NimbusGxCmd* c = put(tnrp::kGxXf, 5u + 4u * n, n);
            c->a = a;
            c->d = n;
            std::memcpy(stream_->pay, &sh.xf[a], 4u * n);
            stream_->pay += n;
            a += n;
        }
        for (u32 r = 0; r < 256; ++r)
            if (sh.bp_ok[r] && !bp_is_action(r)) {
                tnrp::NimbusGxCmd* c = put(tnrp::kGxBp, 5u, 0u);
                c->a = r;
                c->b = sh.bp[r] & 0xFFFFFFu;
            }
        publish();
    }
    void gx_draw(uint32_t op, uint32_t count, const uint8_t* verts, uint32_t bytes) {
        if (stream_) tnrp::host_gx_put_draw(stream_, op, count, verts, bytes);
    }
    void audio(int channel, const uint8_t* be_rl, unsigned frames, unsigned rate, unsigned vol_l, unsigned vol_r) {
        // Diagnostics: SHADOW_AUDIO_DUMP=FILE appends each pushed block as a 12-byte header (channel, rate, frames;
        // little-endian u32) and the frames as given (big-endian s16, right then left).
        if (const char* dump = BENV("SHADOW_AUDIO_DUMP")) {
            static FILE* f = std::fopen(dump, "wb");
            if (f) {
                const uint32_t h[3] = {uint32_t(channel), rate, frames};
                std::fwrite(h, sizeof h, 1, f);
                std::fwrite(be_rl, 4, frames, f);
            }
        }
        if (audio_push_)
            audio_push_(gx_, channel, be_rl, frames, rate, vol_l, vol_r);
    }
    void close() {
        if (gx_) {
            publish();
            if (gxapi_ && stream_) {
                gxapi_->detach(gx_);
                stream_ = nullptr;
            }
            close_(gx_);
            gx_ = nullptr;
        }
    }
    ~EopSession() { close(); }

    // Drained on the CPU thread: draw-done count and executed tokens.
    std::atomic<uint32_t> finish_done{0};
    struct Token { uint32_t value; bool irq; uint64_t at = ~0ull; }; // at: emulated time det_sync first saw it
    // Draw-done / token requests the host published (counted by the stream
    // tap on the CPU thread, in stream order) against what the renderer has
    // executed (its callbacks only count). Deterministic GPU sync (from the
    // Nimbus host): the host raises these at the emulated point where it
    // published them, after waiting for the renderer to execute them.
    uint32_t fin_req = 0, tok_req = 0;
    std::deque<Token> host_tokens;               // requested tokens not yet raised
    // Waits until the renderer has executed every request published so far.
    // A renderer can hold staged records until its next present: after 2 ms
    // they are handed over with a stream sync. Never hangs: after 2 s more it
    // gives up (the game then sees the request as done). Returns wall seconds.
    double wait_executed() {
        const auto t0 = std::chrono::steady_clock::now();
        auto done = [&] {
            return (finish_done.load(std::memory_order_acquire) >= fin_req &&
                    tok_done.load(std::memory_order_acquire) >= tok_req) || closed();
        };
        std::unique_lock<std::mutex> lock(sync_mu_);
        if (!sync_cv_.wait_for(lock, std::chrono::milliseconds(2), done)) {
            lock.unlock();
            stream_sync_(gx_);
            lock.lock();
            if (!sync_cv_.wait_for(lock, std::chrono::seconds(2), done))
                std::fprintf(stderr, "shadow-gc: renderer did not execute draw-done %u/%u, tokens %u/%u within 2 s\n",
                             finish_done.load(), fin_req, tok_done.load(), tok_req);
        }
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    uint64_t display_copies = 0;                 // EFB -> XFB copies: one per game picture
    uint32_t copy_src_wh = 0, copy_go = 0, copy_dest = 0; // SHADOW_TRACE_FIN: the last copy's source size, trigger, destination
    std::atomic<uint32_t> tok_done{0};
    std::vector<Token> take_tokens() {
        std::lock_guard<std::mutex> lock(token_mu_);
        std::vector<Token> out;
        out.swap(tokens_);
        return out;
    }

  private:
    static void token_cb(void* user, uint32_t token, int irq, uint64_t) {
        EopSession* e = static_cast<EopSession*>(user);
        {
            std::lock_guard<std::mutex> lock(e->token_mu_);
            e->tokens_.push_back({token & 0xFFFFu, irq != 0});
        }
        e->tok_done.fetch_add(1, std::memory_order_release);
        std::lock_guard<std::mutex> lock(e->sync_mu_);
        e->sync_cv_.notify_all();
    }
    static void finish_cb(void* user) {
        EopSession* e = static_cast<EopSession*>(user);
        e->finish_done.fetch_add(1, std::memory_order_release);
        std::lock_guard<std::mutex> lock(e->sync_mu_);
        e->sync_cv_.notify_all();
    }
    std::mutex sync_mu_;
    std::condition_variable sync_cv_;
    std::mutex token_mu_;
    std::vector<Token> tokens_;
    // Append one record to the typed stream (the layout of EoP's ngx__put).
    tnrp::NimbusGxCmd* put(uint16_t type, uint32_t size, uint32_t words) {
        tnrp::NimbusGxStream* s = stream_;
        if (s->cmd == s->cmd_end || uint64_t(s->pay_end - s->pay) < words) s->need(s, words);
        tnrp::NimbusGxCmd* c = s->cmd++;
        c->type = type;
        c->flags = 0;
        c->fifo_delta = s->delta + size;
        c->e = uint64_t(s->pay - s->pay_begin);
        s->delta = 0;
        s->fifo_pos += size;
        s->records++;
        return c;
    }
    // The register file shadow, from each record as the renderer receives it.
    void shadow_record(const tnrp::NimbusGxCmd& c, const uint32_t* words) {
        GxShadow& sh = shadow;
        switch (c.type) {
        case tnrp::kGxBp: {
            const u32 r = c.a & 0xFFu, v = c.b & 0xFFFFFFu;
            if (r == 0xFEu) { sh.bp_mask = v; break; }
            if (sh.bp_mask == 0xFFFFFFu) {
                sh.bp[r] = v;
                sh.bp_ok[r] = 1;
            } else if (sh.bp_ok[r]) {
                sh.bp[r] = (sh.bp[r] & ~sh.bp_mask) | (v & sh.bp_mask);
            }
            sh.bp_mask = 0xFFFFFFu;
            break;
        }
        case tnrp::kGxCp:
            sh.cp[c.a & 0xFFu] = c.b;
            sh.cp_ok[c.a & 0xFFu] = 1;
            break;
        case tnrp::kGxXf:
            for (u32 k = 0; k < c.d; ++k)
                if (c.a + k < 0x1100u) {
                    sh.xf[c.a + k] = words[c.e + k];
                    sh.xf_ok[c.a + k] = 1;
                }
            break;
        case tnrp::kGxXfIndexed: {
            // XF load from a CP array (12..15 = A..D): index << 16 | (words - 1) << 12 | XF address.
            const u32 arr = 12u + ((c.a >> 3) & 3u), w = c.b;
            const u32 idx = w >> 16, n = ((w >> 12) & 0xFu) + 1u, addr = w & 0xFFFu;
            const bool known = sh.cp_ok[0xA0u + arr] && sh.cp_ok[0xB0u + arr] && ram_;
            const u32 src = (sh.cp[0xA0u + arr] & 0x01FFFFFFu) + idx * (sh.cp[0xB0u + arr] & 0xFFu);
            for (u32 k = 0; k < n && addr + k < 0x1100u; ++k) {
                const u32 off = src + 4u * k;
                if (known && off + 4u <= ram_bytes_) {
                    sh.xf[addr + k] = rd32be(ram_ + off);
                    sh.xf_ok[addr + k] = 1;
                } else {
                    sh.xf_ok[addr + k] = 0;
                }
            }
            break;
        }
        default: break;
        }
    }
    static void tap_cb(void* user, uint64_t, const tnrp::NimbusGxCmd* cmds, uint32_t ncmds, const uint32_t* words, uint32_t) {
        EopSession* e = static_cast<EopSession*>(user);
        for (uint32_t i = 0; i < ncmds; ++i) {
            e->shadow_record(cmds[i], words);
            switch (cmds[i].type) {
            case tnrp::kGxFifoBytes: ++e->tap_fifo_records; e->tap_fifo_bytes += cmds[i].a; break;
            case tnrp::kGxDraw: ++e->tap_draw_records; break;
            case tnrp::kGxXf: case tnrp::kGxXfIndexed: ++e->tap_xf_records; break;
            case tnrp::kGxBp:
                ++e->tap_bp_records;
                if (cmds[i].a == 0x4A) e->copy_src_wh = cmds[i].b;
                if (cmds[i].a == 0x4B) e->copy_dest = (cmds[i].b & 0xFFFFFFu) << 5;
                if (cmds[i].a == 0x52 && (cmds[i].b & (1u << 14))) { ++e->display_copies; e->copy_go = cmds[i].b; } // copy to XFB
                else if (cmds[i].a == 0x45 && (cmds[i].b & 0xFFu) == 0x02u) ++e->fin_req; // draw done (the renderer's condition)
                else if (cmds[i].a == 0x47 || cmds[i].a == 0x48) {                  // PE token (0x48: with interrupt)
                    ++e->tok_req;
                    e->host_tokens.push_back({cmds[i].b & 0xFFFFu, cmds[i].a == 0x48});
                }
                break;
            case tnrp::kGxCp: ++e->tap_cp_records; break;
            default: ++e->tap_other_records; break;
            }
        }
    }
    void* lib_ = nullptr;
    void* gx_ = nullptr;
    const tnrp::NimbusGxApi* gxapi_ = nullptr;
    tnrp::NimbusGxStream* stream_ = nullptr;
    void* (*graphics_open_)(const void*, unsigned, const char*, const char*) = nullptr;
    int (*loading_wait_)(void*) = nullptr;
    int (*closed_)(void*) = nullptr;
    void (*close_)(void*) = nullptr;
    void (*stream_write_)(void*, const void*, unsigned) = nullptr;
    void (*stream_present_)(void*, unsigned) = nullptr;
    void (*stream_sync_)(void*) = nullptr;
    void (*set_input_)(void*, SagasLiveInput) = nullptr;
    void (*frame_count_)(void*, unsigned long long) = nullptr;
    void (*metrics_)(void*, double, double, double) = nullptr;
    void (*host_stats_)(void*, const SagasHostStats*) = nullptr;
    void (*netplay_stats_)(void*, const NpStats*) = nullptr;
    void (*max_speed_)(void*, double) = nullptr;
    void (*audio_push_)(void*, int, const unsigned char*, unsigned, unsigned, unsigned, unsigned) = nullptr;
    int (*efb_peek_z_)(void*, unsigned, unsigned, unsigned*) = nullptr;
    void (*set_hotkey_)(void*, void (*)(void*, int, int), void*) = nullptr;
    SagasControlsHead* (*controls_)(void*) = nullptr;
    void (*stream_reset_)(void*) = nullptr;
    const uint8_t* ram_ = nullptr;
    uint32_t ram_bytes_ = 0;
};

// ------------------------------------------------------------- machine
enum EventKind { EV_VI, EV_DEC, EV_DI_DONE, EV_MC_DONE, EV_DSP_MAIL, EV_AI_DMA, EV_ARAM_DONE, EV_AI_IT };
struct Event {
    u64 at;
    EventKind kind;
    u32 arg;
};

struct PadState {
    u32 buttons = 0;       // GC pad bit mask (see kPad* below)
    int32_t x = 0, y = 0;  // main stick, -128..127 style values kept centred
    int32_t cx = 0, cy = 0;
    uint32_t l = 0, r = 0; // analogue triggers 0..255
};

// GameCube pad buttons (SI pad report layout, two bytes).
constexpr u32 kPadA = 0x0100, kPadB = 0x0200, kPadX = 0x0400, kPadY = 0x0800;
constexpr u32 kPadStart = 0x1000, kPadL = 0x0040, kPadR = 0x0080;
constexpr u32 kPadUp = 0x0008, kPadDown = 0x0004, kPadLeft = 0x0002, kPadRight = 0x0001;
constexpr u32 kPadZ = 0x0020;

// One lifted module: the main executable, or a REL module linked at the
// base (and BSS) it was lifted for. Each core has its own copy of the
// Direct GX gather state; the host hands that state to the core that runs
// next whenever execution crosses modules, so a draw opened in one module
// (GXBegin in the DOL) is filled by another (vertex stores in a REL).
struct NgxSlot { uint32_t thread, depth; };
struct Core {
    std::string path;
    void* lib = nullptr;
    const NimbusModule* module = nullptr;
    std::string prefix; // symbol prefix of an image inside a shared module ("rel5_"), "" for the main image
    bool is_rel = false;
    u32 rel_id = 0, rel_base = 0, rel_bss = 0;
    bool has_gx = false; // false: the module never writes the gather pipe (no Direct GX sites, no state)
    u8* gp_buf = nullptr;
    u32* gp_n = nullptr;
    unsigned *tail_n = nullptr, *draw_open = nullptr, *draw_raw = nullptr, *last_slot = nullptr;
    uint32_t* tail_thread = nullptr;
    NgxSlot* scopes = nullptr;
    void (*spill)() = nullptr;       // nimbus_gx_spill: pending whole commands of a scope leave as records
    int* gp_direct = nullptr;        // sagas_gp_direct: 1 while the CP link is on, 0 while a display list records
};
constexpr unsigned kNgxScopeSlots = 16;
// A symbol of one core: an image inside a shared module has its prefix on every symbol it defines.
void* csym(const Core& c, const char* name) { return dlsym(c.lib, (c.prefix + name).c_str()); }
constexpr u32 kGpBufBytes = 4096;

struct Machine {
    Options opt;
    tnrp::Disc disc;
    void* core_lib = nullptr;
    const NimbusModule* module = nullptr;
    std::vector<Core> cores;      // [0] = main executable
    size_t active_core = 0;       // the core whose gather state is current
    int (*execute)(NimbusCPU*, u32) = nullptr;
    void (*take_exception)(NimbusCPU*, u32, u32, u32, u32) = nullptr;
    u32 (*ppc_mfspr)(NimbusCPU*, u16, u32) = nullptr;
    void (*ppc_mtspr)(NimbusCPU*, u16, u32, u32) = nullptr;
    void (*ppc_rfi)(NimbusCPU*, u32) = nullptr;
    bool (*cpu_init)(NimbusCPU*) = nullptr;

    NimbusCPU cpu{};
    u8* ram = nullptr; // fixed guest-RAM mapping (see cpu_abi / lifter runtime)
    u64 ram_map_size = 0;

    u64 now = 0;                 // guest cycles since entry
    u64 fields = 0;              // video fields presented
    u64 xfb_flips = 0;           // game frames: presented fields with new draws
    u64 draws_at_present = 0;
    u64 copies_at_present = 0;
    u32 idle_pc = 0;             // the SDK idle loop's first instruction (0: profile gave none)
    s32 idle_sda = 0;            // its run-queue word, relative to r13
    u32 scene_rel = 0;           // the REL image last run (5 menus/hall, 4 battle; 0 none yet)
    FILE* frame_log = nullptr;   // SHADOW_FRAME_LOG: one line per game picture (DEV timing)
    u64 idle_skipped = 0;        // guest cycles skipped by the idle-loop skip
    double slept = 0;            // wall seconds spent pacing (sleeping)
    std::vector<Event> events;   // kept unsorted; scanned for the minimum
    bool quit = false;
    std::string stop_reason;

    // Interrupt controller (PI at 0xCC003000).
    u32 pi_cause = 0;
    u32 pi_mask = 0;
    static constexpr u32 PI_DI = 0x0004, PI_SI = 0x0008, PI_EXI = 0x0010, PI_AI = 0x0020;
    static constexpr u32 PI_DSP = 0x0040, PI_VI = 0x0100, PI_GP_TOKEN = 0x0200, PI_GP_FINISH = 0x0400, PI_CP = 0x0800;
    void pi_set(u32 bit, bool on) {
        if (on) pi_cause |= bit;
        else pi_cause &= ~bit;
    }

    // Generic MMIO storage (16-bit Flipper registers).
    std::vector<u16> mmio = std::vector<u16>(0x10000 / 2, 0);

    // VI.
    bool vi_started = false;
    u32 xfb_address = 0;
    u32 vi_half_line = 0;

    // Direct GX typed stream state (no FIFO bytes are sent to the renderer).
    u8* gp_buf = nullptr;          // the core's gather-pipe byte buffer (sagas_gp_buf)
    u32* gp_n = nullptr;           // sagas_gp_n
    unsigned* gx_draw_open = nullptr; // nimbus_gx_draw_open (bytes of the open draw, 0 = none)
    unsigned* gx_draw_raw = nullptr;  // nimbus_gx_draw_raw
    std::vector<u8> gp_acc;        // an open draw's bytes that outgrew the core buffer, in order
    u64 lift_draws = 0, lift_spills = 0;
    u32 cp_base = 0, cp_end = 0, cp_wptr = 0, cp_rptr = 0;
    // The FIFO write pointer moves with the typed stream: cp_wptr was the pointer at stream position cp_pos0
    // (the stream's FIFO-equivalent bytes, NimbusGxStream::fifo_pos), set whenever the game writes it.
    u64 cp_pos0 = 0;
    // CP breakpoint (GXEnableBreakPt): the GP stops reading at a FIFO address. It is mapped to a stream position
    // by its distance behind the write pointer; the GP here is reached at once, so the breakpoint is reached as
    // soon as the stream has passed that position (CP status bit 4, and the CP interrupt when CP_CTRL enables it).
    bool bp_active = false;
    u64 bp_offset = 0;
    bool cp_active = false;
    // Display-list recording (GXBeginDisplayList): the CP link is off (CP_CTRL bit 4) and the CPU FIFO (PI)
    // points at the list's buffer, so the gather-pipe bytes go into guest RAM at the PI write pointer, as on the
    // console. The PI FIFO is kept apart from the CP's: while linked both describe
    // the same FIFO and the CP's model answers; while recording the PI's does.
    bool gp_linked = true;
    u32 pi_base = 0, pi_end = 0, pi_wptr = 0, pi_burst = 0;
    u64 dl_bytes = 0, dl_lists = 0;
    u16 pe_token = 0;
    u16 pe_ctrl = 0;              // PE 0x0A: b0/b1 token/finish int enable, b2/b3 token/finish int status
    u32 pe_finish_seen = 0;      // renderer draw-done reports already taken
    // Deterministic GPU sync (SHADOW_DET_SYNC=0: raise PE interrupts when the
    // renderer reports, at whatever emulated point that happens to be).
    bool det_sync = !(BENV("SHADOW_DET_SYNC") && !std::strcmp(BENV("SHADOW_DET_SYNC"), "0"));
    u32 det_fin_raised = 0;      // draw-done requests already raised to the game
    // A draw-done reached in the same slice as a token waits until the game has acknowledged the token: the token
    // handler writes PE 0x0A back as it read it, and a finish status raised beside it would be cleared unseen.
    bool fin_after_token = false;
    double gpu_wait_s = 0;       // wall seconds the CPU thread waited for the renderer
    u64 efb_peeks = 0, efb_pokes = 0; // CPU reads / writes of the EFB window (0xC8000000) answered 0 / ignored
    u64 efb_peeks_served = 0;         // depth peeks answered from the renderer's snapshot

    // DEC timer (SPR 22).
    bool dec_armed = false;
    bool dec_pending = false;      // expired while EE was off: taken once EE is on
    u64 dec_deadline = 0;
    u64 tb_base = 0;               // timebase at guest cycle 0 (OSTime of power-on)
    u64 slice_extra = 0;           // cycles the current dispatch spent stalled on device registers
    std::array<u8, kLcSize> lc{};  // locked-cache contents
    std::vector<u8> vmem_owned;    // backing store for portable (no-fastmem) cores' 32 MiB VMEM window
    u8* vmem = nullptr;            // 32 MiB VMEM window (fastmem view or vmem_owned)
    u32 spr_store[1024]{}; // SPRG/BAT/HID0/... backing store for host SPRs

    // SI pads.
    PadState pads[4];
    // Live pad state per SI channel, from the renderer's input callback
    // (keyboard and SDL controllers). Channel 0 is always attached; 1-3
    // are attached while the renderer reports a controller on that port.
    struct LivePad {
        std::atomic<u32> buttons{0};
        std::atomic<s32> x{0}, y{0}, cx{0}, cy{0};
        std::atomic<u32> l{0}, r{0};
        std::atomic<bool> connected{false};
    };
    LivePad live[4];
    // LAN play: the session, and each field's pads for ports 1 and 2 (latched at the field's start, the same on
    // both devices). While it runs these replace the window's pads.
    shadow::Lan* lan = nullptr;
    bool lan_on = false;
    PadState lan_pads[2];
    u32 si_comcsr = 0; // full 32-bit COMCSR
    u32 si_poll_reg = 0;
    u32 si_sr = 0;
    u64 si_poll_next_at = 0; // guest cycles
    bool watch_printed = false;

    // EXI memory card (slot A) and IPL (RTC/SRAM/UART).
    std::vector<u8> card;
    std::string card_path;
    bool card_dirty = false;
    u8 mc_cmd = 0;
    u32 mc_pos = 0, mc_addr = 0;
    u8 mc_buf[128]{};
    u8 mc_status = 0xC1; // busy | unlocked | ready (observed card status bits)
    int mc_irq_switch = 0;
    bool mc_irq_set = false;
    u32 exi_csr[3]{};
    u8 ipl_pending[4]{};
    int ipl_pending_n = 0;
    u32 ipl_cmd = 0;
    int ipl_cmd_bytes = 0;
    u32 ipl_cursor = 0;
    std::array<u8, 0x3000> ipl_font{}; // IPL ROM ANSI font region (scripts/make_ipl_font.py)
    u8 sram[0x44]{};
    char uart_line[512]{};
    int uart_n = 0;

    // DSP / ARAM / AI.
    std::vector<u8> aram = std::vector<u8>(16u << 20, 0);
    u32 cpu_mailbox = 0;
    std::deque<u32> dsp_mail;
    u32 dsp_last_mail = 0;
    u16 dspcr = 0;
    int ucode = 0; // 0 none, 1 ROM, 2 INIT, 3 AX, 4 JAudio (Nintendo EAD's microcode)
    u32 rom_param = 0;
    u32 rom_ucode_addr = 0, rom_ucode_len = 0;
    int ax_state = 0;
    u32 ax_words = 0;   // command-list length from the BABExxxx announcement
    tnrp::AxFrame ax;    // the AX microcode's frame work, done by the host
    // JAudio microcode (protocol: docs/STATUS.md, from the CC0 decompilation's
    // dsptask.c / dspproc.c / osdsp_task.c / JASAudioThread.cpp / JASDSPBuf.cpp).
    struct JAudio {
        u32 need = 0;                 // words still owed to the command being received (0: next mail is a count)
        bool halt_cmd = false;        // the command came with count 0: "release halt" (two map words)
        std::vector<u32> cmd;
        u32 voices = 0, voice_buf = 0, render_tables = 0, adpcm_filters = 0, fx_buf = 0; // 0x81 setup
        u32 sub_frames = 0, sub_frame = 0, mixer_level = 0, out_left = 0, out_right = 0; // 0x82 sync frame
        bool frame = false;           // a sync frame is being rendered
        u64 commands = 0, sub_frames_done = 0, voices_ended = 0, voices_stopped = 0;
        struct Dec {                  // host decoder state of one voice (from playStart)
            u32 pos = 0;              // next source sample
            s16 yn1 = 0, yn2 = 0;     // ADPCM history
            s16 blk[16] = {};         // the decoded AFC block
            u32 blk_index = 0;
            bool blk_valid = false, loop_restart = false, ended = false;
        };
        Dec dec[64];
    } jaudio;
    u32 aid_play = 0, aid_play_len = 0; // AI-DMA buffer being played
    u32 ar_mm = 0, ar_ar = 0, ar_cnt = 0;
    u16 ar_info = 0, ar_mode = 1, ar_refresh = 0;
    u32 aid_start = 0;
    u16 aid_ctrl = 0, aid_left = 0;
    u32 ai_ctrl = 0;       // AICR: b0 PSTAT, b1 AFR (stream 48k), b2 AIINTMSK, b3 AIINT, b4 AIINTVLD, b5 SCRESET, b6 AI-DMA 32k
    u32 ai_scnt_base = 0;  // AISCNT at ai_count_base_cycles
    u32 ai_it = 0;         // AIIT: AIINT when AISCNT reaches it
    u64 ai_count_base_cycles = 0;
    u32 ai_volume = 0;

    // DTK disc audio streaming (DI audio commands).
    bool dtk_stream = false, dtk_stop_at_end = false;
    u64 dtk_pos = 0, dtk_start = 0, dtk_len = 0, dtk_next_start = 0, dtk_next_len = 0;
    HashiDtkHistory dtk_hist{};
    u64 dtk_last_cycle = 0;
    double dtk_frac = 0;

    // DVD/DI.
    u32 di_regs[9]{};
    bool di_started = false;

    EopSession eop;

    // Tracing (first N per key).
    std::map<u32, int> mmio_trace_seen, spr_trace_seen;
    int di_trace_left = 0, si_trace_left = 0, dsp_trace_left = 0, exi_trace_left = 0;

    void schedule(EventKind kind, u64 at, u32 arg = 0) { events.push_back({at, kind, arg}); }
    void cancel(EventKind kind) {
        for (size_t i = 0; i < events.size();)
            if (events[i].kind == kind) events.erase(events.begin() + long(i)); else ++i;
    }
    u64 next_event_at() const {
        u64 best = UINT64_MAX;
        for (const Event& e : events) best = std::min(best, e.at);
        if (dec_armed) best = std::min(best, dec_deadline);
        return best;
    }
    // DMA engines (DSP/ARAM, DVD, EXI) are handed physical RAM
    // addresses (0x00000000..0x017FFFFF) as often as guest ones
    // (0x80000000..); both views name the same bytes.
    u32 ram_offset(u32 guest) const {
        return guest >= kRamBase ? (guest & ~0x40000000u) - kRamBase : guest;
    }
    uint8_t* ram_ptr(u32 guest, size_t n) {
        const u32 off = ram_offset(guest);
        if (off > kRamSize || n > kRamSize - off) return nullptr;
        return ram + off;
    }
    const uint8_t* ram_ptr(u32 guest, size_t n) const {
        const u32 off = ram_offset(guest);
        if (off > kRamSize || n > kRamSize - off) return nullptr;
        return ram + off;
    }
    void trace_mmio_access(u32 addr, bool write, u64 value, u8 size) {
        if (const char* r = BENV("SHADOW_TRACE_VI")) { // diagnostics: "LO:HI" fields, every VI register access
            static const unsigned long long lo = std::strtoull(r, nullptr, 10),
                hi = std::strchr(r, ':') ? std::strtoull(std::strchr(r, ':') + 1, nullptr, 10) : ~0ull;
            if ((addr & 0xFFFFFF00u) == 0xCC002000u && fields >= lo && fields <= hi)
                std::fprintf(stderr, "[vi%s] field=%llu half=%u off=%02x size=%u v=%llx pc=%08x lr=%08x\n", write ? "wr" : "rd",
                             (unsigned long long)fields, vi_half_line, addr & 0xFFu, size, (unsigned long long)value, cpu.pc, cpu.lr);
        }
        if (!opt.trace_mmio) return;
        int& seen = mmio_trace_seen[addr];
        if (seen < opt.trace_mmio) {
            ++seen;
            std::fprintf(stderr, "[mmio%s] t=%.3f addr=%08x size=%u v=%llx pc=%08x\n",
                         write ? "wr" : "rd", double(now) / double(kCpuHz), addr, size,
                         (unsigned long long)value, cpu.pc);
        }
    }
    void trace_spr_access(u16 spr, bool write, u32 value, u32 cia) {
        if (!opt.trace_spr) return;
        int& seen = spr_trace_seen[spr];
        if (seen < opt.trace_spr) {
            ++seen;
            std::fprintf(stderr, "[spr%s] t=%.3f spr=%u v=%08x cia=%08x\n", write ? "wr" : "rd",
                         double(now) / double(kCpuHz), spr, value, cia);
        }
    }
    [[noreturn]] void loud_stop(const char* what, u32 detail) {
        auto word_at = [&](u32 guest) -> u32 {
            const uint8_t* q = ram_ptr(guest, 4);
            return q ? rd32be(q) : 0xDEADBEEFu;
        };
        char buf[640];
        std::snprintf(buf, sizeof buf,
                      "%s (detail=%08x pc=%08x lr=%08x ctr=%08x r3=%08x r4=%08x r5=%08x r30=%08x r31=%08x t=%.3f fields=%llu "
                      "guard=%08x heapbase=%08x heapcount=%08x curheap=%08x sdabase=%08x)",
                      what, detail, cpu.pc, cpu.lr, cpu.ctr, cpu.gpr[3], cpu.gpr[4], cpu.gpr[5], cpu.gpr[30],
                      cpu.gpr[31], double(now) / double(kCpuHz), (unsigned long long)fields,
                      word_at(0x802A2CB0u), word_at(0x802A3090u), word_at(0x802A3094u), word_at(0x80036564u),
                      cpu.gpr[13]);
        if (const char* dump = BENV("SHADOW_DUMP_RAM")) { // diagnostics: guest RAM at the stop
            if (FILE* f = std::fopen(dump, "wb")) {
                std::fwrite(ram, 1, kRamSize, f);
                std::fclose(f);
            }
        }
        dump_stack();
        die(buf);
    }
    void dump_stack() {
        const u32 sp = cpu.gpr[1];
        std::fprintf(stderr, "[stack] sp=%08x chain:", sp);
        int shown = 0;
        for (u32 off = 0; off < 512 && shown < 16; off += 4) {
            const uint8_t* q = ram_ptr(sp + off, 4);
            if (!q) break;
            const u32 v = rd32be(q);
            if (v >= 0x80003100u && v < 0x80099000u && (v & 3) == 0) {
                std::fprintf(stderr, " %08x", v);
                ++shown;
            }
        }
        std::fprintf(stderr, "\n");
    }
};

// ------------------------------------------------------------- helpers
u32 rtc_seconds_since_2000(u64 guest_cycles) {
    // 2000-01-01 00:00:00 UTC .. guest elapsed. One guest second is one
    // real second at full speed; the IPL RTC is only ever read for the
    // card/SRAM timestamps, so any consistent clock is acceptable here.
    return u32(946684800ull - 946684800ull + guest_cycles / kCpuHz);
}

void card_flush(Machine& m) {
    if (!m.card_dirty || m.card_path.empty()) return;
    FILE* f = std::fopen(m.card_path.c_str(), "r+b");
    if (!f) f = std::fopen(m.card_path.c_str(), "wb");
    if (f) {
        std::fwrite(m.card.data(), 1, m.card.size(), f);
        std::fclose(f);
        m.card_dirty = false;
    }
}

void exi_update_irq(Machine& m) {
    bool any = false;
    for (int ch = 0; ch < 3; ++ch) {
        const u32 csr = m.exi_csr[ch];
        if (((csr & 0x3) == 0x3) || ((csr & 0xC) == 0xC) || ((csr & 0xC00) == 0xC00)) any = true;
    }
    m.pi_set(Machine::PI_EXI, any);
}

// Address bytes of the card read/erase/program commands pack a 25-bit
// byte address across four following bytes (sector/page/offset fields).
u32 mc_addr_with(u32 addr, u32 pos, u8 b) {
    static const u8 shift[5] = {0, 17, 9, 7, 0};
    static const u8 width[5] = {0, 8, 8, 2, 7};
    if (pos == 0 || pos > 4) return addr;
    const u32 v = (u32(b) & ((1u << width[pos]) - 1u)) << shift[pos];
    return pos == 1 ? v : addr | v;
}

u8 mc_byte(Machine& m, u8 b) {
    u8 out = 0xFF;
    const u32 size = u32(m.card.size());
    if (m.mc_pos == 0) {
        m.mc_cmd = b;
        if (b == 0x89) { // clear status
            m.mc_status &= ~0x18u;
            m.mc_status |= 0x01;
            m.mc_irq_set = false;
            m.mc_pos = 0;
            return 0xFF;
        }
    } else {
        switch (m.mc_cmd) {
        case 0x00: // Nintendo ID: dummy, then card size code in Mbit
            out = m.mc_pos == 1 ? 0x80 : u8((size >> 17) >> (24 - ((m.mc_pos - 2) & 3) * 8));
            break;
        case 0x52: // read array
            m.mc_addr = mc_addr_with(m.mc_addr, m.mc_pos, b);
            if (m.mc_pos > 1 && !m.card.empty()) {
                out = m.card[m.mc_addr & (size - 1)];
                if (m.mc_pos >= 9)
                    m.mc_addr = (m.mc_addr & ~0x1FFu) | ((m.mc_addr + 1) & 0x1FF);
            }
            break;
        case 0x83: out = m.mc_status; break; // read status
        case 0x85: out = u8((m.mc_pos & 1) ? 0x21 : 0xC2); break; // flash ID 0xC221
        case 0xF1: // sector erase (takes effect at deselect)
            if (m.mc_pos <= 2) m.mc_addr = mc_addr_with(m.mc_addr, m.mc_pos, b);
            break;
        case 0x81: // set interrupt switch
            if (m.mc_pos == 1) m.mc_irq_switch = b;
            break;
        case 0xF2: // page program (buffered until deselect)
            if (m.mc_pos <= 4) m.mc_addr = mc_addr_with(m.mc_addr, m.mc_pos, b);
            else m.mc_buf[(m.mc_pos - 5) & 0x7F] = b;
            break;
        default: break;
        }
    }
    ++m.mc_pos;
    return out;
}

void mc_select(Machine& m, bool on) {
    if (on) {
        m.mc_pos = 0;
        return;
    }
    static const bool trace = BENV("SHADOW_TRACE_MC") != nullptr;
    if (trace && m.mc_cmd != 0x83 && m.mc_cmd != 0x89)
        std::fprintf(stderr, "[mc] cmd=%02x addr=%06x bytes=%u t=%.4f pc=%08x\n", m.mc_cmd, m.mc_addr, m.mc_pos,
                     double(m.now) / double(kCpuHz), m.cpu.pc);
    const u32 size = u32(m.card.size());
    if (!m.card.empty() && m.mc_cmd == 0xF1 && m.mc_pos > 2) {
        const u32 base = (m.mc_addr & (size - 1)) & ~0x1FFFu;
        std::memset(m.card.data() + base, 0xFF, 0x2000);
        m.card_dirty = true;
        m.mc_status |= 0x80; // busy
        m.mc_status &= ~0x01u;
        m.schedule(EV_MC_DONE, m.now + 5000);
    } else if (!m.card.empty() && m.mc_cmd == 0xF4 && m.mc_pos > 2) {
        std::memset(m.card.data(), 0xFF, size);
        m.card_dirty = true;
        m.mc_status &= ~0x80u;
    } else if (!m.card.empty() && m.mc_cmd == 0xF2 && m.mc_pos >= 5) {
        for (u32 i = 0, n = m.mc_pos - 5; i < n; ++i) {
            m.card[m.mc_addr & (size - 1)] = m.mc_buf[i & 127];
            m.mc_addr = (m.mc_addr & ~0x1FFu) | ((m.mc_addr + 1) & 0x1FF);
        }
        m.card_dirty = true;
        m.mc_status &= ~0x80u;
        m.schedule(EV_MC_DONE, m.now + 5000);
    }
    m.mc_cmd = 0;
}

#include "ipl_font_ansi.inc"
static void make_ipl_font_block(std::array<u8, 0x3000>& block) {
    // IPL ROM ANSI font region (ROM 0x1FCF00..0x1FFF00): the Yay0 OSFont
    // archive the SDK's OSInitFont reads. Built by scripts/make_ipl_font.py
    // from DejaVu Sans glyphs (Nintendo's ROM font is not used or shipped).
    static_assert(sizeof(kIplFontAnsi) <= 0x3000, "IPL font exceeds the ROM read");
    block.fill(0);
    std::memcpy(block.data(), kIplFontAnsi, sizeof(kIplFontAnsi));
}

u8 ipl_byte(Machine& m, u8 in) {
    if (m.ipl_cmd_bytes < 4) {
        m.ipl_cmd = (m.ipl_cmd << 8) | in;
        if (++m.ipl_cmd_bytes == 4) {
            if (BENV("SHADOW_TRACE_IPL"))
                std::fprintf(stderr, "[ipl] cmd=%08x wr=%d addr=%06x t=%.4f\n", m.ipl_cmd, (m.ipl_cmd >> 31) & 1,
                             (m.ipl_cmd >> 6) & 0x1FFFFFFu, double(m.now) / double(kCpuHz));
            wr32be(m.sram, rtc_seconds_since_2000(m.now));
            if (m.card.size() >= 20) {
                u8 flash_id[12];
                u8 checksum = 0;
                hashi_mc_flash_id(m.card.data(), flash_id, &checksum);
                // SRAM (after the 4-byte RTC): OSSram is 0x14 bytes, then
                // OSSramEx: flashID[slot A] at +0x00, flashIDCheckSum[slot A]
                // at +0x26. The SDK's card check (VerifyID) compares both
                // with the card's ID block.
                std::memcpy(m.sram + 4 + 0x14, flash_id, 12);
                m.sram[4 + 0x14 + 0x26] = checksum;
            }
        }
        return 0xFF;
    }
    const bool write = (m.ipl_cmd >> 31) & 1;
    const u32 addr = (m.ipl_cmd >> 6) & 0x1FFFFFFu;
    if (addr >= 0x800000 && addr < 0x800000 + sizeof(m.sram)) {
        const u32 i = (addr - 0x800000 + m.ipl_cursor++) % u32(sizeof(m.sram));
        if (write) {
            m.sram[i] = in;
            return 0xFF;
        }
        return m.sram[i];
    }
    if (addr >= 0x800400 && addr < 0x800450) {
        if (write && addr == 0x800400 && in) {
            if (in == '\r' || in == '\n' || m.uart_n == int(sizeof(m.uart_line) - 1)) {
                m.uart_line[m.uart_n] = 0;
                if (m.uart_n) std::fprintf(stderr, "[os] %s\n", m.uart_line);
                m.uart_n = 0;
            } else {
                m.uart_line[m.uart_n++] = char(in);
            }
        }
        return 0;
    }
    if (addr < 0x200000 && !write) {
        const u32 off = addr + m.ipl_cursor++;
        if (addr >= 0x1FCF00 && addr < 0x1FCF00 + 0x3000 && off >= 0x1FCF00 && off < 0x1FCF00 + 0x3000) {
            const u8 b = m.ipl_font[off - 0x1FCF00];
            if (BENV("SHADOW_TRACE_FONT") && (m.ipl_cursor <= 16 || (m.ipl_cursor & 0xFF) == 1))
                std::fprintf(stderr, "[font] block=%06x cur=%u b=%02x\n", addr, m.ipl_cursor - 1, b);
            return b;
        }
        if (addr >= 0x1AFF00 && addr < 0x1FCF00)
            m.loud_stop("IPL ROM SJIS font read (this host reports an ANSI console)", addr);
        return 0; // rest of IPL ROM (boot code) is not provided
    }
    return 0;
}

int exi_device(const Machine& m, int ch) {
    const u32 cs = (m.exi_csr[ch] >> 7) & 7u;
    return (cs & 1) ? 0 : (cs & 2) ? 1 : (cs & 4) ? 2 : -1;
}

u8 exi_byte(Machine& m, int ch, int dev, u8 in) {
    if (ch == 0 && dev == 1) return ipl_byte(m, in);
    if (ch == 0 && dev == 0 && !m.card.empty()) return mc_byte(m, in);
    return 0xFF; // no device on this channel: the line reads as idle
}

void exi_write_csr(Machine& m, int ch, u32 v) {
    const int old_dev = exi_device(m, ch);
    u32 csr = (m.exi_csr[ch] & ~0x3FF5u) | (v & 0x3FF5u);
    if (v & 0x2) csr &= ~0x2u;     // EXIINT clear
    if (v & 0x8) csr &= ~0x8u;     // TCINT clear
    if (v & 0x800) csr &= ~0x800u; // EXTINT clear
    m.exi_csr[ch] = csr;
    const int dev = exi_device(m, ch);
    if (dev != old_dev && ch == 0) {
        m.ipl_cmd_bytes = 0;
        m.ipl_cursor = 0;
        if (old_dev == 0) mc_select(m, false);
        if (dev == 0) mc_select(m, true);
    }
    exi_update_irq(m);
}

// -------------------------------------------------------------- DSP mail
void dsp_update_irq(Machine& m) { m.pi_set(Machine::PI_DSP, ((m.dspcr >> 1) & m.dspcr & 0xA8u) != 0); }
void dsp_raise(Machine& m, u16 bit) {
    m.dspcr |= bit;
    dsp_update_irq(m);
}
void dsp_push(Machine& m, u32 mail, bool irq) {
    if (m.dsp_trace_left > 0) {
        --m.dsp_trace_left;
        std::fprintf(stderr, "[dsp] dsp->cpu %08x irq=%d pc=%08x\n", mail, int(irq), m.cpu.pc);
    }
    if (m.dsp_mail.size() >= 64) return;
    if (irq && m.dsp_mail.empty()) dsp_raise(m, 0x80);
    m.dsp_mail.push_back(mail);
}
void dsp_set_ucode(Machine& m, int u) {
    m.ucode = u;
    m.dsp_mail.clear();
    m.rom_param = 0;
    m.ax_state = 0;
    if (u == 1) dsp_push(m, 0x8071FEEDu, false);      // DSP ROM hello
    else if (u == 2) dsp_push(m, 0x80544348u, false); // INIT hello ("DSCH")
    else if (u == 3) dsp_push(m, 0xDCD10000u, true);  // AX microcode started: DSP_INIT
    else if (u == 4) {                                 // JAudio started: DSP_INIT, then the mail its
        m.jaudio = {};                                 // init callback (DspHandShake) waits for and drops
        dsp_push(m, 0xDCD10000u, true);
        dsp_push(m, 0xF3550000u, false);
    }
}
// One JAudio sub-frame (80 samples), as the game's own DSP program does it
// (docs/JAUDIO-DSP.md, read from jdsp[] with gcdsptool): every enabled voice is
// decoded from ARAM (AFC ADPCM or PCM), resampled by its 4.12 pitch through the
// 4-tap filter table the setup command handed over, and added into the DSP's
// buses through its six sends or its auto-mixer, with the volume ramps; the
// buses are folded to stereo (surround matrix), scaled by the mixer level and
// written as 80 samples per channel into the sync frame's output buffers. Voice
// state the program keeps in the voice record is kept there (position, phase,
// resampler history, send volumes, done). Not yet: the effects lines (reverb)
// and the oscillator sources (silent); send delays.
namespace jaudio {
constexpr u32 kSub = 80;
s16 sat16(s32 v) { return s16(std::clamp(v, -32768, 32767)); }
u16 r16(const u8* p) { return rd16be(p); }
s16 rs16(const u8* p) { return s16(rd16be(p)); }
// Bus storage: DSP data-memory word addresses 0x0900..0x0FFF.
struct Buses {
    s32 w[0x700] = {};
    s32* at(u32 addr) { return (addr >= 0x900 && addr + kSub <= 0x1000) ? w + (addr - 0x900) : nullptr; }
};
} // namespace jaudio

// Decode n source samples of voice v into out, from its ARAM data, keeping the
// host decoder state; past the end of a non-looping sample: zeros, and done.
void jaudio_fetch(Machine& m, u32 i, u8* v, s16* out, u32 n) {
    Machine::JAudio::Dec& d = m.jaudio.dec[i];
    const u16 src = jaudio::r16(v + 0x100);
    const u32 base = rd32be(v + 0x118);
    const u32 end = rd32be(v + 0x114), loop = rd32be(v + 0x110);
    const bool looping = jaudio::r16(v + 0x102) != 0;
    const u8* aram = m.aram.data();
    const u32 aram_mask = u32(m.aram.size()) - 1;
    auto aram8 = [&](u32 a) { return aram[a & aram_mask]; };
    const u32 blk_bytes = src == 9 ? 9 : 5; // AFC high / low quality: 16 samples a block
    auto decode_block = [&](u32 block) {
        const u32 a = base + block * blk_bytes;
        const u8 hdr = aram8(a);
        const u32 scale = hdr >> 4, ci = hdr & 15;
        const u8* f = m.ram + (m.jaudio.adpcm_filters & 0x01FFFFFFu) + ci * 4;
        const s32 c0 = s16(rd16be(f)), c1 = s16(rd16be(f + 2));
        for (u32 k = 0; k < 16; ++k) {
            s32 nib;
            if (blk_bytes == 9) {
                const u8 b = aram8(a + 1 + k / 2);
                nib = (k & 1) ? (b & 15) : (b >> 4);
                if (nib & 8) nib -= 16;
                nib <<= scale;
            } else { // low quality: 2-bit samples
                const u8 b = aram8(a + 1 + k / 4);
                nib = (b >> (6 - 2 * (k & 3))) & 3;
                if (nib & 2) nib -= 4;
                nib <<= scale + 2;
            }
            const s32 s = jaudio::sat16(nib + ((c0 * d.yn1 + c1 * d.yn2) >> 11));
            d.yn2 = d.yn1;
            d.yn1 = s16(s);
            d.blk[k] = s16(s);
        }
        d.blk_index = block;
        d.blk_valid = true;
    };
    for (u32 k = 0; k < n; ++k) {
        if (d.pos >= end) {
            if (looping && end > loop) {
                d.pos = loop;
                d.yn1 = jaudio::rs16(v + 0x104);
                d.yn2 = jaudio::rs16(v + 0x106);
                d.blk_valid = false;
                d.loop_restart = true;
            } else {
                for (; k < n; ++k) out[k] = 0;
                d.ended = true;
                return;
            }
        }
        s16 s = 0;
        switch (src) {
        case 9: case 5: {
            const u32 block = d.pos / 16;
            if (!d.blk_valid || d.blk_index != block) {
                d.loop_restart = false;
                decode_block(block);
            }
            s = d.blk[d.pos % 16];
            break;
        }
        case 0x10: s = s16((u16(aram8(base + 2 * d.pos)) << 8) | aram8(base + 2 * d.pos + 1)); break;
        case 8: s = s16(u16(aram8(base + d.pos)) << 8); break;
        default: s = 0; break;
        }
        out[k] = s;
        ++d.pos;
    }
}

void jaudio_voices(Machine& m, u64 map) {
    using namespace jaudio;
    Machine::JAudio& j = m.jaudio;
    if (j.sub_frame >= j.sub_frames) return;
    Buses b;
    const u32 base = j.voice_buf & 0x01FFFFFFu;
    const u8* rt = m.ram + (j.render_tables & 0x01FFFFFFu); // 4-tap sets (words 0..255), pan law (words 0x200..)
    if (u64(j.render_tables & 0x01FFFFFFu) + 0x500 > kRamSize) m.loud_stop("JAudio: render tables outside RAM", j.render_tables);
    auto pan_t = [&](u32 k) { return s32(s16(rd16be(rt + 2 * (0x200 + (k & 0x7F))))); };
    for (u32 i = 0; i < j.voices && i < 64; ++i) {
        if (!((map >> (63 - i)) & 1)) continue;
        if (u64(base) + (i + 1) * 0x180u > kRamSize) m.loud_stop("JAudio: voice buffer outside RAM", j.voice_buf);
        u8* v = m.ram + base + i * 0x180u;
        if (!r16(v + 0x000) || r16(v + 0x002)) continue; // not enabled, or done
        Machine::JAudio::Dec& d = j.dec[i];
        if (r16(v + 0x008)) { // resetRequested: playStart
            d = {};
            wr16be(v + 0x008, 0);
        }
        const bool automix = r16(v + 0x058) != 0;
        const bool stop = r16(v + 0x10A) != 0;
        const u16 src = r16(v + 0x100);
        // 1. source samples + 4.12 resampling into 80 samples
        s16 smp[kSub] = {};
        const bool sampled = src == 5 || src == 9 || src == 8 || src == 0x10;
        if (sampled) {
            const u32 pitch = r16(v + 0x004);
            const u32 frac16 = u32(r16(v + 0x060)) << 4;
            const u32 step = pitch << 4; // 16.16
            const u32 total = frac16 + step * kSub;
            const u32 adv = total >> 16;
            std::vector<s16> buf(4 + adv + 4, 0);
            for (u32 k = 0; k < 4; ++k) buf[k] = rs16(v + 0x078 + 2 * k);
            jaudio_fetch(m, i, v, buf.data() + 4, adv);
            u32 p = frac16;
            if (pitch >= 4 * 4096) {
                for (u32 k = 0; k < kSub; ++k, p += step) smp[k] = buf[4 + std::min<u32>(p >> 16, adv ? adv - 1 : 0)];
            } else {
                for (u32 k = 0; k < kSub; ++k, p += step) {
                    const u32 idx = p >> 16, set = ((p >> 8) & 0xFC);
                    s64 acc = 0;
                    for (u32 t = 0; t < 4; ++t) acc += s64(buf[idx + t]) * s16(rd16be(rt + 2 * (set + t)));
                    smp[k] = sat16(s32(acc >> 15));
                }
            }
            wr16be(v + 0x060, u16((total >> 4) & 0xFFF));
            for (u32 k = 0; k < 4; ++k) wr16be(v + 0x078 + 2 * k, u16(buf[adv + k]));
            wr16be(v + 0x066, u16(smp[kSub - 1]));
            wr32be(v + 0x068, d.pos);
        }
        // 2. into the buses
        auto add = [&](u32 bus, s32 vol, s32 step_) {
            s32* dst = b.at(bus);
            if (!dst || (vol == 0 && step_ == 0)) return;
            for (u32 k = 0; k < kSub; ++k) {
                if (k == 64) vol += step_;
                // the product goes into the high word of a 40-bit accumulator with the
                // multiplier's x2 mode off (M0): sample * volume >> 16
                dst[k] = sat16(dst[k] + s32((s64(smp[k]) * vol) >> 16));
            }
        };
        if (automix) {
            s32 cur = s16(r16(v + 0x054)), tgt = s16(r16(v + 0x056));
            if (stop) {
                tgt = cur >> 1;
                wr16be(v + 0x056, u16(tgt));
                if (tgt == 0) { wr16be(v + 0x002, 1); ++j.voices_stopped; }
            }
            const u32 pd = r16(v + 0x050), pan = (pd >> 8) & 0x7F, dol = pd & 0x7F;
            const s32 g[4] = {(pan_t(127 - pan) * pan_t(127 - dol)) >> 16, (pan_t(pan) * pan_t(127 - dol)) >> 16,
                              (pan_t(127 - pan) * pan_t(dol)) >> 16, (pan_t(pan) * pan_t(dol)) >> 16};
            static const u32 bus[4] = {0x0D00, 0x0D60, 0x0F40, 0x0CA0};
            if (sampled || src == 6)
                for (u32 k = 0; k < 4; ++k) add(bus[k], (g[k] * cur) >> 16, ((g[k] * (tgt - cur)) >> 16) >> 5);
            wr16be(v + 0x054, u16(tgt));
        } else {
            u32 any = 0;
            for (u32 k = 0; k < 6; ++k) {
                u8* s = v + 0x010 + 8 * k;
                s32 cur = s16(r16(s + 4));
                const s32 tgt = s16(r16(s + 2));
                if (stop) {
                    cur >>= 1;
                    wr16be(s + 4, u16(cur));
                    any |= u32(cur);
                    continue;
                }
                const s32 st = (tgt - cur) >> 5;
                if (sampled || src == 6) add(r16(s), cur, st);
                wr16be(s + 4, u16(cur + st));
            }
            if (stop && !any) { wr16be(v + 0x002, 1); ++j.voices_stopped; }
        }
        if (sampled && d.ended && !stop) {
            wr16be(v + 0x00A, 1); // endReached
            wr16be(v + 0x002, 1); // done
            ++j.voices_ended;
        }
    }
    // 3. fold to stereo (surround matrix), mixer level, 80 samples per channel out
    s32* fl = b.at(0x0D00); s32* fr = b.at(0x0D60);
    const s32* rl = b.at(0x0F40); const s32* rr = b.at(0x0CA0); const s32* ce = b.at(0x09A0); const s32* ax = b.at(0x0FA0);
    const s32 level = s32(j.mixer_level);
    u8* outl = m.ram_ptr(j.out_left + 2 * kSub * j.sub_frame, 2 * kSub);
    u8* outr = m.ram_ptr(j.out_right + 2 * kSub * j.sub_frame, 2 * kSub);
    if (!outl || !outr) m.loud_stop("JAudio: output buffer outside RAM", j.out_left);
    for (u32 k = 0; k < kSub; ++k) {
        const s32 c = (ce[k] * 0x5A82) >> 15;
        const s32 l = sat16(fl[k] + rl[k] + ((rr[k] * -0x47E0) >> 15) + c);
        const s32 r = sat16(fr[k] + rr[k] + ((rl[k] * -0x47E0) >> 15) + c - ax[k]);
        wr16be(outl + 2 * k, u16(sat16((l * level) >> 12)));
        wr16be(outr + 2 * k, u16(sat16((r * level) >> 12)));
    }
}

void dsp_mail_from_cpu(Machine& m, u32 mail) {
    if (m.dsp_trace_left > 0) {
        --m.dsp_trace_left;
        std::fprintf(stderr, "[dsp] cpu->dsp %08x (ucode %d) pc=%08x\n", mail, m.ucode, m.cpu.pc);
    }
    if (m.ucode == 1) { // DSP ROM microcode: parameter upload words
        if (!m.rom_param) {
            if ((mail & 0xFFFF0000u) != 0x80F30000u)
                dsp_push(m, 0xFEEE0000u | (mail & 0xFFFF), false);
            else
                m.rom_param = mail;
        } else {
            if (m.rom_param == 0x80F3A001u) m.rom_ucode_addr = mail;
            if (m.rom_param == 0x80F3A002u) m.rom_ucode_len = mail & 0xFFFF;
            if (m.rom_param == 0x80F3D001u) {
                m.rom_param = 0;
                // The uploaded microcode, by its fingerprint: only the ones whose
                // command protocol the host has been checked against. JAudio (Super
                // Mario Sunshine's jdsp[], 7,392 bytes); AX as Yu-Gi-Oh! The Falsebound
                // Kingdom uploads it (0x1F20 bytes), as Harvest Moon: A Wonderful
                // Life does (0x19E0 bytes) and as Power Rangers: Dino Thunder does (0x1EC0 bytes, AX
                // library of Dec 2 2003) and as Battalion Wars does (0x1F00 bytes, AX library of
                // Apr 5 2004; its parameter blocks checked there from dumps) (their command lists go through the same
                // frame, which stops loudly on any command it does not know, and a
                // voice that turns on the newer low-pass block stops it too).
                // Anything else is a loud stop that names its fingerprint, never AX
                // by default.
                u64 h = 0xcbf29ce484222325ull;
                const u32 a = m.rom_ucode_addr & 0x01FFFFFFu, n = m.rom_ucode_len;
                if (u64(a) + n <= kRamSize)
                    for (u32 i = 0; i < n; ++i) h = (h ^ m.ram[a + i]) * 0x100000001b3ull;
                const bool jaudio = n == 0x1CE0 && h == 0x598CD1528550A1E3ull;
                const bool ax = (n == 0x1F20 && h == 0x78B0D72937588197ull) || (n == 0x19E0 && h == 0x22F550C4A656EDE8ull) ||
                                (n == 0x1EC0 && h == 0xDF45D3DC67675988ull) ||
                                (n == 0x1F00 && h == 0x7708BDFA41638A48ull);  // AX library Apr 5 2004 (checked in Battalion Wars)
                std::fprintf(stderr, "shadow-gc: DSP microcode %08x+%x fnv %016llx: %s\n", a, n, (unsigned long long)h,
                             jaudio ? "JAudio" : ax ? "AX" : "unrecognised");
                if (!jaudio && !ax) m.loud_stop("unrecognised DSP microcode (its fnv above): no handler", n);
                dsp_set_ucode(m, jaudio ? 4 : 3);
                return;
            }
            m.rom_param = 0;
        }
    } else if (m.ucode == 3) { // AX microcode, mailbox-level only (no mixing yet)
        switch (m.ax_state) {
        case 0: // waiting for a command-list announcement (BABExxxx)
            if ((mail & 0xFFFF0000u) == 0xBABE0000u) {
                m.ax_state = 1;
                m.ax_words = mail & 0xFFFF;
            }
            break;
        case 1: { // command-list address: run the frame, then yield to the CPU
            std::string err;
            if (!m.ax.run(m.ram, kRamSize, m.aram.data(), u32(m.aram.size()), mail, m.ax_words, err))
                m.loud_stop(err.c_str(), mail);
            m.schedule(EV_DSP_MAIL, m.now + 2500, 0xDCD10002u); // DSP_YIELD
            m.ax_state = 2;
            break;
        }
        default: // running: resume / new list / reset mails
            if ((mail & 0xFFFF0000u) == 0xBABE0000u) {
                m.ax_state = 1;
                m.ax_words = mail & 0xFFFF;
            }
            else if (mail == 0xCDD10002u) dsp_set_ucode(m, 1); // MAIL_RESET via ROM
            break;
        }
    }
    else if (m.ucode == 4) { // JAudio: a command is a word count (0 = two words, "release halt"), then the words
        Machine::JAudio& j = m.jaudio;
        if (j.need == 0 && (mail & 0xFFFF0000u) == 0xCDD10000u) {
            // __DSPHandler's answers to DSP_FRAME_END / YIELD / DONE: CONTINUE
            // (0xCDD10003) goes on; NEW_UCODE (0xCDD10001) would switch tasks.
            if (mail != 0xCDD10003u) m.loud_stop("JAudio: task switch requested (not implemented)", mail);
            return;
        }
        if (j.need == 0) {
            if (mail > 64) m.loud_stop("JAudio: command word count out of range", mail);
            j.halt_cmd = mail == 0;
            j.need = mail ? mail : 2;
            j.cmd.clear();
            return;
        }
        j.cmd.push_back(mail);
        if (--j.need) return;
        ++j.commands;
        // DSP to CPU: DSP_SYNC with the interrupt, then the JAudio mail the
        // request callback (syncDSP / DspFinishWork) reads.
        auto reply = [&](u32 jmail, u64 delay) { m.schedule(EV_DSP_MAIL, m.now + delay, jmail); };
        if (j.halt_cmd) { // release halt: render the next sub-frame of the sync frame
            if (!j.frame) return; // before the first sync frame (the audio thread not yet up)
            jaudio_voices(m, (u64(j.cmd[0]) << 32) | j.cmd[1]); // the enable map: voice 0 in bit 63
            reply(0xF355FF00u | (j.sub_frame & 0xFFu), 20000); // the microcode mails 0xFF00 | sub-frame index
            ++j.sub_frame;
            ++j.sub_frames_done;
            if (j.sub_frame >= j.sub_frames) j.frame = false;
            return;
        }
        switch (j.cmd[0] >> 24) {
        case 0x81: // setup: voice count, voice buffer, render tables, ADPCM filters, effects buffer
            if (j.cmd.size() != 5) m.loud_stop("JAudio: setup with an unexpected length", u32(j.cmd.size()));
            j.voices = j.cmd[0] & 0xFFFF; j.voice_buf = j.cmd[1]; j.render_tables = j.cmd[2];
            j.adpcm_filters = j.cmd[3]; j.fx_buf = j.cmd[4];
            std::fprintf(stderr, "shadow-gc: JAudio setup: %u voices at %08x, tables %08x, filters %08x, effects %08x\n",
                         j.voices, j.voice_buf, j.render_tables, j.adpcm_filters, j.fx_buf);
            reply(0xF3550000u | (j.cmd[0] >> 16), 2500); // the callback's id: the command's top half
            break;
        case 0x82: // sync frame: sub-frames, mixer level, left and right output
            if (j.cmd.size() != 3) m.loud_stop("JAudio: sync frame with an unexpected length", u32(j.cmd.size()));
            j.sub_frames = (j.cmd[0] >> 16) & 0xFF; j.mixer_level = j.cmd[0] & 0xFFFF;
            j.out_left = j.cmd[1]; j.out_right = j.cmd[2];
            j.sub_frame = 0;
            j.frame = j.sub_frames != 0;
            break;
        default:
            m.loud_stop("JAudio: unknown command", j.cmd[0]);
        }
        return;
    }
    // ucode 0/2 (none/INIT): mails are accepted and dropped; the INIT
    // task-switch sequence is handled when the game uploads tasks there.
}

// ------------------------------------------------------------ DTK audio
// Streaming (DTK) side: AISCNT runs at the AFR rate while PSTAT is set.
u32 ai_rate(const Machine& m) { return (m.ai_ctrl & 0x2) ? 48000 : 32000; }
bool ai_playing(const Machine& m) { return (m.ai_ctrl & 0x1) != 0; }
// AI-DMA side (DSP audio out of main RAM): its own rate bit.
u32 aid_rate(const Machine& m) { return (m.ai_ctrl & 0x40) ? 32000 : 48000; }
u32 ai_counter(const Machine& m) {
    if (!ai_playing(m)) return m.ai_scnt_base;
    return m.ai_scnt_base + u32((m.now + m.slice_extra - m.ai_count_base_cycles) * ai_rate(m) / kCpuHz);
}
void ai_rebase(Machine& m) {
    m.ai_scnt_base = ai_counter(m);
    m.ai_count_base_cycles = m.now + m.slice_extra;
}
void ai_update_irq(Machine& m) { m.pi_set(Machine::PI_AI, (m.ai_ctrl & 0xC) == 0xC); }
// AIINT fires when the counter reaches AIIT.
void ai_schedule(Machine& m) {
    m.cancel(EV_AI_IT);
    if (!ai_playing(m)) return;
    const u32 left = m.ai_it - m.ai_scnt_base;
    if (!left) return;
    const u64 rate = ai_rate(m);
    m.schedule(EV_AI_IT, m.ai_count_base_cycles + (u64(left) * kCpuHz + rate - 1) / rate);
}

void dtk_advance(Machine& m) {
    if (m.dtk_stream && ai_playing(m)) {
        const double samples = double(m.now - m.dtk_last_cycle) * double(ai_rate(m)) / double(kCpuHz) + m.dtk_frac;
        u64 blocks = u64(samples / 28.0);
        m.dtk_frac = samples - double(blocks) * 28.0;
        while (blocks-- && m.dtk_stream) {
            if (m.dtk_pos >= m.dtk_start + m.dtk_len) {
                m.dtk_pos = m.dtk_start = m.dtk_next_start;
                m.dtk_len = m.dtk_next_len;
                if (m.dtk_stop_at_end) {
                    m.dtk_stop_at_end = false;
                    m.dtk_stream = false;
                    break;
                }
            }
            if (!m.disc.is_disc() && m.dtk_len == 0) break;
            uint8_t frame[32];
            m.disc.read_at(m.dtk_pos, frame, 32);
            int16_t lr[56];
            hashi_dtk_decode(&m.dtk_hist, frame, lr);
            uint8_t be_rl[28 * 4];
            for (int i = 0; i < 28; ++i) {
                wr16be(be_rl + 4 * i, uint16_t(lr[2 * i + 1])); // R first on the wire
                wr16be(be_rl + 4 * i + 2, uint16_t(lr[2 * i]));
            }
            const u32 vol_l = m.ai_volume & 0xFF, vol_r = (m.ai_volume >> 8) & 0xFF;
            m.eop.audio(1, be_rl, 28, ai_rate(m), vol_l, vol_r);
            m.dtk_pos += 32;
        }
    } else {
        m.dtk_frac = 0;
    }
    m.dtk_last_cycle = m.now;
}

// ------------------------------------------------------------ DVD / DI
void di_update_irq(Machine& m) {
    const u32 sr = m.di_regs[0];
    m.pi_set(Machine::PI_DI, ((sr & 0x18) == 0x18) || ((sr & 0x6) == 0x6) || ((sr & 0x60) == 0x60));
}

void di_start(Machine& m) {
    const u32 cmd = m.di_regs[2] >> 24;
    const u32 len = m.di_regs[6];
    if (m.di_trace_left > 0) {
        --m.di_trace_left;
        std::fprintf(stderr, "[di] cmd=%02x off=%08x len=%x mar=%08x dmalen=%x sr=%x pc=%08x field=%llu\n", cmd, m.di_regs[3] << 2,
                     m.di_regs[4], m.di_regs[5], m.di_regs[6], m.di_regs[0], m.cpu.pc, (unsigned long long)m.fields);
    }
    u64 delay = 20000;
    switch (cmd) {
    case 0xA8: { // read
        uint8_t* dst = m.ram_ptr(m.di_regs[5], m.di_regs[4]);
        if (dst)
            m.disc.read_at(u64(m.di_regs[3]) << 2, dst, m.di_regs[4]);
        else
            std::fprintf(stderr, "[di] read to unmapped mar=%08x len=%x\n", m.di_regs[5], m.di_regs[4]);
        delay += m.di_regs[4] / 8;
        m.di_regs[5] += len;
        m.di_regs[6] = 0;
        break;
    }
    case 0x12: { // inquiry
        if (len >= 0x20) {
            uint8_t* p = m.ram_ptr(m.di_regs[5], 0x20);
            if (p) {
                std::memset(p, 0, 0x20);
                wr16be(p + 2, 0x0002);
                wr16be(p + 4, 0x0020);
                wr32be(p + 8, 0x20020402);
            }
        }
        m.di_regs[5] += len;
        m.di_regs[6] = 0;
        break;
    }
    case 0xE0: // request error: none
        m.di_regs[8] = 0;
        break;
    case 0xE1: { // audio streaming request
        dtk_advance(m);
        const u32 sub = (m.di_regs[2] >> 16) & 0xFF;
        if (sub == 0) {
            const u64 off = u64(m.di_regs[3]) << 2;
            const u32 alen = m.di_regs[4];
            if (!off && !alen) {
                m.dtk_stop_at_end = true;
            } else if (!m.dtk_stop_at_end) {
                m.dtk_next_start = off;
                m.dtk_next_len = alen;
                if (!m.dtk_stream) {
                    m.dtk_start = off;
                    m.dtk_len = alen;
                    m.dtk_pos = off;
                    m.dtk_frac = 0;
                    m.dtk_stream = true;
                    m.dtk_hist = {};
                }
            }
        } else if (sub == 1) {
            m.dtk_stop_at_end = false;
            m.dtk_stream = false;
        }
        m.di_regs[8] = 0;
        break;
    }
    case 0xE2: { // audio streaming state
        const u32 sub = (m.di_regs[2] >> 16) & 0xFF;
        m.di_regs[8] = sub == 0 ? u32(m.dtk_stream) : sub == 1 ? u32((m.dtk_pos & ~0x7FFFull) >> 2)
                         : sub == 2 ? u32(m.dtk_start >> 2) : u32(m.dtk_len);
        break;
    }
    case 0xE4: // audio buffer configuration
        m.di_regs[8] = 0;
        break;
    default:
        if (m.di_trace_left > 0 || true)
            std::fprintf(stderr, "[di] unsupported command %08x (treated as completed with no error)\n", m.di_regs[2]);
        m.di_regs[8] = 0;
        m.di_regs[5] += len;
        m.di_regs[6] = 0;
        break;
    }
    m.di_started = true;
    m.schedule(EV_DI_DONE, m.now + delay);
}

Machine* g_machine = nullptr;

// ------------------------------------------------------------------ GX
// Direct GX (the core's nimbus_hand_gx.h): a hooked GXBegin opens a draw
// in the core's gather-pipe buffer (3-byte header + vertex bytes). This is
// the host-side nimbus_gx_lift callback: a complete draw leaves as ONE
// NGX_DRAW record; bytes that outgrow the core's buffer are kept aside
// until the draw completes. No FIFO byte stream is ever sent to the
// renderer.
struct LiftLog { int mode; u32 open, acc, n, pc; u8 head[4]; };
LiftLog g_lift_log[16];
unsigned g_lift_pos = 0;
void host_gx_lift(int mode) {
    Machine& m = *g_machine;
    if (!m.gp_buf || !m.gp_n || !m.gx_draw_open) return;
    const u32 open = *m.gx_draw_open;
    if (!open) return;
    const u32 n = *m.gp_n;
    {
        LiftLog& l = g_lift_log[g_lift_pos++ % 16];
        l = {mode, open, u32(m.gp_acc.size()), n, m.cpu.pc, {}};
        std::memcpy(l.head, m.gp_acc.empty() ? m.gp_buf : m.gp_acc.data(), 4);
    }
    if (u64(m.gp_acc.size()) + n >= open) {
        const u32 used = open - u32(m.gp_acc.size());
        std::vector<u8> draw;
        draw.reserve(open);
        draw.insert(draw.end(), m.gp_acc.begin(), m.gp_acc.end());
        draw.insert(draw.end(), m.gp_buf, m.gp_buf + used);
        if (open < 3) m.loud_stop("open GX draw smaller than its header", open);
        const u32 op = draw[0];
        const u32 count = (u32(draw[1]) << 8) | u32(draw[2]);
        m.eop.gx_draw(op, count, draw.data() + 3, open - 3u);
        m.gp_acc.clear();
        std::memmove(m.gp_buf, m.gp_buf + used, n - used);
        *m.gp_n = n - used;
        *m.gx_draw_open = 0;
        ++m.lift_draws;
    } else if (mode == 1) {
        // An incomplete draw at a command boundary: with no FIFO path it
        // cannot go on. Loud stop (never a silent fallback).
        for (unsigned i = 0; i < 16; ++i) {
            const LiftLog& l = g_lift_log[(g_lift_pos + i) % 16];
            if (l.open) std::fprintf(stderr, "[lift] mode=%d open=%u acc=%u n=%u pc=%08x head=%02x%02x%02x%02x\n", l.mode,
                                     l.open, l.acc, l.n, l.pc, l.head[0], l.head[1], l.head[2], l.head[3]);
        }
        m.loud_stop("incomplete Direct GX draw at a command boundary", open);
    } else if (mode == 0) {
        // The buffer filled mid-draw (or a flush landed mid-draw): keep the
        // bytes aside; the draw stays open and completes into one record.
        m.gp_acc.insert(m.gp_acc.end(), m.gp_buf, m.gp_buf + n);
        *m.gp_n = 0;
        ++m.lift_spills;
    }
}

// A gather-pipe store the core could not append (its buffer was full):
// make room the way the core's own blocks do, then append, so the bytes
// stay in the typed pipeline. An open draw's bytes so far are set aside
// (the draw stays open and leaves as one record); inside a GX scope the
// pending whole commands leave as records. Anything else would need a
// FIFO byte path, which this port does not have: loud stop.
// The CP link is off (a display list is recording): the bytes go into guest RAM at the PI FIFO write pointer,
// in 32-byte bursts that wrap from the FIFO's end to its base, as the console's processor interface does.
void gp_record(Machine& m, u64 value, u8 size) {
    for (int i = int(size) - 1; i >= 0; --i) {
        const u32 a = (m.pi_wptr + m.pi_burst) & 0x01FFFFFFu;
        if (a >= kRamSize) m.loud_stop("display-list byte outside guest RAM", m.pi_wptr + m.pi_burst);
        m.ram[a] = u8(value >> (8 * i));
        ++m.dl_bytes;
        if (++m.pi_burst == 32u) {
            m.pi_burst = 0;
            m.pi_wptr = m.pi_wptr == m.pi_end ? m.pi_base : m.pi_wptr + 32u;
        }
    }
}

void gp_host_store(Machine& m, u64 value, u8 size) {
    if (!m.gp_linked) {
        gp_record(m, value, size);
        return;
    }
    if (!m.gp_buf || !m.gp_n) m.loud_stop("gather-pipe store before Direct GX was wired", u32(value));
    if (*m.gp_n + size > kGpBufBytes) {
        if (m.gx_draw_open && *m.gx_draw_open) {
            host_gx_lift(0);
        } else {
            const Core& c = m.cores[m.active_core];
            if (c.spill) c.spill();
        }
    }
    if (*m.gp_n + size > kGpBufBytes)
        m.loud_stop("gather buffer full outside an open draw or GX scope (no FIFO path)", *m.gp_n);
    for (int i = int(size) - 1; i >= 0; --i) m.gp_buf[(*m.gp_n)++] = u8(value >> (8 * i));
}

void pe_update_irq(Machine& m); // fwd
// Deterministic GPU sync: the draw-done and token requests just published are
// raised here, at the end of the slice that published them (an emulated point
// that depends only on the game), once the renderer has executed them (so the
// game cannot reuse vertex or texture memory the renderer still reads).
void det_sync(Machine& m) {
    EopSession& e = m.eop;
    if (m.fin_after_token && !(m.pe_ctrl & 0x4)) { // the token is acknowledged: now the draw-done
        m.fin_after_token = false;
        m.pe_ctrl |= 0x8;
        pe_update_irq(m);
    }
    if (e.fin_req == m.det_fin_raised && e.host_tokens.empty()) return;
    m.gpu_wait_s += e.wait_executed();
    for (auto& tk : e.host_tokens)
        if (tk.at == ~0ull) tk.at = m.now;
    for (; !e.host_tokens.empty() && m.now >= e.host_tokens.front().at + kTokenLagCycles; e.host_tokens.pop_front()) {
        m.pe_token = u16(e.host_tokens.front().value);
        if (e.host_tokens.front().irq) m.pe_ctrl |= 0x4;
    }
    if (e.fin_req != m.det_fin_raised && e.host_tokens.empty()) { // a draw-done waits behind a token still in flight
        m.det_fin_raised = e.fin_req;
        if (m.pe_ctrl & 0x4) m.fin_after_token = true; // as the GPU would: the finish comes after the token's handler
        else m.pe_ctrl |= 0x8;
    }
    pe_update_irq(m);
}

void gx_flush(Machine& m) {
    host_gx_lift(0);
    m.eop.publish();
    if (m.det_sync) det_sync(m);
}

u32 vi_xfb_top(const Machine& m) {
    // VI TFBL/TFBR (0xCC00201C): bit 28 selects a 32-byte-aligned physical
    // address (low 24 bits << 5); otherwise the low 24 bits are the address.
    const u32 v = (u32(m.mmio[0x201C / 2]) << 16) | m.mmio[0x201E / 2];
    return (v & 0x10000000u) ? ((v & 0xFFFFFFu) << 5) : (v & 0xFFFFFFu);
}

u32 vi_reg32(const Machine& m, u32 off) {
    return (u32(m.mmio[(0x2000 + off) / 2]) << 16) | m.mmio[(0x2000 + off) / 2 + 1];
}
void vi_set_reg32(Machine& m, u32 off, u32 v) {
    m.mmio[(0x2000 + off) / 2] = u16(v >> 16);
    m.mmio[(0x2000 + off) / 2 + 1] = u16(v);
}
void vi_update_irq(Machine& m) {
    bool any = false;
    for (int i = 0; i < 4; ++i) {
        const u32 r = vi_reg32(m, 0x30 + 4 * i);
        if ((r & 0x80000000u) && (r & 0x10000000u)) any = true;
    }
    m.pi_set(Machine::PI_VI, any);
}

void vi_present(Machine& m) {
    gx_flush(m);
    // A game picture is a display copy (EFB -> XFB) since the last present;
    // a game can spread one picture's draws over two fields.
    if (m.eop.display_copies != m.copies_at_present) {
        m.copies_at_present = m.eop.display_copies;
        ++m.xfb_flips;
        if (m.frame_log) // field, monotonic ns at the present, REL image, draws in the picture
            std::fprintf(m.frame_log, "%llu %lld %u %llu\n", (unsigned long long)m.fields,
                         (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch()).count(),
                         m.scene_rel, (unsigned long long)(m.lift_draws - m.draws_at_present));
    }
    if (const char* r = BENV("SHADOW_TRACE_FIN")) { // diagnostics: "LO:HI" fields, GPU sync state per field
        static unsigned long long lo = std::strtoull(r, nullptr, 10), hi = std::strchr(r, ':') ? std::strtoull(std::strchr(r, ':') + 1, nullptr, 10) : ~0ull;
        if (m.fields >= lo && m.fields <= hi)
            std::fprintf(stderr, "[fin] field=%llu draw-done %u/%u tokens %u/%u copies %llu (src %ux%u go %06x dest %08x tfbl %08x bfbl %08x half %u dcr %08x) draws %llu pc=%08x lr=%08x\n",
                         (unsigned long long)m.fields, m.eop.finish_done.load(), m.eop.fin_req, m.eop.tok_done.load(),
                         m.eop.tok_req, (unsigned long long)m.eop.display_copies, (m.eop.copy_src_wh & 0x3FFu) + 1,
                         ((m.eop.copy_src_wh >> 10) & 0x3FFu) + 1, m.eop.copy_go, m.eop.copy_dest, vi_xfb_top(m), vi_reg32(m, 0x24), m.vi_half_line, vi_reg32(m, 0x00), (unsigned long long)m.lift_draws,
                         m.cpu.pc, m.cpu.lr);
    }
    m.draws_at_present = m.lift_draws;
    m.xfb_address = vi_xfb_top(m);
    if (m.xfb_address) m.eop.present(m.xfb_address);
    m.eop.frame_count(m.fields);
}

// ------------------------------------------------------------- LAN play
// At the start of every field: this device's pad (the window's port 1: keyboard and first controller) goes to the
// session, and the pair for this field comes back for ports 1 and 2. When the session ends (the other player left,
// stopped answering, or the games went out of step) the game stops with the reason.
void lan_field(Machine& m) {
    m.lan->hash_slice(m.fields, m.ram, kRamSize);
    auto s8 = [](s32 v) { return int8_t(std::clamp<s32>(v, -128, 127)); };
    shadow::LanPad local;
    local.buttons = uint16_t(m.live[0].buttons.load());
    local.x = s8(m.live[0].x.load()); local.y = s8(m.live[0].y.load());
    local.cx = s8(m.live[0].cx.load()); local.cy = s8(m.live[0].cy.load());
    local.l = uint8_t(std::min<u32>(m.live[0].l.load(), 255)); local.r = uint8_t(std::min<u32>(m.live[0].r.load(), 255));
    shadow::LanPad pair[2];
    std::string why;
    if (!m.lan->exchange(m.fields, local, pair, why)) {
        std::fprintf(stderr, "shadow-gc: LAN: %s\n", why.c_str());
        m.lan_on = false;
        m.quit = true;
        m.stop_reason = "LAN session ended: " + why;
        return;
    }
    if (BENV("SHADOW_TRACE_LAN")) { // diagnostics: this device's sample and the latched pair, when they change
        static uint64_t last = ~0ull;
        uint64_t k = 0;
        std::memcpy(&k, &pair[0], 8);
        uint64_t k2 = 0;
        std::memcpy(&k2, &pair[1], 8);
        k ^= k2 * 0x9E3779B97F4A7C15ull;
        if (k != last)
            std::fprintf(stderr, "[lan] field %llu local %04x %d,%d live %d,%d pair %04x %d,%d / %04x %d,%d\n",
                         (unsigned long long)m.fields, local.buttons, local.x, local.y, m.live[0].x.load(), m.live[0].y.load(),
                         pair[0].buttons, pair[0].x, pair[0].y, pair[1].buttons, pair[1].x, pair[1].y);
        last = k;
    }
    for (int i = 0; i < 2; ++i) {
        PadState& p = m.lan_pads[i];
        p.buttons = pair[i].buttons;
        p.x = pair[i].x; p.y = pair[i].y; p.cx = pair[i].cx; p.cy = pair[i].cy;
        p.l = pair[i].l; p.r = pair[i].r;
    }
}

// ------------------------------------------------------------- SI pads
void si_update_irq(Machine& m) {
    const bool tc = (m.si_comcsr & 0x80000000u) && (m.si_comcsr & 0x40000000u);
    const bool rd = (m.si_comcsr & 0x10000000u) && (m.si_comcsr & 0x08000000u);
    m.pi_set(Machine::PI_SI, tc || rd);
}

PadState current_pad(const Machine& m, int ch) {
    if (m.lan_on) return ch < 2 ? m.lan_pads[ch] : PadState{};
    PadState pad = m.pads[ch];
    pad.buttons = m.live[ch].buttons.load();
    pad.x = m.live[ch].x.load(); pad.y = m.live[ch].y.load();
    pad.cx = m.live[ch].cx.load(); pad.cy = m.live[ch].cy.load();
    pad.l = m.live[ch].l.load(); pad.r = m.live[ch].r.load();
    return pad;
}

void si_fill_pad_report(Machine& m, int ch, uint8_t* dst) {
    PadState pad = current_pad(m, ch);
    auto stick = [](int32_t v) { return uint8_t(std::clamp(v, -128, 127) + 128); };
    dst[0] = 0x09; dst[1] = 0x00; dst[2] = 0x00;
    dst[3] = uint8_t((pad.buttons >> 8) & 0xFF);
    dst[4] = uint8_t(pad.buttons & 0xFF);
    dst[5] = stick(pad.x);
    dst[6] = stick(pad.y);
    dst[7] = stick(pad.cx);
    dst[8] = stick(pad.cy);
    dst[9] = uint8_t(std::clamp<int32_t>(pad.l, 0, 255));
    dst[10] = uint8_t(std::clamp<int32_t>(pad.r, 0, 255));
}

bool si_pad_present(const Machine& m, int ch) {
    // Channel 0 carries the window pad (keyboard and the first
    // controller). Channels 1-3 answer while the renderer reports a
    // controller on that port, so a second controller is player 2.
    if (m.lan_on) return ch < 2; // LAN play: the host's pad and the joiner's
    return ch == 0 || (ch < 4 && m.live[ch].connected.load());
}

void si_transfer(Machine& m) {
    const u32 ch = (m.si_comcsr >> 1) & 3u;
    uint8_t* buf = reinterpret_cast<uint8_t*>(&m.mmio[0x6480 / 2]);
    // Guest buffer words are stored host-order u16s; normalize the first
    // bytes through the same view the guest reads them with.
    auto buf_byte = [&](int i) -> uint8_t {
        const u16 w = reinterpret_cast<u16*>(buf)[i / 2];
        return uint8_t((i & 1) ? (w & 0xFF) : (w >> 8));
    };
    auto set_buf = [&](int i, uint8_t v) {
        u16& w = reinterpret_cast<u16*>(buf)[i / 2];
        if (i & 1) w = u16((w & 0xFF00) | v);
        else w = u16((w & 0x00FF) | (uint32_t(v) << 8));
    };
    const uint8_t cmd = buf_byte(0);
    if (m.si_trace_left > 0) {
        --m.si_trace_left;
        std::fprintf(stderr, "[si] transfer ch=%u cmd=%02x comcsr=%08x pc=%08x\n", ch, cmd, m.si_comcsr, m.cpu.pc);
    }
    m.si_comcsr &= ~0x20000000u; // COMERR reflects this transfer only
    if (!si_pad_present(m, int(ch))) {
        m.si_sr |= (0x08u << (8 * (3 - ch))); // NOREP
        m.si_comcsr |= 0x20000000u;
    } else if (cmd == 0x00 || cmd == 0xFF) {
        set_buf(0, 0x09); set_buf(1, 0x00); set_buf(2, 0x00);
    } else if (cmd == 0x40) {
        uint8_t report[11];
        si_fill_pad_report(m, int(ch), report);
        for (int i = 0; i < 11; ++i) set_buf(i, report[i]);
    } else if (cmd == 0x41 || cmd == 0x42) {
        static const uint8_t origin[10] = {0x00, 0x80, 0x80, 0x80, 0x80, 0x80, 0x1F, 0x1F, 0, 0};
        for (int i = 0; i < 10; ++i) set_buf(i, origin[i]);
    } else if (m.si_trace_left > 0) {
        std::fprintf(stderr, "[si] channel %u unknown command %02x\n", ch, cmd);
    }
    m.si_comcsr &= ~1u; // start bit self-clears
    m.si_comcsr |= 0x80000000u; // TCINT flag
    si_update_irq(m);
}

void si_poll(Machine& m) {
    bool any = false;
    for (int ch = 0; ch < 4; ++ch) {
        if (!((m.si_poll_reg >> (7 - ch)) & 1u)) continue;
        if (!si_pad_present(m, ch)) {
            m.si_sr |= (0x08u << (8 * (3 - ch))); // NOREP
            continue;
        }
        // Poll answer into SICxINBUFH/L (0xCC006404/08 + ch*12) in the
        // analog mode the game set in SICxOUTBUF (0x00400300 | mode << 8).
        const u32 out = (u32(m.mmio[(0x6400 + ch * 12) / 2]) << 16) | m.mmio[(0x6402 + ch * 12) / 2];
        const u32 mode = (out >> 8) & 7u;
        if (mode != 3) m.loud_stop("SI poll in an analog mode other than 3", out);
        PadState pad = current_pad(m, ch);
        if (ch == 0) {
            // Replay: SHADOW_PAD_REPLAY=FILE of "FIELD BUTTONS X Y" lines (as
            // SHADOW_PAD_RECORD writes them): the pad takes each line's state from
            // its field on. The run is deterministic, so a recorded route
            // replays exactly (uncapped, with any tracing).
            static std::vector<std::array<long long, 4>> replay;
            static bool replay_loaded = false;
            if (!replay_loaded) {
                replay_loaded = true;
                if (const char* path = BENV("SHADOW_PAD_REPLAY")) {
                    if (FILE* f = std::fopen(path, "r")) {
                        long long a, b, c, d;
                        while (std::fscanf(f, "%lld %llx %lld %lld", &a, &b, &c, &d) == 4) replay.push_back({a, b, c, d});
                        std::fclose(f);
                    }
                    std::fprintf(stderr, "shadow-gc: pad replay %s: %zu changes\n", path, replay.size());
                }
            }
            // After its last entry the replay hands the pad back to live input.
            if (!replay.empty() && m.fields <= u64(replay.back()[0]))
                for (const auto& r : replay) {
                    if (u64(r[0]) > m.fields) break;
                    pad.buttons = u32(r[1]); pad.x = s32(r[2]); pad.y = s32(r[3]);
                }
            if (const char* rec = BENV("SHADOW_PAD_RECORD")) {
                static u32 last_b = 0; static s32 last_x = 0, last_y = 0;
                if (pad.buttons != last_b || pad.x != last_x || pad.y != last_y) {
                    if (FILE* f = std::fopen(rec, "a")) {
                        std::fprintf(f, "%llu %x %d %d\n", (unsigned long long)m.fields, pad.buttons, pad.x, pad.y);
                        std::fclose(f);
                    }
                    last_b = pad.buttons; last_x = pad.x; last_y = pad.y;
                }
            }
            // Diagnostics: SHADOW_PAD_SCRIPT="FIELD:BUTTONS:FIELDS,..." holds
            // buttons (hex) from a field for a number of fields (headless runs).
            if (const char* s = BENV("SHADOW_PAD_SCRIPT")) {
                for (const char* p = s; *p;) {
                    char* e = nullptr;
                    const u64 at = std::strtoull(p, &e, 10);
                    const u32 b = (e && *e == ':') ? u32(std::strtoul(e + 1, &e, 16)) : 0;
                    const u64 len = (e && *e == ':') ? std::strtoull(e + 1, &e, 10) : 0;
                    if (m.fields >= at && m.fields < at + len) pad.buttons |= b;
                    p = (e && *e == ',') ? e + 1 : (e && *e ? e : p + std::strlen(p));
                    if (!e || (*e && *e != ',')) break;
                }
            }
        }
        auto axis = [](int32_t v) { return u32(std::clamp(v, -128, 127) + 128); }; // 0x80 = centre
        // Buttons in the high half (Left 1, Right 2, Down 4, Up 8, Z 0x10,
        // R 0x20, L 0x40, A 0x100, B 0x200, X 0x400, Y 0x800, Start 0x1000)
        // plus 0x80 (the pad reports with its origin). Stick Y up = larger,
        // and the renderer's pad already uses +Y = up (checked in the window:
        // Up walks the blader up the BBA hall).
        const u32 hi = ((u32(pad.buttons) & 0x1F7Fu) | 0x0080u) << 16 | axis(pad.x) << 8 | axis(pad.y);
        const u32 lo = axis(pad.cx) << 24 | axis(pad.cy) << 16 |
                       u32(std::clamp<int32_t>(pad.l, 0, 255)) << 8 | u32(std::clamp<int32_t>(pad.r, 0, 255));
        m.mmio[(0x6404 + ch * 12) / 2] = u16(hi >> 16);
        m.mmio[(0x6406 + ch * 12) / 2] = u16(hi);
        m.mmio[(0x6408 + ch * 12) / 2] = u16(lo >> 16);
        m.mmio[(0x640A + ch * 12) / 2] = u16(lo);
        m.si_sr |= (0x20u << (8 * (3 - ch))); // RDST
        any = true;
    }
    if (any) {
        m.si_comcsr |= 0x10000000u; // RDSTINT flag
        si_update_irq(m);
    }
}

// ---------------------------------------------------------- CP FIFO pointers and breakpoint
u64 gx_pos(const Machine& m) { const tnrp::NimbusGxStream* s = m.eop.gx_stream(); return s ? s->fifo_pos : 0; }
u32 fifo_size(const Machine& m) { return m.cp_end >= m.cp_base ? m.cp_end - m.cp_base + 32u : 32u; }
// The write pointer now: where the game set it, advanced by the stream written since, wrapping inside the FIFO.
u32 cp_write_ptr(const Machine& m) {
    if (!m.cp_active) return m.cp_wptr;
    const u32 size = fifo_size(m);
    const u32 from = (m.cp_wptr - m.cp_base) % size;
    return m.cp_base + u32((u64(from) + (gx_pos(m) - m.cp_pos0)) % size) / 32u * 32u;
}
void cp_set_wptr(Machine& m, u32 w) { m.cp_wptr = w; m.cp_pos0 = gx_pos(m); }
bool cp_at_breakpoint(const Machine& m) { return m.bp_active && gx_pos(m) >= m.bp_offset; }
u32 cp_bp_addr(const Machine& m) { return ((u32(m.mmio[0x3E / 2]) << 16) | m.mmio[0x3C / 2]) & 0x3FFFFFE0u; }
// The read pointer: the write pointer, or the breakpoint while the stream has not reached it.
u32 cp_read_ptr(const Machine& m) { return m.bp_active && !cp_at_breakpoint(m) ? cp_bp_addr(m) : cp_write_ptr(m); }
void cp_update_irq(Machine& m) { m.pi_set(Machine::PI_CP, cp_at_breakpoint(m) && (m.mmio[0x02 / 2] & 0x20)); }
void cp_update_breakpoint(Machine& m) {
    m.bp_active = (m.mmio[0x02 / 2] & 0x2) != 0;
    if (m.bp_active) {
        const u32 size = fifo_size(m), bp = cp_bp_addr(m), w = cp_write_ptr(m) & 0x3FFFFFE0u;
        const u32 dist = (w >= bp ? w - bp : w + size - bp) % size;
        const u64 pos = gx_pos(m);
        m.bp_offset = pos >= dist ? pos - dist : 0;
    }
    if (BENV("SHADOW_TRACE_BP"))
        std::fprintf(stderr, "[bp] t=%.4f ctrl=%04x bp=%08x wptr=%08x active=%d bp_off=%llu pos=%llu pc=%08x lr=%08x\n",
                     double(m.now) / double(kCpuHz), m.mmio[0x02 / 2], cp_bp_addr(m), cp_write_ptr(m), m.bp_active,
                     (unsigned long long)m.bp_offset, (unsigned long long)gx_pos(m), m.cpu.pc, m.cpu.lr);
    cp_update_irq(m);
}

// ---------------------------------------------------------- MMIO core
void pe_update_irq(Machine& m) {
    m.pi_set(Machine::PI_GP_TOKEN, (m.pe_ctrl & 0x5) == 0x5);
    m.pi_set(Machine::PI_GP_FINISH, (m.pe_ctrl & 0xA) == 0xA);
}
// Renderer progress -> PE state: draw-done sets the finish status, an
// executed token sets the token register (and its status for BP 0x48).
void pe_poll(Machine& m) {
    if (m.det_sync) { // raised by det_sync; the renderer's reports only count
        m.eop.take_tokens();
        return;
    }
    const u32 done = m.eop.finish_done.load(std::memory_order_acquire);
    bool changed = false;
    if (done != m.pe_finish_seen) {
        m.pe_finish_seen = done;
        m.pe_ctrl |= 0x8;
        changed = true;
    }
    for (const auto& t : m.eop.take_tokens()) {
        m.pe_token = u16(t.value);
        if (t.irq) m.pe_ctrl |= 0x4;
        changed = true;
    }
    if (changed) pe_update_irq(m);
}

u16 mmio_read16(Machine& m, u32 addr); // fwd
void gp_host_store(Machine& m, u64 value, u8 size); // fwd
void mmio_write16(Machine& m, u32 addr, u16 v); // fwd

u64 mmio_read(Machine& m, u32 addr, u8 size) {
    addr &= 0xFFFFu;
    u64 value = 0;
    if (size == 1) {
        value = mmio_read16(m, addr & ~1u) >> 8;
    } else if (size == 2) {
        value = mmio_read16(m, addr);
    } else {
        value = (u64(mmio_read16(m, addr)) << 16) | mmio_read16(m, addr + 2);
    }
    m.trace_mmio_access(kMmioBase + addr, false, value, size);
    return value;
}

void mmio_write(Machine& m, u32 addr, u64 value, u8 size) {
    addr &= 0xFFFFu;
    m.trace_mmio_access(kMmioBase + addr, true, value, size);
    if (flipper_block(addr) == 0x8000u) { // GP gather pipe: the core's buffer was full
        gp_host_store(m, value, size);
        return;
    }
    if (size == 1) {
        const u16 cur = mmio_read16(m, addr & ~1u);
        mmio_write16(m, addr & ~1u, u16((cur & 0x00FF) | (u16(value & 0xFF) << 8)));
    } else if (size == 2) {
        mmio_write16(m, addr, u16(value));
    } else {
        mmio_write16(m, addr, u16(value >> 16));
        mmio_write16(m, addr + 2, u16(value));
    }
}

u16 mmio_read16(Machine& m, u32 addr) {
    const u32 page = flipper_block(addr);
    const u32 off = addr - page;
    switch (page) {
    case 0x0000: { // CP
        const u32 o = off & 0x7E;
        if (o == 0x00 || (o >= 0x30 && o <= 0x3A)) gx_flush(m); // the pointers follow the stream written so far
        if (o == 0x00) return u16(0x000E | (cp_at_breakpoint(m) ? 0x10 : 0)); // underflow, read idle, cmd idle, breakpoint
        if (o == 0x30 || o == 0x32) {
            const u32 w = cp_write_ptr(m), r = cp_read_ptr(m);
            const u32 d = (w >= r ? w - r : w + fifo_size(m) - r) % fifo_size(m);
            return u16(o == 0x30 ? (d & 0xFFFF) : (d >> 16));
        }
        if (o == 0x34) return u16(cp_write_ptr(m) & 0xFFFF);
        if (o == 0x36) return u16(cp_write_ptr(m) >> 16);
        if (o == 0x38) return u16(cp_read_ptr(m) & 0xFFFF);
        if (o == 0x3A) return u16(cp_read_ptr(m) >> 16);
        if (o == 0x20) return u16(m.cp_base & 0xFFFF);
        if (o == 0x22) return u16(m.cp_base >> 16);
        if (o == 0x24) return u16(m.cp_end & 0xFFFF);
        if (o == 0x26) return u16(m.cp_end >> 16);
        return m.mmio[addr / 2];
    }
    case 0x1000: { // PE (GX pixel engine)
        const u32 o = off & 0x1F;
        if (o == 0x0A) return m.pe_ctrl;
        if (o == 0x0E) { // last token the GPU executed: hand the renderer what is pending first
            gx_flush(m);
            pe_poll(m);
            return m.pe_token;
        }
        return m.mmio[addr / 2];
    }
    case 0x2000: // VI
        if (off == 0x2C) { // beam position: VCT (hi) / HCT (lo) in 32-bit reads
            return u16(1 + (m.now % kVIFieldCycles) * 525 / kVIFieldCycles);
        }
        if (off == 0x2E) return u16(1 + (m.now % (kVIFieldCycles / 2)) * 860 / (kVIFieldCycles / 2));
        return m.mmio[addr / 2];
    case 0x3000: // PI (32-bit cause/mask: high half at the base address)
        if (off == 0x00) return u16(m.pi_cause >> 16);
        if (off == 0x02) return u16(m.pi_cause & 0xFFFF);
        if (off == 0x04) return u16(m.pi_mask >> 16);
        if (off == 0x06) return u16(m.pi_mask & 0xFFFF);
        // FIFO base / end / write pointer: 32-bit registers, high half at the
        // lower address like the cause and mask (GXGetFifoPtrs reads the write
        // pointer as one word and makes it cached: OSPhysicalToCached).
        if (!m.gp_linked && off >= 0x0C && off <= 0x16) {
            const u32 r = off < 0x10 ? m.pi_base : off < 0x14 ? m.pi_end : m.pi_wptr;
            return (off & 2) ? u16(r & 0xFFFF) : u16(r >> 16);
        }
        if (off == 0x0C) return u16(m.cp_base >> 16);
        if (off == 0x0E) return u16(m.cp_base & 0xFFFF);
        if (off == 0x10) return u16(m.cp_end >> 16);
        if (off == 0x12) return u16(m.cp_end & 0xFFFF);
        if (off == 0x14) { gx_flush(m); return u16(cp_write_ptr(m) >> 16); }
        if (off == 0x16) { gx_flush(m); return u16(cp_write_ptr(m) & 0xFFFF); }
        return m.mmio[addr / 2];
    case 0x4000: // MI
        return 0;
    case 0x5000: { // DSP / ARAM / AI DMA
        switch (off) {
        case 0x000: return u16(m.cpu_mailbox >> 16);
        case 0x002: return u16(m.cpu_mailbox);
        case 0x004:
            if (!m.dsp_mail.empty() && !(m.dspcr & 4)) m.dsp_last_mail = m.dsp_mail.front() | 0x80000000u;
            return u16(m.dsp_last_mail >> 16);
        case 0x006: {
            if (!m.dsp_mail.empty()) {
                m.dsp_last_mail = m.dsp_mail.front();
                m.dsp_mail.pop_front();
                if (m.dsp_mail.empty()) m.dspcr &= ~0x80u; // mailbox empty: DSP int clears
                dsp_update_irq(m);
            }
            return u16(m.dsp_last_mail);
        }
        case 0x00A: return m.dspcr;
        case 0x012: return m.ar_info;
        case 0x016: return m.ar_mode;
        case 0x01A: return m.ar_refresh;
        case 0x020: return u16(m.ar_mm >> 16);
        case 0x022: return u16(m.ar_mm);
        case 0x024: return u16(m.ar_ar >> 16);
        case 0x026: return u16(m.ar_ar);
        case 0x028: return u16(m.ar_cnt >> 16);
        case 0x02A: return u16(m.ar_cnt);
        case 0x030: return u16(m.aid_start >> 16);
        case 0x032: return u16(m.aid_start);
        case 0x036: return m.aid_ctrl;
        case 0x03A: return m.aid_left; // AI-DMA blocks left
        default: return m.mmio[addr / 2];
        }
    }
    case 0x6000: { // DI (DVD), 32-bit registers seen as halves
        if (off >= 0x40) return m.mmio[addr / 2];
        const u32 idx = off >> 2;
        const u32 v = m.di_regs[idx];
        return u16((off & 2) ? (v & 0xFFFF) : (v >> 16)); // big-endian: +0 is the high half
    }
    case 0x6400: { // SI
        if (off == 0x30) return m.mmio[addr / 2];
        if (off == 0x34) return u16(m.si_comcsr >> 16);
        if (off == 0x36) return u16(m.si_comcsr);
        if (off == 0x38) return u16(m.si_sr >> 16);
        if (off == 0x3A) return u16(m.si_sr & 0xFFFF);
        if (off == 0x3C) return 0;
        if (off < 0x30 && off % 12 == 4) { // INBUFH (its high half): reading it takes the poll data
            m.si_sr &= ~(0x20u << (8 * (3 - off / 12)));
            if (BENV("SHADOW_TRACE_PAD") && (m.mmio[addr / 2] & 0x1F7F))
                std::fprintf(stderr, "[padread] field=%llu ch=%u inbufh=%04x%04x pc=%08x\n", (unsigned long long)m.fields,
                             off / 12, m.mmio[addr / 2], m.mmio[addr / 2 + 1], m.cpu.pc);
        }
        return m.mmio[addr / 2];
    }
    case 0x6800: { // EXI, three channels of 0x14 bytes, 16-bit halves of 32-bit regs
        const u32 ch = off / 0x14, reg = (off % 0x14) >> 2;
        const bool hi = (off & 2) == 0;
        if (ch < 3 && reg == 0) {
            // CSR reads come from the live channel state (TCINT/EXTINT
            // are set by completed transfers; drivers poll them here).
            u32 csr = m.exi_csr[ch];
            if (ch == 0) {
                csr &= ~0x1000u; // EXT: card present in slot A
                if (!m.card.empty()) csr |= 0x1000u;
            }
            return hi ? u16(csr >> 16) : u16(csr);
        }
        return m.mmio[addr / 2];
    }
    case 0x6C00: { // AI control page
        const u32 i = (off & 0xF) >> 2;
        const u32 v = i == 0 ? m.ai_ctrl : i == 1 ? m.ai_volume : i == 2 ? ai_counter(m) : m.ai_it;
        return u16((off & 2) ? (v & 0xFFFF) : (v >> 16));
    }
    case 0x8000: // GP gather pipe is write-only; reads return the last stored word
        return m.mmio[addr / 2];
    default:
        return m.mmio[addr / 2];
    }
}

// CP_CTRL bit 4 (GPLinkEnable): on, the gather pipe feeds the GP (the core's typed records); off, a display list
// is recording into the CPU FIFO (the core's stores come here, and go into RAM).
void set_gp_link(Machine& m, bool on) {
    if (on == m.gp_linked) return;
    if (!on && m.gx_draw_open && *m.gx_draw_open) m.loud_stop("CP link turned off inside an open draw", *m.gx_draw_open);
    m.gp_linked = on;
    for (Core& c : m.cores)
        if (c.gp_direct) *c.gp_direct = on ? 1 : 0;
    if (!on) ++m.dl_lists;
    if (BENV("SHADOW_TRACE_DL"))
        std::fprintf(stderr, "[dl] link %s pc=%08x lr=%08x pi base=%08x end=%08x wptr=%08x lists=%llu bytes=%llu\n", on ? "on" : "off",
                     m.cpu.pc, m.cpu.lr, m.pi_base, m.pi_end, m.pi_wptr, (unsigned long long)m.dl_lists,
                     (unsigned long long)m.dl_bytes);
}

void mmio_write16(Machine& m, u32 addr, u16 v) {
    const u32 page = flipper_block(addr);
    const u32 off = addr - page;
    m.mmio[addr / 2] = v;
    switch (page) {
    case 0x0000: { // CP
        const u32 o = off & 0x7E;
        if (o <= 0x02) gx_flush(m); // link/control change: finish the old stream segment first
        if (o == 0x02) set_gp_link(m, (v & 0x10) != 0);
        // CP FIFO registers (GXSetGPFifo): base 0x20, end 0x24, write pointer 0x34, read pointer 0x38, breakpoint
        // 0x3C (kept in mmio); 32-bit values written as low half then high half.
        if (o == 0x20) m.cp_base = (m.cp_base & 0xFFFF0000u) | v;
        if (o == 0x22) m.cp_base = (m.cp_base & 0xFFFF) | (u32(v) << 16);
        if (o == 0x24) m.cp_end = (m.cp_end & 0xFFFF0000u) | v;
        if (o == 0x26) m.cp_end = (m.cp_end & 0xFFFF) | (u32(v) << 16);
        if (o == 0x34) cp_set_wptr(m, (m.cp_wptr & 0xFFFF0000u) | v);
        if (o == 0x36) cp_set_wptr(m, (m.cp_wptr & 0xFFFF) | (u32(v) << 16));
        if (o == 0x38) m.cp_rptr = (m.cp_rptr & 0xFFFF0000u) | v;
        if (o == 0x3A) m.cp_rptr = (m.cp_rptr & 0xFFFF) | (u32(v) << 16);
        m.cp_active = m.cp_base != 0 && m.cp_end > m.cp_base;
        if (o == 0x02 || o == 0x3C || o == 0x3E) cp_update_breakpoint(m);
        break;
    }
    case 0x1000: { // PE
        const u32 o = off & 0x1F;
        if (o == 0x0A) {
            u16 c = u16((m.pe_ctrl & 0xC) | (v & 0x3)); // enables written, statuses kept
            c &= u16(~(v & 0xC));                         // statuses: write 1 to clear
            m.pe_ctrl = c;
            pe_update_irq(m);
        }
        break;
    }
    case 0x2000: // VI
        m.vi_started = true;
        if (off >= 0x30 && off < 0x40) vi_update_irq(m);
        break;
    case 0x3000: // PI
        if (BENV("SHADOW_TRACE_IRQ"))
            std::fprintf(stderr, "[piwr] t=%.4f off=%02x v=%04x pc=%08x cause_before=%05x\n", double(m.now) / double(kCpuHz), off, v, m.cpu.pc, m.pi_cause);
        if (off == 0x00) m.pi_cause &= ~(u32(v) << 16); // write-1-to-acknowledge, high half
        if (off == 0x02) m.pi_cause &= ~u32(v);
        if (off == 0x04) m.pi_mask = (m.pi_mask & 0xFFFF) | (u32(v) << 16);
        if (off == 0x06) {
            if (BENV("SHADOW_TRACE_PIMASK") && (m.pi_mask ^ v) & 0x4) {
                std::fprintf(stderr, "[pimask] %05x -> %04x pc=%08x lr=%08x t=%.4f osmask=%08x usermask=%08x\n", m.pi_mask, v,
                             m.cpu.pc, m.cpu.lr, double(m.now) / double(kCpuHz), rd32be(m.ram + 0xC4), rd32be(m.ram + 0xC8));
                m.dump_stack();
            }
            m.pi_mask = (m.pi_mask & 0xFFFF0000u) | v;
        }
        if (off >= 0x0C && off <= 0x16) {
            u32& r = off < 0x10 ? m.pi_base : off < 0x14 ? m.pi_end : m.pi_wptr;
            r = (off & 2) ? ((r & 0xFFFF0000u) | v) : ((r & 0xFFFF) | (u32(v) << 16));
            r &= ~31u;
            if (off >= 0x14) m.pi_burst = 0;
        }
        if (m.gp_linked) { // (a recording's GXSetCPUFifo moves the CPU FIFO only: the GP's stays where it is)
            if (off == 0x0C) m.cp_base = (m.cp_base & 0xFFFF) | (u32(v) << 16);
            if (off == 0x0E) m.cp_base = (m.cp_base & 0xFFFF0000u) | v;
            if (off == 0x10) m.cp_end = (m.cp_end & 0xFFFF) | (u32(v) << 16);
            if (off == 0x12) m.cp_end = (m.cp_end & 0xFFFF0000u) | v;
            if (off == 0x14) cp_set_wptr(m, (m.cp_wptr & 0xFFFF) | (u32(v) << 16));
            if (off == 0x16) cp_set_wptr(m, (m.cp_wptr & 0xFFFF0000u) | v);
            m.cp_active = m.cp_base != 0 && m.cp_end > m.cp_base;
        }
        break;
    case 0x5000: // DSP / ARAM / AI DMA
        switch (off) {
        case 0x000: m.cpu_mailbox = (m.cpu_mailbox & 0xFFFF) | (u32(v) << 16); break;
        case 0x002:
            m.cpu_mailbox = (m.cpu_mailbox & 0xFFFF0000u) | v;
            dsp_mail_from_cpu(m, m.cpu_mailbox);
            m.cpu_mailbox &= 0x7FFFFFFFu; // the DSP has read it: DSPCheckMailToDSP sees the box empty
            break;
        case 0x00A: {
            const u16 t = v;
            u16 next = u16((m.dspcr & 0xA8u) | (t & ~0xA8u));
            next &= u16(~(t & 0xA8u)); // writing 1 clears AID/ARAM/DSP interrupts
            next &= ~0x200u;
            next |= m.dspcr & 0x200u; // DMA state is read-only
            const u16 old = m.dspcr;
            m.dspcr = next;
            if ((t & 0x1) && !(old & 0x1)) {
                dsp_set_ucode(m, 1); // reset: DSP ROM takes over
                // The hardware clears the reset bit itself once the DSP
                // ROM is running (its hello mail is already queued);
                // drivers poll DSPCR bit 0 for exactly that transition.
                m.dspcr &= ~0x1u;
            }
            dsp_update_irq(m);
            break;
        }
        case 0x012: m.ar_info = v; break;
        case 0x016: m.ar_mode = v; break;
        case 0x01A: m.ar_refresh = v; break;
        case 0x020: m.ar_mm = (m.ar_mm & 0xFFFF) | (u32(v) << 16); break;
        case 0x022: m.ar_mm = (m.ar_mm & 0xFFFF0000u) | (v & 0xFFE0); break;
        case 0x024: m.ar_ar = (m.ar_ar & 0xFFFF) | (u32(v) << 16); break;
        case 0x026: m.ar_ar = (m.ar_ar & 0xFFFF0000u) | (v & 0xFFE0); break;
        case 0x028: m.ar_cnt = (m.ar_cnt & 0xFFFF) | (u32(v) << 16); break;
        case 0x02A: {
            m.ar_cnt = (m.ar_cnt & 0xFFFF0000u) | (v & 0xFFE0);
            // Bit 31 is the direction, as ARStartDMA writes it (type << 15 in
            // the high half): 0 = ARAM_DIR_MRAM_TO_ARAM, 1 = ARAM_DIR_ARAM_TO_MRAM.
            const u32 count = m.ar_cnt & 0x7FFFFFFFu;
            const bool to_aram = (m.ar_cnt & 0x80000000u) == 0;
            uint8_t* main_ptr = m.ram_ptr(m.ar_mm, count);
            // ARAM addresses past the 16 MiB on the board go to the expansion port, where nothing is plugged in: writes
            // are dropped and reads give zeros (as the reference). Wrapping them into ARAM made the SDK's size probe
            // (__ARChecksize) find a 4 MiB expansion: the game then believed in 20 MiB of ARAM.
            const u32 a = m.ar_ar & 0x03FFFFE0u;
            static int aram_trace_left = BENV("SHADOW_TRACE_ARAM") ? std::atoi(BENV("SHADOW_TRACE_ARAM")) : 0;
            if (aram_trace_left > 0) { // diagnostics: SHADOW_TRACE_ARAM=N logs the first N ARAM DMAs
                --aram_trace_left;
                std::fprintf(stderr, "[aram] field %llu %s mm=%08x ar=%08x cnt=%x pc=%08x lr=%08x\n", (unsigned long long)m.fields,
                             to_aram ? "RAM->ARAM" : "ARAM->RAM", m.ar_mm, a, count, u32(m.cpu.pc), m.cpu.lr);
            }
            if (main_ptr && a >= m.aram.size()) {
                if (!to_aram) std::memset(main_ptr, 0, count);
            } else if (main_ptr && a + count <= m.aram.size()) {
                if (to_aram) std::memcpy(m.aram.data() + a, main_ptr, count);
                else std::memcpy(main_ptr, m.aram.data() + a, count);
            } else {
                std::fprintf(stderr, "[aram] DMA out of range mm=%08x ar=%08x cnt=%x\n", m.ar_mm, m.ar_ar, count);
            }
            m.dspcr |= 0x200;
            m.schedule(EV_ARAM_DONE, m.now + (count / 32) * 246 + 1);
            m.ar_cnt &= 0x80000000u;
            break;
        }
        case 0x030: m.aid_start = (m.aid_start & 0xFFFF) | ((u32(v) & 0x3FF) << 16); break;
        case 0x032: m.aid_start = (m.aid_start & 0xFFFF0000u) | (v & 0xFFE0); break;
        case 0x036: {
            // AI-DMA control: one buffer chain at a time. Stopping cancels
            // it; starting (from stopped) begins a fresh buffer period.
            const bool was = (m.aid_ctrl & 0x8000) != 0;
            m.aid_ctrl = v;
            m.aid_left = u16(v & 0x7FFF);
            if (!(v & 0x8000)) {
                m.cancel(EV_AI_DMA);
            } else if (!was) {
                m.cancel(EV_AI_DMA);
                const u32 blocks = (v & 0x7FFF) ? (v & 0x7FFF) : 1;
                m.aid_play = m.aid_start;
                m.aid_play_len = blocks * 32;
                const u64 period = u64(blocks) * 32 * kCpuHz / (4 * aid_rate(m)); // 32-byte blocks of 16-bit stereo
                m.schedule(EV_AI_DMA, m.now + period);
            }
            break;
        }
        default: break;
        }
        break;
    case 0x6000: { // DI halves
        if (off >= 0x40) break;
        const u32 idx = off >> 2;
        // Big-endian halves: +0 is bits 31..16, +2 is bits 15..0.
        if (idx == 0 && (off & 2)) {
            // SR low half: masks in, interrupt bits write-1-clear.
            u32 sr = (m.di_regs[0] & ~0x2Au) | (v & 0x2Au);
            sr &= ~(u32(v) & 0x54u);
            m.di_regs[0] = sr;
            di_update_irq(m);
            break;
        }
        if (off & 2) m.di_regs[idx] = (m.di_regs[idx] & 0xFFFF0000u) | v;
        else m.di_regs[idx] = (m.di_regs[idx] & 0xFFFF) | (u32(v) << 16);
        if (idx == 7 && (off & 2) && (v & 1)) di_start(m); // TSTART in the low half
        break;
    }
    case 0x6400: // SI
        if (off == 0x30) m.si_poll_reg = (m.si_poll_reg & 0xFFFF) | (u32(v) << 16);
        if (off == 0x32) m.si_poll_reg = (m.si_poll_reg & 0xFFFF0000u) | v;
        if (off == 0x34 || off == 0x36) {
            // 16-bit COMCSR access: compose with the stored half, then
            // apply the same flag semantics as the 32-bit path.
            u32 c = (off == 0x34) ? ((u32(v) << 16) | (m.si_comcsr & 0xFFFF))
                                  : ((m.si_comcsr & 0xFFFF0000u) | v);
            const u32 clear_mask = (off == 0x34) ? (u32(v) << 16) : 0;
            u32 next = (m.si_comcsr & 0xB0000000u) | (c & ~0xB0000000u & ~1u);
            if (clear_mask & 0x80000000u) next &= ~0x80000000u;
            if (clear_mask & 0x10000000u) next &= ~0x10000000u;
            if (clear_mask & 0x20000000u) next &= ~0x20000000u;
            m.si_comcsr = next;
            if ((off == 0x36) && (v & 1)) {
                m.si_comcsr |= 1;
                si_transfer(m);
            }
            si_update_irq(m);
        }
        if (off == 0x38) m.si_sr &= ~(u32(v) << 16);
        if (off == 0x3A) m.si_sr &= ~u32(v);
        break;
    case 0x6800: { // EXI
        const u32 ch = off / 0x14, reg = (off % 0x14) >> 2;
        const bool hi = ((off & 0x14) % 4) == 0;
        // Compose the 32-bit register value when the low half lands.
        if (ch < 3 && reg == 3 && !hi) {
            // CR low half written: transfer runs with the composed CR.
            // (Handled in the 32-bit path below via mmio storage.)
        }
        if (ch < 3 && reg == 0 && hi) {
            // CSR high half: chip-select bits live here for 32-bit drivers.
            // The composed value is applied when the low half arrives.
        }
        (void)hi;
        break;
    }
    case 0x6C00: { // AI control
        const u32 i = (off & 0xF) >> 2;
        if (i == 0) {
            if (!(off & 2)) {
                m.ai_ctrl = (m.ai_ctrl & 0xFFFF) | (u32(v) << 16);
            } else {
                ai_rebase(m); // the count so far at the old PSTAT/AFR
                const u32 old = m.ai_ctrl;
                u32 c = (old & 0xFFFF0008u) | (v & ~0x28u);   // AIINT is status only
                if (v & 0x8) c &= ~0x8u;                        // AIINT: write 1 to clear
                if (v & 0x20) m.ai_scnt_base = 0;               // SCRESET
                m.ai_ctrl = c;
                if (BENV("SHADOW_TRACE_AI"))
                    std::fprintf(stderr, "[ai] AICR %08x -> %08x (wrote %04x) scnt=%u t=%.6f\n", old, c, v, m.ai_scnt_base,
                                 double(m.now) / double(kCpuHz));
                if ((old ^ c) & 0x1) m.dtk_last_cycle = m.now;  // streaming starts/stops now
                ai_schedule(m);
                ai_update_irq(m);
            }
        } else if (i == 1) {
            if (off & 2) m.ai_volume = (m.ai_volume & 0xFFFF0000u) | v;
            else m.ai_volume = (m.ai_volume & 0xFFFF) | (u32(v) << 16);
        } else if (i == 3) {
            if (off & 2) m.ai_it = (m.ai_it & 0xFFFF0000u) | v;
            else m.ai_it = (m.ai_it & 0xFFFF) | (u32(v) << 16);
            ai_rebase(m);
            ai_schedule(m);
        }
        break;
    }
    default: break;
    }
}

// 32-bit MMIO writes: several devices (DI, EXI, SI COMCSR) are driven by
// 32-bit stores. Handle those registers directly, fall back to halves.
void mmio_write32(Machine& m, u32 addr, u32 v) {
    addr &= 0xFFFFu;
    const u32 page = flipper_block(addr);
    const u32 off = addr - page;
    m.trace_mmio_access(kMmioBase + addr, true, v, 4);
    if ((page == 0x6000 && off < 0x40)) {
        const u32 idx = off >> 2;
        m.mmio[addr / 2] = u16(v >> 16);
        m.mmio[addr / 2 + 1] = u16(v);
        if (idx == 0) {
            // SR: masks in, interrupt bits write-1-clear (computed from the old value).
            u32 sr = (m.di_regs[0] & ~0x2Au) | (v & 0x2Au);
            sr &= ~(v & 0x54u);
            m.di_regs[0] = sr;
            di_update_irq(m);
        } else {
            m.di_regs[idx] = v;
        }
        if (idx == 7 && (v & 1)) di_start(m);
        return;
    }
    if (page == 0x6400 && off == 0x30) {
        m.si_poll_reg = v;
        m.mmio[addr / 2] = u16(v >> 16);
        m.mmio[addr / 2 + 1] = u16(v);
        return;
    }
    if (page == 0x6400 && off == 0x34) {
        u32 c = (m.si_comcsr & 0xB0000000u) | (v & ~0xB0000000u & ~1u);
        if (v & 0x80000000u) c &= ~0x80000000u; // TCINT clear
        if (v & 0x10000000u) c &= ~0x10000000u; // RDSTINT clear
        if (v & 0x20000000u) c &= ~0x20000000u; // COMERR clear
        m.si_comcsr = c;
        m.mmio[addr / 2] = u16(m.si_comcsr >> 16);
        m.mmio[addr / 2 + 1] = u16(m.si_comcsr);
        if (v & 1) {
            m.si_comcsr |= 1;
            si_transfer(m);
            m.mmio[addr / 2] = u16(m.si_comcsr >> 16);
            m.mmio[addr / 2 + 1] = u16(m.si_comcsr);
        }
        si_update_irq(m);
        return;
    }
    if (page == 0x6400 && off == 0x38) {
        m.si_sr &= ~(v & 0x0F0F0F0Fu);
        return;
    }
    if (page == 0x6800) {
        const u32 ch = off / 0x14, reg = (off % 0x14) >> 2;
        m.mmio[addr / 2] = u16(v >> 16);
        m.mmio[addr / 2 + 1] = u16(v);
        if (ch >= 3) return;
        if (reg == 0) {
            if (m.exi_trace_left > 0) {
                --m.exi_trace_left;
                std::fprintf(stderr, "[exi] csr wr ch=%u v=%08x pc=%08x\n", ch, v, m.cpu.pc);
            }
            exi_write_csr(m, ch, v);
            m.exi_csr[ch] = v & 0x3FF5u ? m.exi_csr[ch] : m.exi_csr[ch];
            m.mmio[addr / 2] = u16(m.exi_csr[ch] >> 16);
            m.mmio[addr / 2 + 1] = u16(m.exi_csr[ch]);
            return;
        }
        if (reg == 3) { // CR: run the transfer now
            if (m.exi_trace_left > 0) {
                --m.exi_trace_left;
                std::fprintf(stderr, "[exi] ch=%u cr=%08x csr=%08x dev=%d pc=%08x\n",
                             ch, v, m.exi_csr[ch], exi_device(m, int(ch)), m.cpu.pc);
            }
            u32* r = &m.exi_csr[ch]; // reuse slot 0 storage only for CSR; CR kept below
            (void)r;
            // Transfer parameters were latched by reg 1/2/4 writes into
            // mmio storage; read them back composed.
            const uint32_t base = 0x6800 + ch * 0x14;
            const u32 mar = (u32(m.mmio[(base + 4) / 2]) << 16) | m.mmio[(base + 6) / 2];
            const u32 len = (u32(m.mmio[(base + 8) / 2]) << 16) | m.mmio[(base + 10) / 2];
            u32 data = (u32(m.mmio[(base + 16) / 2]) << 16) | m.mmio[(base + 18) / 2];
            const int dev = exi_device(m, int(ch));
            const u32 rw = (v >> 2) & 3; // 0 read, 1 write, 2 read-write
            if ((v & 2) && ch == 0 && dev == 0 && !m.card.empty()) {
                uint8_t* p = m.ram_ptr(mar, len);
                const u32 a = m.mc_addr & (u32(m.card.size()) - 1);
                if (p && a + len <= m.card.size()) {
                    if (rw == 1) {
                        std::memcpy(m.card.data() + a, p, len);
                        m.card_dirty = true;
                    } else {
                        std::memcpy(p, m.card.data() + a, len);
                    }
                }
                // MAR/LEN advance in storage
                const u32 nmar = mar + len;
                m.mmio[(base + 4) / 2] = u16(nmar >> 16); m.mmio[(base + 6) / 2] = u16(nmar);
                m.mmio[(base + 8) / 2] = 0; m.mmio[(base + 10) / 2] = 0;
            } else if (v & 2) { // DMA through the byte protocol
                uint8_t* p = m.ram_ptr(mar, len);
                for (u32 i = 0; p && i < len; ++i) {
                    const u8 out = exi_byte(m, int(ch), dev, rw == 1 ? p[i] : 0);
                    if (rw != 1) p[i] = out;
                }
                const u32 nmar = mar + len;
                m.mmio[(base + 4) / 2] = u16(nmar >> 16); m.mmio[(base + 6) / 2] = u16(nmar);
                m.mmio[(base + 8) / 2] = 0; m.mmio[(base + 10) / 2] = 0;
            } else { // immediate transfer, 1..4 bytes from DATA
                const u32 n = ((v >> 4) & 3) + 1;
                u32 result = 0;
                for (u32 i = 0; i < n; ++i) {
                    const u8 in = u8(data >> (24 - 8 * i));
                    const u8 out = exi_byte(m, int(ch), dev, rw == 0 ? 0 : in);
                    result |= u32(out) << (24 - 8 * i);
                }
                if (rw != 1) {
                    m.mmio[(base + 16) / 2] = u16(result >> 16);
                    m.mmio[(base + 18) / 2] = u16(result);
                }
            }
            m.mmio[(base + 12) / 2] = u16((v & ~1u) >> 16); // TSTART cleared
            m.mmio[(base + 14) / 2] = u16(v & ~1u);
            m.exi_csr[ch] |= 0x8; // TCINT
            exi_update_irq(m);
            return;
        }
        return;
    }
    if (page == 0x8000) { // GP gather pipe: the core's buffer was full
        gp_host_store(m, v, 4);
        return;
    }
    mmio_write16(m, addr, u16(v >> 16));
    mmio_write16(m, addr + 2, u16(v));
}

// -------------------------------------------------------- CPU hooks

u64 ext_read(NimbusCPU* cpu, u32 addr, u8 size) {
    (void)cpu;
    Machine& m = *g_machine;
    if ((addr & 0xFF000000u) == 0xCC000000u) {
        // The access stalls the CPU; polling loops see time pass at this grain.
        m.slice_extra += kMmioAccessCycles;
        m.cpu.timebase = m.tb_base + (m.now + m.slice_extra) / kTbRatio;
        return mmio_read(m, addr & 0xFFFFFFu, size);
    }
    if (m.vmem && addr >= kVmemBase && u64(addr) + size <= u64(kVmemBase) + kVmemSize) {
        const u8* p = m.vmem + (addr - kVmemBase);
        u64 v = 0;
        for (u8 i = 0; i < size; ++i) v = (v << 8) | p[i];
        return v;
    }
    if (addr >= kLcBase && addr + size <= kLcBase + kLcSize) {
        const u8* p = m.lc.data() + (addr - kLcBase);
        u64 v = 0;
        for (u8 i = 0; i < size; ++i) v = (v << 8) | p[i];
        return v;
    }
    if ((addr & 0xFF000000u) == 0xC8000000u) {
        // EFB peek through the EFB window. Depth (GXPeekZ, bit 22): Eye of
        // Providence's latest depth snapshot (one frame old) when it has one
        // (0.1.3+); Super Mario Sunshine's TSunModel reads the depth under the
        // sun this way for its glare. The answer comes from the renderer, so
        // it is not deterministic: SHADOW_EFB_PEEK=0 answers 0 as the Nimbus host
        // does (exact replays). Colour (GXPeekARGB) and no snapshot yet: 0.
        static const bool peek_on = !(BENV("SHADOW_EFB_PEEK") && !std::strcmp(BENV("SHADOW_EFB_PEEK"), "0"));
        unsigned z = 0;
        if (peek_on && !m.lan_on && (addr & 0x400000u) && m.eop.efb_peek_z((addr >> 2) & 0x3FFu, (addr >> 12) & 0x3FFu, z)) {
            ++m.efb_peeks_served;
            return z & 0xFFFFFFu;
        }
        if (m.efb_peeks++ < 3)
            std::fprintf(stderr, "shadow-gc: EFB peek %08x (x %u y %u %s) answered 0 (no EFB read-back yet)\n", addr,
                         (addr >> 2) & 0x3FFu, (addr >> 12) & 0x3FFu, (addr & 0x400000u) ? "Z" : "colour");
        return 0;
    }
    m.loud_stop("read from unmapped address", addr);
}
void ext_write(NimbusCPU* cpu, u32 addr, u64 value, u8 size) {
    Machine& m = *g_machine;
    if (addr >= 0x81700000u && addr < 0x81800000u && !m.watch_printed) {
        m.watch_printed = true;
        std::fprintf(stderr, "[watch] write addr=%08x pc=%08x lr=%08x r3=%08x r4=%08x r5=%08x ctr=%08x\n", addr,
                     cpu->pc, cpu->lr, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->ctr);
    }
    if ((addr & 0xFF000000u) == 0xCC000000u) {
        m.slice_extra += kMmioAccessCycles;
        m.cpu.timebase = m.tb_base + (m.now + m.slice_extra) / kTbRatio;
        // 32-bit stores go through the device-aware path (DI/EXI/SI/GP);
        // everything else falls back to composed 16-bit halves there.
        if (size == 4) {
            mmio_write32(m, addr & 0xFFFFFFu, u32(value));
            return;
        }
        mmio_write(m, addr & 0xFFFFFFu, value, size);
        return;
    }
    if (m.vmem && addr >= kVmemBase && u64(addr) + size <= u64(kVmemBase) + kVmemSize) {
        u8* p = m.vmem + (addr - kVmemBase);
        for (int i = int(size) - 1; i >= 0; --i, value >>= 8) p[i] = u8(value);
        return;
    }
    if (addr >= kLcBase && addr + size <= kLcBase + kLcSize) {
        u8* p = m.lc.data() + (addr - kLcBase);
        for (int i = int(size) - 1; i >= 0; --i, value >>= 8) p[i] = u8(value);
        return;
    }
    if ((addr & 0xFF000000u) == 0xC8000000u) { // EFB poke: ignored, as the Nimbus host does
        if (m.efb_pokes++ < 3) std::fprintf(stderr, "shadow-gc: EFB poke %08x ignored (no EFB write-back)\n", addr);
        return;
    }
    m.loud_stop("write to unmapped address", addr);
}

u32 spr_read_hook(NimbusCPU* cpu, u16 spr, u32 cia) {
    (void)cpu;
    Machine& m = *g_machine;
    m.trace_spr_access(spr, false, 0, cia);
    if (spr == 287) return 0x00083214u; // PVR (Gekko)
    if (spr == 22) { // DEC: cycles remaining
        if (!m.dec_armed) return 0;
        return m.dec_deadline > m.now ? u32((m.dec_deadline - m.now) / kTbRatio) : u32(-s64((m.now - m.dec_deadline) / kTbRatio));
    }
    if (spr >= 1024) return 0;
    return m.spr_store[spr];
}
void spr_write_hook(NimbusCPU* cpu, u16 spr, u32 value, u32 cia) {
    (void)cpu;
    Machine& m = *g_machine;
    m.trace_spr_access(spr, true, value, cia);
    if (spr == 22) { // DEC
        m.dec_pending = false;
        if (value & 0x80000000u) {
            m.dec_armed = false;
        } else {
            m.dec_armed = true;
            m.dec_deadline = m.now + (u64(value) + 1) * kTbRatio;
        }
        return;
    }
    if (spr < 1024) m.spr_store[spr] = value;
    if (spr == 923 && (value & 0x2)) {
        // DMAL with DMA_T: locked-cache DMA. DMAU = RAM address | length
        // bits 0..4 (upper); DMAL = cache address | DMA_LD 0x10 (RAM to
        // cache) | length bits 2..3 (lower). Length in 32-byte lines, 0 = 128.
        const u32 dmau = m.spr_store[922];
        u32 lines = ((dmau & 0x1Fu) << 2) | ((value >> 2) & 3u);
        if (!lines) lines = 128;
        const u32 bytes = lines * 32;
        const u32 lc_off = (value & ~31u) - kLcBase;
        uint8_t* ram = m.ram_ptr(dmau & ~31u, bytes);
        if (!ram || lc_off + bytes > kLcSize) m.loud_stop("locked-cache DMA outside RAM / the cache", value);
        if (value & 0x10) std::memcpy(m.lc.data() + lc_off, ram, bytes);
        else std::memcpy(ram, m.lc.data() + lc_off, bytes);
        m.spr_store[923] = value & ~0x2u; // done at once: DMA_T reads back clear
    }
    if (spr == 1017) {
        // L2CR: the cache-enable bit reads back set once written; the
        // SDK polls it after programming the cache. Keep the written
        // value, with that bit set, so the poll terminates.
        m.spr_store[spr] = value | 0x80000000u;
    }
}
void cache_control_hook(NimbusCPU* cpu, u8 op, u32 ea, u32 cia) {
    (void)cpu; (void)op; (void)ea; (void)cia;
    // RAM is coherent in this model; cache maintenance is a no-op.
}
// System instructions a lifted core hands back to the host. Kit 07 cores
// answer these themselves; the Nimbus 2.4 GameCube cores leave them here
// (the same set the 2.4 host answered, same owner). Anything else is a loud
// stop: there is no interpreter.
void instruction_fallback(NimbusCPU* cpu, u32 instruction, u32 cia) {
    Machine& m = *g_machine;
    const u32 op = instruction >> 26, xo = (instruction >> 1) & 0x3FF;
    const u32 rd = (instruction >> 21) & 31, ra = (instruction >> 16) & 31, rb = (instruction >> 11) & 31;
    const u16 spr = u16(ra | (rb << 5));
    cpu->pc = cia + 4;
    if (op == 31) {
        switch (xo) {
        case 86: case 54: case 470: case 982: case 246: case 278: // dcbf dcbst dcbi icbi dcbtst dcbt
        case 598: case 854: case 566:                             // sync eieio tlbsync
        case 306:                                                 // tlbie: no TLB is modelled
            return;
        case 339: cpu->gpr[rd] = m.ppc_mfspr(cpu, spr, cia); return;     // mfspr
        case 467: m.ppc_mtspr(cpu, spr, cpu->gpr[rd], cia); return;      // mtspr
        case 371: cpu->gpr[rd] = spr == 269 ? u32(cpu->timebase >> 32) : u32(cpu->timebase); return; // mftb
        case 83: cpu->gpr[rd] = cpu->msr; return;                          // mfmsr
        case 146: cpu->msr = cpu->gpr[rd]; return;                         // mtmsr
        case 595: cpu->gpr[rd] = cpu->sr[ra & 15]; return;                 // mfsr
        case 210: cpu->sr[ra & 15] = cpu->gpr[rd]; return;                 // mtsr
        case 659: cpu->gpr[rd] = cpu->sr[cpu->gpr[rb] >> 28]; return;      // mfsrin
        case 242: cpu->sr[cpu->gpr[rb] >> 28] = cpu->gpr[rd]; return;      // mtsrin
        case 1014: {                                                       // dcbz
            const u32 ea = ((ra ? cpu->gpr[ra] : 0) + cpu->gpr[rb]) & ~31u;
            if (uint8_t* q = m.ram_ptr(ea, 32)) std::memset(q, 0, 32);
            else m.loud_stop("dcbz outside guest RAM", ea);
            return;
        }
        default: break;
        }
    } else if (op == 19 && xo == 150) {
        return; // isync
    }
    char buf[96];
    std::snprintf(buf, sizeof buf, "untranslated instruction %08x reached the host (no interpreter fallback)", instruction);
    m.loud_stop(buf, cia);
}

int sc_hle_handler(NimbusCPU* cpu, u32 cia);

// Vector stubs: the OS copies small PPC stubs to low RAM (0x500 external,
// 0x900 decrementer, 0xC00 system call, ...). Those stubs are not lifted
// code (they live below the DOL entry's function range); they save
// registers to an OS context and branch to a lifted handler. This runs
// exactly those stub words in place -- the TNRP vector-stub runner --
// for the instruction forms the SDK stubs use, and stops loudly on
// anything else. It never executes lifted-code addresses, and there is
// no general interpreter anywhere in this host.
bool host_call_hook(NimbusCPU* cpu, u32 address) {
    Machine& m = *g_machine;
    // Only the low-memory exception/syscall vector stubs (physical
    // 0x00000500 etc., aliased at guest 0x80000500) are host handled.
    // Everything else belongs to a lifted function; returning false
    // lets the dispatcher run it.
    const u32 vec0 = address >= kRamBase ? address - kRamBase : address;
    u32 stub_limit = 0x1000;
    if (m.module && m.module->code_count && m.module->code)
        stub_limit = (m.module->code[0].begin >= kRamBase) ? (m.module->code[0].begin - kRamBase) : 0x1000;
    if (vec0 >= stub_limit) return false;
    u32 pc = vec0;
    const bool trace = BENV("SHADOW_TRACE_VEC") != nullptr;
    for (int step = 0; step < 100000; ++step) {
        const uint8_t* pp = m.ram_ptr(pc + kRamBase, 4);
        if (!pp) m.loud_stop("vector stub fetch outside RAM", pc);
        const u32 w = rd32be(pp);
        const u32 opcode = w >> 26;
        const u32 f_rD = (w >> 21) & 31; // bits 6-10: RT/RS/rD/first GPR
        const u32 f_rA = (w >> 16) & 31; // bits 11-15: RA/second GPR
        const u32 f_rB = (w >> 11) & 31; // bits 16-20: RB/third GPR
        const u32 f_xo = (w >> 1) & 0x3FF;
        auto set_cr0 = [&](s64 v) {
            u32 bits = v < 0 ? 8u : v > 0 ? 4u : 2u;
            bits |= (cpu->xer >> 31) & 1u;
            cpu->cr = (cpu->cr & 0x0FFFFFFFu) | (bits << 28);
        };
        auto set_cr0_u32 = [&](u32 v) { set_cr0(s64(s32(v))); };
        if (trace && pc >= 0x500 && pc < 0x5a0)
            std::fprintf(stderr, "[vecstep] vec=%x word=%08x r3=%08x r4=%08x r5=%08x srr0=%08x srr1=%08x cr=%08x\n",
                         pc, w, cpu->gpr[3], cpu->gpr[4], cpu->gpr[5], cpu->srr0, cpu->srr1, cpu->cr);
        auto guest_ptr = [&](u32 ea, size_t n) -> uint8_t* {
            const u32 a = ea >= kRamBase ? ea : ea + kRamBase;
            uint8_t* q = m.ram_ptr(a, n);
            if (!q) m.loud_stop("vector stub access outside RAM", ea);
            return q;
        };
        auto addr_base = [&](u32 ra) -> u32 { return ra ? cpu->gpr[ra] : 0; };
        bool handled = true;
        u32 next_pc = pc + 4;
        switch (opcode) {
        case 18: { // b / ba (LK: link)
            s32 delta = s32(w & 0x03FFFFFCu);
            if (delta & 0x02000000) delta -= 0x04000000;
            const bool absolute = (w >> 1) & 1;
            if (w & 1) cpu->lr = pc + kRamBase + 4;
            next_pc = absolute ? u32(delta) : (pc + kRamBase + u32(delta)) - kRamBase;
            break;
        }
        case 16: { // bc
            const u32 bo = (w >> 21) & 31, bi = (w >> 16) & 31;
            const bool cr_bit = (cpu->cr >> (31 - bi)) & 1;
            bool take = false;
            if (bo == 20) take = true;
            else if (bo == 12) take = cr_bit;        // bt
            else if (bo == 4) take = !cr_bit;        // bf
            else if (bo == 16) { cpu->ctr--; take = cpu->ctr != 0; }          // bdnz
            else if (bo == 18) { cpu->ctr--; take = cpu->ctr == 0; }          // bdz
            else if (bo == 0) { cpu->ctr--; take = !cr_bit && cpu->ctr != 0; } // bdnzt
            else if (bo == 2) { cpu->ctr--; take = cr_bit && cpu->ctr != 0; }
            else if (bo == 8) { cpu->ctr--; take = !cr_bit && cpu->ctr == 0; }
            else if (bo == 10) { cpu->ctr--; take = cr_bit && cpu->ctr == 0; }
            else { handled = false; }
            s32 delta = s32(w & 0x0000FFFCu);
            if (delta & 0x00008000) delta -= 0x00010000;
            if (w & 1) cpu->lr = pc + kRamBase + 4;
            if (handled && take) {
                const bool absolute = (w >> 1) & 1;
                next_pc = absolute ? u32(delta) : (pc + kRamBase + u32(delta)) - kRamBase;
            }
            break;
        }
        case 19: { // bclr / bcctr / CR logical ops / mcrf / rfi (special)
            const u32 bo = (w >> 21) & 31, bi = (w >> 16) & 31;
            const bool cr_bit = (cpu->cr >> (31 - bi)) & 1;
            if (w == 0x4C000064u) { // rfi
                m.ppc_rfi(cpu, pc);
                cpu->downcount -= 1;
                if (trace) std::fprintf(stderr, "[vec] rfi at vec=%x -> pc=%08x srr0=%08x\n", pc, cpu->pc, cpu->srr0);
                return true;
            }
            bool take = false;
            if (f_xo == 16) { // bclr
                if (bo == 20) take = true;
                else if (bo == 12) take = cr_bit;
                else if (bo == 4) take = !cr_bit;
                else if (bo == 16) { cpu->ctr--; take = cpu->ctr != 0; }
                else if (bo == 0) { cpu->ctr--; take = cpu->ctr == 0; }
                else handled = false;
                if (handled) {
                    if (w & 1) cpu->lr = pc + kRamBase + 4;
                    if (take) next_pc = (cpu->lr & ~3u) - kRamBase;
                }
            } else if (f_xo == 528) { // bcctr
                if (bo == 20) take = true;
                else if (bo == 12) take = cr_bit;
                else if (bo == 4) take = !cr_bit;
                else handled = false;
                if (handled && take) next_pc = (cpu->ctr & ~3u) - kRamBase;
            } else if (f_xo == 150) { // isync: nothing to synchronise in this model
            } else if (f_xo == 0) { // mcrf: CR field BF <- CR field BFA
                const u32 bf = (w >> 23) & 7u, bfa = (w >> 18) & 7u;
                const u32 v = (cpu->cr >> (28 - 4 * bfa)) & 0xFu;
                cpu->cr = (cpu->cr & ~(0xFu << (28 - 4 * bf))) | (v << (28 - 4 * bf));
            } else if (f_xo >= 257 && f_xo <= 287 && (f_xo & 1) == 0) {
                // crand/cror/crandc/... simplified CR ops: crbD, crbA, crbB
                const u32 crbD = (w >> 21) & 31, crbA = (w >> 16) & 31, crbB = (w >> 11) & 31;
                const u32 a = (cpu->cr >> (31 - crbA)) & 1u, b2 = (cpu->cr >> (31 - crbB)) & 1u;
                const u32 kind = (f_xo - 257) / 2;
                u32 r = 0;
                switch (kind) {
                case 0: r = a & b2; break;      // crand 257
                case 1: r = ~a & b2; break;     // candc 257? actually crandc=129
                case 2: r = a & ~b2; break;     // crandc
                case 3: r = ~a & ~b2; break;    // cand
                case 4: r = a | b2; break;      // cror
                case 5: r = ~a | b2; break;
                case 6: r = a | ~b2; break;
                case 7: r = ~a | ~b2; break;
                case 8: r = a ^ b2; break;      // crxor
                case 9: r = ~(a ^ b2); break;   // creqv
                case 10: r = ~(a & b2); break;  // crnand
                case 11: r = ~(a | b2); break;  // crnor
                case 12: r = ~(a & b2); break;
                case 13: r = a | b2; break;
                case 14: r = ~(a ^ b2); break;
                default: handled = false; break;
                }
                if (handled) {
                    if (r) cpu->cr |= 1u << (31 - crbD);
                    else cpu->cr &= ~(1u << (31 - crbD));
                }
            } else {
                handled = false;
            }
            break;
        }
        case 24: // ori
            cpu->gpr[f_rA] = cpu->gpr[f_rD] | (w & 0xFFFFu);
            break;
        case 25: // oris
            cpu->gpr[f_rA] = cpu->gpr[f_rD] | ((w & 0xFFFFu) << 16);
            break;
        case 26: // xori
            cpu->gpr[f_rA] = cpu->gpr[f_rD] ^ (w & 0xFFFFu);
            break;
        case 27: // xoris
            cpu->gpr[f_rA] = cpu->gpr[f_rD] ^ ((w & 0xFFFFu) << 16);
            break;
        case 28: // andi. (sets CR0)
            cpu->gpr[f_rA] = cpu->gpr[f_rD] & (w & 0xFFFFu);
            set_cr0_u32(cpu->gpr[f_rA]);
            break;
        case 29: // andis. (sets CR0)
            cpu->gpr[f_rA] = cpu->gpr[f_rD] & ((w & 0xFFFFu) << 16);
            set_cr0_u32(cpu->gpr[f_rA]);
            break;
        case 14: // addi (RA=0 means base 0)
            cpu->gpr[f_rD] = addr_base(f_rA) + u32(s32(w & 0xFFFF));
            break;
        case 15: // addis (RA=0 means base 0)
            cpu->gpr[f_rD] = addr_base(f_rA) + (u32(s32(w & 0xFFFF)) << 16);
            break;
        case 20:
        case 21: { // rlwimi / rlwinm
            const u32 rs = f_rD, ra = f_rA, sh = f_rB;
            const u32 mb = (w >> 6) & 31, me = (w >> 1) & 31;
            u32 mask = 0;
            for (u32 i = 0; i < 32; ++i) {
                const bool in = mb <= me ? (i >= mb && i <= me) : (i >= mb || i <= me);
                if (in) mask |= (1u << (31 - i));
            }
            const u32 temp = (cpu->gpr[rs] << sh) | (sh ? (cpu->gpr[rs] >> (32 - sh)) : 0);
            if (opcode == 20)
                cpu->gpr[ra] = (cpu->gpr[ra] & ~mask) | (temp & mask);
            else
                cpu->gpr[ra] = temp & mask;
            if (w & 1) set_cr0_u32(cpu->gpr[ra]);
            break;
        }
        case 47: { // stmw
            const u32 first = f_rD;
            u32 a = addr_base(f_rA) + u32(s32(w & 0xFFFF));
            for (u32 r = first; r < 32; ++r, a += 4) wr32be(guest_ptr(a, 4), cpu->gpr[r]);
            break;
        }
        case 46: { // lmw
            const u32 first = f_rD;
            u32 a = addr_base(f_rA) + u32(s32(w & 0xFFFF));
            for (u32 r = first; r < 32; ++r, a += 4) cpu->gpr[r] = rd32be(guest_ptr(a, 4));
            break;
        }
        case 32: case 33: case 34: case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42: case 43: case 44: case 45: {
            // D-form loads/stores (with and without update; opcodes 33-45 odd/even mix)
            const bool update = (opcode == 33 || opcode == 35 || opcode == 37 || opcode == 39 || opcode == 41 ||
                                 opcode == 43 || opcode == 45);
            const u32 ra = f_rA, rt = f_rD;
            const u32 ea = addr_base(ra) + u32(s32(w & 0xFFFF));
            switch (opcode) {
            case 32: case 33: cpu->gpr[rt] = rd32be(guest_ptr(ea, 4)); break;   // lwz / lwzu
            case 34: case 35: cpu->gpr[rt] = *guest_ptr(ea, 1); break;         // lbz / lbzu
            case 36: case 37: wr32be(guest_ptr(ea, 4), cpu->gpr[rt]); break;   // stw / stwu
            case 38: case 39: *guest_ptr(ea, 1) = u8(cpu->gpr[rt]); break;     // stb / stbu
            case 40: case 41: cpu->gpr[rt] = rd16be(guest_ptr(ea, 2)); break;  // lhz / lhzu
            case 42: case 43: cpu->gpr[rt] = u32(s32(s16(rd16be(guest_ptr(ea, 2))))); break; // lha/lhau
            case 44: case 45: wr16be(guest_ptr(ea, 2), u16(cpu->gpr[rt])); break; // sth/sthu
            default: handled = false; break;
            }
            if (handled && update) cpu->gpr[ra] = ea;
            break;
        }
        case 31: { // X-form
            const u32 xo = f_xo;
            const u32 rs = f_rD, ra = f_rA, rb = f_rB;
            const u16 spr = u16(f_rA | (f_rB << 5));
            if (xo == 339) cpu->gpr[rs] = m.ppc_mfspr(cpu, spr, pc + kRamBase); // mfspr
            else if (xo == 467) m.ppc_mtspr(cpu, spr, cpu->gpr[rs], pc + kRamBase); // mtspr
            else if (xo == 83) cpu->gpr[rs] = cpu->msr; // mfmsr
            else if (xo == 146) cpu->msr = cpu->gpr[rs]; // mtmsr
            else if (xo == 19) cpu->gpr[rs] = cpu->cr; // mfcr
            else if (xo == 144) { // mtcrf: move rS fields selected by CRM
                const u32 crm = (w >> 12) & 0xFFu;
                for (u32 i = 0; i < 8; ++i) {
                    if (crm & (0x80u >> i)) {
                        const u32 shift = 28 - 4 * i;
                        cpu->cr = (cpu->cr & ~(0xFu << shift)) | (cpu->gpr[rs] & (0xFu << shift));
                    }
                }
            }
            else if (xo == 598 || xo == 150) { /* sync / isync */ }
            else if (xo == 444) cpu->gpr[ra] = cpu->gpr[rs] | cpu->gpr[rb]; // or
            else if (xo == 28) cpu->gpr[ra] = cpu->gpr[rs] & cpu->gpr[rb]; // and
            else if (xo == 316) cpu->gpr[ra] = cpu->gpr[rs] ^ cpu->gpr[rb]; // xor
            else if (xo == 124) cpu->gpr[ra] = ~(cpu->gpr[rs] & cpu->gpr[rb]); // nand
            else if (xo == 476) cpu->gpr[ra] = ~(cpu->gpr[rs] | cpu->gpr[rb]); // nor
            else if (xo == 284) cpu->gpr[ra] = ~(cpu->gpr[rs] ^ cpu->gpr[rb]); // eqv
            else if (xo == 412) cpu->gpr[ra] = cpu->gpr[rs] | ~cpu->gpr[rb]; // orc
            else if (xo == 60) cpu->gpr[ra] = cpu->gpr[rs] & ~cpu->gpr[rb]; // andc
            else if (xo == 24) { // slw
                const u32 sh = cpu->gpr[rb] & 63;
                cpu->gpr[ra] = sh > 31 ? 0 : cpu->gpr[rs] << sh;
            } else if (xo == 536) { // srw
                const u32 sh = cpu->gpr[rb] & 63;
                cpu->gpr[ra] = sh > 31 ? 0 : cpu->gpr[rs] >> sh;
            } else if (xo == 792) { // sraw
                const u32 sh = cpu->gpr[rb] & 63;
                cpu->gpr[ra] = u32(s32(cpu->gpr[rs]) >> (sh > 31 ? 31 : sh));
            } else if (xo == 824) { // srawi
                const u32 sh = rb;
                cpu->gpr[ra] = u32(s32(cpu->gpr[rs]) >> sh);
                cpu->xer = (cpu->xer & ~0x20000000u) | ((sh && (s32(cpu->gpr[rs]) < 0) && ((cpu->gpr[ra] << sh) != cpu->gpr[rs])) ? 0x20000000u : 0);
            } else if (xo == 23 || xo == 151 || xo == 279 || xo == 407 || xo == 87 || xo == 215 ||
                       xo == 343 || xo == 535 || xo == 534 || xo == 662 || xo == 790 || xo == 918) {
                const u32 ea = addr_base(ra) + cpu->gpr[rb];
                if (xo == 23) cpu->gpr[rs] = rd32be(guest_ptr(ea, 4)); // lwzx
                else if (xo == 151) wr32be(guest_ptr(ea, 4), cpu->gpr[rs]); // stwx
                else if (xo == 279) cpu->gpr[rs] = rd16be(guest_ptr(ea, 2)); // lhzx
                else if (xo == 407) wr16be(guest_ptr(ea, 2), u16(cpu->gpr[rs])); // sthx
                else if (xo == 87) cpu->gpr[rs] = *guest_ptr(ea, 1); // lbzx
                else if (xo == 215) *guest_ptr(ea, 1) = u8(cpu->gpr[rs]); // stbx
                else if (xo == 343) cpu->gpr[rs] = u32(s32(s16(rd16be(guest_ptr(ea, 2))))); // lhax
                else if (xo == 534) cpu->gpr[rs] = __builtin_bswap32(rd32be(guest_ptr(ea, 4))); // lwbrx
                else if (xo == 662) wr32be(guest_ptr(ea, 4), __builtin_bswap32(cpu->gpr[rs])); // stwbrx
                else if (xo == 790) cpu->gpr[rs] = u32(__builtin_bswap16(rd16be(guest_ptr(ea, 2)))); // lhbrx
                else if (xo == 918) wr16be(guest_ptr(ea, 2), __builtin_bswap16(u16(cpu->gpr[rs]))); // sthbrx
                else handled = false;
            } else if (xo == 86 || xo == 54 || xo == 470 || xo == 982) { /* dcbf/dcbst/dcbi/icbi */ }
            else {
                handled = false;
            }
            if (handled && (w & 1) && (xo >= 24 && xo <= 444 && xo != 339 && xo != 467)) {
                // Rc on logical ops sets CR0
                if (xo == 444 || xo == 28 || xo == 316 || xo == 124 || xo == 476 || xo == 284 || xo == 412 || xo == 60 || xo == 24 || xo == 536)
                    set_cr0_u32(cpu->gpr[ra]);
            }
            break;
        }
        case 10: { // cmplwi
            const u32 a = cpu->gpr[f_rA], b2 = w & 0xFFFFu;
            const u32 bf = (w >> 23) & 7u;
            u32 bits = a < b2 ? 8u : a > b2 ? 4u : 2u;
            bits |= (cpu->xer >> 31) & 1u;
            cpu->cr = (cpu->cr & ~(0xFu << (28 - 4 * bf))) | (bits << (28 - 4 * bf));
            break;
        }
        case 11: { // cmpwi
            const s32 a = s32(cpu->gpr[f_rA]), b2 = s32(w & 0xFFFF);
            const u32 bf = (w >> 23) & 7u;
            u32 bits = a < b2 ? 8u : a > b2 ? 4u : 2u;
            bits |= (cpu->xer >> 31) & 1u;
            cpu->cr = (cpu->cr & ~(0xFu << (28 - 4 * bf))) | (bits << (28 - 4 * bf));
            break;
        }
        case 12: { // addic
            const u32 a = addr_base(f_rA), b2 = u32(s32(w & 0xFFFF));
            const u32 res = a + b2;
            cpu->gpr[f_rD] = res;
            cpu->xer = (cpu->xer & ~0x20000000u) | ((res < a) ? 0x20000000u : 0);
            break;
        }
        case 13: { // addic.
            const u32 a = addr_base(f_rA), b2 = u32(s32(w & 0xFFFF));
            const u32 res = a + b2;
            cpu->gpr[f_rD] = res;
            cpu->xer = (cpu->xer & ~0x20000000u) | ((res < a) ? 0x20000000u : 0);
            set_cr0_u32(res);
            break;
        }
        default:
            handled = false;
            break;
        }
        if (!handled) {
            char buf[160];
            std::snprintf(buf, sizeof buf, "unsupported vector stub word %08x at %08x (stub runner stops here)", w, pc);
            m.loud_stop(buf, pc);
        }
        cpu->downcount -= 1;
        if (next_pc >= stub_limit) {
            // Back in real addresses: the lifted dispatcher runs from here.
            cpu->pc = next_pc + kRamBase;
            if (BENV("SHADOW_TRACE_VEC"))
                std::fprintf(stderr, "[vec] exit to lifted pc=%08x lr=%08x srr0=%08x srr1=%08x steps=%d\n", cpu->pc,
                             cpu->lr, cpu->srr0, cpu->srr1, step);
            return true;
        }
        pc = next_pc;
    }
    m.loud_stop("vector stub did not return", pc);
    return false;
}

// ------------------------------------------------------- PPCSync HLE
// The lifted core calls sagas_sc_hle(ctx, sc_pc) for every `sc` before
// taking a system-call exception. The only system calls this title's
// SDK makes through `sc` are the cache housekeeping traps whose
// handler lives at 0xC00: a bare `rfi`, or the 7-word SDK handler
// (HID0 ABE toggle around isync/sync, then rfi). When RAM at 0xC00
// holds one of those exact patterns, run it in place and return 1.
// Anything else returns 0 and the exception path stops loudly naming
// the stub -- there is no interpreter and no fallback.
int sc_hle_handler(NimbusCPU* cpu, u32 cia) {
    Machine& m = *g_machine;
    if (cpu->msr & 0x40u) return 0; // MSR[IP]: vectors live at 0xFFF00000, not handled here
    const uint8_t* h = m.ram + 0xC00;
    static const u32 bare[1] = {0x4C000064u};
    static const u32 sdk7[7] = {0x7D30FAA6u, 0x612A0008u, 0x7D50FBA6u, 0x4C00012Cu,
                                0x7C0004ACu, 0x7D30FBA6u, 0x4C000064u};
    const u32* pat = nullptr;
    int n = 0;
    if (rd32be(h) == bare[0]) {
        pat = bare; n = 1;
    } else {
        bool match = true;
        for (int i = 0; i < 7; ++i)
            if (rd32be(h + 4 * i) != sdk7[i]) match = false;
        if (match) { pat = sdk7; n = 7; }
    }
    if (!pat) return 0;
    const u32 exc = cpu->exception;
    m.take_exception(cpu, 0x8u, 0xC00u, cia + 4u, 0); // NIMBUS_PPC_EXC_SYSTEM_CALL
    for (int i = 0; i < n - 1; ++i) {
        const u32 w = pat[i], at = 0xC00u + 4u * u32(i);
        const u32 rs = (w >> 21) & 31, ra = (w >> 16) & 31;
        const u16 spr = u16(((w >> 16) & 31) | (((w >> 11) & 31) << 5));
        if ((w & 0xFC0007FFu) == 0x7C0002A6u) cpu->gpr[rs] = m.ppc_mfspr(cpu, spr, at);
        else if ((w & 0xFC0007FFu) == 0x7C0003A6u) m.ppc_mtspr(cpu, spr, cpu->gpr[rs], at);
        else if ((w >> 26) == 24) cpu->gpr[ra] = cpu->gpr[rs] | (w & 0xFFFFu); // ori
        // isync / sync: no-ops in this model
    }
    m.ppc_rfi(cpu, 0xC00u + 4u * u32(n - 1));
    cpu->exception = exc; // taken and returned from
    cpu->downcount -= n;
    return 1;
}

// ------------------------------------------------------------- events
void fire_events(Machine& m) {
    for (;;) {
        // Find the earliest due event (and the DEC timer).
        int best = -1;
        u64 best_at = UINT64_MAX;
        for (int i = 0; i < int(m.events.size()); ++i) {
            if (m.events[i].at <= m.now && m.events[i].at < best_at) {
                best_at = m.events[i].at;
                best = i;
            }
        }
        const bool dec_due = m.dec_armed && m.dec_deadline <= m.now;
        if (best < 0 && !dec_due) return;
        if (dec_due && (best < 0 || m.dec_deadline <= best_at)) {
            m.dec_armed = false;
            m.dec_pending = true; // delivered at the next dispatch boundary with EE on
            continue;
        }
        Event e = m.events[best];
        m.events.erase(m.events.begin() + best);
        switch (e.kind) {
        case EV_VI: {
            m.vi_half_line = (m.vi_half_line + 1) % kViHalfLinesPerFrame;
            m.schedule(EV_VI, e.at + kViHalfLineCycles);
            if (m.vi_half_line == 0 || m.vi_half_line == kViHalfLinesPerFrame / 2) {
                ++m.fields;
                if (m.lan_on) lan_field(m);
                if (m.opt.status_every && m.fields % m.opt.status_every == 0) {
                    const uint8_t* polled = m.ram_ptr(m.cpu.gpr[31], 2);
                    if (BENV("SHADOW_TRACE_FONT")) {
                        const u32 r13 = m.cpu.gpr[13];
                        const uint8_t* p1 = m.ram_ptr(r13 - 32504, 2);
                        const uint8_t* p2 = m.ram_ptr(r13 - 31512, 4);
                        const uint8_t* p3 = m.ram_ptr(r13 - 31504, 4);
                        const uint8_t* p4 = m.ram_ptr(r13 - 31500, 4);
                        const uint8_t* p5 = m.ram_ptr(r13 - 31508, 4);
                        std::fprintf(stderr, "[fontstate] r13=%08x enc=%04x base=%08x wt=%08x sheets=%u img=%08x\n", r13,
                                     p1 ? rd16be(p1) : 0xFFFF, p2 ? rd32be(p2) : 0, p3 ? rd32be(p3) : 0,
                                     p4 ? rd32be(p4) : 0, p5 ? rd32be(p5) : 0);
                        const uint32_t fontbase = p2 ? rd32be(p2) : 0;
                        if (fontbase >= 0x80000000u && fontbase < 0x81800000u) {
                            const uint8_t* f = m.ram_ptr(fontbase, 0x30);
                            if (f) std::fprintf(stderr, "[fontstate] hdr: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                                                rd32be(f), rd32be(f+4), rd32be(f+8), rd32be(f+12), rd32be(f+16), rd32be(f+20), rd32be(f+24), rd32be(f+28));
                        }
                    }
                    std::fprintf(stderr,
                                 "[status] field=%llu pc=%08x lr=%08x pi_cause=%05x pi_mask=%05x msr=%08x xfb=%08x gpbuf=%u draws=%llu events=%zu r31=%08x polled=%04x dspcr=%04x dspmailq=%zu ax=%llu/%llu/%llu/%llu\n",
                                 (unsigned long long)m.fields, m.cpu.pc, m.cpu.lr, m.pi_cause, m.pi_mask, m.cpu.msr,
                                 vi_xfb_top(m), m.gp_n ? *m.gp_n : 0, (unsigned long long)m.lift_draws, m.events.size(),
                                 m.cpu.gpr[31], polled ? rd16be(polled) : 0xFFFF, m.dspcr, m.dsp_mail.size(),
                                 (unsigned long long)m.ax.lists, (unsigned long long)m.ax.voice_frames,
                                 (unsigned long long)m.ax.stops, (unsigned long long)m.ax.loops);
                }
                dtk_advance(m);
                // SIPOLL: Y polls per field, X lines apart. Every field gets a
                // fresh report (the SDK reads the latest one each frame).
                if (m.si_poll_reg && ((m.si_poll_reg >> 8) & 0xFFu)) si_poll(m);
                vi_present(m);
                if (m.opt.frames && m.fields >= m.opt.frames) {
                    m.quit = true;
                    m.stop_reason = "frame limit reached";
                    break;
                }
            }
            {
                // Beam compare: each display interrupt register raises its top
                // bit on the half-line where its vertical line (VCT, bits
                // 16..26) is reached and whose half its horizontal count (HCT,
                // bits 0..10) selects: past the half-line width (HTR0 HLW, bits
                // 0..9) is the second half. The SDK sets DI0 to line 263, second
                // half = half-line 525, the first of the odd field; firing it on
                // 524 (still the even field) put both of a frame's buffer swaps
                // into one field, so a 60-picture game showed only 30.
                const u32 vct = 1 + m.vi_half_line / 2;
                const u32 hlw = vi_reg32(m, 0x04) & 0x3FFu;
                for (int i = 0; i < 4; ++i) {
                    const u32 off = 0x30 + 4 * i;
                    const u32 r = vi_reg32(m, off);
                    const u32 half = (r & 0x7FFu) > hlw ? 1u : 0u;
                    if (((r >> 16) & 0x7FFu) == vct && (m.vi_half_line & 1u) == half) vi_set_reg32(m, off, r | 0x80000000u);
                }
                vi_update_irq(m);
            }
            break;
        }
        case EV_DI_DONE:
            m.di_regs[7] &= ~1u;
            m.di_regs[0] |= 0x10u;
            di_update_irq(m);
            break;
        case EV_MC_DONE:
            m.mc_status |= 0x01;
            m.mc_status &= ~0x80u;
            m.mc_irq_set = true;
            // The card signals the finished erase/program on its interrupt
            // line (enabled by command 81 01): EXIINT on channel 0, which
            // the SDK waits for before the next page.
            if (m.mc_irq_switch & 1) m.exi_csr[0] |= 0x2;
            exi_update_irq(m);
            card_flush(m);
            break;
        case EV_DSP_MAIL:
            if (m.ucode == 4 && (e.arg >> 16) == 0xF355u) { // JAudio: DSP_SYNC, then the mail syncDSP reads
                dsp_push(m, 0xDCD10004u, true);
                dsp_push(m, u32(e.arg), false);
            } else
                dsp_push(m, e.arg, true);
            break;
        case EV_AI_DMA: {
            // One AI-DMA buffer played: AIDINT in DSPCR; the DMA restarts
            // from the start address while it stays enabled. The buffer
            // that just played goes to the output.
            if (const uint8_t* pcm = m.ram_ptr(m.aid_play, m.aid_play_len))
                m.eop.audio(0, pcm, m.aid_play_len / 4, aid_rate(m), 255, 255);
            dsp_raise(m, 0x8);
            if (m.aid_ctrl & 0x8000) {
                const u32 blocks = (m.aid_ctrl & 0x7FFF) ? (m.aid_ctrl & 0x7FFF) : 1;
                m.aid_left = u16(blocks);
                m.aid_play = m.aid_start;
                m.aid_play_len = blocks * 32;
                m.schedule(EV_AI_DMA, m.now + u64(blocks) * 32 * kCpuHz / (4 * aid_rate(m)));
            }
            break;
        }
        case EV_AI_IT:
            ai_rebase(m);
            m.ai_ctrl |= 0x8; // AIINT
            ai_update_irq(m);
            break;
        case EV_ARAM_DONE:
            m.dspcr &= ~0x200u;
            dsp_raise(m, 0x20);
            break;
        case EV_DEC:
            break;
        }
    }
}

void live_input(const SagasLivePad* pad) {
    Machine& m = *g_machine;
    if (pad->port > 3) return;
    Machine::LivePad& lp = m.live[pad->port];
    // Ports 1-3: attached while a controller is there (error 0 = PAD_ERR_NONE).
    if (pad->port != 0) {
        const bool now = pad->error == 0;
        if (now != lp.connected.load())
            std::fprintf(stderr, "shadow-gc: controller %s on port %u\n", now ? "attached" : "detached", pad->port + 1);
        lp.connected.store(now);
        if (!now) return;
    }
    // Renderer window buttons use the SagasLivePad mask, which matches
    // the GC pad report bits used by si_execute.
    if (BENV("SHADOW_TRACE_PAD") && pad->buttons != lp.buttons.load())
        std::fprintf(stderr, "[pad] port %u buttons %04x stick %d,%d field %llu\n", pad->port, pad->buttons, pad->x, pad->y,
                     (unsigned long long)m.fields);
    lp.buttons.store(pad->buttons);
    lp.x.store(pad->x);
    lp.y.store(pad->y);
    lp.cx.store(pad->cx);
    lp.cy.store(pad->cy);
    lp.l.store(pad->l);
    lp.r.store(pad->r);
}

// ---------------------------------------------------------- save states
// A state is taken between two dispatches of the core, where the whole machine is the CPU registers, guest RAM, ARAM,
// the devices below, the active core's Direct GX gather state and the GX register file the renderer was last handed
// (GxShadow). The renderer's own caches are not part of it: a load resets its stream and hands it every register
// again. The memory card is not part of it either: a load never takes a player's saves back.
constexpr char kStateMagic[8] = {'F', 'N', 'S', 'T', 'A', 'T', 'E', '1'};
constexpr u32 kStateVersion = 1;
std::atomic<bool> g_state_save{false}, g_state_load{false};
std::string g_state_load_path; // empty: the newest state (set before g_state_load)
bool g_pace_reset = false;     // guest time moved under the pacing and the overlay's counters

struct StateIO {
    bool saving;
    std::vector<u8>& buf;
    size_t pos = 0;
    bool ok = true;
    void raw(void* p, size_t n) {
        if (saving) {
            const u8* q = static_cast<const u8*>(p);
            buf.insert(buf.end(), q, q + n);
        } else if (!ok || n > buf.size() - pos) {
            ok = false;
        } else {
            std::memcpy(p, buf.data() + pos, n);
            pos += n;
        }
    }
    template <class T> void pod(T& v) {
        static_assert(std::is_trivially_copyable<T>::value, "state fields are plain data");
        raw(&v, sizeof v);
    }
    template <class T> void vec(std::vector<T>& v) {
        u64 n = v.size();
        pod(n);
        if (!saving) {
            if (!ok || n > (u64(1) << 28)) { ok = false; return; }
            v.resize(size_t(n));
        }
        raw(v.data(), size_t(n) * sizeof(T));
    }
    template <class T> void deq(std::deque<T>& d) {
        u64 n = d.size();
        pod(n);
        if (saving) {
            for (T& x : d) pod(x);
        } else {
            if (!ok || n > (u64(1) << 20)) { ok = false; return; }
            d.clear();
            for (u64 i = 0; i < n && ok; ++i) {
                T x{};
                pod(x);
                d.push_back(x);
            }
        }
    }
};

// The lift a state belongs to: every core's function table (begin, limit per function) and module facts.
u64 state_core_fingerprint(const Machine& m) {
    u64 h = 0xCBF29CE484222325ull;
    auto mix = [&](const void* p, size_t n) {
        const u8* b = static_cast<const u8*>(p);
        for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
    };
    for (const Core& c : m.cores) {
        const NimbusModule* mod = c.module;
        mix(&mod->entry, sizeof mod->entry);
        mix(&mod->state_bytes, sizeof mod->state_bytes);
        mix(&mod->function_count, sizeof mod->function_count);
        mix(mod->functions, sizeof(NimbusCodeRange) * mod->function_count);
        mix(&c.rel_id, sizeof c.rel_id);
        mix(&c.rel_base, sizeof c.rel_base);
    }
    return h;
}

// Every field of the machine a state holds, in one order for saving and loading.
void state_fields(Machine& m, StateIO& io) {
    io.raw(&m.cpu, offsetof(NimbusCPU, external_read)); // registers up to the host's hooks and pointers
    io.raw(m.ram, kRamSize);
    u64 aram = m.aram.size();
    io.pod(aram);
    if (aram != m.aram.size()) { io.ok = false; return; }
    io.raw(m.aram.data(), m.aram.size());

    io.pod(m.now); io.pod(m.fields); io.pod(m.xfb_flips); io.pod(m.draws_at_present); io.pod(m.copies_at_present);
    io.pod(m.idle_skipped); io.pod(m.scene_rel);
    io.vec(m.events);
    io.pod(m.pi_cause); io.pod(m.pi_mask);
    io.vec(m.mmio);
    io.pod(m.vi_started); io.pod(m.xfb_address); io.pod(m.vi_half_line);
    io.pod(m.cp_base); io.pod(m.cp_end); io.pod(m.cp_wptr); io.pod(m.cp_rptr);
    // cp_pos0 is a position in the renderer's stream, which only moves on: kept as its distance behind the stream.
    tnrp::NimbusGxStream* s = m.eop.gx_stream();
    u64 behind = io.saving ? s->fifo_pos - m.cp_pos0 : 0;
    io.pod(behind);
    if (!io.saving) m.cp_pos0 = s->fifo_pos - behind;
    io.pod(m.bp_active); io.pod(m.bp_offset); io.pod(m.cp_active);
    io.pod(m.gp_linked); io.pod(m.pi_base); io.pod(m.pi_end); io.pod(m.pi_wptr); io.pod(m.pi_burst);
    io.pod(m.dl_bytes); io.pod(m.dl_lists);
    io.pod(m.pe_token); io.pod(m.pe_ctrl); io.pod(m.fin_after_token);
    io.pod(m.dec_armed); io.pod(m.dec_pending); io.pod(m.dec_deadline); io.pod(m.tb_base); io.pod(m.slice_extra);
    io.pod(m.lc); io.pod(m.spr_store);
    io.pod(m.pads);
    io.pod(m.si_comcsr); io.pod(m.si_poll_reg); io.pod(m.si_sr); io.pod(m.si_poll_next_at);
    io.pod(m.mc_cmd); io.pod(m.mc_pos); io.pod(m.mc_addr); io.pod(m.mc_buf); io.pod(m.mc_status);
    io.pod(m.mc_irq_switch); io.pod(m.mc_irq_set); io.pod(m.exi_csr);
    io.pod(m.ipl_pending); io.pod(m.ipl_pending_n); io.pod(m.ipl_cmd); io.pod(m.ipl_cmd_bytes); io.pod(m.ipl_cursor);
    io.pod(m.sram);
    io.pod(m.cpu_mailbox); io.deq(m.dsp_mail); io.pod(m.dsp_last_mail); io.pod(m.dspcr); io.pod(m.ucode);
    io.pod(m.rom_param); io.pod(m.rom_ucode_addr); io.pod(m.rom_ucode_len); io.pod(m.ax_state); io.pod(m.ax_words);
    io.pod(m.ax);
    Machine::JAudio& j = m.jaudio;
    io.pod(j.need); io.pod(j.halt_cmd); io.vec(j.cmd);
    io.pod(j.voices); io.pod(j.voice_buf); io.pod(j.render_tables); io.pod(j.adpcm_filters); io.pod(j.fx_buf);
    io.pod(j.sub_frames); io.pod(j.sub_frame); io.pod(j.mixer_level); io.pod(j.out_left); io.pod(j.out_right);
    io.pod(j.frame); io.pod(j.commands); io.pod(j.sub_frames_done); io.pod(j.voices_ended); io.pod(j.voices_stopped);
    io.pod(j.dec);
    io.pod(m.aid_play); io.pod(m.aid_play_len); io.pod(m.ar_mm); io.pod(m.ar_ar); io.pod(m.ar_cnt);
    io.pod(m.ar_info); io.pod(m.ar_mode); io.pod(m.ar_refresh); io.pod(m.aid_start); io.pod(m.aid_ctrl);
    io.pod(m.aid_left); io.pod(m.ai_ctrl); io.pod(m.ai_scnt_base); io.pod(m.ai_it); io.pod(m.ai_count_base_cycles);
    io.pod(m.ai_volume);
    io.pod(m.dtk_stream); io.pod(m.dtk_stop_at_end); io.pod(m.dtk_pos); io.pod(m.dtk_start); io.pod(m.dtk_len);
    io.pod(m.dtk_next_start); io.pod(m.dtk_next_len); io.pod(m.dtk_hist); io.pod(m.dtk_last_cycle); io.pod(m.dtk_frac);
    io.pod(m.di_regs); io.pod(m.di_started);

    // The active core's Direct GX gather state: bytes of commands and of an open draw not yet sent as records.
    u64 active = m.active_core;
    io.pod(active);
    if (!io.saving) {
        if (active >= m.cores.size() || !m.cores[active].has_gx) { io.ok = false; return; }
        m.active_core = size_t(active);
    }
    Core& c = m.cores[m.active_core];
    u32 n = *c.gp_n;
    io.pod(n);
    if (n > kGpBufBytes) { io.ok = false; return; }
    io.raw(c.gp_buf, n);
    if (!io.saving) *c.gp_n = n;
    io.pod(*c.tail_n); io.pod(*c.draw_open); io.pod(*c.draw_raw); io.pod(*c.last_slot); io.pod(*c.tail_thread);
    io.raw(c.scopes, sizeof(NgxSlot) * kNgxScopeSlots);
    io.vec(m.gp_acc);

    io.pod(m.eop.shadow);
}

std::string state_dir(const Machine& m) {
    if (!m.opt.state_dir.empty()) return m.opt.state_dir;
    return m.opt.save_dir + "/../states";
}

// The newest *.fnstate in the state folder ("" when there is none).
std::string newest_state(const Machine& m) {
    const std::string dir = state_dir(m);
    std::string best;
    time_t best_t = 0;
    if (DIR* d = opendir(dir.c_str())) {
        while (const dirent* e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() < 9 || name.compare(name.size() - 8, 8, ".fnstate")) continue;
            struct stat st{};
            const std::string p = dir + "/" + name;
            if (stat(p.c_str(), &st) == 0 && (best.empty() || st.st_mtime > best_t || (st.st_mtime == best_t && p > best))) {
                best = p;
                best_t = st.st_mtime;
            }
        }
        closedir(d);
    }
    return best;
}

void ensure_dir(const std::string& path); // fwd
void use_core_gx(Machine& m, size_t next); // fwd

// Between dispatches: the renderer has executed every request published so far (gx_flush raised them).
bool save_state(Machine& m) {
    m.eop.sync();
    std::vector<u8> buf;
    buf.reserve(kRamSize + m.aram.size() + (1u << 20));
    StateIO io{true, buf};
    char magic[8];
    std::memcpy(magic, kStateMagic, 8);
    io.raw(magic, 8);
    u32 version = kStateVersion;
    io.pod(version);
    char game[8]{};
    std::memcpy(game, m.module->game, 8);
    io.raw(game, 8);
    u64 fp = state_core_fingerprint(m);
    io.pod(fp);
    state_fields(m, io);
    const std::string dir = state_dir(m);
    ensure_dir(dir);
    char stamp[32];
    const time_t t = time(nullptr);
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&t));
    const std::string path = dir + "/" + std::string(m.module->game, strnlen(m.module->game, 6)) + "-" + stamp + "-f" +
                             std::to_string(m.fields) + ".fnstate";
    const std::string tmp = path + ".part";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f || std::fwrite(buf.data(), 1, buf.size(), f) != buf.size() || std::fclose(f) != 0 ||
        std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::fprintf(stderr, "shadow-gc: save state FAILED: cannot write %s\n", path.c_str());
        return false;
    }
    std::fprintf(stderr, "shadow-gc: state saved at field %llu: %s (%zu bytes)\n", (unsigned long long)m.fields, path.c_str(),
                 buf.size());
    return true;
}

// A state from another game, lift or version is refused with a reason and the game goes on; a state that fails
// part-way through (truncated file) is a loud stop, since the machine is then half loaded.
bool load_state(Machine& m, std::string path) {
    if (path.empty()) path = newest_state(m);
    if (path.empty()) {
        std::fprintf(stderr, "shadow-gc: load state: no state in %s yet (F5 saves one)\n", state_dir(m).c_str());
        return false;
    }
    if (!m.eop.can_load_states()) {
        std::fprintf(stderr, "shadow-gc: load state refused: this Eye of Providence has no stream reset\n");
        return false;
    }
    std::vector<u8> buf;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        buf.resize(size > 0 ? size_t(size) : 0);
        const bool read_ok = std::fread(buf.data(), 1, buf.size(), f) == buf.size();
        std::fclose(f);
        if (!read_ok) buf.clear();
    }
    StateIO io{false, buf};
    char magic[8]{}, game[8]{};
    u32 version = 0;
    u64 fp = 0;
    io.raw(magic, 8);
    io.pod(version);
    io.raw(game, 8);
    io.pod(fp);
    const char* why = !io.ok || std::memcmp(magic, kStateMagic, 8) ? "not a state of this port"
                      : version != kStateVersion                     ? "made by another state version"
                      : std::memcmp(game, m.module->game, 6)         ? "made for another game"
                      : fp != state_core_fingerprint(m)              ? "made with another lift of the game (states belong to one core)"
                                                                     : nullptr;
    if (why) {
        std::fprintf(stderr, "shadow-gc: load state refused (%s): %s\n", why, path.c_str());
        return false;
    }
    m.eop.sync();
    m.eop.wait_executed();
    state_fields(m, io);
    if (!io.ok || io.pos != buf.size()) m.loud_stop("save state truncated or malformed while loading", u32(io.pos));
    m.module->restore(&m.cpu);
    use_core_gx(m, m.active_core);
    // The renderer's draw-done and token reports only count on; everything published so far has been raised.
    m.eop.take_tokens();
    m.eop.host_tokens.clear();
    m.pe_finish_seen = m.eop.finish_done.load();
    m.det_fin_raised = m.eop.fin_req;
    m.eop.reload_registers();
    g_pace_reset = true;
    std::fprintf(stderr, "shadow-gc: state loaded, field %llu: %s\n", (unsigned long long)m.fields, path.c_str());
    return true;
}

// Window keys (renderer thread: only the request is recorded). F5 saves, F7 loads the newest state.
void state_hotkey(void*, int key, int) {
    constexpr int kF5 = 0x4000003E, kF7 = 0x40000040; // SDL keycodes
    if (key == kF5) g_state_save = true;
    if (key == kF7) g_state_load = true;
}

// --------------------------------------------------------------- setup
void ensure_dir(const std::string& path) {
    if (path.empty()) return;
    std::string cur;
    for (char c : path) {
        cur += c;
        if (c == '/' && cur.size() > 1) shadow_mkdir(cur.substr(0, cur.size() - 1).c_str());
    }
    shadow_mkdir(path.c_str());
}

bool card_load(Machine& m, const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f) {
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (n >= 8192 * 5) {
            m.card.resize(size_t(n));
            if (std::fread(m.card.data(), 1, m.card.size(), f) == m.card.size()) {
                std::fclose(f);
                return true;
            }
        }
        std::fclose(f);
    }
    // Factory-format a 16 Mbit (2 MiB) card, like a new card.
    m.card.assign(2u << 20, 0xFF);
    hashi_mc_format(m.card.data(), u32(m.card.size()), (u64(rtc_seconds_since_2000(m.now)) + 946684800ull) * 40500000ull);
    m.card_dirty = true;
    return true;
}

#if !defined(_WIN32) && !defined(__ANDROID__)
// ------------------------------------------------------------ huge pages
// From the Nimbus host (hugetext / hugeram). The core's code is ~150 MiB, far
// beyond what 4 KiB iTLB entries cover, so the CPU thread would pay
// instruction-TLB misses all the time. Before any core code runs, the
// 2 MiB-aligned part of each executable segment is copied out, replaced by
// anonymous memory advised MADV_HUGEPAGE, copied back (chunks nearest the hot
// code first, in case huge pages run short), collapsed and made read+exec
// again: same addresses, same bytes. SHADOW_HUGETEXT=0 disables it (perf then
// sees that range as anonymous memory: profile with it off to get names).
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
struct HugeText { uintptr_t seg[8][2]; int n = 0; } g_hugetext;
int ht_phdr(dl_phdr_info* info, size_t, void* data) {
    const uintptr_t want = uintptr_t(data);
    bool mine = false;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        const uintptr_t lo = info->dlpi_addr + ph->p_vaddr, hi = lo + ph->p_memsz;
        if (want >= lo && want < hi) mine = true;
    }
    if (!mine) return 0;
    for (int i = 0; i < info->dlpi_phnum && g_hugetext.n < 8; ++i) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X)) continue;
        g_hugetext.seg[g_hugetext.n][0] = info->dlpi_addr + ph->p_vaddr;
        g_hugetext.seg[g_hugetext.n][1] = g_hugetext.seg[g_hugetext.n][0] + ph->p_memsz;
        g_hugetext.n++;
    }
    return 1;
}
size_t ht_remap(uintptr_t seg_lo, uintptr_t seg_hi, uintptr_t anchor) {
    const uintptr_t H = uintptr_t(2) << 20, lo = (seg_lo + H - 1) & ~(H - 1), hi = seg_hi & ~(H - 1);
    if (hi <= lo) return 0;
    const size_t len = hi - lo;
    void* tmp = std::malloc(len);
    if (!tmp) return 0;
    std::memcpy(tmp, reinterpret_cast<void*>(lo), len);
    if (mmap(reinterpret_cast<void*>(lo), len, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) !=
        reinterpret_cast<void*>(lo)) {
        std::fprintf(stderr, "shadow-gc: hugetext: remap failed\n");
        std::abort(); // the code is gone: cannot continue
    }
    madvise(reinterpret_cast<void*>(lo), len, MADV_HUGEPAGE);
    const uintptr_t a = anchor >= lo && anchor < hi ? anchor & ~(H - 1) : lo;
    for (uintptr_t d = 0; d <= len; d += H) {
        if (a + d < hi) std::memcpy(reinterpret_cast<void*>(a + d), static_cast<char*>(tmp) + (a + d - lo), H);
        if (d && a >= lo + d) std::memcpy(reinterpret_cast<void*>(a - d), static_cast<char*>(tmp) + (a - d - lo), H);
    }
    for (uintptr_t d = 0; d <= len; d += H) {
        if (a + d < hi) madvise(reinterpret_cast<void*>(a + d), H, MADV_COLLAPSE);
        if (d && a >= lo + d) madvise(reinterpret_cast<void*>(a - d), H, MADV_COLLAPSE);
    }
    mprotect(reinterpret_cast<void*>(lo), len, PROT_READ | PROT_EXEC);
    __builtin___clear_cache(reinterpret_cast<char*>(lo), reinterpret_cast<char*>(hi));
    std::free(tmp);
    return len;
}
long smaps_kb(const char* key) {
    long kb = 0;
    if (FILE* f = std::fopen("/proc/self/smaps_rollup", "r")) {
        char l[256];
        const size_t k = std::strlen(key);
        while (std::fgets(l, sizeof l, f)) if (!std::strncmp(l, key, k)) kb = std::atol(l + k);
        std::fclose(f);
    }
    return kb;
}
// anchor: an address in the core's hottest code (its dispatcher).
void hugetext(uintptr_t anchor) {
    if (BENV("SHADOW_HUGETEXT") && !std::strcmp(BENV("SHADOW_HUGETEXT"), "0")) return;
    dl_iterate_phdr(ht_phdr, reinterpret_cast<void*>(anchor));
    size_t total = 0;
    for (int i = 0; i < g_hugetext.n; ++i) total += ht_remap(g_hugetext.seg[i][0], g_hugetext.seg[i][1], anchor);
    std::fprintf(stderr, "shadow-gc: hugetext: %zu MiB of core code remapped, %ld MiB on 2 MiB pages\n", total >> 20,
                 smaps_kb("AnonHugePages:") >> 10);
    // Re-collapse later on an idle-priority thread (memory is usually less
    // fragmented after startup; collapsing on the CPU thread was a hitch).
    std::thread([] {
        const sched_param sp{};
        pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
        for (int wait : {10, 50}) {
            std::this_thread::sleep_for(std::chrono::seconds(wait));
            const uintptr_t H = uintptr_t(2) << 20;
            for (int i = 0; i < g_hugetext.n; ++i)
                for (uintptr_t a = (g_hugetext.seg[i][0] + H - 1) & ~(H - 1); a + H <= g_hugetext.seg[i][1]; a += H)
                    madvise(reinterpret_cast<void*>(a), H, MADV_COLLAPSE);
        }
    }).detach();
}
// Guest RAM on 2 MiB pages (SHADOW_HUGERAM=0 disables).
void hugeram(u8* ram, size_t len) {
    if (BENV("SHADOW_HUGERAM") && !std::strcmp(BENV("SHADOW_HUGERAM"), "0")) return;
    const uintptr_t H = uintptr_t(2) << 20;
    if ((uintptr_t(ram) | len) & (H - 1)) return;
    madvise(ram, len, MADV_HUGEPAGE);
    int ok = 0, n = 0;
    for (uintptr_t a = uintptr_t(ram); a < uintptr_t(ram) + len; a += H, ++n)
        ok += madvise(reinterpret_cast<void*>(a), H, MADV_COLLAPSE) == 0;
    std::fprintf(stderr, "shadow-gc: hugeram: %d/%d guest-RAM chunks on 2 MiB pages\n", ok, n);
}

// ------------------------------------------------------------ threads
// Thread placement on CPUs with efficiency cores (SHADOW_PLACE=off disables it):
// the CPU thread (this process's main thread) gets the highest-clocked core to
// itself (its SMT sibling stays free), and the renderer's worker threads
// (sagas-*) run on the efficiency cores, so the guest CPU keeps its top clock.
// Placement is read from sysfs; a CPU with one class of core is left alone.
// Each game holds its physical core with a lock file in /dev/shm for its whole
// life (the kernel lets go when the process ends), so a second game started
// beside it takes the next fastest free core: two games pinned to one core ran
// at half speed each (laptop, cpus 1-4 all 4.8 GHz, every game chose cpu 1).
struct Placement {
    bool active = false;
    cpu_set_t main_set, worker_set;
    std::vector<pid_t> placed;
};
u32 cpu_max_khz(int cpu) {
    char path[96];
    std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    FILE* f = std::fopen(path, "r");
    unsigned long v = 0;
    if (f) { if (std::fscanf(f, "%lu", &v) != 1) v = 0; std::fclose(f); }
    return u32(v);
}
std::vector<int> cpu_siblings(int cpu) {
    char path[96];
    std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    std::vector<int> out;
    if (FILE* f = std::fopen(path, "r")) {
        int a = 0, b = 0;
        char sep = 0;
        while (std::fscanf(f, "%d", &a) == 1) {
            b = a;
            if (std::fscanf(f, "%c", &sep) == 1 && sep == '-') { if (std::fscanf(f, "%d", &b) != 1) b = a; sep = 0; }
            for (int c = a; c <= b; ++c) out.push_back(c);
            if (sep != ',' && sep != 0) break;
        }
        std::fclose(f);
    }
    return out;
}
Placement plan_placement() {
    Placement p;
    if (BENV("SHADOW_PLACE") && std::string(BENV("SHADOW_PLACE")) == "off") return p;
    const int n = int(sysconf(_SC_NPROCESSORS_CONF));
    std::vector<u32> khz(n);
    u32 top = 0, low = ~0u;
    for (int c = 0; c < n; ++c) {
        khz[c] = cpu_max_khz(c);
        if (khz[c]) { top = std::max(top, khz[c]); low = std::min(low, khz[c]); }
    }
    if (!top || low == ~0u) return p;
    // Hybrid Intel CPUs list their core types (cpu_core = performance,
    // cpu_atom = efficiency); low-power efficiency cores (a lower clock than
    // the other efficiency cores) are left out. Without those lists: one class.
    auto read_list = [](const char* path) {
        std::vector<int> out;
        if (FILE* f = std::fopen(path, "r")) {
            int a = 0, b = 0;
            char sep = 0;
            while (std::fscanf(f, "%d", &a) == 1) {
                b = a;
                sep = 0;
                if (std::fscanf(f, "%c", &sep) == 1 && sep == '-') {
                    if (std::fscanf(f, "%d", &b) != 1) b = a;
                    if (std::fscanf(f, "%c", &sep) != 1) sep = 0;
                }
                for (int c = a; c <= b; ++c) out.push_back(c);
                if (sep != ',') break;
            }
            std::fclose(f);
        }
        return out;
    };
    std::vector<int> perf = read_list("/sys/devices/cpu_core/cpus"), atom = read_list("/sys/devices/cpu_atom/cpus"), eff;
    u32 atom_top = 0;
    for (int c : atom) if (c < n) atom_top = std::max(atom_top, khz[c]);
    for (int c : atom) if (c < n && khz[c] * 4 >= atom_top * 3) eff.push_back(c);
    if (eff.empty() || perf.empty()) return p; // one class of core: leave the scheduler alone
    std::vector<int> order;
    for (int c : perf) if (c < n) order.push_back(c);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return khz[a] > khz[b]; });
    int best = -1;
    for (int c : order) {
        const std::vector<int> sib = cpu_siblings(c);
        const int core = sib.empty() ? c : *std::min_element(sib.begin(), sib.end());
        char lock[64];
        std::snprintf(lock, sizeof lock, "/dev/shm/nimbus-gc-core%d.lock", core);
        const int fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (fd < 0) continue;
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) { best = c; break; }   // (fd stays open: the core is held until exit)
        close(fd);
    }
    CPU_ZERO(&p.main_set);
    CPU_ZERO(&p.worker_set);
    if (best >= 0) {
        CPU_SET(best, &p.main_set);
    } else {
        for (int c : order) CPU_SET(c, &p.main_set);
        std::fprintf(stderr, "shadow-gc: every performance core is held by another game: the CPU thread is not pinned\n");
    }
    for (int c : eff) CPU_SET(c, &p.worker_set);
    p.active = true;
    if (best >= 0)
        std::fprintf(stderr, "shadow-gc: CPU thread on cpu %d (%u MHz, sibling kept free), %zu renderer cores\n", best,
                     khz[best] / 1000, eff.size());
    return p;
}
// Place the main thread once and each renderer worker as it appears.
void apply_placement(Placement& p) {
    if (!p.active) return;
    const pid_t self = getpid();
    DIR* d = opendir("/proc/self/task");
    if (!d) return;
    while (dirent* e = readdir(d)) {
        const pid_t tid = pid_t(std::atoi(e->d_name));
        if (tid <= 0 || std::find(p.placed.begin(), p.placed.end(), tid) != p.placed.end()) continue;
        char path[64], comm[32] = {0};
        std::snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
        if (FILE* f = std::fopen(path, "r")) { if (!std::fgets(comm, sizeof comm, f)) comm[0] = 0; std::fclose(f); }
        if (tid == self) sched_setaffinity(tid, sizeof p.main_set, &p.main_set);
        else if (!std::strncmp(comm, "sagas-", 6)) sched_setaffinity(tid, sizeof p.worker_set, &p.worker_set);
        else continue;
        p.placed.push_back(tid);
    }
    closedir(d);
}

#else
// Windows and Android: no huge-page remapping of the core's code and no core placement.
void hugetext(uintptr_t) {}
void hugeram(u8*, size_t) {}
struct Placement { bool active = false; };
Placement plan_placement() { return {}; }
void apply_placement(Placement&) {}
#endif

// ------------------------------------------------------------ cores
#if defined(__ANDROID__)
void* android_load_core(const std::string& path) {
    const int in = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return nullptr;
    struct stat st{};
    fstat(in, &st);
    const int mem = memfd_create("shadow-core", MFD_CLOEXEC);
    off_t off = 0;
    bool ok = mem >= 0 && ftruncate(mem, st.st_size) == 0;
    while (ok && off < st.st_size) {
        const ssize_t n = sendfile(mem, in, &off, size_t(st.st_size - off));
        if (n <= 0) ok = false;
    }
    close(in);
    if (!ok) { if (mem >= 0) close(mem); return nullptr; }
    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
    ext.library_fd = mem;
    void* lib = android_dlopen_ext(path.c_str(), RTLD_NOW | RTLD_LOCAL, &ext);
    close(mem);   // (the mapping keeps the memory)
    return lib;
}
#endif

Core load_core(const std::string& path, const std::string& prefix = "") {
    Core c;
    c.path = path;
    c.prefix = prefix;
#if defined(__ANDROID__)
    c.lib = android_load_core(path);
#else
    c.lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
    if (!c.lib) die(std::string("cannot load lifted core: ") + dlerror());
#ifdef _WIN32
    // Some Windows core builds export an absent optional function at an address outside their own image (the PE
    // form of an unresolved weak symbol); a call to it jumps into nothing. Refuse such a DLL by name.
    {
        const auto* b = static_cast<const unsigned char*>(c.lib);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(b + reinterpret_cast<const IMAGE_DOS_HEADER*>(b)->e_lfanew);
        const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        const DWORD image = nt->OptionalHeader.SizeOfImage;
        if (dir.VirtualAddress && dir.Size) {
            const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(b + dir.VirtualAddress);
            const auto* fn = reinterpret_cast<const DWORD*>(b + ex->AddressOfFunctions);
            const auto* names = reinterpret_cast<const DWORD*>(b + ex->AddressOfNames);
            const auto* ords = reinterpret_cast<const WORD*>(b + ex->AddressOfNameOrdinals);
            for (DWORD i = 0; i < ex->NumberOfNames; ++i)
                if (fn[ords[i]] >= image)
                    die(std::string("this core DLL exports ") + reinterpret_cast<const char*>(b + names[i]) +
                        " outside its own image, so the game would crash when it calls it; use a core built with that "
                        "function present (for the Nimbus 2.4 Windows cores: the released relinks): " + path);
        }
    }
#endif
    // Kit 07 cores export nimbus_get_module; the Nimbus 2.4 GameCube cores export the same descriptor
    // (layout 3) as staticrecomp_get_module.
    using GetModule = const NimbusModule* (*)();
    auto get = reinterpret_cast<GetModule>(dlsym(c.lib, (prefix + "nimbus_get_module").c_str()));
    if (!get) get = reinterpret_cast<GetModule>(dlsym(c.lib, (prefix + "staticrecomp_get_module").c_str()));
    if (!get) die("lifted core exports no module descriptor (nimbus_get_module / staticrecomp_get_module): " + path);
    c.module = get();
    if (c.module)
        std::fprintf(stderr, "shadow-gc: core %s: module %.8s, versions %u/%u, state %u bytes\n", path.c_str(),
                     c.module->game, c.module->module_version, c.module->state_version, c.module->state_bytes);
    if (!c.module || c.module->module_version != 3 || c.module->state_version != 4 ||
        c.module->state_bytes != u32(offsetof(NimbusCPU, ram_write_counter)) || !c.module->execute || !c.module->restore)
        die("lifted core module descriptor does not match the pinned Kit 07 ABI (version 3/4, this state size): " + path);
    return c;
}

// ------------------------------------------------------------- fastmem
// Nimbus 2.4 GameCube cores ("inc-opt7" and later) address guest memory as
// one load or store at sagas_fastmem_base + guest address. Guest RAM is mapped
// there (physical, cached and uncached views) together with the 32 MiB VMEM
// window; everything else in the 4 GiB window is left unmapped, so an access to
// a device register or the gather pipe faults. The SIGSEGV handler below
// decodes the faulting instruction (the handful of forms those cores emit:
// movbe 16/32/64 load and store, movzx 8/16 load, byte store, and the plain
// mov(+bswap) forms of the x86-64-v2 base cores), completes it through the
// core's own slow path, and continues after it. A fault it does not recognise
// falls back to the core's exception table (self-relative int32 pairs), and
// anything else crashes as before. Adapted from the Nimbus 2.4 host's fastmem
// (same owner); Linux and Windows x86-64, other platforms stop loudly. On Windows the window is
// placeholder reservations with section views and the faults arrive in a vectored exception handler.
namespace fm {
uintptr_t base = 0;
NimbusCPU* cpu = nullptr;
std::vector<std::pair<uintptr_t, uintptr_t>> fixups;   // faulting instruction -> resume address
struct Range { uintptr_t lo, hi; };
Range text[16];
int ntext = 0;
uintptr_t core_base = 0;   // where the core is loaded: crash reports give code addresses relative to it
u64 (*rd64)(NimbusCPU*, u32) = nullptr;
u32 (*rd32)(NimbusCPU*, u32) = nullptr;
u16 (*rd16)(NimbusCPU*, u32) = nullptr;
u8 (*rd8)(NimbusCPU*, u32) = nullptr;
void (*wr64)(NimbusCPU*, u32, u64) = nullptr;
void (*wr32)(NimbusCPU*, u32, u32) = nullptr;
void (*wr16)(NimbusCPU*, u32, u16) = nullptr;
void (*wr8)(NimbusCPU*, u32, u8) = nullptr;
u8* gp_buf = nullptr;
u32* gp_n = nullptr;
int* gp_direct = nullptr;
u32 gp_cap = 0;
volatile unsigned long long faults = 0, emulated = 0;

#ifndef _WIN32
int text_cb(struct dl_phdr_info* info, size_t, void* data) {
    if (info->dlpi_addr != reinterpret_cast<uintptr_t>(data)) return 0;
    for (int i = 0; i < info->dlpi_phnum && ntext < 16; ++i) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_LOAD && (ph->p_flags & PF_X)) {
            text[ntext].lo = info->dlpi_addr + ph->p_vaddr;
            text[ntext].hi = text[ntext].lo + ph->p_memsz;
            ++ntext;
        }
    }
    return 1;
}
#endif
bool in_core_text(uintptr_t pc) {
    for (int i = 0; i < ntext; ++i)
        if (pc - text[i].lo < text[i].hi - text[i].lo) return true;
    return false;
}

#if defined(__aarch64__) && defined(__linux__)
// arm64 cores resume every faulting guest access at the address their exception table gives; nothing is decoded here.
using Ctx = ucontext_t;
using greg_t = unsigned long long;
greg_t& rip(Ctx* uc) { return reinterpret_cast<greg_t&>(uc->uc_mcontext.pc); }
// A guest access the exception table does not list (BOLT moves code away from its entries; a core's hot loops can
// have none): one plain A64 load or store of 1 to 8 bytes, completed through the core's slow path and stepped over.
// A load leaves the bytes in memory order, as a load from guest RAM would (the core swaps after); a store's register
// holds them in memory order too. Writeback and pair forms are not core fastmem accesses: false.
bool emulate(Ctx* uc, uintptr_t at) {
    const u32 insn = *reinterpret_cast<const u32*>(uintptr_t(rip(uc)));
    if (((insn >> 27) & 7) != 7 || ((insn >> 26) & 1)) return false; // load/store, general registers
    const u32 form = (insn >> 24) & 3, mid = (insn >> 10) & 3, bit21 = (insn >> 21) & 1;
    const bool uimm = form == 1, regoff = form == 0 && bit21 && mid == 2, unscaled = form == 0 && !bit21 && mid == 0;
    if (!uimm && !regoff && !unscaled) return false;
    const unsigned size = insn >> 30, opc = (insn >> 22) & 3, rt = insn & 31, n = 1u << size, bits = 8 * n;
    if ((opc == 2 && size == 3) || (opc == 3 && size >= 2)) return false; // prefetch, unallocated
    const u32 addr = u32(at - base);
    auto& x = uc->uc_mcontext.regs;
    auto swap = [n](u64 v) -> u64 {
        return n == 8 ? __builtin_bswap64(v) : n == 4 ? u64(__builtin_bswap32(u32(v))) : n == 2 ? u64(__builtin_bswap16(u16(v))) : u64(u8(v));
    };
    if (opc == 0) { // store: the guest value is the register's bytes in memory order
        const u64 v = swap(rt == 31 ? 0 : u64(x[rt]));
        if ((addr & 0x0FFFF000u) == 0x0C008000u && gp_direct && *gp_direct && gp_n && *gp_n + n <= gp_cap) {
            for (unsigned i = 0; i < n; ++i) gp_buf[*gp_n + i] = u8(v >> (8 * (n - 1 - i))); // gather pipe
            *gp_n += n;
        } else if (n == 1) wr8(cpu, addr, u8(v));
        else if (n == 2) wr16(cpu, addr, u16(v));
        else if (n == 4) wr32(cpu, addr, u32(v));
        else wr64(cpu, addr, v);
    } else {
        const u64 g = n == 8 ? rd64(cpu, addr) : n == 4 ? u64(rd32(cpu, addr)) : n == 2 ? u64(rd16(cpu, addr)) : u64(rd8(cpu, addr));
        u64 r = swap(g);
        if (opc == 2) r = u64(int64_t(r << (64 - bits)) >> (64 - bits));                 // LDRS to 64 bits
        else if (opc == 3) r = u64(u32(int32_t(u32(r) << (32 - bits)) >> (32 - bits)));  // LDRS to 32 bits
        if (rt != 31) x[rt] = r;
    }
    rip(uc) += 4;
    ++emulated;
    return true;
}
bool guest_fault(Ctx* uc, uintptr_t at) {
    if (at - base >= (1ull << 32)) return false;
    const uintptr_t pc = uintptr_t(rip(uc));
    auto it = std::lower_bound(fixups.begin(), fixups.end(), std::make_pair(pc, uintptr_t(0)));
    if (it != fixups.end() && it->first == pc) {
        rip(uc) = greg_t(it->second);
        ++faults;
        return true;
    }
    if (rd32 && in_core_text(pc) && emulate(uc, at)) { ++faults; return true; }
    return false;
}
// One line in the log before a crash the fault handler does not resume: what was touched and by which code
// (async-signal-safe: no allocation, one write).
void report_fault(uintptr_t at, uintptr_t pc) {
    char b[200];
    size_t n = 0;
    auto put = [&](const char* t) { while (*t && n < sizeof b - 1) b[n++] = *t++; };
    auto hex = [&](uintptr_t v) {
        char t[19] = "0x";
        int d = 1;
        for (uintptr_t w = v; w >>= 4;) ++d;
        for (int i = d; i-- > 0; v >>= 4) t[2 + i] = "0123456789abcdef"[v & 15];
        t[2 + d] = 0;
        put(t);
    };
    put("crash: memory fault at "); hex(at);
    if (at - base < (1ull << 32)) { put(" (guest address "); hex(at - base); put(", an access neither the core's exception table nor the decoder knows)"); }
    put(" by code at "); hex(pc);
    if (in_core_text(pc) && core_base) { put(" (core + "); hex(pc - core_base); put(")"); }
    b[n++] = '\n';
    (void)!write(2, b, n);
}
void on_segv(int sig, siginfo_t* si, void* ucv) {
    if (guest_fault(static_cast<ucontext_t*>(ucv), uintptr_t(si->si_addr))) return;
    report_fault(uintptr_t(si->si_addr), uintptr_t(rip(static_cast<ucontext_t*>(ucv))));
    signal(sig, SIG_DFL); // not a guest access: crash as before
}
#endif
#if defined(__x86_64__) && (defined(__linux__) || defined(_WIN32))
#ifdef _WIN32
using Ctx = CONTEXT; // the faulting thread's registers, from the vectored exception handler
using greg_t = DWORD64;
greg_t& reg(Ctx* c, int n) {
    static DWORD64 CONTEXT::* const r[16] = {&CONTEXT::Rax, &CONTEXT::Rcx, &CONTEXT::Rdx, &CONTEXT::Rbx,
                                             &CONTEXT::Rsp, &CONTEXT::Rbp, &CONTEXT::Rsi, &CONTEXT::Rdi,
                                             &CONTEXT::R8,  &CONTEXT::R9,  &CONTEXT::R10, &CONTEXT::R11,
                                             &CONTEXT::R12, &CONTEXT::R13, &CONTEXT::R14, &CONTEXT::R15};
    return c->*r[n];
}
greg_t& rip(Ctx* c) { return c->Rip; }
#else
using Ctx = ucontext_t; // the faulting thread's registers, from the SIGSEGV handler
const int kGreg[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                       REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
greg_t& reg(Ctx* uc, int n) { return uc->uc_mcontext.gregs[kGreg[n]]; }
greg_t& rip(Ctx* uc) { return uc->uc_mcontext.gregs[REG_RIP]; }
#endif

// Completes one faulting guest access. Returns false for anything that is not one.
bool emulate(Ctx* uc) {
    const u8* p = reinterpret_cast<const u8*>(rip(uc));
    const uintptr_t pc0 = uintptr_t(p);
    bool opsz16 = false;
    int rex = 0;
    if (*p == 0x66) { opsz16 = true; ++p; }
    if ((*p & 0xF0) == 0x40) rex = *p++;
    int kind; // 1 movbe load, 2 movbe store, 3 movzbl, 4 movzwl, 5 movb store, 6 mov load + bswap, 7 mov store
    if (p[0] == 0x0F && p[1] == 0x38 && p[2] == 0xF0) { kind = 1; p += 3; }
    else if (p[0] == 0x0F && p[1] == 0x38 && p[2] == 0xF1) { kind = 2; p += 3; }
    else if (p[0] == 0x0F && p[1] == 0xB6) { kind = 3; p += 2; }
    else if (p[0] == 0x0F && p[1] == 0xB7) { kind = 4; p += 2; }
    else if (p[0] == 0x88) { kind = 5; p += 1; }
    else if (p[0] == 0x8B && !opsz16 && in_core_text(pc0)) { kind = 6; p += 1; }
    else if (p[0] == 0x89 && in_core_text(pc0)) { kind = 7; p += 1; }
    else return false;
    const u8 modrm = *p++;
    const int mod = modrm >> 6, r = ((modrm >> 3) & 7) | (rex & 4 ? 8 : 0);
    const int rm = modrm & 7;
    if (mod == 3) return false;
    u64 ea;
    if (rm == 4) { // SIB
        const u8 sib = *p++;
        const int scale = 1 << (sib >> 6), idx = ((sib >> 3) & 7) | (rex & 2 ? 8 : 0), b = (sib & 7) | (rex & 1 ? 8 : 0);
        ea = idx == 4 ? 0 : u64(reg(uc, idx)) * u64(scale);
        if ((sib & 7) == 5 && mod == 0) { ea += u64(s64(*reinterpret_cast<const int32_t*>(p))); p += 4; }
        else ea += u64(reg(uc, b));
    } else {
        if (rm == 5 && mod == 0) return false; // rip-relative: never a guest access
        ea = u64(reg(uc, rm | (rex & 1 ? 8 : 0)));
    }
    if (mod == 1) { ea += u64(s64(*reinterpret_cast<const int8_t*>(p))); p += 1; }
    else if (mod == 2) { ea += u64(s64(*reinterpret_cast<const int32_t*>(p))); p += 4; }
    if (ea - base >= (1ull << 32)) return false;
    const u32 addr = u32(ea - base);
    const bool w64 = (rex & 8) != 0;
    greg_t& dst = reg(uc, r);
    switch (kind) {
    case 1: // movbe load: the register gets the guest (big-endian) value
        if (w64) dst = greg_t(rd64(cpu, addr));
        else if (opsz16) dst = (dst & ~greg_t(0xFFFF)) | greg_t(rd16(cpu, addr));
        else dst = greg_t(u64(rd32(cpu, addr)));
        break;
    case 6: { // base-core load: "mov mem, r" then "bswap r", nothing in between
        const u8 want_rex = u8(0x40 | (w64 ? 8 : 0) | (r >= 8 ? 1 : 0));
        if (want_rex != 0x40) { if (*p != want_rex) return false; ++p; }
        if (p[0] != 0x0F || p[1] != u8(0xC8 + (r & 7))) return false;
        p += 2;
        dst = w64 ? greg_t(rd64(cpu, addr)) : greg_t(u64(rd32(cpu, addr)));
        break;
    }
    case 3: dst = greg_t(u64(rd8(cpu, addr))); break;
    case 4: dst = greg_t(u64(__builtin_bswap16(rd16(cpu, addr)))); break; // raw bytes; the core swaps after
    default: { // stores
        u64 v = u64(dst);
        if (kind == 5 && !rex && r >= 4) v = u64(reg(uc, r - 4)) >> 8; // ah..bh
        const unsigned n = kind == 5 ? 1 : w64 ? 8 : opsz16 ? 2 : 4;
        if (kind == 7) // the register holds the big-endian bytes
            v = n == 8 ? __builtin_bswap64(v) : n == 4 ? u64(__builtin_bswap32(u32(v))) : u64(__builtin_bswap16(u16(v)));
        if ((addr & 0x0FFFF000u) == 0x0C008000u && gp_direct && *gp_direct && gp_n && *gp_n + n <= gp_cap) {
            for (unsigned i = 0; i < n; ++i) gp_buf[*gp_n + i] = u8(v >> (8 * (n - 1 - i))); // gather pipe
            *gp_n += n;
        } else if (n == 1) wr8(cpu, addr, u8(v));
        else if (n == 2) wr16(cpu, addr, u16(v));
        else if (n == 4) wr32(cpu, addr, u32(v));
        else wr64(cpu, addr, v);
    }
    }
    rip(uc) = greg_t(uintptr_t(p));
    ++emulated;
    return true;
}

// A fault at a guest address: the access completed, or execution resumed where the core's exception table says.
// False: not a guest access.
bool guest_fault(Ctx* uc, uintptr_t at) {
    if (at - base >= (1ull << 32)) return false;
    if (rd32 && emulate(uc)) { ++faults; return true; }
    const uintptr_t pc = uintptr_t(rip(uc));
    auto it = std::lower_bound(fixups.begin(), fixups.end(), std::make_pair(pc, uintptr_t(0)));
    if (it == fixups.end() || it->first != pc) return false;
    rip(uc) = greg_t(it->second);
    ++faults;
    return true;
}
#ifdef _WIN32
LONG CALLBACK on_fault(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t at = uintptr_t(r->ExceptionInformation[1]);
    if (guest_fault(e->ContextRecord, at)) return EXCEPTION_CONTINUE_EXECUTION;
    // Not resumed: one line in the log before the crash (read 0, write 1, execute 8; code relative to the core).
    const CONTEXT* c = e->ContextRecord;
    const uintptr_t pc = uintptr_t(c->Rip), ret = c->Rsp ? *reinterpret_cast<const uintptr_t*>(c->Rsp) : 0;
    auto rel = [](uintptr_t a) { return core_base && in_core_text(a) ? a - core_base : 0; };
    std::fprintf(stderr, "crash: access violation (op %llu) at %p%s by code at %p (core + 0x%llx), [rsp] %p (core + 0x%llx)\n",
                 (unsigned long long)r->ExceptionInformation[0], reinterpret_cast<void*>(at),
                 at - base < (1ull << 32) ? " (guest window)" : "", reinterpret_cast<void*>(pc), (unsigned long long)rel(pc),
                 reinterpret_cast<void*>(ret), (unsigned long long)rel(ret));
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
void on_segv(int sig, siginfo_t* si, void* ucv) {
    if (guest_fault(static_cast<ucontext_t*>(ucv), uintptr_t(si->si_addr))) return;
    signal(sig, SIG_DFL); // not a guest access: crash as before
}
#endif
#endif

template <typename T> T slow(void* lib, const char* name) {
    void* s = dlsym(lib, (std::string("nimbus_ppc_") + name).c_str());
    if (!s) s = dlsym(lib, name);
    return reinterpret_cast<T>(s);
}
#ifndef _WIN32
bool map_at(int fd, uintptr_t at, size_t size) {
    return mmap(reinterpret_cast<void*>(at), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) ==
           reinterpret_cast<void*>(at);
}
#else
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
// The core's executable sections, from its PE headers (a module handle is the address it was loaded at).
void pe_text(void* lib) {
    const auto* at = static_cast<const u8*>(lib);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(at + reinterpret_cast<const IMAGE_DOS_HEADER*>(at)->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections && ntext < 16; ++i)
        if (s[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            text[ntext].lo = uintptr_t(at) + s[i].VirtualAddress;
            text[ntext].hi = text[ntext].lo + s[i].Misc.VirtualSize;
            ++ntext;
        }
}
// The 4 GiB window is one placeholder reservation split at the region edges. Guest RAM (three views) and VMEM are
// views of two page-file sections put into their pieces, and the core's fixed RAM window is one more view of the RAM
// section. The other pieces stay reserved and inaccessible, so a device access faults into on_fault.
// (VirtualAlloc2 and MapViewOfFile3: Windows 10 1803 and later.)
void* map_windows(uintptr_t fixed_ram, u32 ram_size, std::string& error) {
    using Alloc2 = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
    using View3 = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
    HMODULE k = GetModuleHandleW(L"KernelBase.dll");
    auto alloc2 = reinterpret_cast<Alloc2>(reinterpret_cast<void*>(GetProcAddress(k, "VirtualAlloc2")));
    auto view3 = reinterpret_cast<View3>(reinterpret_cast<void*>(GetProcAddress(k, "MapViewOfFile3")));
    if (!alloc2 || !view3) { error = "fastmem: this Windows has no placeholder mappings (Windows 10 1803 or later)"; return nullptr; }
    HANDLE self = GetCurrentProcess();
    if (alloc2(self, reinterpret_cast<void*>(base), size_t(1) << 32, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
               nullptr, 0) != reinterpret_cast<void*>(base)) {
        error = "fastmem: cannot reserve the 4 GiB guest window"; return nullptr;
    }
    const u64 cut[] = {ram_size, kVmemBase, u64(kVmemBase) + kVmemSize, 0x80000000ull + ram_size, 0xC0000000ull,
                       0xC0000000ull + ram_size};
    u64 from = 0;
    for (u64 to : cut) {
        if (to <= from || !VirtualFree(reinterpret_cast<void*>(base + from), size_t(to - from), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            error = "fastmem: cannot split the guest window"; return nullptr;
        }
        from = to;
    }
    HANDLE ram = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, ram_size, nullptr);
    HANDLE vmem = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kVmemSize, nullptr);
    if (!ram || !vmem) { error = "fastmem: cannot create the guest memory sections"; return nullptr; }
    auto place = [&](HANDLE section, uintptr_t at, size_t size) {
        return view3(section, self, reinterpret_cast<void*>(at), 0, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) ==
               reinterpret_cast<void*>(at);
    };
    if (!place(ram, base, ram_size) || !place(ram, base + 0x80000000u, ram_size) || !place(ram, base + 0xC0000000u, ram_size) ||
        !place(vmem, base + kVmemBase, kVmemSize)) {
        error = "fastmem: cannot map guest memory"; return nullptr;
    }
    if (alloc2(self, reinterpret_cast<void*>(fixed_ram), ram_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0) !=
            reinterpret_cast<void*>(fixed_ram) ||
        !place(ram, fixed_ram, ram_size)) {
        error = "fastmem: cannot map the core's fixed RAM window"; return nullptr;
    }
    return reinterpret_cast<void*>(fixed_ram);
}
#endif

// Sets up fastmem for a core that exports sagas_fastmem_base. Guest RAM ends up
// shared between the fastmem views and the core's fixed RAM window (returned).
u8* setup(void* lib, NimbusCPU* c, uintptr_t fixed_ram, u32 ram_size, std::string& error) {
#if !((defined(__x86_64__) || defined(__aarch64__)) && (defined(__linux__) || defined(_WIN32)))
    (void)lib; (void)c; (void)fixed_ram; (void)ram_size;
    error = "this core needs fastmem, which this host implements on Linux x86-64 only so far";
    return nullptr;
#else
    base = uintptr_t(*reinterpret_cast<const u64*>(dlsym(lib, "sagas_fastmem_base")));
    cpu = c;
    using ExtFn = const int* (*)(const int**);
    auto ext = reinterpret_cast<ExtFn>(dlsym(lib, "sagas_fastmem_extable"));
    if (!ext) { error = "fastmem core without an exception table (sagas_fastmem_extable)"; return nullptr; }
#ifdef _WIN32
    core_base = reinterpret_cast<uintptr_t>(lib);
    pe_text(lib);
#else
#if defined(__ANDROID__)   // (bionic has no dlinfo: the module that holds one of the core's symbols)
    Dl_info di{};
    if (dladdr(dlsym(lib, "sagas_fastmem_base"), &di) && di.dli_fbase) {
        core_base = reinterpret_cast<uintptr_t>(di.dli_fbase);
        dl_iterate_phdr(text_cb, di.dli_fbase);
    }
#else
    struct link_map* lm = nullptr;
    if (dlinfo(lib, RTLD_DI_LINKMAP, &lm) == 0 && lm) dl_iterate_phdr(text_cb, reinterpret_cast<void*>(lm->l_addr));
#endif
#endif
    rd64 = slow<decltype(rd64)>(lib, "mem_read64_slow"); rd32 = slow<decltype(rd32)>(lib, "mem_read32_slow");
    rd16 = slow<decltype(rd16)>(lib, "mem_read16_slow"); rd8 = slow<decltype(rd8)>(lib, "mem_read8_slow");
    wr64 = slow<decltype(wr64)>(lib, "mem_write64_slow"); wr32 = slow<decltype(wr32)>(lib, "mem_write32_slow");
    wr16 = slow<decltype(wr16)>(lib, "mem_write16_slow"); wr8 = slow<decltype(wr8)>(lib, "mem_write8_slow");
    if (!(rd64 && rd32 && rd16 && rd8 && wr64 && wr32 && wr16 && wr8)) rd32 = nullptr; // exception table only
#ifdef _WIN32
    void* want = map_windows(fixed_ram, ram_size, error);
    if (!want) return nullptr;
#else
    if (mmap(reinterpret_cast<void*>(base), 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
             -1, 0) != reinterpret_cast<void*>(base)) {
        error = "fastmem: cannot reserve the 4 GiB guest window"; return nullptr;
    }
    const int rfd = memfd_create("shadow-ram", MFD_CLOEXEC), vfd = memfd_create("shadow-vmem", MFD_CLOEXEC);
    if (rfd < 0 || vfd < 0 || ftruncate(rfd, ram_size) || ftruncate(vfd, kVmemSize)) { error = "fastmem: memfd"; return nullptr; }
    if (!map_at(rfd, base, ram_size) || !map_at(rfd, base + 0x80000000u, ram_size) ||
        !map_at(rfd, base + 0xC0000000u, ram_size) || !map_at(vfd, base + kVmemBase, kVmemSize)) {
        error = "fastmem: cannot map guest memory"; return nullptr;
    }
    void* want = reinterpret_cast<void*>(fixed_ram);
    if (mmap(want, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, rfd, 0) != want) {
        error = "fastmem: cannot map the core's fixed RAM window"; return nullptr;
    }
#endif
    const int* end = nullptr;
    const int* e = ext(&end);
    const size_t n = size_t(end - e) / 2;
    fixups.reserve(n);
    for (size_t i = 0; i < n; ++i)
        fixups.emplace_back(uintptr_t(&e[2 * i]) + intptr_t(e[2 * i]), uintptr_t(&e[2 * i + 1]) + intptr_t(e[2 * i + 1]));
    std::sort(fixups.begin(), fixups.end());
#ifdef _WIN32
    if (!AddVectoredExceptionHandler(1, on_fault)) { error = "fastmem: cannot install the fault handler"; return nullptr; }
#else
#if defined(__ANDROID__)
    // Android delivers the fault on the thread's alternate stack, which is small, and the slow path a fault resumes into
    // can be deep: give the CPU thread a large one.
    { static u8 fault_stack[1 << 20]; stack_t ss{}; ss.ss_sp = fault_stack; ss.ss_size = sizeof fault_stack; sigaltstack(&ss, nullptr); }
#endif
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
#if defined(__ANDROID__)
    sa.sa_flags |= SA_ONSTACK;
#endif
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, nullptr)) { error = "fastmem: sigaction"; return nullptr; }
#endif
    std::fprintf(stderr, "shadow-gc: fastmem: guest memory at %p, %zu guarded accesses%s\n", reinterpret_cast<void*>(base), n,
                 rd32 ? ", decode-and-emulate on" : "");
    return static_cast<u8*>(want);
#endif
}
} // namespace fm

// Settings every core needs, whatever module it holds.
void wire_core_common(Machine& m, Core& c) {
    if (int* fp_fast = reinterpret_cast<int*>(csym(c, "sagas_fp_fast"))) *fp_fast = 1;
    if (auto set_fp = reinterpret_cast<void (*)(int)>(csym(c, "nimbus_ppc_set_fp_status_exact"))) set_fp(0);
    using ScHleFn = int (*)(NimbusCPU*, u32);
    if (ScHleFn* slot = reinterpret_cast<ScHleFn*>(csym(c, "sagas_sc_hle")))
        *slot = reinterpret_cast<ScHleFn>(&sc_hle_handler);
    const u64* base = sym<const u64*>(c.lib, (c.prefix + "sagas_fixed_ram_base").c_str());
    if (uintptr_t(*base) != uintptr_t(m.ram))
        die("lifted cores disagree on the fixed guest-RAM window: " + c.path);
}

void wire_core_gx(Machine& m, Core& c) {
    // A REL with no gather-pipe stores is lifted without the Direct GX
    // hooks and has none of their symbols; it never owns the gather state.
    // Its gp_direct stays 0, so a stray gather-pipe store would reach the
    // host's raw-FIFO loud stop rather than an unused buffer.
    if (c.is_rel && !csym(c, "nimbus_gx_stream")) {
        c.has_gx = false;
        if (int* d = reinterpret_cast<int*>(csym(c, "sagas_gp_direct"))) *d = 0;
        return;
    }
    c.has_gx = true;
    auto cs = reinterpret_cast<tnrp::NimbusGxStream**>(csym(c, "nimbus_gx_stream"));
    auto ct = reinterpret_cast<const tnrp::NimbusGxApi**>(csym(c, "nimbus_gx_table"));
    auto lift_slot = reinterpret_cast<void (**)(int)>(csym(c, "nimbus_gx_lift"));
    int* gp_direct = reinterpret_cast<int*>(csym(c, "sagas_gp_direct"));
    const unsigned* cap = reinterpret_cast<const unsigned*>(csym(c, "sagas_gp_cap"));
    c.gp_buf = reinterpret_cast<u8*>(csym(c, "sagas_gp_buf"));
    c.gp_n = reinterpret_cast<u32*>(csym(c, "sagas_gp_n"));
    c.tail_n = reinterpret_cast<unsigned*>(csym(c, "nimbus_gx_tail_n"));
    c.draw_open = reinterpret_cast<unsigned*>(csym(c, "nimbus_gx_draw_open"));
    c.draw_raw = reinterpret_cast<unsigned*>(csym(c, "nimbus_gx_draw_raw"));
    c.last_slot = reinterpret_cast<unsigned*>(csym(c, "nimbus_gx_last_slot"));
    c.tail_thread = reinterpret_cast<uint32_t*>(csym(c, "nimbus_gx_tail_thread"));
    c.scopes = reinterpret_cast<NgxSlot*>(csym(c, "nimbus_gx_scopes"));
    c.spill = reinterpret_cast<void (*)()>(csym(c, "nimbus_gx_spill"));
    if (!cs || !ct || !lift_slot || !gp_direct || !c.gp_buf || !c.gp_n || !c.tail_n || !c.draw_open || !c.draw_raw ||
        !c.last_slot || !c.tail_thread || !c.scopes)
        die("lifted core is missing Direct GX symbols (expected a gx_profile lift): " + c.path);
    if (cap && *cap != kGpBufBytes) die("lifted core has an unexpected gather buffer size: " + c.path);
    *cs = m.eop.gx_stream();
    *ct = m.eop.gx_api();
    if (auto cur = reinterpret_cast<const volatile u32**>(csym(c, "nimbus_gx_curthread")))
        *cur = reinterpret_cast<const volatile u32*>(m.ram + 0xE4);
    *lift_slot = &host_gx_lift;
    c.gp_direct = gp_direct;
    *gp_direct = m.gp_linked ? 1 : 0; // linked: the core's gather-pipe buffer -> typed records; else recording
}

// Make core `next` the owner of the gather state: its copy takes the
// current one's (pending bytes, open/raw draw, scope slots), and the
// host's lift callback reads that core's buffer from now on.
void use_core_gx(Machine& m, size_t next) {
    Core& to = m.cores[next];
    if (!to.has_gx) return; // the gather state stays with its current owner
    if (next != m.active_core) {
        const Core& from = m.cores[m.active_core];
        const u32 n = *from.gp_n;
        if (n > kGpBufBytes) m.loud_stop("gather buffer overrun at a module switch", n);
        std::memcpy(to.gp_buf, from.gp_buf, n);
        *to.gp_n = n;
        *to.tail_n = *from.tail_n;
        *to.draw_open = *from.draw_open;
        *to.draw_raw = *from.draw_raw;
        *to.last_slot = *from.last_slot;
        *to.tail_thread = *from.tail_thread;
        std::memcpy(to.scopes, from.scopes, sizeof(NgxSlot) * kNgxScopeSlots);
        m.active_core = next;
    }
    m.gp_buf = to.gp_buf;
    m.gp_n = to.gp_n;
    m.gx_draw_open = to.draw_open;
    m.gx_draw_raw = to.draw_raw;
}

// Which core runs guest code at pc: the main executable's text, or a REL
// module the SDK has linked (OS module list at 0x800030C8) whose id, base
// and BSS match a lifted REL core. Anything else is a loud stop.
size_t core_for_pc(Machine& m, u32 pc) {
    if (pc < 0x80000000u || (pc & 0x3FFFFFFFu) < 0x3000u) return 0; // vectors, real-mode aliases: main core
    for (const auto& r : m.disc.text_ranges())
        if (pc >= r.first && pc < r.second) return 0;
    u32 mod = rd32be(m.ram + 0x30C8);
    for (int guard = 0; mod >= 0x80000000u && mod < 0x81800000u && guard < 64; ++guard) {
        const uint8_t* h = m.ram + (mod & 0x01FFFFFFu);
        const u32 id = rd32be(h), count = rd32be(h + 0x0C), table = rd32be(h + 0x10);
        if (table >= 0x80000000u && table + 8 * count <= 0x81800000u) {
            const uint8_t* s = m.ram + (table & 0x01FFFFFFu);
            bool here = false;
            for (u32 i = 0; i < count; ++i) {
                const u32 off = rd32be(s + 8 * i), size = rd32be(s + 8 * i + 4);
                if (size && (off & 1) && pc >= (off & ~1u) && pc < (off & ~1u) + size) here = true;
            }
            // The core's BSS address must be one of the linked data sections.
            auto has_section_at = [&](u32 addr) {
                for (u32 i = 0; i < count; ++i)
                    if (rd32be(s + 8 * i + 4) && (rd32be(s + 8 * i) & ~1u) == addr) return true;
                return false;
            };
            if (here) {
                // A module the game links at more than one address (Harvest Moon's wlp1 moves with the heap) has one
                // lifted core per address: the one lifted for where it is linked now runs.
                const Core* other = nullptr;
                for (size_t k = 1; k < m.cores.size(); ++k) {
                    const Core& c = m.cores[k];
                    if (c.rel_id != id) continue;
                    if (c.rel_base == mod && (!c.rel_bss || has_section_at(c.rel_bss))) return k;
                    other = &c;
                }
                if (other) {
                    char buf[200];
                    std::snprintf(buf, sizeof buf, "REL module %u is linked at %08x, its core was lifted for %08x (bss %08x)",
                                  id, mod, other->rel_base, other->rel_bss);
                    m.loud_stop(buf, pc);
                }
                char buf[120];
                std::snprintf(buf, sizeof buf, "REL module %u (linked at %08x) has no lifted core", id, mod);
                m.loud_stop(buf, pc);
            }
        }
        mod = rd32be(h + 4); // next
    }
    return 0; // not a known module: the main core answers (and stops loudly if it has no code there)
}

} // namespace

// ------------------------------------------------- the 2.4 core bridge
// Nimbus 2.4 cores with matched C ("strands"): the host loop runs on the
// core's own fibers (sagas_bridge_run), so a matched C function that calls
// guest code runs in place. When the cycle budget runs out deep inside matched
// C, the core calls host_service instead of returning: it charges the cycles
// used so far, gives the core a new budget, flushes the typed GX records and
// takes due device events. It returns 0 when the loop itself is needed (an
// interrupt the guest can take, quit), and the core then returns as usual.
// Adapted from the Nimbus 2.4 GameCube host (same owner).
s64 g_slice_budget = 0;            // the budget the running slice was given (refreshed by host_service)
unsigned g_service_streak = 0;     // services since the loop last ran; bounded so the loop gets its turn
volatile int* g_irq_pending = nullptr; // the core's nimbus_irq_pending (stage EE cores), or null
std::function<void()> g_run_loop;

void publish_irq(Machine& m) {
    if (g_irq_pending) *g_irq_pending = ((m.pi_cause & m.pi_mask) != 0 || m.dec_pending) ? 1 : 0;
}

int host_service(NimbusCPU* c) {
    Machine& m = *g_machine;
    if (++g_service_streak > 64) return 0;
    const s64 used = g_slice_budget - c->downcount;
    if (used > 0) m.now += u64(used);
    m.cpu.timebase = m.tb_base + m.now / kTbRatio;
    gx_flush(m);
    if (m.now >= m.next_event_at()) fire_events(m);
    pe_poll(m);
    cp_update_irq(m);
    publish_irq(m);
    const u64 nxt = m.next_event_at();
    g_slice_budget = s64(std::max<u64>(1, std::min<u64>(nxt > m.now ? nxt - m.now : 1, kSliceCycles)));
    c->downcount = g_slice_budget;
    if (m.quit) return 0;
    if ((c->msr & kMsrEE) && ((m.pi_cause & m.pi_mask) || m.dec_pending)) return 0;
    return 1;
}

void strand_body() { g_run_loop(); }

int main(int argc, char** argv) {
    Options opt = parse_options(argc, argv);
    Machine m;
    make_ipl_font_block(m.ipl_font);
    m.opt = opt;
    m.di_trace_left = opt.trace_di;
    m.si_trace_left = opt.trace_si;
    m.dsp_trace_left = opt.trace_dsp;
    m.exi_trace_left = opt.trace_exi;
    g_machine = &m;

    std::string error;
    if (!m.disc.load(opt.disc, error)) die(error.c_str());
    std::fprintf(stderr, "shadow-gc: %s (%s) %s\n", m.disc.game_id().c_str(), m.disc.title().c_str(),
                 m.disc.is_disc() ? "disc image" : "bare DOL");
    if (m.disc.is_disc() && m.disc.game_id() != "GUPE8P")
        std::fprintf(stderr, "shadow-gc: warning: disc id is %s, this port runs GUPE8P (Shadow the Hedgehog)\n",
                     m.disc.game_id().c_str());

    m.cores.push_back(load_core(opt.core));
    m.core_lib = m.cores[0].lib;
    m.module = m.cores[0].module;
    for (const std::string& spec : opt.rel_cores) { // ID:BASE:BSS:PATH
        size_t p1 = spec.find(':'), p2 = spec.find(':', p1 + 1), p3 = spec.find(':', p2 + 1);
        if (p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos)
            die("--rel-core expects ID:BASE:BSS:PATH, got " + spec);
        Core c = load_core(spec.substr(p3 + 1));
        c.is_rel = true;
        c.rel_id = u32(std::strtoul(spec.substr(0, p1).c_str(), nullptr, 0));
        c.rel_base = u32(std::strtoul(spec.substr(p1 + 1, p2 - p1 - 1).c_str(), nullptr, 0));
        c.rel_bss = u32(std::strtoul(spec.substr(p2 + 1, p3 - p2 - 1).c_str(), nullptr, 0));
        std::fprintf(stderr, "shadow-gc: REL core %s: module %u at %08x (bss %08x), %u guest functions\n",
                     c.module->game, c.rel_id, c.rel_base, c.rel_bss, c.module->function_count);
        m.cores.push_back(c);
    }
    for (const std::string& spec : opt.rel_images) { // ID:BASE:BSS:PREFIX, inside the main core's file
        size_t p1 = spec.find(':'), p2 = spec.find(':', p1 + 1), p3 = spec.find(':', p2 + 1);
        if (p1 == std::string::npos || p2 == std::string::npos || p3 == std::string::npos || p3 + 1 >= spec.size())
            die("--rel-image expects ID:BASE:BSS:PREFIX, got " + spec);
        Core c = load_core(opt.core, spec.substr(p3 + 1));
        c.is_rel = true;
        c.rel_id = u32(std::strtoul(spec.substr(0, p1).c_str(), nullptr, 0));
        c.rel_base = u32(std::strtoul(spec.substr(p1 + 1, p2 - p1 - 1).c_str(), nullptr, 0));
        c.rel_bss = u32(std::strtoul(spec.substr(p2 + 1, p3 - p2 - 1).c_str(), nullptr, 0));
        std::fprintf(stderr, "shadow-gc: REL image %s (%s*): module %u at %08x (bss %08x), %u guest functions\n",
                     c.module->game, c.prefix.c_str(), c.rel_id, c.rel_base, c.rel_bss, c.module->function_count);
        m.cores.push_back(c);
    }
    std::fprintf(stderr, "shadow-gc: core %s entry %08x (%u guest functions)\n", m.module->game, m.module->entry,
                 m.module->function_count);
    m.execute = m.module->execute;
    m.take_exception = sym<decltype(m.take_exception)>(m.core_lib, "nimbus_ppc_take_exception");
    m.cpu_init = sym<decltype(m.cpu_init)>(m.core_lib, "nimbus_cpu_init");
    m.ppc_mfspr = sym<decltype(m.ppc_mfspr)>(m.core_lib, "nimbus_ppc_mfspr");
    m.ppc_mtspr = sym<decltype(m.ppc_mtspr)>(m.core_lib, "nimbus_ppc_mtspr");
    m.ppc_rfi = sym<decltype(m.ppc_rfi)>(m.core_lib, "nimbus_ppc_rfi");

    // The portable (no-fastmem) runtime addresses guest RAM through a
    // fixed host window. Reserve it and put the DOL there.
    const u64* fixed_base = sym<const u64*>(m.core_lib, "sagas_fixed_ram_base");
    if (!m.cpu_init(&m.cpu)) die("nimbus_cpu_init failed");
    if (m.cpu.ram_size != kRamSize) die("lifted core reports an unexpected guest RAM size");
    void* mapped = nullptr;
    if (dlsym(m.core_lib, "sagas_fastmem_base")) { // a Nimbus 2.4 core: guest memory through fastmem
        std::string fm_error;
        mapped = fm::setup(m.core_lib, &m.cpu, uintptr_t(*fixed_base), m.cpu.ram_size, fm_error);
        if (!mapped) die(fm_error);
        m.vmem = reinterpret_cast<u8*>(fm::base + kVmemBase);
    } else {
#ifdef _WIN32
        mapped = VirtualAlloc(reinterpret_cast<void*>(uintptr_t(*fixed_base)), m.cpu.ram_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (mapped != reinterpret_cast<void*>(uintptr_t(*fixed_base)))
#else
        mapped = mmap(reinterpret_cast<void*>(uintptr_t(*fixed_base)), m.cpu.ram_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (mapped == MAP_FAILED || mapped != reinterpret_cast<void*>(uintptr_t(*fixed_base)))
#endif
            die("cannot reserve the fixed guest-RAM window (another mapping is in the way)");
        m.vmem_owned.assign(kVmemSize, 0);
        m.vmem = m.vmem_owned.data();
    }
    if (auto** vp = reinterpret_cast<u8**>(dlsym(m.core_lib, "sagas_vmem"))) *vp = m.vmem;
    std::free(m.cpu.ram);
    m.cpu.ram = static_cast<u8*>(mapped);
    m.ram = m.cpu.ram;
    std::memset(m.ram, 0, kRamSize);
    hugeram(m.ram, kRamSize);

    // Every core: fast bodies on (they carry the Direct GX hooks), FP
    // status-result bookkeeping on the fast path, the in-place PPCSync
    // handler, and the same fixed guest-RAM window.
    for (Core& c : m.cores) wire_core_common(m, c);
    if (fm::base) { // the fastmem handler appends gather-pipe stores to the main core's buffer
        fm::gp_buf = static_cast<u8*>(dlsym(m.core_lib, "sagas_gp_buf"));
        fm::gp_n = static_cast<u32*>(dlsym(m.core_lib, "sagas_gp_n"));
        fm::gp_direct = static_cast<int*>(dlsym(m.core_lib, "sagas_gp_direct"));
        if (const unsigned* cap = static_cast<const unsigned*>(dlsym(m.core_lib, "sagas_gp_cap"))) fm::gp_cap = *cap;
    }
    // The core's code onto 2 MiB pages, hottest code (the dispatcher) first.
    if (void* hot = dlsym(m.core_lib, "sagas_dispatch")) hugetext(uintptr_t(hot));

    if (!m.disc.load_dol_into(m.ram, error)) die(error.c_str());
    if (!opt.idle.empty()) { // the game profile's idle loop, checked against the DOL's own code
        const size_t c = opt.idle.find(':');
        if (c == std::string::npos) die("--idle expects ADDR:SDA, got " + opt.idle);
        const u32 pc = u32(std::strtoul(opt.idle.substr(0, c).c_str(), nullptr, 0));
        const s32 sda = s32(std::strtol(opt.idle.substr(c + 1).c_str(), nullptr, 0));
        const uint8_t* q = m.ram_ptr(pc, 12);
        if (!q || sda < -32768 || sda > 32767) die("--idle: address outside RAM or offset out of range");
        const u32 w0 = rd32be(q), w1 = rd32be(q + 4), w2 = rd32be(q + 8);
        const u32 rd = (w0 >> 21) & 31;
        if (w0 != (0x80000000u | (rd << 21) | (13u << 16) | (u32(sda) & 0xFFFFu)) || // lwz rD,SDA(r13)
            w1 != (0x28000000u | (rd << 16)) ||                                        // cmplwi rD,0
            w2 != 0x4182FFF8u)                                                          // beq ADDR
            die("--idle: the code at that address is not the SDK idle loop (lwz rD,SDA(r13); cmplwi rD,0; beq)");
        m.idle_pc = pc;
        m.idle_sda = sda;
        std::fprintf(stderr, "shadow-gc: idle loop %08x (run queue r13%+d)\n", pc, sda);
    }
    if (!m.disc.write_boot_info(m.ram, kRamSize, u32(m.aram.size()), error)) die(error.c_str());

    // SRAM defaults (language, sound mode, ...): the IPL exposes these
    // over EXI; seed them from the hashi defaults. Layout in our sram[]
    // follows ipl_byte: bytes 0..3 are the RTC (written on the first IPL
    // command), 0x10.. the flash id, and the defaults block sits at +4.
    {
        uint8_t defaults[64];
        hashi_sram_defaults(defaults);
        // Layout in our sram[]: RTC(4) .. flash id at 0x10; SRAM config
        // area follows at 0x24 in the IPL map. Copy the defaults tail
        // (from offset 0x24 of the 64-byte block) is wrong in general;
        // instead keep the full 64 bytes at offset 4 and let the RTC
        // word at 0 be written on the first IPL command (ipl_byte).
        std::memcpy(m.sram + 4, defaults, 64);
    }

    // Memory card slot A.
    ensure_dir(opt.save_dir);
    static shadow::Lan lan;
    if (opt.lan_host || opt.lan_join) {
        if (opt.lan_host && opt.lan_join) die("--lan-host and --lan-join: choose one");
        if (!opt.load_state.empty()) die("LAN play starts the game from power-on; --load-state cannot be used with it");
        shadow::LanIdentity id;
        std::memcpy(id.game_id, m.disc.game_id().data(), std::min<size_t>(m.disc.game_id().size(), 6));
        { // the disc: its header and file table (an image that rewrites file offsets is a different disc)
            std::vector<uint8_t> head(0x440);
            if (m.disc.is_disc()) m.disc.read_at(0, head.data(), head.size());
            uint64_t h = shadow::lan_fingerprint(head.data(), head.size());
            for (const auto& f : m.disc.files()) {
                h = shadow::lan_fingerprint(f.name.data(), f.name.size(), h);
                const u32 v[3] = {f.offset, f.length, f.is_dir ? 1u : 0u};
                h = shadow::lan_fingerprint(v, sizeof v, h);
            }
            if (!m.disc.is_disc()) h = shadow::lan_file_fingerprint(opt.disc, h);
            id.disc = h;
        }
        // Cross-platform identity (Linux x86-64, Windows x64, Android arm64):
        // Compare logical core ABI/layout and host protocol/determinism version rather than OS-specific
        // executable/library bytes; the 60-field main-RAM hash check verifies determinism on every pair.
        {
            uint64_t ch = shadow::lan_fingerprint("shadow-core-abi-v1", 18);
            for (const Core& c : m.cores) {
                const u32 meta[4] = {
                    c.module ? c.module->module_version : 0u,
                    c.module ? c.module->state_version : 0u,
                    c.module ? c.module->state_bytes : 0u,
                    c.has_gx ? 1u : 0u,
                };
                if (c.module) ch = shadow::lan_fingerprint(c.module->game, sizeof(c.module->game), ch);
                ch = shadow::lan_fingerprint(meta, sizeof(meta), ch);
            }
            id.core = ch;
        }
        static constexpr const char kLanHostProto[] = "shadow-gc-lan-v1";
        id.host = shadow::lan_fingerprint(kLanHostProto, sizeof(kLanHostProto) - 1);
        {
            std::string o = opt.idle;
            for (const auto& s : opt.rel_images) o += "|" + s;
            for (const auto& s : opt.rel_cores) o += "|" + s.substr(0, s.find(':', s.find(':', s.find(':') + 1) + 1));
            id.options = shadow::lan_fingerprint(o.data(), o.size());
        }
        shadow::LanConfig cfg;
        cfg.host = opt.lan_host;
        cfg.join_addr = opt.lan_addr;
        cfg.port = uint16_t(opt.lan_port);
        cfg.delay = opt.lan_delay;
        cfg.name = opt.lan_name;
        if (cfg.name.empty()) cfg.name = shadow_host_name();
        const std::string own_card = opt.mc_a.empty() ? (opt.save_dir + "/" + m.disc.game_id() + "-A.raw") : opt.mc_a;
        std::vector<uint8_t> card;
        if (cfg.host) { // the host's own card, as it is now (none yet: both start with a new card)
            if (FILE* f = std::fopen(own_card.c_str(), "rb")) {
                std::fseek(f, 0, SEEK_END);
                card.resize(size_t(std::max(0L, std::ftell(f))));
                std::fseek(f, 0, SEEK_SET);
                if (std::fread(card.data(), 1, card.size(), f) != card.size()) card.clear();
                std::fclose(f);
            }
        }
        std::string why;
        if (!lan.start(cfg, id, card, why)) die(why.c_str());
        if (!cfg.host) { // the joiner plays on a session copy of the host's card; its own card is not touched
            opt.mc_a = opt.save_dir + "/lan-session-" + m.disc.game_id() + "-A.raw";
            std::remove(opt.mc_a.c_str());
            if (!card.empty()) {
                FILE* f = std::fopen(opt.mc_a.c_str(), "wb");
                if (!f || std::fwrite(card.data(), 1, card.size(), f) != card.size()) die("LAN: cannot write the session memory card " + opt.mc_a);
                std::fclose(f);
            }
            m.opt.mc_a = opt.mc_a;
        }
        m.lan = &lan;
        m.lan_on = true;
    }
    m.card_path = opt.mc_a.empty() ? (opt.save_dir + "/" + m.disc.game_id() + "-A.raw") : opt.mc_a;
    card_load(m, m.card_path);
    std::fprintf(stderr, "shadow-gc: memory card A: %s (%zu KiB)\n", m.card_path.c_str(), m.card.size() / 1024);

    // CPU hooks.
    m.cpu.external_read = ext_read;
    m.cpu.external_write = ext_write;
    m.cpu.external_read32 = [](NimbusCPU*, u32, u8) { return 0u; };
    m.cpu.external_write32 = [](NimbusCPU*, u32, u32, u8) {};
    m.cpu.external_pointer = [](NimbusCPU*, u32 addr, u32 size) -> void* {
        Machine& mm = *g_machine;
        if (mm.vmem && addr >= kVmemBase && u64(addr) + size <= u64(kVmemBase) + kVmemSize)
            return mm.vmem + (addr - kVmemBase);
        if (addr >= kLcBase && u64(addr) + size <= u64(kLcBase) + kLcSize) return mm.lc.data() + (addr - kLcBase);
        return nullptr;
    };
    m.cpu.instruction_fallback = instruction_fallback;
    m.cpu.host_call = host_call_hook;
    m.cpu.spr_read = spr_read_hook;
    m.cpu.spr_write = spr_write_hook;
    m.cpu.cache_control = cache_control_hook;
    m.cpu.pc = m.module->entry;
    // Boot registers the IPL leaves for the DOL entry (disc number in r3
    // is the convention the SDK _start expects; 0 = first disc).
    m.cpu.gpr[3] = 0;
    m.tb_base = u64(rtc_seconds_since_2000(0)) * (kCpuHz / kTbRatio); // OSTime counts from 2000-01-01
    m.cpu.timebase = m.tb_base;
    m.module->restore(&m.cpu);

    // Eye of Providence is the renderer. No fallback: a failure here is
    // fatal by design.
    ensure_dir(opt.eop_dir);
    if (!m.eop.open(opt.eop, m.ram, kRamSize, opt.eop_dir))
        die("Eye of Providence session failed to open (this port has no other renderer)");
    m.eop.set_input(live_input);
    m.eop.set_hotkey(state_hotkey, nullptr); // F5 save state, F7 load the newest

    // Direct GX: every lifted core gets the renderer's typed stream and the
    // open-draw lift callback. No FIFO byte path exists in this host.
    for (Core& c : m.cores) wire_core_gx(m, c);
    use_core_gx(m, 0);

    // Pads start centred, no buttons (renderer window input arrives
    // through live_input).
    for (auto& p : m.pads) p = PadState{};

    if (const char* fl = BENV("SHADOW_FRAME_LOG")) { // DEV timing: one line per game picture
        m.frame_log = std::fopen(fl, "w");
        if (!m.frame_log) die(std::string("cannot write SHADOW_FRAME_LOG ") + fl);
        std::setvbuf(m.frame_log, nullptr, _IOFBF, 1 << 20);
    }
    m.schedule(EV_VI, kViHalfLineCycles);
    Placement placement = plan_placement();
    apply_placement(placement);
    if (!opt.load_state.empty() && !load_state(m, opt.load_state))
        die("--load-state: the state could not be loaded (see above)");
    const auto wall_start = std::chrono::steady_clock::now();
    u64 last_pc = 0;
    int same_pc_slices = 0;
    std::vector<u32> watch_pcs;
    if (const char* w = BENV("SHADOW_WATCH_PC")) {
        std::string s = w;
        for (size_t i = 0; i <= s.size();) {
            const size_t j = s.find(',', i);
            watch_pcs.push_back(u32(std::strtoul(s.substr(i, j == std::string::npos ? j : j - i).c_str(), nullptr, 16)));
            if (j == std::string::npos) break;
            i = j + 1;
        }
    }

    auto run_loop = [&]() {
    while (!m.quit) {
        if (m.eop.closed()) {
            m.quit = true;
            m.stop_reason = "renderer window closed";
            break;
        }
        if (opt.max_seconds) {
            const auto wall = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - wall_start).count();
            if (u64(wall) >= opt.max_seconds) {
                m.quit = true;
                m.stop_reason = "wall-clock limit";
                break;
            }
        }
        // Save states, between two dispatches: F5 / F7 in the window, Save / Load in the F1 menu.
        if (SagasControlsHead* ctl = m.eop.controls()) {
            if (ctl->save_request) {
                ctl->save_request = 0;
                g_state_save = true;
            }
            if (ctl->load_request) {
                ctl->load_request = 0;
                g_state_load_path.assign(ctl->load_path, strnlen(ctl->load_path, sizeof ctl->load_path));
                g_state_load = true;
            }
        }
        if (m.lan_on && (g_state_save.load() || g_state_load.load())) {
            g_state_save = false;
            g_state_load = false;
            g_state_load_path.clear();
            std::fprintf(stderr, "shadow-gc: LAN: save states are off while playing on the LAN\n");
        }
        if (g_state_save.exchange(false)) save_state(m);
        if (g_state_load.exchange(false)) {
            load_state(m, g_state_load_path);
            g_state_load_path.clear();
            last_pc = 0;
            same_pc_slices = 0;
        }
        fire_events(m);
        if (m.quit) break;

        // External / decrementer interrupts are taken only at dispatch
        // boundaries, when the guest has them enabled.
        m.cpu.exception = 0;
        m.cpu.program_exception = 0;
        const bool ext_pending = (m.pi_cause & m.pi_mask) != 0;
        if (ext_pending && (m.cpu.msr & kMsrEE)) {
            if (m.opt.trace_exi > 0 && (m.pi_cause & Machine::PI_EXI))
                std::fprintf(stderr, "[pi] delivering cause=%05x mask=%05x pc=%08x\n", m.pi_cause, m.pi_mask, m.cpu.pc);
            static int irq_trace = -1;
            if (irq_trace < 0) irq_trace = BENV("SHADOW_TRACE_IRQ") ? 60 : 0;
            if (irq_trace > 0) {
                --irq_trace;
                std::fprintf(stderr, "[irq] t=%.4f pc=%08x cause=%05x mask=%05x msr=%08x\n",
                             double(m.now) / double(kCpuHz), m.cpu.pc, m.pi_cause, m.pi_mask, m.cpu.msr);
            }
            m.take_exception(&m.cpu, 0, 0x500, m.cpu.pc, 0);
        } else if (m.dec_pending && (m.cpu.msr & kMsrEE)) {
            m.dec_pending = false;
            m.take_exception(&m.cpu, 0, 0x900, m.cpu.pc, 0);
        }

        // Budget: up to the next scheduled event (so it is taken on time),
        // at most kSliceCycles. Spinning guest code returns to the host at
        // that grain, which keeps the timebase and the device clocks the
        // guest polls (AISCNT, VI beam) fine-grained.
        const u64 nxt_ev = m.next_event_at();
        const u64 to_ev = nxt_ev > m.now ? nxt_ev - m.now : 0;
        const s64 budget = s64(std::min<u64>(to_ev, kSliceCycles));
        m.cpu.downcount = budget;
        g_slice_budget = budget;
        g_service_streak = 0;
        publish_irq(m);
        const u64 before_pc = m.cpu.pc;
        for (u32 wp : watch_pcs)
            if (before_pc == wp && last_pc != wp)
                std::fprintf(stderr, "[watchpc] pc=%08x lr=%08x r3=%08x r4=%08x r5=%08x t=%.3f\n", u32(before_pc),
                             m.cpu.lr, m.cpu.gpr[3], m.cpu.gpr[4], m.cpu.gpr[5], double(m.now) / double(kCpuHz));
        const size_t ci = core_for_pc(m, m.cpu.pc);
        if (ci) m.scene_rel = m.cores[ci].rel_id;
        use_core_gx(m, ci);
        if (!m.cores[ci].module->execute(&m.cpu, m.cpu.pc)) {
            auto word_at = [&](u32 guest) -> u32 {
                const uint8_t* q = m.ram_ptr(guest, 4);
                return q ? rd32be(q) : 0xDEADBEEFu;
            };
            char buf[640];
            std::snprintf(buf, sizeof buf,
                          "no lifted function at pc=%08x (no interpreter fallback exists) lr=%08x srr0=%08x srr1=%08x msr=%08x r4=%08x r5=%08x ctxptr=%08x hand0=%08x hand1=%08x guard=%08x heapbase=%08x curheap=%08x",
                          u32(before_pc), m.cpu.lr, m.cpu.srr0, m.cpu.srr1, m.cpu.msr, m.cpu.gpr[4], m.cpu.gpr[5],
                          word_at(kRamBase + 0xC0u), word_at(kRamBase + 0x3000u), word_at(kRamBase + 0x3004u),
                          word_at(0x802A2CB0u), word_at(0x802A3090u), word_at(0x80036564u));
            m.dump_stack();
            if (const char* dump = BENV("SHADOW_DUMP_RAM")) { // diagnostics: guest RAM at the stop
                if (FILE* f = std::fopen(dump, "wb")) {
                    std::fwrite(m.ram, 1, kRamSize, f);
                    std::fclose(f);
                }
            }
            die(buf);
        }
        s64 consumed = g_slice_budget - m.cpu.downcount;
        if (consumed < 1) consumed = 1;
        m.now += std::max<u64>(u64(consumed), m.slice_extra); // device stalls are part of the slice
        m.slice_extra = 0;
        m.cpu.timebase = m.tb_base + m.now / kTbRatio;        // timebase runs at CPU/12
        gx_flush(m);  // the slice's typed records reach the renderer
        pe_poll(m);
        cp_update_irq(m); // a breakpoint the stream has now reached
        if (BENV("SHADOW_TRACE_SLICE"))
            std::fprintf(stderr, "[slice] t=%.4f pc=%08x lr=%08x r3=%08x r4=%08x r5=%08x r31=%08x\n",
                         double(m.now) / double(kCpuHz), m.cpu.pc, m.cpu.lr, m.cpu.gpr[3], m.cpu.gpr[4], m.cpu.gpr[5],
                         m.cpu.gpr[31]);

        // The SDK idle loop with interrupts on, nothing pending and an empty run
        // queue would only spin until the next event: go there now.
        if (m.idle_pc && m.cpu.pc == m.idle_pc && (m.cpu.msr & kMsrEE) && !(m.pi_cause & m.pi_mask) &&
            !m.dec_pending) {
            const uint8_t* q = m.ram_ptr(m.cpu.gpr[13] + u32(m.idle_sda), 4);
            const u64 nxt = m.next_event_at();
            if (q && !rd32be(q) && nxt != UINT64_MAX && nxt > m.now) {
                m.idle_skipped += nxt - m.now;
                m.now = nxt;
                m.cpu.timebase = m.tb_base + m.now / kTbRatio;
            }
        }
        if (m.cpu.pc == last_pc && (m.cpu.msr & kMsrEE)) {
            if (++same_pc_slices > 200) {
                // The guest is spinning (usually on an interrupt it has
                // enabled). Skip guest time to the next event instead of
                // burning wall time: this is the idle-loop skip every
                // native host does, and it only ever moves time forward
                // to an event the guest itself scheduled.
                const u64 nxt = m.next_event_at();
                if (nxt != UINT64_MAX && nxt > m.now && nxt - m.now < kVIFieldCycles * 2) {
                    m.idle_skipped += nxt - m.now;
                    m.now = nxt;
                    m.cpu.timebase = m.tb_base + m.now / kTbRatio;
                }
                same_pc_slices = 0;
            }
        } else {
            same_pc_slices = 0;
            last_pc = m.cpu.pc;
        }

        if (!opt.uncapped) {
            // Pace wall time to guest time; only --uncapped runs go flat out
            // (--frames and --seconds are stop conditions, not speed settings).
            // Paced against a moving origin: when the guest falls more than
            // 100 ms behind (startup, shader builds), the debt is dropped
            // instead of being run off at full speed.
            static auto pace_wall = wall_start;
            static u64 pace_now = 0;
            if (g_pace_reset) { // a loaded state moved guest time
                pace_wall = std::chrono::steady_clock::now();
                pace_now = m.now;
            }
            auto wall = std::chrono::steady_clock::now() - pace_wall;
            auto guest = std::chrono::milliseconds(u64((m.now - pace_now) * 1000 / kCpuHz));
            if (wall > guest + std::chrono::milliseconds(100)) {
                pace_wall = std::chrono::steady_clock::now();
                pace_now = m.now;
                wall = guest = {};
            }
            if (guest > wall + std::chrono::milliseconds(2)) {
                std::this_thread::sleep_for(guest - wall);
                m.slept += std::chrono::duration<double>(guest - wall).count();
            }
        }
        {
            // Once per wall second: the performance overlay's numbers.
            static auto last_t = wall_start;
            static u64 last_now = 0, last_fields = 0, last_flips = 0, last_skip = 0;
            static double last_slept = 0, last_gpu_wait = 0;
            if (g_pace_reset) { // a loaded state moved guest time and the counters
                last_now = m.now; last_fields = m.fields; last_flips = m.xfb_flips; last_skip = m.idle_skipped;
                g_pace_reset = false;
            }
            const auto t = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(t - last_t).count();
            if (dt >= 1.0) {
                apply_placement(placement); // renderer workers that appeared since
                const double emu = double(m.now - last_now) / double(kCpuHz);
                SagasHostStats st{};
                st.emu_seconds = double(m.now) / double(kCpuHz);
                st.speed = emu / dt;
                st.gpu_wait = std::clamp((m.gpu_wait_s - last_gpu_wait) / dt, 0.0, 1.0);
                st.cpu_busy = std::clamp(1.0 - (m.slept - last_slept) / dt - st.gpu_wait, 0.0, 1.0);
                st.idle_skip = m.now > last_now ? double(m.idle_skipped - last_skip) / double(m.now - last_now) : 0.0;
                st.field = m.fields;
                m.eop.metrics(double(m.xfb_flips - last_flips) / dt, double(m.fields - last_fields) / dt, st.speed);
                m.eop.host_stats(st);
                if (m.lan) {
                    const shadow::LanStatus ls = m.lan->status();
                    NpStats np{};
                    np.active = ls.active;
                    np.is_host = ls.is_host;
                    np.delay_fields = ls.delay;
                    np.peers = 2;
                    np.ping_ms = ls.ping_ms;
                    np.ping_p95_ms = ls.ping_p95_ms;
                    np.field = ls.field;
                    np.stalls = ls.stalls;
                    np.stall_ms = ls.stall_ms;
                    np.bytes_in = ls.bytes_in;
                    np.bytes_out = ls.bytes_out;
                    std::snprintf(np.state, sizeof np.state, "%s", ls.state.c_str());
                    std::snprintf(np.peer_name, sizeof np.peer_name, "%s", ls.peer_name.c_str());
                    std::snprintf(np.message, sizeof np.message, "%s", ls.message.c_str());
                    std::snprintf(np.path, sizeof np.path, "direct");
                    np.relay_ms = -1;
                    np.slot = ls.is_host ? 0 : 1;
                    np.slot_count = 2;
                    m.eop.netplay_stats(np);
                }
                // Headroom: the speed the CPU thread could sustain unpaced.
                if (st.cpu_busy > 0.01) m.eop.max_speed(st.speed / st.cpu_busy);
                if (BENV("SHADOW_TRACE_PERF"))
                    std::fprintf(stderr, "[perf] field=%llu rel=%u fps=%.1f vps=%.1f speed=%.3f cpu=%.2f gpuwait=%.2f idle=%.2f\n",
                                 (unsigned long long)m.fields, m.scene_rel,
                                 double(m.xfb_flips - last_flips) / dt, double(m.fields - last_fields) / dt, st.speed,
                                 st.cpu_busy, st.gpu_wait, st.idle_skip);
                last_t = t; last_now = m.now; last_fields = m.fields; last_flips = m.xfb_flips;
                last_skip = m.idle_skipped; last_slept = m.slept; last_gpu_wait = m.gpu_wait_s;
            }
        }
    }
    };
    g_run_loop = run_loop;
    g_irq_pending = static_cast<volatile int*>(dlsym(m.core_lib, "nimbus_irq_pending"));
    using BridgeRun = int (*)(void (*)());
    using SetService = void (*)(int (*)(NimbusCPU*));
    auto bridge_run = reinterpret_cast<BridgeRun>(dlsym(m.core_lib, "sagas_bridge_run"));
    if (auto set_service = reinterpret_cast<SetService>(dlsym(m.core_lib, "sagas_bridge_set_service")))
        set_service(&host_service);
    if (bridge_run && !BENV("SHADOW_NO_BRIDGE")) {
        std::fprintf(stderr, "shadow-gc: running on the core's bridge (strands)\n");
        if (!bridge_run(&strand_body)) run_loop();
    } else {
        run_loop();
    }

    card_flush(m);
    if (m.frame_log) std::fclose(m.frame_log);
    if (BENV("SHADOW_THREADS")) {
        // SDK OSThread: context 0x000 (gpr at 0, lr 0x84, srr0 0x198), state 0x2C8 (u16),
        // suspend 0x2CC, priority 0x2D0, queue 0x2DC, linkActive.next 0x2FC.
        u32 th = rd32be(m.ram + 0xDC);
        std::fprintf(stderr, "[threads] current=%08x\n", rd32be(m.ram + 0xE4));
        for (int i = 0; th >= 0x80000000u && th < 0x81800000u && i < 32; ++i) {
            const uint8_t* q = m.ram + (th & 0x01FFFFFFu);
            const u32 sp = rd32be(q + 4);
            std::fprintf(stderr, "[threads] %08x state=%u suspend=%d prio=%d queue=%08x srr0=%08x lr=%08x sp=%08x",
                         th, rd16be(q + 0x2C8), int(rd32be(q + 0x2CC)), int(rd32be(q + 0x2D0)), rd32be(q + 0x2DC),
                         rd32be(q + 0x198), rd32be(q + 0x84), sp);
            for (int k = 0; k < 8 && sp >= 0x80000000u && sp < 0x81800000u; ++k) {
                const u32 nsp = rd32be(m.ram + (sp & 0x01FFFFFFu));
                if (nsp < 0x80000000u || nsp >= 0x81800000u) break;
                std::fprintf(stderr, " %08x", rd32be(m.ram + (nsp & 0x01FFFFFFu) + 4));
                const_cast<u32&>(sp) = nsp;
            }
            std::fprintf(stderr, "\n");
            th = rd32be(q + 0x2FC);
        }
    }
    m.eop.sync();
    std::fprintf(stderr, "[gx] typed stream: draws=%llu xf=%llu bp=%llu cp=%llu other=%llu fifo_records=%llu fifo_bytes=%llu; "
                         "open-draw lifts=%llu spills=%llu\n",
                 (unsigned long long)m.eop.tap_draw_records, (unsigned long long)m.eop.tap_xf_records,
                 (unsigned long long)m.eop.tap_bp_records, (unsigned long long)m.eop.tap_cp_records,
                 (unsigned long long)m.eop.tap_other_records, (unsigned long long)m.eop.tap_fifo_records,
                 (unsigned long long)m.eop.tap_fifo_bytes, (unsigned long long)m.lift_draws,
                 (unsigned long long)m.lift_spills);
    m.eop.close();
    if (m.efb_peeks || m.efb_pokes || m.efb_peeks_served)
        std::fprintf(stderr, "shadow-gc: EFB peeks %llu from the renderer's depth, %llu answered 0; pokes %llu (ignored)\n",
                     (unsigned long long)m.efb_peeks_served, (unsigned long long)m.efb_peeks, (unsigned long long)m.efb_pokes);
    if (m.ucode == 4)
        std::fprintf(stderr, "shadow-gc: JAudio: %llu commands, %llu sub-frames mixed, voices ended %llu / stopped %llu\n",
                     (unsigned long long)m.jaudio.commands, (unsigned long long)m.jaudio.sub_frames_done,
                     (unsigned long long)m.jaudio.voices_ended, (unsigned long long)m.jaudio.voices_stopped);
    if (m.lan) m.lan->bye();
    std::fprintf(stderr, "shadow-gc: stopped after %llu fields (%.2f guest seconds): %s\n",
                 (unsigned long long)m.fields, double(m.now) / double(kCpuHz),
                 m.stop_reason.empty() ? "done" : m.stop_reason.c_str());
    if (const char* dump = BENV("SHADOW_DUMP_RAM")) { // diagnostics: guest RAM at an ordinary stop too (frame limit, window closed)
        if (FILE* f = std::fopen(dump, "wb")) {
            std::fwrite(m.ram, 1, kRamSize, f);
            std::fclose(f);
        }
    }
    return 0;
}
