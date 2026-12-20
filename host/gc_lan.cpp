// SPDX-License-Identifier: GPL-3.0-only
// LAN play: input lockstep over UDP (gc_lan.h). Written for this port.
#include "gc_lan.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <basetsd.h>
using socklen_t = int;
using ssize_t = SSIZE_T;
static int close_socket(int s) { return closesocket(SOCKET(s)); }
static int poll_one(int s, int ms) {
    WSAPOLLFD p{SOCKET(s), POLLRDNORM, 0};
    return WSAPoll(&p, 1, ms);
}
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
static int close_socket(int s) { return close(s); }
static int poll_one(int s, int ms) {
    pollfd p{s, POLLIN, 0};
    return poll(&p, 1, ms);
}
#endif

namespace shadow {

namespace {

constexpr uint8_t kVersion = 1;
enum : uint8_t {
    BEACON = 1, HELLO, REFUSE, WELCOME, BLOB, BLOB_ACK, START, START_ACK, INPUT, PING, PONG, BYE
};
constexpr size_t kHeader = 10;   // "SHWL", version, type, session (u32)
constexpr size_t kChunk = 1024;  // card bytes per BLOB
constexpr int kWindow = 64;      // BLOBs in flight

double now_s() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Writer {
    std::vector<uint8_t> b;
    Writer(uint8_t type, uint32_t session) {
        b = {'S', 'B', 'K', 'L', kVersion, type};
        u32(session);
    }
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { for (int i = 0; i < 2; ++i) b.push_back(uint8_t(v >> (8 * i))); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
    void u64(uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i))); }
    void bytes(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
    void text(const std::string& s, size_t n) { // fixed field, zero padded
        for (size_t i = 0; i < n; ++i) b.push_back(i < s.size() && i + 1 < n ? uint8_t(s[i]) : 0);
    }
    void pad(const LanPad& p) {
        u16(p.buttons);
        u8(uint8_t(p.x)); u8(uint8_t(p.y)); u8(uint8_t(p.cx)); u8(uint8_t(p.cy));
        u8(p.l); u8(p.r);
    }
};

struct Reader {
    const std::vector<uint8_t>& b;
    size_t at = kHeader;
    bool ok = true;
    explicit Reader(const std::vector<uint8_t>& v) : b(v) {}
    bool need(size_t n) { if (at + n > b.size()) ok = false; return ok; }
    uint8_t u8() { if (!need(1)) return 0; return b[at++]; }
    uint16_t u16() { if (!need(2)) return 0; uint16_t v = uint16_t(b[at] | b[at + 1] << 8); at += 2; return v; }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(b[at + i]) << (8 * i); at += 4; return v; }
    uint64_t u64() { if (!need(8)) return 0; uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= uint64_t(b[at + i]) << (8 * i); at += 8; return v; }
    std::string text(size_t n) {
        if (!need(n)) return {};
        std::string s(reinterpret_cast<const char*>(&b[at]), strnlen(reinterpret_cast<const char*>(&b[at]), n));
        at += n;
        return s;
    }
    LanPad pad() {
        LanPad p;
        p.buttons = u16();
        p.x = int8_t(u8()); p.y = int8_t(u8()); p.cx = int8_t(u8()); p.cy = int8_t(u8());
        p.l = u8(); p.r = u8();
        return p;
    }
};

uint8_t type_of(const std::vector<uint8_t>& p) { return p[5]; }
uint32_t session_of(const std::vector<uint8_t>& p) {
    return uint32_t(p[6]) | uint32_t(p[7]) << 8 | uint32_t(p[8]) << 16 | uint32_t(p[9]) << 24;
}

int udp_socket(uint16_t port, bool broadcast) {
    const int s = int(socket(AF_INET, SOCK_DGRAM, 0));
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    if (broadcast) setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&one), sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        close_socket(s);
        return -1;
    }
    return s;
}

// Collect directed IPv4 broadcast addresses of active local interfaces (e.g. 192.168.1.255) alongside
// INADDR_BROADCAST and loopback so LAN discovery reaches peers across Wi-Fi and multi-NIC hosts.
std::vector<uint32_t> lan_broadcast_addrs(int sock) {
    std::vector<uint32_t> out;
    auto add = [&](uint32_t addr_net) {
        if (addr_net == 0) return;
        if (std::find(out.begin(), out.end(), addr_net) == out.end()) out.push_back(addr_net);
    };
#ifdef _WIN32
    INTERFACE_INFO ifs[32];
    DWORD bytes = 0;
    if (sock >= 0 && WSAIoctl(SOCKET(sock), SIO_GET_INTERFACE_LIST, nullptr, 0, ifs, sizeof(ifs), &bytes, nullptr, nullptr) == 0) {
        const size_t n = bytes / sizeof(INTERFACE_INFO);
        for (size_t i = 0; i < n; ++i) {
            const ULONG fl = ifs[i].iiFlags;
            if (!(fl & IFF_UP) || (fl & IFF_LOOPBACK) || !(fl & IFF_BROADCAST)) continue;
            if (ifs[i].iiAddress.Address.sa_family != AF_INET) continue;
            const uint32_t ip = ifs[i].iiAddress.AddressIn.sin_addr.s_addr;
            const uint32_t mask = ifs[i].iiNetmask.AddressIn.sin_addr.s_addr;
            if (mask != 0) add(ip | ~mask);
        }
    }
#else
    (void)sock;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0 && list) {
        for (ifaddrs* p = list; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK) || !(p->ifa_flags & IFF_BROADCAST)) continue;
            if (p->ifa_broadaddr && p->ifa_broadaddr->sa_family == AF_INET) {
                add(reinterpret_cast<const sockaddr_in*>(p->ifa_broadaddr)->sin_addr.s_addr);
            }
        }
        freeifaddrs(list);
    }
#endif
    add(htonl(INADDR_BROADCAST));
    add(htonl(INADDR_LOOPBACK));
    return out;
}

const char* refuse_reason(const LanIdentity& mine, const LanIdentity& theirs) {
    if (std::memcmp(mine.game_id, theirs.game_id, sizeof mine.game_id) != 0) return "That device is playing another game.";
    if (mine.disc != theirs.disc) return "The two discs are different images of the game (use the same dump on both devices).";
    if (mine.core != theirs.core) return "The two devices have different game cores.";
    if (mine.host != theirs.host) return "The two devices have different versions of this port.";
    if (mine.options != theirs.options) return "The two devices start the game with different options.";
    return nullptr;
}

} // namespace

uint64_t lan_fingerprint(const void* data, size_t size, uint64_t h) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

uint64_t lan_file_fingerprint(const std::string& path, uint64_t h) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return 0;
    std::vector<uint8_t> buf(1 << 20);
    size_t n;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) h = lan_fingerprint(buf.data(), n, h);
    std::fclose(f);
    return h;
}

Lan::~Lan() {
    if (sock_ >= 0) close_socket(sock_);
}

bool Lan::send(const std::vector<uint8_t>& pkt) {
    if (sock_ < 0 || !peer_len_) return false;
    const auto n = sendto(sock_, reinterpret_cast<const char*>(pkt.data()), int(pkt.size()), 0,
                          reinterpret_cast<const sockaddr*>(peer_addr_), socklen_t(peer_len_));
    if (n > 0) bytes_out_ += size_t(n);
    last_tx_ = now_s();
    return n == ssize_t(pkt.size());
}

// One packet from the other device (or, while it is not known yet, from anyone). False when nothing came in time.
bool Lan::recv_one(int wait_ms, std::vector<uint8_t>& pkt, bool any_sender) {
    if (poll_one(sock_, wait_ms) <= 0) return false;
    pkt.resize(2048);
    sockaddr_storage from{};
    socklen_t len = sizeof from;
    const auto n = recvfrom(sock_, reinterpret_cast<char*>(pkt.data()), int(pkt.size()), 0, reinterpret_cast<sockaddr*>(&from), &len);
    if (n < ssize_t(kHeader)) return false;
    pkt.resize(size_t(n));
    if (std::memcmp(pkt.data(), "SHWL", 4) != 0 || pkt[4] != kVersion) return false;
    if (!any_sender && (unsigned(len) != peer_len_ || std::memcmp(&from, peer_addr_, len) != 0)) return false;
    if (any_sender) {
        std::memcpy(peer_addr_, &from, len);
        peer_len_ = unsigned(len);
    }
    bytes_in_ += size_t(n);
    last_rx_ = now_s();
    return true;
}

bool Lan::start(const LanConfig& cfg, const LanIdentity& id, std::vector<uint8_t>& card, std::string& error) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    cfg_ = cfg;
    id_ = id;
    if (cfg_.delay < 1) cfg_.delay = 1;
    if (cfg_.delay > 30) cfg_.delay = 30;
    std::fill(std::begin(mine_field_), std::end(mine_field_), ~0ull);
    std::fill(std::begin(theirs_field_), std::end(theirs_field_), ~0ull);
    std::vector<uint8_t> pkt;

    if (cfg_.host) {
        sock_ = udp_socket(cfg_.port, false);
        if (sock_ < 0) { error = "LAN: port " + std::to_string(cfg_.port) + " is in use on this device"; return false; }
        const int beacon = udp_socket(0, true);
        const std::vector<uint32_t> bcast_addrs = lan_broadcast_addrs(beacon);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(uint16_t(cfg_.port + 1));
        std::fprintf(stderr, "shadow-gc: LAN: hosting %s, waiting for a player to join\n", id_.game_id);
        state_ = "waiting for a player";
        double last_beacon = 0;
        // 1. Wait for a joiner whose identity matches.
        for (;;) {
            if (now_s() - last_beacon >= 1.0) {
                Writer w(BEACON, 0);
                w.bytes(id_.game_id, 8);
                w.u16(cfg_.port);
                w.text(cfg_.name, 32);
                if (beacon >= 0) {
                    for (uint32_t a : bcast_addrs) {
                        dst.sin_addr.s_addr = a;
                        sendto(beacon, reinterpret_cast<const char*>(w.b.data()), int(w.b.size()), 0, reinterpret_cast<sockaddr*>(&dst), sizeof dst);
                    }
                }
                last_beacon = now_s();
            }
            if (!recv_one(100, pkt, true) || type_of(pkt) != HELLO) continue;
            Reader r(pkt);
            LanIdentity theirs;
            std::memcpy(theirs.game_id, &pkt[kHeader], std::min<size_t>(8, pkt.size() - kHeader));
            r.at += 8;
            theirs.disc = r.u64(); theirs.core = r.u64(); theirs.host = r.u64(); theirs.options = r.u64();
            const std::string name = r.text(32);
            if (!r.ok) continue;
            if (const char* why = refuse_reason(id_, theirs)) {
                std::fprintf(stderr, "shadow-gc: LAN: refused %s: %s\n", name.c_str(), why);
                Writer w(REFUSE, session_of(pkt));
                w.text(why, 96);
                send(w.b);
                continue;
            }
            session_ = session_of(pkt);
            peer_name_ = name;
            break;
        }
        if (beacon >= 0) close_socket(beacon);
        std::fprintf(stderr, "shadow-gc: LAN: %s joined; sending the memory card (%zu KiB)\n", peer_name_.c_str(), card.size() / 1024);
        // 2. WELCOME, the card, START.
        auto welcome = [&] {
            Writer w(WELCOME, session_);
            w.u8(uint8_t(cfg_.delay));
            w.u32(uint32_t(card.size()));
            w.u64(lan_fingerprint(card.data(), card.size()));
            w.text(cfg_.name, 32);
            send(w.b);
        };
        welcome();
        const size_t chunks = (card.size() + kChunk - 1) / kChunk;
        std::vector<char> acked(chunks, 0);
        std::vector<double> sent_at(chunks, 0);
        size_t done = 0;
        double start_sent = 0;
        for (;;) {
            const double t = now_s();
            if (t - last_rx_ > 15) { error = "LAN: the joining device stopped answering"; return false; }
            if (done < chunks) {
                int in_flight = 0;
                for (size_t i = 0; i < chunks; ++i)
                    if (!acked[i] && sent_at[i] > 0 && t - sent_at[i] < 0.25) ++in_flight;
                for (size_t i = 0; i < chunks && in_flight < kWindow; ++i) {
                    if (acked[i] || (sent_at[i] > 0 && t - sent_at[i] < 0.25)) continue;
                    Writer w(BLOB, session_);
                    const size_t off = i * kChunk, n = std::min(kChunk, card.size() - off);
                    w.u32(uint32_t(off));
                    w.u16(uint16_t(n));
                    w.bytes(card.data() + off, n);
                    send(w.b);
                    sent_at[i] = t;
                    ++in_flight;
                }
            } else if (t - start_sent > 0.1) {
                Writer w(START, session_);
                send(w.b);
                start_sent = t;
            }
            if (!recv_one(5, pkt, false) || session_of(pkt) != session_) continue;
            const uint8_t ty = type_of(pkt);
            if (ty == HELLO) welcome();
            else if (ty == BLOB_ACK) {
                Reader r(pkt);
                const size_t i = r.u32() / kChunk;
                if (r.ok && i < chunks && !acked[i]) { acked[i] = 1; ++done; }
            } else if (ty == START_ACK || ty == INPUT) {
                if (done == chunks) break;
            }
        }
    } else {
        sock_ = udp_socket(0, false);
        if (sock_ < 0) { error = "LAN: no UDP socket"; return false; }
        sockaddr_in host{};
        host.sin_family = AF_INET;
        if (cfg_.join_addr.empty()) {
            // Find a host of this game: its announcements arrive on port + 1.
            const int listen = udp_socket(uint16_t(cfg_.port + 1), false);
            if (listen < 0) { error = "LAN: cannot listen for hosts on port " + std::to_string(cfg_.port + 1); return false; }
            std::fprintf(stderr, "shadow-gc: LAN: looking for a host of %s\n", id_.game_id);
            state_ = "looking for a host";
            std::string other;
            const double until = now_s() + 20;
            bool found = false;
            while (!found && now_s() < until) {
                if (poll_one(listen, 200) <= 0) continue;
                std::vector<uint8_t> b(512);
                sockaddr_in from{};
                socklen_t len = sizeof from;
                const auto n = recvfrom(listen, reinterpret_cast<char*>(b.data()), int(b.size()), 0, reinterpret_cast<sockaddr*>(&from), &len);
                if (n < ssize_t(kHeader + 8 + 2 + 32) || std::memcmp(b.data(), "SHWL", 4) != 0 || b[5] != BEACON) continue;
                b.resize(size_t(n));
                char gid[9] = {};
                std::memcpy(gid, &b[kHeader], 8);
                Reader r(b);
                r.at += 8;
                const uint16_t port = r.u16();
                const std::string name = r.text(32);
                if (std::memcmp(gid, id_.game_id, 8) != 0) { other = name + " (" + gid + ")"; continue; }
                host = from;
                host.sin_port = htons(port);
                peer_name_ = name;
                found = true;
            }
            close_socket(listen);
            if (!found) {
                error = other.empty() ? "LAN: no host of this game found on the local network"
                                      : "LAN: the only host found plays another game: " + other;
                return false;
            }
        } else {
            std::string h = cfg_.join_addr, port = std::to_string(cfg_.port);
            if (const size_t c = h.rfind(':'); c != std::string::npos) { port = h.substr(c + 1); h = h.substr(0, c); }
            addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(h.c_str(), port.c_str(), &hints, &res) != 0 || !res) { error = "LAN: cannot find the host " + cfg_.join_addr; return false; }
            std::memcpy(&host, res->ai_addr, sizeof host);
            freeaddrinfo(res);
        }
        std::memcpy(peer_addr_, &host, sizeof host);
        peer_len_ = sizeof host;
        session_ = std::random_device{}() | 1u;
        std::fprintf(stderr, "shadow-gc: LAN: joining %s\n", peer_name_.empty() ? "the host" : peer_name_.c_str());
        state_ = "joining";
        // HELLO until WELCOME, then the card, then START.
        bool welcomed = false;
        std::vector<char> got;
        size_t chunks = 0, have = 0;
        uint64_t card_hash = 0;
        double last_hello = 0;
        const double t0 = now_s();
        last_rx_ = t0;
        for (;;) {
            const double t = now_s();
            if (!welcomed && t - t0 > 10) { error = "LAN: the host did not answer"; return false; }
            if (welcomed && t - last_rx_ > 15) { error = "LAN: the host stopped answering"; return false; }
            if (!welcomed && t - last_hello > 0.25) {
                Writer w(HELLO, session_);
                w.bytes(id_.game_id, 8);
                w.u64(id_.disc); w.u64(id_.core); w.u64(id_.host); w.u64(id_.options);
                w.text(cfg_.name, 32);
                send(w.b);
                last_hello = t;
            }
            if (!recv_one(20, pkt, false)) continue;
            if (session_of(pkt) != session_) continue;
            Reader r(pkt);
            const uint8_t ty = type_of(pkt);
            if (ty == REFUSE) { error = "LAN: the host refused: " + r.text(96); return false; }
            if (ty == WELCOME && !welcomed) {
                cfg_.delay = r.u8();
                const uint32_t size = r.u32();
                card_hash = r.u64();
                const std::string name = r.text(32);
                if (!r.ok) continue;
                if (!name.empty()) peer_name_ = name;
                card.assign(size, 0);
                chunks = (size + kChunk - 1) / kChunk;
                got.assign(chunks, 0);
                welcomed = true;
            } else if (ty == BLOB && welcomed) {
                const uint32_t off = r.u32();
                const uint16_t n = r.u16();
                if (!r.ok || off % kChunk || size_t(off) + n > card.size() || !r.need(n)) continue;
                const size_t i = off / kChunk;
                if (!got[i]) { std::memcpy(card.data() + off, &pkt[r.at], n); got[i] = 1; ++have; }
                Writer w(BLOB_ACK, session_);
                w.u32(off);
                send(w.b);
            } else if (ty == START && welcomed && have == chunks) {
                if (lan_fingerprint(card.data(), card.size()) != card_hash) { error = "LAN: the memory card did not arrive intact"; return false; }
                Writer w(START_ACK, session_);
                send(w.b);
                break;
            }
        }
    }
    active_ = true;
    last_rx_ = now_s();
    state_ = "running";
    std::fprintf(stderr, "shadow-gc: LAN: in session with %s, input delay %d fields, %s is player %d\n", peer_name_.c_str(),
                 cfg_.delay, cfg_.host ? "the host" : "this device", cfg_.host ? 1 : 2);
    return true;
}

void Lan::send_inputs(uint64_t upto) {
    const uint64_t first = std::max<uint64_t>(uint64_t(cfg_.delay), upto >= 15 ? upto - 15 : 0);
    if (upto < first) return;
    Writer w(INPUT, session_);
    w.u64(first);
    w.u8(uint8_t(upto - first + 1));
    w.u64(my_hash_field_);
    w.u64(my_hash_);
    for (uint64_t f = first; f <= upto; ++f) w.pad(mine_[f % kRing]);
    send(w.b);
    sent_upto_ = upto;
}

void Lan::ping() {
    Writer w(PING, session_);
    double t = now_s();
    uint64_t bits;
    std::memcpy(&bits, &t, 8);
    w.u64(bits);
    send(w.b);
    last_ping_ = t;
}

void Lan::handle(const std::vector<uint8_t>& pkt, std::string& error) {
    if (session_of(pkt) != session_) return;
    Reader r(pkt);
    switch (type_of(pkt)) {
    case INPUT: {
        const uint64_t first = r.u64();
        const unsigned count = r.u8();
        const uint64_t hf = r.u64(), hv = r.u64();
        for (unsigned i = 0; i < count && r.ok; ++i) {
            const LanPad p = r.pad();
            if (!r.ok) break;
            const uint64_t f = first + i;
            if (f + kRing / 2 < field_ || f > field_ + kRing / 2) continue; // outside the window
            theirs_[f % kRing] = p;
            theirs_field_[f % kRing] = f;
        }
        if (r.ok && hf != ~0ull) { their_hash_field_ = hf; their_hash_ = hv; }
        break;
    }
    case START: { // the host repeats START until it hears from the joiner
        Writer w(START_ACK, session_);
        send(w.b);
        break;
    }
    case PING: {
        Writer w(PONG, session_);
        w.u64(r.u64());
        send(w.b);
        break;
    }
    case PONG: {
        const uint64_t bits = r.u64();
        double t0;
        std::memcpy(&t0, &bits, 8);
        if (r.ok) {
            rtts_.push_back((now_s() - t0) * 1000.0);
            if (rtts_.size() > 30) rtts_.erase(rtts_.begin());
        }
        break;
    }
    case BYE:
        ended_ = true;
        end_reason_ = "The other player left.";
        break;
    default:
        break;
    }
    // The in-step check: the same field's RAM hash on both devices.
    if (their_hash_field_ == my_hash_field_ && their_hash_field_ != ~0ull && their_hash_ != my_hash_ && !ended_) {
        ended_ = true;
        char b[128];
        std::snprintf(b, sizeof b, "The two games went out of step at field %llu (DESYNC).", (unsigned long long)my_hash_field_);
        end_reason_ = b;
        state_ = "DESYNC";
    } else if (their_hash_field_ == my_hash_field_ && their_hash_field_ != ~0ull && my_hash_field_ != last_compared_) {
        last_compared_ = my_hash_field_;
        ++hashes_compared_;
        if (hashes_compared_ <= 3 || hashes_compared_ % 60 == 0) // the first checks, then one a minute
            std::fprintf(stderr, "shadow-gc: LAN: in step at field %llu (%llu checks)\n", (unsigned long long)my_hash_field_,
                         (unsigned long long)hashes_compared_);
    }
    (void)error;
}

void Lan::hash_slice(uint64_t field, const uint8_t* ram, size_t size) {
    constexpr uint64_t kSlices = 60;
    const size_t slice = ((size / kSlices) + 7) & ~size_t(7);
    const uint64_t k = field % kSlices;
    if (k == 0) hash_acc_ = 0xcbf29ce484222325ull ^ field;
    const size_t a = std::min(size, size_t(k) * slice), b = std::min(size, a + slice);
    uint64_t h = hash_acc_;
    for (size_t i = a; i + 8 <= b; i += 8) {
        uint64_t w;
        std::memcpy(&w, ram + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    hash_acc_ = h;
    if (k == kSlices - 1) {
        my_hash_field_ = field;
        my_hash_ = h;
    }
}

bool Lan::exchange(uint64_t field, const LanPad& local, LanPad out[2], std::string& error) {
    if (!active_) { error = end_reason_.empty() ? "LAN: no session" : end_reason_; return false; }
    field_ = field;
    const uint64_t d = uint64_t(cfg_.delay);
    mine_[(field + d) % kRing] = local;
    mine_field_[(field + d) % kRing] = field + d;
    send_inputs(field + d);
    const double t0 = now_s();
    std::vector<uint8_t> pkt;
    auto have_theirs = [&] { return field < d || theirs_field_[field % kRing] == field; };
    // Take whatever arrived, then wait for the other device's sample for this field.
    while (recv_one(0, pkt, false)) handle(pkt, error);
    bool waited = false;
    while (!have_theirs() && !ended_) {
        const double t = now_s();
        if (t - last_rx_ > 30) { ended_ = true; end_reason_ = "The other player stopped answering."; break; }
        if (t - t0 > 0.5) state_ = "waiting for the other player";
        if (t - last_tx_ > 0.015) send_inputs(field + d);
        if (recv_one(2, pkt, false)) handle(pkt, error);
        waited = true;
    }
    if (ended_) {
        active_ = false;
        error = end_reason_;
        if (state_ != "DESYNC") state_ = "ended";
        return false;
    }
    if (waited) {
        const double ms = (now_s() - t0) * 1000.0;
        if (ms >= 5) { ++stalls_; stall_ms_ += (unsigned long long)ms; }
    }
    if (state_ != "running") state_ = "running";
    if (now_s() - last_ping_ >= 1.0) ping();
    const LanPad neutral{};
    const LanPad mine = field < d ? neutral : mine_[field % kRing];
    const LanPad theirs = field < d ? neutral : theirs_[field % kRing];
    out[0] = cfg_.host ? mine : theirs;
    out[1] = cfg_.host ? theirs : mine;
    return true;
}

void Lan::bye() {
    if (!active_ && !ended_) return;
    Writer w(BYE, session_);
    for (int i = 0; i < 3; ++i) send(w.b);
    active_ = false;
}

LanStatus Lan::status() const {
    LanStatus s;
    s.active = active_;
    s.is_host = cfg_.host;
    s.delay = cfg_.delay;
    if (!rtts_.empty()) {
        std::vector<double> v = rtts_;
        std::sort(v.begin(), v.end());
        s.ping_ms = v[v.size() / 2];
        s.ping_p95_ms = v[std::min(v.size() - 1, v.size() * 95 / 100)];
    }
    s.field = field_;
    s.stalls = stalls_;
    s.stall_ms = stall_ms_;
    s.bytes_in = bytes_in_;
    s.bytes_out = bytes_out_;
    s.state = state_;
    s.peer_name = peer_name_;
    s.message = end_reason_;
    return s;
}

} // namespace shadow
