// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
#ifndef TNRP_GC_DISC_H
#define TNRP_GC_DISC_H

#include <cstdint>
#include <string>
#include <vector>

namespace tnrp {

// A GameCube disc image (the user's own dump) or a bare main.dol.
// The disc bytes and everything derived from them stay local to the
// user's machine: this class never writes them anywhere.
class Disc {
  public:
    // Load an ISO/GCM image or a .dol file. Returns false with `error` set.
    bool load(const std::string& path, std::string& error);

    bool is_disc() const { return is_disc_; }
    const std::string& game_id() const { return game_id_; }
    const std::string& title() const { return title_; }
    uint32_t dol_entry() const { return dol_entry_; }

    // Copy DOL sections into guest RAM (ram is kRamSize bytes) and zero
    // the DOL bss area. Also writes the six-byte game id where the IPL
    // boot code leaves it (guest 0x80000000). Returns false on bad data.
    bool load_dol_into(uint8_t* ram, std::string& error) const;

    // The apploader's hand-off to the DOL: the FST copied to the top of
    // guest RAM and the boot-info block at guest 0x80000020.. filled in
    // (boot magic, memory size, console type, arena top, FST pointer and
    // size, video mode, ARAM size, bus and CPU clocks). The SDK reads all
    // of these in OSInit/DVDInit; a zero bus clock makes every OS alarm
    // zero ticks long. Returns false on bad data.
    bool write_boot_info(uint8_t* ram, uint32_t ram_size, uint32_t aram_size, std::string& error) const;

    // Read `length` bytes at a disc byte offset into RAM. Used by the
    // DVD/DI device. Offsets past the image read as zero.
    void read_at(uint64_t disc_offset, uint8_t* dst, uint64_t length) const;

    // FST file table helpers (for diagnostics and DVD seek checks).
    struct FileEntry {
        std::string name;
        uint32_t offset = 0;
        uint32_t length = 0;
        bool is_dir = false;
    };
    const std::vector<FileEntry>& files() const { return files_; }
    // The DOL's executable sections (guest address ranges [first, second)).
    const std::vector<std::pair<uint32_t, uint32_t>>& text_ranges() const { return text_ranges_; }
    uint64_t size() const { return image_.size(); }

  private:
    bool parse_disc_header(std::string& error);
    bool parse_fst(std::string& error);
    bool parse_dol(const uint8_t* dol, uint64_t dol_size, std::string& error);

    std::vector<uint8_t> image_;      // whole disc image, or the bare dol
    bool is_disc_ = false;
    std::string game_id_;
    std::string title_;
    uint32_t dol_offset_ = 0;         // offset of main.dol inside the image
    uint32_t dol_entry_ = 0;
    std::vector<FileEntry> files_;

    struct Section {
        uint32_t file_offset, load_address, length;
    };
    std::vector<Section> sections_;
    std::vector<std::pair<uint32_t, uint32_t>> text_ranges_;
    uint32_t bss_address_ = 0;
    uint32_t bss_length_ = 0;
};

} // namespace tnrp

#endif // TNRP_GC_DISC_H
