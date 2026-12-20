// SPDX-License-Identifier: GPL-3.0-only
// LAN play: two devices run the same game in step (input lockstep over UDP, local network only).
//
// Both devices run the same disc, core and host from power-on with the same memory card (the host's, sent to the
// joiner, who plays on a session copy). At the start of every video field each device hands over its own pad; the
// sample is scheduled for field + delay and the field waits until the other device's sample for it is there. The
// host's pad is controller port 1, the joiner's port 2, so both games see the same inputs at the same fields.
// A hash of main RAM, built a slice per field, is compared every 60 fields; a difference ends the session loudly.
// The host announces itself on the LAN (UDP broadcast), so the joiner needs no address. Nothing leaves the local
// network: there is no relay, lobby or internet path.
#ifndef SHADOW_GC_LAN_H
#define SHADOW_GC_LAN_H

#include <cstdint>
#include <string>
#include <vector>

namespace shadow {

struct LanPad {          // one field's pad as it travels (8 bytes)
    uint16_t buttons = 0;
    int8_t x = 0, y = 0, cx = 0, cy = 0;
    uint8_t l = 0, r = 0;
};

struct LanIdentity {     // what must match for two devices to play together (platform-independent)
    char game_id[8] = {};
    uint64_t disc = 0;    // disc header and file table
    uint64_t core = 0;    // logical core ABI and layout (cross-platform: Linux/Windows/Android)
    uint64_t host = 0;    // host determinism/protocol version (cross-platform)
    uint64_t options = 0; // options that change what the game runs (idle loop, REL images)
};

struct LanConfig {
    bool host = false;      // true: host a game; false: join one
    std::string join_addr;  // join: the host's address ("" = the first host of this game found on the LAN)
    uint16_t port = 52370;  // the host's game port; announcements go to port + 1
    std::string name;       // this device's name, shown to the other player
    int delay = 3;          // input delay in fields
};

struct LanStatus {       // for the renderer's Online page, once a second
    bool active = false, is_host = false;
    int delay = 0;
    double ping_ms = -1, ping_p95_ms = -1;
    unsigned long long field = 0, stalls = 0, stall_ms = 0, bytes_in = 0, bytes_out = 0;
    std::string state, peer_name, message;
};

class Lan {
  public:
    Lan() = default;
    ~Lan();
    Lan(const Lan&) = delete;
    Lan& operator=(const Lan&) = delete;

    // The handshake, before the game starts. Host: announce, wait for a joiner whose identity matches, send `card`
    // (may be empty: no card yet). Join: find or contact the host, receive its card into `card`. Blocks.
    bool start(const LanConfig& cfg, const LanIdentity& id, std::vector<uint8_t>& card, std::string& error);

    // At the start of field `field`: this device's pad in, the pair for the field out ([0] the host's, [1] the
    // joiner's). Blocks until the other device's sample is there. False when the session ended (error says why).
    bool exchange(uint64_t field, const LanPad& local, LanPad out[2], std::string& error);

    // The in-step check: called once per field with main RAM, before exchange().
    void hash_slice(uint64_t field, const uint8_t* ram, size_t size);

    void bye();               // tell the other device this one is leaving
    bool is_host() const { return cfg_.host; }
    bool active() const { return active_; }
    LanStatus status() const;

  private:
    bool send(const std::vector<uint8_t>& pkt);
    bool recv_one(int wait_ms, std::vector<uint8_t>& pkt, bool any_sender);
    void handle(const std::vector<uint8_t>& pkt, std::string& error);
    void send_inputs(uint64_t upto);
    void ping();

    LanConfig cfg_;
    LanIdentity id_;
    int sock_ = -1;
    unsigned char peer_addr_[128] = {};   // sockaddr_storage of the other device
    unsigned peer_len_ = 0;
    std::string peer_name_;
    bool active_ = false, ended_ = false;
    std::string end_reason_;
    uint32_t session_ = 0;

    static constexpr int kRing = 512;
    LanPad mine_[kRing], theirs_[kRing];
    uint64_t mine_field_[kRing], theirs_field_[kRing];
    uint64_t sent_upto_ = 0;

    uint64_t hash_acc_ = 0;
    uint64_t my_hash_field_ = ~0ull, my_hash_ = 0;
    uint64_t their_hash_field_ = ~0ull, their_hash_ = 0;
    uint64_t hashes_compared_ = 0;
    uint64_t last_compared_ = ~0ull;

    double last_rx_ = 0, last_tx_ = 0, last_ping_ = 0;
    std::vector<double> rtts_;
    unsigned long long stalls_ = 0, stall_ms_ = 0, bytes_in_ = 0, bytes_out_ = 0, field_ = 0;
    std::string state_ = "starting";
};

// 64-bit FNV-1a over a buffer (identity fingerprints).
uint64_t lan_fingerprint(const void* data, size_t size, uint64_t seed = 0xcbf29ce484222325ull);
// The same over a whole file; 0 when it cannot be read.
uint64_t lan_file_fingerprint(const std::string& path, uint64_t seed = 0xcbf29ce484222325ull);

} // namespace shadow

#endif // SHADOW_GC_LAN_H
