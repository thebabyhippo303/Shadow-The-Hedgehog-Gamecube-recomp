#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Stage an optimized compilation tree from a Nimbus Lifter ppc/source directory.

Applies three architecture-safe compiler & code-layout optimizations without
mutating the cached lifted source:
  1. Paired-single register-local region lowering (psfast + cg_ps.h), keeping
     guest GPR/FPR/PS1 lanes in host registers across straight-line paired-single
     regions and folding redundant MSR[FP] & GQR checks while using the runtime's
     exact value helpers in nimbus_fp_inline.h (never touches *_orig fallbacks).
  2. Portable ARM64/x86-64 inline-asm FP register constraint in sagas_dc.h
     ("+w" on aarch64, "+x" on x86-64).
  3. Cold fallback section splitting on ELF targets (--split-cold): tags
     `static __attribute__((noinline, cold)) void *_orig` into `.text.unlikely`
     so `-Wl,-z,keep-text-section-prefix` packs hot lifted code contiguously,
     cutting Cortex-A77 / x86-64 L1I cache and iTLB misses.
"""
import argparse
from pathlib import Path
import re
import shutil

CG_PS_H = """\
// SPDX-License-Identifier: GPL-3.0-only
#ifndef CG_PS_H
#define CG_PS_H
static inline __attribute__((always_inline)) int cgps_float_load(CPUState* cpu, u8 i, bool indexed) {
    return NIMBUS_PSQ_LOAD_TYPE(cpu->gqr[i & 7u]) == 0 && (cpu->hid2 & NIMBUS_PPC_HID2_PSE) && (indexed || (cpu->hid2 & NIMBUS_PPC_HID2_LSQE));
}
static inline __attribute__((always_inline)) int cgps_float_store(CPUState* cpu, u8 i, bool indexed) {
    return NIMBUS_PSQ_STORE_TYPE(cpu->gqr[i & 7u]) == 0 && (cpu->hid2 & NIMBUS_PPC_HID2_PSE) && (indexed || (cpu->hid2 & NIMBUS_PPC_HID2_LSQE));
}
#define CGPS_LOADF(cpu, ea) nimbus_psq_f32(nimbus_mem_read32((cpu), (ea)))
#define CGPS_STOREF(cpu, ea, v) nimbus_mem_write32((cpu), (ea), nimbus_psq_store_f32(v))
static inline __attribute__((always_inline)) int cgps_load(CPUState* cpu, u32 ea, bool w, u8 gqr_index, bool indexed, f64* lane0, f64* lane1) {
    const u32 gqr = cpu->gqr[gqr_index & 7u], type = NIMBUS_PSQ_LOAD_TYPE(gqr);
    const u32 ea1 = ea + nimbus_psq_size(type);
    if (NIMBUS_UNLIKELY(!(nimbus_psq_element_fast(cpu, type, ea, indexed) && (w || nimbus_psq_element_fast(cpu, type, ea1, indexed))))) return 0;
    const s32 scale = NIMBUS_PSQ_LOAD_SCALE(gqr);
    *lane0 = nimbus_psq_load_value(cpu, ea, type, scale);
    *lane1 = w ? 1.0 : nimbus_psq_load_value(cpu, ea1, type, scale);
    return 1;
}
static inline __attribute__((always_inline)) int cgps_store(CPUState* cpu, u32 ea, bool w, u8 gqr_index, bool indexed, f64 lane0, f64 lane1) {
    const u32 gqr = cpu->gqr[gqr_index & 7u], type = NIMBUS_PSQ_STORE_TYPE(gqr);
    const u32 ea1 = ea + nimbus_psq_size(type);
    if (NIMBUS_UNLIKELY(!(nimbus_psq_element_fast(cpu, type, ea, indexed) && (w || nimbus_psq_element_fast(cpu, type, ea1, indexed))))) return 0;
    const s32 scale = NIMBUS_PSQ_STORE_SCALE(gqr);
    nimbus_psq_store_value(cpu, ea, type, scale, lane0);
    if (!w) nimbus_psq_store_value(cpu, ea1, type, scale, lane1);
    return 1;
}
#endif
"""

HEAD = re.compile(r'^(static )?(__attribute__\(\([^)]*\)\) )?void ((?:func|loop|hy|nix)_\w+)\(CPUState\* (?:restrict )?ctx\) \{$')
LABEL = re.compile(r'^(label_[0-9A-F_]+|return_dispatch_[0-9A-F]+):$')
INSN = re.compile(r'^    // ([0-9A-F]{8}): (\S+)')
PC = re.compile(r'^\s*ctx->pc = 0x[0-9A-F]+u;$')
REG = re.compile(r'ctx->(gpr|fpr|ps1)\[(\d+)\]')
ASSIGN = re.compile(r'\s*=(?!=)')
COMPOUND = re.compile(r'\s*(\+=|-=|\|=|&=|\^=|<<=|>>=|\*=|/=|%=|\+\+|--)')
COPY = re.compile(r'^\s*((?:ctx->(?:gpr|fpr|ps1)\[\d+\]|r_[GFP]\d+) = (?:ctx->(?:gpr|fpr|ps1)\[\d+\]|r_[GFP]\d+);\s*)+$')
CHECK = re.compile(r'^\s*if \(!ppc_fp_available_inline\(ctx, (0x[0-9A-F]+u)\)\) (.+)$')
PSQ = re.compile(r'^\s*ppc_psq_(load|store)_inline\(ctx, (\d+)u?, ea, (true|false), (\d+)u?, (true|false), (0x[0-9A-F]+u)\);$')
EXC = re.compile(r'^\s*if \(ctx->exception\) (.+)$')
EA = re.compile(r'^\s*u32 ea = (.+);$')
UPD = re.compile(r'^\s*(ctx->gpr\[\d+\]|r_G\d+) = ea;$')
ARITH = re.compile(r'^\s*ppc_(ps_add_op|ps_sub_op|ps_mul_op|ps_muls0|ps_muls1|ps_madd_op|ps_madds0|ps_madds1|ps_sum0|ps_sum1)\(ctx, ([^)]*)\);$')
PURE = {'mem_read8', 'mem_read16', 'mem_read32', 'mem_read64', 'mem_write8', 'mem_write16', 'mem_write32', 'mem_write64',
        'cg_inl_read8', 'cg_inl_read16', 'cg_inl_read32', 'cg_inl_read64', 'cg_inl_write8', 'cg_inl_write16', 'cg_inl_write32',
        'cg_inl_write64', 'cgs_f32_from_bits', 'cgf_f32_from_bits', 'sagas_f32_from_bits', 'bswap16', 'bswap32', 'bswap64',
        'nimbus_ps_f64_from_f32_bits', 'nimbus_ps_f32_bits_from_f64', 'if', 'sizeof', 'u32', 's32', 'u16', 's16', 'u8', 's8', 'u64', 's64', 'f32', 'f64'}
CALLISH = re.compile(r'\b([A-Za-z_]\w*)\s*\(')
OTHER_CTX = re.compile(r'ctx->(?!gpr\[\d+\]|fpr\[\d+\]|ps1\[\d+\]|cr\b|xer\b|lr\b|ctr\b)')
INCLUDE = '#include "nimbus_fp_inline.h"\n#include "cg_ps.h"\n'

RE_RECOMP_ARITH = re.compile(
    r'    \{\n'
    r'        const bool v0 = ppc_fp_available_inline\(ctx, (0x[0-9A-Fa-f]+u)\);\n'
    r'        if \(\(!v0\)\) \{\n'
    r'            ([^\n]+)\n'
    r'        \}\n'
    r'        (ppc_ps_(?:add_op|sub_op|mul_op|muls0|muls1|madd_op|madds0|madds1|sum0|sum1)\([^)]+\);)\n'
    r'    \}'
)
RE_RECOMP_PSQ = re.compile(
    r'    \{\n'
    r'        const bool v0 = ppc_fp_available_inline\(ctx, (0x[0-9A-Fa-f]+u)\);\n'
    r'        if \(\(!v0\)\) \{\n'
    r'            ([^\n]+)\n'
    r'        \}\n'
    r'        const u32 v1 = ([^;]+);\n'
    r'(?:        const u32 v2 = ([^;]+);\n)?'
    r'        ppc_psq_(load|store)_inline\(ctx, (0x[0-9A-Fa-f]+u|\d+u?), (v1|v2), (0x[01]u|true|false), (0x[0-9A-Fa-f]+u|\d+u?), (0x[01]u|true|false), (0x[0-9A-Fa-f]+u)\);\n'
    r'        const u32 (?:v2|v3) = ctx->exception;\n'
    r'        if \(\((?:v2|v3) != 0x0u\)\) \{\n'
    r'            ([^\n]+)\n'
    r'        \}\n'
    r'(?:        (ctx->gpr\[\d+\]|r_G\d+) = (?:v1|v2);\n)?'
    r'    \}'
)


def _nb(b):
    return 'true' if b in ('true', '0x1u', '1', '1u') else 'false'


def _ni(s):
    return str(int(s.rstrip('uU'), 0))


def _norm_fn(lines):
    txt = '\n'.join(lines)
    if 'const bool v0 = ppc_fp_available_inline' not in txt:
        return lines

    def sa(m):
        cia, ret, call = m.group(1), m.group(2).strip(), m.group(3)
        cm = re.match(r'(ppc_ps_\w+)\(ctx,\s*([^)]+)\);', call)
        name, args = cm.group(1), [x.strip() for x in cm.group(2).split(',')]
        na = [_nb(x) if (name == 'ppc_ps_madd_op' and k in (4, 5)) else _ni(x) for k, x in enumerate(args)]
        return f'    if (!ppc_fp_available_inline(ctx, {cia})) {ret}\n    {name}(ctx, {", ".join(na)});'

    def sp(m):
        cia, ret1, v1, v2, kind, reg, avar, w, gq, ix, cia2, ret2, ulhs = m.groups()
        ea = re.sub(r'\bv1\b', f'({v1})', v2) if (avar == 'v2' and v2) else v1
        res = [
            f'    if (!ppc_fp_available_inline(ctx, {cia})) {ret1.strip()}',
            '    {',
            f'        u32 ea = {ea};',
            f'        ppc_psq_{kind}_inline(ctx, {_ni(reg)}u, ea, {_nb(w)}, {_ni(gq)}u, {_nb(ix)}, {cia2});',
            f'        if (ctx->exception) {ret2.strip()}',
        ]
        if ulhs:
            res.append(f'        {ulhs} = ea;')
        res.append('    }')
        return '\n'.join(res)

    return RE_RECOMP_PSQ.sub(sp, RE_RECOMP_ARITH.sub(sa, txt)).split('\n')


def q(kind, n):
    return 'q_%s%s' % ({'gpr': 'G', 'fpr': 'F', 'ps1': 'P'}[kind], n)


class Region:
    def __init__(self):
        self.on = False
        self.held = {}
        self.chk = False
        self.cls = False
        self.fs = False
        self.pc = None
        self.gq = set()
        self.used = set()

    def field(self, name):
        return {'G': 'ctx->gpr', 'F': 'ctx->fpr', 'P': 'ctx->ps1'}[name[2]] + '[%s]' % name[3:]

    def stores(self):
        s = ' '.join('%s = %s;' % (self.field(k), k) for k, d in sorted(self.held.items()) if d)
        if self.cls:
            s += ' ctx->fpscr = nimbus_fp_set_fprf(ctx->fpscr, nimbus_ppc_classify_f32_((f32)q_L));'
        return s.strip()

    def close(self, out):
        if self.on:
            s = self.stores()
            if s:
                out.append('    ' + s)
            if self.pc:
                out.append(self.pc)
        used = self.used
        self.__init__()
        self.used = used

    def need(self, names, out):
        ls = []
        for n in names:
            if n not in self.held:
                self.held[n] = False
                self.used.add(n)
                ls.append('%s = %s;' % (n, self.field(n)))
        if ls:
            out.append('    ' + ' '.join(ls))

    def wrote(self, *names):
        for n in names:
            self.held[n] = True
            self.used.add(n)

    def rename(self, line):
        return REG.sub(lambda m: q(m.group(1), m.group(2)), line)

    def effects(self, lines):
        rd, wr = [], []
        for l in lines:
            for m in REG.finditer(l):
                n = q(m.group(1), m.group(2))
                after = l[m.end():m.end() + 4]
                if COMPOUND.match(after):
                    rd.append(n)
                    wr.append(n)
                else:
                    (wr if ASSIGN.match(after) else rd).append(n)
        return rd, wr


def safe(lines):
    for l in lines:
        if CHECK.match(l):
            continue
        t = l.split('//')[0]
        if re.search(r'\b(return|goto|switch|case)\b', t) or OTHER_CTX.search(t) or '&ctx' in t or '*ctx' in t:
            return False
        if re.search(r'ctx->(gpr|fpr|ps1)\b(?!\[\d+\])', t) or re.search(r'(\+\+|--)\s*ctx->', t):
            return False
        for c in CALLISH.findall(t):
            if c not in PURE:
                return False
    return True


def arith(r, name, args, out):
    a = [x.strip() for x in args.split(',')]
    F, P = (lambda i: 'q_F%s' % i), (lambda i: 'q_P%s' % i)
    d = int(a[0].rstrip('uU'), 0)
    if name in ('ps_add_op', 'ps_sub_op', 'ps_mul_op'):
        x, y = _ni(a[1]), _ni(a[2])
        r.need([F(x), P(x), F(y), P(y)], out)
        call = 'nimbus_fp_%s(%s, %s, %s, %s, &t0, &t1, &c);' % (name[:-3], F(x), P(x), F(y), P(y))
    elif name in ('ps_muls0', 'ps_muls1'):
        x, c = _ni(a[1]), _ni(a[2])
        m = F(c) if name == 'ps_muls0' else P(c)
        r.need([F(x), P(x), m], out)
        call = 'nimbus_fp_ps_muls0(%s, %s, %s, &t0, &t1, &c);' % (F(x), P(x), m)
    elif name in ('ps_madd_op', 'ps_madds0', 'ps_madds1'):
        x, c, b = _ni(a[1]), _ni(a[2]), _ni(a[3])
        if name == 'ps_madd_op':
            c0, c1 = F(c), P(c)
            sub = int(a[4] in ('true', '0x1u', '1', '1u'))
            neg = int(a[5] in ('true', '0x1u', '1', '1u'))
        else:
            c0 = c1 = F(c) if name == 'ps_madds0' else P(c)
            sub = neg = 0
        r.need([F(x), P(x), c0, c1, F(b), P(b)], out)
        if not r.fs:
            out.append('    q_S = ctx->fpscr;')
            r.fs = True
        call = 'nimbus_fp_ps_madd(q_S, %s, %s, %s, %s, %s, %s, %d, %d, &t0, &t1, &c);' % (F(x), P(x), c0, c1, F(b), P(b), sub, neg)
    else:
        x, c, b = _ni(a[1]), _ni(a[2]), _ni(a[3])
        keep = P(c) if name == 'ps_sum0' else F(c)
        r.need([F(x), P(b), keep], out)
        s = 'nimbus_lane2(%s, %s, %s + %s)' % (F(x), P(b), F(x), P(b))
        call = 'nimbus_fp_store_pair_values(%s, %s, &t0, &t1, &c);' % ((s, keep) if name == 'ps_sum0' else (keep, s))
    out.append('    { f64 t0, t1; u32 c; %s %s = t0; %s = t1; q_L = t0; }' % (call, F(d), P(d)))
    r.wrote(F(d), P(d))
    r.cls = True


def psq(r, group, m, out):
    kind, s, w, gq, ix, cia = m.groups()
    ea = next(EA.match(l).group(1) for l in group if EA.match(l))
    exc = next(EXC.match(l).group(1) for l in group if EXC.match(l))
    upd = next((UPD.match(l).group(1) for l in group if UPD.match(l)), None)
    F, P = 'q_F%s' % s, 'q_P%s' % s
    rd, _ = r.effects(['ea ' + ea])
    if kind == 'store':
        rd += [F] + ([] if w == 'true' else [P])
    r.need(rd, out)
    T = 'q_T%s%s%s' % (kind[0], gq, 'x' if ix == 'true' else '')
    if (kind, gq, ix) not in r.gq:
        out.append('    %s = cgps_float_%s(ctx, %s, %s);' % (T, kind, gq, ix))
        r.gq.add((kind, gq, ix))
        r.used.add(T)
    out.append('    {')
    out.append('        u32 ea = %s;' % r.rename(ea))
    st = r.stores()
    if kind == 'load':
        one = '1.0' if w == 'true' else 'CGPS_LOADF(ctx, ea + 4u)'
        out.append('        if (__builtin_expect(%s && !(ea & 3u), 1)) { %s = CGPS_LOADF(ctx, ea); %s = %s; }' % (T, F, P, one))
        out.append('        else if (!cgps_load(ctx, ea, %s, %s, %s, &%s, &%s)) {' % (w, gq, ix, F, P))
        out.append('            %s ctx->pc = %s; nimbus_ppc_psq_load(ctx, %s, ea, %s, %s, %s, %s); %s = ctx->fpr[%s]; %s = ctx->ps1[%s];' % (st, cia, s, w, gq, ix, cia, F, s, P, s))
        r.wrote(F, P)
    else:
        two = '' if w == 'true' else ' CGPS_STOREF(ctx, ea + 4u, %s);' % P
        out.append('        if (__builtin_expect(%s && !(ea & 3u), 1)) { CGPS_STOREF(ctx, ea, %s);%s }' % (T, F, two))
        out.append('        else if (!cgps_store(ctx, ea, %s, %s, %s, %s, %s)) {' % (w, gq, ix, F, '0.0' if w == 'true' else P))
        out.append('            %s ctx->pc = %s; nimbus_ppc_psq_store(ctx, %s, ea, %s, %s, %s, %s);' % (st, cia, s, w, gq, ix, cia))
    out.append('        }')
    out.append('        if (ctx->exception) { %s %s }' % (r.stores(), exc))
    if upd:
        n = r.rename(upd)
        out.append('        %s = ea;' % n)
        if n.startswith('q_'):
            r.wrote(n)
    out.append('    }')


def body(lines):
    lines = _norm_fn(lines)
    txt = '\n'.join(lines)
    if 'ppc_psq_' not in txt and 'ppc_ps_' not in txt:
        return None
    targets = set(re.findall(r'\b((?:label|return_dispatch)_[0-9A-F_]+)\b(?!:)', txt))
    out, r, i, n, sites = [], Region(), 0, len(lines), 0
    while i < n:
        l = lines[i]
        if l == '    switch (ctx->pc) {':
            r.close(out)
            while lines[i] != '    }':
                out.append(lines[i])
                i += 1
            out.append(lines[i])
            i += 1
            continue
        m = LABEL.match(l)
        if m:
            if m.group(1) in targets or m.group(1).startswith('return_dispatch'):
                r.close(out)
                out.append(l)
            i += 1
            continue
        if PC.match(l) and r.on:
            r.pc = l
            i += 1
            continue
        if not INSN.match(l):
            if l.strip() == '':
                out.append(l)
            elif re.match(r'^\s*r_DC -= \d+;$', l):
                out.append(l)
            elif r.on and COPY.match(l):
                rd, wr = r.effects([l])
                r.need(rd, out)
                out.append(r.rename(l))
                r.wrote(*wr)
            else:
                r.close(out)
                out.append(l)
            i += 1
            continue
        j = i + 1
        while j < n and lines[j] != '' and not LABEL.match(lines[j]) and not INSN.match(lines[j]) and not PC.match(lines[j]):
            j += 1
        group = lines[i:j]
        i = j
        chk = next((CHECK.match(x) for x in group if CHECK.match(x)), None)
        pq = next((PSQ.match(x) for x in group if PSQ.match(x)), None)
        ar = next((ARITH.match(x) for x in group if ARITH.match(x)), None)
        if pq or ar:
            r.on = True
        if not r.on or not (pq or ar or safe(group)):
            r.close(out)
            out += group
            continue
        out.append(group[0])
        if chk and not r.chk:
            if r.pc:
                out.append(r.pc)
                r.pc = None
            st = r.stores()
            out.append('    if (!ppc_fp_available_inline(ctx, %s)) { %s %s }' % (chk.group(1), st, chk.group(2)))
            r.chk = True
        if pq:
            psq(r, group, pq, out)
            sites += 1
        elif ar:
            arith(r, ar.group(1), ar.group(2), out)
            sites += 1
        else:
            rest = [x for x in group[1:] if not CHECK.match(x)]
            rd, wr = r.effects(rest)
            r.need(rd, out)
            out += [r.rename(x) for x in rest]
            r.wrote(*wr)
    r.close(out)
    if not sites:
        return None
    decl = []
    fs = sorted(x for x in r.used if x[2] in 'FP')
    gs = sorted(x for x in r.used if x[2] == 'G')
    ts = sorted(x for x in r.used if x[2] == 'T')
    if fs:
        decl.append('f64 ' + ', '.join(fs) + ';')
    if gs:
        decl.append('u32 ' + ', '.join(gs) + ';')
    if ts:
        decl.append('int ' + ', '.join(ts) + ';')
    joined = '\n'.join(out)
    if 'q_L' in joined:
        decl.append('f64 q_L;')
    if 'q_S' in joined:
        decl.append('u32 q_S;')
    return ['    ' + ' '.join(decl)] + out, sites


def transform_func_text(text: str, split_cold: bool):
    ls = text.split('\n')
    out, i, changed, sites = [], 0, 0, 0
    while i < len(ls):
        m = HEAD.match(ls[i])
        if not m or m.group(3).endswith('_orig'):
            line = ls[i]
            if split_cold and '__attribute__((noinline, cold)) void ' in line:
                line = line.replace(
                    '__attribute__((noinline, cold)) void ',
                    '__attribute__((noinline, cold, section(".text.unlikely"))) void ',
                )
            out.append(line)
            i += 1
            continue
        j = i + 1
        while ls[j] != '}':
            j += 1
        b = body(ls[i + 1:j])
        out.append(ls[i])
        if b:
            out += b[0]
            changed += 1
            sites += b[1]
        else:
            out += ls[i + 1:j]
        i = j
    if changed:
        k = next((n for n, x in enumerate(out) if x.startswith('#include')), 0)
        res = '\n'.join(out[:k]) + ('\n' if k else '') + INCLUDE + '\n'.join(out[k:])
        return res, changed, sites, True
    res = '\n'.join(out)
    return res, 0, 0, (res != text)


def stage_tree(orig_src: Path, stage_root: Path, *, split_cold: bool = True, enable_psfast: bool = True):
    """Stage a compilation root at stage_root from orig_src without mutating orig_src."""
    orig_src, stage_root = orig_src.resolve(), stage_root.resolve()
    if not orig_src.is_dir() or orig_src == stage_root or orig_src in stage_root.parents:
        raise ValueError("Use distinct source and output trees with staging outside the source")
    # The CLI can receive any path. Never remove an existing tree here.
    if stage_root.exists() and (not stage_root.is_dir() or any(stage_root.iterdir())):
        raise FileExistsError(f"Choose a new or empty staging directory: {stage_root}")
    stage_root.mkdir(parents=True, exist_ok=True)
    funcs_dir = orig_src / "funcs"
    if not funcs_dir.is_dir():
        return orig_src, {"files": 0, "functions": 0, "sites": 0}

    for entry in orig_src.iterdir():
        if entry.name == "funcs":
            sub = stage_root / "funcs"
            sub.mkdir()
            (sub / "cg_ps.h").write_text(CG_PS_H, encoding="utf-8")
            files = fns = sites = 0
            for child in sorted(entry.iterdir()):
                if child.name == "sagas_dc.h":
                    hdr = child.read_text(encoding="utf-8", errors="surrogateescape")
                    if '__asm__("" : "+x"(z))' in hdr and "NIMBUS_DC_FP_C" not in hdr:
                        hdr = (
                            '#if defined(__aarch64__)\n#define NIMBUS_DC_FP_C "+w"\n'
                            '#else\n#define NIMBUS_DC_FP_C "+x"\n#endif\n'
                            + hdr.replace('__asm__("" : "+x"(z))', '__asm__("" : NIMBUS_DC_FP_C(z))')
                        )
                    (sub / child.name).write_text(hdr, encoding="utf-8", errors="surrogateescape")
                elif child.suffix == ".c" and (enable_psfast or split_cold):
                    raw = child.read_text(encoding="utf-8", errors="surrogateescape")
                    if enable_psfast:
                        new_txt, c_fn, c_st, dirty = transform_func_text(raw, split_cold=split_cold)
                    else:
                        new_txt = raw.replace(
                            '__attribute__((noinline, cold)) void ',
                            '__attribute__((noinline, cold, section(".text.unlikely"))) void ',
                        ) if split_cold else raw
                        c_fn = c_st = 0
                        dirty = (new_txt != raw)
                    if dirty:
                        (sub / child.name).write_text(new_txt, encoding="utf-8", errors="surrogateescape")
                        if c_fn:
                            files += 1
                            fns += c_fn
                            sites += c_st
                    else:
                        shutil.copyfile(child, sub / child.name)
                else:
                    shutil.copyfile(child, sub / child.name)
        elif entry.name == "unity":
            sub = stage_root / "unity"
            sub.mkdir()
            for child in sorted(entry.iterdir()):
                shutil.copyfile(child, sub / child.name)
        else:
            dst = stage_root / entry.name
            if entry.is_dir():
                shutil.copytree(entry, dst)
            else:
                shutil.copyfile(entry, dst)
    return stage_root, {"files": files, "functions": fns, "sites": sites}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("orig_src", type=Path)
    ap.add_argument("stage_root", type=Path)
    ap.add_argument("--no-split-cold", action="store_true")
    ap.add_argument("--no-psfast", action="store_true")
    args = ap.parse_args()
    _, stats = stage_tree(
        args.orig_src,
        args.stage_root,
        split_cold=not args.no_split_cold,
        enable_psfast=not args.no_psfast,
    )
    print(f"psfast: {stats['files']} files, {stats['functions']} functions, {stats['sites']} paired-single statements")


if __name__ == "__main__":
    main()
