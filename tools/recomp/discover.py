# Function discovery for a 32-bit PE (stage 1 of the recompiler).
#
# Roots: the entry point, exports, every relocated absolute address that lands in an executable section (vtables,
# callbacks, jump tables, function pointers in code and data), and TLS callbacks. From each root the code is walked
# block by block (recursive descent): direct calls add new functions, direct jumps and conditional branches extend
# the current one, `jmp [table + reg*4]` reads its table from the relocated entries that follow. A relocated pointer
# into the middle of a known function is kept as a block start of that function (switch targets), not a function.
#
# Output: functions.txt (start, number of blocks, number of instructions, end) and a summary.
#   python3 -I tools/recomp/discover.py mafia2.exe out_dir [load address of a DLL]
import os
import sys
from collections import defaultdict

import capstone
import pefile
from capstone import x86 as X

pe = pefile.PE(sys.argv[1])
out = sys.argv[2]
if len(sys.argv) > 3:  # a DLL: discovered at the address the runtime loads it at
    new_base = int(sys.argv[3], 0)
    if new_base != pe.OPTIONAL_HEADER.ImageBase:
        pe.relocate_image(new_base)
        pe.OPTIONAL_HEADER.ImageBase = new_base
os.makedirs(out, exist_ok=True)
base = pe.OPTIONAL_HEADER.ImageBase
image = pe.get_memory_mapped_image()
exec_ranges = [(base + s.VirtualAddress, base + s.VirtualAddress + s.Misc_VirtualSize)
               for s in pe.sections if s.Characteristics & 0x20000000]


def is_code(va):
    return any(a <= va < b for a, b in exec_ranges)


def u32(va):
    o = va - base
    return int.from_bytes(image[o:o + 4], "little") if 0 <= o <= len(image) - 4 else None


# relocated dwords: their addresses and values
reloc_at = set()
for d in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []):
    for e in d.entries:
        if e.type == 3:  # HIGHLOW
            reloc_at.add(base + e.rva)
code_ptrs = {}
for at in reloc_at:
    v = u32(at)
    if v is not None and is_code(v):
        code_ptrs[at] = v
if not reloc_at:
    # No relocation table (fixed base): every aligned dword of the data sections that points into code is taken as a
    # pointer (vtables, callbacks, switch tables placed in data).
    for s in pe.sections:
        if s.Characteristics & 0x20000000:
            continue
        lo = base + s.VirtualAddress
        for at in range(lo, lo + min(s.Misc_VirtualSize, s.SizeOfRawData) - 3, 4):
            v = u32(at)
            if v is not None and is_code(v):
                code_ptrs[at] = v

md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.detail = True

roots = {base + pe.OPTIONAL_HEADER.AddressOfEntryPoint}
if hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
    roots |= {base + s.address for s in pe.DIRECTORY_ENTRY_EXPORT.symbols if is_code(base + s.address)}
data_ptr_targets = set(code_ptrs.values())

decoded = {}  # va -> (size, mnemonic)


def decode(va):
    o = va - base
    try:
        return next(md.disasm(bytes(image[o:o + 16]), va, 1))
    except StopIteration:
        return None


funcs = {}  # start -> set of block starts
owner = {}  # instruction va -> function start
pending = list(roots)
bad = 0
imm_targets = set()
call_targets = set()


CERTAIN = None  # phase 2: the instructions of phase 1 (only those hide a new start)


def walk_one(f, force=False):
    global bad
    if f in funcs or not is_code(f):
        return
    if not force and f in owner and f not in call_targets and (CERTAIN is None or f in CERTAIN):
        return  # code of another function (a direct call target is always a function of its own)
    blocks = set()
    work = [f]
    insns = 0
    while work:
        b = work.pop()
        if b in blocks or not is_code(b):
            continue
        if not force and b != f and b in owner and owner[b] != f and (CERTAIN is None or b in CERTAIN):
            continue  # shared tail / another function's code
        blocks.add(b)
        va = b
        while True:
            ins = decode(va)
            if ins is None:
                bad += 1
                break
            if not force or va not in owner:
                owner[va] = f
            insns += 1
            m = ins.mnemonic
            nxt = va + ins.size
            ops = ins.operands
            for op in ops:  # push offset fn / mov reg, offset fn: callbacks
                if op.type == X.X86_OP_IMM and m in ("push", "mov", "and") and is_code(op.imm & 0xffffffff):
                    imm_targets.add(op.imm & 0xffffffff)
            if m == "call":
                if ops and ops[0].type == X.X86_OP_IMM and is_code(ops[0].imm):
                    call_targets.add(ops[0].imm)
                    pending.append(ops[0].imm)
            elif m == "jmp":
                if ops and ops[0].type == X.X86_OP_IMM:
                    t = ops[0].imm
                    if t not in funcs and t not in roots:
                        work.append(t)  # (a jump to a known function start is a tail call)
                elif ops and ops[0].type == X.X86_OP_MEM and ops[0].mem.base == 0 and ops[0].mem.scale == 4:
                    tbl = ops[0].mem.disp & 0xffffffff  # switch table: in data, or right after the code (MSVC)
                    n = skipped = 0
                    while n < 4096:
                        v = u32(tbl)
                        if v is None or not is_code(v) or (tbl in owner and n):
                            if not n and skipped < 3 and v is not None:
                                skipped += 1  # tables whose first entries are never used (the CRT's memcpy)
                                tbl += 4
                                continue
                            break
                        work.append(v)
                        tbl += 4
                        n += 1
                    base_t, k = ops[0].mem.disp & 0xffffffff, 1  # entries below: a negative index
                    while k <= 64:
                        v = u32(base_t - 4 * k)
                        if v is None or not is_code(v) or abs(v - va) > 0x10000 or (base_t - 4 * k) in owner:
                            break
                        work.append(v)
                        k += 1
                break
            elif m.startswith("j") or m.startswith("loop") or m == "jecxz":
                if ops and ops[0].type == X.X86_OP_IMM:
                    work.append(ops[0].imm)
                work.append(nxt)
                break
            elif m in ("ret", "retf", "int3", "hlt", "ud2"):
                break
            if nxt in blocks:
                break
            va = nxt
    funcs[f] = (blocks, insns)


def walk_all():
    while pending:
        walk_one(pending.pop())


# phase 1: the entry point, exports and everything reached by direct calls; phase 2: pointers found in data whose
# target is not already code of a known function (switch tables point inside functions), repeated as it grows.
walk_all()
# Code reached in phase 1 is certain; a phase-2 function can be a misaligned decode of data or of another function,
# so its instructions do not hide a pointer target (the static initializer table pointed into such a decode).
CERTAIN = set(owner)
done_targets = set()
while True:  # phase-2 functions bring new pointers (push offset ctor in a constructor reached through a vtable)
    todo = sorted((data_ptr_targets | imm_targets) - done_targets)
    if not todo:
        break
    for t in todo:
        done_targets.add(t)
        if t not in CERTAIN and t not in funcs:
            pending.append(t)
            walk_all()

# An address the code stores as a callback (mov [obj+4], offset fn) that discovery took as part of another function
# (reached by a jump into it): it is called through the pointer, so it gets an entry of its own (its blocks are
# duplicated).
def looks_like_start(t):  # aligned, after padding or a return: not a label inside a function (switch tables)
    o = t - base
    if t % 16 or o < 3:
        return False
    return image[o - 1] in (0xcc, 0x90, 0xc3) or image[o - 3] == 0xc2


def short_stub(t):  # a few instructions straight to a ret (the CRT's x87 helpers: fstp st(0); fld1; ret)
    va = t
    for _ in range(8):
        ins = decode(va)
        if ins is None:
            return False
        m = ins.mnemonic
        if m == "ret":
            return True
        if m.startswith("j") or m in ("call", "int3", "hlt", "ud2", "retf", "iretd") or m.startswith("loop"):
            return False
        va += ins.size
    return False


# Pointers at unaligned places in the data (packed tables: the CRT's x87 exception tables point at such stubs)
unaligned = set()
if not reloc_at:
    for s in pe.sections:
        if s.Characteristics & 0x20000000:
            continue
        lo = base + s.VirtualAddress
        for at in range(lo, lo + min(s.Misc_VirtualSize, s.SizeOfRawData) - 3):
            if at % 4:
                v = u32(at)
                if v is None or not is_code(v) or v in funcs:
                    continue
                # a short stub, or one of a run of pointers (the CRT's per-function tables: exp's handlers ...)
                near = any(is_code(u32(at + d) or 0) for d in (-4, 4))
                if short_stub(v) or near:
                    unaligned.add(v)

forced = 0
for t in sorted(imm_targets | {v for v in data_ptr_targets if looks_like_start(v)} | unaligned):
    if t not in funcs and (t in owner or t in unaligned) and is_code(t) and decode(t) is not None:
        pending.clear()
        walk_one(t, force=True)
        forced += 1
        walk_all()
print("callback entries inside other functions: %d" % forced)

with open(os.path.join(out, "functions.txt"), "w") as fo:
    for f in sorted(funcs):
        blocks, n = funcs[f]
        fo.write("%08x %d %d\n" % (f, len(blocks), n))
total = sum(n for _, n in funcs.values())
funcs_ins = total
print("functions %d, instructions %d, undecodable stops %d, relocated code pointers %d" % (
    len(funcs), total, bad, len(code_ptrs)))
