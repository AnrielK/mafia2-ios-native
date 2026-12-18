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
import capstone
import pefile
from capstone import x86 as X

REG32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
REG16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"]
REG8L = ["al", "cl", "dl", "bl"]
REG8H = ["ah", "ch", "dh", "bh"]


class Unsupported(Exception):
    pass


class Image:
    def __init__(self, path):
        self.pe = pefile.PE(path)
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
            self.cache[va] = next(self.md.disasm(bytes(self.mem[o:o + 16]), va, 1), None)
        return self.cache[va]


def walk(img, start, func_starts):
    """Instructions of the function at `start` (same rules as discover.py): {va: insn}, set of branch targets,
    switch tables {jmp va: [targets]}."""
    insns, targets, switches = {}, {start}, {}
    work = [start]
    while work:
        va = work.pop()
        while True:
            if va in insns or not img.is_code(va):
                break
            ins = img.insn(va)
            if ins is None:
                raise Unsupported("undecodable at %08x" % va)
            insns[va] = ins
            m, ops, nxt = ins.mnemonic, ins.operands, va + ins.size
            if m == "jmp":
                if ops[0].type == X.X86_OP_IMM:
                    t = ops[0].imm & 0xffffffff
                    if t not in func_starts or t == start:
                        targets.add(t)
                        work.append(t)
                elif ops[0].type == X.X86_OP_MEM and ops[0].mem.base == 0 and ops[0].mem.scale == 4 and ops[0].mem.index:
                    tbl, lst = ops[0].mem.disp & 0xffffffff, []
                    while len(lst) < 4096:
                        v = img.u32(tbl)
                        if v is None or not img.is_code(v) or (tbl in insns and lst):
                            break
                        lst.append(v)
                        tbl += 4
                    switches[va] = lst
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
        return "Dispatch(c, 0x%08xu);" % t

    # ---- instructions ----
    def ins(self, ins):
        m, ops, nxt = ins.mnemonic, ins.operands, ins.address + ins.size
        e = self.out.append
        rep = ""
        if m.startswith("rep ") or m.startswith("repe ") or m.startswith("repne "):
            rep, m = m.split(" ", 1)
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
                    raise Unsupported("imul16")
            else:
                src = ops[1] if len(ops) == 2 else ops[1]
                a = self.read(ops[0]) if len(ops) == 2 else self.read(src)
                b = self.read(ops[1]) if len(ops) == 2 else self.read(ops[2], ops[0].size)
                if n != 32:
                    raise Unsupported("imul16")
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
            if n != 32:
                raise Unsupported("div8/16")
            if m == "div":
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
        elif m == "push":
            v = self.read(ops[0], 4)
            e("{ uint32_t v = %s; c->r[4] -= 4; W32(c->r[4], v); }" % v)
        elif m == "pop":
            e("{ uint32_t v = R32(c->r[4]); c->r[4] += 4; %s }" % self.write(ops[0], "v"))
        elif m == "leave":
            e("c->r[4] = c->r[5]; c->r[5] = R32(c->r[4]); c->r[4] += 4;")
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
            if ops[0].type != X.X86_OP_REG:
                raise Unsupported("bt mem")
            a, b = self.read(ops[0]), self.read(ops[1])
            e("{ uint32_t a = %s, k = (%s) & 31u; c->cf = (a >> k) & 1;" % (a, b))
            if m != "bt":
                v = {"bts": "a | (1u << k)", "btr": "a & ~(1u << k)", "btc": "a ^ (1u << k)"}[m]
                e("  " + self.write(ops[0], v))
            e("}")
        elif m in ("std", "cld"):
            e("c->df = %d;" % (m == "std"))
        elif m in ("stc", "clc", "cmc"):
            e({"stc": "c->cf = 1;", "clc": "c->cf = 0;", "cmc": "c->cf ^= 1;"}[m])
        elif m in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb", "lodsd", "scasb", "cmpsb"):
            if m == "movsd" and ops and ops[0].type == X.X86_OP_REG:
                raise Unsupported("sse movsd")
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
                e("switch (%s) {" % idx.replace("R32(", "R32(", 1))
                e("default: Dispatch(c, %s); return;" % idx)
                for i, ta in enumerate(sorted(set(self.switches[ins.address]))):
                    e("case 0x%08xu: goto %s;" % (ta, self.label(ta)))
                e("}")
            else:
                e("Dispatch(c, %s); return;" % self.read(t))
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
            e("c->r[4] -= 4; W32(c->r[4], 0x%08xu);" % nxt)
            if t.type == X.X86_OP_IMM:
                e(self.call_to(t.imm & 0xffffffff))
            else:
                e("Dispatch(c, %s);" % self.read(t))
        elif m == "ret":
            k = ops[0].imm if ops else 0
            e("c->r[4] += %d; return;" % (4 + k))
        elif m in ("int3", "hlt", "ud2"):
            e("__builtin_trap();")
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

    def emit(self):
        name = self.names[self.start]
        self.out = ["void %s(Ctx* c) {" % name]
        order = sorted(self.insns)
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
            self.ins(ins)
            m = ins.mnemonic
            ends = m in ("jmp", "ret", "int3", "hlt", "ud2")
            prev_end = None if ends else va + ins.size
        if prev_end is not None:
            if prev_end in self.insns:
                self.out.append("goto %s;" % self.label(prev_end))
            else:
                self.out.append("%s return;" % self.call_to(prev_end))  # falls into the next function
        self.out.append("}")
        return "\n".join(self.out)
