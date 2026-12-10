"""Ahead-of-time x86-32 translator shared by the x86 ports: a Windows PE (Dino Crisis 2's Dino2.exe) or an Xbox XBE
(Sega GT Online's default.xbe) -> C++ page functions.

Usage: translate.py <executable> <seed files...> --out <dir> [--native src/native_functions.cpp]

Every reachable instruction becomes a `case` in its 4 KiB page function, so the dispatcher can enter at any
translated address. Jumps within the page are gotos; everything else returns the next address to the dispatcher.
EFLAGS are only computed where a later instruction can read them (a whole-program liveness analysis over the
discovered control flow; flags are taken as dead at function entry and live at every return or indirect jump).
"""
import argparse
import collections
import re
import struct
from pathlib import Path

import capstone
from capstone import x86 as cx

PAGE = 0x1000
FILES = 64

CF, PF, AF, ZF, SF, OF = 1, 2, 4, 8, 16, 32
ALL = CF | PF | AF | ZF | SF | OF

REG32 = {"eax": 0, "ecx": 1, "edx": 2, "ebx": 3, "esp": 4, "ebp": 5, "esi": 6, "edi": 7}
REG16 = {"ax": 0, "cx": 1, "dx": 2, "bx": 3, "sp": 4, "bp": 5, "si": 6, "di": 7}
REG8L = {"al": 0, "cl": 1, "dl": 2, "bl": 3}
REG8H = {"ah": 0, "ch": 1, "dh": 2, "bh": 3}

CONDITIONS = {
    "o": ("c.of", OF), "no": ("!c.of", OF), "b": ("c.cf", CF), "ae": ("!c.cf", CF), "e": ("c.zf", ZF),
    "ne": ("!c.zf", ZF), "be": ("(c.cf | c.zf)", CF | ZF), "a": ("!(c.cf | c.zf)", CF | ZF), "s": ("c.sf", SF),
    "ns": ("!c.sf", SF), "p": ("c.pf", PF), "np": ("!c.pf", PF), "l": ("(c.sf != c.of)", SF | OF),
    "ge": ("(c.sf == c.of)", SF | OF), "le": ("(c.zf || c.sf != c.of)", ZF | SF | OF),
    "g": ("(!c.zf && c.sf == c.of)", ZF | SF | OF),
}

# Instructions a compiler never emits in this program: a weak seed that decodes into one is data, not code.
SUSPICIOUS = {"in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd", "hlt", "iret", "iretd", "into", "bound",
              "les", "lds", "lss", "lfs", "lgs", "ljmp", "lcall", "retf", "das", "daa", "aas", "aaa", "aam", "aad",
              "salc", "wrmsr", "rdmsr", "sti", "cli", "arpl", "int", "int1", "ud2", "sysenter", "sysexit",
              "xlatb", "clts", "lgdt", "lidt", "sgdt", "sidt", "lmsw", "smsw", "invd", "wbinvd", "rsm", "loopne",
              "loope", "rdpmc", "icebp", "str", "ltr", "sldt", "lldt", "verr", "verw", "rdseed", "rdrand", "fisttp",
              "lar", "lsl"}
SEGMENT_REGISTERS = {"es", "cs", "ss", "ds", "fs", "gs"}


XBE_ENTRY_KEYS = (0xa8fc57ab, 0x94859d4b)  # retail, debug
XBE_EXECUTABLE = 4


class Image:
    """A Windows PE (mapped at its preferred base; Dino2.exe has no relocations) or an Xbox XBE (always at its base).
    Code is every executable section; `text` spans them, with the gaps between sections filled with zeros."""

    def __init__(self, path, code_sections=None):
        data = Path(path).read_bytes()
        self.data = data
        self.sections = []
        self.is_xbe = data[:4] == b"XBEH"
        if self.is_xbe:
            self.load_xbe(data)
        else:
            self.load_pe(data)
        # XBE linkers mark data sections executable too, so a game names its code sections.
        if code_sections:
            missing = set(code_sections) - {s[0] for s in self.sections}
            if missing:
                raise SystemExit(f"no such section: {', '.join(sorted(missing))}")
            self.sections = [(n, b, v, r, n in code_sections) for n, b, v, r, x in self.sections]
        code = [s for s in self.sections if s[4]]
        self.code = [(base, base + len(raw)) for name, base, vsize, raw, executable in code]
        self.text_base = min(base for base, end in self.code)
        self.text_end = max(end for base, end in self.code)
        text = bytearray(self.text_end - self.text_base)
        for name, base, vsize, raw, executable in code:
            text[base - self.text_base:base - self.text_base + len(raw)] = raw
        self.text = bytes(text)
        h = 0xcbf29ce484222325
        for b in self.text:
            h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
        self.text_fnv = h

    def load_pe(self, data):
        pe = struct.unpack_from("<I", data, 0x3c)[0]
        if data[pe:pe + 4] != b"PE\0\0":
            raise SystemExit("not a PE or XBE executable")
        sections = struct.unpack_from("<H", data, pe + 6)[0]
        optional = struct.unpack_from("<H", data, pe + 20)[0]
        self.base = struct.unpack_from("<I", data, pe + 52)[0]
        self.entry = self.base + struct.unpack_from("<I", data, pe + 40)[0]
        offset = pe + 24 + optional
        for i in range(sections):
            name = data[offset:offset + 8].rstrip(b"\0").decode()
            vsize, vaddr, rsize, raw = struct.unpack_from("<IIII", data, offset + 8)
            # Only .text: Dino2.exe's other sections are data, whatever their flags say.
            self.sections.append((name, self.base + vaddr, vsize, data[raw:raw + min(rsize, vsize)], name == ".text"))
            offset += 40

    def load_xbe(self, data):
        self.base = struct.unpack_from("<I", data, 0x104)[0]
        count, headers = struct.unpack_from("<II", data, 0x11c)
        entry = struct.unpack_from("<I", data, 0x128)[0]
        for i in range(count):
            offset = headers - self.base + i * 56
            flags, vaddr, vsize, raw, rsize, name_address = struct.unpack_from("<IIIIII", data, offset)
            end = data.index(b"\0", name_address - self.base)
            name = data[name_address - self.base:end].decode()
            self.sections.append((name, vaddr, vsize, data[raw:raw + min(rsize, vsize)], bool(flags & XBE_EXECUTABLE)))
        executable = [(s[1], s[1] + len(s[3])) for s in self.sections if s[4]]
        for key in XBE_ENTRY_KEYS:
            if any(base <= entry ^ key < end for base, end in executable):
                self.entry = entry ^ key
                return
        raise SystemExit("XBE entry point is in no executable section")

    def in_text(self, address):
        return any(base <= address < end for base, end in self.code)

    def bytes_at(self, address, size):
        return self.text[address - self.text_base:address - self.text_base + size]

    def table_at(self, address):
        """Entries of a jump table, read until the first value that is not a code address."""
        for name, base, vsize, data, flags in self.sections:
            if base <= address < base + len(data):
                values = []
                for offset in range(address - base, len(data) - 3, 4):
                    value = struct.unpack_from("<I", data, offset)[0]
                    if not self.in_text(value) or len(values) == 256:
                        break
                    values.append(value)
                return values
        return []


def mask(w):
    return (1 << w) - 1


def hexu(v):
    return f"0x{v & 0xffffffff:x}u"


class Unsupported(Exception):
    pass


class Op:
    """One translated instruction: its C++ code and how control leaves it."""

    def __init__(self, insn):
        self.insn = insn
        self.pc = insn.address
        self.size = insn.size
        self.next = insn.address + insn.size
        self.mnemonic = insn.mnemonic
        self.kind = "op"         # op, jcc, jmp, call, ret, ijmp, icall, stop
        self.target = None
        self.cond = None
        self.use = 0
        self.kill = 0
        self.write = 0
        self.live_out = ALL
        self.bad = False
        self.imm_pointers = []
        self.jump_table = None


md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.detail = True


def decode_at(image, pc):
    if not image.in_text(pc):
        return None
    for insn in md.disasm(image.bytes_at(pc, 16), pc, 1):
        return insn
    return None


# ---------------------------------------------------------------------------------------------------------------
# Operand access


def reg_name(insn, reg):
    return insn.reg_name(reg)


def ea(insn, op):
    m = op.mem
    parts = []
    if m.base:
        name = reg_name(insn, m.base)
        if name not in REG32:
            raise Unsupported(f"base register {name}")
        parts.append(f"c.r[{REG32[name]}]")
    if m.index:
        name = reg_name(insn, m.index)
        if name not in REG32:
            raise Unsupported(f"index register {name}")
        parts.append(f"c.r[{REG32[name]}]" + (f" * {m.scale}u" if m.scale != 1 else ""))
    if m.disp or not parts:
        parts.append(hexu(m.disp))
    if m.segment and reg_name(insn, m.segment) == "fs":
        parts.append("c.fs_base")
    return "(uint32_t)(" + " + ".join(parts) + ")"


def width(op):
    return op.size * 8


def rd(insn, op, w=None):
    """C expression for an operand's value, zero-extended to uint32_t (uint64_t for 64-bit memory)."""
    if op.type == cx.X86_OP_REG:
        name = reg_name(insn, op.reg)
        if name in REG32:
            return f"c.r[{REG32[name]}]"
        if name in REG16:
            return f"(uint32_t)(uint16_t)c.r[{REG16[name]}]"
        if name in REG8L:
            return f"(uint32_t)(uint8_t)c.r[{REG8L[name]}]"
        if name in REG8H:
            return f"(uint32_t)(uint8_t)(c.r[{REG8H[name]}] >> 8)"
        raise Unsupported(f"register {name}")
    if op.type == cx.X86_OP_IMM:
        return hexu(op.imm & mask(w or width(op)))
    if op.type == cx.X86_OP_MEM:
        size = op.size
        if size == 1:
            return f"(uint32_t)c.rd8({ea(insn, op)})"
        if size == 2:
            return f"(uint32_t)c.rd16({ea(insn, op)})"
        if size == 4:
            return f"c.rd32({ea(insn, op)})"
        if size == 8:
            return f"c.rd64({ea(insn, op)})"
        raise Unsupported(f"memory size {size}")
    raise Unsupported("operand type")


def wr(insn, op, value):
    if op.type == cx.X86_OP_REG:
        name = reg_name(insn, op.reg)
        if name in REG32:
            return f"c.r[{REG32[name]}] = (uint32_t)({value});"
        if name in REG16:
            n = REG16[name]
            return f"c.r[{n}] = (c.r[{n}] & 0xffff0000u) | (uint16_t)({value});"
        if name in REG8L:
            n = REG8L[name]
            return f"c.r[{n}] = (c.r[{n}] & 0xffffff00u) | (uint8_t)({value});"
        if name in REG8H:
            n = REG8H[name]
            return f"c.r[{n}] = (c.r[{n}] & 0xffff00ffu) | ((uint32_t)(uint8_t)({value}) << 8);"
        raise Unsupported(f"register {name}")
    if op.type == cx.X86_OP_MEM:
        size = op.size
        fn = {1: "wr8", 2: "wr16", 4: "wr32", 8: "wr64"}.get(size)
        if fn is None:
            raise Unsupported(f"memory size {size}")
        cast = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}[size]
        return f"c.{fn}({ea(insn, op)}, ({cast})({value}));"
    raise Unsupported("write operand")


# ---------------------------------------------------------------------------------------------------------------
# Flags


def result_flags(live, w, r="r"):
    s = []
    if live & ZF:
        s.append(f"c.zf = {r} == 0;")
    if live & SF:
        s.append(f"c.sf = ({r} >> {w - 1}) & 1;")
    if live & PF:
        s.append(f"c.pf = parity({r});")
    return s


def add_flags(live, w, carry_in=False):
    s = []
    if live & CF:
        s.append(f"c.cf = (t >> {w}) & 1;")
    if live & OF:
        s.append(f"c.of = (((a ^ r) & (b ^ r)) >> {w - 1}) & 1;")
    if live & AF:
        s.append("c.af = ((a ^ b ^ r) >> 4) & 1;")
    return s + result_flags(live, w)


def sub_flags(live, w):
    s = []
    if live & CF:
        s.append(f"c.cf = (t >> {w}) & 1;")
    if live & OF:
        s.append(f"c.of = (((a ^ b) & (a ^ r)) >> {w - 1}) & 1;")
    if live & AF:
        s.append("c.af = ((a ^ b ^ r) >> 4) & 1;")
    return s + result_flags(live, w)


def logic_flags(live, w):
    s = []
    if live & CF:
        s.append("c.cf = 0;")
    if live & OF:
        s.append("c.of = 0;")
    if live & AF:
        s.append("c.af = 0;")
    return s + result_flags(live, w)


def block(*lines):
    return "{ " + " ".join(l for l in lines if l) + " }"


# ---------------------------------------------------------------------------------------------------------------
# Instruction semantics

ARITH = {"add", "adc", "sub", "sbb", "cmp", "and", "or", "xor", "test"}
SHIFTS = {"shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"}


def flag_effects(o):
    """(use, kill, write) masks for the liveness analysis."""
    m = o.base
    if m in ("add", "sub", "cmp", "and", "or", "xor", "test", "neg", "xadd", "cmpxchg"):
        return 0, ALL, ALL
    if m in ("adc", "sbb"):
        return CF, ALL, ALL
    if m in ("inc", "dec"):
        return 0, ALL & ~CF, ALL & ~CF
    if m in ("shl", "sal", "shr", "sar", "shld", "shrd"):
        if o.shift_count is None:
            return 0, 0, ALL
        return (0, ALL, ALL) if o.shift_count else (0, 0, 0)
    if m in ("rol", "ror"):
        if o.shift_count is None:
            return 0, 0, CF | OF
        return (0, CF | OF, CF | OF) if o.shift_count else (0, 0, 0)
    if m in ("rcl", "rcr"):
        return CF, 0, CF | OF
    if m in ("mul", "imul"):
        return 0, ALL, ALL
    if m in ("div", "idiv"):
        return 0, ALL, 0
    if m in ("bt", "bts", "btr", "btc"):
        return 0, CF, CF
    if m in ("bsf", "bsr"):
        return 0, ZF, ZF
    if m == "sahf":
        return 0, ALL & ~OF, ALL & ~OF
    if m == "lahf":
        return ALL & ~OF, 0, 0
    if m == "popfd":
        return 0, ALL, ALL
    if m == "pushfd":
        return ALL, 0, 0
    if m in ("clc", "stc"):
        return 0, CF, CF
    if m == "cmc":
        return CF, CF, CF
    if m in ("cmpsb", "cmpsw", "cmpsd", "scasb", "scasw", "scasd"):
        return (0, 0, ALL) if o.rep else (0, ALL, ALL)
    if m.startswith("set") and m[3:] in CONDITIONS:
        return CONDITIONS[m[3:]][1], 0, 0
    if m.startswith("cmov") and m[4:] in CONDITIONS:
        return CONDITIONS[m[4:]][1], 0, 0
    if o.kind == "jcc" and o.cond_name in CONDITIONS:
        return CONDITIONS[o.cond_name][1], 0, 0
    if m.startswith("fcmov"):
        return CF | ZF | PF, 0, 0
    if m in ("fcomi", "fcomip", "fucomi", "fucomip"):
        return 0, ZF | PF | CF, ZF | PF | CF
    return 0, 0, 0


def prepare(o):
    """Fill in kind, targets and flag effects of a decoded instruction."""
    insn = o.insn
    mnemonic = insn.mnemonic
    o.rep = None
    for prefix in ("rep ", "repe ", "repne ", "lock "):
        if mnemonic.startswith(prefix):
            if prefix != "lock ":
                o.rep = prefix.strip()
            mnemonic = mnemonic[len(prefix):]
    o.base = mnemonic
    o.cond_name = None
    o.shift_count = None
    ops = insn.operands
    if mnemonic in SHIFTS or mnemonic in ("shld", "shrd"):
        last = ops[-1] if ops else None
        if len(ops) == 1:
            o.shift_count = 1
        elif last.type == cx.X86_OP_IMM:
            o.shift_count = last.imm & 31
        else:
            o.shift_count = None
    if mnemonic in SUSPICIOUS:
        o.bad = True
    # Segment registers as operands, far pointers, 16-bit addressing and nested enter: never in 32-bit compiled code.
    for op in ops:
        if op.type == cx.X86_OP_REG and insn.reg_name(op.reg) in SEGMENT_REGISTERS:
            o.bad = True
        elif op.type == cx.X86_OP_MEM:
            if op.size == 6 or (op.mem.base and insn.reg_name(op.mem.base) not in REG32) or (op.mem.index and insn.reg_name(op.mem.index) not in REG32):
                o.bad = True
    if mnemonic == "enter" and len(ops) > 1 and ops[1].imm != 0:
        o.bad = True
    if mnemonic == "jmp":
        if ops and ops[0].type == cx.X86_OP_IMM:
            o.kind, o.target = "jmp", ops[0].imm & 0xffffffff
        else:
            o.kind = "ijmp"
            if ops and ops[0].type == cx.X86_OP_MEM and not ops[0].mem.base and ops[0].mem.index and ops[0].mem.scale == 4:
                o.jump_table = ops[0].mem.disp & 0xffffffff
    elif mnemonic == "call":
        if ops and ops[0].type == cx.X86_OP_IMM:
            o.kind, o.target = "call", ops[0].imm & 0xffffffff
        else:
            o.kind = "icall"
    elif mnemonic in ("ret", "retn"):
        o.kind = "ret"
    elif mnemonic.startswith("j") and (mnemonic[1:] in CONDITIONS or mnemonic in ("jecxz", "jcxz")):
        o.kind, o.target = "jcc", ops[0].imm & 0xffffffff
        o.cond_name = mnemonic[1:]
    elif mnemonic in ("loop", "loope", "loopne"):
        o.kind, o.target = "jcc", ops[0].imm & 0xffffffff
    elif mnemonic in ("int3", "hlt", "ud2", "int", "into", "iretd", "retf", "ljmp", "lcall"):
        o.kind = "stop"
    for op in ops:
        if op.type == cx.X86_OP_IMM and o.kind not in ("jmp", "call", "jcc"):
            o.imm_pointers.append(op.imm & 0xffffffff)
        elif op.type == cx.X86_OP_MEM and not op.mem.base and not op.mem.index:
            o.imm_pointers.append(op.mem.disp & 0xffffffff)
    o.use, o.kill, o.write = flag_effects(o)


def translate(o, xbox=False):
    """C++ for one instruction. Control transfers are emitted by the page emitter."""
    insn = o.insn
    m = o.base
    ops = insn.operands
    live = o.live_out & o.write
    if m in ("nop", "wait", "fwait", "emms", "lock", "prefetch", "prefetchnta", "prefetcht0"):
        return ""
    if m == "mov":
        return wr(insn, ops[0], rd(insn, ops[1], width(ops[0])))
    if m in ("movzx", "movsx"):
        src = rd(insn, ops[1])
        sw = width(ops[1])
        if m == "movsx":
            src = f"(uint32_t)(int32_t)(int{sw}_t)({src})"
        return wr(insn, ops[0], src)
    if m == "lea":
        return wr(insn, ops[0], ea(insn, ops[1]))
    if m == "push":
        if ops[0].size == 2:
            return f"c.push16((uint16_t)({rd(insn, ops[0])}));"
        return f"c.push32({rd(insn, ops[0], 32)});"
    if m == "pop":
        if ops[0].size == 2:
            return block("const uint32_t v = c.pop16();", wr(insn, ops[0], "v"))
        return block("const uint32_t v = c.pop32();", wr(insn, ops[0], "v"))
    if m == "pushal":
        return "c.pushad();"
    if m == "popal":
        return "c.popad();"
    if m == "pushfd":
        return "c.push32(c.get_eflags());"
    if m == "popfd":
        return "c.set_eflags(c.pop32());"
    if m == "lahf":
        return "c.r[0] = (c.r[0] & 0xffff00ffu) | ((c.get_eflags() & 0xffu) << 8);"
    if m == "sahf":
        return "c.set_flags_low((uint8_t)(c.r[0] >> 8));"
    if m in ("clc", "stc"):
        return f"c.cf = {1 if m == 'stc' else 0};"
    if m == "cmc":
        return "c.cf ^= 1;"
    if m in ("cld", "std"):
        return f"c.df = {1 if m == 'std' else 0};"
    if m in ARITH:
        return arith(o, insn, ops, m, live)
    if m in ("inc", "dec"):
        w = width(ops[0])
        op = "+" if m == "inc" else "-"
        flags = (add_flags if m == "inc" else sub_flags)(live & ~CF, w)
        return block(f"const uint32_t a = {rd(insn, ops[0])}, b = 1u;", f"const uint32_t r = (a {op} 1u) & {hexu(mask(w))};",
                     wr(insn, ops[0], "r"), *flags)
    if m == "neg":
        w = width(ops[0])
        return block(f"const uint32_t a = 0u, b = {rd(insn, ops[0])};", "const uint64_t t = (uint64_t)a - b;",
                     f"const uint32_t r = (uint32_t)t & {hexu(mask(w))};", wr(insn, ops[0], "r"), *sub_flags(live, w))
    if m == "not":
        return wr(insn, ops[0], f"~{rd(insn, ops[0])}")
    if m in SHIFTS:
        return shift(o, insn, ops, m, live)
    if m in ("shld", "shrd"):
        return double_shift(o, insn, ops, m, live)
    if m == "imul":
        return imul(insn, ops, live)
    if m == "mul":
        w = width(ops[0])
        src = rd(insn, ops[0])
        if w == 32:
            return block(f"const uint64_t t = (uint64_t)c.r[0] * {src};", "c.r[0] = (uint32_t)t; c.r[2] = (uint32_t)(t >> 32);",
                         "c.cf = c.of = c.r[2] != 0;" if live & (CF | OF) else "", *result_flags(live, 32, "c.r[0]"))
        if w == 16:
            return block(f"const uint32_t t = (uint32_t)(uint16_t)c.r[0] * {src};",
                         "c.r[0] = (c.r[0] & 0xffff0000u) | (t & 0xffffu); c.r[2] = (c.r[2] & 0xffff0000u) | (t >> 16);",
                         "c.cf = c.of = (t >> 16) != 0;" if live & (CF | OF) else "")
        return block(f"const uint32_t t = (uint32_t)(uint8_t)c.r[0] * {src};", "c.r[0] = (c.r[0] & 0xffff0000u) | (t & 0xffffu);",
                     "c.cf = c.of = (t >> 8) != 0;" if live & (CF | OF) else "")
    if m in ("div", "idiv"):
        w = width(ops[0])
        return f"x86_{m}{w}(c, {rd(insn, ops[0])}, 0x{o.pc:08x}u);"
    if m == "cdq":
        return "c.r[2] = (uint32_t)((int32_t)c.r[0] >> 31);"
    if m == "cwde":
        return "c.r[0] = (uint32_t)(int32_t)(int16_t)c.r[0];"
    if m == "cbw":
        return "c.r[0] = (c.r[0] & 0xffff0000u) | (uint16_t)(int16_t)(int8_t)c.r[0];"
    if m == "cwd":
        return "c.r[2] = (c.r[2] & 0xffff0000u) | (uint16_t)((int16_t)c.r[0] >> 15);"
    if m == "xchg":
        return block(f"const uint32_t a = {rd(insn, ops[0])}, b = {rd(insn, ops[1])};", wr(insn, ops[0], "b"), wr(insn, ops[1], "a"))
    if m == "xadd":
        w = width(ops[0])
        return block(f"const uint32_t a = {rd(insn, ops[0])}, b = {rd(insn, ops[1])};", "const uint64_t t = (uint64_t)a + b;",
                     f"const uint32_t r = (uint32_t)t & {hexu(mask(w))};", wr(insn, ops[1], "a"), wr(insn, ops[0], "r"), *add_flags(live, w))
    if m == "cmpxchg":
        w = width(ops[0])
        acc = {8: "(uint32_t)(uint8_t)c.r[0]", 16: "(uint32_t)(uint16_t)c.r[0]", 32: "c.r[0]"}[w]
        acc_write = {8: "c.r[0] = (c.r[0] & 0xffffff00u) | (uint8_t)a;", 16: "c.r[0] = (c.r[0] & 0xffff0000u) | (uint16_t)a;",
                     32: "c.r[0] = a;"}[w]
        return block(f"const uint32_t a = {acc}, b = {rd(insn, ops[0])};", "const uint64_t t = (uint64_t)a - b;",
                     f"const uint32_t r = (uint32_t)t & {hexu(mask(w))};", *sub_flags(ALL, w),
                     f"if (r == 0) {{ {wr(insn, ops[0], rd(insn, ops[1]))} }} else {{ {acc_write.replace('a', 'b')} }}")
    if m == "bswap":
        return wr(insn, ops[0], f"_byteswap_ulong({rd(insn, ops[0])})")
    if m in ("bt", "bts", "btr", "btc"):
        return bit_test(insn, ops, m)
    if m in ("bsf", "bsr"):
        src = rd(insn, ops[1])
        scan = "_BitScanForward" if m == "bsf" else "_BitScanReverse"
        return block(f"const uint32_t s = {src};", "c.zf = s == 0;",
                     f"if (s) {{ unsigned long index; {scan}(&index, s); {wr(insn, ops[0], 'index')} }}")
    if m.startswith("set") and m[3:] in CONDITIONS:
        return wr(insn, ops[0], f"({CONDITIONS[m[3:]][0]}) ? 1u : 0u")
    if m.startswith("cmov") and m[4:] in CONDITIONS:
        return f"if ({CONDITIONS[m[4:]][0]}) {{ {wr(insn, ops[0], rd(insn, ops[1]))} }}"
    if m == "leave":
        return "c.r[4] = c.r[5]; c.r[5] = c.pop32();"
    if m == "enter":
        if ops[1].imm != 0:
            raise Unsupported("enter with nesting")
        return f"c.push32(c.r[5]); c.r[5] = c.r[4]; c.r[4] -= {hexu(ops[0].imm)};"
    if m in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb", "lodsw", "lodsd"):
        size = {"b": 1, "w": 2, "d": 4}[m[-1]]
        return f"x86_{m[:4]}<{size}>(c, {1 if o.rep else 0});"
    if m in ("cmpsb", "cmpsw", "cmpsd", "scasb", "scasw", "scasd"):
        size = {"b": 1, "w": 2, "d": 4}[m[-1]]
        rep = {None: 0, "repe": 1, "rep": 1, "repne": 2}[o.rep]
        return f"x86_{m[:4]}<{size}>(c, {rep});"
    if m == "xlatb":
        return "c.r[0] = (c.r[0] & 0xffffff00u) | c.rd8(c.r[3] + (uint8_t)c.r[0]);"
    if m == "cpuid":
        return "x86_cpuid(c);"
    if m == "rdtsc":
        return "x86_rdtsc(c);"
    if m.startswith("f"):
        return x87(o)
    if m in SSE:
        return sse(insn, ops, m, xbox)
    if m in MMX or m in MMX_SSE or m in ("movd", "movq"):
        return mmx(insn, ops, m)
    if m in ("sfence", "lfence", "mfence", "prefetcht1", "prefetcht2", "prefetchw"):
        return ""
    raise Unsupported(m)


def arith(o, insn, ops, m, live):
    w = width(ops[0])
    a = rd(insn, ops[0])
    b = rd(insn, ops[1], w)
    msk = hexu(mask(w))
    if m in ("and", "or", "xor", "test"):
        op = {"and": "&", "or": "|", "xor": "^", "test": "&"}[m]
        if m == "xor" and ops[0].type == cx.X86_OP_REG and ops[1].type == cx.X86_OP_REG and ops[0].reg == ops[1].reg:
            return block(wr(insn, ops[0], "0u"), "const uint32_t r = 0u;", *logic_flags(live, w))
        store = "" if m == "test" else wr(insn, ops[0], "r")
        return block(f"const uint32_t r = ({a}) {op} ({b});", store, *logic_flags(live, w))
    if m in ("add", "adc"):
        carry = " + c.cf" if m == "adc" else ""
        return block(f"const uint32_t a = {a}, b = {b};", f"const uint64_t t = (uint64_t)a + b{carry};",
                     f"const uint32_t r = (uint32_t)t & {msk};", wr(insn, ops[0], "r"), *add_flags(live, w))
    carry = " - c.cf" if m == "sbb" else ""
    store = "" if m == "cmp" else wr(insn, ops[0], "r")
    return block(f"const uint32_t a = {a}, b = {b};", f"const uint64_t t = (uint64_t)a - b{carry};",
                 f"const uint32_t r = (uint32_t)t & {msk};", store, *sub_flags(live, w))


def shift(o, insn, ops, m, live):
    w = width(ops[0])
    msk = hexu(mask(w))
    if len(ops) == 1:
        count = "1u"
    elif ops[1].type == cx.X86_OP_IMM:
        count = f"{ops[1].imm & 31}u"
    else:
        count = "(c.r[1] & 31u)"
    a = rd(insn, ops[0])
    s = [f"const uint32_t n = {count};", f"const uint32_t a = {a};"]
    if m in ("shl", "sal"):
        s += ["const uint64_t t = (uint64_t)a << n;", f"const uint32_t r = (uint32_t)t & {msk};", wr(insn, ops[0], "r")]
        if live & (CF | OF):
            s.append(f"const uint8_t carry = (t >> {w}) & 1;")
            if live & CF:
                s.append("c.cf = carry;")
            if live & OF:
                s.append(f"c.of = ((r >> {w - 1}) & 1) ^ carry;")
        if live & AF:
            s.append("c.af = 0;")
        s += result_flags(live, w)
    elif m == "shr":
        s += ["const uint32_t r = a >> n;", wr(insn, ops[0], "r")]
        if live & CF:
            s.append("c.cf = (uint8_t)(((uint64_t)a >> (n - 1)) & 1);")
        if live & OF:
            s.append(f"c.of = (a >> {w - 1}) & 1;")
        if live & AF:
            s.append("c.af = 0;")
        s += result_flags(live, w)
    elif m == "sar":
        s += [f"const int32_t sa = (int32_t)(int{w}_t)a;", f"const uint32_t r = (uint32_t)(sa >> (n > 31 ? 31 : n)) & {msk};", wr(insn, ops[0], "r")]
        if live & CF:
            s.append("c.cf = (uint8_t)((sa >> (n - 1 > 31 ? 31 : n - 1)) & 1);")
        if live & OF:
            s.append("c.of = 0;")
        if live & AF:
            s.append("c.af = 0;")
        s += result_flags(live, w)
    elif m in ("rol", "ror"):
        s.append(f"const uint32_t k = n % {w}u;")
        if m == "rol":
            s.append(f"const uint32_t r = k ? ((a << k) | (a >> ({w}u - k))) & {msk} : a;")
        else:
            s.append(f"const uint32_t r = k ? ((a >> k) | (a << ({w}u - k))) & {msk} : a;")
        s.append(wr(insn, ops[0], "r"))
        if m == "rol":
            if live & CF:
                s.append("c.cf = r & 1;")
            if live & OF:
                s.append(f"c.of = ((r >> {w - 1}) ^ r) & 1;")
        else:
            if live & CF:
                s.append(f"c.cf = (r >> {w - 1}) & 1;")
            if live & OF:
                s.append(f"c.of = ((r >> {w - 1}) ^ (r >> {w - 2})) & 1;")
    else:
        s += [f"const uint32_t r = x86_{m}(c, a, n, {w});", wr(insn, ops[0], "r")]
    body = " ".join(x for x in s[2:] if x)
    if o.shift_count is None:
        return "{ " + s[0] + " if (n) { " + s[1] + " " + body + " } }"
    if o.shift_count == 0:
        return ""
    return "{ " + " ".join(x for x in s if x) + " }"


def double_shift(o, insn, ops, m, live):
    w = width(ops[0])
    if w != 32:
        raise Unsupported(f"{m} width {w}")
    count = f"{ops[2].imm & 31}u" if ops[2].type == cx.X86_OP_IMM else "(c.r[1] & 31u)"
    d, src = rd(insn, ops[0]), rd(insn, ops[1])
    if m == "shld":
        core = ["const uint32_t r = (a << n) | (b >> (32u - n));", "c.cf = (a >> (32u - n)) & 1;", "c.of = ((r ^ a) >> 31) & 1;"]
    else:
        core = ["const uint32_t r = (a >> n) | (b << (32u - n));", "c.cf = (a >> (n - 1)) & 1;", "c.of = ((r ^ a) >> 31) & 1;"]
    inner = [f"const uint32_t a = {d}, b = {src};"] + core + [wr(insn, ops[0], "r")] + result_flags(live, 32)
    if live & AF:
        inner.append("c.af = 0;")
    if o.shift_count == 0:
        return ""
    return "{ const uint32_t n = " + count + "; if (n) { " + " ".join(inner) + " } }"


def imul(insn, ops, live):
    if len(ops) == 1:
        w = width(ops[0])
        src = rd(insn, ops[0])
        if w == 32:
            return block(f"const int64_t t = (int64_t)(int32_t)c.r[0] * (int32_t)({src});",
                         "c.r[0] = (uint32_t)t; c.r[2] = (uint32_t)((uint64_t)t >> 32);",
                         "c.cf = c.of = t != (int64_t)(int32_t)(uint32_t)t;" if live & (CF | OF) else "", *result_flags(live, 32, "c.r[0]"))
        if w == 16:
            return block(f"const int32_t t = (int32_t)(int16_t)c.r[0] * (int16_t)({src});",
                         "c.r[0] = (c.r[0] & 0xffff0000u) | ((uint32_t)t & 0xffffu); c.r[2] = (c.r[2] & 0xffff0000u) | (((uint32_t)t >> 16) & 0xffffu);",
                         "c.cf = c.of = t != (int16_t)t;" if live & (CF | OF) else "")
        return block(f"const int32_t t = (int32_t)(int8_t)c.r[0] * (int8_t)({src});", "c.r[0] = (c.r[0] & 0xffff0000u) | ((uint32_t)t & 0xffffu);",
                     "c.cf = c.of = t != (int8_t)t;" if live & (CF | OF) else "")
    w = width(ops[0])
    if len(ops) == 2:
        a, b = rd(insn, ops[0]), rd(insn, ops[1], w)
    else:
        a, b = rd(insn, ops[1]), rd(insn, ops[2], w)
    if w == 32:
        return block(f"const int64_t t = (int64_t)(int32_t)({a}) * (int32_t)({b});", "const uint32_t r = (uint32_t)t;", wr(insn, ops[0], "r"),
                     "c.cf = c.of = t != (int64_t)(int32_t)r;" if live & (CF | OF) else "", *result_flags(live, 32))
    return block(f"const int32_t t = (int32_t)(int16_t)({a}) * (int16_t)({b});", "const uint32_t r = (uint32_t)t & 0xffffu;", wr(insn, ops[0], "r"),
                 "c.cf = c.of = t != (int16_t)t;" if live & (CF | OF) else "", *result_flags(live, 16))


def bit_test(insn, ops, m):
    w = width(ops[0])
    update = {"bt": None, "bts": "v | bit", "btr": "v & ~bit", "btc": "v ^ bit"}[m]
    if ops[0].type == cx.X86_OP_MEM and ops[1].type == cx.X86_OP_REG:
        s = [f"const int32_t offset = (int32_t){rd(insn, ops[1])};", f"const uint32_t address = {ea(insn, ops[0])} + (uint32_t)((offset >> 5) * 4);",
             "const uint32_t bit = 1u << (offset & 31);", "const uint32_t v = c.rd32(address);", "c.cf = (v & bit) != 0;"]
        if update:
            s.append(f"c.wr32(address, {update});")
        return block(*s)
    s = [f"const uint32_t bit = 1u << ({rd(insn, ops[1])} & {w - 1}u);", f"const uint32_t v = {rd(insn, ops[0])};", "c.cf = (v & bit) != 0;"]
    if update:
        s.append(wr(insn, ops[0], update))
    return block(*s)


# ---------------------------------------------------------------------------------------------------------------
# x87, decoded from the opcode bytes (Intel's operand order, never a disassembler's spelling)

FPU_ARITH = ["add", "mul", "com", "comp", "sub", "subr", "div", "divr"]


def x87(o):
    insn = o.insn
    raw = bytes(insn.bytes)
    i = 0
    while raw[i] in (0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0x66, 0x67, 0x9b):
        i += 1
    opcode, modrm = raw[i], raw[i + 1]
    reg = (modrm >> 3) & 7
    rm = modrm & 7
    memory = (modrm >> 6) != 3
    mem_op = next((op for op in insn.operands if op.type == cx.X86_OP_MEM), None)
    address = ea(insn, mem_op) if memory else None

    def arith_st0(kind, value):
        if kind == "com":
            return f"fpu_compare(c, c.st(0), {value});"
        if kind == "comp":
            return f"fpu_compare(c, c.st(0), {value}); c.fpop();"
        expr = {"add": "c.st(0) + v", "mul": "c.st(0) * v", "sub": "c.st(0) - v", "subr": "v - c.st(0)",
                "div": "c.st(0) / v", "divr": "v / c.st(0)"}[kind]
        return f"{{ const double v = {value}; c.st(0) = c.fround({expr}); }}"

    if opcode == 0xd8:
        if memory:
            return arith_st0(FPU_ARITH[reg], f"(double)c.rdf32({address})")
        return arith_st0(FPU_ARITH[reg], f"c.st({rm})")
    if opcode == 0xdc and memory:
        return arith_st0(FPU_ARITH[reg], f"c.rdf64({address})")
    if opcode == 0xda and memory:
        return arith_st0(FPU_ARITH[reg], f"(double)(int32_t)c.rd32({address})")
    if opcode == 0xde and memory:
        return arith_st0(FPU_ARITH[reg], f"(double)(int16_t)c.rd16({address})")
    if opcode in (0xdc, 0xde) and not memory:
        pop = " c.fpop();" if opcode == 0xde else ""
        if opcode == 0xde and reg == 3 and rm == 1:
            return "fpu_compare(c, c.st(0), c.st(1)); c.fpop(); c.fpop();"
        expr = {0: "c.st(0) + c.st(i)", 1: "c.st(0) * c.st(i)", 4: "c.st(0) - c.st(i)", 5: "c.st(i) - c.st(0)",
                6: "c.st(0) / c.st(i)", 7: "c.st(i) / c.st(0)"}.get(reg)
        if expr is None:
            raise Unsupported(f"x87 {opcode:02x} {modrm:02x}")
        return f"{{ const unsigned i = {rm}; c.st(i) = c.fround({expr});{pop} }}"
    if opcode == 0xd9:
        if memory:
            if reg == 0:
                return f"c.fpush((double)c.rdf32({address}));"
            if reg == 2:
                return f"c.wrf32({address}, (float)c.st(0));"
            if reg == 3:
                return f"c.wrf32({address}, (float)c.st(0)); c.fpop();"
            if reg == 5:
                return f"c.fcw = c.rd16({address});"
            if reg == 7:
                return f"c.wr16({address}, c.fcw);"
            raise Unsupported(f"x87 d9 /{reg}")
        if reg == 0:
            return f"{{ const double v = c.st({rm}); c.fpush(v); }}"
        if reg == 1:
            return f"{{ const double v = c.st(0); c.st(0) = c.st({rm}); c.st({rm}) = v; }}"
        simple = {0xd0: "", 0xe0: "c.st(0) = -c.st(0);", 0xe1: "c.st(0) = std::fabs(c.st(0));",
                  0xe4: "fpu_compare(c, c.st(0), 0.0);", 0xe8: "c.fpush(1.0);", 0xe9: "c.fpush(3.321928094887362347870319429489);",
                  0xea: "c.fpush(1.442695040888963407359924681001892);", 0xeb: "c.fpush(3.14159265358979323846);",
                  0xec: "c.fpush(0.301029995663981195213738894724493);", 0xed: "c.fpush(0.693147180559945309417232121458);",
                  0xee: "c.fpush(0.0);", 0xf0: "c.st(0) = std::exp2(c.st(0)) - 1.0;",
                  0xf1: "{ const double v = c.st(1) * std::log2(c.st(0)); c.fpop(); c.st(0) = c.fround(v); }",
                  0xf2: "c.st(0) = std::tan(c.st(0)); c.fpush(1.0);",
                  0xf3: "{ const double v = std::atan2(c.st(1), c.st(0)); c.fpop(); c.st(0) = c.fround(v); }",
                  0xf8: "c.st(0) = std::fmod(c.st(0), c.st(1)); c.fsw &= ~0x0400u;",
                  0xf5: "c.st(0) = std::remainder(c.st(0), c.st(1)); c.fsw &= ~0x0400u;",
                  0xfa: "c.st(0) = c.fround(std::sqrt(c.st(0)));",
                  0xfb: "{ const double v = c.st(0); c.st(0) = std::sin(v); c.fpush(std::cos(v)); }",
                  0xfc: "c.st(0) = fpu_round_int(c, c.st(0));", 0xfd: "c.st(0) = std::ldexp(c.st(0), (int)std::trunc(c.st(1)));",
                  0xfe: "c.st(0) = std::sin(c.st(0));", 0xff: "c.st(0) = std::cos(c.st(0));",
                  0xf6: "c.ftop = (c.ftop - 1) & 7;", 0xf7: "c.ftop = (c.ftop + 1) & 7;",
                  0xf4: "{ int e = 0; const double f = std::frexp(c.st(0), &e); c.st(0) = (double)(e - 1); c.fpush(f * 2.0); }"}
        if modrm in simple:
            return simple[modrm]
        raise Unsupported(f"x87 d9 {modrm:02x}")
    if opcode in (0xda, 0xdb) and 0xc0 <= modrm <= 0xdf:
        condition = ["c.cf", "c.zf", "(c.cf | c.zf)", "c.pf"][(modrm - 0xc0) >> 3]
        if opcode == 0xdb:
            condition = f"!{condition}"
        return f"if ({condition}) {{ c.st(0) = c.st({rm}); }}"
    if opcode == 0xda and not memory:
        if modrm == 0xe9:
            return "fpu_compare(c, c.st(0), c.st(1)); c.fpop(); c.fpop();"
        raise Unsupported(f"x87 da {modrm:02x}")
    if opcode == 0xdb:
        if memory:
            if reg == 0:
                return f"c.fpush((double)(int32_t)c.rd32({address}));"
            if reg == 2:
                return f"c.wr32({address}, (uint32_t)fpu_to_int32(c, c.st(0)));"
            if reg == 3:
                return f"c.wr32({address}, (uint32_t)fpu_to_int32(c, c.st(0))); c.fpop();"
            if reg == 5:
                return f"c.fpush(c.rdf80({address}));"
            if reg == 7:
                return f"c.wrf80({address}, c.st(0)); c.fpop();"
            raise Unsupported(f"x87 db /{reg}")
        if modrm == 0xe2:
            return "c.fsw &= 0x7f00u;"
        if modrm == 0xe3:
            return "c.finit();"
        if 0xe8 <= modrm <= 0xf7:
            return f"fpu_compare_eflags(c, c.st(0), c.st({rm}));"
        raise Unsupported(f"x87 db {modrm:02x}")
    if opcode == 0xdd:
        if memory:
            if reg == 0:
                return f"c.fpush(c.rdf64({address}));"
            if reg == 2:
                return f"c.wrf64({address}, c.st(0));"
            if reg == 3:
                return f"c.wrf64({address}, c.st(0)); c.fpop();"
            if reg == 7:
                return f"c.wr16({address}, c.get_fsw());"
            raise Unsupported(f"x87 dd /{reg}")
        if reg == 0:
            return ""
        if reg == 2:
            return f"c.st({rm}) = c.st(0);"
        if reg == 3:
            return f"c.st({rm}) = c.st(0); c.fpop();"
        if reg == 4:
            return f"fpu_compare(c, c.st(0), c.st({rm}));"
        if reg == 5:
            return f"fpu_compare(c, c.st(0), c.st({rm})); c.fpop();"
        raise Unsupported(f"x87 dd {modrm:02x}")
    if opcode == 0xdf:
        if memory:
            if reg == 0:
                return f"c.fpush((double)(int16_t)c.rd16({address}));"
            if reg == 2:
                return f"c.wr16({address}, (uint16_t)fpu_to_int16(c, c.st(0)));"
            if reg == 3:
                return f"c.wr16({address}, (uint16_t)fpu_to_int16(c, c.st(0))); c.fpop();"
            if reg == 5:
                return f"c.fpush((double)(int64_t)c.rd64({address}));"
            if reg == 7:
                return f"c.wr64({address}, (uint64_t)fpu_to_int64(c, c.st(0))); c.fpop();"
            raise Unsupported(f"x87 df /{reg}")
        if modrm == 0xe0:
            return "c.r[0] = (c.r[0] & 0xffff0000u) | c.get_fsw();"
        if 0xe8 <= modrm <= 0xf7:
            return f"fpu_compare_eflags(c, c.st(0), c.st({rm})); c.fpop();"
        raise Unsupported(f"x87 df {modrm:02x}")
    raise Unsupported(f"x87 {opcode:02x} {modrm:02x}")


# ---------------------------------------------------------------------------------------------------------------
# MMX

MMX = {"paddb", "paddw", "paddd", "paddusb", "paddusw", "paddsb", "paddsw", "psubb", "psubw", "psubd", "psubusb", "psubusw",
       "psubsb", "psubsw", "pmullw", "pmulhw", "pmaddwd", "pand", "pandn", "por", "pxor", "psllw", "pslld", "psllq", "psrlw",
       "psrld", "psrlq", "psraw", "psrad", "punpcklbw", "punpcklwd", "punpckldq", "punpckhbw", "punpckhwd", "punpckhdq",
       "packuswb", "packsswb", "packssdw", "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd"}


def mm_reg(insn, op):
    name = reg_name(insn, op.reg)
    if not name.startswith("mm"):
        return None
    return int(name[2:])


def mm_read(insn, op):
    if op.type == cx.X86_OP_REG:
        n = mm_reg(insn, op)
        if n is not None:
            return f"c.mm[{n}]"
        return f"(uint64_t){rd(insn, op)}"
    if op.type == cx.X86_OP_MEM:
        return f"c.rd64({ea(insn, op)})" if op.size == 8 else f"(uint64_t){rd(insn, op)}"
    return f"0x{op.imm & 0xff:x}ull"


MMX_SSE = {"pextrw", "pinsrw", "pshufw", "pavgb", "pavgw", "pminsw", "pmaxsw", "pminub", "pmaxub", "pmovmskb", "psubq",
           "paddq", "pmulhuw", "psadbw", "movntq", "pmuludq"}


def mmx_sse(insn, ops, m):
    """The integer instructions SSE added to the MMX registers."""
    if m == "pextrw":
        return wr(insn, ops[0], f"(uint32_t)((c.mm[{mm_reg(insn, ops[1])}] >> {16 * (ops[2].imm & 3)}) & 0xffffu)")
    if m == "pinsrw":
        d, lane = mm_reg(insn, ops[0]), 16 * (ops[2].imm & 3)
        return f"c.mm[{d}] = (c.mm[{d}] & ~(0xffffull << {lane})) | ((uint64_t)(uint16_t){rd(insn, ops[1])} << {lane});"
    if m == "pshufw":
        return f"c.mm[{mm_reg(insn, ops[0])}] = mmx_pshufw({mm_read(insn, ops[1])}, {ops[2].imm & 0xff});"
    if m == "pmovmskb":
        return wr(insn, ops[0], f"mmx_pmovmskb(c.mm[{mm_reg(insn, ops[1])}])")
    if m == "movntq":
        return f"c.wr64({ea(insn, ops[0])}, c.mm[{mm_reg(insn, ops[1])}]);"
    d = mm_reg(insn, ops[0])
    return f"c.mm[{d}] = mmx_{m}(c.mm[{d}], {mm_read(insn, ops[1])});"


def mmx(insn, ops, m):
    if m in MMX_SSE:
        return mmx_sse(insn, ops, m)
    if m in ("movd", "movq"):
        dst = ops[0]
        if dst.type == cx.X86_OP_REG and mm_reg(insn, dst) is not None:
            value = mm_read(insn, ops[1])
            if m == "movd":
                value = f"(uint64_t)(uint32_t)({value})"
            return f"c.mm[{mm_reg(insn, dst)}] = {value};"
        src = mm_read(insn, ops[1])
        if m == "movd":
            return wr(insn, dst, f"(uint32_t)({src})")
        return f"c.wr64({ea(insn, dst)}, {src});"
    d = mm_reg(insn, ops[0])
    return f"c.mm[{d}] = mmx_{m}(c.mm[{d}], {mm_read(insn, ops[1])});"


# ---------------------------------------------------------------------------------------------------------------
# SSE (Pentium III): the XMM registers are host __m128 values and each instruction is its host intrinsic.

SSE_PACKED = {"addps": "_mm_add_ps", "subps": "_mm_sub_ps", "mulps": "_mm_mul_ps", "divps": "_mm_div_ps",
              "maxps": "_mm_max_ps", "minps": "_mm_min_ps", "andps": "_mm_and_ps", "andnps": "_mm_andnot_ps",
              "orps": "_mm_or_ps", "xorps": "_mm_xor_ps", "unpcklps": "_mm_unpacklo_ps", "unpckhps": "_mm_unpackhi_ps"}
SSE_SCALAR = {"addss": "_mm_add_ss", "subss": "_mm_sub_ss", "mulss": "_mm_mul_ss", "divss": "_mm_div_ss",
              "maxss": "_mm_max_ss", "minss": "_mm_min_ss"}
SSE_UNARY = {"sqrtps": "_mm_sqrt_ps", "rcpps": "_mm_rcp_ps", "rsqrtps": "_mm_rsqrt_ps"}
SSE_UNARY_SCALAR = {"sqrtss": "_mm_sqrt_ss", "rcpss": "_mm_rcp_ss", "rsqrtss": "_mm_rsqrt_ss"}
SSE_COMPARE = ["_mm_cmpeq", "_mm_cmplt", "_mm_cmple", "_mm_cmpunord", "_mm_cmpneq", "_mm_cmpnlt", "_mm_cmpnle", "_mm_cmpord"]
SSE = {*SSE_PACKED, *SSE_SCALAR, *SSE_UNARY, *SSE_UNARY_SCALAR, "movss", "movaps", "movups", "movntps", "movlps", "movhps",
       "movlhps", "movhlps", "shufps", "cmpps", "cmpss", "comiss", "ucomiss", "cvtsi2ss", "cvttss2si", "cvtss2si",
       "cvtpi2ps", "cvtps2pi", "cvttps2pi", "movmskps", "ldmxcsr", "stmxcsr"}


def xmm_reg(insn, op):
    if op.type != cx.X86_OP_REG:
        return None
    name = reg_name(insn, op.reg)
    return int(name[3:]) if name.startswith("xmm") else None


def xmm_read(insn, op):
    """An XMM operand as __m128; memory operands load the operand's size into the low lanes."""
    n = xmm_reg(insn, op)
    if n is not None:
        return f"c.xmm[{n}]"
    if op.type != cx.X86_OP_MEM:
        raise Unsupported("xmm operand")
    address = ea(insn, op)
    if op.size == 16:
        return f"_mm_loadu_ps((const float*)c.host({address}))"
    if op.size == 8:
        return f"sse_load_low(_mm_setzero_ps(), c.host({address}))"
    if op.size == 4:
        return f"_mm_load_ss((const float*)c.host({address}))"
    raise Unsupported(f"memory size {op.size}")


def sse(insn, ops, m, xbox=False):
    d = xmm_reg(insn, ops[0])
    if xbox and m in ("rcpss", "rcpps", "rsqrtss", "rsqrtps"):
        scalar = m.endswith("ss")
        root = "true" if m.startswith("rsqrt") else "false"
        estimate = f"pentium3_estimate<{root}, {1 if scalar else 4}>({xmm_read(insn, ops[1])})"
        if scalar:
            estimate = f"_mm_move_ss(c.xmm[{d}], {estimate})"
        return f"c.xmm[{d}] = {estimate};"
    if m in SSE_PACKED:
        return f"c.xmm[{d}] = {SSE_PACKED[m]}(c.xmm[{d}], {xmm_read(insn, ops[1])});"
    if m in SSE_SCALAR:
        return f"c.xmm[{d}] = {SSE_SCALAR[m]}(c.xmm[{d}], {xmm_read(insn, ops[1])});"
    if m in SSE_UNARY:
        return f"c.xmm[{d}] = {SSE_UNARY[m]}({xmm_read(insn, ops[1])});"
    if m in SSE_UNARY_SCALAR:
        return f"c.xmm[{d}] = _mm_move_ss(c.xmm[{d}], {SSE_UNARY_SCALAR[m]}({xmm_read(insn, ops[1])}));"
    if m in ("cmpps", "cmpss"):
        suffix = "_ps" if m == "cmpps" else "_ss"
        return f"c.xmm[{d}] = {SSE_COMPARE[ops[2].imm & 7]}{suffix}(c.xmm[{d}], {xmm_read(insn, ops[1])});"
    if m == "shufps":
        return f"c.xmm[{d}] = _mm_shuffle_ps(c.xmm[{d}], {xmm_read(insn, ops[1])}, {ops[2].imm & 0xff});"
    if m in ("movaps", "movups", "movntps"):
        if d is not None:
            return f"c.xmm[{d}] = {xmm_read(insn, ops[1])};"
        return f"_mm_storeu_ps((float*)c.host({ea(insn, ops[0])}), c.xmm[{xmm_reg(insn, ops[1])}]);"
    if m == "movss":
        s = xmm_reg(insn, ops[1])
        if d is not None and s is not None:
            return f"c.xmm[{d}] = _mm_move_ss(c.xmm[{d}], c.xmm[{s}]);"
        if d is not None:
            return f"c.xmm[{d}] = {xmm_read(insn, ops[1])};"
        return f"_mm_store_ss((float*)c.host({ea(insn, ops[0])}), c.xmm[{s}]);"
    if m in ("movlps", "movhps"):
        half = "low" if m == "movlps" else "high"
        if d is not None:
            return f"c.xmm[{d}] = sse_load_{half}(c.xmm[{d}], c.host({ea(insn, ops[1])}));"
        return f"sse_store_{half}(c.host({ea(insn, ops[0])}), c.xmm[{xmm_reg(insn, ops[1])}]);"
    if m == "movlhps":
        return f"c.xmm[{d}] = _mm_movelh_ps(c.xmm[{d}], c.xmm[{xmm_reg(insn, ops[1])}]);"
    if m == "movhlps":
        return f"c.xmm[{d}] = _mm_movehl_ps(c.xmm[{d}], c.xmm[{xmm_reg(insn, ops[1])}]);"
    if m in ("comiss", "ucomiss"):
        return f"sse_compare(c, _mm_cvtss_f32(c.xmm[{d}]), _mm_cvtss_f32({xmm_read(insn, ops[1])}));"
    if m == "cvtsi2ss":
        return f"c.xmm[{d}] = _mm_cvtsi32_ss(c.xmm[{d}], (int)({rd(insn, ops[1])}));"
    if m in ("cvttss2si", "cvtss2si"):
        convert = "_mm_cvttss_si32" if m == "cvttss2si" else "_mm_cvtss_si32"
        return wr(insn, ops[0], f"(uint32_t){convert}({xmm_read(insn, ops[1])})")
    if m == "cvtpi2ps":
        return f"c.xmm[{d}] = sse_cvtpi2ps(c.xmm[{d}], {mm_read(insn, ops[1])});"
    if m in ("cvtps2pi", "cvttps2pi"):
        return f"c.mm[{mm_reg(insn, ops[0])}] = sse_{m}({xmm_read(insn, ops[1])});"
    if m == "movmskps":
        return wr(insn, ops[0], f"(uint32_t)_mm_movemask_ps(c.xmm[{xmm_reg(insn, ops[1])}])")
    if m == "ldmxcsr":
        return f"sse_set_mxcsr(c, c.rd32({ea(insn, ops[0])}));"
    if m == "stmxcsr":
        return f"c.wr32({ea(insn, ops[0])}, c.mxcsr);"
    raise Unsupported(m)


# ---------------------------------------------------------------------------------------------------------------
# Discovery


def discover(image, strong, weak):
    """Recursive descent. A weak seed that reaches a suspicious instruction, leaves .text or runs into the middle of
    an instruction is rejected with everything only it reached."""
    known = {}
    interior = set()
    pointers = set()
    code_seeds = collections.deque()

    def walk(start, accept_bad):
        found, stack = {}, [start]
        found_interior = set()
        while stack:
            pc = stack.pop()
            while True:
                if pc in known or pc in found:
                    break
                if pc in interior or pc in found_interior:
                    if not accept_bad:
                        return None
                    break
                insn = decode_at(image, pc)
                if insn is None:
                    if not accept_bad:
                        return None
                    break
                o = Op(insn)
                prepare(o)
                if o.bad and not accept_bad:
                    return None
                body = range(pc + 1, pc + insn.size)
                if not accept_bad and any(a in known or a in found for a in body):
                    return None
                found[pc] = o
                found_interior.update(body)
                if o.target is not None:
                    if not image.in_text(o.target):
                        if not accept_bad:
                            return None
                    else:
                        stack.append(o.target)
                if o.kind in ("jmp", "ijmp", "ret", "stop"):
                    break
                pc = o.next
        return found

    def accept(found):
        known.update(found)
        for o in found.values():
            interior.update(range(o.pc + 1, o.next))
            values = [v for v in o.imm_pointers if image.in_text(v)]
            if o.jump_table is not None:
                values += image.table_at(o.jump_table)
            for value in values:
                if value not in pointers:
                    pointers.add(value)
                    code_seeds.append(value)

    for seed in strong:
        accept(walk(seed, True) or {})
    rejected = 0
    # Popped from the end: 16-byte aligned words (where MSVC starts functions) first, in address order.
    data_seeds = sorted(set(weak), key=lambda a: (a % 16 == 0, -a))
    tried = set()
    # Pointers taken from accepted code are tried before any raw data word, and likely function starts before other
    # words, so a data word that happens to point into real code cannot claim its bytes first.
    while code_seeds or data_seeds:
        seed = code_seeds.popleft() if code_seeds else data_seeds.pop()
        if seed in tried:
            continue
        tried.add(seed)
        if seed in known:
            continue
        result = walk(seed, False)
        if result is None:
            rejected += 1
            continue
        accept(result)
    return known, rejected


def analyse_flags(known):
    """Backward liveness of the six arithmetic flags over the discovered control flow."""
    order = sorted(known, reverse=True)
    live_in = {pc: 0 for pc in known}
    changed = True
    while changed:
        changed = False
        for pc in order:
            o = known[pc]
            if o.kind in ("ret", "ijmp", "stop"):
                out = ALL
            elif o.kind in ("call", "icall"):
                out = 0
            else:
                out = 0
                successors = []
                if o.kind != "jmp":
                    successors.append(o.next)
                if o.target is not None:
                    successors.append(o.target)
                for s in successors:
                    out |= live_in[s] if s in known else ALL
            o.live_out = out
            value = o.use | (out & ~o.kill)
            if value != live_in[pc]:
                live_in[pc] = value
                changed = True


# ---------------------------------------------------------------------------------------------------------------
# Emission


def inline_call_tree(root, known, native):
    """Collect a selected bounded routine and its direct callees in dependency order."""
    functions = {}
    visiting = set()

    def visit(entry):
        if entry in functions:
            return
        if entry in visiting:
            raise ValueError(f"Recursive inline call at {entry:#x}")
        visiting.add(entry)
        pcs = set()
        pending = [entry]
        while pending:
            pc = pending.pop()
            if pc in pcs:
                continue
            if pc not in known or pc in native:
                raise ValueError(f"External or native instruction in inline call tree at {pc:#x}")
            op = known[pc]
            pcs.add(pc)
            if op.kind == "ret":
                continue
            if op.kind == "call":
                visit(op.target)
            elif op.kind in ("jmp", "jcc"):
                if op.target <= pc:
                    raise ValueError(f"Backward branch in inline call tree at {pc:#x}")
                pending.append(op.target)
            elif op.kind != "op":
                raise ValueError(f"Unexpected {op.kind} in inline call tree at {pc:#x}")
            if op.kind != "jmp":
                pending.append(op.next)
        functions[entry] = pcs
        visiting.remove(entry)

    visit(root)
    return functions


def emit_page(page, pcs, known, native, stats, xbox=False, inline_roots=(), routine=None):
    pcs = sorted(pcs)
    present = set(pcs)
    in_page = lambda a: a in present and a not in native
    labels = set()
    for pc in pcs:
        o = known[pc]
        if o.target is not None and in_page(o.target):
            labels.add(o.target)
    for index, pc in enumerate(pcs):
        o = known[pc]
        following = pcs[index + 1] if index + 1 < len(pcs) else None
        if o.kind in ("op", "jcc", "call") and following != o.next and in_page(o.next):
            labels.add(o.next)

    def jump(target):
        if in_page(target):
            return f"goto L_{target:08x};"
        return f"return 0x{target:08x}u;"

    out = [f"uint32_t page_{page:08x}(Cpu& c, uint32_t pc)", "{", "    switch (pc)", "    {"]
    if routine is not None:
        out = [f"static inline uint32_t routine_{routine:08x}(Cpu& c)", "{", f"    switch (0x{routine:08x}u)", "    {"]
    for index, pc in enumerate(pcs):
        o = known[pc]
        following = pcs[index + 1] if index + 1 < len(pcs) else None
        if pc in native and index:
            out.append(f"        return 0x{pc:08x}u;")
        label = f" L_{pc:08x}:" if pc in labels else ""
        out.append(f"    case 0x{pc:08x}u:{label} // {o.insn.mnemonic} {o.insn.op_str}")
        try:
            if routine is None and pc in inline_roots:
                code = f"return routine_{pc:08x}(c);"
            elif o.kind == "op":
                code = translate(o, xbox)
            elif o.kind == "jcc":
                if o.base == "loop":
                    cond = "--c.r[1] != 0"
                elif o.base in ("jecxz",):
                    cond = "c.r[1] == 0"
                else:
                    cond = CONDITIONS[o.cond_name][0]
                code = f"if ({cond}) {{ {jump(o.target)} }}"
            elif o.kind == "jmp":
                code = jump(o.target)
            elif o.kind == "call":
                if routine is None:
                    code = f"c.push32(0x{o.next:08x}u); {jump(o.target)}"
                else:
                    enter = f"c.eip = 0x{o.target:08x}u; " if pc // PAGE != o.target // PAGE else ""
                    code = (f"c.push32(0x{o.next:08x}u); {enter}"
                            f"{{ const uint32_t target = routine_{o.target:08x}(c); "
                            f"if (target != 0x{o.next:08x}u) return target; }} c.eip = 0x{o.next:08x}u;")
            elif o.kind == "icall":
                code = f"{{ const uint32_t target = {rd(o.insn, o.insn.operands[0])}; c.push32(0x{o.next:08x}u); return target; }}"
            elif o.kind == "ijmp":
                code = f"return {rd(o.insn, o.insn.operands[0])};"
            elif o.kind == "ret":
                pop = o.insn.operands[0].imm if o.insn.operands else 0
                code = f"{{ const uint32_t target = c.pop32(); c.r[4] += {pop}u; return target; }}" if pop else "return c.pop32();"
            else:
                code = f"return c.stop(0x{pc:08x}u, \"{o.insn.mnemonic} {o.insn.op_str}\");"
        except Unsupported as e:
            stats[str(e).split()[0]] = stats.get(str(e).split()[0], 0) + 1
            stats.setdefault("examples", {}).setdefault(str(e), []).append(f"{pc:08x} {o.insn.mnemonic} {o.insn.op_str}")
            code = f"return c.unsupported(0x{pc:08x}u, \"{o.insn.mnemonic} {o.insn.op_str}\");"
            o.kind = "stop"
        if code:
            out.append(f"        {code}")
        if o.kind in ("op", "jcc", "call") and following != o.next:
            if o.kind == "call" and routine is None:
                pass
            elif in_page(o.next):
                out.append(f"        goto L_{o.next:08x};")
            else:
                out.append(f"        return 0x{o.next:08x}u;")
        elif o.kind in ("op", "jcc") and o.next in native:
            out.append(f"        return 0x{o.next:08x}u;")
    fallback = f"0x{routine:08x}u" if routine is not None else "pc"
    out += ["    default:", f"        return c.untranslated({fallback});", "    }", "}", ""]
    return "\n".join(out)


def read_seeds(paths):
    seeds = []
    for path in paths:
        p = Path(path)
        if not p.exists():
            continue
        for line in p.read_text().splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            seeds.append(int(line.split()[0], 16))
    return seeds


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe")
    parser.add_argument("seeds", nargs="*")
    parser.add_argument("--out", required=True)
    parser.add_argument("--native", help="native_functions.cpp: addresses of functions replaced by native code")
    parser.add_argument("--callback-table", action="append", default=[], metavar="START:END",
                        help="half-open guest address range of verified 32-bit startup callbacks")
    parser.add_argument("--code-sections", help="comma-separated names of the sections that hold code")
    parser.add_argument("--roots-only", action="store_true", help="translate calls reachable from explicit seeds in a single compilation unit")
    parser.add_argument("--report", action="store_true", help="list examples of every untranslatable instruction")
    parser.add_argument("--inline-call-tree", action="append", type=lambda n: int(n, 0), default=[],
                        help="compile a bounded routine and its direct callees together at this entry")
    args = parser.parse_args()
    native = set()
    if args.native:
        native = {int(m, 16) for m in re.findall(r"\{\s*0x([0-9a-fA-F]{8})\s*,", Path(args.native).read_text())}
    image = Image(args.exe, args.code_sections.split(",") if args.code_sections else None)
    strong = read_seeds(args.seeds)
    for bounds in args.callback_table:
        start, end = (int(part, 0) for part in bounds.split(":"))
        if start >= end or (start | end) & 3:
            parser.error(f"Invalid callback table range: {bounds}")
        for _, base, _, data, _ in image.sections:
            if base <= start and end <= base + len(data):
                for (target,) in struct.iter_unpack("<I", data[start - base:end - base]):
                    if target in (0, 0xffffffff):
                        continue
                    if not image.in_text(target):
                        parser.error(f"Callback table {bounds} points outside code: 0x{target:08x}")
                    strong.append(target)
                break
        else:
            parser.error(f"Unmapped callback table: {bounds}")
    weak = set()
    if args.roots_only:
        if not strong:
            parser.error("--roots-only needs a gameplay entry address")
    else:
        strong.insert(0, image.entry)
        for name, base, vsize, data, flags in image.sections:
            for offset in range(0, len(data) - 3, 4):
                value = struct.unpack_from("<I", data, offset)[0]
                if image.in_text(value):
                    weak.add(value)
    known, rejected = discover(image, strong, weak)
    analyse_flags(known)
    pages = {}
    for pc in known:
        pages.setdefault(pc & ~(PAGE - 1), []).append(pc)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for root in args.inline_call_tree:
        if root not in known:
            parser.error(f"Inline call tree root is undiscovered: {root:#x}")
    page_list = sorted(pages)
    files = 1 if args.roots_only else FILES
    chunks = [[p for p in page_list if (p >> 12) % files == i] for i in range(files)]
    header = '#include "cpu.h"\n#include "x86_ops.h"\n\n'
    stats = {}
    for index, chunk in enumerate(chunks):
        routines = {}
        for root in args.inline_call_tree:
            if (root & ~(PAGE - 1)) in chunk:
                routines.update(inline_call_tree(root, known, native))
        pages_code = "".join(emit_page(0, pcs, known, native, stats, image.is_xbe, routine=entry)
                             for entry, pcs in routines.items())
        pages_code += "".join(emit_page(page, pages[page], known, native, stats, image.is_xbe, args.inline_call_tree)
                              for page in sorted(chunk))
        estimates_header = '#include "pentium3_estimates.h"\n\n' if "pentium3_estimate<" in pages_code else ""
        body = header + estimates_header + pages_code
        path = out / f"code_{index:03d}.cpp"
        if not path.exists() or path.read_text() != body:
            path.write_text(body)
    table = ['#include "cpu.h"', "", *[f"uint32_t page_{p:08x}(Cpu&, uint32_t);" for p in page_list], "",
             f"const uint64_t code_fnv = 0x{image.text_fnv:016x}ull;",
             f"const uint32_t code_base = 0x{image.text_base:08x}u;",
             f"const uint32_t code_pages = {(image.text_end - image.text_base + PAGE - 1) // PAGE}u;",
             "void register_pages(PageFunction* table)", "{"]
    table += [f"    table[(0x{p:08x}u - code_base) >> 12] = page_{p:08x};" for p in page_list]
    table += ["}", ""]
    body = "\n".join(table)
    path = out / "code_pages.cpp"
    if not path.exists() or path.read_text() != body:
        path.write_text(body)
    examples = stats.pop("examples", {})
    unsupported = ", ".join(f"{k}:{v}" for k, v in sorted(stats.items(), key=lambda kv: -kv[1]))
    print(f"translated {len(known)} instructions in {len(pages)} pages; {len(weak)} weak seeds, {rejected} rejected"
          + (f"; untranslatable: {unsupported}" if unsupported else ""))
    if args.report:
        for reason, where in sorted(examples.items(), key=lambda kv: -len(kv[1])):
            print(f"  {reason} ({len(where)}): " + "; ".join(where[:4]))


if __name__ == "__main__":
    main()
