#!/usr/bin/env python3
"""Installers that carry their MSI inside the exe (NVIDIA PhysX System Software 9.10): find embedded OLE compound
files that open as MSIs and write them out. Usage: carve_msi.py <exe> <out dir>"""
import io
import os
import re
import sys

import olefile

data = open(sys.argv[1], "rb").read()
os.makedirs(sys.argv[2], exist_ok=True)
n = 0
for m in re.finditer(re.escape(b"\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1"), data):
    try:
        ole = olefile.OleFileIO(io.BytesIO(data[m.start():]))
    except Exception:
        continue
    # an MSI has a large data stream (the cabinet); size the file from the OLE header's sector count
    sizes = [ole.get_size("/".join(e)) for e in ole.listdir()]
    if not sizes or max(sizes) < 100000:
        continue
    end = m.start() + (ole.nb_sect + 1) * ole.sectorsize
    path = os.path.join(sys.argv[2], f"embedded_{m.start():x}.msi")
    open(path, "wb").write(data[m.start():min(end, len(data))])
    print(f"embedded MSI at {m.start():#x}: {path}")
    n += 1
sys.exit(0 if n else 1)
