// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebGL on Direct3D 11 (WEBKIT_WITH_WEBGL). The renderers have one device of their own: a page that makes the GPU fail
// does not take the device of the page's drawing with it. In a content process it is the software rasterizer (WARP), as
// for the rest of the page: no driver of the GPU is in the process.
//
// The first row of each texture is the bottom row of OpenGL: the vertex shader turns y around, so all that OpenGL counts
// from the bottom (viewport, scissor, gl_FragCoord, readPixels) is the number of the row here.

#include "platform/windows/win.hpp"

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>

#include "webgl/renderer.hpp"

namespace webkit::platform::win {

namespace {

using namespace webkit::webgl;

using CompileFunction = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

CompileFunction compileFunction()
{
    // (The compiler of the system, loaded when the first page needs it.)
    static const auto f = [] {
        const HMODULE library = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return library ? reinterpret_cast<CompileFunction>(reinterpret_cast<void*>(GetProcAddress(library, "D3DCompile"))) : nullptr;
    }();
    return f;
}

/// Compiled shaders by their text: a page that loads again does not wait for the compiler again.
ComPtr<ID3DBlob> compile(const std::string& text, const char* target, bool ieee, std::string& log)
{
    static std::map<std::string, ComPtr<ID3DBlob>> cache;
    const std::string key = target + text;
    if (const auto it = cache.find(key); it != cache.end())
        return it->second;
    const CompileFunction f = compileFunction();
    if (!f) {
        log = "the shader compiler of the system is not there\n";
        return nullptr;
    }
    const D3D_SHADER_MACRO noGradients[] = {{"_NO_GRADIENTS", "1"}, {nullptr, nullptr}};
    const UINT strict = ieee ? D3DCOMPILE_IEEE_STRICTNESS : 0;
    // (A derivative in a loop whose end the shader computes is an error of HLSL: such a shader reads the first level.
    // A few shaders compile only without the unrolling of loops, or without optimization.)
    const struct
    {
        const D3D_SHADER_MACRO* macros;
        UINT flags;
    } tries[] = {{nullptr, 0}, {nullptr, D3DCOMPILE_AVOID_FLOW_CONTROL}, {noGradients, 0}, {noGradients, D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_PREFER_FLOW_CONTROL}};
    ComPtr<ID3DBlob> code;
    // (On a thread with a large stack: the compiler calls itself for each part of an expression.)
    const auto run = [](std::function<void()> call) {
        const HANDLE thread = CreateThread(nullptr, 64 << 20, [](void* w) -> DWORD { (*static_cast<const std::function<void()>*>(w))(); return 0; }, &call, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (thread) {
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
        }
    };
    for (const auto& t : tries) {
        ComPtr<ID3DBlob> errors;
        code.Reset();
        HRESULT result = E_FAIL;
        const auto work = [&] {
            result = f(text.data(), text.size(), nullptr, t.macros, nullptr, "main", target, t.flags | strict | D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY, 0,
                       code.GetAddressOf(), errors.GetAddressOf());
        };
        run(work);
        if (SUCCEEDED(result))
            break;
        code.Reset();
        if (log.empty())
            log = errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize() ? errors->GetBufferSize() - 1 : 0) : "the shader does not compile\n";
    }
    if (code) {
        log.clear();
        if (cache.size() >= 512)
            cache.clear();
        cache[key] = code;
    }
    return code;
}

struct NativeTexture
{
    ComPtr<ID3D11Resource> resource;
    int store = 0;
    int width = 0, height = 0, depth = 1, layers = 1, levels = 1, samples = 1;
    bool volume = false, target = false, mips = false;
    std::map<std::uint64_t, ComPtr<ID3D11ShaderResourceView>> images;
    std::map<std::uint64_t, ComPtr<ID3D11RenderTargetView>> targets;
    std::map<std::uint64_t, ComPtr<ID3D11DepthStencilView>> depths;
    /// Pixels of levels that do not go with the size of the others now (a page can give the levels in any order).
    std::map<std::pair<int, int>, std::pair<Level, std::vector<std::uint8_t>>> kept;  ///< by face and level
};

struct NativeBuffer
{
    ComPtr<ID3D11Buffer> buffer;
    std::size_t size = 0;
    std::uint64_t version = 0;
    /// Attributes and indices in a form that Direct3D reads, by what they are made from.
    struct Converted
    {
        ComPtr<ID3D11Buffer> buffer;
        std::uint64_t version = 0;
        UINT count = 0;
    };
    std::map<std::string, Converted> converted;
    std::uint64_t lastsVersion = 0;
    bool lasts = false;          ///< it has the index 0xFFFF, for that version
    /// Parts as constant buffers, by offset and size.
    std::map<std::pair<std::size_t, std::size_t>, Converted> blocks;
};

struct NativeProgram
{
    ComPtr<ID3DBlob> vertexCode;
    ComPtr<ID3D11VertexShader> vertex;
    ComPtr<ID3D11GeometryShader> points;
    ComPtr<ID3D11PixelShader> pixel;
    ComPtr<ID3D11Buffer> values[2];
    std::map<std::string, ComPtr<ID3D11InputLayout>> layouts;
    bool pointsTried = false;
    ComPtr<ID3D11VertexShader> feedbackVertex;
    ComPtr<ID3D11GeometryShader> feedback;  ///< it only passes the vertices to the buffer
    UINT feedbackStride = 0;
};

struct NativeQuery
{
    ComPtr<ID3D11Query> query;
};

bool isDepth(int store) { return store == 44 || store == 39 || store == 19; }
DXGI_FORMAT imageFormat(int store) { return DXGI_FORMAT(store == 44 ? 46 : store == 39 ? 41 : store == 19 ? 21 : store); }
DXGI_FORMAT depthFormat(int store) { return DXGI_FORMAT(store == 44 ? 45 : store == 39 ? 40 : 20); }

int levelsOf(int w, int h, int d)
{
    int n = 1;
    for (int m = std::max({w, h, d}); m > 1; m >>= 1)
        ++n;
    return n;
}

const char kQuad[] =
    "cbuffer C : register(b0) { float4 value; float4 scale; float4 bounds; float4 layer; };\n"
    "struct V { float4 p : SV_Position; };\n"
    "V vertexMain(uint i : SV_VertexID) { V v; v.p = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, layer.y, 1.0); return v; }\n"
    "#ifdef CLEAR\n"
    "struct O { TYPE c[8] : SV_Target; };\n"
    "O main(V v) { O o; for (int i = 0; i < 8; ++i) o.c[i] = CAST(value); return o; }\n"
    "#endif\n"
    "#ifdef BLIT\n"
    "SamplerState s : register(s0);\n"
    "#ifdef MS\n"
    "Texture2DMSArray<TYPE> t : register(t0);\n"
    "#else\n"
    "Texture2DArray<TYPE> t : register(t0);\n"
    "#endif\n"
    "#ifdef DEPTH\n"
    "float main(V v) : SV_Depth {\n"
    "#else\n"
    "struct O { TYPE c[8] : SV_Target; };\nO main(V v) {\n"
    "#endif\n"
    " float2 at = v.p.xy * scale.xy + scale.zw;\n"
    " if (any(at < bounds.xy) || any(at >= bounds.zw)) discard;\n"
    "#ifdef LINEAR\n"
    " float w, h, n; t.GetDimensions(w, h, n);\n"
    " TYPE c = t.SampleLevel(s, float3(at / float2(w, h), 0), 0);\n"
    "#else\n"
    " TYPE c = t.Load(int4(int2(floor(at)), 0, 0));\n"
    "#endif\n"
    "#ifdef DEPTH\n"
    " return c.x;\n}\n"
    "#else\n"
    " O o; for (int i = 0; i < 8; ++i) o.c[i] = c; return o;\n}\n"
    "#endif\n"
    "#endif\n";

struct QuadValues
{
    float value[4] = {0, 0, 0, 0}, scale[4] = {1, 1, 0, 0}, bounds[4] = {0, 0, 0, 0}, layer[4] = {0, 0, 0, 0};
};

/// The device, and what the renderers share.
struct Device
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    bool hardware = false;
    std::map<std::string, ComPtr<ID3D11BlendState>> blends;
    std::map<std::string, ComPtr<ID3D11DepthStencilState>> depths;
    std::map<std::string, ComPtr<ID3D11RasterizerState>> rasters;
    std::map<std::string, ComPtr<ID3D11SamplerState>> samplers;
    std::map<std::string, ComPtr<ID3D11PixelShader>> quads;
    ComPtr<ID3D11VertexShader> quadVertex;
    ComPtr<ID3D11Buffer> quadValues, driver, constants, indices;
    ComPtr<ID3D11Buffer> feedback, feedbackBack;  ///< of the transform feedback
    std::size_t feedbackSize = 0;
    std::size_t indicesSize = 0;
    ComPtr<ID3D11ShaderResourceView> black[4];

    bool make()
    {
        static const D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        const auto create = [&](D3D_DRIVER_TYPE type) {
            return SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS, kLevels, 2,
                                               D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, context.GetAddressOf()));
        };
        hardware = graphics().hardware && create(D3D_DRIVER_TYPE_HARDWARE);
        if (!hardware && !create(D3D_DRIVER_TYPE_WARP))
            return false;
        const auto buffer = [&](std::size_t size, UINT bind, ComPtr<ID3D11Buffer>& out) {
            D3D11_BUFFER_DESC d{UINT(size), D3D11_USAGE_DYNAMIC, bind, D3D11_CPU_ACCESS_WRITE, 0, 0};
            return SUCCEEDED(device->CreateBuffer(&d, nullptr, out.GetAddressOf()));
        };
        return buffer(sizeof(QuadValues), D3D11_BIND_CONSTANT_BUFFER, quadValues) && buffer(48, D3D11_BIND_CONSTANT_BUFFER, driver) &&
               buffer(16 * kMaxAttributes, D3D11_BIND_VERTEX_BUFFER, constants);
    }
    bool lost() const { return !device || FAILED(device->GetDeviceRemovedReason()); }
    void write(ID3D11Buffer* b, const void* data, std::size_t size)
    {
        D3D11_MAPPED_SUBRESOURCE m;
        if (b && SUCCEEDED(context->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            std::memcpy(m.pData, data, size);
            context->Unmap(b, 0);
        }
    }
    template <class Desc, class State, class Make>
    State* cached(std::map<std::string, ComPtr<State>>& map, const Desc& desc, Make&& make)
    {
        const std::string key(reinterpret_cast<const char*>(&desc), sizeof desc);
        auto it = map.find(key);
        if (it == map.end()) {
            if (map.size() > 2000)
                map.clear();
            it = map.emplace(key, nullptr).first;
            make(&desc, it->second.GetAddressOf());
        }
        return it->second.Get();
    }
    ID3D11PixelShader* quad(const std::string& defines)
    {
        ComPtr<ID3D11PixelShader>& p = quads[defines];
        std::string log;
        if (!p)
            if (const ComPtr<ID3DBlob> code = compile(defines + kQuad, "ps_5_0", false, log))
                device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, p.GetAddressOf());
        if (!quadVertex) {
            std::string text = kQuad;
            text.replace(text.find("vertexMain"), 10, "main");
            if (const ComPtr<ID3DBlob> code = compile(text, "vs_5_0", false, log))
                device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, quadVertex.GetAddressOf());
        }
        return p.Get();
    }
};

/// The device of now: a lost one stays with its renderers, and the next renderer gets a new one.
std::shared_ptr<Device> device()
{
    static std::weak_ptr<Device> shared;
    std::shared_ptr<Device> d = shared.lock();
    if (!d || d->lost()) {
        d = std::make_shared<Device>();
        if (!d->make())
            return nullptr;
        shared = d;
    }
    return d;
}

D3D11_COMPARISON_FUNC comparison(unsigned f) { return D3D11_COMPARISON_FUNC(f >= 0x0200 && f <= 0x0207 ? f - 0x0200 + 1 : 8); }
D3D11_STENCIL_OP stencilOp(unsigned op)
{
    switch (op) {
    case 0: return D3D11_STENCIL_OP_ZERO;
    case 0x1E01: return D3D11_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D11_STENCIL_OP_INCR_SAT;
    case 0x1E03: return D3D11_STENCIL_OP_DECR_SAT;
    case 0x8507: return D3D11_STENCIL_OP_INCR;
    case 0x8508: return D3D11_STENCIL_OP_DECR;
    case 0x150A: return D3D11_STENCIL_OP_INVERT;
    default: return D3D11_STENCIL_OP_KEEP;
    }
}
D3D11_BLEND blendFactor(unsigned f, bool alpha)
{
    switch (f) {
    case 0: return D3D11_BLEND_ZERO;
    case 1: return D3D11_BLEND_ONE;
    case 0x0300: return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D11_BLEND_SRC_ALPHA;
    case 0x0303: return D3D11_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D11_BLEND_DEST_ALPHA;
    case 0x0305: return D3D11_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
    case 0x0308: return alpha ? D3D11_BLEND_ONE : D3D11_BLEND_SRC_ALPHA_SAT;
    case 0x8001: case 0x8003: return D3D11_BLEND_BLEND_FACTOR;
    default: return D3D11_BLEND_INV_BLEND_FACTOR;
    }
}
D3D11_BLEND_OP blendOp(unsigned e)
{
    return e == 0x800A ? D3D11_BLEND_OP_SUBTRACT : e == 0x800B ? D3D11_BLEND_OP_REV_SUBTRACT : e == 0x8007 ? D3D11_BLEND_OP_MIN : e == 0x8008 ? D3D11_BLEND_OP_MAX : D3D11_BLEND_OP_ADD;
}

int typeBytes(unsigned type) { return type == 0x1400 || type == 0x1401 ? 1 : type == 0x1402 || type == 0x1403 || type == 0x140B ? 2 : 4; }

/// The format of an attribute that Direct3D reads as it is; 0: convert it.
int attributeFormat(const VertexAttribute& a)
{
    static const int kFloat[] = {41, 16, 6, 2}, kHalf[] = {54, 34, 0, 10}, kByteN[] = {63, 51, 0, 31}, kUByteN[] = {61, 49, 0, 28},
                     kShortN[] = {58, 37, 0, 13}, kUShortN[] = {56, 35, 0, 11}, kByte[] = {64, 52, 0, 32}, kUByte[] = {62, 50, 0, 30},
                     kShort[] = {59, 38, 0, 14}, kUShort[] = {57, 36, 0, 12}, kInt[] = {43, 18, 8, 4}, kUInt[] = {42, 17, 7, 3};
    const int n = a.size - 1;
    switch (a.type) {
    case 0x1406: return kFloat[n];
    case 0x140B: return kHalf[n];
    case 0x1400: return a.integer ? kByte[n] : a.normalized ? kByteN[n] : 0;
    case 0x1401: return a.integer ? kUByte[n] : a.normalized ? kUByteN[n] : 0;
    case 0x1402: return a.integer ? kShort[n] : a.normalized ? kShortN[n] : 0;
    case 0x1403: return a.integer ? kUShort[n] : a.normalized ? kUShortN[n] : 0;
    case 0x1404: return a.integer ? kInt[n] : 0;
    case 0x1405: return a.integer ? kUInt[n] : 0;
    case 0x8368: return a.normalized ? 24 : 0;
    default: return 0;
    }
}

/// All elements of an attribute as four numbers each.
std::vector<float> convertAttribute(const VertexAttribute& a, std::size_t stride, std::size_t elementBytes)
{
    const std::vector<std::uint8_t>& data = a.buffer->data;
    const std::size_t count = data.size() < a.offset + elementBytes ? 0 : (data.size() - a.offset - elementBytes) / stride + 1;
    std::vector<float> out(count * 4);
    const int bytes = typeBytes(a.type);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint8_t* p = data.data() + a.offset + i * stride;
        float* v = &out[i * 4];
        v[3] = 1;
        if (a.integer) {
            std::int32_t w[4] = {0, 0, 0, 1};
            for (int k = 0; k < a.size; ++k) {
                const std::uint8_t* q = p + k * bytes;
                std::int16_t s;
                std::memcpy(&s, q, bytes == 1 ? 1 : 2);
                if (bytes == 4)
                    std::memcpy(&w[k], q, 4);
                else
                    w[k] = a.type == 0x1400 ? std::int8_t(*q) : a.type == 0x1401 ? *q : a.type == 0x1402 ? s : std::int32_t(std::uint16_t(s));
            }
            std::memcpy(v, w, 16);
            continue;
        }
        if (a.type == 0x8368 || a.type == 0x8D9F) {
            std::uint32_t bits;
            std::memcpy(&bits, p, 4);
            const bool sign = a.type == 0x8D9F;
            for (int k = 0; k < 4; ++k) {
                const int width = k == 3 ? 2 : 10;
                const std::uint32_t part = (bits >> (10 * k)) & ((1u << width) - 1);
                const float value = sign ? float(std::int32_t(part << (32 - width)) >> (32 - width)) : float(part);
                const float top = float((1 << (sign ? width - 1 : width)) - 1);
                v[k] = a.normalized ? std::max(value / top, -1.f) : value;
            }
            continue;
        }
        for (int k = 0; k < a.size; ++k) {
            const std::uint8_t* q = p + k * bytes;
            switch (a.type) {
            case 0x1400: v[k] = a.normalized ? std::max(float(std::int8_t(*q)) / 127.f, -1.f) : float(std::int8_t(*q)); break;
            case 0x1401: v[k] = a.normalized ? *q / 255.f : float(*q); break;
            case 0x1402: { std::int16_t s; std::memcpy(&s, q, 2); v[k] = a.normalized ? std::max(s / 32767.f, -1.f) : float(s); break; }
            case 0x1403: { std::uint16_t s; std::memcpy(&s, q, 2); v[k] = a.normalized ? s / 65535.f : float(s); break; }
            case 0x1404: { std::int32_t s; std::memcpy(&s, q, 4); v[k] = a.normalized ? float(s / 2147483647.0) : float(s); break; }
            case 0x1405: { std::uint32_t s; std::memcpy(&s, q, 4); v[k] = a.normalized ? float(s / 4294967295.0) : float(s); break; }
            case 0x140B: {
                Format f;
                f.store = 2;
                f.bytes = 16;
                std::uint8_t row[16];
                unpackRow(q, 0x1903, 0x140B, f, 1, false, row);
                std::memcpy(&v[k], row, 4);
                break;
            }
            default: std::memcpy(&v[k], q, 4); break;
            }
        }
    }
    return out;
}

class D3DRenderer final : public Renderer
{
public:
    explicit D3DRenderer(std::shared_ptr<Device> d) : d_(std::move(d)), context_(d_->context.Get()) {}

    bool lost() override { return d_->lost(); }
    bool hardware() override { return d_->hardware; }
    int samples() override { return canvas_ ? canvas_->samples > 1 ? canvas_->samples : 0 : 0; }
    int maxSamples() override { return 4; }

    bool resize(int width, int height, bool alpha, bool antialias) override
    {
        width_ = width, height_ = height;
        alpha_ = alpha;
        // (More samples cost the software rasterizer too much.)
        const int samples = antialias && d_->hardware ? 4 : 1;
        canvas_ = create(28, width, height, 1, 1, 1, samples, false, false);
        depth_ = create(44, width, height, 1, 1, 1, samples, false, false);
        resolved_ = samples > 1 ? create(28, width, height, 1, 1, 1, 1, false, false) : canvas_;
        if (!canvas_ || !depth_ || !resolved_)
            return false;
        const float zero[4] = {0, 0, 0, alpha ? 0.f : 1.f};
        context_->ClearRenderTargetView(targetView(*canvas_, 0, 0), zero);
        context_->ClearDepthStencilView(depthView(*depth_, 0, 0), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
        return true;
    }

    // --- textures ---
    void upload(Texture& t, int face, int level, int x, int y, int z, int w, int h, int d, const std::uint8_t* texels) override
    {
        const std::shared_ptr<NativeTexture> n = ensure(t);
        const Level* l = t.level(face, level);
        if (!n || !l || w <= 0 || h <= 0 || d <= 0)
            return;
        if (level >= n->levels || !fits(*n, *l, level)) {
            const std::size_t size = std::size_t(l->format->block ? (w + 3) / 4 * ((h + 3) / 4) : w * h) * std::size_t(l->format->bytes);
            if (d == 1 && l->format->kind != 'd' && w == l->width && h == l->height)
                n->kept[{face, level}] = {*l, texels ? std::vector<std::uint8_t>(texels, texels + size) : std::vector<std::uint8_t>(size)};
            return;
        }
        n->kept.erase({face, level});
        const int bytes = l->format->bytes;
        const bool block = l->format->block;
        if (isDepth(n->store)) {
            uploadDepth(*n, t.target == 0x8C1A ? z : face, level, x, y, w, h, texels, bytes);
            return;
        }
        const std::size_t pitch = std::size_t(block ? (w + 3) / 4 : w) * std::size_t(bytes), rows = std::size_t(block ? (h + 3) / 4 : h);
        std::vector<std::uint8_t> zero;
        if (!texels) {
            // (New textures are zero already: only a level that has pixels needs this. RGB has an alpha of 1.)
            zero.assign(pitch * rows, 0);
            if (l->format->noAlpha)
                fillAlpha(zero, *l->format);
        }
        const int slices = n->volume ? d : 1;
        for (int i = 0; i < (n->volume ? 1 : d); ++i) {
            const int layer = t.target == 0x8513 ? face : n->volume ? 0 : z + i;
            const UINT sub = D3D11CalcSubresource(UINT(level), UINT(layer), UINT(n->levels));
            const int fullW = std::max(1, n->width >> level), fullH = std::max(1, n->height >> level);
            D3D11_BOX box{UINT(x), UINT(y), UINT(n->volume ? z : 0), UINT(x + w), UINT(y + h), UINT(n->volume ? z + d : 1)};
            if (block) {
                box.right = UINT(std::min(alignedBlock(x + w), alignedBlock(fullW)));
                box.bottom = UINT(std::min(alignedBlock(y + h), alignedBlock(fullH)));
            }
            const bool whole = x == 0 && y == 0 && w == fullW && h == fullH && (!n->volume || (z == 0 && d == std::max(1, n->depth >> level)));
            if (texels) {
                context_->UpdateSubresource(n->resource.Get(), sub, whole ? nullptr : &box, texels + std::size_t(i) * pitch * rows, UINT(pitch), UINT(pitch * rows));
            } else {
                for (int s = 0; s < slices; ++s) {
                    box.front = UINT(n->volume ? z + s : 0), box.back = box.front + 1;
                    context_->UpdateSubresource(n->resource.Get(), sub, &box, zero.data(), UINT(pitch), UINT(pitch * rows));
                }
            }
        }
    }

    void generateMipmap(Texture& t) override
    {
        const std::shared_ptr<NativeTexture> n = ensure(t);
        if (!n || !n->mips)
            return;
        unbind();
        // (The view begins at the base level.)
        const int base = std::min(t.baseLevel, n->levels - 1), count = std::min(n->levels - base, std::max(1, t.maxLevel - base + 1));
        if (ID3D11ShaderResourceView* v = imageView(*n, t.target, base, count))
            context_->GenerateMips(v);
    }

    std::vector<std::uint8_t> read(const Attachment* from, int x, int y, int w, int h, const Format*& format) override
    {
        std::shared_ptr<NativeTexture> n;
        int level = 0, layer = 0;
        if (!source(from, n, level, layer, format) || w <= 0 || h <= 0)
            return {};
        return texelsOf(n, level, layer, x, y, w, h, format->bytes);
    }
    std::vector<std::uint8_t> texelsOf(const std::shared_ptr<NativeTexture>& n, int level, int layer, int x, int y, int w, int h, int bytes)
    {
        std::vector<std::uint8_t> out;
        const DXGI_FORMAT f = DXGI_FORMAT(n->store);
        ComPtr<ID3D11Texture2D> copy;
        D3D11_TEXTURE2D_DESC d{UINT(w), UINT(h), 1, 1, f, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        if (FAILED(d_->device->CreateTexture2D(&d, nullptr, copy.GetAddressOf())))
            return out;
        const D3D11_BOX box{UINT(x), UINT(y), UINT(n->volume ? layer : 0), UINT(x + w), UINT(y + h), UINT(n->volume ? layer + 1 : 1)};
        context_->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, n->resource.Get(), D3D11CalcSubresource(UINT(level), UINT(n->volume ? 0 : layer), UINT(n->levels)), &box);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(context_->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return out;
        out.resize(std::size_t(w) * std::size_t(h) * std::size_t(bytes));
        for (int row = 0; row < h; ++row)
            std::memcpy(&out[std::size_t(row) * std::size_t(w) * std::size_t(bytes)], static_cast<const std::uint8_t*>(m.pData) + std::size_t(row) * m.RowPitch, std::size_t(w) * std::size_t(bytes));
        context_->Unmap(copy.Get(), 0);
        return out;
    }

    bool copy(const Attachment* from, int x, int y, Texture& to, int face, int level, int toX, int toY, int toZ, int w, int h) override
    {
        std::shared_ptr<NativeTexture> n;
        const Format* format = nullptr;
        int fromLevel = 0, layer = 0;
        if (!source(from, n, fromLevel, layer, format))
            return false;
        const std::shared_ptr<NativeTexture> t = ensure(to);
        const Level* l = to.level(face, level);
        // (A format without alpha takes only pixels whose alpha is 1.)
        if (!t || !l || t->store != n->store || isDepth(t->store) || level >= t->levels || !fits(*t, *l, level) || t->resource == n->resource ||
            (l->format->noAlpha && !format->noAlpha && !(!from && !alpha_)) || l->format->format == 0x1909 || l->format->format == 0x190A || l->format->format == 0x1906)
            return false;
        const D3D11_BOX box{UINT(x), UINT(y), UINT(n->volume ? layer : 0), UINT(x + w), UINT(y + h), UINT(n->volume ? layer + 1 : 1)};
        context_->CopySubresourceRegion(t->resource.Get(), D3D11CalcSubresource(UINT(level), UINT(t->volume ? 0 : to.target == 0x8513 ? face : toZ), UINT(t->levels)), UINT(toX), UINT(toY),
                                        UINT(t->volume ? toZ : 0), n->resource.Get(), D3D11CalcSubresource(UINT(fromLevel), UINT(n->volume ? 0 : layer), UINT(n->levels)), &box);
        return true;
    }

    // --- clear ---
    void clear(const ClearCall& c) override
    {
        Targets t = targetsOf(c.framebuffer);
        const State& s = *c.state;
        const bool cut = s.scissorTest && (s.scissor[0] > 0 || s.scissor[1] > 0 || s.scissor[0] + s.scissor[2] < t.width || s.scissor[1] + s.scissor[3] < t.height);
        const bool colors = c.color && (s.colorMask[0] || s.colorMask[1] || s.colorMask[2] || s.colorMask[3]);
        const bool allColors = s.colorMask[0] && s.colorMask[1] && s.colorMask[2] && s.colorMask[3];
        const bool stencil = c.stencil && t.stencil, depth = c.depth && t.depthView && t.depth && s.depthMask;
        const bool wholeStencil = (s.stencil[0].writeMask & 255) == 255;
        const bool slowColor = colors && (cut || !allColors), slowDepth = depth && cut, slowStencil = stencil && (cut || !wholeStencil);
        if (colors && !slowColor)
            for (int i = 0; i < 8; ++i)
                if (t.colors[i] && (c.only < 0 || c.only == i)) {
                    float v[4];
                    for (int k = 0; k < 4; ++k)
                        v[k] = c.kind == 'f' ? c.values[k] : c.kind == 'i' ? float(std::int32_t(c.integers[k])) : float(c.integers[k]);
                    if (t.formats[i]->noAlpha)
                        v[3] = 1;
                    context_->ClearRenderTargetView(t.colors[i], v);
                }
        const UINT flags = (depth && !slowDepth ? D3D11_CLEAR_DEPTH : 0) | (stencil && !slowStencil ? D3D11_CLEAR_STENCIL : 0);
        if (flags)
            context_->ClearDepthStencilView(t.depthView, flags, std::clamp(c.depthValue, 0.f, 1.f), UINT8(c.stencilValue));
        if (!slowColor && !slowDepth && !slowStencil)
            return;
        QuadValues q;
        for (int k = 0; k < 4; ++k)
            if (c.kind == 'f')
                q.value[k] = c.values[k];
            else
                std::memcpy(&q.value[k], &c.integers[k], 4);
        q.layer[1] = std::clamp(c.depthValue, 0.f, 1.f);
        const std::string type = c.kind == 'f' ? "#define TYPE float4\n#define CAST(x) (x)\n" : c.kind == 'i' ? "#define TYPE int4\n#define CAST(x) asint(x)\n" : "#define TYPE uint4\n#define CAST(x) asuint(x)\n";
        D3D11_BLEND_DESC blend{};
        blend.IndependentBlendEnable = TRUE;
        for (int i = 0; i < 8; ++i)
            blend.RenderTarget[i].RenderTargetWriteMask = slowColor && t.colors[i] && (c.only < 0 || c.only == i) ? mask(s, *t.formats[i]) : UINT8(0);
        plainBlend(blend);
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = TRUE;
        ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
        ds.DepthWriteMask = slowDepth ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.StencilEnable = slowStencil;
        ds.StencilWriteMask = UINT8(s.stencil[0].writeMask);
        ds.FrontFace = ds.BackFace = {D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
        quad(t, "#define CLEAR\n" + type, q, blend, ds, UINT(c.stencilValue & 255), s, nullptr);
    }

    // --- programs ---
    bool link(Program& p, std::string& log) override
    {
        auto n = std::make_shared<NativeProgram>();
        n->vertexCode = compile(p.code.vertex, "vs_5_0", p.shaders[0]->code.ieee, log);
        const ComPtr<ID3DBlob> pixel = n->vertexCode ? compile(p.code.pixel, "ps_5_0", p.shaders[1]->code.ieee, log) : nullptr;
        if (!pixel)
            return false;
        if (FAILED(d_->device->CreateVertexShader(n->vertexCode->GetBufferPointer(), n->vertexCode->GetBufferSize(), nullptr, n->vertex.GetAddressOf())) ||
            FAILED(d_->device->CreatePixelShader(pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, n->pixel.GetAddressOf()))) {
            log = "the system does not take the shaders\n";
            return false;
        }
        if (!p.code.feedback.empty()) {
            const ComPtr<ID3DBlob> code = compile(p.code.feedbackVertex, "vs_5_0", p.shaders[0]->code.ieee, log);
            if (!code)
                return false;
            std::vector<D3D11_SO_DECLARATION_ENTRY> entries;
            for (const int numbers : p.code.feedbackParts) {
                entries.push_back({0, "F", UINT(entries.size()), 0, BYTE(numbers), 0});
                n->feedbackStride += UINT(numbers) * 4;
            }
            if (FAILED(d_->device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, n->feedbackVertex.GetAddressOf())) ||
                FAILED(d_->device->CreateGeometryShaderWithStreamOutput(code->GetBufferPointer(), code->GetBufferSize(), entries.data(), UINT(entries.size()), &n->feedbackStride, 1,
                                                                       D3D11_SO_NO_RASTERIZED_STREAM, nullptr, n->feedback.GetAddressOf()))) {
                log = "the system does not take the transform feedback\n";
                return false;
            }
        }
        for (int i = 0; i < 2; ++i)
            if (!p.values[i].empty()) {
                const D3D11_BUFFER_DESC d{UINT(p.values[i].size()), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
                if (FAILED(d_->device->CreateBuffer(&d, nullptr, n->values[i].GetAddressOf()))) {
                    log = "too many uniforms\n";
                    return false;
                }
            }
        p.native = n;
        return true;
    }

    // --- drawing ---
    /// Runs the vertices for the transform feedback alone; the draw for the picture is another one. The numbers come back
    /// to the memory of the process, where all buffers of the page are.
    void feedback(const DrawCall& c, NativeProgram& n)
    {
        const std::size_t size = std::size_t(c.count) * std::size_t(c.instances) * n.feedbackStride;
        if (!size || size > 0x7FFFFFFF)
            return;
        if (d_->feedbackSize < size) {
            d_->feedbackSize = 0;
            const D3D11_BUFFER_DESC out{UINT(size), D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0};
            const D3D11_BUFFER_DESC back{UINT(size), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
            if (FAILED(d_->device->CreateBuffer(&out, nullptr, d_->feedback.ReleaseAndGetAddressOf())) ||
                FAILED(d_->device->CreateBuffer(&back, nullptr, d_->feedbackBack.ReleaseAndGetAddressOf())))
                return;
            d_->feedbackSize = size;
        }
        const UINT start = 0;
        context_->SOSetTargets(1, d_->feedback.GetAddressOf(), &start);
        context_->VSSetShader(n.feedbackVertex.Get(), nullptr, 0);
        context_->GSSetShader(n.feedback.Get(), nullptr, 0);
        context_->PSSetShader(nullptr, nullptr, 0);
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
        context_->OMSetDepthStencilState(d_->cached(d_->depths, ds, [&](auto* d, auto** out) { d_->device->CreateDepthStencilState(d, out); }), 0);
        context_->DrawInstanced(UINT(c.count), UINT(c.instances), UINT(c.first), 0);
        context_->SOSetTargets(0, nullptr, nullptr);
        const D3D11_BOX box{0, 0, 0, UINT(size), 1, 1};
        context_->CopySubresourceRegion(d_->feedbackBack.Get(), 0, 0, 0, 0, d_->feedback.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(context_->Map(d_->feedbackBack.Get(), 0, D3D11_MAP_READ, 0, &m)))
            return;
        const auto* bytes = static_cast<const std::uint8_t*>(m.pData);
        c.feedback->assign(bytes, bytes + size);
        context_->Unmap(d_->feedbackBack.Get(), 0);
    }

    void draw(const DrawCall& c) override
    {
        Program& program = *c.program;
        auto* n = static_cast<NativeProgram*>(program.native.get());
        if (!n)
            return;
        const State& s = *c.state;
        const bool points = c.mode == 0;
        if (points && !n->pointsTried) {
            n->pointsTried = true;
            std::string log;
            if (const ComPtr<ID3DBlob> code = compile(program.code.geometry, "gs_5_0", false, log))
                d_->device->CreateGeometryShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, n->points.GetAddressOf());
        }
        Targets t = targetsOf(c.framebuffer);

        // The vertices.
        if (!vertices(c, *n))
            return;
        UINT count = UINT(c.count), first = UINT(c.first);
        bool indexed = c.indexed;
        if (!indices(c, count, first, indexed))
            return;
        static const D3D11_PRIMITIVE_TOPOLOGY kTopologies[] = {D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, D3D11_PRIMITIVE_TOPOLOGY_LINELIST, D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP,
                                                               D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                                                               D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST};
        context_->IASetPrimitiveTopology(kTopologies[c.mode]);

        // The targets come before the images: a texture that is both is no image then.
        unbind();
        context_->OMSetRenderTargets(8, t.colors, t.depthView);
        const D3D11_VIEWPORT view{float(s.viewport[0]), float(s.viewport[1]), float(std::max(s.viewport[2], 1)), float(std::max(s.viewport[3], 1)), s.depthNear, s.depthFar};
        context_->RSSetViewports(1, &view);
        scissor(s, t);
        const struct
        {
            float view[4], depth[4];
            std::int32_t first[4];
        } driver{{1.f / view.Width, 1.f / view.Height, 0, 0}, {s.depthNear, s.depthFar, 0, 0}, {c.indexed ? 0 : c.first, 0, 0, 0}};
        d_->write(d_->driver.Get(), &driver, sizeof driver);

        for (int stage = 0; stage < 2; ++stage) {
            if (n->values[stage] && program.changed[stage]) {
                d_->write(n->values[stage].Get(), program.values[stage].data(), program.values[stage].size());
                program.changed[stage] = false;
            }
            ID3D11Buffer* buffers[14] = {n->values[stage].Get()};
            ComPtr<ID3D11Buffer> held[14];
            for (int i = 1; i < 13; ++i)
                if (c.blocks[stage][i].buffer) {
                    held[i] = blockBuffer(c.blocks[stage][i]);
                    buffers[i] = held[i].Get();
                }
            buffers[kDriverSlot] = d_->driver.Get();
            ID3D11ShaderResourceView* views[kMaxSamplers] = {};
            ID3D11SamplerState* states[kMaxSamplers] = {};
            const int count = program.code.samplerSlots[stage];
            for (int i = 0; i < count; ++i)
                image(c.images[stage][i], program.shaders[stage] && program.shaders[stage]->code.fetches, views[i], states[i]);
            if (stage == 0) {
                context_->VSSetConstantBuffers(0, 14, buffers);
                if (count) {
                    context_->VSSetShaderResources(0, UINT(count), views);
                    context_->VSSetSamplers(0, UINT(count), states);
                }
            } else {
                context_->PSSetConstantBuffers(0, 14, buffers);
                if (count) {
                    context_->PSSetShaderResources(0, UINT(count), views);
                    context_->PSSetSamplers(0, UINT(count), states);
                }
            }
        }
        if (c.feedback && n->feedback)
            feedback(c, *n);
        if (s.rasterizerDiscard)
            return;
        ID3D11Buffer* driverBuffer = d_->driver.Get();
        context_->GSSetConstantBuffers(kDriverSlot, 1, &driverBuffer);
        context_->VSSetShader(n->vertex.Get(), nullptr, 0);
        context_->GSSetShader(points ? n->points.Get() : nullptr, nullptr, 0);
        context_->PSSetShader(n->pixel.Get(), nullptr, 0);

        // The state.
        D3D11_BLEND_DESC blend{};
        blend.AlphaToCoverageEnable = s.alphaToCoverage;
        blend.IndependentBlendEnable = TRUE;
        plainBlend(blend);
        for (int i = 0; i < 8; ++i) {
            if (!t.colors[i])
                continue;
            D3D11_RENDER_TARGET_BLEND_DESC& b = blend.RenderTarget[i];
            b.RenderTargetWriteMask = program.code.outputType.count(i) ? mask(s, *t.formats[i]) : UINT8(0);
            if (!s.blend || t.formats[i]->kind != 'f')
                continue;
            b.BlendEnable = TRUE;
            b.SrcBlend = blendFactor(s.blendSource[0], false), b.DestBlend = blendFactor(s.blendTarget[0], false), b.BlendOp = blendOp(s.blendEquation[0]);
            b.SrcBlendAlpha = blendFactor(s.blendSource[1], true), b.DestBlendAlpha = blendFactor(s.blendTarget[1], true), b.BlendOpAlpha = blendOp(s.blendEquation[1]);
        }
        const auto constantAlpha = [](unsigned f) { return f == 0x8003 || f == 0x8004; };
        const bool byAlpha = constantAlpha(s.blendSource[0]) || constantAlpha(s.blendTarget[0]);
        float factor[4];
        for (int i = 0; i < 4; ++i)
            factor[i] = byAlpha ? s.blendColor[3] : s.blendColor[i];
        context_->OMSetBlendState(d_->cached(d_->blends, blend, [&](auto* d, auto** out) { d_->device->CreateBlendState(d, out); }), factor, 0xFFFFFFFF);
        D3D11_DEPTH_STENCIL_DESC ds{};
        ds.DepthEnable = s.depthTest && t.depth;
        ds.DepthWriteMask = s.depthMask ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        ds.DepthFunc = comparison(s.depthFunc);
        ds.StencilEnable = s.stencilTest && t.stencil;
        ds.StencilReadMask = UINT8(s.stencil[0].mask);
        ds.StencilWriteMask = UINT8(s.stencil[0].writeMask);
        const auto side = [](const StencilSide& x) { return D3D11_DEPTH_STENCILOP_DESC{stencilOp(x.fail), stencilOp(x.depthFail), stencilOp(x.pass), comparison(x.func)}; };
        ds.FrontFace = side(s.stencil[0]);
        ds.BackFace = side(s.stencil[1]);
        context_->OMSetDepthStencilState(d_->cached(d_->depths, ds, [&](auto* d, auto** out) { d_->device->CreateDepthStencilState(d, out); }), UINT(std::clamp(s.stencil[0].ref, 0, 255)));
        D3D11_RASTERIZER_DESC r{};
        r.FillMode = D3D11_FILL_SOLID;
        const bool triangles = c.mode >= 4;
        r.CullMode = !triangles || !s.cull ? D3D11_CULL_NONE : s.cullFace == 0x0404 ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
        // (The picture is upside down here: what goes around to the left goes to the right.)
        r.FrontCounterClockwise = s.frontFace == 0x0900;
        if (s.polygonOffset && triangles) {
            r.DepthBias = INT(std::clamp(s.offsetUnits, -1e9f, 1e9f));
            r.SlopeScaledDepthBias = s.offsetFactor;
        }
        r.DepthClipEnable = TRUE;
        r.ScissorEnable = TRUE;
        r.MultisampleEnable = t.samples > 1;
        context_->RSSetState(d_->cached(d_->rasters, r, [&](auto* d, auto** out) { d_->device->CreateRasterizerState(d, out); }));
        if (triangles && s.cull && s.cullFace == 0x0408)
            return;
        if (indexed)
            context_->DrawIndexedInstanced(count, UINT(c.instances), first, 0, 0);
        else
            context_->DrawInstanced(count, UINT(c.instances), first, 0);
    }

    void blit(const Blit& b) override
    {
        Targets t = targetsOf(b.to);
        const auto one = [&](const Attachment* from, bool depth) {
            std::shared_ptr<NativeTexture> n;
            int level = 0, layer = 0;
            const Format* format = nullptr;
            if (b.fromCanvas ? depth : false) {
                n = depth_;
                format = formatOf(0x88F0);
            } else if (!source(from, n, level, layer, format, depth)) {
                return;
            }
            if (n->volume)
                return;
            const int sw = b.source[2] - b.source[0], sh = b.source[3] - b.source[1], dw = b.target[2] - b.target[0], dh = b.target[3] - b.target[1];
            if (!sw || !sh || !dw || !dh)
                return;
            if (depth && b.stencil) {
                // (No shader writes a stencil: only a whole copy.)
                if (t.depthNative && t.depthNative->store == n->store && t.depthNative->samples == n->samples && t.depthNative->width == n->width && t.depthNative->height == n->height &&
                    t.depthNative != n && t.depthNative->levels == 1 && n->levels == 1)
                    context_->CopyResource(t.depthNative->resource.Get(), n->resource.Get());
                return;
            }
            QuadValues q;
            q.scale[0] = float(sw) / float(dw), q.scale[1] = float(sh) / float(dh);
            q.scale[2] = float(b.source[0]) - float(b.target[0]) * q.scale[0], q.scale[3] = float(b.source[1]) - float(b.target[1]) * q.scale[1];
            q.bounds[2] = float(std::max(1, n->width >> level)), q.bounds[3] = float(std::max(1, n->height >> level));
            const bool multi = n->samples > 1, linear = b.linear && !multi && !depth && format->kind == 'f';
            std::string defines = "#define BLIT\n#define TYPE " + std::string(depth || format->kind == 'f' ? "float4" : format->kind == 'i' ? "int4" : "uint4") + "\n";
            defines += multi ? "#define MS\n" : "";
            defines += linear ? "#define LINEAR\n" : "";
            defines += depth ? "#define DEPTH\n" : "";
            D3D11_BLEND_DESC blend{};
            blend.IndependentBlendEnable = TRUE;
            plainBlend(blend);
            for (int i = 0; i < 8; ++i)
                if (!depth && t.colors[i])
                    blend.RenderTarget[i].RenderTargetWriteMask = t.formats[i]->noAlpha ? 7 : 15;
            D3D11_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = depth;
            ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
            ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            State state = *b.state;
            D3D11_RECT area{std::min(b.target[0], b.target[2]), std::min(b.target[1], b.target[3]), std::max(b.target[0], b.target[2]), std::max(b.target[1], b.target[3])};
            if (state.scissorTest) {
                area.left = std::max<LONG>(area.left, state.scissor[0]), area.top = std::max<LONG>(area.top, state.scissor[1]);
                area.right = std::min<LONG>(area.right, state.scissor[0] + state.scissor[2]), area.bottom = std::min<LONG>(area.bottom, state.scissor[1] + state.scissor[3]);
            }
            state.scissorTest = true;
            state.scissor[0] = area.left, state.scissor[1] = area.top;
            state.scissor[2] = std::max<LONG>(0, area.right - area.left), state.scissor[3] = std::max<LONG>(0, area.bottom - area.top);
            ID3D11ShaderResourceView* view = layerView(*n, level, layer);
            quad(t, defines, q, blend, ds, 0, state, view);
        };
        if (b.color)
            one(b.from, false);
        if (b.depth || b.stencil)
            one(b.fromDepth, true);
    }

    // --- queries ---
    void beginQuery(Query& q) override
    {
        auto n = std::make_shared<NativeQuery>();
        const D3D11_QUERY_DESC d{D3D11_QUERY_OCCLUSION, 0};
        d_->device->CreateQuery(&d, n->query.GetAddressOf());
        if (n->query)
            context_->Begin(n->query.Get());
        q.native = n;
    }
    void endQuery(Query& q) override
    {
        if (auto* n = static_cast<NativeQuery*>(q.native.get()); n && n->query)
            context_->End(n->query.Get());
    }
    int queryResult(Query& q, bool wait) override
    {
        auto* n = static_cast<NativeQuery*>(q.native.get());
        if (!n || !n->query || lost())
            return 0;
        UINT64 samples = 0;
        HRESULT hr;
        while ((hr = context_->GetData(n->query.Get(), &samples, sizeof samples, 0)) == S_FALSE && wait)
            Sleep(0);
        return hr == S_FALSE ? -1 : samples != 0;
    }
    void finish() override { context_->Flush(); }

    std::shared_ptr<Image> snapshot(bool premultiplied) override
    {
        const Format* format = nullptr;
        const std::vector<std::uint8_t> rows = read(nullptr, 0, 0, width_, height_, format);
        if (rows.empty())
            return nullptr;
        std::vector<std::uint8_t> out(rows.size());
        const std::size_t pitch = std::size_t(width_) * 4;
        for (int y = 0; y < height_; ++y) {
            const std::uint8_t* p = &rows[std::size_t(height_ - 1 - y) * pitch];
            std::uint8_t* q = &out[std::size_t(y) * pitch];
            for (int x = 0; x < width_; ++x, p += 4, q += 4) {
                const unsigned a = alpha_ ? p[3] : 255u;
                for (int k = 0; k < 3; ++k)
                    q[2 - k] = premultiplied ? std::uint8_t(std::min<unsigned>(p[k], a)) : std::uint8_t((p[k] * a + 127) / 255);
                q[3] = std::uint8_t(a);
            }
        }
        return std::make_shared<WinImage>(width_, height_, std::move(out), nullptr);
    }

private:
    struct Targets
    {
        ID3D11RenderTargetView* colors[8] = {};
        const Format* formats[8] = {};
        ID3D11DepthStencilView* depthView = nullptr;
        std::shared_ptr<NativeTexture> depthNative;
        bool depth = false, stencil = false;
        int width = 0, height = 0, samples = 1;
    };

    static int alignedBlock(int v) { return (v + 3) & ~3; }
    static void fillAlpha(std::vector<std::uint8_t>& texels, const Format& f)
    {
        const std::uint8_t one[4] = {255, 255, 255, 255};
        for (std::size_t i = 0; i + std::size_t(f.bytes) <= texels.size(); i += std::size_t(f.bytes))
            if (f.store == 28 || f.store == 29)
                texels[i + 3] = 255;
            else if (f.store == 10 || f.store == 2)
                // (Black with an alpha of 1.)
                unpackRow(one, 0x1906, 0x1401, f, 1, false, &texels[i]);
    }
    static bool fits(const NativeTexture& n, const Level& l, int level)
    {
        return l.format->store == n.store && l.width == std::max(1, n.width >> level) && l.height == std::max(1, n.height >> level) &&
               (n.volume ? l.depth == std::max(1, n.depth >> level) : l.depth == n.layers || n.layers == 6);
    }

    std::shared_ptr<NativeTexture> create(int store, int w, int h, int d, int layers, int levels, int samples, bool volume, bool cube)
    {
        auto n = std::make_shared<NativeTexture>();
        n->store = store;
        n->width = w, n->height = h, n->depth = d, n->layers = layers, n->levels = levels, n->samples = samples;
        n->volume = volume;
        UINT support = 0;
        d_->device->CheckFormatSupport(isDepth(store) ? depthFormat(store) : DXGI_FORMAT(store), &support);
        n->target = !isDepth(store) && (support & D3D11_FORMAT_SUPPORT_RENDER_TARGET);
        n->mips = n->target && samples == 1 && (support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN);
        const UINT bind = D3D11_BIND_SHADER_RESOURCE | (isDepth(store) ? D3D11_BIND_DEPTH_STENCIL : n->target ? D3D11_BIND_RENDER_TARGET : 0);
        const UINT misc = (n->mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0) | (cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0);
        if (volume) {
            const D3D11_TEXTURE3D_DESC t{UINT(w), UINT(h), UINT(d), UINT(levels), DXGI_FORMAT(store), D3D11_USAGE_DEFAULT, bind, 0, misc};
            ComPtr<ID3D11Texture3D> texture;
            if (FAILED(d_->device->CreateTexture3D(&t, nullptr, texture.GetAddressOf())))
                return nullptr;
            n->resource = texture;
        } else {
            const D3D11_TEXTURE2D_DESC t{UINT(w), UINT(h), UINT(levels), UINT(layers), DXGI_FORMAT(store), {UINT(samples), 0}, D3D11_USAGE_DEFAULT, bind, 0, misc};
            ComPtr<ID3D11Texture2D> texture;
            if (FAILED(d_->device->CreateTexture2D(&t, nullptr, texture.GetAddressOf())))
                return nullptr;
            n->resource = texture;
        }
        return n;
    }

    /// The texture on the device, for the levels that the page has given.
    std::shared_ptr<NativeTexture> ensure(Texture& t)
    {
        // (The level that a draw begins with; else the first one there is.)
        int at = t.baseLevel;
        const Level* first = t.level(0, at);
        for (int face = 0; face < t.faces() && !first; ++face)
            for (at = 0; at < int(t.levels[face].size()); ++at)
                if ((first = t.level(face, at)))
                    break;
        if (!first || first->width <= 0 || first->height <= 0 || first->depth <= 0)
            return nullptr;
        auto n = std::static_pointer_cast<NativeTexture>(t.native);
        const bool volume = t.target == 0x806F, cube = t.target == 0x8513, layers = t.target == 0x8C1A;
        if (n && n->store == first->format->store && fits(*n, *first, at))
            return n;
        const int w = first->width << at, h = first->height << at, d = volume ? first->depth << at : 1;
        if (w > 16384 || h > 16384 || (cube && w != h))
            return nullptr;
        // (All levels at once: Direct3D cannot add one later.)
        const int levels = t.immutableLevels ? t.immutableLevels : t.target == 0x8D41 ? 1 : levelsOf(w, h, d);
        const bool block = first->format->block;
        std::shared_ptr<NativeTexture> made = create(first->format->store, block ? alignedBlock(w) : w, block ? alignedBlock(h) : h, d, cube ? 6 : layers ? first->depth : 1,
                                                     levels, std::max(t.samples, 1), volume, cube);
        if (!made)
            return nullptr;
        if (made->width != w || made->height != h)
            made->width = w, made->height = h;
        // RGB has an alpha of 1, also where the page gives no pixels; and what the old texture has goes to the new one.
        if (first->format->noAlpha && made->target && !volume && made->samples == 1) {
            const float black[4] = {0, 0, 0, 1};
            for (int level = 0; level < levels; ++level)
                for (int layer = 0; layer < made->layers; ++layer)
                    context_->ClearRenderTargetView(targetView(*made, level, layer), black);
        } else if (isDepth(made->store)) {
            for (int level = 0; level < levels; ++level)
                for (int layer = 0; layer < made->layers; ++layer)
                    context_->ClearDepthStencilView(depthView(*made, level, layer), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, t.target == 0x8D41 ? 1.f : 0.f, 0);
        }
        if (n && n->store == made->store && n->volume == made->volume && n->samples == made->samples)
            for (int face = 0; face < t.faces(); ++face)
                for (int level = 0; level < std::min(n->levels, made->levels); ++level) {
                    const Level* l = t.level(face, level);
                    if (l && fits(*n, *l, level) && fits(*made, *l, level))
                        for (int layer = 0; layer < (layers ? made->layers : 1); ++layer)
                            context_->CopySubresourceRegion(made->resource.Get(), D3D11CalcSubresource(UINT(level), UINT(face + layer), UINT(made->levels)), 0, 0, 0,
                                                            n->resource.Get(), D3D11CalcSubresource(UINT(level), UINT(face + layer), UINT(n->levels)), nullptr);
                }
        t.native = made;
        if (!n || volume || layers || block || isDepth(n->store) || n->samples > 1 || n->store != made->store)
            return made;
        // The levels that have no place now stay as pixels; those that have one again go back.
        for (int face = 0; face < t.faces(); ++face)
            for (int level = 0; level < n->levels; ++level)
                if (const Level* l = t.level(face, level); l && l->width > 0 && l->height > 0 && fits(*n, *l, level) && !(level < made->levels && fits(*made, *l, level)))
                    made->kept[{face, level}] = {*l, texelsOf(n, level, face, 0, 0, l->width, l->height, l->format->bytes)};
        for (auto& [key, value] : n->kept) {
            const Level* l = t.level(key.first, key.second);
            if (!l || l->width != value.first.width || l->height != value.first.height || l->format != value.first.format)
                continue;
            if (key.second < made->levels && fits(*made, *l, key.second))
                upload(t, key.first, key.second, 0, 0, 0, l->width, l->height, 1, value.second.data());
            else
                made->kept[key] = std::move(value);
        }
        return made;
    }

    void uploadDepth(NativeTexture& n, int layer, int level, int x, int y, int w, int h, const std::uint8_t* texels, int bytes)
    {
        const int fullW = std::max(1, n.width >> level), fullH = std::max(1, n.height >> level);
        if (!texels) {
            if (x == 0 && y == 0 && w == fullW && h == fullH)
                context_->ClearDepthStencilView(depthView(n, level, layer), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0, 0);
            return;
        }
        // (Direct3D copies only a whole level of a depth texture.)
        if (x || y || w != fullW || h != fullH || n.samples > 1)
            return;
        const D3D11_TEXTURE2D_DESC d{UINT(w), UINT(h), 1, 1, DXGI_FORMAT(n.store), {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA data{texels, UINT(w * bytes), 0};
        ComPtr<ID3D11Texture2D> copy;
        if (SUCCEEDED(d_->device->CreateTexture2D(&d, &data, copy.GetAddressOf())))
            context_->CopySubresourceRegion(n.resource.Get(), D3D11CalcSubresource(UINT(level), UINT(layer), UINT(n.levels)), 0, 0, 0, copy.Get(), 0, nullptr);
    }

    static std::uint64_t key(int a, int b, int c = 0) { return std::uint64_t(a) << 40 | std::uint64_t(b) << 16 | std::uint64_t(c); }

    ID3D11RenderTargetView* targetView(NativeTexture& n, int level, int layer)
    {
        ComPtr<ID3D11RenderTargetView>& v = n.targets[key(level, layer)];
        if (!v) {
            D3D11_RENDER_TARGET_VIEW_DESC d{};
            d.Format = DXGI_FORMAT(n.store);
            if (n.volume) {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
                d.Texture3D = {UINT(level), UINT(layer), 1};
            } else if (n.samples > 1) {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
            } else if (n.layers == 1) {
                // (Direct3D takes a layer of a volume with a view of this kind, not with one of an array.)
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                d.Texture2D = {UINT(level)};
            } else {
                d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray = {UINT(level), UINT(layer), 1};
            }
            d_->device->CreateRenderTargetView(n.resource.Get(), &d, v.GetAddressOf());
        }
        return v.Get();
    }
    ID3D11DepthStencilView* depthView(NativeTexture& n, int level, int layer)
    {
        ComPtr<ID3D11DepthStencilView>& v = n.depths[key(level, layer)];
        if (!v) {
            D3D11_DEPTH_STENCIL_VIEW_DESC d{};
            d.Format = depthFormat(n.store);
            if (n.samples > 1) {
                d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
            } else if (n.layers == 1) {
                // (Direct3D takes a layer of a volume with a view of this kind, not with one of an array.)
                d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
                d.Texture2D = {UINT(level)};
            } else {
                d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray = {UINT(level), UINT(layer), 1};
            }
            d_->device->CreateDepthStencilView(n.resource.Get(), &d, v.GetAddressOf());
        }
        return v.Get();
    }
    ID3D11ShaderResourceView* imageView(NativeTexture& n, unsigned target, int base, int count)
    {
        ComPtr<ID3D11ShaderResourceView>& v = n.images[key(base, count)];
        if (!v) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = imageFormat(n.store);
            if (n.volume) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
                d.Texture3D = {UINT(base), UINT(count)};
            } else if (target == 0x8513) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
                d.TextureCube = {UINT(base), UINT(count)};
            } else if (target == 0x8C1A) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray = {UINT(base), UINT(count), 0, UINT(n.layers)};
            } else {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                d.Texture2D = {UINT(base), UINT(count)};
            }
            d_->device->CreateShaderResourceView(n.resource.Get(), &d, v.GetAddressOf());
        }
        return v.Get();
    }
    /// One level of one layer, for blit.
    ID3D11ShaderResourceView* layerView(NativeTexture& n, int level, int layer)
    {
        ComPtr<ID3D11ShaderResourceView>& v = n.images[key(level, layer, 0xFFFF)];
        if (!v) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = imageFormat(n.store);
            if (n.samples > 1) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
                d.Texture2DMSArray = {UINT(layer), 1};
            } else {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
                d.Texture2DArray = {UINT(level), 1, UINT(layer), 1};
            }
            d_->device->CreateShaderResourceView(n.resource.Get(), &d, v.GetAddressOf());
        }
        return v.Get();
    }

    /// The texture of an attachment (null: of the canvas), with one sample for a pixel.
    bool source(const Attachment* from, std::shared_ptr<NativeTexture>& n, int& level, int& layer, const Format*& format, bool samples = false)
    {
        if (!from) {
            format = formatOf(alpha_ ? 0x8058 : 0x8051);
            if (resolved_ != canvas_)
                context_->ResolveSubresource(resolved_->resource.Get(), 0, canvas_->resource.Get(), 0, DXGI_FORMAT(28));
            n = resolved_;
            return n != nullptr;
        }
        const Level* l = from->image();
        n = from->texture ? ensure(*from->texture) : nullptr;
        if (!n || !l)
            return false;
        format = l->format;
        level = from->level;
        layer = from->texture->target == 0x8513 ? from->face : from->layer;
        if (n->samples > 1 && !samples && !isDepth(n->store)) {
            std::shared_ptr<NativeTexture> one = create(n->store, n->width, n->height, 1, 1, 1, 1, false, false);
            if (!one)
                return false;
            if (format->kind == 'f')
                context_->ResolveSubresource(one->resource.Get(), 0, n->resource.Get(), 0, DXGI_FORMAT(n->store));
            n = one;
        }
        return true;
    }

    Targets targetsOf(const Framebuffer* f)
    {
        Targets t;
        if (!f) {
            t.colors[0] = targetView(*canvas_, 0, 0);
            t.formats[0] = formatOf(alpha_ ? 0x8058 : 0x8051);
            t.depthView = depthView(*depth_, 0, 0);
            t.depthNative = depth_;
            t.depth = t.stencil = true;
            t.width = width_, t.height = height_, t.samples = canvas_->samples;
            return t;
        }
        const auto size = [&](const Attachment& a, const NativeTexture& n) {
            t.width = t.width ? std::min(t.width, a.image()->width) : a.image()->width;
            t.height = t.height ? std::min(t.height, a.image()->height) : a.image()->height;
            t.samples = n.samples;
        };
        for (int i = 0; i < 8; ++i) {
            const Attachment& a = f->color[i];
            if (!a.image())
                continue;
            const std::shared_ptr<NativeTexture> n = ensure(*a.texture);
            if (!n || !n->target)
                continue;
            size(a, *n);
            if (!f->drawBuffers[i])
                continue;
            t.colors[i] = targetView(*n, a.level, a.texture->target == 0x8513 ? a.face : a.layer);
            t.formats[i] = a.image()->format;
        }
        const Attachment& a = f->depth.texture ? f->depth : f->stencil;
        if (a.image())
            if (const std::shared_ptr<NativeTexture> n = ensure(*a.texture)) {
                size(a, *n);
                t.depthView = depthView(*n, a.level, a.texture->target == 0x8513 ? a.face : a.layer);
                t.depthNative = n;
                t.depth = f->depth.texture != nullptr;
                t.stencil = f->stencil.texture != nullptr;
            }
        return t;
    }

    static UINT8 mask(const State& s, const Format& f)
    {
        return UINT8((s.colorMask[0] ? 1 : 0) | (s.colorMask[1] ? 2 : 0) | (s.colorMask[2] ? 4 : 0) | (s.colorMask[3] && !f.noAlpha ? 8 : 0));
    }
    static void plainBlend(D3D11_BLEND_DESC& b)
    {
        for (auto& r : b.RenderTarget) {
            r.SrcBlend = r.SrcBlendAlpha = D3D11_BLEND_ONE;
            r.DestBlend = r.DestBlendAlpha = D3D11_BLEND_ZERO;
            r.BlendOp = r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        }
    }
    void scissor(const State& s, const Targets& t)
    {
        D3D11_RECT r{0, 0, std::max(t.width, 1), std::max(t.height, 1)};
        if (s.scissorTest) {
            r.left = std::max<LONG>(0, s.scissor[0]), r.top = std::max<LONG>(0, s.scissor[1]);
            r.right = LONG(std::clamp<long long>((long long)s.scissor[0] + s.scissor[2], r.left, std::max<long long>(r.left, t.width)));
            r.bottom = LONG(std::clamp<long long>((long long)s.scissor[1] + s.scissor[3], r.top, std::max<long long>(r.top, t.height)));
        }
        context_->RSSetScissorRects(1, &r);
    }
    void unbind()
    {
        ID3D11ShaderResourceView* none[kMaxSamplers] = {};
        context_->VSSetShaderResources(0, kMaxSamplers, none);
        context_->PSSetShaderResources(0, kMaxSamplers, none);
        ID3D11RenderTargetView* noTarget = nullptr;
        context_->OMSetRenderTargets(1, &noTarget, nullptr);
    }

    void quad(Targets& t, const std::string& defines, const QuadValues& values, const D3D11_BLEND_DESC& blend, const D3D11_DEPTH_STENCIL_DESC& ds, UINT reference, const State& s,
              ID3D11ShaderResourceView* image)
    {
        ID3D11PixelShader* pixel = d_->quad(defines);
        if (!pixel || !d_->quadVertex)
            return;
        d_->write(d_->quadValues.Get(), &values, sizeof values);
        unbind();
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(d_->quadVertex.Get(), nullptr, 0);
        context_->GSSetShader(nullptr, nullptr, 0);
        context_->PSSetShader(pixel, nullptr, 0);
        ID3D11Buffer* buffer = d_->quadValues.Get();
        context_->VSSetConstantBuffers(0, 1, &buffer);
        context_->PSSetConstantBuffers(0, 1, &buffer);
        context_->OMSetRenderTargets(8, t.colors, t.depthView);
        context_->PSSetShaderResources(0, 1, &image);
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        ID3D11SamplerState* sampler = d_->cached(d_->samplers, sd, [&](auto* d, auto** out) { d_->device->CreateSamplerState(d, out); });
        context_->PSSetSamplers(0, 1, &sampler);
        const D3D11_VIEWPORT view{0, 0, float(std::max(t.width, 1)), float(std::max(t.height, 1)), 0, 1};
        context_->RSSetViewports(1, &view);
        scissor(s, t);
        const float factor[4] = {};
        context_->OMSetBlendState(d_->cached(d_->blends, blend, [&](auto* d, auto** out) { d_->device->CreateBlendState(d, out); }), factor, 0xFFFFFFFF);
        context_->OMSetDepthStencilState(d_->cached(d_->depths, ds, [&](auto* d, auto** out) { d_->device->CreateDepthStencilState(d, out); }), reference);
        D3D11_RASTERIZER_DESC r{};
        r.FillMode = D3D11_FILL_SOLID;
        r.CullMode = D3D11_CULL_NONE;
        r.ScissorEnable = TRUE;
        r.MultisampleEnable = t.samples > 1;
        context_->RSSetState(d_->cached(d_->rasters, r, [&](auto* d, auto** out) { d_->device->CreateRasterizerState(d, out); }));
        context_->Draw(3, 0);
        unbind();
    }

    NativeBuffer& nativeOf(Buffer& b)
    {
        if (!b.native)
            b.native = std::make_shared<NativeBuffer>();
        return *static_cast<NativeBuffer*>(b.native.get());
    }
    ComPtr<ID3D11Buffer> plainBuffer(const void* data, std::size_t size, UINT bind)
    {
        ComPtr<ID3D11Buffer> out;
        const D3D11_BUFFER_DESC d{UINT(size), D3D11_USAGE_DEFAULT, bind, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA s{data, 0, 0};
        if (size && size < 0x7FFFFFFF)
            d_->device->CreateBuffer(&d, &s, out.GetAddressOf());
        return out;
    }
    /// The bytes of a buffer of the page on the device.
    ID3D11Buffer* vertexBuffer(Buffer& b)
    {
        NativeBuffer& n = nativeOf(b);
        if (n.version == b.version)
            return n.buffer.Get();
        if (!n.buffer || n.size != b.data.size()) {
            n.buffer = plainBuffer(b.data.data(), b.data.size(), D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER);
            n.size = b.data.size();
        } else if (b.changedTo > b.changedFrom) {
            const D3D11_BOX box{UINT(b.changedFrom), 0, 0, UINT(std::min(b.changedTo, b.data.size())), 1, 1};
            context_->UpdateSubresource(n.buffer.Get(), 0, &box, b.data.data() + b.changedFrom, 0, 0);
        }
        n.version = b.version;
        b.changedFrom = b.changedTo = 0;
        return n.buffer.Get();
    }
    /// (The caller keeps the buffer: another part of the same buffer of the page can drop it here.)
    ComPtr<ID3D11Buffer> blockBuffer(const DrawCall::Block& b)
    {
        NativeBuffer& n = nativeOf(*b.buffer);
        const std::size_t size = std::min<std::size_t>((b.size + 15) & ~std::size_t(15), 65536);
        if (n.blocks.size() > 1024)
            n.blocks.clear();
        NativeBuffer::Converted& made = n.blocks[{b.offset, size}];
        if (made.buffer && made.version == b.buffer->version)
            return made.buffer;
        std::vector<std::uint8_t> bytes(size);
        if (b.offset < b.buffer->data.size())
            std::memcpy(bytes.data(), b.buffer->data.data() + b.offset, std::min(size, b.buffer->data.size() - b.offset));
        if (made.buffer)
            context_->UpdateSubresource(made.buffer.Get(), 0, nullptr, bytes.data(), 0, 0);
        else
            made.buffer = plainBuffer(bytes.data(), size, D3D11_BIND_CONSTANT_BUFFER);
        made.version = b.buffer->version;
        return made.buffer;
    }

    bool vertices(const DrawCall& c, NativeProgram& n)
    {
        ID3D11Buffer* buffers[kMaxAttributes + 1] = {};
        ComPtr<ID3D11Buffer> held[kMaxAttributes];  // (a later attribute can drop the converted ones)
        UINT strides[kMaxAttributes + 1] = {}, offsets[kMaxAttributes + 1] = {};
        D3D11_INPUT_ELEMENT_DESC elements[kMaxAttributes];
        UINT count = 0;
        bool constants = false;
        for (const LinkedShaders::Attribute& a : c.program->code.attributes)
            for (int i = a.location; i < a.location + a.locations; ++i) {
                D3D11_INPUT_ELEMENT_DESC& e = elements[count++];
                e = {"A", UINT(i), DXGI_FORMAT(2), UINT(i), 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
                const VertexAttribute& v = c.vertices->attributes[i];
                if (!v.enabled || !v.buffer) {
                    constants = true;
                    e.InputSlot = kMaxAttributes;
                    e.AlignedByteOffset = UINT(i) * 16;
                    e.Format = DXGI_FORMAT(c.constantTypes[i] == 0x1404 ? 4 : c.constantTypes[i] == 0x1405 ? 3 : 2);
                    e.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
                    continue;
                }
                const bool packed = v.type == 0x8368 || v.type == 0x8D9F;
                const std::size_t bytes = packed ? 4 : std::size_t(v.size * typeBytes(v.type)), stride = v.stride ? std::size_t(v.stride) : bytes;
                const std::size_t align = std::min<std::size_t>(packed ? 4 : bytes == 3 ? 4 : bytes, 4);
                const int format = attributeFormat(v);
                if (format && v.offset % align == 0 && stride % align == 0) {
                    e.Format = DXGI_FORMAT(format);
                    buffers[i] = vertexBuffer(*v.buffer);
                    strides[i] = UINT(stride);
                    offsets[i] = UINT(std::min<std::size_t>(v.offset, 0xFFFFFFFF));
                } else {
                    e.Format = DXGI_FORMAT(v.integer ? (v.type == 0x1400 || v.type == 0x1402 || v.type == 0x1404 ? 4 : 3) : 2);
                    char key[96];
                    std::snprintf(key, sizeof key, "a%zu,%zu,%x,%d,%d%d", v.offset, stride, v.type, v.size, v.normalized, v.integer);
                    NativeBuffer& native = nativeOf(*v.buffer);
                    if (native.converted.size() > 64)
                        native.converted.clear();
                    NativeBuffer::Converted& made = native.converted[key];
                    if (made.version != v.buffer->version) {
                        const std::vector<float> values = convertAttribute(v, stride, bytes);
                        made.buffer = plainBuffer(values.data(), values.size() * 4, D3D11_BIND_VERTEX_BUFFER);
                        made.version = v.buffer->version;
                    }
                    held[i] = made.buffer;
                    buffers[i] = held[i].Get();
                    strides[i] = 16;
                }
                if (v.divisor) {
                    e.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
                    e.InstanceDataStepRate = v.divisor;
                }
            }
        if (constants) {
            d_->write(d_->constants.Get(), c.constants, 16 * kMaxAttributes);
            buffers[kMaxAttributes] = d_->constants.Get();
        }
        ID3D11InputLayout* layout = nullptr;
        if (count) {
            std::string key;
            for (UINT i = 0; i < count; ++i)
                key.append(reinterpret_cast<const char*>(&elements[i].SemanticIndex), sizeof elements[i] - offsetof(D3D11_INPUT_ELEMENT_DESC, SemanticIndex));
            ComPtr<ID3D11InputLayout>& l = n.layouts[key];
            if (!l && FAILED(d_->device->CreateInputLayout(elements, count, n.vertexCode->GetBufferPointer(), n.vertexCode->GetBufferSize(), l.GetAddressOf())))
                return false;
            layout = l.Get();
        }
        context_->IASetInputLayout(layout);
        context_->IASetVertexBuffers(0, kMaxAttributes + 1, buffers, strides, offsets);
        return true;
    }

    /// Sets the index buffer. Fans and loops, which Direct3D 11 does not have, become lists of indices.
    bool indices(const DrawCall& c, UINT& count, UINT& first, bool& indexed)
    {
        const bool fan = c.mode == 6, loop = c.mode == 2;
        if (!c.indexed && !fan && !loop)
            return true;
        const std::size_t bytes = c.indexType == 0x1401 ? 1 : c.indexType == 0x1403 ? 2 : 4;
        Buffer* b = c.indexed ? c.vertices->elements.get() : nullptr;
        // (To Direct3D the index 0xFFFF is a restart at all times. In WebGL 1 it is a vertex: with 32 bits it stays one.)
        bool restarts = false;
        if (c.indexed && bytes == 2 && !c.state->primitiveRestart) {
            NativeBuffer& n = nativeOf(*b);
            if (n.lastsVersion != b->version) {
                n.lastsVersion = b->version;
                n.lasts = false;
                for (std::size_t i = 0; i + 1 < b->data.size() && !n.lasts; i += 2)
                    n.lasts = b->data[i] == 0xFF && b->data[i + 1] == 0xFF;
            }
            restarts = n.lasts;
        }
        if (c.indexed && !fan && !loop && bytes > 1 && !restarts && c.indexOffset % bytes == 0) {
            context_->IASetIndexBuffer(vertexBuffer(*b), bytes == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT, 0);
            first = UINT(c.indexOffset / bytes);
            return true;
        }
        const auto make = [&] {
            std::vector<std::uint32_t> in(std::size_t(c.count));
            for (std::size_t i = 0; i < in.size(); ++i) {
                if (!c.indexed) {
                    in[i] = std::uint32_t(c.first) + std::uint32_t(i);
                    continue;
                }
                const std::uint8_t* p = b->data.data() + c.indexOffset + i * bytes;
                std::uint16_t s;
                if (bytes == 4)
                    std::memcpy(&in[i], p, 4);
                else if (bytes == 2)
                    std::memcpy(&s, p, 2), in[i] = s;
                else
                    in[i] = *p;
                if (c.state->primitiveRestart && in[i] == (bytes == 1 ? 0xFFu : bytes == 2 ? 0xFFFFu : 0xFFFFFFFFu))
                    in[i] = 0xFFFFFFFF;
            }
            if (!fan && !loop)
                return in;
            std::vector<std::uint32_t> out;
            for (std::size_t from = 0; from < in.size();) {
                std::size_t to = from;
                while (to < in.size() && in[to] != 0xFFFFFFFF)
                    ++to;
                if (fan)
                    for (std::size_t i = from + 2; i < to; ++i)
                        out.insert(out.end(), {in[i - 1], in[i], in[from]});
                else if (to - from >= 2) {
                    out.insert(out.end(), in.begin() + std::ptrdiff_t(from), in.begin() + std::ptrdiff_t(to));
                    out.push_back(in[from]);
                    out.push_back(0xFFFFFFFF);
                }
                from = to + 1;
            }
            return out;
        };
        first = 0;
        indexed = true;
        if (b) {
            char key[64];
            std::snprintf(key, sizeof key, "i%zu,%d,%zu,%d,%d", c.indexOffset, c.count, bytes, fan ? 1 : loop ? 2 : 0, c.state->primitiveRestart);
            NativeBuffer& native = nativeOf(*b);
            if (native.converted.size() > 256)
                native.converted.clear();
            NativeBuffer::Converted& made = native.converted[key];
            if (made.version != b->version) {
                const std::vector<std::uint32_t> list = make();
                made.buffer = plainBuffer(list.data(), list.size() * 4, D3D11_BIND_INDEX_BUFFER);
                made.version = b->version;
                made.count = UINT(list.size());
            }
            count = made.count;
            context_->IASetIndexBuffer(made.buffer.Get(), DXGI_FORMAT_R32_UINT, 0);
            return count != 0;
        }
        const std::vector<std::uint32_t> list = make();
        count = UINT(list.size());
        if (!count)
            return false;
        if (d_->indicesSize < list.size() * 4) {
            d_->indices.Reset();
            d_->indicesSize = list.size() * 8;
            const D3D11_BUFFER_DESC d{UINT(d_->indicesSize), D3D11_USAGE_DYNAMIC, D3D11_BIND_INDEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
            if (FAILED(d_->device->CreateBuffer(&d, nullptr, d_->indices.GetAddressOf()))) {
                d_->indicesSize = 0;
                return false;
            }
        }
        d_->write(d_->indices.Get(), list.data(), list.size() * 4);
        context_->IASetIndexBuffer(d_->indices.Get(), DXGI_FORMAT_R32_UINT, 0);
        return true;
    }

    /// `levels`: the shader asks for levels by their number, also without a filter for them.
    void image(const DrawCall::Image& i, bool levels, ID3D11ShaderResourceView*& view, ID3D11SamplerState*& state)
    {
        const std::shared_ptr<NativeTexture> n = i.texture ? ensure(*i.texture) : nullptr;
        const SamplerValues standard;
        const SamplerValues& s = i.sampler ? *i.sampler : standard;
        const bool mips = s.minFilter >= 0x2700;
        if (n) {
            const Texture& t = *i.texture;
            const int base = std::min(t.baseLevel, n->levels - 1);
            const int count = mips || (levels && s.anisotropy <= 1) ? std::clamp(t.maxLevel - base + 1, 1, n->levels - base) : 1;
            view = imageView(*n, t.target, base, count);
        } else {
            view = black(i.type);
        }
        const bool shadow = i.type == 0x8B62 || i.type == 0x8DC5 || i.type == 0x8DC4;
        D3D11_SAMPLER_DESC d{};
        const bool minLinear = s.minFilter == 0x2601 || s.minFilter == 0x2701 || s.minFilter == 0x2703, magLinear = s.magFilter == 0x2601, mipLinear = s.minFilter >= 0x2702;
        d.Filter = D3D11_FILTER((minLinear ? 0x10 : 0) | (magLinear ? 0x4 : 0) | (mipLinear ? 1 : 0));
        if (s.anisotropy > 1 && minLinear && magLinear)
            d.Filter = D3D11_FILTER_ANISOTROPIC;
        if (shadow)
            d.Filter = D3D11_FILTER(d.Filter | 0x80);
        d.MaxAnisotropy = UINT(std::clamp(s.anisotropy, 1.f, 16.f));
        const auto wrap = [](unsigned w) { return w == 0x812F ? D3D11_TEXTURE_ADDRESS_CLAMP : w == 0x8370 ? D3D11_TEXTURE_ADDRESS_MIRROR : D3D11_TEXTURE_ADDRESS_WRAP; };
        d.AddressU = wrap(s.wrapS), d.AddressV = wrap(s.wrapT), d.AddressW = wrap(s.wrapR);
        d.ComparisonFunc = shadow ? comparison(s.compareMode ? s.compareFunc : 0x0207) : D3D11_COMPARISON_NEVER;
        // (Without a filter for the levels: the first one. A little above 0, because at 0 the filter is that of a larger picture.)
        d.MinLOD = mips ? s.minLod : 0.f, d.MaxLOD = mips ? s.maxLod : 0.25f;
        state = d_->cached(d_->samplers, d, [&](auto* x, auto** out) { d_->device->CreateSamplerState(x, out); });
    }
    /// What a texture that is not complete shows: black with an alpha of 1.
    ID3D11ShaderResourceView* black(unsigned type)
    {
        const int kind = type == 0x8B5E ? 0 : type == 0x8B60 ? 1 : type == 0x8B5F ? 2 : type == 0x8DC1 ? 3 : -1;
        if (kind < 0)
            return nullptr;
        if (!d_->black[kind]) {
            const std::shared_ptr<NativeTexture> n = create(28, 1, 1, 1, kind == 1 ? 6 : 1, 1, 1, kind == 2, kind == 1);
            const std::uint8_t pixel[4] = {0, 0, 0, 255};
            if (!n)
                return nullptr;
            for (int i = 0; i < n->layers; ++i)
                context_->UpdateSubresource(n->resource.Get(), UINT(i), nullptr, pixel, 4, 4);
            static const unsigned kTargets[] = {0x0DE1, 0x8513, 0x806F, 0x8C1A};
            imageView(*n, kTargets[kind], 0, 1);
            d_->black[kind] = n->images.begin()->second;
        }
        return d_->black[kind].Get();
    }

    std::shared_ptr<Device> d_;
    ID3D11DeviceContext* context_;
    std::shared_ptr<NativeTexture> canvas_, depth_, resolved_;
    int width_ = 0, height_ = 0;
    bool alpha_ = true;
};

}  // namespace

std::shared_ptr<webgl::Renderer> createWebGL()
{
    std::shared_ptr<Device> d = device();
    return d ? std::make_shared<D3DRenderer>(std::move(d)) : nullptr;
}

}  // namespace webkit::platform::win
