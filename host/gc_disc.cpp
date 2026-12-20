// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
#include "gc_disc.h"

#include <algorithm>
#include <cstring>
#include <fstream>

#include "cpu_abi.h"

namespace tnrp {
namespace {

uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t be16(const uint8_t* p) { return uint16_t((uint32_t(p[0]) << 8) | uint32_t(p[1])); }
void wr32be(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

uint32_t ram_offset(uint32_t guest) {
    return (guest & ~0x40000000u) - kRamBase;
}

} // namespace

bool Disc::load(const std::string& path, std::string& error) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        error = "cannot open input: " + path;
        return false;
    }
    const std::streamoff size = in.tellg();
    if (size < 0x500) {
        error = "input is too small to be a GameCube disc or DOL";
        return false;
    }
    image_.resize(static_cast<size_t>(size));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(image_.data()), size)) {
        error = "short read on input: " + path;
        return false;
    }
    // A GameCube disc carries the disc magic word at 0x1C (its six-byte id
    // ends in the maker code, which is not always digits: Natsume's is "E9").
    // Anything else is treated as a bare DOL (games are usually lifted from
    // the disc, but a DOL alone is enough to boot the CPU side).
    const uint8_t* b = image_.data();
    const bool looks_disc = size >= 0x440 && be32(b + 0x1C) == 0xC2339F3Du && be32(b + 0x420) != 0 &&
                            be32(b + 0x420) < size;
    if (looks_disc) {
        is_disc_ = true;
        return parse_disc_header(error);
    }
    is_disc_ = false;
    game_id_ = "??????";
    return parse_dol(b, image_.size(), error);
}

bool Disc::parse_disc_header(std::string& error) {
    const uint8_t* b = image_.data();
    game_id_.assign(reinterpret_cast<const char*>(b), 6);
    title_.assign(reinterpret_cast<const char*>(b + 0x20), 0x60);
    if (const size_t nul = title_.find('\0'); nul != std::string::npos)
        title_.resize(nul);
    dol_offset_ = be32(b + 0x420);
    if (dol_offset_ >= image_.size()) {
        error = "disc header points past the image for main.dol";
        return false;
    }
    if (!parse_dol(b + dol_offset_, image_.size() - dol_offset_, error))
        return false;
    return parse_fst(error);
}

bool Disc::parse_fst(std::string& error) {
    const uint8_t* b = image_.data();
    const uint32_t fst_offset = be32(b + 0x424);
    const uint32_t fst_size = be32(b + 0x428);
    if (fst_offset == 0 || fst_size < 12 || uint64_t(fst_offset) + fst_size > image_.size()) {
        error = "disc FST offset/size are outside the image";
        return false;
    }
    const uint8_t* fst = b + fst_offset;
    const uint32_t count = be32(fst + 8); // root entry: its length field is the total entry count
    if (count == 0 || 12ull + uint64_t(count) * 12ull > fst_size) {
        error = "disc FST entry count does not fit the FST";
        return false;
    }
    const uint64_t strings_off = 12ull + uint64_t(count) * 12ull;
    const char* strings = reinterpret_cast<const char*>(fst + strings_off);
    const uint64_t strings_end = fst_offset + fst_size;
    files_.clear();
    // Directory entries form a tree through their length fields; for the
    // diagnostic listing a flat walk with a name stack is enough.
    struct Frame {
        uint32_t end;
        std::string prefix;
    };
    std::vector<Frame> stack{{count, ""}};
    for (uint32_t i = 1; i < count; ++i) {
        const uint8_t* e = fst + 12ull + uint64_t(i) * 12ull;
        const uint32_t name_off = (uint32_t(e[1]) << 16) | (uint32_t(e[2]) << 8) | uint32_t(e[3]);
        const bool is_dir = (e[0] & 1) != 0;
        const uint32_t off_or_next = be32(e + 4);
        const uint32_t len_or_end = be32(e + 8);
        while (stack.size() > 1 && i >= stack.back().end)
            stack.pop_back();
        std::string name;
        if (strings_off + name_off < fst_size)
            name = strings + name_off; // NUL-terminated inside the FST
        FileEntry entry;
        entry.name = stack.back().prefix + name;
        entry.is_dir = is_dir;
        if (!is_dir) {
            entry.offset = off_or_next;
            entry.length = len_or_end;
        }
        files_.push_back(entry);
        if (is_dir)
            stack.push_back({len_or_end, entry.name + "/"});
    }
    return true;
}

bool Disc::parse_dol(const uint8_t* dol, uint64_t dol_size, std::string& error) {
    if (dol_size < 0x100) {
        error = "DOL is too small";
        return false;
    }
    sections_.clear();
    text_ranges_.clear();
    const auto add_sections = [&](uint32_t offset_field, uint32_t count) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t off = be32(dol + offset_field + 4 * i);
            const uint32_t addr = be32(dol + offset_field + 0x48 + 4 * i);
            const uint32_t len = be32(dol + offset_field + 0x90 + 4 * i);
            if (len)
                sections_.push_back({off, addr, len});
        }
    };
    add_sections(0x00, 7);  // text sections
    for (const Section& s : sections_) text_ranges_.push_back({s.load_address, s.load_address + s.length});
    add_sections(0x1C, 11); // data sections
    bss_address_ = be32(dol + 0xD8);
    bss_length_ = be32(dol + 0xDC);
    dol_entry_ = be32(dol + 0xE0);
    if (sections_.empty() || dol_entry_ == 0) {
        error = "DOL has no sections or no entry point";
        return false;
    }
    for (const Section& s : sections_) {
        if (uint64_t(s.file_offset) + s.length > dol_size ||
            ram_offset(s.load_address) + s.length > kRamSize) {
            error = "a DOL section lies outside the file or guest RAM";
            return false;
        }
    }
    return true;
}

bool Disc::load_dol_into(uint8_t* ram, std::string& error) const {
    const uint8_t* dol = image_.data() + (is_disc_ ? dol_offset_ : 0);
    // Clear the header bss first, then copy sections: on this title the
    // header bss range overlaps the small-data section, whose file
    // contents the game's own _start runtime expects to copy/clear by
    // linker symbol. Section bytes must win.
    if (bss_length_) {
        const uint32_t off = ram_offset(bss_address_);
        if (off + bss_length_ > kRamSize) {
            error = "DOL bss lies outside guest RAM";
            return false;
        }
        std::memset(ram + off, 0, bss_length_);
    }
    for (const Section& s : sections_)
        std::memcpy(ram + ram_offset(s.load_address), dol + s.file_offset, s.length);
    // The IPL leaves the game id at guest 0x80000000 before jumping to
    // the DOL entry, and the DVD magic at +0x1C; the SDK boot code
    // looks for both there.
    if (is_disc_) {
        std::memcpy(ram, game_id_.data(), 6);
        wr32be(ram + 0x1C, 0xC2339F3Du); // DVD magic
    }
    (void)be16;
    return true;
}

bool Disc::write_boot_info(uint8_t* ram, uint32_t ram_size, uint32_t aram_size, std::string& error) const {
    constexpr uint32_t kBusHz = 162000000u;  // Flipper bus clock
    constexpr uint32_t kCpuHz = 486000000u;  // Gekko clock (3 x bus)
    uint32_t fst_addr = 0x80000000u + ram_size; // no FST (bare DOL): arena runs to the top
    uint32_t arena_hi = fst_addr, bi2_addr = 0;
    uint32_t fst_max = 0;
    if (is_disc_) {
        const uint8_t* b = image_.data();
        const uint32_t fst_offset = be32(b + 0x424), fst_size = be32(b + 0x428);
        fst_max = be32(b + 0x42C);
        if (fst_max < fst_size) fst_max = fst_size;
        if (uint64_t(fst_offset) + fst_size > image_.size() || fst_max > ram_size / 4) {
            error = "disc FST does not fit";
            return false;
        }
        // The FST at the top of RAM (room for the stated maximum, 32-byte
        // aligned), bi2 (the 0x2000 bytes at disc 0x440) just below it, ArenaHi
        // 12 bytes lower than the FST's rule gives, as Harvest Moon's apploader
        // (Sep 16 2003) leaves them. This disc's apploader (Apr 10 2002) gives
        // the same value here: its FST maximum 0x1130 puts both rules at
        // 0x817feec0, what the game reports on the reference ("Arena :
        // 0x80295c80 - 0x817feec0").
        fst_addr = (0x80000000u + ram_size - fst_max) & ~31u;
        arena_hi = (0x80000000u + ram_size - 12u - fst_max) & ~31u;
        std::memcpy(ram + (fst_addr - 0x80000000u), b + fst_offset, fst_size);
        bi2_addr = fst_addr - 0x2000u;
        std::memcpy(ram + (bi2_addr - 0x80000000u), b + 0x440, 0x2000);
        std::memcpy(ram, b, 0x20); // disc header: id, maker, disc number, version, streaming
    }
    wr32be(ram + 0x20, 0x0D15EA5Eu); // booted through the boot ROM
    wr32be(ram + 0x24, 1);           // boot-info version
    wr32be(ram + 0x28, ram_size);    // physical memory size
    wr32be(ram + 0x2C, 0x10000006u); // console type: development hardware (OSReport goes out over the UART)
    wr32be(ram + 0x30, 0);           // ArenaLo: 0 = the SDK uses the end of the DOL
    wr32be(ram + 0x34, arena_hi);    // ArenaHi
    wr32be(ram + 0x38, fst_addr);    // FST location
    wr32be(ram + 0x3C, fst_max);     // FST maximum length
    wr32be(ram + 0xCC, 0);           // video mode: NTSC
    wr32be(ram + 0xD0, aram_size);   // ARAM size
    wr32be(ram + 0xEC, 0x80000000u + ram_size); // top of memory (as the apploader leaves it)
    wr32be(ram + 0xF0, ram_size);    // simulated memory size
    wr32be(ram + 0xF4, bi2_addr);    // bi2 (disc 0x440), 0 for a bare DOL
    wr32be(ram + 0xF8, kBusHz);
    wr32be(ram + 0xFC, kCpuHz);
    return true;
}

void Disc::read_at(uint64_t disc_offset, uint8_t* dst, uint64_t length) const {
    if (disc_offset >= image_.size()) {
        std::memset(dst, 0, static_cast<size_t>(length));
        return;
    }
    const uint64_t avail = std::min<uint64_t>(length, image_.size() - disc_offset);
    std::memcpy(dst, image_.data() + disc_offset, static_cast<size_t>(avail));
    if (avail < length)
        std::memset(dst + avail, 0, static_cast<size_t>(length - avail));
}

} // namespace tnrp
