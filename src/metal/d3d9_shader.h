// D3D9 shader bytecode (vs/ps 1.x - 3.0) -> Metal Shading Language.
//
// Portable C++ (no Metal headers): parsed once per CreateVertexShader/CreatePixelShader, then turned into MSL per
// variant. A variant carries what D3D9 decides at draw time and MSL has to know at compile time: which samplers hold
// depth textures (hardware shadow compare), the alpha test, how the vertex shader's outputs line up with the pixel
// shader's inputs, the vertex attribute types, clip planes.
//
// Binding model (shared with d3d9_device.cpp):
//   vertex:   buffers 0-15 = D3D streams, 16 = float constants, 17 = VsMisc, 18 = zero buffer for missing elements
//             textures 0-3 = D3DVERTEXTEXTURESAMPLER0-3
//   fragment: buffer 0 = float constants, 1 = PsMisc; textures/samplers 0-15
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace d3d9mtl {

enum : uint32_t {
    kVsConstBuffer = 16,
    kVsMiscBuffer = 17,
    kVsZeroBuffer = 18,
    kPsConstBuffer = 0,
    kPsMiscBuffer = 1,
};

// Must match the MSL structs written by the translator (d3d9_shader.cpp: kPrelude).
struct alignas(16) VsMisc {
    int32_t i[16][4];
    uint32_t b;
    uint32_t pad0[3];
    float clip[8][4];       // user clip planes (clip space)
    float point[4];         // size, min, max, -
};
struct alignas(16) PsMisc {
    int32_t i[16][4];
    uint32_t b;
    float alpha_ref;        // 0..1
    float pad0[2];
    float lod_bias[16];     // D3DSAMP_MIPMAPLODBIAS per sampler (Metal samplers have no bias)
    float fog_color[4];
    float fog[4];           // start, end, density, -
    float bumpenv[8][4];    // D3DTSS_BUMPENVMAT00..11 per stage (ps 1.x texbem)
};

enum class TexType : uint8_t { k2D = 0, kCube = 1, k3D = 2 };

// A vertex shader input/output or pixel shader input, by D3DDECLUSAGE and index.
struct Semantic {
    uint8_t usage = 0;
    uint8_t index = 0;
    bool operator==(const Semantic& o) const { return usage == o.usage && index == o.index; }
    bool operator<(const Semantic& o) const { return usage != o.usage ? usage < o.usage : index < o.index; }
};

struct IoReg {
    uint32_t reg = 0;       // register number (v# for inputs, o# for vs_3_0 outputs)
    Semantic sem;
    uint8_t mask = 0xf;
    bool centroid = false;
};

struct ShaderInfo {
    bool valid = false;
    bool pixel = false;
    int major = 0, minor = 0;
    std::vector<uint32_t> tokens;
    std::vector<IoReg> inputs;       // vs: v# by dcl; ps: v#/t# (ps < 3: implicit COLOR/TEXCOORD semantics)
    std::vector<IoReg> outputs;      // vs_3_0 o# by dcl; vs < 3: the fixed registers it writes
    uint16_t sampler_mask = 0;       // samplers the shader samples from
    TexType sampler_type[16] = {};   // from dcl (ps/vs >= 2); ps 1.x: per draw (ShaderKey)
    int max_const_f = -1;            // highest c# read (or 255/223 with relative addressing)
    bool rel_const = false;
    struct DefF { uint32_t reg; float v[4]; };
    struct DefI { uint32_t reg; int32_t v[4]; };
    struct DefB { uint32_t reg; bool v; };
    std::vector<DefF> def_f;         // patched into the constant upload (constants as the shader sees them)
    std::vector<DefI> def_i;
    std::vector<DefB> def_b;
    bool writes_depth = false;
    uint8_t color_outputs = 0;       // ps: mask of oC# written
    bool writes_fog = false, writes_psize = false;
    std::string error;               // non-empty: parsing failed
};

ShaderInfo ParseShader(const uint32_t* tokens, size_t max_dwords);
// Length in DWORDs including the end token (CreateVertexShader gets no size), 0 if malformed.
size_t ShaderLength(const uint32_t* tokens, size_t max_dwords);

// Vertex attribute declared type for a VS input register.
enum class AttrKind : uint8_t { kFloat = 0, kUByte4, kShort2, kShort4 };

struct VsKey {
    std::vector<Semantic> ps_inputs;  // what the pixel shader reads: written as 0 (COLOR: 1) if the VS lacks them
    AttrKind attr[16] = {};           // by input register
    uint8_t clip_mask = 0;            // D3DRS_CLIPPLANEENABLE
    bool point_size = false;          // drawing points: write [[point_size]]
};

enum : uint8_t { kFogNone = 0, kFogVertex = 1, kFogLinear = 2, kFogExp = 3, kFogExp2 = 4 };

struct PsKey {
    uint16_t depth_compare = 0;  // samplers with a D16/D24 depth texture: hardware shadow compare
    uint16_t depth_fetch = 0;    // samplers with INTZ/DF24/DF16: depth read as a value
    uint16_t fetch4 = 0;         // ATI Fetch4 (MIPMAPLODBIAS 'GET4', point mag filter, one-channel format): gather 2x2
    TexType tex_type[16] = {};   // bound texture types (used by ps 1.x, which has no sampler dcl)
    uint8_t alpha_func = 8;      // D3DCMP_*, 8 (ALWAYS) = off
    uint8_t fog = kFogNone;      // ps < 3 only
    bool vs_writes_fog = false;
    uint8_t rt_mask = 0xf;       // bound color attachments: outputs for others are left out
    uint64_t Hash() const;
};

struct Translation {
    std::string msl;
    std::string error;
    std::vector<Semantic> ps_inputs;  // pixel shader: interpolants it declares (for VsKey::ps_inputs)
};

Translation TranslateVertexShader(const ShaderInfo& s, const VsKey& key);
Translation TranslatePixelShader(const ShaderInfo& s, const PsKey& key);
// The interpolants a pixel shader reads, without generating code (VsKey::ps_inputs).
std::vector<Semantic> PixelShaderInputs(const ShaderInfo& s);

// Settings (d3d9_metal.ini / mafia2re.ini through the host): legacy D3D9 multiply (0 * inf = 0).
extern bool g_float_emulation;

// Name of the MSL entry point in every translated shader.
constexpr const char* kEntryName = "d3d9_main";

}  // namespace d3d9mtl
