#!/usr/bin/env python3
"""Generates src/bridge/d3d9_bridge.inc: the guest side of every Direct3D 9 interface.

The game holds 32-bit COM pointers into guest memory: a wrapper whose vtable is a table of import thunks. Each thunk
runs a handler made here: it reads the arguments from the guest stack, converts them (guest wrappers to the host
objects of src/metal, guest structure pointers to host pointers, host objects returned through ** to wrappers) and
calls the host method. Methods whose structures differ between 32 and 64 bits (HWND and pointer members) or that
hand out memory (Lock*) are written by hand in d3d9_bridge.cpp and only declared here.

    python3 tools/runtime/gen_d3d9_bridge.py third_party/d3d9-headers/directx/d3d9.h > src/bridge/d3d9_bridge.inc
"""
import re
import sys

INTERFACES = ["IDirect3D9", "IDirect3DDevice9", "IDirect3DSwapChain9", "IDirect3DSurface9", "IDirect3DVolume9",
              "IDirect3DTexture9", "IDirect3DCubeTexture9", "IDirect3DVolumeTexture9", "IDirect3DVertexBuffer9",
              "IDirect3DIndexBuffer9", "IDirect3DVertexDeclaration9", "IDirect3DVertexShader9",
              "IDirect3DPixelShader9", "IDirect3DStateBlock9", "IDirect3DQuery9"]
# BaseTexture and Resource pointers can hold any of these: the wrapper knows its own interface
HAND_WRITTEN = {
    ("IDirect3D9", "CreateDevice"), ("IDirect3D9", "QueryInterface"),
    ("IDirect3DDevice9", "Reset"), ("IDirect3DDevice9", "CreateAdditionalSwapChain"),
    ("IDirect3DDevice9", "GetCreationParameters"), ("IDirect3DDevice9", "Present"),
    ("IDirect3DSwapChain9", "GetPresentParameters"), ("IDirect3DSwapChain9", "Present"),
    ("IDirect3DSurface9", "LockRect"), ("IDirect3DSurface9", "UnlockRect"),
    ("IDirect3DSurface9", "GetDC"), ("IDirect3DSurface9", "GetContainer"),
    ("IDirect3DVolume9", "LockBox"), ("IDirect3DVolume9", "UnlockBox"), ("IDirect3DVolume9", "GetContainer"),
    ("IDirect3DTexture9", "LockRect"), ("IDirect3DTexture9", "UnlockRect"),
    ("IDirect3DCubeTexture9", "LockRect"), ("IDirect3DCubeTexture9", "UnlockRect"),
    ("IDirect3DVolumeTexture9", "LockBox"), ("IDirect3DVolumeTexture9", "UnlockBox"),
    ("IDirect3DVertexBuffer9", "Lock"), ("IDirect3DVertexBuffer9", "Unlock"),
    ("IDirect3DIndexBuffer9", "Lock"), ("IDirect3DIndexBuffer9", "Unlock"),
}
SCALARS = {"UINT", "DWORD", "INT", "int", "WINBOOL", "BOOL", "D3DCOLOR", "HRESULT", "ULONG", "LONG", "WORD"}


def parse(path):
    src = open(path, encoding="utf-8", errors="replace").read()
    out = {}
    for m in re.finditer(r"DECLARE_INTERFACE_\((\w+)\s*,\s*(\w+)\)\s*\{(.*?)\};", src, re.S):
        name, base, body = m.groups()
        methods = []
        for mm in re.finditer(r"STDMETHOD(?:_\(\s*([\w ]+?)\s*,\s*(\w+)\)|\((\w+)\))\s*\(THIS_?\s*(.*?)\)\s*PURE;", body, re.S):
            ret = (mm.group(1) or "HRESULT").strip()
            mname = mm.group(2) or mm.group(3)
            params = []
            ptxt = mm.group(4).strip()
            if ptxt:
                for i, p in enumerate(ptxt.split(",")):
                    p = " ".join(p.replace("*", " * ").split())
                    toks = p.split()
                    pname = toks[-1] if len(toks) > 1 and toks[-1] != "*" else "a%d" % i
                    ptype = " ".join(toks[:-1]) if pname == toks[-1] else p
                    ptype = ptype.replace("struct ", "").replace(" *", "*").replace("* *", "**").replace("* ", "*")
                    params.append((ptype.strip(), pname))
            methods.append((ret, mname, params))
        out[name] = (base, methods)
    return out


def arg_expr(ptype, i, pre, post):
    """Conversion of guest argument i (a uint32_t) to the host parameter type."""
    a = "Arg(c, %d)" % i
    t = ptype.replace("const ", "").strip()
    if t in SCALARS or t.startswith("D3D") and not t.endswith("*"):
        return "(%s)%s" % (ptype, a)
    if t == "float":
        return "U32F(%s)" % a
    if t in ("REFIID", "REFGUID"):
        return "*GPtr<const GUID>(%s)" % a
    if t == "HANDLE*":
        return "nullptr"
    if t == "HWND":
        return "HostWindow(%s)" % a
    if t in ("HDC*", "HDC", "HMONITOR"):
        return "nullptr"
    m = re.match(r"(IDirect3D\w+9)\*\*$", t)
    if m:
        v = "out%d" % i
        pre.append("%s* %s = nullptr;" % (m.group(1), v))
        post.append("if (Arg(c, %d)) W32(Arg(c, %d), WrapHost(%s));" % (i, i, v))
        return "Arg(c, %d) ? &%s : nullptr" % (i, v)
    m = re.match(r"(IDirect3D\w+9|IUnknown)\*$", t)
    if m:
        return "HostOf<%s>(%s)" % (m.group(1), a)
    if t.endswith("*"):
        return "GPtr<%s>(%s)" % (ptype[:-1].strip(), a)
    raise ValueError("unhandled parameter type %r" % ptype)


def main():
    ifaces = parse(sys.argv[1])
    # flatten inherited methods (vtable order: base first)
    def all_methods(n):
        base, ms = ifaces[n]
        if base in ifaces and base != "IUnknown":
            inherited = all_methods(base)
            own = [m for m in ms if m[1] not in {x[1] for x in inherited}]
            return inherited + own
        return ms
    lines = ["// Generated by tools/runtime/gen_d3d9_bridge.py from d3d9.h. Included by d3d9_bridge.cpp.",
             "enum Iface { %s, kIfaceCount };" % ", ".join("k%s_Id" % n for n in INTERFACES),
             "static uint32_t BridgeQueryInterface(Ctx* c, int iface);"]
    for n in INTERFACES:
        ms = all_methods(n)
        lines.append("")
        lines.append("// ---- %s (%d methods) ----" % (n, len(ms)))
        for ret, mname, params in ms:
            fn = "B_%s_%s" % (n, mname)
            if mname == "QueryInterface":
                lines.append("static uint32_t %s(Ctx* c) { return BridgeQueryInterface(c, k%s_Id); }" % (fn, n))
                continue
            if (n, mname) in HAND_WRITTEN:
                lines.append("static uint32_t %s(Ctx* c);  // hand-written" % fn)
                continue
            pre, post, args = [], [], []
            for i, (pt, pn) in enumerate(params, 1):
                args.append(arg_expr(pt, i, pre, post))
            call = "HostOf<%s>(Arg(c, 0))->%s(%s)" % (n, mname, ", ".join(args))
            body = ["static uint32_t %s(Ctx* c) {" % fn]
            body += ["    " + p for p in pre]
            if mname == "Release":
                body.append("    const uint32_t self = Arg(c, 0);")
                body.append("    const ULONG r = HostOf<%s>(self)->Release();" % n)
                body.append("    if (r == 0) ForgetWrapper(self);")
                body.append("    return r;")
            elif ret == "void":
                body.append("    %s;" % call)
                body += ["    " + p for p in post]
                body.append("    return 0;")
            elif ret == "HMONITOR":
                body.append("    %s;" % call)
                body.append("    return 0x00010030u;  // the monitor handle user32 hands out")
            elif ret == "float":
                body.append("    const float r = %s;" % call)
                body += ["    " + p for p in post]
                body.append("    FPush(c, r);")
                body.append("    return c->r[0];")
            else:
                body.append("    const uint32_t r = (uint32_t)%s;" % call)
                body += ["    " + p for p in post]
                body.append("    return r;")
            body.append("}")
            lines += body
        lines.append("static const BridgeMethod k%s[] = {" % n)
        for ret, mname, params in ms:
            lines.append('    {"%s::%s", B_%s_%s, %d},' % (n, mname, n, mname, 4 * (len(params) + 1)))
        lines.append("};")
    lines.append("")
    lines.append("static const BridgeInterface kInterfaces[] = {")
    for n in INTERFACES:
        lines.append("    {k%s, sizeof k%s / sizeof k%s[0]}," % (n, n, n))
    lines.append("};")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
