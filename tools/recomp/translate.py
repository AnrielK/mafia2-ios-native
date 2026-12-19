# x86 -> C translation of whole functions (stage 2 of the recompiler).
#
# Each guest function becomes `void f_<va>(Ctx* c)`. Its instructions are emitted in address order with a label at
# every branch target; a fall-through to an instruction that is not the next one emitted becomes a goto. Guest calls
# push the real return address on the guest stack and call the callee's C function (or Dispatch for computed
# targets); `ret n` pops it again, so the guest stack is exactly the original's. Flags are written per instruction into
# separate fields of Ctx; the C compiler removes those nobody reads.
#
# Supported so far: the integer instruction set used by compiled C/C++ code, string instructions with rep, switch
# tables. x87 and SSE come next; a function using anything not handled raises Unsupported and is listed as such.
import os
import re
import capstone
import pefile
from capstone import x86 as X

REG32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
REG16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"]
REG8L = ["al", "cl", "dl", "bl"]
REG8H = ["ah", "ch", "dh", "bh"]
SEGMENTS = {"cs": 0x23, "ds": 0x2b, "es": 0x2b, "ss": 0x2b, "fs": 0x53, "gs": 0x2b}


class Unsupported(Exception):
    pass


class Image:
    def __init__(self, path, base=None):
        self.pe = pefile.PE(path)
        if base is not None and base != self.pe.OPTIONAL_HEADER.ImageBase:
            self.pe.relocate_image(base)  # a DLL translated for the address the runtime loads it at
            self.pe.OPTIONAL_HEADER.ImageBase = base
        self.base = self.pe.OPTIONAL_HEADER.ImageBase
        self.mem = self.pe.get_memory_mapped_image()
        self.exec_ranges = [(self.base + s.VirtualAddress, self.base + s.VirtualAddress + s.Misc_VirtualSize)
                            for s in self.pe.sections if s.Characteristics & 0x20000000]
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.cache = {}

    def is_code(self, va):
        return any(a <= va < b for a, b in self.exec_ranges)

    def u32(self, va):
        o = va - self.base
        return int.from_bytes(self.mem[o:o + 4], "little") if 0 <= o <= len(self.mem) - 4 else None

    def insn(self, va):
        if va not in self.cache:
            o = va - self.base
            i = next(self.md.disasm(bytes(self.mem[o:o + 16]), va, 1), None)
            if i is not None and (i.mnemonic.startswith("bnd ") or i.mnemonic in ALIASES):
                i = Renamed(i, ALIASES.get(i.mnemonic, i.mnemonic[4:]))
            self.cache[va] = i
        return self.cache[va]


# Spellings capstone gives that are plain instructions: the MPX prefix on branches (bnd jne = jne), the alias encoding
# of fstp (DF D8+i)
ALIASES = {"fstpnce": "fstp"}


SETJMP = set()  # the setjmp functions (main fills it)


class Renamed:
    """A capstone instruction with another mnemonic; everything else is the original's."""

    def __init__(self, ins, mnemonic):
        self._ins, self.mnemonic = ins, mnemonic

    def __getattr__(self, name):
        return getattr(self._ins, name)


def walk(img, start, func_starts):
    """Instructions of the function at `start` (same rules as discover.py): {va: insn}, set of branch targets,
    switch tables {jmp va: [targets]}."""
    insns, targets, switches = {}, {start}, {}
    work = [start]
    while work:
        va = work.pop()
        cmp_imm = bound = None  # "cmp reg, N" then "ja": the switch index below it is at most N (MSVC's bound check)
        while True:
            if va in insns or not img.is_code(va):
                break
            ins = img.insn(va)
            if ins is None:
                if va == start:
                    raise Unsupported("undecodable at %08x" % va)
                # a branch into garbage (a jump table entry or a branch the compiler never takes): that path goes
                # through Dispatch and reports itself only if it is ever taken; the rest of the function is fine
                break
            insns[va] = ins
            m, ops, nxt = ins.mnemonic, ins.operands, va + ins.size
            if m == "cmp" and len(ops) == 2 and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_IMM:
                cmp_imm, bound = (ops[0].reg, ops[1].imm & 0xffffffff), None
            elif m in ("ja", "jae") and cmp_imm:
                bound, cmp_imm = (cmp_imm[0], cmp_imm[1] + (1 if m == "ja" else 0)), None
            elif m != "jmp":
                cmp_imm = None
                if bound and len(ops) and ops[0].type == X.X86_OP_REG and ops[0].reg == bound[0]:
                    bound = None  # the index register changed after the check
            if m == "jmp":
                if ops[0].type == X.X86_OP_IMM:
                    t = ops[0].imm & 0xffffffff
                    if t not in func_starts or t == start:
                        targets.add(t)
                        work.append(t)
                elif ops[0].type == X.X86_OP_MEM and ops[0].mem.base == 0 and ops[0].mem.scale == 4 and ops[0].mem.index:
                    tbl, lst = ops[0].mem.disp & 0xffffffff, []
                    skipped = 0
                    if bound and bound[0] == ops[0].mem.index and 0 < bound[1] <= 4096:
                        # the bound check gives the table's exact size: no guessing where it ends
                        lst = [img.u32(tbl + 4 * k) for k in range(bound[1])]
                        if all(v is not None and img.is_code(v) for v in lst):
                            switches[va] = lst
                            for t in lst:
                                targets.add(t)
                                work.append(t)
                            break
                        lst = []
                    while len(lst) < 4096:
                        v = img.u32(tbl)
                        if v is None or not img.is_code(v) or (tbl in insns and lst):
                            if not lst and skipped < 3 and v is not None:
                                skipped += 1  # tables whose first entries are never used (the CRT's memcpy)
                                tbl += 4
                                continue
                            break
                        lst.append(v)
                        tbl += 4
                    # None marks a table that may be incomplete (leading entries skipped, a negative index into it):
                    # its jump falls back to every instruction of the function
                    # entries below the table address: an index that counts up to zero (the CRT's memmove reads
                    # [table_end + ecx*4] with a negative ecx)
                    back, k = [], 1
                    base = ops[0].mem.disp & 0xffffffff
                    while k <= 64:
                        v = img.u32(base - 4 * k)
                        if v is None or not img.is_code(v) or abs(v - va) > 0x10000 or (base - 4 * k) in insns:
                            break
                        back.append(v)
                        k += 1
                    lst += back
                    switches[va] = lst + ([None] if skipped or back or len(lst) < 2 else [])
                    for t in lst:
                        targets.add(t)
                        work.append(t)
                break
            if (m.startswith("j") or m.startswith("loop")) and m != "jmp":
                t = ops[0].imm & 0xffffffff
                targets.add(t)
                work.append(t)
            if m in ("ret", "retf", "int3", "hlt", "ud2"):
                break
            va = nxt
    return insns, targets, switches


COND = {
    "o": "c->of", "no": "!c->of", "b": "c->cf", "ae": "!c->cf", "e": "c->zf", "ne": "!c->zf",
    "be": "(c->cf | c->zf)", "a": "!(c->cf | c->zf)", "s": "c->sf", "ns": "!c->sf", "p": "c->pf", "np": "!c->pf",
    "l": "(c->sf != c->of)", "ge": "(c->sf == c->of)", "le": "(c->zf | (c->sf != c->of))",
    "g": "!(c->zf | (c->sf != c->of))",
}


def cond_of(m, prefix):
    s = m[len(prefix):]
    s = {"z": "e", "nz": "ne", "c": "b", "nc": "ae", "nae": "b", "nb": "ae", "na": "be", "nbe": "a", "pe": "p",
         "po": "np", "nge": "l", "nl": "ge", "ng": "le", "nle": "g"}.get(s, s)
    if s not in COND:
        raise Unsupported("condition " + m)
    return COND[s]


class Fn:
    def __init__(self, img, start, func_starts, names):
        self.img, self.start, self.func_starts, self.names = img, start, func_starts, names
        self.insns, self.targets, self.switches = walk(img, start, func_starts)
        self.out = []

    # ---- operands ----
    def regname(self, r):
        return self.img.md.reg_name(r)

    def reg_read(self, name):
        if name in REG32:
            return "c->r[%d]" % REG32.index(name)
        if name in REG16:
            return "(c->r[%d] & 0xffffu)" % REG16.index(name)
        if name in REG8L:
            return "(c->r[%d] & 0xffu)" % REG8L.index(name)
        if name in REG8H:
            return "((c->r[%d] >> 8) & 0xffu)" % REG8H.index(name)
        if name in SEGMENTS:
            return "0x%xu" % SEGMENTS[name]  # the selectors of a 32-bit Windows process
        raise Unsupported("register " + name)

    def reg_write(self, name, v):
        if name in REG32:
            return "c->r[%d] = (uint32_t)(%s);" % (REG32.index(name), v)
        if name in REG16:
            i = REG16.index(name)
            return "c->r[%d] = (c->r[%d] & 0xffff0000u) | ((uint32_t)(%s) & 0xffffu);" % (i, i, v)
        if name in REG8L:
            i = REG8L.index(name)
            return "c->r[%d] = (c->r[%d] & 0xffffff00u) | ((uint32_t)(%s) & 0xffu);" % (i, i, v)
        if name in REG8H:
            i = REG8H.index(name)
            return "c->r[%d] = (c->r[%d] & 0xffff00ffu) | (((uint32_t)(%s) & 0xffu) << 8);" % (i, i, v)
        if name in SEGMENTS and name != "fs":
            return "(void)(%s); /* %s: flat, the selectors never change */" % (v, name)
        raise Unsupported("register " + name)

    def addr(self, op):
        m = op.mem
        parts = []
        if m.base:
            parts.append(self.reg_read(self.regname(m.base)))
        if m.index:
            parts.append("%s * %du" % (self.reg_read(self.regname(m.index)), m.scale))
        parts.append("0x%xu" % (m.disp & 0xffffffff))
        if m.segment and self.regname(m.segment) == "fs":
            parts.append("c->fs_base")
        elif m.segment and self.regname(m.segment) not in ("ds", "ss", "es", "cs"):
            raise Unsupported("segment")
        return "(uint32_t)(" + " + ".join(parts) + ")"

    def read(self, op, size=None):
        size = size or op.size
        if op.type == X.X86_OP_REG:
            return self.reg_read(self.regname(op.reg))
        if op.type == X.X86_OP_IMM:
            return "0x%xu" % (op.imm & ((1 << (8 * size)) - 1))
        if op.type == X.X86_OP_MEM:
            return "(uint32_t)R%d(%s)" % (8 * size, self.addr(op)) if size < 8 else "R64(%s)" % self.addr(op)
        raise Unsupported("operand")

    def write(self, op, v, size=None):
        size = size or op.size
        if op.type == X.X86_OP_REG:
            return self.reg_write(self.regname(op.reg), v)
        if op.type == X.X86_OP_MEM:
            return "W%d(%s, %s);" % (8 * size, self.addr(op), v)
        raise Unsupported("write operand")

    # ---- flags ----
    @staticmethod
    def szp(res, n):
        return ("c->zf = (%s) == 0; c->sf = ((%s) >> %d) & 1; c->pf = Parity(%s);" % (res, res, n - 1, res))

    def label(self, va):
        return "L_%08x" % va

    def call_to(self, t):
        if t in self.names:
            return "%s(c);" % self.names[t]
        return "{ static GuestIc ic_; DispatchIC(c, 0x%08xu, &ic_); }" % t

    # ---- instructions ----
    def ins(self, ins):
        m, ops, nxt = ins.mnemonic, ins.operands, ins.address + ins.size
        e = self.out.append
        rep = ""
        if m.split(" ", 1)[0] in ("rep", "repe", "repne", "repz", "repnz") and " " in m:
            rep, m = m.split(" ", 1)
            rep = {"repz": "repe", "repnz": "repne"}.get(rep, rep)
            if not re.match(r"(movs|stos|lods|scas|cmps)[bwd]$", m) or any(self.is_x(o) for o in ops):
                rep = ""  # "repz ret" and other prefixes that do nothing
        if m.startswith("lock "):
            m = m[5:]
            e("/* lock */")
        n = ops[0].size * 8 if ops else 32
        M = "0x%xu" % ((1 << n) - 1) if n < 32 else "0xffffffffu"
        S = "0x%xu" % (1 << (n - 1))

        if m in ("nop", "fwait", "wait", "pause") or m.startswith("prefetch"):
            return
        if m == "mov":
            e(self.write(ops[0], self.read(ops[1])))
        elif m in ("movzx", "movsx"):
            s = ops[1].size * 8
            v = self.read(ops[1])
            if m == "movsx":
                v = "(uint32_t)(int32_t)(int%d_t)(%s)" % (s, v)
            e(self.write(ops[0], v))
        elif m == "lea":
            e(self.write(ops[0], self.addr(ops[1])))
        elif m in ("add", "adc", "sub", "sbb", "cmp"):
            a, b = self.read(ops[0]), self.read(ops[1], ops[0].size)
            cin = "c->cf" if m in ("adc", "sbb") else "0"
            e("{ uint64_t a = %s, b = %s, ci = %s;" % (a, b, cin))
            if m in ("add", "adc"):
                e("  uint64_t t = a + b + ci; uint32_t r = (uint32_t)t & %s;" % M)
                e("  c->cf = t > %s; c->of = ((a ^ r) & (b ^ r) & %s) != 0;" % (M, S))
            else:
                e("  uint32_t r = (uint32_t)(a - b - ci) & %s;" % M)
                e("  c->cf = a < b + ci; c->of = ((a ^ b) & (a ^ r) & %s) != 0;" % S)
            e("  c->af = ((a ^ b ^ r) & 0x10) != 0; " + self.szp("r", n))
            if m != "cmp":
                e("  " + self.write(ops[0], "r"))
            e("}")
        elif m in ("and", "or", "xor", "test"):
            a, b = self.read(ops[0]), self.read(ops[1], ops[0].size)
            op = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            if m == "xor" and ops[0].type == X.X86_OP_REG and ops[1].type == X.X86_OP_REG and ops[0].reg == ops[1].reg:
                a = b = "0u"
            e("{ uint32_t r = (%s %s %s) & %s; c->cf = 0; c->of = 0; c->af = 0; %s" % (a, op, b, M, self.szp("r", n)))
            if m != "test":
                e("  " + self.write(ops[0], "r"))
            e("}")
        elif m in ("inc", "dec"):
            a = self.read(ops[0])
            d = "+ 1" if m == "inc" else "- 1"
            e("{ uint32_t a = %s, r = (a %s) & %s; c->of = r == %s; c->af = ((a ^ r) & 0x10) != 0; %s" % (
                a, d, M, S if m == "inc" else "(%s - 1)" % S, self.szp("r", n)))
            e("  " + self.write(ops[0], "r") + " }")
        elif m == "neg":
            a = self.read(ops[0])
            e("{ uint32_t a = %s, r = (0u - a) & %s; c->cf = a != 0; c->of = a == %s; c->af = ((a ^ r) & 0x10) != 0; %s" % (
                a, M, S, self.szp("r", n)))
            e("  " + self.write(ops[0], "r") + " }")
        elif m == "not":
            e(self.write(ops[0], "(~%s) & %s" % (self.read(ops[0]), M)))
        elif m in ("shl", "sal", "shr", "sar", "rol", "ror"):
            a = self.read(ops[0])
            cnt = self.read(ops[1]) if len(ops) > 1 else "1u"
            e("{ uint32_t k = (%s) & 31u; if (k) { uint32_t a = %s, r;" % (cnt, a))
            if m in ("shl", "sal"):
                e("  r = (uint32_t)(((uint64_t)a << k) & %s); c->cf = k <= %d ? (uint32_t)(((uint64_t)a >> (%d - k)) & 1) : 0;" % (M, n, n))
                e("  c->of = ((r >> %d) & 1) ^ c->cf; c->af = 0; %s" % (n - 1, self.szp("r", n)))
            elif m == "shr":
                e("  r = k < 32 ? (a >> k) : 0; c->cf = (uint32_t)(((uint64_t)a >> (k - 1)) & 1);")
                e("  c->of = (a >> %d) & 1; c->af = 0; %s" % (n - 1, self.szp("r", n)))
            elif m == "sar":
                e("  int32_t s = (int32_t)(a << %d) >> %d; uint32_t kk = k > %d ? %d : k;" % (32 - n, 32 - n, n - 1, n - 1))
                e("  r = (uint32_t)(s >> kk) & %s; c->cf = (uint32_t)((s >> (k > %d ? %d : k - 1)) & 1);" % (M, n, n - 1))
                e("  c->of = 0; c->af = 0; %s" % self.szp("r", n))
            elif m == "rol":
                e("  uint32_t kk = k %% %d; r = kk ? ((a << kk) | (a >> (%d - kk))) & %s : a; c->cf = r & 1;" % (n, n, M))
                e("  c->of = ((r >> %d) & 1) ^ c->cf;" % (n - 1))
            else:
                e("  uint32_t kk = k %% %d; r = kk ? ((a >> kk) | (a << (%d - kk))) & %s : a; c->cf = (r >> %d) & 1;" % (n, n, M, n - 1))
                e("  c->of = ((r >> %d) ^ (r >> %d)) & 1;" % (n - 1, n - 2))
            e("  " + self.write(ops[0], "r") + " } }")
        elif m in ("rcl", "rcr"):
            a = self.read(ops[0])
            cnt = self.read(ops[1]) if len(ops) > 1 else "1u"
            e("{ uint32_t k = ((%s) & 31u) %% %d; uint64_t v = ((uint64_t)c->cf << %d) | (%s);" % (cnt, n + 1, n, a))
            e("  for (uint32_t j = 0; j < k; ++j) v = %s;" % (
                "((v << 1) | (v >> %d)) & 0x%xull" % (n, (1 << (n + 1)) - 1) if m == "rcl" else
                "((v >> 1) | ((v & 1) << %d)) & 0x%xull" % (n, (1 << (n + 1)) - 1)))
            e("  if (k) { uint32_t r = (uint32_t)v & %s; c->cf = (v >> %d) & 1;" % (M, n))
            if m == "rcl":
                e("    c->of = ((r >> %d) & 1) ^ c->cf;" % (n - 1))
            else:
                e("    c->of = ((r >> %d) ^ (r >> %d)) & 1;" % (n - 1, n - 2))
            e("    " + self.write(ops[0], "r") + " } }")
        elif m in ("shld", "shrd"):
            if n != 32:
                raise Unsupported("16-bit shld")
            a, b, cnt = self.read(ops[0]), self.read(ops[1]), self.read(ops[2])
            e("{ uint32_t k = (%s) & 31u; if (k) { uint32_t a = %s, b = %s, r;" % (cnt, a, b))
            if m == "shld":
                e("  r = (a << k) | (b >> (32 - k)); c->cf = (a >> (32 - k)) & 1;")
            else:
                e("  r = (a >> k) | (b << (32 - k)); c->cf = (a >> (k - 1)) & 1;")
            e("  c->of = ((a ^ r) >> 31) & 1; %s" % self.szp("r", 32))
            e("  " + self.write(ops[0], "r") + " } }")
        elif m == "imul":
            if len(ops) == 1:
                a = self.read(ops[0])
                if n == 32:
                    e("{ int64_t t = (int64_t)(int32_t)c->r[0] * (int32_t)%s; c->r[0] = (uint32_t)t; c->r[2] = (uint32_t)((uint64_t)t >> 32);" % a)
                    e("  c->cf = c->of = t != (int32_t)t; }")
                elif n == 8:
                    e("{ int32_t t = (int8_t)c->r[0] * (int8_t)%s; c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)t & 0xffffu); c->cf = c->of = t != (int8_t)t; }" % a)
                else:
                    e("{ int32_t t = (int16_t)c->r[0] * (int16_t)%s; c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)t & 0xffffu); c->r[2] = (c->r[2] & 0xffff0000u) | (((uint32_t)t >> 16) & 0xffffu); c->cf = c->of = t != (int16_t)t; }" % a)
            else:
                src = ops[1] if len(ops) == 2 else ops[1]
                a = self.read(ops[0]) if len(ops) == 2 else self.read(src)
                b = self.read(ops[1]) if len(ops) == 2 else self.read(ops[2], ops[0].size)
                if n == 16:
                    e("{ int32_t t = (int16_t)(%s) * (int16_t)(%s); c->cf = c->of = t != (int16_t)t;" % (a, b))
                    e("  " + self.write(ops[0], "(uint32_t)t") + " }")
                    return
                e("{ int64_t t = (int64_t)(int32_t)(%s) * (int32_t)(%s); c->cf = c->of = t != (int32_t)t;" % (a, b))
                e("  " + self.write(ops[0], "(uint32_t)t") + " }")
        elif m == "mul":
            a = self.read(ops[0])
            if n == 32:
                e("{ uint64_t t = (uint64_t)c->r[0] * %s; c->r[0] = (uint32_t)t; c->r[2] = (uint32_t)(t >> 32); c->cf = c->of = c->r[2] != 0; }" % a)
            elif n == 8:
                e("{ uint32_t t = (c->r[0] & 0xffu) * %s; c->r[0] = (c->r[0] & 0xffff0000u) | t; c->cf = c->of = (t >> 8) != 0; }" % a)
            else:
                raise Unsupported("mul16")
        elif m in ("div", "idiv"):
            a = self.read(ops[0])
            if n == 8:
                if m == "div":
                    e("{ uint32_t t = c->r[0] & 0xffffu, d = %s; uint32_t q = t / d, r = t %% d; c->r[0] = (c->r[0] & 0xffff0000u) | ((r & 0xff) << 8) | (q & 0xff); }" % a)
                else:
                    e("{ int32_t t = (int16_t)c->r[0], d = (int8_t)%s; int32_t q = t / d, r = t %% d; c->r[0] = (c->r[0] & 0xffff0000u) | (((uint32_t)r & 0xff) << 8) | ((uint32_t)q & 0xff); }" % a)
            elif n == 16:
                if m == "div":
                    e("{ uint32_t t = ((c->r[2] & 0xffffu) << 16) | (c->r[0] & 0xffffu), d = %s; uint32_t q = t / d, r = t %% d; c->r[0] = (c->r[0] & 0xffff0000u) | (q & 0xffffu); c->r[2] = (c->r[2] & 0xffff0000u) | (r & 0xffffu); }" % a)
                else:
                    e("{ int32_t t = (int32_t)(((c->r[2] & 0xffffu) << 16) | (c->r[0] & 0xffffu)), d = (int16_t)%s; int32_t q = t / d, r = t %% d; c->r[0] = (c->r[0] & 0xffff0000u) | ((uint32_t)q & 0xffffu); c->r[2] = (c->r[2] & 0xffff0000u) | ((uint32_t)r & 0xffffu); }" % a)
            elif m == "div":
                e("{ uint64_t t = ((uint64_t)c->r[2] << 32) | c->r[0]; uint32_t d = %s; c->r[0] = (uint32_t)(t / d); c->r[2] = (uint32_t)(t %% d); }" % a)
            else:
                e("{ int64_t t = (int64_t)(((uint64_t)c->r[2] << 32) | c->r[0]); int32_t d = (int32_t)%s; c->r[0] = (uint32_t)(int32_t)(t / d); c->r[2] = (uint32_t)(int32_t)(t %% d); }" % a)
        elif m == "cdq":
            e("c->r[2] = (uint32_t)((int32_t)c->r[0] >> 31);")
        elif m == "cwde":
            e("c->r[0] = (uint32_t)(int32_t)(int16_t)c->r[0];")
        elif m == "cbw":
            e(self.reg_write("ax", "(uint32_t)(int16_t)(int8_t)c->r[0]"))
        elif m == "cwd":
            e(self.reg_write("dx", "(c->r[0] & 0x8000u) ? 0xffffu : 0u"))
        elif m in ("bsf", "bsr"):
            a = self.read(ops[1])
            f = "__builtin_ctz(v)" if m == "bsf" else "(31 - __builtin_clz(v))"
            e("{ uint32_t v = %s; c->zf = v == 0; if (v) { %s } }" % (a, self.write(ops[0], f)))
        elif m == "pushfd":
            e("{ uint32_t v = c->cf | 2u | (c->pf << 2) | (c->af << 4) | (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11) | (c->eflags_sys | 0x200u); c->r[4] -= 4; W32(c->r[4], v); }")
        elif m == "popfd":
            e("{ uint32_t v = R32(c->r[4]); c->r[4] += 4; c->cf = v & 1; c->pf = (v >> 2) & 1; c->af = (v >> 4) & 1; c->zf = (v >> 6) & 1; c->sf = (v >> 7) & 1; c->df = (v >> 10) & 1; c->of = (v >> 11) & 1; c->eflags_sys = v & 0x240000u; }")
        elif m == "push":
            v = self.read(ops[0], 4)
            e("{ uint32_t v = %s; c->r[4] -= 4; W32(c->r[4], v); }" % v)
        elif m == "pop":
            e("{ uint32_t v = R32(c->r[4]); c->r[4] += 4; %s }" % self.write(ops[0], "v"))
        elif m in ("pushal", "pushad"):
            # registers by name (no loop over c->r[i]): cache_state turns each c->r[N] into its local
            e("{ uint32_t s0 = c->r[4]; " + " ".join("W32(s0 - %du, %s);" % (4 * (i + 1), "s0" if i == 4 else "c->r[%d]" % i)
                                               for i in range(8)) + " c->r[4] = s0 - 32; }")
        elif m in ("popal", "popad"):
            e("{ uint32_t s0 = c->r[4]; " + " ".join("c->r[%d] = R32(s0 + %du);" % (i, 28 - 4 * i) for i in range(8) if i != 4)
              + " c->r[4] = s0 + 32; }")
        elif m == "enter" and ops[1].imm == 0:  # enter n, 0 = push ebp; mov ebp, esp; sub esp, n
            e("c->r[4] -= 4; W32(c->r[4], c->r[5]); c->r[5] = c->r[4]; c->r[4] -= %du;" % (ops[0].imm & 0xffff))
        elif m == "leave":
            e("c->r[4] = c->r[5]; c->r[5] = R32(c->r[4]); c->r[4] += 4;")
        elif m == "xchg" and ops[0].size == 4 and X.X86_OP_MEM in (ops[0].type, ops[1].type):
            mem, reg = (ops[0], ops[1]) if ops[0].type == X.X86_OP_MEM else (ops[1], ops[0])
            e("{ uint32_t v = __atomic_exchange_n((uint32_t*)G(%s), %s, __ATOMIC_SEQ_CST); %s }" % (
                self.addr(mem), self.read(reg), self.write(reg, "v")))
        elif m == "xchg":
            a, b = self.read(ops[0]), self.read(ops[1])
            e("{ uint32_t a = %s, b = %s; %s %s }" % (a, b, self.write(ops[0], "b"), self.write(ops[1], "a")))
        elif m == "bswap":
            e(self.write(ops[0], "__builtin_bswap32(%s)" % self.read(ops[0])))
        elif m.startswith("set"):
            e(self.write(ops[0], "(%s) ? 1u : 0u" % cond_of(m, "set")))
        elif m.startswith("cmov"):
            e("if (%s) { %s }" % (cond_of(m, "cmov"), self.write(ops[0], self.read(ops[1]))))
        elif m in ("bt", "bts", "btr", "btc"):
            v = {"bts": "a | (1u << k)", "btr": "a & ~(1u << k)", "btc": "a ^ (1u << k)"}.get(m)
            if ops[0].type == X.X86_OP_MEM and ops[1].type == X.X86_OP_REG:
                # a register bit offset reaches beyond the addressed dword
                e("{ int32_t o = (int32_t)%s; uint32_t ad = %s + (uint32_t)((o >> 5) * 4), a = R32(ad), k = (uint32_t)o & 31u; c->cf = (a >> k) & 1;" % (
                    self.read(ops[1]), self.addr(ops[0])))
                if v:
                    e("  W32(ad, %s);" % v)
                e("}")
            else:
                a, b = self.read(ops[0]), self.read(ops[1])
                e("{ uint32_t a = %s, k = (%s) & %du; c->cf = (a >> k) & 1;" % (a, b, n - 1))
                if v:
                    e("  " + self.write(ops[0], v))
                e("}")
        elif m in ("std", "cld"):
            e("c->df = %d;" % (m == "std"))
        elif m in ("stc", "clc", "cmc"):
            e({"stc": "c->cf = 1;", "clc": "c->cf = 0;", "cmc": "c->cf ^= 1;"}[m])
        elif m in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb", "lodsw", "lodsd", "scasb", "scasw",
                   "scasd", "cmpsb", "cmpsw", "cmpsd") and not any(self.is_x(o) for o in ops):
            self.string_op(m, rep)
        elif m == "jmp":
            t = ops[0]
            if t.type == X.X86_OP_IMM:
                ta = t.imm & 0xffffffff
                if ta in self.insns:
                    e("goto %s;" % self.label(ta))
                else:
                    e(self.call_to(ta) + " return;")
            elif ins.address in self.switches:
                idx = self.read(t)
                entries = self.switches[ins.address]
                e("switch (%s) {" % idx)
                if None in entries:
                    self.need_indirect = True
                    e("default: jt = %s; goto L_indirect;" % idx)
                else:
                    e("default: { static GuestIc ic_; DispatchIC(c, %s, &ic_); return; }" % idx)
                for i, ta in enumerate(sorted(set(x for x in entries if x is not None))):
                    e("case 0x%08xu: goto %s;" % (ta, self.label(ta)))
                e("}")
            elif t.type == X.X86_OP_MEM and not t.mem.base and not t.mem.index:
                e("{ static GuestIc ic_; DispatchIC(c, %s, &ic_); return; }" % self.read(t))  # through a pointer variable or the IAT: a tail call
            else:
                # jmp reg / jmp [reg...]: inside this function (a table the walk did not see) or a tail call
                self.need_indirect = True
                e("jt = %s; goto L_indirect;" % self.read(t))
        elif m.startswith("j") or m in ("loop", "loope", "loopne"):
            ta = ops[0].imm & 0xffffffff
            if m == "jecxz":
                cnd = "c->r[1] == 0"
            elif m.startswith("loop"):
                extra = {"loop": "", "loope": " && c->zf", "loopne": " && !c->zf"}[m]
                e("c->r[1] -= 1;")
                cnd = "c->r[1] != 0" + extra
            else:
                cnd = cond_of(m, "j")
            e("if (%s) goto %s;" % (cnd, self.label(ta)))
        elif m == "call":
            t = ops[0]
            if t.type == X.X86_OP_IMM:
                e("c->r[4] -= 4; W32(c->r[4], 0x%08xu);" % nxt)
                e(self.call_to(t.imm & 0xffffffff))
            else:
                # the target is read before the return address is pushed (call [esp + n], call esp-relative)
                e("{ static GuestIc ic_; uint32_t t = %s; c->r[4] -= 4; W32(c->r[4], 0x%08xu); DispatchIC(c, t, &ic_); }"
                  % (self.read(t), nxt))
        elif m == "ret":
            k = ops[0].imm if ops else 0
            e("c->r[4] += %d; return;" % (4 + k))
        elif m == "int" and ops and ops[0].type == X.X86_OP_IMM:
            e("Interrupt(c, %du, 0x%08xu);" % (ops[0].imm & 0xff, ins.address))
        elif m in ("lfence", "mfence", "sfence"):
            e("__atomic_thread_fence(__ATOMIC_SEQ_CST);")
        elif m in ("pause", "nop", "prefetchnta", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchw", "wait", "fwait",
                   "emms", "fnop"):
            pass
        elif m in ("xlatb", "xlat"):
            e(self.reg_write("al", "R8(c->r[3] + (c->r[0] & 0xffu))"))
        elif m == "cpuid":
            e("Cpuid(c);")
        elif m == "rdtsc":
            e("{ uint64_t t = Rdtsc(); c->r[0] = (uint32_t)t; c->r[2] = (uint32_t)(t >> 32); }")
        elif m in ("int3", "hlt", "ud2"):
            e("__builtin_trap();")
        elif m in ("sahf", "lahf"):
            if m == "sahf":
                e("{ uint32_t h = c->r[0] >> 8; c->cf = h & 1; c->pf = (h >> 2) & 1; c->af = (h >> 4) & 1; c->zf = (h >> 6) & 1; c->sf = (h >> 7) & 1; }")
            else:
                e(self.reg_write("ah", "c->cf | 2u | (c->pf << 2) | (c->af << 4) | (c->zf << 6) | (c->sf << 7)"))
        elif m.startswith("f"):
            self.x87(ins, m, ops)
        else:
            self.sse(ins, m, ops)

    # ---- x87 ----
    def st(self, op):
        name = self.regname(op.reg)
        if not name.startswith("st"):
            raise Unsupported("x87 operand " + name)
        return int(name[3]) if "(" in name else 0

    def fmem(self, op, integer=False):
        a = self.addr(op)
        if integer:
            return {2: "(double)(int16_t)R16(%s)", 4: "(double)(int32_t)R32(%s)", 8: "(double)(int64_t)R64(%s)"}[op.size] % a
        return {4: "(double)RF32(%s)", 8: "RF64(%s)", 10: "F80Load(%s)"}[op.size] % a

    def x87(self, ins, m, ops):
        e = self.out.append
        R = lambda i: "ST(%d)" % i  # noqa: E731
        consts = {"fldz": "0.0", "fld1": "1.0", "fldpi": "M_PI", "fldl2e": "M_LOG2E", "fldln2": "M_LN2",
                  "fldlg2": "0.30102999566398119521", "fldl2t": "3.32192809488736234787"}
        arith = {"fadd": "%s + %s", "fsub": "%s - %s", "fmul": "%s * %s", "fdiv": "%s / %s"}
        if m in consts:
            e("FPush(c, %s);" % consts[m])
        elif m in ("fld", "fild"):
            if ops[0].type == X.X86_OP_REG:
                e("{ double v = %s; FPush(c, v); }" % R(self.st(ops[0])))
            else:
                e("FPush(c, %s);" % self.fmem(ops[0], m == "fild"))
        elif m in ("fst", "fstp"):
            if ops[0].type == X.X86_OP_REG:
                e("%s = ST(0);" % R(self.st(ops[0])))
            else:
                a = self.addr(ops[0])
                e({4: "WF32(%s, ST(0));", 8: "WF64(%s, ST(0));", 10: "F80Store(%s, ST(0));"}[ops[0].size] % a)
            if m == "fstp":
                e("FPop(c);")
        elif m in ("fist", "fistp", "fisttp"):
            a = self.addr(ops[0])
            if m == "fisttp":
                e({2: "W16(%s, (uint16_t)FTrunc32(ST(0)));", 4: "W32(%s, FTrunc32(ST(0)));",
                   8: "W64(%s, (uint64_t)(int64_t)trunc(ST(0)));"}[ops[0].size] % a)
            else:
                e({2: "W16(%s, FToI16(c, ST(0)));", 4: "W32(%s, FToI32(c, ST(0)));", 8: "W64(%s, FToI64(c, ST(0)));"}[ops[0].size] % a)
            if m != "fist":
                e("FPop(c);")
        elif m.rstrip("p").rstrip("r") in arith or (m.startswith("fi") and ("f" + m[2:]).rstrip("r") in arith):
            integer = m.startswith("fi")
            base = "f" + m[2:] if integer else m
            pop = base.endswith("p")
            base = base.rstrip("p")
            rev = base.endswith("r")
            base = base.rstrip("r")
            expr = arith[base]
            if len(ops) == 1 and ops[0].type == X.X86_OP_MEM:
                b = self.fmem(ops[0], integer)
                e("ST(0) = FPrec(c, %s);" % (expr % ((b, "ST(0)") if rev else ("ST(0)", b))))
            else:
                if len(ops) == 0:
                    d, s_ = 1, 0
                elif len(ops) == 1 and ins.bytes[0] == 0xD8:
                    d, s_ = 0, self.st(ops[0])
                elif len(ops) == 1:
                    d, s_ = self.st(ops[0]), 0
                else:
                    d, s_ = self.st(ops[0]), self.st(ops[1])
                e("%s = FPrec(c, %s);" % (R(d), expr % ((R(s_), R(d)) if rev else (R(d), R(s_)))))
                if pop:
                    e("FPop(c);")
        elif m in ("fchs", "fabs", "fsqrt", "fsin", "fcos", "frndint", "f2xm1"):
            f = {"fchs": "-ST(0)", "fabs": "fabs(ST(0))", "fsqrt": "FPrec(c, sqrt(ST(0)))", "fsin": "sin(ST(0))",
                 "fcos": "cos(ST(0))", "frndint": "FRound(c, ST(0))", "f2xm1": "exp2(ST(0)) - 1.0"}[m]
            e("ST(0) = %s;" % f)
            if m in ("fsin", "fcos"):
                e("c->fpu_sw &= ~0x400u;")
        elif m == "fsincos":
            e("{ double v = ST(0); ST(0) = sin(v); FPush(c, cos(v)); c->fpu_sw &= ~0x400u; }")
        elif m == "fptan":
            e("{ ST(0) = tan(ST(0)); FPush(c, 1.0); c->fpu_sw &= ~0x400u; }")
        elif m == "fpatan":
            e("{ double v = atan2(ST(1), ST(0)); FPop(c); ST(0) = v; }")
        elif m == "fyl2x":
            e("{ double v = ST(1) * log2(ST(0)); FPop(c); ST(0) = v; }")
        elif m == "fyl2xp1":
            e("{ double v = ST(1) * log1p(ST(0)) / M_LN2; FPop(c); ST(0) = v; }")
        elif m == "fscale":
            e("ST(0) = ldexp(ST(0), (int)trunc(ST(1)));")
        elif m in ("fprem", "fprem1"):
            e("FPrem(c, %d);" % (m == "fprem1"))
        elif m == "fxch":
            i = self.st(ops[0]) if ops else 1
            if len(ops) == 2:
                i = self.st(ops[1]) if self.st(ops[0]) == 0 else self.st(ops[0])
            e("{ double t = ST(0); ST(0) = %s; %s = t; }" % (R(i), R(i)))
        elif m in ("fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp", "ficom", "ficomp", "ftst"):
            if m == "ftst":
                b = "0.0"
            elif not ops:
                b = R(1)
            elif ops[0].type == X.X86_OP_MEM:
                b = self.fmem(ops[0], m.startswith("fi"))
            else:
                b = R(self.st(ops[-1]))
            e("FCompare(c, ST(0), %s);" % b)
            pops = 2 if m.endswith("pp") else 1 if m.endswith("p") else 0
            e("FPop(c);" * pops)
        elif m in ("fcomi", "fcomip", "fucomi", "fucomip", "fcompi", "fucompi"):
            e("FCompareFlags(c, ST(0), %s);" % R(self.st(ops[-1])))
            if m.endswith("p") or m.endswith("pi"):
                e("FPop(c);")
        elif m == "fxam":
            e("FExamine(c, ST(0));")
        elif m in ("fnstsw", "fstsw"):
            if ops and ops[0].type == X.X86_OP_REG:
                e(self.reg_write("ax", "FStatus(c)"))
            else:
                e("W16(%s, (uint16_t)FStatus(c));" % self.addr(ops[0]))
        elif m in ("fnstcw", "fstcw"):
            e("W16(%s, (uint16_t)c->fpu_cw);" % self.addr(ops[0]))
        elif m == "fldcw":
            e("c->fpu_cw = R16(%s);" % self.addr(ops[0]))
        elif m in ("fnsave", "fsave"):
            # the 108-byte image: control, status, tag words, then the registers as 80-bit values; the unit resets
            a = self.addr(ops[0])
            e("{ uint32_t a = %s; memset(G(a), 0, 108); W16(a, (uint16_t)c->fpu_cw); W16(a + 4, (uint16_t)FStatus(c)); W16(a + 8, 0xffff);" % a)
            e("  for (int i = 0; i < 8; ++i) F80Store(a + 28 + 10 * i, ST(i)); c->fpu_cw = 0x37f; c->fpu_sw = 0; c->st_top = 0; }")
        elif m in ("frstor",):
            a = self.addr(ops[0])
            e("{ uint32_t a = %s; c->fpu_cw = R16(a); c->fpu_sw = R16(a + 4) & ~0x3800u; c->st_top = (R16(a + 4) >> 11) & 7;" % a)
            e("  for (int i = 0; i < 8; ++i) ST(i) = F80Load(a + 28 + 10 * i); }")
        elif m in ("fnstenv", "fstenv"):
            a = self.addr(ops[0])
            e("{ uint32_t a = %s; memset(G(a), 0, 28); W16(a, (uint16_t)c->fpu_cw); W16(a + 4, (uint16_t)FStatus(c)); W16(a + 8, 0xffff); }" % a)
        elif m == "fldenv":
            a = self.addr(ops[0])
            e("{ uint32_t a = %s; c->fpu_cw = R16(a); c->fpu_sw = R16(a + 4) & ~0x3800u; c->st_top = (R16(a + 4) >> 11) & 7; }" % a)
        elif m in ("fninit", "finit"):
            e("c->fpu_cw = 0x37f; c->fpu_sw = 0; c->st_top = 0;")
        elif m in ("fnclex", "fclex"):
            e("c->fpu_sw &= 0x7f00u;")
        elif m == "ffree":
            pass
        elif m == "fdecstp":
            e("c->st_top = (c->st_top - 1) & 7;")
        elif m == "fincstp":
            e("c->st_top = (c->st_top + 1) & 7;")
        elif m.startswith("fcmov"):
            cc = {"fcmovb": "c->cf", "fcmovnb": "!c->cf", "fcmove": "c->zf", "fcmovne": "!c->zf",
                  "fcmovbe": "(c->cf | c->zf)", "fcmovnbe": "!(c->cf | c->zf)", "fcmovu": "c->pf", "fcmovnu": "!c->pf"}
            if m not in cc:
                raise Unsupported(m)
            e("if (%s) ST(0) = %s;" % (cc[m], R(self.st(ops[-1]))))
        else:
            raise Unsupported(m)

    # ---- SSE ----
    def xr(self, op):
        name = self.regname(op.reg)
        if not name.startswith("xmm"):
            raise Unsupported("operand " + name)
        return "c->xmm[%s]" % name[3:]

    def is_x(self, op):
        return op.type == X.X86_OP_REG and self.regname(op.reg).startswith("xmm")

    def is_mm(self, op):
        return op.type == X.X86_OP_REG and re.match(r"mm[0-7]$", self.regname(op.reg)) is not None

    def mm(self, op):
        return "c->mm[%s]" % self.regname(op.reg)[2]

    def mm_src(self, op):  # a 64-bit MMX operand: register or memory
        return self.mm(op) if self.is_mm(op) else "R64(%s)" % self.addr(op)

    def f32src(self, op):
        return "%s.f[0]" % self.xr(op) if self.is_x(op) else "RF32(%s)" % self.addr(op)

    def f64src(self, op):
        return "%s.d[0]" % self.xr(op) if self.is_x(op) else "RF64(%s)" % self.addr(op)

    def load128(self, op):
        """A statement loading the 128-bit operand into local `Xmm s`."""
        if self.is_x(op):
            return "Xmm s = %s;" % self.xr(op)
        a = self.addr(op)
        return "Xmm s; memcpy(&s, G(%s), 16);" % a

    CMP_PRED = ["eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"]

    def sse(self, ins, m, ops):
        e = self.out.append
        for k_, pr in enumerate(self.CMP_PRED):
            for suf in ("ps", "ss", "sd", "pd"):
                if m == "cmp" + pr + suf:
                    m = "cmp" + suf
                    ops = list(ops) + [type("Imm", (), {"imm": k_})()]
        ps = {"addps": "+", "subps": "-", "mulps": "*", "divps": "/"}
        ss = {"addss": "+", "subss": "-", "mulss": "*", "divss": "/"}
        sd = {"addsd": "+", "subsd": "-", "mulsd": "*", "divsd": "/"}
        if m in ss:
            e("%s.f[0] = %s.f[0] %s %s;" % (self.xr(ops[0]), self.xr(ops[0]), ss[m], self.f32src(ops[1])))
        elif m in sd:
            e("%s.d[0] = %s.d[0] %s %s;" % (self.xr(ops[0]), self.xr(ops[0]), sd[m], self.f64src(ops[1])))
        elif m in ps:
            e("{ %s for (int i = 0; i < 4; ++i) %s.f[i] = %s.f[i] %s s.f[i]; }" % (self.load128(ops[1]), self.xr(ops[0]), self.xr(ops[0]), ps[m]))
        elif m in ("minss", "maxss"):
            d = self.xr(ops[0])
            op_ = "<" if m == "minss" else ">"
            e("{ float a = %s.f[0], b = %s; %s.f[0] = (a %s b) ? a : b; }" % (d, self.f32src(ops[1]), d, op_))
        elif m in ("minps", "maxps"):
            d = self.xr(ops[0])
            op_ = "<" if m == "minps" else ">"
            e("{ %s for (int i = 0; i < 4; ++i) %s.f[i] = (%s.f[i] %s s.f[i]) ? %s.f[i] : s.f[i]; }" % (self.load128(ops[1]), d, d, op_, d))
        elif m in ("sqrtss", "rsqrtss", "rcpss"):
            f = {"sqrtss": "sqrtf(%s)", "rsqrtss": "1.0f / sqrtf(%s)", "rcpss": "1.0f / (%s)"}[m]
            e("%s.f[0] = %s;" % (self.xr(ops[0]), f % self.f32src(ops[1])))
        elif m in ("sqrtps", "rsqrtps", "rcpps"):
            f = {"sqrtps": "sqrtf(s.f[i])", "rsqrtps": "1.0f / sqrtf(s.f[i])", "rcpps": "1.0f / s.f[i]"}[m]
            e("{ %s for (int i = 0; i < 4; ++i) %s.f[i] = %s; }" % (self.load128(ops[1]), self.xr(ops[0]), f))
        elif m in ("andps", "andnps", "orps", "xorps", "pand", "pandn", "por", "pxor", "andpd", "xorpd", "orpd", "andnpd"):
            d = self.xr(ops[0])
            if m in ("xorps", "pxor", "xorpd") and self.is_x(ops[1]) and ops[0].reg == ops[1].reg:
                e("%s.q[0] = %s.q[1] = 0;" % (d, d))
                return
            f = {"and": "%s.q[i] & s.q[i]", "andn": "~%s.q[i] & s.q[i]", "or": "%s.q[i] | s.q[i]", "xor": "%s.q[i] ^ s.q[i]"}
            k = m.lstrip("p").replace("ps", "").replace("pd", "") if not m.startswith("p") else m[1:]
            e("{ %s for (int i = 0; i < 2; ++i) %s.q[i] = %s; }" % (self.load128(ops[1]), d, f[k] % d))
        elif m in ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd"):
            if self.is_x(ops[0]):
                e("{ %s %s = s; }" % (self.load128(ops[1]), self.xr(ops[0])))
            else:
                e("memcpy(G(%s), &%s, 16);" % (self.addr(ops[0]), self.xr(ops[1])))
        elif m == "movss":
            if self.is_x(ops[0]) and self.is_x(ops[1]):
                e("%s.u[0] = %s.u[0];" % (self.xr(ops[0]), self.xr(ops[1])))
            elif self.is_x(ops[0]):
                e("{ Xmm* d = &%s; d->u[0] = R32(%s); d->u[1] = d->u[2] = d->u[3] = 0; }" % (self.xr(ops[0]), self.addr(ops[1])))
            else:
                e("W32(%s, %s.u[0]);" % (self.addr(ops[0]), self.xr(ops[1])))
        elif m == "movsd":
            if self.is_x(ops[0]) and self.is_x(ops[1]):
                e("%s.q[0] = %s.q[0];" % (self.xr(ops[0]), self.xr(ops[1])))
            elif self.is_x(ops[0]):
                e("{ Xmm* d = &%s; d->q[0] = R64(%s); d->q[1] = 0; }" % (self.xr(ops[0]), self.addr(ops[1])))
            else:
                e("W64(%s, %s.q[0]);" % (self.addr(ops[0]), self.xr(ops[1])))
        elif m in ("movd", "movq") and (self.is_mm(ops[0]) or self.is_mm(ops[1])):  # MMX
            if self.is_mm(ops[0]):
                v = self.read(ops[1], 4) if m == "movd" else self.mm_src(ops[1])
                e("%s = (uint64_t)(%s);" % (self.mm(ops[0]), v))
            elif m == "movd":
                e(self.write(ops[0], "(uint32_t)%s" % self.mm(ops[1]), 4))
            else:
                e("W64(%s, %s);" % (self.addr(ops[0]), self.mm(ops[1])))
        elif m in ("cvttps2pi", "cvtps2pi"):  # two floats -> two int32 in an MMX register
            src = "%s.f[0], %s.f[1]" % (self.xr(ops[1]), self.xr(ops[1])) if self.is_x(ops[1]) else \
                "RF32(%s), RF32(%s + 4)" % (self.addr(ops[1]), self.addr(ops[1]))
            conv = "FTrunc32" if m == "cvttps2pi" else "(uint32_t)(int32_t)lrintf"
            e("{ float f[2] = {%s}; %s = (uint64_t)%s(f[0]) | ((uint64_t)%s(f[1]) << 32); }" % (src, self.mm(ops[0]), conv, conv))
        elif m == "packssdw" and self.is_mm(ops[0]):
            e("{ uint64_t a = %s, b = %s; int32_t v[4] = {(int32_t)a, (int32_t)(a >> 32), (int32_t)b, (int32_t)(b >> 32)}; uint64_t r = 0;"
              " for (int i = 0; i < 4; ++i) { int32_t x = v[i] > 32767 ? 32767 : v[i] < -32768 ? -32768 : v[i]; r |= (uint64_t)(uint16_t)x << (16 * i); }"
              " %s = r; }" % (self.mm(ops[0]), self.mm_src(ops[1]), self.mm(ops[0])))
        elif m in ("movd", "movq"):
            if self.is_x(ops[0]):
                if m == "movd":
                    e("{ Xmm* d = &%s; uint32_t v = %s; d->q[0] = v; d->q[1] = 0; }" % (self.xr(ops[0]), self.read(ops[1], 4)))
                else:
                    src = "%s.q[0]" % self.xr(ops[1]) if self.is_x(ops[1]) else "R64(%s)" % self.addr(ops[1])
                    e("{ Xmm* d = &%s; uint64_t v = %s; d->q[0] = v; d->q[1] = 0; }" % (self.xr(ops[0]), src))
            else:
                if m == "movd":
                    e(self.write(ops[0], "%s.u[0]" % self.xr(ops[1]), 4))
                else:
                    e("W64(%s, %s.q[0]);" % (self.addr(ops[0]), self.xr(ops[1])))
        elif m in ("movlps", "movhps", "movlpd", "movhpd"):
            hi = "h" in m[3]
            if self.is_x(ops[0]):
                e("%s.q[%d] = R64(%s);" % (self.xr(ops[0]), hi, self.addr(ops[1])))
            else:
                e("W64(%s, %s.q[%d]);" % (self.addr(ops[0]), self.xr(ops[1]), hi))
        elif m in ("movhlps", "movlhps"):
            if m == "movhlps":
                e("%s.q[0] = %s.q[1];" % (self.xr(ops[0]), self.xr(ops[1])))
            else:
                e("%s.q[1] = %s.q[0];" % (self.xr(ops[0]), self.xr(ops[1])))
        elif m == "shufps":
            imm = ops[2].imm & 0xff
            d = self.xr(ops[0])
            e("{ %s Xmm a = %s; %s.u[0] = a.u[%d]; %s.u[1] = a.u[%d]; %s.u[2] = s.u[%d]; %s.u[3] = s.u[%d]; }" % (
                self.load128(ops[1]), d, d, imm & 3, d, imm >> 2 & 3, d, imm >> 4 & 3, d, imm >> 6 & 3))
        elif m in ("unpcklps", "unpckhps"):
            d = self.xr(ops[0])
            k = 0 if m == "unpcklps" else 2
            e("{ %s Xmm a = %s; %s.u[0] = a.u[%d]; %s.u[1] = s.u[%d]; %s.u[2] = a.u[%d]; %s.u[3] = s.u[%d]; }" % (
                self.load128(ops[1]), d, d, k, d, k, d, k + 1, d, k + 1))
        elif m in ("comiss", "ucomiss"):
            e("FCompareFlags(c, %s.f[0], %s);" % (self.xr(ops[0]), self.f32src(ops[1])))
        elif m in ("comisd", "ucomisd"):
            e("FCompareFlags(c, %s.d[0], %s);" % (self.xr(ops[0]), self.f64src(ops[1])))
        elif m == "cmpsd" and self.is_x(ops[0]):
            imm = ops[2].imm & 7
            cmp_ = ["a == b", "a < b", "a <= b", "a != a || b != b", "!(a == b)", "!(a < b)", "!(a <= b)", "a == a && b == b"][imm]
            d = self.xr(ops[0])
            e("{ double a = %s.d[0], b = %s; %s.q[0] = (%s) ? ~0ull : 0; }" % (d, self.f64src(ops[1]), d, cmp_))
        elif m == "cmppd":
            imm = ops[2].imm & 7
            cmp_ = ["a == b", "a < b", "a <= b", "a != a || b != b", "!(a == b)", "!(a < b)", "!(a <= b)", "a == a && b == b"][imm]
            d = self.xr(ops[0])
            e("{ %s for (int i = 0; i < 2; ++i) { double a = %s.d[i], b = s.d[i]; %s.q[i] = (%s) ? ~0ull : 0; } }" % (self.load128(ops[1]), d, d, cmp_))
        elif m in ("cmpss", "cmpps"):
            imm = ops[2].imm & 7
            cmp_ = ["a == b", "a < b", "a <= b", "a != a || b != b", "!(a == b)", "!(a < b)", "!(a <= b)", "a == a && b == b"][imm]
            d = self.xr(ops[0])
            if m == "cmpss":
                e("{ float a = %s.f[0], b = %s; %s.u[0] = (%s) ? 0xffffffffu : 0; }" % (d, self.f32src(ops[1]), d, cmp_))
            else:
                e("{ %s for (int i = 0; i < 4; ++i) { float a = %s.f[i], b = s.f[i]; %s.u[i] = (%s) ? 0xffffffffu : 0; } }" % (self.load128(ops[1]), d, d, cmp_))
        elif m == "cvtsi2ss":
            e("%s.f[0] = (float)(int32_t)%s;" % (self.xr(ops[0]), self.read(ops[1], 4)))
        elif m == "cvtsi2sd":
            e("%s.d[0] = (double)(int32_t)%s;" % (self.xr(ops[0]), self.read(ops[1], 4)))
        elif m == "cvttss2si":
            e(self.write(ops[0], "FTrunc32(%s)" % self.f32src(ops[1])))
        elif m == "cvtss2si":
            e(self.write(ops[0], "SseRound32(c, %s)" % self.f32src(ops[1])))
        elif m == "cvttsd2si":
            e(self.write(ops[0], "FTrunc32(%s)" % self.f64src(ops[1])))
        elif m == "cvtsd2si":
            e(self.write(ops[0], "SseRound32(c, %s)" % self.f64src(ops[1])))
        elif m == "cvtss2sd":
            e("%s.d[0] = (double)%s;" % (self.xr(ops[0]), self.f32src(ops[1])))
        elif m == "cvtsd2ss":
            e("%s.f[0] = (float)%s;" % (self.xr(ops[0]), self.f64src(ops[1])))
        elif m in ("cvtdq2ps", "cvttps2dq", "cvtps2dq"):
            d = self.xr(ops[0])
            f = {"cvtdq2ps": "s.f[i] = (float)(int32_t)s.u[i]", "cvttps2dq": "s.u[i] = FTrunc32(s.f[i])",
                 "cvtps2dq": "s.u[i] = SseRound32(c, s.f[i])"}[m]
            e("{ %s for (int i = 0; i < 4; ++i) %s; %s = s; }" % (self.load128(ops[1]), f, d))
        elif m in ("addpd", "subpd", "mulpd", "divpd"):
            op_ = {"addpd": "+", "subpd": "-", "mulpd": "*", "divpd": "/"}[m]
            d = self.xr(ops[0])
            e("{ %s %s.d[0] = %s.d[0] %s s.d[0]; %s.d[1] = %s.d[1] %s s.d[1]; }" % (self.load128(ops[1]), d, d, op_, d, d, op_))
        elif m in ("psllq", "psrlq", "psllw", "psrlw", "pslld", "psrld", "psraw", "psrad", "pslldq", "psrldq"):
            d = self.xr(ops[0])
            if ops[1].type == X.X86_OP_IMM:
                k = "%du" % (ops[1].imm & 0xff)
            else:
                k = "(uint32_t)(%s)" % ("%s.q[0] > 255 ? 255 : %s.q[0]" % ((self.xr(ops[1]),) * 2) if self.is_x(ops[1]) else "R64(%s) > 255 ? 255 : R64(%s)" % ((self.addr(ops[1]),) * 2))
            if m in ("pslldq", "psrldq"):
                sh = "memmove(b + k, b, 16 - k); memset(b, 0, k);" if m == "pslldq" else "memmove(b, b + k, 16 - k); memset(b + 16 - k, 0, k);"
                e("{ uint32_t k = %s; if (k > 16) k = 16; uint8_t* b = (uint8_t*)&%s; %s }" % (k, d, sh))
            else:
                lane = {"q": ("q", 64, "uint64_t", 2), "d": ("u", 32, "uint32_t", 4), "w": (None, 16, "uint16_t", 8)}[m[-1]]
                fld, bits, ty, cnt = lane
                arr = "%s.%s" % (d, fld) if fld else "((uint16_t*)&%s)" % d
                if m.startswith("psra"):
                    sty = {"uint32_t": "int32_t", "uint16_t": "int16_t"}[ty]
                    e("{ uint32_t k = %s; if (k > %d) k = %d; for (int i = 0; i < %d; ++i) %s[i] = (%s)((%s)%s[i] >> k); }" % (k, bits - 1, bits - 1, cnt, arr, ty, sty, arr))
                else:
                    opx = "<<" if "sll" in m else ">>"
                    e("{ uint32_t k = %s; for (int i = 0; i < %d; ++i) %s[i] = k >= %d ? 0 : (%s)(%s[i] %s k); }" % (k, cnt, arr, bits, ty, arr, opx))
        elif m in ("paddd", "psubd", "paddq", "psubq", "paddw", "psubw", "paddb", "psubb"):
            d = self.xr(ops[0])
            ty, cnt = {"b": ("uint8_t", 16), "w": ("uint16_t", 8), "d": ("uint32_t", 4), "q": ("uint64_t", 2)}[m[-1]]
            op_ = "+" if m.startswith("padd") else "-"
            e("{ %s %s* a = (%s*)&%s; const %s* b = (const %s*)&s; for (int i = 0; i < %d; ++i) a[i] = (%s)(a[i] %s b[i]); }" % (
                self.load128(ops[1]), ty, ty, d, ty, ty, cnt, ty, op_))
        elif m in ("pcmpeqd", "pcmpeqb", "pcmpeqw", "pcmpgtd", "pcmpgtw", "pcmpgtb"):
            d = self.xr(ops[0])
            ty, sty, cnt = {"b": ("uint8_t", "int8_t", 16), "w": ("uint16_t", "int16_t", 8), "d": ("uint32_t", "int32_t", 4)}[m[-1]]
            cmp_ = "a[i] == b[i]" if "eq" in m else "(%s)a[i] > (%s)b[i]" % (sty, sty)
            e("{ %s %s* a = (%s*)&%s; const %s* b = (const %s*)&s; for (int i = 0; i < %d; ++i) a[i] = (%s) ? (%s)~0u : 0; }" % (
                self.load128(ops[1]), ty, ty, d, ty, ty, cnt, cmp_, ty))
        elif m in ("pmaxsw", "pminsw"):
            d = self.xr(ops[0])
            op_ = ">" if m == "pmaxsw" else "<"
            e("{ %s int16_t* a = (int16_t*)&%s; const int16_t* b = (const int16_t*)&s; for (int i = 0; i < 8; ++i) if (b[i] %s a[i]) a[i] = b[i]; }" % (
                self.load128(ops[1]), d, op_))
        elif m in ("punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq", "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq") and self.is_x(ops[0]):
            d = self.xr(ops[0])
            w = {"bw": 1, "wd": 2, "dq": 4, "qdq": 8}[m[7:] if m[6] in "lh" else m[6:]]
            hi = m[6] == "h"
            e("{ %s Xmm a = %s; const uint8_t* x = (const uint8_t*)&a + %d; const uint8_t* y = (const uint8_t*)&s + %d; uint8_t* o = (uint8_t*)&%s;"
              " for (int i = 0; i < %d; ++i) { memcpy(o + 2 * i * %d, x + i * %d, %d); memcpy(o + (2 * i + 1) * %d, y + i * %d, %d); } }" % (
                self.load128(ops[1]), d, 8 if hi else 0, 8 if hi else 0, d, 8 // w, w, w, w, w, w, w))
        elif m == "pshufd":
            d = self.xr(ops[0])
            imm = ops[2].imm & 0xff
            e("{ %s %s.u[0] = s.u[%d]; %s.u[1] = s.u[%d]; %s.u[2] = s.u[%d]; %s.u[3] = s.u[%d]; }" % (
                self.load128(ops[1]), d, imm & 3, d, imm >> 2 & 3, d, imm >> 4 & 3, d, imm >> 6 & 3))
        elif m == "shufpd":
            d = self.xr(ops[0])
            imm = ops[2].imm & 3
            e("{ %s Xmm a = %s; %s.q[0] = a.q[%d]; %s.q[1] = s.q[%d]; }" % (self.load128(ops[1]), d, d, imm & 1, d, imm >> 1))
        elif m == "pinsrw":
            v = self.read(ops[1], 4) if ops[1].type == X.X86_OP_REG else "(uint32_t)R16(%s)" % self.addr(ops[1])
            e("((uint16_t*)&%s)[%d] = (uint16_t)(%s);" % (self.xr(ops[0]), ops[2].imm & 7, v))
        elif m == "pmovmskb":
            e(self.write(ops[0], "({ uint32_t v = 0; const uint8_t* b = (const uint8_t*)&%s; for (int i = 0; i < 16; ++i) v |= (uint32_t)(b[i] >> 7) << i; v; })" % self.xr(ops[1])))
        elif m == "cvtdq2pd":
            d = self.xr(ops[0])
            src = "%s.u" % self.xr(ops[1]) if self.is_x(ops[1]) else None
            if src:
                e("{ uint32_t a = %s[0], b = %s[1]; %s.d[0] = (double)(int32_t)a; %s.d[1] = (double)(int32_t)b; }" % (src, src, d, d))
            else:
                a = self.addr(ops[1])
                e("{ uint32_t a = R32(%s), b = R32(%s + 4); %s.d[0] = (double)(int32_t)a; %s.d[1] = (double)(int32_t)b; }" % (a, a, d, d))
        elif m in ("cvtps2pd", "cvtpd2ps"):
            d = self.xr(ops[0])
            if m == "cvtps2pd":
                src = ("%s.f[0]" % self.xr(ops[1]), "%s.f[1]" % self.xr(ops[1])) if self.is_x(ops[1]) else ("RF32(%s)" % self.addr(ops[1]), "RF32(%s + 4)" % self.addr(ops[1]))
                e("{ float a = %s, b = %s; %s.d[0] = a; %s.d[1] = b; }" % (src[0], src[1], d, d))
            else:
                e("{ %s %s.f[0] = (float)s.d[0]; %s.f[1] = (float)s.d[1]; %s.q[1] = 0; }" % (self.load128(ops[1]), d, d, d))
        elif m in ("sqrtsd",):
            e("%s.d[0] = sqrt(%s);" % (self.xr(ops[0]), self.f64src(ops[1])))
        elif m in ("minsd", "maxsd"):
            d = self.xr(ops[0])
            op_ = "<" if m == "minsd" else ">"
            e("{ double a = %s.d[0], b = %s; %s.d[0] = (a %s b) ? a : b; }" % (d, self.f64src(ops[1]), d, op_))
        elif m == "movmskps":
            e(self.write(ops[0], "{X}.u[0] >> 31 | ({X}.u[1] >> 31) << 1 | ({X}.u[2] >> 31) << 2 | ({X}.u[3] >> 31) << 3".replace("{X}", self.xr(ops[1]))))
        elif m == "movmskpd":
            e(self.write(ops[0], "(uint32_t)({X}.q[0] >> 63 | ({X}.q[1] >> 63) << 1)".replace("{X}", self.xr(ops[1]))))
        elif m in ("unpcklpd", "unpckhpd"):
            d = self.xr(ops[0])
            if m == "unpcklpd":
                e("{ %s %s.q[1] = s.q[0]; }" % (self.load128(ops[1]), d))
            else:
                e("{ %s %s.q[0] = %s.q[1]; %s.q[1] = s.q[1]; }" % (self.load128(ops[1]), d, d, d))
        elif m == "pextrw":
            e(self.write(ops[0], "((uint16_t*)&%s)[%d]" % (self.xr(ops[1]), ops[2].imm & 7)))
        elif m == "cvtpi2ps" and not self.is_x(ops[1]):
            a = self.addr(ops[1])
            e("{ Xmm* d = &%s; d->f[0] = (float)(int32_t)R32(%s); d->f[1] = (float)(int32_t)R32(%s + 4); }" % (self.xr(ops[0]), a, a))
        elif m == "ldmxcsr":
            e("c->mxcsr = R32(%s);" % self.addr(ops[0]))
        elif m == "stmxcsr":
            e("W32(%s, c->mxcsr);" % self.addr(ops[0]))
        else:
            raise Unsupported(m)

    def string_op(self, m, rep):
        e = self.out.append
        sz = {"b": 1, "w": 2, "d": 4}[m[-1]]
        base = m[:-1]
        step = "(c->df ? -%d : %d)" % (sz, sz)
        body = {
            "movs": "W%d(c->r[7], R%d(c->r[6])); c->r[6] += %s; c->r[7] += %s;" % (8 * sz, 8 * sz, step, step),
            "stos": "W%d(c->r[7], (uint%d_t)c->r[0]); c->r[7] += %s;" % (8 * sz, 8 * sz, step),
            "lods": (self.reg_write({1: "al", 2: "ax", 4: "eax"}[sz], "R%d(c->r[6])" % (8 * sz))) + " c->r[6] += %s;" % step,
            "scas": "{ uint32_t a = c->r[0] & 0x%x, b = R%d(c->r[7]), r = (a - b) & 0x%x; c->cf = a < b; c->of = ((a ^ b) & (a ^ r) & 0x%x) != 0; %s } c->r[7] += %s;" % (
                (1 << 8 * sz) - 1, 8 * sz, (1 << 8 * sz) - 1, 1 << (8 * sz - 1), self.szp("r", 8 * sz), step),
            "cmps": "{ uint32_t a = R%d(c->r[6]), b = R%d(c->r[7]), r = (a - b) & 0x%x; c->cf = a < b; c->of = ((a ^ b) & (a ^ r) & 0x%x) != 0; %s } c->r[6] += %s; c->r[7] += %s;" % (
                8 * sz, 8 * sz, (1 << 8 * sz) - 1, 1 << (8 * sz - 1), self.szp("r", 8 * sz), step, step),
        }[base]
        if not rep:
            e(body)
        elif rep == "rep":
            e("while (c->r[1]) { %s c->r[1] -= 1; }" % body)
        else:
            stop = "!c->zf" if rep == "repe" else "c->zf"
            e("while (c->r[1]) { %s c->r[1] -= 1; if (%s) break; }" % (body, stop))

    # ---- flag liveness: assignments to flags nobody reads before they are written again are dropped ----
    FLAGS = ("cf", "zf", "sf", "of", "pf", "af")
    KILL_ALL = {"add", "sub", "cmp", "adc", "sbb", "neg", "and", "or", "xor", "test", "popfd", "comiss", "ucomiss",
                "comisd", "ucomisd", "fcomi", "fcomip", "fucomi", "fucomip", "fcompi", "fucompi", "call"}

    def kills(self, ins):
        m = ins.mnemonic.split(" ")[-1]
        if m in self.KILL_ALL:
            return set(self.FLAGS)
        if m in ("inc", "dec"):
            return {"zf", "sf", "of", "pf", "af"}
        if m in ("bt", "bts", "btr", "btc"):
            return {"cf"}
        if m == "sahf":
            return {"cf", "pf", "af", "zf", "sf"}
        if m in ("shl", "sal", "shr", "sar") and len(ins.operands) > 1 and ins.operands[1].type == X.X86_OP_IMM:
            return set(self.FLAGS) if ins.operands[1].imm & 31 else set()
        return set()

    def successors(self, va):
        ins = self.insns[va]
        m = ins.mnemonic.split(" ")[-1]
        nxt = va + ins.size
        if m == "ret":
            return [], True  # flags at a return stay as computed (hand-written code can return them)
        if m in ("int3", "hlt", "ud2"):
            return [], False
        if m == "jmp":
            t = ins.operands[0]
            if t.type == X.X86_OP_IMM:
                ta = t.imm & 0xffffffff
                return ([ta], False) if ta in self.insns else ([], True)
            if va in self.switches and None not in self.switches[va]:
                return list(self.switches[va]), True
            return [], True
        succ = [nxt]
        if (m.startswith("j") or m.startswith("loop")) and ins.operands and ins.operands[0].type == X.X86_OP_IMM:
            succ.append(ins.operands[0].imm & 0xffffffff)
        unknown = any(x not in self.insns for x in succ)
        return [x for x in succ if x in self.insns], unknown

    def prune_flags(self, code):
        reads, kill = {}, {}
        for va, lines in code.items():
            text = "\n".join(lines)
            r = set()
            for f in self.FLAGS:
                for mo in re.finditer(r"c->%s\b(\s*=(?!=))?" % f, text):
                    if not mo.group(1):
                        r.add(f)
            reads[va], kill[va] = r, self.kills(self.insns[va])
        succ = {va: self.successors(va) for va in code}
        live_in = {va: set() for va in code}
        order = sorted(code, reverse=True)
        changed = True
        while changed:
            changed = False
            for va in order:
                nexts, unknown = succ[va]
                out = set(self.FLAGS) if unknown else set().union(*[live_in[n] for n in nexts]) if nexts else set()
                li = reads[va] | (out - kill[va])
                if li != live_in[va]:
                    live_in[va] = li
                    changed = True
        for va, lines in code.items():
            nexts, unknown = succ[va]
            out = set(self.FLAGS) if unknown else set().union(*[live_in[n] for n in nexts]) if nexts else set()
            dead = kill[va] - out
            if not dead:
                continue
            text = "\n".join(lines)
            for f in dead:
                # drop "c->f = ...;" unless the instruction itself reads the new value afterwards
                assigns = list(re.finditer(r"c->%s = [^;]*;" % f, text))
                if len(assigns) != 1 or len(re.findall(r"c->%s\b" % f, text)) != 1:
                    continue
                text = text[:assigns[0].start()] + text[assigns[0].end():]
            code[va] = text.split("\n")

    def emit(self):
        name = getattr(self, "own_name", None) or self.names[self.start]
        self.need_indirect = False
        order = sorted(self.insns)
        code = {}
        for va in order:
            self.out = []
            self.ins(self.insns[va])
            code[va] = self.out
        self.prune_flags(code)
        # A function that links an exception registration into fs:[0] can be resumed in the middle: a catch block's
        # continuation (the CRT jumps there after unwinding). Its body takes the resume address; the wrapper keeps a
        # jump buffer that Dispatch returns to (EhResume in recomp.h).
        eh = any(i.mnemonic == "mov" and i.operands[0].type == X.X86_OP_MEM and i.operands[0].mem.segment
                 and self.regname(i.operands[0].mem.segment) == "fs" and not i.operands[0].mem.base
                 and not i.operands[0].mem.index and i.operands[0].mem.disp == 0 for i in self.insns.values())
        # A function that calls setjmp is resumed the same way: longjmp comes back right after the call.
        eh = eh or any(i.mnemonic == "call" and i.operands and i.operands[0].type == X.X86_OP_IMM
                       and (i.operands[0].imm & 0xffffffff) in SETJMP for i in self.insns.values())
        if eh:
            self.need_indirect = True
            self.out = ["static void %s_body(Ctx* c, uint32_t resume) {" % name, "uint32_t jt = 0; (void)jt;",
                        "if (resume) { jt = resume; goto L_indirect; }"]
        else:
            self.out = ["void %s(Ctx* c) {" % name, "uint32_t jt = 0; (void)jt;"]
        if order[0] != self.start:
            self.out.append("goto %s;" % self.label(self.start))
        prev_end = None
        for va in order:
            ins = self.insns[va]
            if prev_end is not None and prev_end != va:
                self.out.append(("goto %s;" % self.label(prev_end)) if prev_end in self.insns
                                else "%s return;" % self.call_to(prev_end))
            self.out.append("%s:;" % self.label(va))
            self.out.append("/* %08x %s %s */" % (va, ins.mnemonic, ins.op_str))
            self.out += code[va]
            m = ins.mnemonic
            ends = m in ("jmp", "ret", "int3", "hlt", "ud2")
            prev_end = None if ends else va + ins.size
        if prev_end is not None:
            if prev_end in self.insns:
                self.out.append("goto %s;" % self.label(prev_end))
            else:
                self.out.append("%s return;" % self.call_to(prev_end))  # falls into the next function
        if self.need_indirect:
            # computed jumps: any instruction of this function, else another function (a tail call)
            self.out.append("L_indirect:;")
            self.out.append("switch (jt) {")
            for va in order:
                self.out.append("case 0x%08xu: goto %s;" % (va, self.label(va)))
            self.out.append("default: { static GuestIc ic_; DispatchIC(c, jt, &ic_); return; }")
            self.out.append("}")
        self.out.append("}")
        def fix(mo):
            t = int(mo.group(1), 16)
            if t in self.insns:
                return mo.group(0)
            return "{ %s return; }" % self.call_to(t)  # a conditional tail call, or a branch out of the code
        self.out = [re.sub(r"goto L_([0-9a-f]+);", fix, l) for l in self.out]
        used = set(re.findall(r"goto (L_[0-9a-f]+);", "\n".join(self.out)))
        body = "\n".join(l for l in self.out if not (re.match(r"L_[0-9a-f]{8}:;$", l) and l[:-2] not in used))
        body = cache_state(body)
        if eh:
            lo, hi = order[0], order[-1] + self.insns[order[-1]].size
            body += ("\nvoid %s(Ctx* c) {\n"
                     "EhResume eh; eh.prev = (EhResume*)c->eh; eh.lo = 0x%08xu; eh.hi = 0x%08xu; eh.target = 0;\n"
                     "c->eh = &eh;\n"
                     "volatile uint32_t resume = 0;\n"
                     "if (_setjmp(eh.jb)) resume = eh.target;\n"
                     "%s_body(c, resume);\n"
                     "c->eh = eh.prev;\n"
                     "}" % (name, lo, hi, name))
        return body


# ---- guest registers and flags in locals ----
# Every guest store goes through a char pointer (g_mem), so the C compiler has to assume it may change anything in Ctx:
# kept in c->r[], a register would be reloaded after every store. In locals (whose address is never taken) it stays in
# a host register. The locals are written back to Ctx before anything that reads or changes guest state from outside
# (calls into other translated functions, Dispatch, the runtime helpers that use registers or flags) and before
# returning, and read back after those calls.
_REGS = ["c->r[%d]" % i for i in range(8)]
_FLAGS = ["c->cf", "c->zf", "c->sf", "c->of", "c->pf", "c->af"]
_LOCAL = {**{"c->r[%d]" % i: "g%d" % i for i in range(8)}, **{f: "F" + f[3:] for f in _FLAGS}}
_SYNC_CALL = re.compile(r"\b(DispatchIC|Dispatch|Cpuid|Interrupt|Untranslated|FCompareFlags|f_[0-9a-f]{8}(?:_body|_x86)?|N_\w+)\(c\b")
_STATE = re.compile(r"c->r\[[0-7]\]|c->(?:cf|zf|sf|of|pf|af)\b")
_SPILL = "".join("%s = %s, " % (k, v) for k, v in _LOCAL.items())
_RELOAD = "".join(", %s = %s" % (v, k) for k, v in _LOCAL.items())
# Calls only need the registers: MSVC code never passes flags into or out of a call. FCompareFlags only writes flags.
_SPILL_R = "".join("%s = %s, " % (k, v) for k, v in list(_LOCAL.items())[:8])
_RELOAD_R = "".join(", %s = %s" % (v, k) for k, v in list(_LOCAL.items())[:8])
_RELOAD_F = "".join(", %s = %s" % (v, k) for k, v in list(_LOCAL.items())[8:])


def _close_paren(text, i):
    depth = 0
    while i < len(text):
        ch = text[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise ValueError("unbalanced")


def cache_state(body):
    if re.search(r"c->r\[[^0-7]", body):
        raise Unsupported("register access by computed index")
    lines = body.split("\n")
    head = lines[0]  # "void f(Ctx* c) {" or the EH body's opening line
    out = []
    for l in lines[1:]:
        if l.startswith("/*"):
            out.append(l)
            continue
        l = _STATE.sub(lambda m: _LOCAL[m.group(0)], l)
        # calls: write back, call, read back (no read back when the function returns right after)
        res, pos = [], 0
        for m in _SYNC_CALL.finditer(l):
            if m.start() < pos:
                continue
            open_at = l.index("(", m.start())
            close_at = _close_paren(l, open_at)
            call = l[m.start():close_at + 1]
            tail = l[close_at + 1:]
            res.append(l[pos:m.start()])
            m2 = re.match(r"\s*;\s*return;", tail)
            if m.group(1) == "FCompareFlags":
                res.append("(%s%s)" % (call, _RELOAD_F))
                pos = close_at + 1
            elif m2:  # a jump out of the function (tail call): everything written back, flags included (the code
                      # jumped to may test them: a function split in two by discovery); no read back
                res.append("(%s%s); __RET_NOSPILL__" % (_SPILL, call))
                pos = close_at + 1 + m2.end()
            else:  # flags read back too: dead loads cost nothing, and a callee may return a flag (asm helpers)
                res.append("(%s%s%s)" % (_SPILL_R, call, _RELOAD))
                pos = close_at + 1
        res.append(l[pos:])
        l = "".join(res)
        # other returns: write back first
        l = re.sub(r"\breturn;", "{ %s; return; }" % _SPILL.rstrip(", ").replace(", ", "; "), l)
        l = l.replace("__RET_NOSPILL__", "return;")
        out.append(l)
    decl = "uint32_t " + ", ".join("%s = %s" % (v, k) for k, v in _LOCAL.items()) + ";"
    return "\n".join([head, decl] + out)


def main():
    import argparse
    import collections
    ap = argparse.ArgumentParser(description="Translate every discovered function to C.")
    ap.add_argument("exe")
    ap.add_argument("functions")
    ap.add_argument("outdir")
    ap.add_argument("--per-file", type=int, default=2000)
    ap.add_argument("--module", default="exe", help="name of this image's function table")
    ap.add_argument("--base", type=lambda v: int(v, 0), default=None, help="load address of a DLL")
    ap.add_argument("--native", default=None, help="file of 'address N_name' lines: functions replaced by hand-written "
                    "native code (src/native); the translation stays as f_<address>_x86 for their slow paths")
    a = ap.parse_args()
    img = Image(a.exe, a.base)
    starts = sorted(int(l.split()[0], 16) for l in open(a.functions) if l.strip())
    sset = set(starts)
    names = {s: "f_%08x" % s for s in starts}
    native = {}
    if a.native and os.path.exists(a.native):
        for l in open(a.native):
            l = l.split("#")[0].split()
            if len(l) >= 2 and int(l[0], 16) in sset:
                native[int(l[0], 16)] = l[1]
        names.update(native)
        print("native: %d functions" % len(native))
    # The CRT's _setjmp3 writes its "VC20" cookie into the jump buffer: the functions holding that constant are setjmp,
    # and their callers resume after the call when longjmp comes back (Lua's error handling).
    import bisect
    for sec in img.pe.sections:
        if not sec.Characteristics & 0x20000000:
            continue
        data = sec.get_data()
        at = data.find(b"\x30\x32\x43\x56")
        while at >= 0:
            va = img.base + sec.VirtualAddress + at
            k = bisect.bisect_right(starts, va) - 1
            if k >= 0:
                SETJMP.add(starts[k])
            at = data.find(b"\x30\x32\x43\x56", at + 1)
    if SETJMP:
        print("setjmp: %s" % " ".join("%08x" % v for v in sorted(SETJMP)))
    os.makedirs(a.outdir, exist_ok=True)
    missing = collections.Counter()
    ok, bad, chunk, idx = 0, [], [], 0

    def flush():
        nonlocal chunk, idx
        if chunk:
            with open(os.path.join(a.outdir, "%s_%03d.c" % (a.module, idx)), "w") as f:
                f.write('#include "recomp.h"\n#include "%s_decls.h"\n\n' % a.module + "\n\n".join(chunk) + "\n")
            idx += 1
            chunk = []

    for s in starts:
        if len(img.cache) > 200000:
            img.cache.clear()
        try:
            fn = Fn(img, s, sset, names)
            if s in native:
                fn.own_name = "f_%08x_x86" % s
            chunk.append(fn.emit())
            ok += 1
        except Unsupported as ex:
            if os.environ.get("RECOMP_WHY"): print("  %08x: %s" % (s, ex))
            missing[str(ex).split(" ")[0] if str(ex).startswith("register") is False else str(ex)] += 1
            bad.append(s)
            chunk.append("void %s(Ctx* c) { Untranslated(c, 0x%08xu); }" % ("f_%08x_x86" % s if s in native else names[s], s))
        if len(chunk) >= a.per_file:
            flush()
    flush()
    with open(os.path.join(a.outdir, "%s_decls.h" % a.module), "w") as f:
        f.write("#pragma once\n" + "".join("void %s(Ctx* c);\n" % names[s] for s in starts)
                + "".join("void f_%08x_x86(Ctx* c);\n" % s for s in sorted(native)))
    with open(os.path.join(a.outdir, "%s_table.c" % a.module), "w") as f:
        f.write('#include "recomp.h"\n#include "%s_decls.h"\n\nstatic const GuestFnEntry kTable[] = {\n' % a.module)
        f.write("".join("  {0x%08xu, %s},\n" % (s, names[s]) for s in starts))
        f.write("};\n__attribute__((constructor)) static void Register(void) { RegisterFnTable(kTable, %d); }\n" % len(starts))
    print("translated %d, untranslated %d" % (ok, len(bad)))
    for k, v in missing.most_common(40):
        print("  %-12s %d" % (k, v))


if __name__ == "__main__":
    main()
