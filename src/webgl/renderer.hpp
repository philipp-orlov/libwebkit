// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The objects and the state of a WebGL context (js/bindings_webgl.cpp keeps and checks them), and what a platform does
// with them (Renderer). Rows of pixels go from the bottom up, as in OpenGL, also in the textures of the platform: only
// the picture of the canvas turns them around.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "webgl/shader.hpp"
#include "webkit/platform.hpp"

namespace webkit::webgl {

/// What an internal format of the page is in memory. `store`: the number of the DXGI format.
struct Format
{
    unsigned internal = 0;  ///< sized, or the unsized format of the page
    unsigned format = 0;    ///< RGBA, RED_INTEGER ...
    int store = 0;
    int bytes = 0;          ///< of a texel, or of a block of 4 x 4
    char kind = 'f';        ///< f: numbers, i and u: integers, d: depth
    bool renderable = false, filterable = false;
    bool noAlpha = false;   ///< RGB kept with an alpha of 1
    bool block = false, stencil = false;
};
const Format* formatOf(unsigned internal);
/// The format of an image whose internal format has no size (RGBA with UNSIGNED_BYTE ...). Null: the pair is not valid.
const Format* unsizedFormat(unsigned format, unsigned type);
/// The type of the page whose parts are those of the store (readPixels).
unsigned storeType(const Format& f);
/// The parts that a format has: 1 red, 2 green, 4 blue, 8 alpha.
int partsOf(const Format& f);
/// The bytes of a pixel of (format, type) in the memory of the page; 0: not valid.
int pixelBytes(unsigned format, unsigned type);
/// Pixels of the page as texels of `to`. `alphaFirst`: multiply by the alpha.
void unpackRow(const std::uint8_t* from, unsigned format, unsigned type, const Format& to, int count, bool premultiply, std::uint8_t* out);
/// Texels of the store of `from` as pixels of (format, type). False: this pair cannot be read.
bool packRow(const std::uint8_t* from, const Format& stored, unsigned format, unsigned type, int count, std::uint8_t* out);

struct Object
{
    virtual ~Object() = default;
    bool deleted = false;
    bool bound = false;             ///< it was bound: before that it is a name only (isBuffer ...)
    int uses = 0;                   ///< the current program, or a shader in a program: it lives after its deletion
    bool gone() const { return deleted && !uses; }
    const void* wrapper = nullptr;  ///< the cell of the object of the page, while it lives
};

struct Buffer final : Object
{
    std::vector<std::uint8_t> data;
    unsigned kind = 0;           ///< ELEMENT_ARRAY_BUFFER, or 1 for other data
    unsigned usage = 0x88E4;
    std::uint64_t version = 1;
    std::size_t changedFrom = 0, changedTo = 0;  ///< since the platform has it
    std::shared_ptr<void> native;
    void changed(std::size_t from, std::size_t to)
    {
        changedFrom = changedTo ? std::min(changedFrom, from) : from;
        changedTo = std::max(changedTo, to);
        ++version;
    }
};

struct SamplerValues
{
    unsigned minFilter = 0x2702, magFilter = 0x2601, wrapS = 0x2901, wrapT = 0x2901, wrapR = 0x2901;
    unsigned compareMode = 0, compareFunc = 0x0203;
    float minLod = -1000, maxLod = 1000, anisotropy = 1;
};
struct Sampler final : Object
{
    SamplerValues values;
};

struct Level
{
    int width = 0, height = 0, depth = 1;
    const Format* format = nullptr;
    unsigned type = 0;  ///< of the pixels that the page gave
};
/// A texture, or a renderbuffer (target RENDERBUFFER: one level).
struct Texture final : Object
{
    unsigned target = 0;
    SamplerValues sampler;
    int baseLevel = 0, maxLevel = 1000;
    int immutableLevels = 0;
    int samples = 0;
    std::vector<Level> levels[6];  ///< of the faces of a cube; others have one
    std::shared_ptr<void> native;

    int faces() const { return target == 0x8513 ? 6 : 1; }
    const Level* level(int face, int n) const
    {
        return n >= 0 && n < int(levels[face].size()) && levels[face][std::size_t(n)].format ? &levels[face][std::size_t(n)] : nullptr;
    }
    void setLevel(int face, int n, const Level& l)
    {
        if (int(levels[face].size()) <= n)
            levels[face].resize(std::size_t(n) + 1);
        levels[face][std::size_t(n)] = l;
    }
    /// A shader can read it with this sampler (else it reads black).
    /// `linear`: the sizes of the parts of floats (4: 32 bits, 2: 16 bits) that a linear filter can read.
    bool complete(const SamplerValues& s, bool webgl2, int linear) const;
};

struct Attachment
{
    std::shared_ptr<Texture> texture;
    int face = 0, level = 0, layer = 0;
    const Level* image() const { return texture ? texture->level(face, level) : nullptr; }
};
struct Framebuffer final : Object
{
    Attachment color[8], depth, stencil;
    /// WebGL 1 has three places of their own for depth, stencil and both: `depth` and `stencil` follow from them.
    Attachment places[3];
    unsigned drawBuffers[8] = {0x8CE0, 0, 0, 0, 0, 0, 0, 0};
    unsigned readBuffer = 0x8CE0;
    unsigned status(bool webgl2) const;
};

struct Shader final : Object
{
    unsigned type = 0;
    std::string source, log;
    bool compiled = false;
    ShaderCode code;
};

struct Uniform
{
    ShaderVariable variable;
    int offset[2] = {-1, -1};  ///< in the buffers of the stages
    int slot[2] = {-1, -1};    ///< of a sampler
    int block = -1;
    bool sampler = false;
    std::vector<int> units;    ///< of a sampler
};
struct UniformBlock
{
    std::string name;
    int size = 0;
    unsigned binding = 0;
    int slot[2] = {-1, -1};
    std::vector<int> uniforms;
};
struct Program final : Object
{
    std::shared_ptr<Shader> shaders[2];  ///< vertex, fragment
    std::map<std::string, int> bound;
    bool linked = false, validated = false;
    std::string log;
    int links = 0;
    LinkedShaders code;
    std::vector<std::string> feedback;  ///< the names of transformFeedbackVaryings, for the next link
    bool feedbackSeparate = false, linkedSeparate = false;  ///< a buffer for each; `linked`: since the last link
    std::vector<Uniform> uniforms;
    std::vector<UniformBlock> blocks;
    std::vector<std::uint8_t> values[2];
    bool changed[2] = {true, true};
    std::shared_ptr<void> native;
};

struct VertexAttribute
{
    bool enabled = false, normalized = false, integer = false;
    int size = 4, stride = 0;
    unsigned type = 0x1406, divisor = 0;
    std::size_t offset = 0;
    std::shared_ptr<Buffer> buffer;
};
struct VertexArray final : Object
{
    VertexAttribute attributes[kMaxAttributes];
    std::shared_ptr<Buffer> elements;
};

struct Query final : Object
{
    unsigned target = 0;
    bool active = false, ended = false;
    double primitives = 0;  ///< of TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN
    std::shared_ptr<void> native;
};

struct StencilSide
{
    unsigned func = 0x0207, fail = 0x1E00, depthFail = 0x1E00, pass = 0x1E00;
    int ref = 0;
    unsigned mask = 0xFFFFFFFF, writeMask = 0xFFFFFFFF;
};

struct State
{
    int viewport[4] = {0, 0, 0, 0}, scissor[4] = {0, 0, 0, 0};
    bool blend = false, cull = false, depthTest = false, polygonOffset = false, scissorTest = false, stencilTest = false;
    bool alphaToCoverage = false, sampleCoverage = false, dither = true, rasterizerDiscard = false, primitiveRestart = false;
    float clearColor[4] = {0, 0, 0, 0}, clearDepth = 1;
    int clearStencil = 0;
    bool colorMask[4] = {true, true, true, true}, depthMask = true;
    unsigned depthFunc = 0x0201, cullFace = 0x0405, frontFace = 0x0901;
    float depthNear = 0, depthFar = 1, offsetFactor = 0, offsetUnits = 0;
    float blendColor[4] = {0, 0, 0, 0};
    unsigned blendEquation[2] = {0x8006, 0x8006}, blendSource[2] = {1, 1}, blendTarget[2] = {0, 0};  ///< color, alpha
    StencilSide stencil[2];  ///< front, back
};

struct DrawCall
{
    unsigned mode = 4;
    int first = 0, count = 0, instances = 1;
    bool indexed = false;
    unsigned indexType = 0;
    std::size_t indexOffset = 0;
    const State* state = nullptr;
    const VertexArray* vertices = nullptr;
    /// The values of the attributes without an array: 4 numbers each, of the type (FLOAT, INT, UNSIGNED_INT).
    const float (*constants)[4] = nullptr;
    const unsigned* constantTypes = nullptr;
    Program* program = nullptr;
    const Framebuffer* framebuffer = nullptr;  ///< null: the canvas
    struct Image
    {
        Texture* texture = nullptr;  ///< null: black
        const SamplerValues* sampler = nullptr;
        unsigned type = 0;           ///< of the sampler in the shader
    };
    Image images[2][kMaxSamplers];
    struct Block
    {
        Buffer* buffer = nullptr;
        std::size_t offset = 0, size = 0;
    };
    Block blocks[2][16];
    /// Not null: gets the numbers of the transform feedback for each vertex, one vertex after the other.
    std::vector<std::uint8_t>* feedback = nullptr;
};

struct ClearCall
{
    const State* state = nullptr;
    const Framebuffer* framebuffer = nullptr;
    bool color = false, depth = false, stencil = false;
    int only = -1;      ///< one color buffer (clearBuffer)
    char kind = 'f';
    float values[4] = {};
    std::uint32_t integers[4] = {};
    float depthValue = 1;
    int stencilValue = 0;
};

class Renderer
{
public:
    virtual ~Renderer() = default;
    virtual bool lost() = 0;
    virtual bool hardware() = 0;
    /// The buffers of the canvas, cleared.
    virtual bool resize(int width, int height, bool alpha, bool antialias) = 0;
    virtual int samples() = 0;     ///< of the canvas
    virtual int maxSamples() = 0;

    /// Texels of the format of the level (rows without padding); null: zero.
    virtual void upload(Texture& t, int face, int level, int x, int y, int z, int w, int h, int d, const std::uint8_t* texels) = 0;
    virtual void generateMipmap(Texture& t) = 0;
    /// The part of an attachment (null: of the canvas) as rows of its store. `format` gets the format.
    virtual std::vector<std::uint8_t> read(const Attachment* from, int x, int y, int w, int h, const Format*& format) = 0;
    /// False: it cannot copy so (the caller reads and uploads).
    virtual bool copy(const Attachment* from, int x, int y, Texture& to, int face, int level, int toX, int toY, int toZ, int w, int h) = 0;

    virtual void clear(const ClearCall& call) = 0;
    /// False with a text in `log`: the system does not take the shaders.
    virtual bool link(Program& program, std::string& log) = 0;
    virtual void draw(const DrawCall& call) = 0;
    struct Blit
    {
        const Attachment* from = nullptr;    ///< null: the canvas
        const Framebuffer* to = nullptr;
        int source[4], target[4];            ///< x0, y0, x1, y1
        bool color = false, depth = false, stencil = false, linear = false;
        const State* state = nullptr;
        const Attachment* fromDepth = nullptr;
        bool fromCanvas = false;
    };
    virtual void blit(const Blit& call) = 0;

    virtual void beginQuery(Query& q) = 0;
    virtual void endQuery(Query& q) = 0;
    /// -1: not known yet; else 0 or 1.
    virtual int queryResult(Query& q, bool wait) = 0;
    virtual void finish() = 0;

    /// The canvas as a picture. `premultiplied`: its colors have the alpha in them already.
    virtual std::shared_ptr<platform::Image> snapshot(bool premultiplied) = 0;
};

}  // namespace webkit::webgl
