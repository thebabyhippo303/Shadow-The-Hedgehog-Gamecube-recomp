// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The SMS GC TNRP contributors.
//
// Host-side view of the lifted-module ABI (Nimbus Lifter Kit 07, GameCube
// chain pipeline, module version 3 / CPU state version 4).
//
// This header only declares the field layout the generated code and the
// host must agree on. The layout is pinned to the kit revision recorded in
// PROVENANCE.md, and gc_host.cpp refuses to run a module whose descriptor
// reports a different state size, so a kit upgrade cannot silently
// desynchronise the host.
#ifndef TNRP_GC_CPU_ABI_H
#define TNRP_GC_CPU_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

struct NimbusCPU;
typedef struct NimbusCPU NimbusCPU;
typedef u64 (*NimbusPPCExternalRead)(NimbusCPU* cpu, u32 addr, u8 size);
typedef void (*NimbusPPCExternalWrite)(NimbusCPU* cpu, u32 addr, u64 value, u8 size);
typedef u32 (*NimbusPPCExternalRead32)(NimbusCPU* cpu, u32 addr, u8 resource);
typedef void (*NimbusPPCExternalWrite32)(NimbusCPU* cpu, u32 addr, u32 value, u8 resource);
typedef void* (*NimbusPPCExternalPointer)(NimbusCPU* cpu, u32 addr, u32 size);
typedef void (*NimbusPPCInstructionFallback)(NimbusCPU* cpu, u32 instruction, u32 cia);
typedef bool (*NimbusPPCHostCall)(NimbusCPU* cpu, u32 address);
typedef u32 (*NimbusPPCSPRRead)(NimbusCPU* cpu, u16 spr, u32 cia);
typedef void (*NimbusPPCSPRWrite)(NimbusCPU* cpu, u16 spr, u32 value, u32 cia);
typedef void (*NimbusPPCCacheControl)(NimbusCPU* cpu, u8 operation, u32 ea, u32 cia);

// Field order and types are the ABI. Do not reorder.
struct NimbusCPU {
    u32 gpr[32];
    double fpr[32];
    double ps1[32];
    u32 pc, lr, ctr, cr, xer, fpscr;
    u32 msr, srr0, srr1, dar, dsisr, ear, hid2;
    u64 timebase;
    u32 sr[16];
    u32 gqr[8];
    u32 exception;
    u32 program_exception;
    u32 tlb_last_vps, tlb_last_index, tlb_invalidate_count;
    u32 external_addr, external_value;
    u8 external_rid, external_read_count, external_write_count;
    u32 reserve_addr;
    bool reserve_valid;
    u32 locked_cache_tag[512];
    bool locked_cache_valid[512];
    NimbusPPCExternalRead external_read;
    NimbusPPCExternalWrite external_write;
    NimbusPPCExternalRead32 external_read32;
    NimbusPPCExternalWrite32 external_write32;
    NimbusPPCInstructionFallback instruction_fallback;
    NimbusPPCHostCall host_call;
    void* external_user_data;
    u8* ram;
    u32 ram_size;
    NimbusPPCExternalPointer external_pointer;
    s64 downcount;
    s64 cycle_budget;
    union {
        u8* exram;
        u8* mem2;
    };
    union {
        u32 exram_size;
        u32 mem2_size;
    };
    NimbusPPCSPRRead spr_read;
    NimbusPPCSPRWrite spr_write;
    NimbusPPCCacheControl cache_control;
    u64* ram_write_counter;
};

// Descriptor exported by the lifted module as nimbus_get_module().
typedef struct {
    u32 begin, limit;
} NimbusCodeRange;

typedef struct {
    u32 module_version, state_version, state_bytes;
    char game[8];
    u32 entry;
    int (*execute)(NimbusCPU*, u32);
    void (*restore)(NimbusCPU*);
    const NimbusCodeRange* code;
    u32 code_count;
    const NimbusCodeRange* mutable_code;
    u32 mutable_count;
    const NimbusCodeRange* functions;
    u32 function_count;
    const u64* hashes;
    const void* relocations;
    u32 relocation_count;
} NimbusModule;

// Guest address map (GameCube).
static constexpr u32 kRamBase = 0x80000000u;
static constexpr u32 kRamUncached = 0xC0000000u;
static constexpr u32 kRamSize = 24u << 20;
static constexpr u32 kMmioBase = 0xCC000000u;

// MSR bits used by the host.
static constexpr u32 kMsrEE = 0x00008000u; // external interrupts enabled
static constexpr u32 kMsrFP = 0x00002000u;

#endif // TNRP_GC_CPU_ABI_H
