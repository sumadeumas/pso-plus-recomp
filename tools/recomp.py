#!/usr/bin/env python3
"""Static recompiler: GameCube PowerPC (Gekko) DOL -> C.

Usage:
  recomp.py --dol disc/files/PsoV3.dol --symbols <symbols.txt> --out gen
            [--hle-dir runtime] [--chunk 450]

Every function in the DOL becomes `void fn_<ADDR>(PPCState *s)`.  Function
boundaries and names come from the decomp's symbols.txt.  Functions for which
the runtime provides a native replacement (HLE_FUNC(name) in --hle-dir) are
not emitted.
"""
import argparse
import glob
import os
import re
import struct
import sys
from bisect import bisect_right


# --------------------------------------------------------------------------
# Input
# --------------------------------------------------------------------------
class Dol:
    def __init__(self, path):
        d = open(path, "rb").read()
        offs = struct.unpack(">18I", d[0x00:0x48])
        addrs = struct.unpack(">18I", d[0x48:0x90])
        sizes = struct.unpack(">18I", d[0x90:0xD8])
        self.bss_addr, self.bss_size, self.entry = struct.unpack(">3I", d[0xD8:0xE4])
        self.text, self.data = [], []
        for i in range(18):
            if sizes[i]:
                sec = (addrs[i], d[offs[i]:offs[i] + sizes[i]])
                (self.text if i < 7 else self.data).append(sec)

    def code_section(self, addr):
        for a, b in self.text:
            if a <= addr < a + len(b):
                return a, b
        return None


SYM_RE = re.compile(r"^(\S+)\s*=\s*(\S+):0x([0-9A-Fa-f]+);\s*//\s*(.*)$")


def read_symbols(path):
    funcs, objs = {}, []
    for line in open(path, encoding="utf-8"):
        m = SYM_RE.match(line.strip())
        if not m:
            continue
        name, sec, addr, attrs = m.group(1), m.group(2), int(m.group(3), 16), m.group(4)
        a = dict(kv.split(":", 1) for kv in attrs.split() if ":" in kv)
        if a.get("type") == "function":
            funcs[addr] = (name, int(a.get("size", "0"), 16))
        else:
            objs.append((name, addr))
    return funcs, objs


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------
def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def mask32(mb, me):
    m1 = 0xFFFFFFFF >> mb
    m2 = (0xFFFFFFFF << (31 - me)) & 0xFFFFFFFF
    return (m1 & m2) if mb <= me else (m1 | m2)


def branch_target(addr, i):
    """Return direct branch target for b/bc, else None."""
    op = i >> 26
    if op == 18:
        li = i & 0x03FFFFFC
        if li & 0x02000000:
            li -= 0x04000000
        return (li if i & 2 else addr + li) & 0xFFFFFFFF
    if op == 16:
        bd = s16(i & 0xFFFC)
        return (bd if i & 2 else addr + bd) & 0xFFFFFFFF
    return None


# ---- general-purpose registers in locals ---------------------------------
# Every guest store goes through the guest-memory pointer, which C lets alias PPCState, so with the
# registers in s->r[] the compiler reloads and re-stores them around nearly every instruction.  Each
# function instead keeps the registers it uses in locals (rN): loaded at entry, written back (the
# ones it assigns) before anything that can see PPCState - a call, the interrupt check, a return -
# and reloaded after it.  Helpers that only touch the condition register, XER or the float registers
# are not such points.  XenonRecomp reports this as its biggest gain.  PSO_RECOMP_LOCALS=0 turns it
# off (to compare on the console).
GPR_LOCALS = os.environ.get("PSO_RECOMP_LOCALS", "1") != "0"
_SAFE_S_CALLS = {"SET_CR_S", "SET_CR_U", "SET_CR0", "SET_CR_F", "CRB_GET", "CRB_SET", "ppc_psq_load",
                 "ppc_psq_store", "ppc_psq_load_p", "ppc_psq_store_p", "ppc_get_cr", "ppc_sraw", "ppc_set_cr", "ppc_get_xer", "ppc_set_xer"}
_GPR = re.compile(r"s->r\[(\d+)\]")
_S_CALL = re.compile(r"\b([A-Za-z_]\w*)\(s[,)]")
_WRITE = re.compile(r"\br(\d+)\s*(?:=(?!=)|\+=|-=|\*=|/=|%=|&=|\|=|\^=|<<=|>>=|\+\+|--)|&r(\d+)\b")


def cache_gprs(body):
    used = sorted({int(n) for line in body for n in _GPR.findall(line)})
    if not used:
        return [], body
    body = [_GPR.sub(r"r\1", line) for line in body]
    written = sorted({int(a or b) for line in body for a, b in _WRITE.findall(line)} & set(used))
    flush = " ".join("s->r[%d] = r%d;" % (n, n) for n in written)
    reload = " ".join("r%d = s->r[%d];" % (n, n) for n in used)

    def call_repl(m):
        return "{ %s %s %s }" % (flush, m.group(0), reload)

    out = []
    for line in body:
        if "s->r[" in line:  # lmw/stmw: registers by index
            out.append("    { %s %s %s }" % (flush, line.strip(), reload))
            continue
        names = {m.group(1) for m in _S_CALL.finditer(line)} - _SAFE_S_CALLS
        for name in sorted(names, key=len, reverse=True):
            line = re.sub(r"\b%s\(s[,)][^;]*;" % re.escape(name), call_repl, line)
        if re.search(r"\breturn;", line):
            line = re.sub(r"\breturn;", "{ %s return; }" % flush, line)
        out.append(line)
    out.append("    %s" % flush)  # falling off the end
    decls = ["    u32 %s;" % ", ".join("r%d = s->r[%d]" % (n, n) for n in used)]
    return decls, out


# ---- float registers in locals ---------------------------------------------
# The same for the float registers: F_n is s->f[n] (as a double; the raw-bits view s->f[n].u becomes
# F2U/U2F of it) and P_n is s->ps1[n], the second half of a paired single.  The movie decoder's inverse
# DCT is almost entirely paired-single arithmetic, and with the registers in PPCState every byte
# store to guest memory forces the compiler to reload all of them.  PSO_RECOMP_FLOCALS=0 turns it off.
FPR_LOCALS = os.environ.get("PSO_RECOMP_FLOCALS", "1") != "0"
_FPR_SAFE = (_SAFE_S_CALLS - {"ppc_psq_load", "ppc_psq_store"}) | {"ppc_psq_load_p", "ppc_psq_store_p"}
_FPR_ANY = re.compile(r"s->(?:f|ps1)\[(\d+)\]")
_FWRITE = re.compile(r"\b([FP])_(\d+)\s*(?:=(?!=)|\+=|-=|\*=|/=)|&([FP])_(\d+)\b")


_PSQ_REG = re.compile(r"ppc_psq_(?:load|store)\(s, (\d+), ")


def cache_fprs(body):
    # registers named directly, and those only loaded/stored by paired-single loads/stores (lines with no
    # other float register: missing these turned every such load into a write-back-and-reload of all)
    used = sorted({int(n) for line in body for n in _FPR_ANY.findall(line)} |
                  {int(n) for line in body for n in _PSQ_REG.findall(line)})
    if not used:
        return [], body
    out0 = []
    for line in body:
        line = re.sub(r"ppc_psq_load\(s, (\d+), ", r"ppc_psq_load_p(s, &F_\1, &P_\1, ", line)
        line = re.sub(r"ppc_psq_store\(s, (\d+), ", r"ppc_psq_store_p(s, F_\1, P_\1, ", line)
        if "s->f[" in line or "s->ps1[" in line:
            line = re.sub(r"s->f\[(\d+)\]\.u = ([^;]*);", r"F_\1 = U2F(\2);", line)
            line = re.sub(r"s->f\[(\d+)\]\.u\b", r"F2U(F_\1)", line)
            line = re.sub(r"s->f\[(\d+)\]\.d\b", r"F_\1", line)
            line = re.sub(r"s->ps1\[(\d+)\]", r"P_\1", line)
        out0.append(line)
    if any(re.search(r"s->(?:f|ps1)\[", l) for l in out0):
        return [], body  # a form this pass does not know: leave the function alone
    written = set()
    for line in out0:
        for a, b, c, d in _FWRITE.findall(line):
            written.add((a or c, int(b or d)))
    fl = []
    for n in used:
        if ("F", n) in written: fl.append("s->f[%d].d = F_%d;" % (n, n))
        if ("P", n) in written: fl.append("s->ps1[%d] = P_%d;" % (n, n))
    flush = " ".join(fl)
    reload = " ".join("F_%d = s->f[%d].d; P_%d = s->ps1[%d];" % (n, n, n, n) for n in used)

    def call_repl(m):
        return "{ %s %s %s }" % (flush, m.group(0), reload)

    out = []
    for line in out0:
        names = {m.group(1) for m in _S_CALL.finditer(line)} - _FPR_SAFE
        for name in sorted(names, key=len, reverse=True):
            line = re.sub(r"\b%s\(s[,)][^;]*;" % re.escape(name), call_repl, line)
        if re.search(r"\breturn;", line):
            line = re.sub(r"\breturn;", "{ %s return; }" % flush, line)
        out.append(line)
    out.append("    %s" % flush)
    decls = ["    double %s;" % ", ".join("F_%d = s->f[%d].d, P_%d = s->ps1[%d]" % (n, n, n, n) for n in used)]
    return decls, out


def is_uncond_end(i):
    """Instruction never falls through."""
    op = i >> 26
    if op == 18 and not (i & 1):
        return True
    if op == 19 and not (i & 1):
        xo = (i >> 1) & 0x3FF
        bo = (i >> 21) & 31
        if xo in (16, 528) and (bo & 0x14) == 0x14:
            return True
        if xo == 50:
            return True
    return False


def R(n):
    return "s->r[%d]" % n


def F(n):
    return "s->f[%d].d" % n


def FU(n):
    return "s->f[%d].u" % n


def P(n):
    return "s->ps1[%d]" % n


def hx(v):
    return "0x%Xu" % (v & 0xFFFFFFFF)


def simm_c(v):
    return "(u32)%d" % v if v < 0 else "%du" % v


# --------------------------------------------------------------------------
# Translator
# --------------------------------------------------------------------------
class Translator:
    def __init__(self, dol, entries, names, data_refs):
        self.dol = dol
        self.entries = entries          # set of chunk entry addresses
        self.names = names
        self.data_refs = data_refs
        self.unimpl = {}

    # ---- naming / address hooks (overridden for relocatable modules) -----
    imm_reloc = {}      # insn address -> C expression for its 16-bit immediate
    call_override = {}  # insn address -> absolute branch target
    inline_calls = {}   # call target -> [(addr, insn)]: register save/restore helpers copied into the caller

    def back(self):
        """After a call returns: the sampling profiler reads s->pc, which the callee left at its own
        address; without this, everything after a call was charged to the last function called."""
        return " PPC_ENTER(%s);" % self.addr_c(self.fstart)

    def inline_call(self, nxt, tgt):
        cur = self.cur
        body = " ".join(self.insn(a, w) for a, w in self.inline_calls[tgt])
        self.cur = cur
        return "{ s->lr = %s; %s }" % (self.addr_c(nxt), body)

    def fn(self, a):
        return "fn_%08X" % a

    def addr_c(self, a):
        return hx(a)

    def switch_c(self):
        return "s->ctr"

    def case_c(self, a):
        return hx(a)

    # ---- control flow helpers -------------------------------------------
    def jump(self, tgt):
        if self.fstart <= tgt < self.fend:
            self.labels.add(tgt)
            if tgt <= self.cur:
                # Loop back-edge: a point where pending interrupts are delivered.  Written out (not
                # PPC_POLL) so that the register write-back the locals passes put around rt_poll only
                # happens when an interrupt is pending, not on every iteration.
                return ("{ if (PPC_UNLIKELY(g_irq_pending) && (s->msr & 0x8000u)) { rt_poll(s); } goto L_%08X; }"
                        % tgt)
            return "goto L_%08X;" % tgt
        if tgt in self.entries:
            return "{ %s(s); return; }" % self.fn(tgt)
        return "{ ppc_bad_branch(s, %s); return; }" % hx(tgt)

    def cond(self, bo, bi):
        parts = []
        if not bo & 4:
            parts.append("(--s->ctr %s 0)" % ("==" if bo & 2 else "!="))
        if not bo & 16:
            t = "(s->cr[%d] & %d)" % (bi >> 2, 8 >> (bi & 3))
            parts.append(t if bo & 8 else "!" + t)
        return " && ".join(parts)

    def rc(self, i, reg):
        return " SET_CR0(s, %s);" % R(reg) if i & 1 else ""

    def unimpl_insn(self, addr, i, what):
        self.unimpl[what] = self.unimpl.get(what, 0) + 1
        return "ppc_unimpl(s, %s, %s); /* %s */" % (hx(addr), hx(i), what)

    # ---- one instruction -------------------------------------------------
    def insn(self, addr, i):
        self.cur = addr
        op = i >> 26
        D = (i >> 21) & 31
        A = (i >> 16) & 31
        B = (i >> 11) & 31
        C = (i >> 6) & 31
        simm = s16(i & 0xFFFF)
        uimm = i & 0xFFFF
        nxt = addr + 4
        sS, sU, sH = simm_c(simm), hx(uimm), hx(uimm << 16)
        if addr in self.imm_reloc:
            v = self.imm_reloc[addr]
            if op not in (14, 15, 24, 25, 12, 13) and not (32 <= op <= 55):
                raise SystemExit("relocated immediate on unsupported opcode %d at %08X" % (op, addr))
            sS, sU, sH = "(u32)(s32)(s16)(%s)" % v, "(u32)(%s)" % v, "((u32)(%s) << 16)" % v
        ea_d = ("%s + %s" % (R(A), sS)) if A else sS
        ea_x = ("%s + %s" % (R(A), R(B))) if A else R(B)

        # ---- integer immediates ----
        if op == 14:
            return "%s = %s;" % (R(D), ("%s + %s" % (R(A), sS)) if A else sS)
        if op == 15:
            return "%s = %s;" % (R(D), ("%s + %s" % (R(A), sH)) if A else sH)
        if op in (12, 13):
            c = "{ u32 a = %s; u32 t = a + %s; s->xer_ca = t < a; %s = t; }" % (R(A), sS, R(D))
            if op == 13:
                c += " SET_CR0(s, %s);" % R(D)
            return c
        if op == 8:
            return "{ u32 a = %s; s->xer_ca = %s >= a; %s = %s - a; }" % (R(A), simm_c(simm), R(D), simm_c(simm))
        if op == 7:
            return "%s = (u32)((s32)%s * %d);" % (R(D), R(A), simm)
        if op == 24:
            if i == 0x60000000:
                return ";"
            return "%s = %s | %s;" % (R(A), R(D), sU)
        if op == 25:
            return "%s = %s | %s;" % (R(A), R(D), sH)
        if op == 26:
            return "%s = %s ^ %s;" % (R(A), R(D), hx(uimm))
        if op == 27:
            return "%s = %s ^ %s;" % (R(A), R(D), hx(uimm << 16))
        if op == 28:
            return "%s = %s & %s; SET_CR0(s, %s);" % (R(A), R(D), hx(uimm), R(A))
        if op == 29:
            return "%s = %s & %s; SET_CR0(s, %s);" % (R(A), R(D), hx(uimm << 16), R(A))
        if op == 11:
            return "SET_CR_S(s, %d, (s32)%s, %d);" % (D >> 2, R(A), simm)
        if op == 10:
            return "SET_CR_U(s, %d, %s, %s);" % (D >> 2, R(A), hx(uimm))
        if op == 21:
            m = mask32(C, (i >> 1) & 31)
            return "%s = ROTL32(%s, %d) & %s;%s" % (R(A), R(D), B, hx(m), self.rc(i, A))
        if op == 20:
            m = mask32(C, (i >> 1) & 31)
            return "%s = (ROTL32(%s, %d) & %s) | (%s & %s);%s" % (
                R(A), R(D), B, hx(m), R(A), hx(~m), self.rc(i, A))
        if op == 23:
            m = mask32(C, (i >> 1) & 31)
            return "%s = ROTL32(%s, %s & 31) & %s;%s" % (R(A), R(D), R(B), hx(m), self.rc(i, A))

        # ---- branches ----
        if op == 18:
            tgt = self.call_override.get(addr, branch_target(addr, i))
            if i & 1:
                if tgt in self.inline_calls:
                    return self.inline_call(nxt, tgt)
                if tgt in self.entries:
                    return "s->lr = %s; %s(s);%s" % (self.addr_c(nxt), self.fn(tgt), self.back())
                return "s->lr = %s; ppc_call(s, %s);%s" % (self.addr_c(nxt), self.addr_c(tgt), self.back())
            return self.jump(tgt)
        if op == 16:
            tgt = branch_target(addr, i)
            c = self.cond(D, A)
            if i & 1:
                body = "{ s->lr = %s; ppc_call(s, %s);%s }" % (self.addr_c(nxt), self.addr_c(tgt), self.back())
            else:
                body = self.jump(tgt)
            return "if (%s) %s" % (c, body) if c else body
        if op == 19:
            xo = (i >> 1) & 0x3FF
            if xo == 16:   # bclr
                c = self.cond(D, A)
                if i & 1:
                    body = "{ u32 t = s->lr; s->lr = %s; ppc_call(s, t);%s }" % (self.addr_c(nxt), self.back())
                else:
                    body = "return;"
                return "if (%s) %s" % (c, body) if c else body
            if xo == 528:  # bcctr
                c = self.cond(D | 4, A)
                if i & 1:
                    body = "{ s->lr = %s; ppc_call(s, s->ctr);%s }" % (self.addr_c(nxt), self.back())
                else:
                    cases = [a for a in self.local_refs]
                    if cases:
                        for a in cases:
                            self.labels.add(a)
                        body = "switch (%s) { %s default: ppc_call(s, s->ctr); return; }" % (self.switch_c(), " ".join(
                            "case %s: goto L_%08X;" % (self.case_c(a), a) for a in cases))
                    else:
                        body = "{ ppc_call(s, s->ctr); return; }"
                return "if (%s) %s" % (c, body) if c else body
            if xo == 0:
                return "s->cr[%d] = s->cr[%d];" % (D >> 2, A >> 2)
            crops = {257: "a & b", 449: "a | b", 193: "a ^ b", 225: "!(a & b)", 33: "!(a | b)",
                     289: "!(a ^ b)", 129: "a & !b", 417: "a | !b"}
            if xo in crops:
                return "{ u32 a = CRB_GET(s, %d), b = CRB_GET(s, %d); CRB_SET(s, %d, %s); }" % (A, B, D, crops[xo])
            if xo == 150:
                return ";"
            return self.unimpl_insn(addr, i, "op19_%d" % xo)

        # ---- loads / stores (displacement) ----
        ld = {32: ("RD32(%s)", 0), 33: ("RD32(%s)", 1), 34: ("RD8(%s)", 0), 35: ("RD8(%s)", 1),
              40: ("RD16(%s)", 0), 41: ("RD16(%s)", 1), 42: ("(u32)(s32)(s16)RD16(%s)", 0),
              43: ("(u32)(s32)(s16)RD16(%s)", 1)}
        st = {36: ("WR32", 0), 37: ("WR32", 1), 38: ("WR8", 0), 39: ("WR8", 1), 44: ("WR16", 0), 45: ("WR16", 1)}
        if op in ld:
            e, upd = ld[op]
            if upd:
                return "{ u32 ea = %s; %s = %s; %s = ea; }" % (ea_d, R(D), e % "ea", R(A))
            return "%s = %s;" % (R(D), e % ea_d)
        if op in st:
            f, upd = st[op]
            if upd:
                return "{ u32 ea = %s; %s(ea, %s); %s = ea; }" % (ea_d, f, R(D), R(A))
            return "%s(%s, %s);" % (f, ea_d, R(D))
        if op == 46:
            return "{ u32 ea = %s; int n; for (n = %d; n < 32; n++, ea += 4) s->r[n] = RD32(ea); }" % (ea_d, D)
        if op == 47:
            return "{ u32 ea = %s; int n; for (n = %d; n < 32; n++, ea += 4) WR32(ea, s->r[n]); }" % (ea_d, D)
        if op in (48, 49):
            u = "%s = ea; " % R(A) if op == 49 else ""
            return "{ u32 ea = %s; double t = (double)RDF32(ea); %s = t; %s = t; %s}" % (ea_d, F(D), P(D), u)
        if op in (50, 51):
            u = "%s = ea; " % R(A) if op == 51 else ""
            return "{ u32 ea = %s; %s = RD64(ea); %s}" % (ea_d, FU(D), u)
        if op in (52, 53):
            u = "%s = ea; " % R(A) if op == 53 else ""
            return "{ u32 ea = %s; WRF32(ea, (float)%s); %s}" % (ea_d, F(D), u)
        if op in (54, 55):
            u = "%s = ea; " % R(A) if op == 55 else ""
            return "{ u32 ea = %s; WR64(ea, %s); %s}" % (ea_d, FU(D), u)

        # ---- paired-single quantized load/store ----
        if op in (56, 57, 60, 61):
            d12 = i & 0xFFF
            if d12 & 0x800:
                d12 -= 0x1000
            w = (i >> 15) & 1
            g = (i >> 12) & 7
            ea = ("%s + %s" % (R(A), simm_c(d12))) if A else simm_c(d12)
            u = "%s = ea; " % R(A) if op in (57, 61) else ""
            fn = "ppc_psq_load" if op < 60 else "ppc_psq_store"
            return "{ u32 ea = %s; %s(s, %d, ea, %d, %d); %s}" % (ea, fn, D, w, g, u)

        if op == 31:
            return self.op31(addr, i, D, A, B, ea_x)
        if op == 59:
            return self.op59(addr, i, D, A, B, C)
        if op == 63:
            return self.op63(addr, i, D, A, B, C)
        if op == 4:
            return self.op4(addr, i, D, A, B, C)
        if op == 3:
            return ";  /* twi */"
        if op == 17:
            return ";  /* sc: the SDK's system call handler only synchronises caches */"
        return self.unimpl_insn(addr, i, "op%d" % op)

    def op31(self, addr, i, D, A, B, ea_x):
        xo = (i >> 1) & 0x3FF
        xo9 = xo & 0x1FF
        rc = lambda reg: self.rc(i, reg)
        logic = {28: "%s & %s", 60: "%s & ~%s", 444: "%s | %s", 412: "%s | ~%s", 316: "%s ^ %s",
                 124: "~(%s | %s)", 476: "~(%s & %s)", 284: "~(%s ^ %s)"}
        if xo in logic:
            return "%s = %s;%s" % (R(A), logic[xo] % (R(D), R(B)), rc(A))
        if xo == 0:
            return "SET_CR_S(s, %d, (s32)%s, (s32)%s);" % (D >> 2, R(A), R(B))
        if xo == 32:
            return "SET_CR_U(s, %d, %s, %s);" % (D >> 2, R(A), R(B))
        if xo == 24:
            return "{ u32 n = %s & 63; %s = n > 31 ? 0 : %s << n; }%s" % (R(B), R(A), R(D), rc(A))
        if xo == 536:
            return "{ u32 n = %s & 63; %s = n > 31 ? 0 : %s >> n; }%s" % (R(B), R(A), R(D), rc(A))
        if xo == 792:
            return "%s = ppc_sraw(s, %s, %s);%s" % (R(A), R(D), R(B), rc(A))
        if xo == 824:
            if B == 0:
                return "%s = %s; s->xer_ca = 0;%s" % (R(A), R(D), rc(A))
            return "{ s32 a = (s32)%s; s->xer_ca = (a < 0) && (a & %s); %s = (u32)(a >> %d); }%s" % (
                R(D), hx((1 << B) - 1), R(A), B, rc(A))
        if xo == 26:
            return "%s = ppc_cntlzw(%s);%s" % (R(A), R(D), rc(A))
        if xo == 954:
            return "%s = (u32)(s32)(s8)%s;%s" % (R(A), R(D), rc(A))
        if xo == 922:
            return "%s = (u32)(s32)(s16)%s;%s" % (R(A), R(D), rc(A))

        ldx = {23: ("RD32(ea)", 0), 55: ("RD32(ea)", 1), 87: ("RD8(ea)", 0), 119: ("RD8(ea)", 1),
               279: ("RD16(ea)", 0), 311: ("RD16(ea)", 1), 343: ("(u32)(s32)(s16)RD16(ea)", 0),
               375: ("(u32)(s32)(s16)RD16(ea)", 1), 534: ("BSWAP32(RD32(ea))", 0), 790: ("BSWAP16(RD16(ea))", 0)}
        if xo in ldx:
            e, upd = ldx[xo]
            return "{ u32 ea = %s; %s = %s; %s}" % (ea_x, R(D), e, ("%s = ea; " % R(A)) if upd else "")
        stx = {151: ("WR32(ea, %s)", 0), 183: ("WR32(ea, %s)", 1), 215: ("WR8(ea, %s)", 0), 247: ("WR8(ea, %s)", 1),
               407: ("WR16(ea, %s)", 0), 439: ("WR16(ea, %s)", 1), 662: ("WR32(ea, BSWAP32(%s))", 0),
               918: ("WR16(ea, BSWAP16((u16)%s))", 0)}
        if xo in stx:
            e, upd = stx[xo]
            return "{ u32 ea = %s; %s; %s}" % (ea_x, e % R(D), ("%s = ea; " % R(A)) if upd else "")
        if xo in (535, 567):
            u = "%s = ea; " % R(A) if xo == 567 else ""
            return "{ u32 ea = %s; double t = (double)RDF32(ea); %s = t; %s = t; %s}" % (ea_x, F(D), P(D), u)
        if xo in (599, 631):
            u = "%s = ea; " % R(A) if xo == 631 else ""
            return "{ u32 ea = %s; %s = RD64(ea); %s}" % (ea_x, FU(D), u)
        if xo in (663, 695):
            u = "%s = ea; " % R(A) if xo == 695 else ""
            return "{ u32 ea = %s; WRF32(ea, (float)%s); %s}" % (ea_x, F(D), u)
        if xo in (727, 759):
            u = "%s = ea; " % R(A) if xo == 759 else ""
            return "{ u32 ea = %s; WR64(ea, %s); %s}" % (ea_x, FU(D), u)
        if xo == 983:
            return "WR32(%s, (u32)%s);" % (ea_x, FU(D))

        if xo == 339 or xo == 467:
            spr = A | (B << 5)
            if xo == 339:
                if spr == 8:
                    return "%s = s->lr;" % R(D)
                if spr == 9:
                    return "%s = s->ctr;" % R(D)
                if spr == 1:
                    return "%s = ppc_get_xer(s);" % R(D)
                return "%s = s->spr[%d];" % (R(D), spr)
            if spr == 8:
                return "s->lr = %s;" % R(D)
            if spr == 9:
                return "s->ctr = %s;" % R(D)
            if spr == 1:
                return "ppc_set_xer(s, %s);" % R(D)
            return "s->spr[%d] = %s;" % (spr, R(D))
        if xo == 371:
            return "%s = ppc_timebase(%d);" % (R(D), 1 if (A | (B << 5)) == 269 else 0)
        if xo == 19:
            return "%s = ppc_get_cr(s);" % R(D)
        if xo == 144:
            return "ppc_set_cr(s, %s, %s);" % (R(D), hx((i >> 12) & 0xFF))
        if xo == 83:
            return "%s = s->msr;" % R(D)
        if xo == 146:
            return "s->msr = %s;" % R(D)
        if xo == 1014:
            return "ppc_dcbz(%s);" % ea_x
        if xo in (86, 54, 278, 246, 470, 982, 598, 854, 306, 566, 4):
            return ";  /* cache/sync/trap */"
        if xo == 595:
            return "%s = s->sr[%d];" % (R(D), A & 15)
        if xo == 210:
            return "s->sr[%d] = %s;" % (A & 15, R(D))
        if xo == 597:  # lswi
            return "ppc_lswi(s, %d, %s, %d);" % (D, R(A) if A else "0", B or 32)
        if xo == 725:  # stswi
            return "ppc_stswi(s, %d, %s, %d);" % (D, R(A) if A else "0", B or 32)
        if xo == 512:  # mcrxr
            return "s->cr[%d] = (u8)((s->xer_so << 3) | (s->xer_ov << 2) | (s->xer_ca << 1)); s->xer_so = s->xer_ov = s->xer_ca = 0;" % (D >> 2)

        # arithmetic (OE ignored)
        a, b, d = R(A), R(B), R(D)
        ar = {
            266: "%s = %s + %s;" % (d, a, b),
            40: "%s = %s - %s;" % (d, b, a),
            104: "%s = (u32)-(s32)%s;" % (d, a),
            235: "%s = (u32)((s32)%s * (s32)%s);" % (d, a, b),
            75: "%s = (u32)(((s64)(s32)%s * (s64)(s32)%s) >> 32);" % (d, a, b),
            11: "%s = (u32)(((u64)%s * (u64)%s) >> 32);" % (d, a, b),
            491: "%s = ppc_divw(%s, %s);" % (d, a, b),
            459: "%s = ppc_divwu(%s, %s);" % (d, a, b),
            10: "{ u32 a = %s; u32 t = a + %s; s->xer_ca = t < a; %s = t; }" % (a, b, d),
            8: "{ u32 a = %s, b = %s; s->xer_ca = b >= a; %s = b - a; }" % (a, b, d),
            138: "{ u64 t = (u64)%s + %s + s->xer_ca; s->xer_ca = (u8)(t >> 32); %s = (u32)t; }" % (a, b, d),
            136: "{ u64 t = (u64)(u32)~%s + %s + s->xer_ca; s->xer_ca = (u8)(t >> 32); %s = (u32)t; }" % (a, b, d),
            202: "{ u64 t = (u64)%s + s->xer_ca; s->xer_ca = (u8)(t >> 32); %s = (u32)t; }" % (a, d),
            200: "{ u64 t = (u64)(u32)~%s + s->xer_ca; s->xer_ca = (u8)(t >> 32); %s = (u32)t; }" % (a, d),
            234: "{ u64 t = (u64)%s + 0xFFFFFFFFu + s->xer_ca; s->xer_ca = (u8)(t >> 32); %s = (u32)t; }" % (a, d),
            232: "{ u64 t = (u64)(u32)~%s + 0xFFFFFFFFu + s->xer_ca; s->xer_ca = (u8)(t >> 32); %s = (u32)t; }" % (a, d),
        }
        if xo9 in ar and (xo == xo9 or xo == xo9 + 512):
            return ar[xo9] + rc(D)
        return self.unimpl_insn(addr, i, "op31_%d" % xo)

    def fs(self, D, expr):
        return "{ double t = (double)(float)(%s); %s = t; %s = t; }" % (expr, F(D), P(D))

    def op59(self, addr, i, D, A, B, C):
        xo = (i >> 1) & 31
        a, b, c = F(A), F(B), F(C)
        e = {18: "%s / %s" % (a, b), 20: "%s - %s" % (a, b), 21: "%s + %s" % (a, b), 25: "%s * %s" % (a, c),
             24: "1.0 / %s" % b, 28: "PPC_FMSUB(%s, %s, %s)" % (a, c, b), 29: "PPC_FMADD(%s, %s, %s)" % (a, c, b),
             30: "-PPC_FMSUB(%s, %s, %s)" % (a, c, b), 31: "-PPC_FMADD(%s, %s, %s)" % (a, c, b)}
        if xo in e:
            return self.fs(D, e[xo])
        return self.unimpl_insn(addr, i, "op59_%d" % xo)

    def op63(self, addr, i, D, A, B, C):
        xo5 = (i >> 1) & 31
        xo = (i >> 1) & 0x3FF
        a, b, c, d = F(A), F(B), F(C), F(D)
        e = {18: "%s / %s" % (a, b), 20: "%s - %s" % (a, b), 21: "%s + %s" % (a, b), 25: "%s * %s" % (a, c),
             23: "(%s >= 0.0) ? %s : %s" % (a, c, b), 26: "1.0 / sqrt(%s)" % b,
             28: "PPC_FMSUB(%s, %s, %s)" % (a, c, b), 29: "PPC_FMADD(%s, %s, %s)" % (a, c, b),
             30: "-PPC_FMSUB(%s, %s, %s)" % (a, c, b), 31: "-PPC_FMADD(%s, %s, %s)" % (a, c, b)}
        if xo5 in e:
            return "%s = %s;" % (d, e[xo5])
        if xo in (0, 32):
            return "SET_CR_F(s, %d, %s, %s);" % (D >> 2, a, b)
        if xo == 12:
            return self.fs(D, b)
        if xo == 14:
            return "%s = (u64)(u32)ppc_fctiw(%s);" % (FU(D), b)
        if xo == 15:
            return "%s = (u64)(u32)ppc_fctiwz(%s);" % (FU(D), b)
        if xo == 40:
            return "%s = -%s;" % (d, b)
        if xo == 72:
            return "%s = %s;" % (FU(D), FU(B))
        if xo == 136:
            return "%s = -fabs(%s);" % (d, b)
        if xo == 264:
            return "%s = fabs(%s);" % (d, b)
        if xo == 583:
            return "%s = (u64)s->fpscr;" % FU(D)
        if xo == 711:
            return "s->fpscr = (u32)%s;" % FU(B)
        if xo == 70:
            return "s->fpscr &= ~%s;" % hx(0x80000000 >> D)
        if xo == 38:
            return "s->fpscr |= %s;" % hx(0x80000000 >> D)
        if xo == 134:
            sh = 28 - 4 * (D >> 2)
            return "s->fpscr = (s->fpscr & ~%s) | %s;" % (hx(0xF << sh), hx(((i >> 12) & 0xF) << sh))
        return self.unimpl_insn(addr, i, "op63_%d" % xo)

    def op4(self, addr, i, D, A, B, C):
        xo5 = (i >> 1) & 31
        xo6 = (i >> 1) & 63
        xo = (i >> 1) & 0x3FF
        pre = "{ double a0 = %s, a1 = %s, b0 = %s, b1 = %s, c0 = %s, c1 = %s; " % (F(A), P(A), F(B), P(B), F(C), P(C))
        post = " (void)a0; (void)a1; (void)b0; (void)b1; (void)c0; (void)c1; }"

        def ps(e0, e1):
            return pre + "%s = (double)(float)(%s); %s = (double)(float)(%s);" % (F(D), e0, P(D), e1) + post

        if xo6 in (6, 7, 38, 39):
            w = (i >> 10) & 1
            g = (i >> 7) & 7
            ea = ("%s + %s" % (R(A), R(B))) if A else R(B)
            u = "%s = ea; " % R(A) if xo6 in (38, 39) else ""
            fn = "ppc_psq_load" if xo6 in (6, 38) else "ppc_psq_store"
            return "{ u32 ea = %s; %s(s, %d, ea, %d, %d); %s}" % (ea, fn, D, w, g, u)
        t5 = {18: ("a0 / b0", "a1 / b1"), 20: ("a0 - b0", "a1 - b1"), 21: ("a0 + b0", "a1 + b1"),
              23: ("(a0 >= 0.0) ? c0 : b0", "(a1 >= 0.0) ? c1 : b1"), 24: ("1.0 / b0", "1.0 / b1"),
              25: ("a0 * c0", "a1 * c1"), 26: ("1.0 / sqrt(b0)", "1.0 / sqrt(b1)"),
              28: ("a0 * c0 - b0", "a1 * c1 - b1"), 29: ("a0 * c0 + b0", "a1 * c1 + b1"),
              30: ("-(a0 * c0 - b0)", "-(a1 * c1 - b1)"), 31: ("-(a0 * c0 + b0)", "-(a1 * c1 + b1)"),
              10: ("a0 + b1", "c1"), 11: ("c0", "a0 + b1"), 12: ("a0 * c0", "a1 * c0"),
              13: ("a0 * c1", "a1 * c1"), 14: ("a0 * c0 + b0", "a1 * c0 + b1"),
              15: ("a0 * c1 + b0", "a1 * c1 + b1")}
        if xo5 in t5:
            return ps(*t5[xo5])
        t10 = {40: ("-b0", "-b1"), 72: ("b0", "b1"), 136: ("-fabs(b0)", "-fabs(b1)"), 264: ("fabs(b0)", "fabs(b1)"),
               528: ("a0", "b0"), 560: ("a0", "b1"), 592: ("a1", "b0"), 624: ("a1", "b1")}
        if xo in t10:
            return ps(*t10[xo])
        if xo in (0, 32):
            return "SET_CR_F(s, %d, %s, %s);" % (D >> 2, F(A), F(B))
        if xo in (64, 96):
            return "SET_CR_F(s, %d, %s, %s);" % (D >> 2, P(A), P(B))
        if xo == 1014:
            ea = ("%s + %s" % (R(A), R(B))) if A else R(B)
            return "ppc_dcbz(%s);" % ea
        return self.unimpl_insn(addr, i, "op4_%d" % xo)

    # ---- one function ----------------------------------------------------
    def function(self, start, end, code, base):
        self.fstart, self.fend = start, end
        self.labels = set()
        self.local_refs = sorted(a for a in self.data_refs_in(start, end))
        lines = []
        last = 0
        for addr in range(start, end, 4):
            (i,) = struct.unpack_from(">I", code, addr - base)
            last = i
            lines.append((addr, self.insn(addr, i)))
        body = []
        for addr, text in lines:
            if addr in self.labels:
                body.append("L_%08X:" % addr)
            body.append("    " + text)
        if not is_uncond_end(last):
            if end in self.entries:
                body.append("    %s(s);" % self.fn(end))
            else:
                body.append("    ppc_bad_branch(s, %s);" % hx(end))
        fdecls, body = cache_fprs(body) if FPR_LOCALS else ([], body)
        decls, body = cache_gprs(body) if GPR_LOCALS else ([], body)
        decls = decls + fdecls
        out = ["void %s(PPCState *s) { /* %s */" % (self.fn(start), self.names.get(start, "?").replace("*/", "* /")),
               "    PPC_ENTER(%s);" % self.addr_c(start)] + decls + body
        out.append("}")
        return "\n".join(out)

    def data_refs_in(self, start, end):
        lo = bisect_right(self.data_refs, start)  # strictly after start
        res = []
        while lo < len(self.data_refs) and self.data_refs[lo] < end:
            res.append(self.data_refs[lo])
            lo += 1
        return res


# --------------------------------------------------------------------------
# Relocatable modules (.rel)
# --------------------------------------------------------------------------
REL_FAKE = 0x70000000  # analysis address of file offset 0; the real base is only known at run time


class RelTranslator(Translator):
    def fn(self, a):
        if REL_FAKE <= a < REL_FAKE + 0x01000000:
            return "%s_%06X" % (self.prefix, a - REL_FAKE)
        return "fn_%08X" % a

    def addr_c(self, a):
        if REL_FAKE <= a < REL_FAKE + 0x01000000:
            return "(%s_base + %s)" % (self.prefix, hx(a - REL_FAKE))
        return hx(a)

    def switch_c(self):
        return "s->ctr - %s_base" % self.prefix

    def case_c(self, a):
        return hx(a - REL_FAKE)


def save_restore_helpers(dol, names, hle):
    """The compiler's register save/restore helpers (__save_gpr, __restore_gpr, __save_fpr,
    __restore_fpr): straight runs of stw/lwz/stfd/lfd rN, d(r11) ending in blr, entered at the
    register to start from.  Recompiled, each was a chain of small functions calling one another;
    a call to any entry becomes the loads or stores themselves.  Only used after checking every
    instruction, so nothing about the game's calling convention is assumed."""
    out = {}
    for start, name in names.items():
        if name not in ("__save_gpr", "__restore_gpr", "__save_fpr", "__restore_fpr"):
            continue
        sec = dol.code_section(start)
        if not sec:
            continue
        base, code = sec
        seq, a = [], start
        while True:
            (w,) = struct.unpack_from(">I", code, a - base)
            if w == 0x4E800020:
                break
            if (w >> 26) not in (32, 36, 50, 54) or ((w >> 16) & 31) != 11 or len(seq) > 18:
                seq = None
                break
            seq.append((a, w))
            a += 4
        if not seq:
            print("warning: %s at %08X is not a plain save/restore run; not inlined" % (name, start))
            continue
        for k in range(len(seq)):
            if seq[k][0] not in hle:
                out[seq[k][0]] = seq[k:]
    return out


def split_entries(entries, ranges, read_code):
    """Split ranges at direct branch targets that land inside another range."""
    extra = 0
    while True:
        new = set()
        starts = sorted(ranges)
        for st in starts:
            end = ranges[st]
            base, code = read_code(st)
            for addr in range(st, end, 4):
                (i,) = struct.unpack_from(">I", code, addr - base)
                t = branch_target(addr, i)
                if t is None or t in entries or st <= t < end:
                    continue
                k = bisect_right(starts, t) - 1
                if k >= 0 and starts[k] < t < ranges[starts[k]]:
                    new.add(t)
        if not new:
            return extra
        for t in sorted(new):
            starts = sorted(ranges)
            o = starts[bisect_right(starts, t) - 1]
            ranges[t] = ranges[o]
            ranges[o] = t
            entries.add(t)
            extra += 1


def recompile_rel(path, prefix, out, dol_entries, chunk):
    d = bytearray(open(path, "rb").read())
    (mid, _, _, nsec, secoff, _, _, ver, bss_size, _, impoff, impsz) = struct.unpack(">12I", d[:0x30])
    prolog_sec, epilog_sec, unres_sec = d[0x30], d[0x31], d[0x32]
    prolog, epilog, unres = struct.unpack(">3I", d[0x34:0x40])
    secs = []
    for i in range(nsec):
        o, sz = struct.unpack(">II", d[secoff + i * 8:secoff + i * 8 + 8])
        secs.append((o & ~1, o & 1, sz))
    text = [(i, o, sz) for i, (o, ex, sz) in enumerate(secs) if ex and sz]
    if len(text) != 1:
        sys.exit("%s: expected exactly one code section" % path)
    tsec, toff, tsize = text[0]
    bss_sec = next(i for i, (o, ex, sz) in enumerate(secs) if o == 0 and sz)
    tlo, thi = REL_FAKE + toff, REL_FAKE + toff + tsize

    def target_expr(sec, addend):
        if sec == bss_sec:
            return "(%s_bss + %s)" % (prefix, hx(addend))
        return "(%s_base + %s)" % (prefix, hx(secs[sec][0] + addend))

    imm_reloc, call_override, code_ptrs, func_ptrs = {}, {}, set(), set()
    for k in range(impsz // 8):
        module, p = struct.unpack(">II", d[impoff + k * 8:impoff + k * 8 + 8])
        if module not in (0, mid):
            sys.exit("%s: imports from module %d are not supported" % (path, module))
        sec, off = None, 0
        while True:
            delta, typ, tgt_sec, addend = struct.unpack(">HBBI", d[p:p + 8])
            p += 8
            if typ == 203:
                break
            if typ == 202:
                sec, off = tgt_sec, 0
                continue
            off += delta
            if typ == 201:
                continue
            in_text = sec == tsec
            where = secs[sec][0] + off
            if module == mid and tgt_sec == tsec and typ == 1:
                code_ptrs.add(REL_FAKE + toff + addend)
            if not in_text:
                continue  # data relocations are applied in guest memory by OSLink
            if typ in (4, 5, 6):
                insn = REL_FAKE + where - 2
                if module == 0:
                    v = addend
                    v16 = {4: v, 5: v >> 16, 6: (v + 0x8000) >> 16}[typ] & 0xFFFF
                    struct.pack_into(">H", d, where, v16)
                else:
                    if tgt_sec == tsec and typ == 4:
                        func_ptrs.add(REL_FAKE + toff + addend)  # address taken in code: a function pointer
                    t = target_expr(tgt_sec, addend)
                    imm_reloc[insn] = {4: "%s & 0xFFFFu", 5: "%s >> 16", 6: "(%s + 0x8000u) >> 16"}[typ] % t
            elif typ == 10:
                if module == 0:
                    call_override[REL_FAKE + where] = addend
                else:
                    call_override[REL_FAKE + where] = REL_FAKE + secs[tgt_sec][0] + addend
            else:
                sys.exit("%s: relocation type %d in code is not supported" % (path, typ))

    code = bytes(d[toff:toff + tsize])

    def word(a):
        return struct.unpack_from(">I", code, a - tlo)[0]

    # Function entries: module entry points, every bl target, and code
    # pointers that look like a function start.  Other code pointers are
    # jump-table targets and stay labels inside their function.
    entries = set()
    for sec, off in ((prolog_sec, prolog), (epilog_sec, epilog), (unres_sec, unres)):
        if sec == tsec:
            entries.add(tlo + off)
    for a in range(tlo, thi, 4):
        i = word(a)
        if (i >> 26) == 18 and (i & 1) and a not in call_override:
            t = branch_target(a, i)
            if tlo <= t < thi:
                entries.add(t)
    for a in call_override.values():
        if tlo <= a < thi:
            entries.add(a)
    for a in code_ptrs:
        first = word(a)
        prev = word(a - 4) if a > tlo else 0x4E800020
        if (first >> 16) == 0x9421 or first == 0x7C0802A6 or prev == 0x4E800020:
            entries.add(a)
    entries |= func_ptrs
    entries.add(tlo)
    order = sorted(entries)
    ranges = {a: (order[k + 1] if k + 1 < len(order) else thi) for k, a in enumerate(order)}
    extra = split_entries(entries, ranges, lambda a: (tlo, code))

    names = {a: "%s+0x%X" % (os.path.basename(path), a - REL_FAKE) for a in ranges}
    tr = RelTranslator(None, entries | dol_entries, names, sorted(code_ptrs - entries))
    tr.prefix = prefix
    tr.imm_reloc = imm_reloc
    tr.call_override = call_override

    for old in glob.glob(os.path.join(out, "%s_funcs_*.c" % prefix)):
        os.remove(old)
    order = sorted(ranges)
    head = '#include "ppc.h"\n#include "ppc_funcs.h"\n#include "%s_funcs.h"\n\n' % prefix
    nfile = 0
    for k in range(0, len(order), chunk):
        with open(os.path.join(out, "%s_funcs_%03d.c" % (prefix, nfile)), "w", newline="\n") as f:
            f.write(head)
            for st in order[k:k + chunk]:
                f.write(tr.function(st, ranges[st], code, tlo))
                f.write("\n\n")
        nfile += 1
    with open(os.path.join(out, "%s_funcs.h" % prefix), "w", newline="\n") as f:
        f.write("/* generated by recomp.py from %s */\n#pragma once\n" % os.path.basename(path))
        f.write("extern u32 %s_base, %s_bss; /* set by the runtime when the module is linked */\n" % (prefix, prefix))
        for st in order:
            f.write("void %s(PPCState *s);\n" % tr.fn(st))
    with open(os.path.join(out, "%s_table.c" % prefix), "w", newline="\n") as f:
        f.write(head)
        f.write("u32 %s_base, %s_bss;\n" % (prefix, prefix))
        f.write("const PPCFuncEntry %s_list[] = {\n" % prefix)
        for st in order:
            f.write("    { %s, %s, \"%s\" },\n" % (hx(st - REL_FAKE), tr.fn(st), names[st]))
        f.write("    { 0, 0, 0 }\n};\n")
        f.write("const PPCRelInfo %s_info = { %d, %s, %s, %d, %s_list, &%s_base, &%s_bss };\n" % (
            prefix, mid, hx(toff), hx(tsize), bss_sec, prefix, prefix, prefix))
    print("%s: %d functions (+%d split), %d instructions, %d relocated immediates, %d jump-table labels" % (
        os.path.basename(path), len(order) - extra, extra, tsize // 4, len(imm_reloc), len(code_ptrs - entries)))
    if tr.unimpl:
        print("  unimplemented:", dict(tr.unimpl))


# --------------------------------------------------------------------------
# Driver
# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dol", required=True)
    ap.add_argument("--symbols", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--hle-dir", default=None)
    ap.add_argument("--chunk", type=int, default=450)
    ap.add_argument("--rel", action="append", default=[], help="PREFIX=path of a .rel module to recompile too")
    ap.add_argument("--splits", default=None)
    ap.add_argument("--stub-units", default=None, help="regex of unit names whose functions are stubbed")
    args = ap.parse_args()

    dol = Dol(args.dol)
    funcs, objs = read_symbols(args.symbols)
    names = {a: n for a, (n, _) in funcs.items()}

    # Words in data sections that point into code: jump-table targets and
    # function pointers.
    code_lo = min(a for a, _ in dol.text)
    code_hi = max(a + len(b) for a, b in dol.text)
    refs = set()
    for a, b in dol.data:
        for (v,) in struct.iter_unpack(">I", b[:len(b) & ~3]):
            if code_lo <= v < code_hi and not v & 3:
                refs.add(v)
    data_refs = sorted(refs)

    # Chunk ranges: start from symbol functions, then split at every direct
    # branch target that lands inside another function.
    ranges = {}
    for a, (n, size) in funcs.items():
        if size and dol.code_section(a):
            ranges[a] = a + size
    entries = set(ranges)
    extra = 0
    while True:
        new = set()
        starts = sorted(entries)
        for idx, st in enumerate(starts):
            owner_end = ranges.get(st)
            if owner_end is None:
                continue
            base, code = dol.code_section(st)
            for addr in range(st, owner_end, 4):
                (i,) = struct.unpack_from(">I", code, addr - base)
                t = branch_target(addr, i)
                if t is None or t in entries or st <= t < owner_end:
                    continue
                # inside some other known range?
                k = bisect_right(starts, t) - 1
                if k >= 0 and starts[k] in ranges and starts[k] < t < ranges[starts[k]]:
                    new.add(t)
        if not new:
            break
        for t in sorted(new):
            starts = sorted(ranges)
            k = bisect_right(starts, t) - 1
            o = starts[k]
            ranges[t] = ranges[o]
            ranges[o] = t
            names[t] = "%s+0x%X" % (names.get(o, "?"), t - o)
            entries.add(t)
            extra += 1

    # HLE overrides
    hle = set()
    wrap = set()
    by_name = {}
    dup = set()
    for a, n in names.items():
        if n in by_name:
            dup.add(n)
        by_name[n] = a
    if args.hle_dir:
        for p in glob.glob(os.path.join(args.hle_dir, "*.c")):
            for m in re.finditer(r"^\s*(?:HLE_FUNC|HLE_NOP)\(\s*(\w+)\s*\)", open(p, encoding="utf-8").read(), re.M):
                n = m.group(1)
                if n not in by_name or n in dup:
                    sys.exit("HLE_FUNC(%s) in %s: unknown or ambiguous symbol" % (n, p))
                hle.add(by_name[n])
            # HLE_WRAP(name): replaced too, but the original is kept as fn_<addr>_orig for the wrapper to call.
            for m in re.finditer(r"^\s*HLE_WRAP\(\s*(\w+)\s*\)", open(p, encoding="utf-8").read(), re.M):
                n = m.group(1)
                if n not in by_name or n in dup:
                    sys.exit("HLE_WRAP(%s) in %s: unknown or ambiguous symbol" % (n, p))
                hle.add(by_name[n])
                wrap.add(by_name[n])

    # Hardware-library units: anything in them without a native replacement
    # becomes a stub that reports the call instead of poking at hardware.
    stub = set()
    if args.splits and args.stub_units:
        pat = re.compile(args.stub_units)
        unit = None
        stub_ranges = []
        for line in open(args.splits, encoding="utf-8"):
            if line[:1] not in ("\t", " ", "\n") and line.rstrip().endswith(":"):
                unit = line.rstrip()[:-1]
            else:
                m = re.match(r"\s+\.(text|init)\s+start:0x([0-9A-Fa-f]+)\s+end:0x([0-9A-Fa-f]+)", line)
                if m and unit and pat.search(unit):
                    stub_ranges.append((int(m.group(2), 16), int(m.group(3), 16)))
        for a in ranges:
            if a not in hle and any(lo <= a < hi for lo, hi in stub_ranges):
                stub.add(a)

    tr = Translator(dol, entries, names, data_refs)
    Translator.inline_calls = save_restore_helpers(dol, names, hle)
    print("inlining calls to %d register save/restore entry points" % len(Translator.inline_calls))
    os.makedirs(args.out, exist_ok=True)
    for old in glob.glob(os.path.join(args.out, "ppc_funcs_*.c")):
        os.remove(old)

    order = sorted(ranges)
    nfile = 0
    ninsn = 0
    for k in range(0, len(order), args.chunk):
        with open(os.path.join(args.out, "ppc_funcs_%03d.c" % nfile), "w", newline="\n") as f:
            f.write('#include "ppc.h"\n#include "ppc_funcs.h"\n\n')
            for st in order[k:k + args.chunk]:
                if st in wrap:
                    base, code = dol.code_section(st)
                    text = tr.function(st, ranges[st], code, base)
                    f.write(text.replace("void fn_%08X(" % st, "void fn_%08X_orig(" % st, 1))
                    f.write("\n\n")
                    continue
                if st in hle:
                    continue
                if st in stub:
                    f.write('void fn_%08X(PPCState *s) { PPC_ENTER(%s); rt_stub(s, "%s"); }\n\n' % (
                        st, hx(st), names.get(st, "?")))
                    continue
                base, code = dol.code_section(st)
                f.write(tr.function(st, ranges[st], code, base))
                f.write("\n\n")
                ninsn += (ranges[st] - st) // 4
        nfile += 1

    with open(os.path.join(args.out, "ppc_funcs.h"), "w", newline="\n") as f:
        f.write("/* generated by recomp.py */\n#pragma once\n")
        for st in order:
            f.write("void fn_%08X(PPCState *s);\n" % st)
        for st in sorted(wrap):
            f.write("void fn_%08X_orig(PPCState *s);\n" % st)

    ident = re.compile(r"^[A-Za-z_]\w*$")
    with open(os.path.join(args.out, "ppc_symbols.h"), "w", newline="\n") as f:
        f.write("/* generated by recomp.py */\n#pragma once\n")
        f.write("#define PPC_CODE_LO %s\n#define PPC_CODE_HI %s\n#define PPC_ENTRY %s\n" % (
            hx(code_lo), hx(code_hi), hx(dol.entry)))
        for n, a in sorted(by_name.items(), key=lambda x: x[1]):
            if ident.match(n) and n not in dup and a in ranges:
                f.write("#define SYM_%s fn_%08X\n#define ADDR_%s %s\n" % (n, a, n, hx(a)))
                if a in wrap:
                    f.write("#define ORIG_%s fn_%08X_orig\n" % (n, a))
        seen = set(by_name)
        for n, a in objs:
            if ident.match(n) and n not in seen:
                seen.add(n)
                f.write("#define ADDR_%s %s\n" % (n, hx(a)))

    with open(os.path.join(args.out, "ppc_func_table.c"), "w", newline="\n") as f:
        f.write('#include "ppc.h"\n#include "ppc_funcs.h"\n\nconst PPCFuncEntry ppc_func_list[] = {\n')
        for st in order:
            f.write("    { %s, fn_%08X, \"%s\" },\n" % (hx(st), st, names.get(st, "?").replace("\\", "\\\\").replace('"', '\\"')))
        f.write("    { 0, 0, 0 }\n};\n")

    for spec in args.rel:
        prefix, path = spec.split("=", 1)
        recompile_rel(path, prefix, args.out, set(ranges), args.chunk)

    covered = sum(ranges[a] - a for a in ranges)
    with open(os.path.join(args.out, "hle_todo.txt"), "w", newline="\n") as f:
        for a in sorted(stub):
            f.write("%08X %s\n" % (a, names.get(a, "?")))
    print("functions: %d (+%d split entries), HLE overrides: %d, stubbed: %d" % (len(funcs), extra, len(hle), len(stub)))
    print("instructions: %d in %d files; code covered: %d of %d bytes" % (ninsn, nfile, covered, code_hi - code_lo))
    if tr.unimpl:
        print("unimplemented instructions:")
        for k, v in sorted(tr.unimpl.items(), key=lambda x: -x[1]):
            print("  %-12s %d" % (k, v))


if __name__ == "__main__":
    main()
