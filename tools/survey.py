# Survey of mafia2.exe for the recompiler design: sections, imports, code size, instruction mix (linear sweep).
import sys, collections, pefile, capstone
pe = pefile.PE(sys.argv[1], fast_load=False)
base = pe.OPTIONAL_HEADER.ImageBase
print("image base %x entry %x" % (base, base + pe.OPTIONAL_HEADER.AddressOfEntryPoint))
for s in pe.sections:
    print("  %-8s va %08x vsize %8x raw %8x flags %08x" % (s.Name.rstrip(b'\0').decode(), base + s.VirtualAddress, s.Misc_VirtualSize, s.SizeOfRawData, s.Characteristics))
n = sum(len(e.imports) for e in pe.DIRECTORY_ENTRY_IMPORT)
print("imports: %d from %s" % (n, ", ".join(e.dll.decode() for e in pe.DIRECTORY_ENTRY_IMPORT)))
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.skipdata = True
mn = collections.Counter(); total = 0
for s in pe.sections:
    if not s.Characteristics & 0x20000000: continue
    data = s.get_data()
    for ins in md.disasm_lite(data, base + s.VirtualAddress):
        mn[ins[2]] += 1; total += 1
print("instructions (linear sweep): %d" % total)
x87 = sum(v for k, v in mn.items() if k.startswith('f') and k not in ('femms',))
sse = sum(v for k, v in mn.items() if k.endswith(('ps','ss','pd','sd')) or k.startswith(('cvt','movd','movq','p')) )
print("x87 ops %d, SSE-ish ops %d, lock-prefixed %d" % (x87, sse, sum(v for k,v in mn.items() if k.startswith('lock'))))
for k, v in mn.most_common(60): print("  %-10s %d" % (k, v))
