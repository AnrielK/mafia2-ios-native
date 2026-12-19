# Differential test of translated functions against unicorn (x86 emulation).
#
# A sample of functions is translated and compiled into a shared library together with a small harness. Each one is
# run on random inputs by both: registers (small numbers, pointers into a scratch arena, anything), flags, a random
# arena, random stack arguments. The return lands on a sentinel address. Registers, esp and the written memory (the
# arena, the stack, mafia2.exe's .data) must match; flags are compared too but reported apart (x86 leaves some
# undefined after shifts and multiplies). Inputs on which unicorn faults (a wild pointer) are skipped.
#
#   python3 -I tools/verify/verify.py mafia2.exe functions.txt [count] [seed]
import ctypes
import mmap
import os
import random
import subprocess
import sys
import tempfile

import unicorn
from unicorn import x86_const as U

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "recomp"))
from translate import Fn, Image, Unsupported  # noqa: E402

exe, flist = sys.argv[1], sys.argv[2]
count = int(sys.argv[3]) if len(sys.argv) > 3 else 200
rng = random.Random(int(sys.argv[4]) if len(sys.argv) > 4 else 1)
root = os.path.join(os.path.dirname(__file__), "..", "..")

img = Image(exe)
starts = [int(l.split()[0], 16) for l in open(flist)]
func_set = set(starts)
names = {f: "f_%08x" % f for f in starts}

# ---- pick and translate ----
rng.shuffle(starts)
if os.environ.get("VONLY"):
    starts = [int(x, 16) for x in os.environ["VONLY"].split(",")]
chosen, sources, why = [], [], {}
for f in starts:
    if len(chosen) >= count:
        break
    try:
        fn = Fn(img, f, func_set, {f: names[f]})  # other functions go through Dispatch here
        if not (4 <= len(fn.insns) <= 400) and not os.environ.get("VONLY"):
            continue
        if not os.environ.get("VONLY") and any(i.mnemonic == "call" or (i.mnemonic == "jmp" and i.operands[0].type != 2 and i.address not in fn.switches)
               for i in fn.insns.values()):
            continue  # leaf functions first
        src = fn.emit()
    except Unsupported as ex:
        why[str(ex).split()[0]] = why.get(str(ex).split()[0], 0) + 1
        continue
    chosen.append(f)
    sources.append(src)
print("translated %d leaf functions; most common unsupported: %s" % (
    len(chosen), ", ".join("%s %d" % kv for kv in sorted(why.items(), key=lambda kv: -kv[1])[:12])))

tmp = tempfile.mkdtemp()
csrc = os.path.join(tmp, "t.c")
with open(csrc, "w") as fo:
    fo.write('#include "recomp.h"\n#include <setjmp.h>\nuint8_t* g_mem;\n')
    fo.write("static jmp_buf g_jb;\nvoid Dispatch(Ctx* c, uint32_t t) { (void)c; (void)t; longjmp(g_jb, 2); }\n")
    fo.write("void DispatchMiss(Ctx* c, uint32_t t, GuestIc* ic) { (void)ic; Dispatch(c, t); }\n")
    fo.write("void DispatchImport(Ctx* c, uint32_t t) { Dispatch(c, t); }\n")
    fo.write("void Untranslated(Ctx* c, uint32_t t) { (void)c; (void)t; longjmp(g_jb, 3); }\n")
    for f in chosen:
        fo.write("void f_%08x(Ctx* c);\n" % f)
    fo.write("\n".join(sources))
    fo.write("\nstatic GuestFn g_tab[] = {%s};\n" % ", ".join("f_%08x" % f for f in chosen))
    fo.write("""
void set_mem(uint8_t* m) { g_mem = m; }
int run(int i, uint32_t* r, uint32_t* fl, double* st0, uint32_t* top) {
    Ctx c; memset(&c, 0, sizeof c);
    c.fpu_cw = 0x27f; c.mxcsr = 0x1f80;
    memcpy(c.r, r, 32);
    c.cf = fl[0]; c.zf = fl[1]; c.sf = fl[2]; c.of = fl[3]; c.pf = fl[4]; c.af = fl[5];
    int k = setjmp(g_jb);
    if (k) return k;
    g_tab[i](&c);
    memcpy(r, c.r, 32);
    fl[0] = c.cf; fl[1] = c.zf; fl[2] = c.sf; fl[3] = c.of; fl[4] = c.pf; fl[5] = c.af;
    *st0 = c.st[c.st_top & 7]; *top = c.st_top;
    return 0;
}
""")
lib = os.path.join(tmp, "t.so")
cc = subprocess.run(["gcc", "-O1", "-shared", "-fPIC", "-w", "-I", os.path.join(root, "src", "recomp"), csrc, "-o", lib],
                    capture_output=True, text=True)
if cc.returncode:
    print(cc.stderr[:4000])
    sys.exit(1)
L = ctypes.CDLL(lib)

# ---- memory ----
WIN = mmap.mmap(-1, 1 << 32, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS | getattr(mmap, "MAP_NORESERVE", 0))
win_addr = ctypes.addressof(ctypes.c_char.from_buffer(WIN))
L.set_mem(ctypes.c_void_p(win_addr))
base = img.base
image_bytes = bytes(img.mem)
IMG_LO, IMG_HI = base, (base + len(image_bytes) + 0xfff) & ~0xfff
data_sec = next(s for s in img.pe.sections if s.Name.startswith(b".data"))
DATA_LO, DATA_HI = base + data_sec.VirtualAddress, base + data_sec.VirtualAddress + data_sec.Misc_VirtualSize
ARENA, ARENA_SZ = 0x10000000, 0x100000
STACK, STACK_SZ = 0x20000000, 0x40000
SENTINEL = 0x30000000
WIN[IMG_LO:IMG_LO + len(image_bytes)] = image_bytes
data_init = WIN[DATA_LO:DATA_HI]

mu_template = None


def make_uc():
    uc = unicorn.Uc(unicorn.UC_ARCH_X86, unicorn.UC_MODE_32)
    uc.mem_map(IMG_LO, IMG_HI - IMG_LO)
    uc.mem_write(IMG_LO, image_bytes)
    uc.mem_map(ARENA, ARENA_SZ)
    uc.mem_map(STACK, STACK_SZ)
    uc.mem_map(SENTINEL, 0x1000)
    return uc


uc = make_uc()
extra_pages = {}  # page -> initial bytes: memory the function reached outside the known regions (wild pointers)


def on_unmapped(uc_, access, address, size, value, data):
    first, last = address & 0xfffff000, (address + max(size, 1) - 1) & 0xfffff000
    if last >= 0xffffe000 or last < first:
        return False
    for page in range(first, last + 0x1000, 0x1000):
        if page in extra_pages or page < 0x1000 or len(extra_pages) > 64:
            if page < 0x1000 or len(extra_pages) > 64:
                return False
            continue
        r = random.Random(page ^ trial_seed)
        content = bytes(r.getrandbits(8) for _ in range(0x1000))
        uc_.mem_map(page, 0x1000)
        uc_.mem_write(page, content)
        extra_pages[page] = content
    return True


uc.hook_add(unicorn.UC_HOOK_MEM_UNMAPPED, on_unmapped)
trial_seed = 0


def rand_reg():
    k = rng.random()
    if k < 0.6:
        return ARENA + rng.randrange(0, ARENA_SZ - 0x1000) & ~3
    if k < 0.7:
        return rng.randrange(0, 64)
    return rng.getrandbits(32)


ok = bad = skipped = flag_diff = 0
skip_why = {}
report = []
for i, f in enumerate(chosen):
    fails = 0
    for t in range(12):
        arena = bytes(rng.getrandbits(8) for _ in range(256)) * (ARENA_SZ // 256)
        # pointers sprinkled into the arena so loaded pointers stay inside it
        arena = bytearray(arena)
        for _ in range(512):
            o = rng.randrange(0, ARENA_SZ - 4) & ~3
            arena[o:o + 4] = (ARENA + rng.randrange(0, ARENA_SZ - 0x1000) & ~3).to_bytes(4, "little")
        arena = bytes(arena)
        stack = bytearray(STACK_SZ)
        esp = STACK + STACK_SZ - 0x1000
        for k in range(16):
            stack[esp - STACK + 4 + 4 * k: esp - STACK + 8 + 4 * k] = rand_reg().to_bytes(4, "little")
        stack[esp - STACK:esp - STACK + 4] = SENTINEL.to_bytes(4, "little")
        stack = bytes(stack)
        for page in extra_pages:
            uc.mem_unmap(page, 0x1000)
            WIN[page:page + 0x1000] = bytes(0x1000)
        extra_pages.clear()
        trial_seed = rng.getrandbits(32)
        regs = [rand_reg() for _ in range(8)]
        regs[4] = esp
        flags = [rng.getrandbits(1) for _ in range(6)]
        # unicorn
        uc.mem_write(ARENA, arena)
        uc.mem_write(STACK, stack)
        uc.mem_write(DATA_LO, data_init)
        for r, v in zip([U.UC_X86_REG_EAX, U.UC_X86_REG_ECX, U.UC_X86_REG_EDX, U.UC_X86_REG_EBX, U.UC_X86_REG_ESP,
                         U.UC_X86_REG_EBP, U.UC_X86_REG_ESI, U.UC_X86_REG_EDI], regs):
            uc.reg_write(r, v)
        ef = 0x202 | flags[0] | flags[4] << 2 | flags[5] << 4 | flags[1] << 6 | flags[2] << 7 | flags[3] << 11
        uc.reg_write(U.UC_X86_REG_EFLAGS, ef)
        uc.reg_write(U.UC_X86_REG_FPCW, 0x27f)
        uc.reg_write(U.UC_X86_REG_FPSW, 0)
        uc.reg_write(U.UC_X86_REG_FPTAG, 0xffff)
        uc.reg_write(U.UC_X86_REG_MXCSR, 0x1f80)
        for xr in range(8):
            uc.reg_write(U.UC_X86_REG_XMM0 + xr, 0)
        try:
            uc.emu_start(f, SENTINEL, count=200000)
        except unicorn.UcError:
            skipped += 1
            skip_why["fault"] = skip_why.get("fault", 0) + 1
            continue
        if uc.reg_read(U.UC_X86_REG_EIP) != SENTINEL:
            skipped += 1
            skip_why["long"] = skip_why.get("long", 0) + 1
            if os.environ.get("VDEBUG") and skip_why["long"] < 6:
                print("long: f %08x eip %08x" % (f, uc.reg_read(U.UC_X86_REG_EIP)))
            continue
        u_regs = [uc.reg_read(r) for r in [U.UC_X86_REG_EAX, U.UC_X86_REG_ECX, U.UC_X86_REG_EDX, U.UC_X86_REG_EBX,
                                           U.UC_X86_REG_ESP, U.UC_X86_REG_EBP, U.UC_X86_REG_ESI, U.UC_X86_REG_EDI]]
        u_ef = uc.reg_read(U.UC_X86_REG_EFLAGS)
        u_top = (uc.reg_read(U.UC_X86_REG_FPSW) >> 11) & 7
        u_st0 = uc.reg_read(U.UC_X86_REG_FP0 + u_top)
        u_flags = [u_ef & 1, u_ef >> 6 & 1, u_ef >> 7 & 1, u_ef >> 11 & 1, u_ef >> 2 & 1, u_ef >> 4 & 1]
        u_arena, u_stack, u_data = bytes(uc.mem_read(ARENA, ARENA_SZ)), bytes(uc.mem_read(STACK, STACK_SZ)), bytes(uc.mem_read(DATA_LO, DATA_HI - DATA_LO))
        # translated
        WIN[ARENA:ARENA + ARENA_SZ] = arena
        WIN[STACK:STACK + STACK_SZ] = stack
        WIN[DATA_LO:DATA_HI] = data_init
        u_extra = {p: bytes(uc.mem_read(p, 0x1000)) for p in extra_pages}
        for p_, content in extra_pages.items():
            WIN[p_:p_ + 0x1000] = content
        cr = (ctypes.c_uint32 * 8)(*regs)
        cf = (ctypes.c_uint32 * 6)(*flags)
        st0, top = ctypes.c_double(), ctypes.c_uint32()
        k = L.run(i, cr, cf, ctypes.byref(st0), ctypes.byref(top))
        if k:
            skipped += 1
            skip_why["dispatch"] = skip_why.get("dispatch", 0) + 1
            continue
        mism = []
        if list(cr) != u_regs:
            mism.append("regs " + " ".join("%s %08x/%08x" % (n, a, b) for n, a, b in zip(
                ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"], cr, u_regs) if a != b))
        for nm, lo, ub in [("arena", ARENA, u_arena), ("stack", STACK, u_stack), ("data", DATA_LO, u_data)] + [
                ("page", p_, b) for p_, b in u_extra.items()]:
            mine = WIN[lo:lo + len(ub)]
            if mine != ub:
                d = next(j for j in range(len(ub)) if mine[j] != ub[j])
                d &= ~3
                mism.append("%s at %08x: %s/%s" % (nm, lo + d, bytes(mine[d:d + 4])[::-1].hex(), bytes(ub[d:d + 4])[::-1].hex()))
        if top.value != u_top:
            mism.append("x87 top %d/%d" % (top.value, u_top))
        elif u_top != 0:
            mant, ex = u_st0
            uv = 0.0 if mant == 0 else (-1 if ex & 0x8000 else 1) * mant * 2.0 ** ((ex & 0x7fff) - 16383 - 63)
            if not (uv == st0.value or (uv != uv and st0.value != st0.value)):
                mism.append("st0 %r/%r" % (st0.value, uv))
        if mism:
            fails += 1
            if os.environ.get("VONLY"):
                print("regs in", ["%08x" % x for x in regs], "extra pages", ["%08x" % p_ for p_ in extra_pages], mism)
            if fails == 1:
                report.append("f_%08x: %s" % (f, "; ".join(mism)))
        else:
            ok += 1
            if list(cf) != u_flags:
                flag_diff += 1
    if fails:
        bad += 1
print("runs ok %d, functions with a mismatch %d of %d, skipped runs (fault/loop) %d, runs with only flags differing %d" % (
    ok, bad, len(chosen), skipped, flag_diff))
print("skipped:", skip_why)
for line in report[:40]:
    print("  " + line)
