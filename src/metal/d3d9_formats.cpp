// D3DFORMAT -> MTLPixelFormat, with the conversions and swizzles D3D9 formats need on Apple GPUs.
#include "d3d9_metal.h"

namespace d3d9mtl {
namespace {

using MTL::TextureSwizzleRed;
using MTL::TextureSwizzleGreen;
using MTL::TextureSwizzleBlue;
using MTL::TextureSwizzleAlpha;
using MTL::TextureSwizzleOne;
using MTL::TextureSwizzleZero;

constexpr D3DFORMAT FourCC(char a, char b, char c, char d) {
    return D3DFORMAT(uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24));
}
constexpr D3DFORMAT kINTZ = FourCC('I', 'N', 'T', 'Z');
constexpr D3DFORMAT kDF24 = FourCC('D', 'F', '2', '4');
constexpr D3DFORMAT kDF16 = FourCC('D', 'F', '1', '6');
constexpr D3DFORMAT kNULL = FourCC('N', 'U', 'L', 'L');
constexpr D3DFORMAT kATI1 = FourCC('A', 'T', 'I', '1');
constexpr D3DFORMAT kATI2 = FourCC('A', 'T', 'I', '2');

std::vector<FormatInfo> BuildTable() {
    std::vector<FormatInfo> t;
    auto add = [&](D3DFORMAT d, MTL::PixelFormat m, uint32_t bytes, bool rt) -> FormatInfo& {
        FormatInfo f;
        f.d3d = d;
        f.mtl = m;
        f.bytes = bytes;
        f.mtl_bytes = bytes;
        f.renderable = rt;
        t.push_back(f);
        return t.back();
    };
    auto swz = [](FormatInfo& f, MTL::TextureSwizzle r, MTL::TextureSwizzle g, MTL::TextureSwizzle b, MTL::TextureSwizzle a) {
        f.swizzle = true;
        f.swz = MTL::TextureSwizzleChannels{r, g, b, a};
    };
    add(D3DFMT_A8R8G8B8, MTL::PixelFormatBGRA8Unorm, 4, true).srgb = MTL::PixelFormatBGRA8Unorm_sRGB;
    {
        FormatInfo& f = add(D3DFMT_X8R8G8B8, MTL::PixelFormatBGRA8Unorm, 4, true);
        f.srgb = MTL::PixelFormatBGRA8Unorm_sRGB;
        f.x_alpha = true;
        swz(f, TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleBlue, TextureSwizzleOne);
    }
    add(D3DFMT_A8B8G8R8, MTL::PixelFormatRGBA8Unorm, 4, true).srgb = MTL::PixelFormatRGBA8Unorm_sRGB;
    {
        FormatInfo& f = add(D3DFMT_X8B8G8R8, MTL::PixelFormatRGBA8Unorm, 4, true);
        f.srgb = MTL::PixelFormatRGBA8Unorm_sRGB;
        f.x_alpha = true;
        swz(f, TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleBlue, TextureSwizzleOne);
    }
    {
        FormatInfo& f = add(D3DFMT_R8G8B8, MTL::PixelFormatBGRA8Unorm, 3, false);
        f.mtl_bytes = 4;
        f.convert = true;
        f.x_alpha = true;
    }
    add(D3DFMT_R5G6B5, MTL::PixelFormatB5G6R5Unorm, 2, true).x_alpha = true;
    add(D3DFMT_A1R5G5B5, MTL::PixelFormatBGR5A1Unorm, 2, true);
    {
        FormatInfo& f = add(D3DFMT_X1R5G5B5, MTL::PixelFormatBGR5A1Unorm, 2, true);
        f.x_alpha = true;
        swz(f, TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleBlue, TextureSwizzleOne);
    }
    for (D3DFORMAT d : {D3DFMT_A4R4G4B4, D3DFMT_X4R4G4B4, D3DFMT_A8R3G3B2, D3DFMT_R3G3B2}) {
        FormatInfo& f = add(d, MTL::PixelFormatBGRA8Unorm, d == D3DFMT_R3G3B2 ? 1 : 2, false);
        f.mtl_bytes = 4;
        f.convert = true;
        f.x_alpha = d == D3DFMT_X4R4G4B4 || d == D3DFMT_R3G3B2;
    }
    add(D3DFMT_A2R10G10B10, MTL::PixelFormatBGR10A2Unorm, 4, true);
    add(D3DFMT_A2B10G10R10, MTL::PixelFormatRGB10A2Unorm, 4, true);
    swz(add(D3DFMT_G16R16, MTL::PixelFormatRG16Unorm, 4, true), TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleOne, TextureSwizzleOne);
    add(D3DFMT_A16B16G16R16, MTL::PixelFormatRGBA16Unorm, 8, true);
    swz(add(D3DFMT_L8, MTL::PixelFormatR8Unorm, 1, true), TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleOne);
    swz(add(D3DFMT_A8L8, MTL::PixelFormatRG8Unorm, 2, true), TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleGreen);
    {
        FormatInfo& f = add(D3DFMT_A4L4, MTL::PixelFormatRG8Unorm, 1, false);
        f.mtl_bytes = 2;
        f.convert = true;
        swz(f, TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleGreen);
    }
    swz(add(D3DFMT_L16, MTL::PixelFormatR16Unorm, 2, true), TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleOne);
    add(D3DFMT_A8, MTL::PixelFormatA8Unorm, 1, false);
    swz(add(D3DFMT_V8U8, MTL::PixelFormatRG8Snorm, 2, false), TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleOne, TextureSwizzleOne);
    add(D3DFMT_Q8W8V8U8, MTL::PixelFormatRGBA8Snorm, 4, false);
    swz(add(D3DFMT_V16U16, MTL::PixelFormatRG16Snorm, 4, false), TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleOne, TextureSwizzleOne);
    add(D3DFMT_Q16W16V16U16, MTL::PixelFormatRGBA16Snorm, 8, false);
    swz(add(D3DFMT_R16F, MTL::PixelFormatR16Float, 2, true), TextureSwizzleRed, TextureSwizzleOne, TextureSwizzleOne, TextureSwizzleOne);
    swz(add(D3DFMT_G16R16F, MTL::PixelFormatRG16Float, 4, true), TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleOne, TextureSwizzleOne);
    add(D3DFMT_A16B16G16R16F, MTL::PixelFormatRGBA16Float, 8, true);
    swz(add(D3DFMT_R32F, MTL::PixelFormatR32Float, 4, true), TextureSwizzleRed, TextureSwizzleOne, TextureSwizzleOne, TextureSwizzleOne);
    swz(add(D3DFMT_G32R32F, MTL::PixelFormatRG32Float, 8, true), TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleOne, TextureSwizzleOne);
    add(D3DFMT_A32B32G32R32F, MTL::PixelFormatRGBA32Float, 16, true);
    // block compressed
    auto bc = [&](D3DFORMAT d, MTL::PixelFormat m, MTL::PixelFormat s, uint32_t bytes) {
        FormatInfo& f = add(d, m, bytes, false);
        f.srgb = s;
        f.block = 4;
        return &f;
    };
    bc(D3DFMT_DXT1, MTL::PixelFormatBC1_RGBA, MTL::PixelFormatBC1_RGBA_sRGB, 8);
    bc(D3DFMT_DXT2, MTL::PixelFormatBC2_RGBA, MTL::PixelFormatBC2_RGBA_sRGB, 16);
    bc(D3DFMT_DXT3, MTL::PixelFormatBC2_RGBA, MTL::PixelFormatBC2_RGBA_sRGB, 16);
    bc(D3DFMT_DXT4, MTL::PixelFormatBC3_RGBA, MTL::PixelFormatBC3_RGBA_sRGB, 16);
    bc(D3DFMT_DXT5, MTL::PixelFormatBC3_RGBA, MTL::PixelFormatBC3_RGBA_sRGB, 16);
    swz(*bc(kATI1, MTL::PixelFormatBC4_RUnorm, MTL::PixelFormatInvalid, 8), TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleRed, TextureSwizzleRed);
    swz(*bc(kATI2, MTL::PixelFormatBC5_RGUnorm, MTL::PixelFormatInvalid, 16), TextureSwizzleRed, TextureSwizzleGreen, TextureSwizzleOne, TextureSwizzleOne);
    // depth (iOS has no 24-bit depth: D24 formats are 32-bit float + stencil)
    auto ds = [&](D3DFORMAT d, MTL::PixelFormat m, uint32_t bytes, bool stencil, bool as_value) {
        FormatInfo& f = add(d, m, bytes, true);
        f.depth = true;
        f.stencil = stencil;
        f.sampled_as_depth = as_value;
        f.mtl_bytes = m == MTL::PixelFormatDepth32Float_Stencil8 ? 8 : m == MTL::PixelFormatDepth16Unorm ? 2 : 4;
    };
    ds(D3DFMT_D16, MTL::PixelFormatDepth16Unorm, 2, false, false);
    ds(D3DFMT_D16_LOCKABLE, MTL::PixelFormatDepth16Unorm, 2, false, false);
    ds(D3DFMT_D24S8, MTL::PixelFormatDepth32Float_Stencil8, 4, true, false);
    ds(D3DFMT_D24X8, MTL::PixelFormatDepth32Float_Stencil8, 4, true, false);
    ds(D3DFMT_D24X4S4, MTL::PixelFormatDepth32Float_Stencil8, 4, true, false);
    ds(D3DFMT_D24FS8, MTL::PixelFormatDepth32Float_Stencil8, 4, true, false);
    ds(D3DFMT_D15S1, MTL::PixelFormatDepth32Float_Stencil8, 2, true, false);
    ds(D3DFMT_D32, MTL::PixelFormatDepth32Float, 4, false, false);
    ds(D3DFMT_D32F_LOCKABLE, MTL::PixelFormatDepth32Float, 4, false, false);
    ds(kINTZ, MTL::PixelFormatDepth32Float_Stencil8, 4, true, true);
    ds(kDF24, MTL::PixelFormatDepth32Float, 4, false, true);
    ds(kDF16, MTL::PixelFormatDepth16Unorm, 2, false, true);
    {
        FormatInfo& f = add(kNULL, MTL::PixelFormatInvalid, 0, true);
        f.null_rt = true;
    }
    return t;
}

const std::vector<FormatInfo>& Table() {
    static const std::vector<FormatInfo> t = BuildTable();
    return t;
}

}  // namespace

const FormatInfo* GetFormat(D3DFORMAT f) {
    for (const FormatInfo& fi : Table()) if (fi.d3d == f) return &fi;
    return nullptr;
}

bool IsBC(D3DFORMAT f) {
    const FormatInfo* fi = GetFormat(f);
    return fi && fi->block == 4;
}

uint32_t RowPitch(const FormatInfo& fi, uint32_t width) {
    if (fi.block > 1) return ((width + 3) / 4) * fi.bytes;
    return (width * fi.bytes + 3) & ~3u;  // 4-byte aligned rows (Metal buffer copies)
}

uint32_t RowCount(const FormatInfo& fi, uint32_t height) { return fi.block > 1 ? (height + 3) / 4 : height; }

void ConvertRows(const FormatInfo& fi, const uint8_t* src, uint32_t sp, uint8_t* dst, uint32_t dp, uint32_t w, uint32_t rows) {
    for (uint32_t y = 0; y < rows; ++y) {
        const uint8_t* s = src + size_t(y) * sp;
        uint8_t* d = dst + size_t(y) * dp;
        switch (fi.d3d) {
            case D3DFMT_R8G8B8:
                for (uint32_t x = 0; x < w; ++x) { d[4 * x] = s[3 * x]; d[4 * x + 1] = s[3 * x + 1]; d[4 * x + 2] = s[3 * x + 2]; d[4 * x + 3] = 255; }
                break;
            case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
                for (uint32_t x = 0; x < w; ++x) {
                    uint16_t v = uint16_t(s[2 * x] | (s[2 * x + 1] << 8));
                    d[4 * x + 0] = uint8_t((v & 0xf) * 17);
                    d[4 * x + 1] = uint8_t(((v >> 4) & 0xf) * 17);
                    d[4 * x + 2] = uint8_t(((v >> 8) & 0xf) * 17);
                    d[4 * x + 3] = fi.d3d == D3DFMT_X4R4G4B4 ? 255 : uint8_t(((v >> 12) & 0xf) * 17);
                }
                break;
            case D3DFMT_A8R3G3B2: case D3DFMT_R3G3B2:
                for (uint32_t x = 0; x < w; ++x) {
                    uint8_t v = fi.d3d == D3DFMT_R3G3B2 ? s[x] : s[2 * x];
                    d[4 * x + 0] = uint8_t((v & 3) * 85);
                    d[4 * x + 1] = uint8_t(((v >> 2) & 7) * 255 / 7);
                    d[4 * x + 2] = uint8_t(((v >> 5) & 7) * 255 / 7);
                    d[4 * x + 3] = fi.d3d == D3DFMT_R3G3B2 ? 255 : s[2 * x + 1];
                }
                break;
            case D3DFMT_A4L4:
                for (uint32_t x = 0; x < w; ++x) { d[2 * x] = uint8_t((s[x] & 0xf) * 17); d[2 * x + 1] = uint8_t((s[x] >> 4) * 17); }
                break;
            default:
                memcpy(d, s, std::min(sp, dp));
                break;
        }
    }
}

}  // namespace d3d9mtl

extern "C" uint32_t D3D9Metal_LockedBytes(D3DFORMAT fmt, uint32_t w, uint32_t h, uint32_t pitch) {
    const d3d9mtl::FormatInfo* fi = d3d9mtl::GetFormat(fmt);
    if (!fi) return pitch * h;
    const uint32_t rows = d3d9mtl::RowCount(*fi, h), row = d3d9mtl::RowPitch(*fi, w);
    return rows ? pitch * (rows - 1) + (row < pitch ? row : pitch) : 0;
}
