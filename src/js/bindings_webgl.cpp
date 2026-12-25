// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// WebGL 1 and 2 for <canvas> (WEBKIT_WITH_WEBGL): the interfaces of the page, their state, and the checks of each call.
// A Renderer of the platform (webgl/renderer.hpp) gets only calls that passed them. The interfaces come into the page at
// their first use: most pages never have them.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>

#include "dom/rare.hpp"
#include "js/bindings_internal.hpp"
#include "page/fingerprint.hpp"
#include "page/image_resource.hpp"
#include "webgl/constants.hpp"
#include "webgl/renderer.hpp"
#include "webkit/platform.hpp"

namespace webkit {

using namespace webgl;

namespace {

const char kGLKey = 0, kLocationKey = 0;
/// The kinds of the objects of a context: each has a key, an interface and a create function.
enum Kind { kBuffer, kFramebuffer, kProgram, kRenderbuffer, kShader, kTexture, kVertexArray, kQuery, kSampler, kSync, kFeedback, kKinds };
const char kKeys[kKinds] = {};
const char* const kNames[kKinds] = {"WebGLBuffer", "WebGLFramebuffer", "WebGLProgram", "WebGLRenderbuffer", "WebGLShader", "WebGLTexture",
                                    "WebGLVertexArrayObject", "WebGLQuery", "WebGLSampler", "WebGLSync", "WebGLTransformFeedback"};

struct Plain final : webgl::Object
{
};
template <class T>
struct KindOf;
template <> struct KindOf<Buffer> { static constexpr Kind value = kBuffer; };
template <> struct KindOf<Framebuffer> { static constexpr Kind value = kFramebuffer; };
template <> struct KindOf<Program> { static constexpr Kind value = kProgram; };
template <> struct KindOf<Shader> { static constexpr Kind value = kShader; };
template <> struct KindOf<Texture> { static constexpr Kind value = kTexture; };
template <> struct KindOf<VertexArray> { static constexpr Kind value = kVertexArray; };
template <> struct KindOf<Query> { static constexpr Kind value = kQuery; };
template <> struct KindOf<Sampler> { static constexpr Kind value = kSampler; };

/// What the object of the page holds.
struct Handle
{
    std::shared_ptr<webgl::Object> object;
    const void* owner = nullptr;
    int generation = 0;  ///< of the context: a restored one knows no object from before
};
void finalizeHandle(void* p)
{
    auto* h = static_cast<Handle*>(p);
    h->object->wrapper = nullptr;
    delete h;
}

struct Location
{
    std::weak_ptr<Program> program;
    int links = 0, uniform = 0, element = 0;
};

constexpr int kUnits = 2 * kMaxSamplers;
constexpr int kMaxTexture = 8192;
constexpr int kBindings = 24;  ///< of uniform buffers

int texture2DTarget(unsigned target)
{
    return target == GL_TEXTURE_2D ? 0 : target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? int(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : -1;
}
int bindingPlace(unsigned target)
{
    return target == GL_TEXTURE_2D ? 0 : target == GL_TEXTURE_CUBE_MAP ? 1 : target == GL_TEXTURE_3D ? 2 : target == GL_TEXTURE_2D_ARRAY ? 3 : -1;
}

}  // namespace

/// A WebGLRenderingContext or a WebGL2RenderingContext.
struct WebGLContext
{
    using Impl = Bindings::Impl;
    Impl* impl = nullptr;
    std::shared_ptr<bool> alive;
    Ref<Node> element;
    std::shared_ptr<Renderer> renderer;
    bool v2 = false;
    int width = 0, height = 0;
    struct
    {
        bool alpha = true, depth = true, stencil = false, antialias = true, premultipliedAlpha = true, preserveDrawingBuffer = false;
    } attributes;
    bool listed = false, shown = false, lost = false, restorable = false;
    const void* identity = nullptr;  ///< the cell of the object of the page
    const void* wrapperOf() const { return identity; }
    std::deque<unsigned> errors;
    std::set<std::string> extensions;  ///< that the page asked for

    int generation = 0;
    State state;
    std::shared_ptr<Buffer> arrayBuffer, copyRead, copyWrite, pixelPack, pixelUnpack, uniformBuffer, feedbackBuffer;
    struct Range
    {
        std::shared_ptr<Buffer> buffer;
        std::size_t offset = 0, size = 0;
    };
    Range uniformBuffers[kBindings];
    struct Feedback final : webgl::Object
    {
        Range buffers[4];
        bool active = false, paused = false;
        unsigned mode = 0;
        std::size_t vertices = 0;  ///< written since its begin
        std::shared_ptr<Program> program;
    };
    std::shared_ptr<Feedback> standardFeedback = std::make_shared<Feedback>(), feedback = standardFeedback;
    bool writes() const { return feedback->active && !feedback->paused; }
    void endFeedback()
    {
        if (!feedback->active)
            return;
        feedback->active = feedback->paused = false;
        --feedback->program->uses;
        release(*feedback->program);
        feedback->program.reset();
    }
    /// The bytes for a vertex in the buffer `i` of the transform feedback of a program; 0: it writes nothing there.
    static std::size_t feedbackStride(const Program& p, int i)
    {
        std::size_t n = 0;
        for (std::size_t k = 0; k < p.code.feedback.size(); ++k)
            if (p.linkedSeparate ? int(k) == i : i == 0)
                n += std::size_t(p.code.feedback[k].components) * 4;
        return n;
    }
    std::shared_ptr<Texture> textures[kUnits][4];
    std::shared_ptr<Sampler> samplers[kUnits];
    int unit = 0;
    std::shared_ptr<Framebuffer> drawBuffer, readBuffer;
    unsigned canvasDrawBuffer = GL_BACK, canvasReadBuffer = GL_BACK;
    std::shared_ptr<Texture> renderbuffer;
    std::shared_ptr<Program> program;
    std::shared_ptr<VertexArray> vertices = std::make_shared<VertexArray>(), standardVertices = vertices;
    std::shared_ptr<Query> queries[2];
    float constants[kMaxAttributes][4];
    unsigned constantTypes[kMaxAttributes];
    int packAlignment = 4, unpackAlignment = 4, unpackRowLength = 0, unpackSkipRows = 0, unpackSkipPixels = 0, unpackSkipImages = 0, unpackImageHeight = 0;
    int packRowLength = 0, packSkipRows = 0, packSkipPixels = 0;
    bool flipY = false, premultiply = false;
    unsigned colorSpace = GL_BROWSER_DEFAULT_WEBGL, mipmapHint = GL_DONT_CARE, derivativeHint = GL_DONT_CARE;
    float sampleCoverage = 1;
    bool sampleInvert = false;
    float lineWidth = 1;

    WebGLContext()
    {
        for (int i = 0; i < kMaxAttributes; ++i) {
            constants[i][0] = constants[i][1] = constants[i][2] = 0, constants[i][3] = 1;
            constantTypes[i] = GL_FLOAT;
        }
    }

    script::Context& ctx() { return impl->ctx; }
    Value undefined(unsigned e = 0)
    {
        if (e)
            error(e);
        return Value::undefined();
    }
    void error(unsigned e)
    {
        if (!lost && std::find(errors.begin(), errors.end(), e) == errors.end())
            errors.push_back(e);
    }
    bool has(const char* extension) const { return extensions.count(extension) != 0; }

    // --- the size of the canvas ---
    void size(int& w, int& h)
    {
        auto& e = *static_cast<Element*>(element.get());
        long a = 300, b = 150;
        if (!parseHtmlInteger(e.attribute(names::width), a) || a < 0)
            a = 300;
        if (!parseHtmlInteger(e.attribute(names::height), b) || b < 0)
            b = 150;
        w = int(std::clamp(a, 1L, long(kMaxTexture))), h = int(std::clamp(b, 1L, long(kMaxTexture)));
    }
    /// The size of the canvas changed: new buffers.
    void sync(bool force = false)
    {
        int w, h;
        size(w, h);
        if (lost || (!force && w == width && h == height))
            return;
        width = w, height = h;
        if (!renderer->resize(w, h, attributes.alpha, attributes.antialias))
            lose(false);
        shown = false;
        changed();
    }
    void changed();
    /// Before the page draws on the canvas or reads it: a picture that was shown is gone.
    void prepareCanvas()
    {
        sync();
        if (!shown || attributes.preserveDrawingBuffer)
            return;
        shown = false;
        State plain;
        ClearCall c;
        c.state = &plain;
        c.color = c.depth = c.stencil = true;
        c.values[3] = attributes.alpha ? 0.f : 1.f;
        renderer->clear(c);
    }
    void lose(bool byPage);
    void checkLost()
    {
        if (!lost && renderer->lost())
            lose(false);
    }

    // --- objects ---
    template <class T>
    Value wrap(const std::shared_ptr<T>& object, Kind kind)
    {
        if (!object)
            return Value::null();
        if (object->wrapper)
            return Value::fromIdentity(script::Type::Object, object->wrapper);
        auto* h = new Handle{object, this, generation};
        Value v = ctx().native(&kKeys[kind], h, finalizeHandle, h);
        v.setPrototype(impl->webglProtos[std::size_t(kind)]);
        object->wrapper = v.identity();
        return v;
    }
    template <class T>
    Value wrap(const std::shared_ptr<T>& object)
    {
        return wrap(object, object && KindOf<T>::value == kTexture && static_cast<const Texture*>(static_cast<const void*>(object.get()))->target == GL_RENDERBUFFER ? kRenderbuffer : KindOf<T>::value);
    }
    /// The object of an argument. Null for null; `ok` is false for an object of another context.
    std::shared_ptr<webgl::Object> object(const Value& v, Kind kind, bool& ok)
    {
        if (v.isNullish())
            return nullptr;
        auto* h = static_cast<Handle*>(v.nativeHandle(&kKeys[kind]));
        if (!h)
            impl->throwType(std::string("The value is not of type '") + kNames[kind] + "'.");
        if (h->owner != this || h->generation != generation) {
            error(GL_INVALID_OPERATION);
            ok = false;
            return nullptr;
        }
        return h->object;
    }
    template <class T>
    std::shared_ptr<T> object(const Value& v, bool& ok, Kind kind = KindOf<T>::value)
    {
        return std::static_pointer_cast<T>(object(v, kind, ok));
    }
    /// An object that must be there and not deleted; else an error of the context.
    template <class T>
    std::shared_ptr<T> needed(const Value& v, Kind kind = KindOf<T>::value)
    {
        bool ok = true;
        if (v.isNullish())
            impl->throwType(std::string("The value is not of type '") + kNames[kind] + "'.");
        std::shared_ptr<T> o = object<T>(v, ok, kind);
        if (o && o->gone()) {
            error(GL_INVALID_VALUE);
            return nullptr;
        }
        return o;
    }
    /// A name of a variable from the page. False: an error was set.
    bool nameAllowed(const std::string& name)
    {
        bool ok = name.size() <= (v2 ? 1024u : 256u);
        for (const char c : name)
            ok = ok && ((c >= 32 && c < 127 && !std::strchr("\"$`@\\'", c)) || (c >= 9 && c <= 13));
        if (!ok)
            error(GL_INVALID_VALUE);
        return ok;
    }
    static bool reserved(const std::string& name) { return name.compare(0, 6, "webgl_") == 0 || name.compare(0, 7, "_webgl_") == 0; }
    /// A deleted program that nothing uses lets go of its shaders.
    static void release(Program& p)
    {
        if (p.gone())
            for (auto& s : p.shaders)
                if (s) {
                    --s->uses;
                    s.reset();
                }
    }
    void restore();

    Value typed(const char* type, const void* data, std::size_t bytes)
    {
        Value buffer = ctx().newArrayBuffer(bytes);
        if (bytes)
            std::memcpy(buffer.bytes().data, data, bytes);
        return impl->global.get(type).construct({buffer});
    }

    /// Numbers of a Float32Array, an Int32Array, a Uint32Array or a list.
    template <class T>
    bool numbers(const Value& v, std::vector<T>& out)
    {
        if (!v.isObject())
            return false;
        const char* const type = std::is_same_v<T, float> ? "Float32Array" : std::is_same_v<T, std::int32_t> ? "Int32Array" : "Uint32Array";
        if (v.isTypedArray()) {
            Value& proto = impl->webglArrays[std::is_same_v<T, float> ? 0 : std::is_same_v<T, std::int32_t> ? 1 : 2];
            if (!proto.isObject())
                proto = impl->global.get(type).get("prototype");
            if (v.prototype().identity() == proto.identity()) {
                const Value::Bytes b = v.bytes();
                out.resize(b.size / sizeof(T));
                if (!out.empty())
                    std::memcpy(out.data(), b.data, out.size() * sizeof(T));
                return true;
            }
        }
        const std::uint32_t n = std::uint32_t(std::clamp(v.get("length").toDouble(), 0.0, 4e6));
        out.resize(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            const double d = v.get(i).toDouble();
            if constexpr (std::is_same_v<T, float>)
                out[i] = float(d);
            else
                out[i] = std::isfinite(d) ? T(std::int64_t(d)) : T(0);
        }
        return true;
    }

    // --- buffers ---
    std::shared_ptr<Buffer>* bufferPlace(unsigned target)
    {
        if (target == GL_ARRAY_BUFFER) return &arrayBuffer;
        if (target == GL_ELEMENT_ARRAY_BUFFER) return &vertices->elements;
        if (!v2) return nullptr;
        switch (target) {
        case GL_COPY_READ_BUFFER: return &copyRead;
        case GL_COPY_WRITE_BUFFER: return &copyWrite;
        case GL_PIXEL_PACK_BUFFER: return &pixelPack;
        case GL_PIXEL_UNPACK_BUFFER: return &pixelUnpack;
        case GL_UNIFORM_BUFFER: return &uniformBuffer;
        case GL_TRANSFORM_FEEDBACK_BUFFER: return &feedbackBuffer;
        default: return nullptr;
        }
    }
    std::shared_ptr<Buffer> boundBuffer(unsigned target)
    {
        std::shared_ptr<Buffer>* place = bufferPlace(target);
        if (!place)
            error(GL_INVALID_ENUM);
        else if (!*place)
            error(GL_INVALID_OPERATION);
        return place ? *place : nullptr;
    }

    // --- framebuffers ---
    std::shared_ptr<Framebuffer>* framebufferPlace(unsigned target)
    {
        if (target == GL_FRAMEBUFFER || (v2 && target == GL_DRAW_FRAMEBUFFER)) return &drawBuffer;
        if (v2 && target == GL_READ_FRAMEBUFFER) return &readBuffer;
        error(GL_INVALID_ENUM);
        return nullptr;
    }
    bool complete(const std::shared_ptr<Framebuffer>& f)
    {
        if (!f || f->status(v2) == GL_FRAMEBUFFER_COMPLETE)
            return true;
        error(GL_INVALID_FRAMEBUFFER_OPERATION);
        return false;
    }
    /// The attachment that readPixels and the copies read; null is the canvas. False: an error was set.
    bool readSource(const Attachment*& a, const Format*& format, int& w, int& h)
    {
        a = nullptr;
        const std::shared_ptr<Framebuffer>& f = v2 ? readBuffer : drawBuffer;
        if (!complete(f))
            return false;
        if (!f) {
            if (v2 && canvasReadBuffer == GL_NONE)
                return error(GL_INVALID_OPERATION), false;
            prepareCanvas();
            format = formatOf(attributes.alpha ? GL_RGBA8 : GL_RGB8);
            w = width, h = height;
            return true;
        }
        const unsigned from = v2 ? f->readBuffer : unsigned(GL_COLOR_ATTACHMENT0);
        a = from >= GL_COLOR_ATTACHMENT0 && from <= GL_COLOR_ATTACHMENT7 ? &f->color[from - GL_COLOR_ATTACHMENT0] : nullptr;
        if (!a || !a->image() || a->image()->format->kind == 'd')
            return error(GL_INVALID_OPERATION), false;
        if (a->texture->samples)
            return error(GL_INVALID_OPERATION), false;
        format = a->image()->format;
        w = a->image()->width, h = a->image()->height;
        return true;
    }

    // --- textures ---
    std::shared_ptr<Texture> boundTexture(unsigned target, bool faces = false)
    {
        int place = bindingPlace(target);
        if (faces && target != GL_TEXTURE_2D)
            place = target == GL_TEXTURE_CUBE_MAP ? -1 : target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? 1 : place;
        if (place < 0 || (!v2 && place > 1))
            return error(GL_INVALID_ENUM), nullptr;
        if (!textures[unit][place])
            error(GL_INVALID_OPERATION);
        return textures[unit][place];
    }
    /// The pixels of an image, a canvas, a video or an ImageData. False: the value is none of them.
    bool domPixels(const Value& v, std::vector<std::uint8_t>& rgba, int& w, int& h)
    {
        if (!v.isObject())
            return false;
        if (const Value pixels = v.get("__pixels"); pixels.isObject())
            return domPixels(pixels, rgba, w, h);  // (an ImageBitmap of an ImageData)
        const Value bitmap = v.get("__bitmap");
        if (!impl->elementOf(v) && !bitmap.isObject()) {
            const Value data = v.get("data");
            if (!data.isTypedArray())
                return false;
            w = v.get("width").toInt(), h = v.get("height").toInt();
            const Value::Bytes b = data.bytes();
            if (w <= 0 || h <= 0 || b.size < std::size_t(w) * std::size_t(h) * 4)
                return false;
            rgba.assign(b.data, b.data + std::size_t(w) * std::size_t(h) * 4);
            return true;
        }
        bool ok = false;
        const std::shared_ptr<platform::Image> image = impl->canvasImage(v, ok);
        if (!ok)
            return false;
        if (impl->foreignImage)
            impl->throwDom("SecurityError", "The image is of another origin, and its server does not allow this one to read it.");
        w = image ? image->width : 0, h = image ? image->height : 0;
        if (Element* e = impl->elementOf(v); !image && e->hasTag(names::canvas)) {
            // (A canvas that nothing drew on.)
            w = std::max(v.get("width").toInt(), 0), h = std::max(v.get("height").toInt(), 0);
            rgba.assign(std::size_t(w) * std::size_t(h) * 4, 0);
            return true;
        }
        if (w <= 0 || h <= 0)
            return true;
        if (image->straightPixels(rgba))
            return true;
        const std::unique_ptr<platform::Canvas> canvas = impl->host.platform().createCanvas(w, h);
        rgba.assign(std::size_t(w) * std::size_t(h) * 4, 0);
        if (canvas) {
            canvas->image(*image, 0, 0, float(w), float(h), 0, 0, float(w), float(h), platform::CanvasState());
            canvas->read(0, 0, w, h, rgba.data());
        }
        return true;
    }

    struct Upload
    {
        int level = 0, x = 0, y = 0, z = 0, w = 0, h = 0, d = 1;
        unsigned internal = 0, format = 0, type = 0;
        bool sub = false, volume = false;
    };
    bool typeAllowed(unsigned type)
    {
        if (v2)
            return type != 0x8D61;
        switch (type) {
        case GL_UNSIGNED_BYTE: case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return true;
        case GL_FLOAT: return has("OES_texture_float");
        case 0x8D61: return has("OES_texture_half_float");
        case GL_UNSIGNED_SHORT: case GL_UNSIGNED_INT: case GL_UNSIGNED_INT_24_8: return has("WEBGL_depth_texture");
        default: return false;
        }
    }
    bool formatAllowed(unsigned format)
    {
        if (v2)
            return true;
        switch (format) {
        case GL_ALPHA: case GL_RGB: case GL_RGBA: case GL_LUMINANCE: case GL_LUMINANCE_ALPHA: return true;
        case GL_SRGB: case 0x8C42: return has("EXT_sRGB");
        case GL_DEPTH_COMPONENT: case GL_DEPTH_STENCIL: return has("WEBGL_depth_texture");
        default: return false;
        }
    }
    /// Is the array of the page one for the type?
    static bool arrayFits(const Value& v, unsigned type)
    {
        const std::string name = v.isTypedArray() ? v.get("constructor").get("name").toString() : std::string();
        switch (type) {
        case GL_UNSIGNED_BYTE: return name == "Uint8Array" || name == "Uint8ClampedArray";
        case GL_BYTE: return name == "Int8Array";
        case GL_SHORT: return name == "Int16Array";
        case GL_INT: return name == "Int32Array";
        case GL_FLOAT: return name == "Float32Array";
        case GL_UNSIGNED_SHORT: case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: case GL_HALF_FLOAT: case 0x8D61: return name == "Uint16Array";
        case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return false;
        default: return name == "Uint32Array";
        }
    }
    const Format* imageFormat(const Upload& u)
    {
        if (!pixelBytes(u.format, u.type) || !typeAllowed(u.type) || !formatAllowed(u.format)) {
            const bool known = formatAllowed(u.format) && typeAllowed(u.type);
            error(known ? GL_INVALID_OPERATION : GL_INVALID_ENUM);
            return nullptr;
        }
        const Format* f = v2 ? formatOf(u.internal) : nullptr;
        if (f && (f->format != u.format || f->block))
            f = nullptr;
        else if (!f && u.internal == u.format)
            f = unsizedFormat(u.format, u.type);
        if (f && !v2 && ((f->kind == 'd' && !has("WEBGL_depth_texture")) || ((u.format == GL_SRGB || u.format == 0x8C42) && !has("EXT_sRGB"))))
            return error(GL_INVALID_ENUM), nullptr;
        if (!f)
            error(!v2 && u.internal != u.format ? GL_INVALID_OPERATION : formatOf(u.internal) || unsizedFormat(u.internal, GL_UNSIGNED_BYTE) ? GL_INVALID_OPERATION : GL_INVALID_VALUE);
        return f;
    }
    /// Is the image `level` of w x h x d valid for the target?
    bool sizeAllowed(unsigned target, int level, int w, int h, int d, bool volume, bool sub = false)
    {
        if (level < 0 || level > 13 || w < 0 || h < 0 || d < 0 || w > (kMaxTexture >> level) || h > (kMaxTexture >> level) || d > 2048 ||
            (volume && target == GL_TEXTURE_3D && (w > 2048 || h > 2048)) || (target != GL_TEXTURE_2D && !volume && !sub && w != h))
            return error(GL_INVALID_VALUE), false;
        const auto power = [](int v) { return (v & (v - 1)) == 0; };
        if (!v2 && !sub && level > 0 && !(power(w) && power(h)))
            return error(GL_INVALID_VALUE), false;
        return true;
    }
    /// texImage and texSubImage: `pixels` in the layout of the pixelStorei values; null: no pixels.
    void uploadImage(unsigned target, const Upload& u, const std::uint8_t* pixels, std::size_t size, bool dom)
    {
        const std::shared_ptr<Texture> t = boundTexture(target, true);
        if (!t)
            return;
        const int face = std::max(texture2DTarget(target), 0);
        if (u.sub && u.level >= 0 && u.level <= 13 && !t->level(face, u.level))
            return error(GL_INVALID_OPERATION);
        if (!sizeAllowed(target, u.level, u.w, u.h, u.d, u.volume, u.sub))
            return;
        const Format* f;
        if (u.sub) {
            const Level* l = t->level(face, u.level);
            if (!l)
                return error(GL_INVALID_OPERATION);
            f = l->format;
            if (u.x < 0 || u.y < 0 || u.z < 0 || u.x + u.w > l->width || u.y + u.h > l->height || u.z + u.d > l->depth)
                return error(GL_INVALID_VALUE);
            if (!typeAllowed(u.type) || !formatAllowed(u.format))
                return error(GL_INVALID_ENUM);
            if (!pixelBytes(u.format, u.type) || (!v2 && f->kind == 'd'))
                return error(GL_INVALID_OPERATION);
            if (f->block || f->format != u.format || (!v2 && l->type && l->type != u.type))
                return error(GL_INVALID_OPERATION);
        } else {
            if (t->immutableLevels)
                return error(GL_INVALID_OPERATION);
            f = imageFormat(u);
            if (!f)
                return;
            if (f->kind == 'd' && target != GL_TEXTURE_2D && target != GL_TEXTURE_2D_ARRAY && target < GL_TEXTURE_CUBE_MAP_POSITIVE_X)
                return error(GL_INVALID_OPERATION);
            if (!v2 && f->kind == 'd' && (target != GL_TEXTURE_2D || u.level || pixels))
                return error(GL_INVALID_OPERATION);
        }
        const int bytes = pixelBytes(u.format, u.type);
        const bool plain = !dom;
        const std::size_t rowPixels = std::size_t(plain && v2 && unpackRowLength ? unpackRowLength : u.w), align = std::size_t(plain ? unpackAlignment : 1);
        const std::size_t pitch = (rowPixels * std::size_t(bytes) + align - 1) / align * align;
        const std::size_t rows = std::size_t(plain && v2 && unpackImageHeight ? unpackImageHeight : u.h);
        const std::size_t start = plain && v2 ? std::size_t(unpackSkipImages) * pitch * rows + std::size_t(unpackSkipRows) * pitch + std::size_t(unpackSkipPixels) * std::size_t(bytes) : 0;
        const bool any = u.w > 0 && u.h > 0 && u.d > 0;
        if (pixels && any) {
            const std::size_t end = start + (std::size_t(u.d - 1) * rows + std::size_t(u.h - 1)) * pitch + std::size_t(u.w) * std::size_t(bytes);
            if (end > size)
                return error(GL_INVALID_OPERATION);
        }
        if (!u.sub)
            t->setLevel(face, u.level, Level{u.w, u.h, u.d, f, u.type});
        if (!any)
            return;
        if (!pixels) {
            if (!u.sub)
                renderer->upload(*t, face, u.level, 0, 0, 0, u.w, u.h, u.d, nullptr);
            return;
        }
        const std::size_t outPitch = std::size_t(u.w) * std::size_t(f->bytes);
        std::vector<std::uint8_t> texels(outPitch * std::size_t(u.h) * std::size_t(u.d));
        const bool multiply = plain && premultiply && f->kind == 'f' && (u.format == GL_RGBA || u.format == GL_LUMINANCE_ALPHA || u.format == 0x8C42);
        for (int z = 0; z < u.d; ++z)
            for (int y = 0; y < u.h; ++y) {
                const std::uint8_t* row = pixels + start + (std::size_t(z) * rows + std::size_t(y)) * pitch;
                const int at = plain && flipY && !u.volume ? u.h - 1 - y : y;
                unpackRow(row, u.format, u.type, *f, u.w, multiply, &texels[(std::size_t(z) * std::size_t(u.h) + std::size_t(at)) * outPitch]);
            }
        renderer->upload(*t, face, u.level, u.x, u.y, u.z, u.w, u.h, u.d, texels.data());
    }
    /// The last argument of texImage: null, bytes, an offset into the unpack buffer, or an object of the document.
    Value uploadFrom(CallInfo& c, unsigned target, Upload u, std::size_t at)
    {
        const Value& v = c.arg(at);
        if (v2 && pixelUnpack && !v.isObject()) {
            if (v.isNullish())
                return undefined(GL_INVALID_OPERATION);
            const double offset = v.toDouble();
            if (!(offset >= 0) || offset > double(pixelUnpack->data.size()))
                return undefined(offset < 0 ? GL_INVALID_VALUE : GL_INVALID_OPERATION);
            uploadImage(target, u, pixelUnpack->data.data() + std::size_t(offset), pixelUnpack->data.size() - std::size_t(offset), false);
            return undefined();
        }
        if (v.isNullish()) {
            if (u.sub)
                return undefined(GL_INVALID_VALUE);
            uploadImage(target, u, nullptr, 0, false);
            return undefined();
        }
        if (v.isTypedArray() || v.isDataView()) {
            Value::Bytes b = v.bytes();
            if (pixelBytes(u.format, u.type) && typeAllowed(u.type) && formatAllowed(u.format) && !arrayFits(v, u.type))
                return undefined(GL_INVALID_OPERATION);
            if (!c.arg(at + 1).isUndefined()) {
                const std::size_t offset = std::size_t(std::max(c.arg(at + 1).toDouble(), 0.0)) * elementBytes(v);
                if (offset > b.size)
                    return undefined(GL_INVALID_VALUE);
                b.data += offset, b.size -= offset;
            }
            uploadImage(target, u, b.data, b.size, false);
            return undefined();
        }
        return uploadDom(target, u, v);
    }
    Value uploadDom(unsigned target, Upload u, const Value& v)
    {
        std::vector<std::uint8_t> rgba;
        int w = 0, h = 0;
        if (!domPixels(v, rgba, w, h))
            impl->throwType("The value is not of type '(ArrayBufferView or ImageData or HTMLImageElement or HTMLCanvasElement or HTMLVideoElement)'.");
        if (w <= 0 || h <= 0)
            return undefined(GL_INVALID_VALUE);
        if (u.w < 0)
            u.w = w, u.h = h;
        const int skipX = v2 ? unpackSkipPixels : 0, depth = std::max(u.d, 1), rows = v2 && unpackImageHeight ? unpackImageHeight : u.h;
        const int skipY = v2 ? unpackSkipRows + (u.volume ? unpackSkipImages * rows : 0) : 0;
        if (skipX + u.w > w || (long long)skipY + (long long)rows * (depth - 1) + u.h > h)
            return undefined(GL_INVALID_OPERATION);
        const int bytes = pixelBytes(u.format, u.type);
        if (!bytes || !typeAllowed(u.type) || !formatAllowed(u.format)) {
            uploadImage(target, u, nullptr, 0, true);  // (it sets the error)
            return undefined();
        }
        // The premultiply and the turn are for the whole picture, and before a format without an alpha.
        // (An ImageBitmap has what its options said.)
        const bool own = v.get("__bitmap").isObject(), turn = flipY && !own;
        if (own ? v.get("__premultiplied").toBool() : premultiply)
            for (std::size_t i = 0; i + 3 < rgba.size(); i += 4)
                for (std::size_t k = 0; k < 3; ++k)
                    rgba[i + k] = std::uint8_t((unsigned(rgba[i + k]) * rgba[i + 3] + 127) / 255);
        const Format& stored = *formatOf(GL_RGBA8);
        const unsigned format = u.format == GL_SRGB ? unsigned(GL_RGB) : u.format == 0x8C42 ? unsigned(GL_RGBA) : u.format;
        const std::size_t pitch = std::size_t(u.w) * std::size_t(bytes);
        std::vector<std::uint8_t> converted(pitch * std::size_t(u.h) * std::size_t(depth));
        for (int z = 0; z < depth; ++z)
            for (int y = 0; y < u.h; ++y) {
                const int from = skipY + z * rows + y, row = turn ? h - 1 - from : from;
                std::uint8_t* to = &converted[(std::size_t(z) * std::size_t(u.h) + std::size_t(y)) * pitch];
                const std::uint8_t* in = &rgba[(std::size_t(row) * std::size_t(w) + std::size_t(skipX)) * 4];
                if (format == GL_RGBA_INTEGER || format == GL_RGB_INTEGER || format == GL_RG_INTEGER || format == GL_RED_INTEGER) {
                    if (u.type != GL_UNSIGNED_BYTE)
                        return undefined(GL_INVALID_OPERATION);
                    for (int x = 0; x < u.w; ++x)
                        std::memcpy(to + x * bytes, in + x * 4, std::size_t(bytes));
                } else if (!packRow(in, stored, format, u.type, u.w, to)) {
                    return undefined(GL_INVALID_OPERATION);
                }
            }
        uploadImage(target, u, converted.data(), converted.size(), true);
        return undefined();
    }
    static std::size_t elementBytes(const Value& v)
    {
        return v.isDataView() ? 1 : std::size_t(std::max(1, v.get("BYTES_PER_ELEMENT").toInt()));
    }
    /// A part of a typed array: from element `offset`, `length` elements (0: the rest).
    bool part(const Value& v, const Value& offset, const Value& length, Value::Bytes& b)
    {
        b = v.bytes();
        const std::size_t one = elementBytes(v);
        const double from = offset.isUndefined() ? 0 : offset.toDouble(), count = length.isUndefined() ? 0 : length.toDouble();
        if (!(from >= 0) || !(count >= 0) || from * double(one) > double(b.size) || (from + count) * double(one) > double(b.size))
            return error(GL_INVALID_VALUE), false;
        b.data += std::size_t(from) * one;
        b.size = count > 0 ? std::size_t(count) * one : b.size - std::size_t(from) * one;
        return true;
    }

    /// The blocks of an upload: from the view that is argument `at`, or from the buffer for uploads (a size and an offset).
    bool blocksOf(CallInfo& c, std::size_t at, Value::Bytes& b)
    {
        const Value v = c.arg(at);
        if (v2 && !v.isObject()) {
            const double size = v.toDouble(), offset = c.arg(at + 1).toDouble();
            if (!pixelUnpack)
                return error(GL_INVALID_OPERATION), false;
            if (!(size >= 0) || !(offset >= 0) || size + offset > double(pixelUnpack->data.size()))
                return error(size < 0 || offset < 0 ? GL_INVALID_VALUE : GL_INVALID_OPERATION), false;
            b.data = pixelUnpack->data.data() + std::size_t(offset);
            b.size = std::size_t(size);
            return true;
        }
        if (!v.isTypedArray() && !v.isDataView())
            impl->throwType("The value is not of type 'ArrayBufferView'.");
        if (v2 && pixelUnpack)
            return error(GL_INVALID_OPERATION), false;
        return part(v, v2 ? c.arg(at + 1) : Value::undefined(), v2 ? c.arg(at + 2) : Value::undefined(), b);
    }

    bool blocksAllowed(unsigned internal) const { return has(internal < 0x8000 + 0x400 ? "WEBGL_compressed_texture_s3tc" : "WEBGL_compressed_texture_s3tc_srgb"); }
    void uploadCompressed(unsigned target, Upload u, const Value::Bytes& b)
    {
        const std::shared_ptr<Texture> t = boundTexture(target, true);
        if (!t)
            return;
        const Format* f = formatOf(u.internal);
        if (!f || !f->block || !blocksAllowed(u.internal))
            return error(GL_INVALID_ENUM);
        if (!sizeAllowed(target, u.level, u.w, u.h, u.d, u.volume, u.sub))
            return;
        const int face = std::max(texture2DTarget(target), 0);
        const std::size_t need = std::size_t((u.w + 3) / 4) * std::size_t((u.h + 3) / 4) * std::size_t(u.d) * std::size_t(f->bytes);
        if (b.size != need)
            return error(GL_INVALID_VALUE);
        if (u.sub) {
            const Level* l = t->level(face, u.level);
            if (!l || l->format != f || u.x % 4 || u.y % 4 || (u.w % 4 && u.x + u.w != l->width) || (u.h % 4 && u.y + u.h != l->height))
                return error(GL_INVALID_OPERATION);
            if (u.x < 0 || u.y < 0 || u.z < 0 || u.x + u.w > l->width || u.y + u.h > l->height || u.z + u.d > l->depth)
                return error(GL_INVALID_VALUE);
        } else {
            const auto whole = [&](int v) { return ((long long)v << u.level) % 4 == 0; };
            if (t->immutableLevels || !whole(u.w) || !whole(u.h))
                return error(GL_INVALID_OPERATION);
            t->setLevel(face, u.level, Level{u.w, u.h, u.d, f});
        }
        if (need)
            renderer->upload(*t, face, u.level, u.x, u.y, u.z, u.w, u.h, u.d, b.data);
    }

    /// copyTexImage and copyTexSubImage.
    void copyImage(unsigned target, Upload u, int x, int y)
    {
        const std::shared_ptr<Texture> t = boundTexture(target, true);
        const Attachment* from = nullptr;
        const Format* source = nullptr;
        int sw = 0, sh = 0;
        if (!t || !sizeAllowed(target, u.level, u.w, u.h, 1, u.volume, u.sub) || !readSource(from, source, sw, sh))
            return;
        const int face = std::max(texture2DTarget(target), 0);
        if (from && from->texture == t && from->level == u.level && from->face == face && (!u.volume || from->layer == u.z))
            return error(GL_INVALID_OPERATION);
        if (u.sub) {
            const Level* l = t->level(face, u.level);
            if (!l)
                return error(GL_INVALID_OPERATION);
            if (u.x < 0 || u.y < 0 || u.z < 0 || u.x + u.w > l->width || u.y + u.h > l->height || u.z >= std::max(l->depth, 1))
                return error(GL_INVALID_VALUE);
            if (l->format->kind != source->kind || l->format->block || (partsOf(*l->format) & ~partsOf(*source)))
                return error(GL_INVALID_OPERATION);
        } else {
            if (t->immutableLevels)
                return error(GL_INVALID_OPERATION);
            const Format* f = v2 ? formatOf(u.internal) : nullptr;
            if (!f && (formatAllowed(u.internal) || v2))
                f = unsizedFormat(u.internal, source->bytes == 16 ? GL_FLOAT : source->bytes == 8 ? GL_HALF_FLOAT : GL_UNSIGNED_BYTE);
            if (!f)
                return error(GL_INVALID_ENUM);
            if (f->kind != source->kind || f->block || (partsOf(*f) & ~partsOf(*source)))
                return error(GL_INVALID_OPERATION);
            t->setLevel(face, u.level, Level{u.w, u.h, 1, f});
            if (u.w > 0 && u.h > 0)
                renderer->upload(*t, face, u.level, 0, 0, 0, u.w, u.h, 1, nullptr);
        }
        // Only what is inside the source.
        const int x0 = std::max(x, 0), y0 = std::max(y, 0), x1 = int(std::min<long long>((long long)x + u.w, sw)), y1 = int(std::min<long long>((long long)y + u.h, sh));
        if (x1 <= x0 || y1 <= y0)
            return;
        const int w = x1 - x0, h = y1 - y0, tx = u.x + x0 - x, ty = u.y + y0 - y;
        if (renderer->copy(from, x0, y0, *t, face, u.level, tx, ty, u.z, w, h))
            return;
        const Format* stored = nullptr;
        const std::vector<std::uint8_t> in = renderer->read(from, x0, y0, w, h, stored);
        const Format& to = *t->level(face, u.level)->format;
        if (in.empty() || to.kind != 'f')
            return;
        std::vector<std::uint8_t> row(std::size_t(w) * 16), out(std::size_t(w) * std::size_t(h) * std::size_t(to.bytes));
        for (int i = 0; i < h; ++i) {
            const unsigned format = to.format == GL_SRGB ? unsigned(GL_RGB) : to.format == 0x8C42 ? unsigned(GL_RGBA) : to.format;
            packRow(&in[std::size_t(i) * std::size_t(w) * std::size_t(stored->bytes)], *stored, format, GL_FLOAT, w, row.data());
            unpackRow(row.data(), format, GL_FLOAT, to, w, false, &out[std::size_t(i) * std::size_t(w) * std::size_t(to.bytes)]);
        }
        renderer->upload(*t, face, u.level, tx, ty, u.z, w, h, 1, out.data());
    }

    void texStorage(unsigned target, int levels, unsigned internal, int w, int h, int d, bool volume)
    {
        const std::shared_ptr<Texture> t = boundTexture(target);
        const Format* f = formatOf(internal);
        if (!t)
            return;
        if ((bindingPlace(target) >= 2) != volume || !f || (f->block && !blocksAllowed(internal)))
            return error(GL_INVALID_ENUM);
        if (levels < 1 || w < 1 || h < 1 || d < 1 || w > kMaxTexture || h > kMaxTexture || d > 2048)
            return error(GL_INVALID_VALUE);
        int most = 1;
        for (int m = std::max({w, h, target == GL_TEXTURE_3D ? d : 1}); m > 1; m >>= 1)
            ++most;
        if (levels > most || t->immutableLevels || (f->block && (w % 4 || h % 4)))
            return error(GL_INVALID_OPERATION);
        t->immutableLevels = levels;
        for (int face = 0; face < t->faces(); ++face) {
            t->levels[face].clear();
            for (int i = 0; i < levels; ++i)
                t->setLevel(face, i, Level{std::max(1, w >> i), std::max(1, h >> i), target == GL_TEXTURE_3D ? std::max(1, d >> i) : d, f});
        }
        t->native.reset();
        renderer->upload(*t, 0, 0, 0, 0, 0, w, h, d, nullptr);
    }

    Value parameterSet(SamplerValues& s, Texture* t, unsigned name, double value)
    {
        const unsigned e = unsigned(std::int64_t(value));
        const auto wrap = [&](unsigned& to) {
            if (e != GL_REPEAT && e != GL_CLAMP_TO_EDGE && e != GL_MIRRORED_REPEAT)
                return undefined(GL_INVALID_ENUM);
            to = e;
            return undefined();
        };
        switch (name) {
        case GL_TEXTURE_MIN_FILTER:
            if (e != GL_NEAREST && e != GL_LINEAR && (e < GL_NEAREST_MIPMAP_NEAREST || e > GL_LINEAR_MIPMAP_LINEAR))
                return undefined(GL_INVALID_ENUM);
            s.minFilter = e;
            return undefined();
        case GL_TEXTURE_MAG_FILTER:
            if (e != GL_NEAREST && e != GL_LINEAR)
                return undefined(GL_INVALID_ENUM);
            s.magFilter = e;
            return undefined();
        case GL_TEXTURE_WRAP_S: return wrap(s.wrapS);
        case GL_TEXTURE_WRAP_T: return wrap(s.wrapT);
        case 0x84FE:  // TEXTURE_MAX_ANISOTROPY_EXT
            if (!has("EXT_texture_filter_anisotropic"))
                return undefined(GL_INVALID_ENUM);
            if (!(value >= 1))
                return undefined(GL_INVALID_VALUE);
            s.anisotropy = float(std::min(value, 16.0));
            return undefined();
        default: break;
        }
        if (v2)
            switch (name) {
            case GL_TEXTURE_WRAP_R: return wrap(s.wrapR);
            case GL_TEXTURE_MIN_LOD: s.minLod = float(value); return undefined();
            case GL_TEXTURE_MAX_LOD: s.maxLod = float(value); return undefined();
            case GL_TEXTURE_COMPARE_MODE:
                if (e != GL_NONE && e != GL_COMPARE_REF_TO_TEXTURE)
                    return undefined(GL_INVALID_ENUM);
                s.compareMode = e;
                return undefined();
            case GL_TEXTURE_COMPARE_FUNC:
                if (e < GL_NEVER || e > GL_ALWAYS)
                    return undefined(GL_INVALID_ENUM);
                s.compareFunc = e;
                return undefined();
            case GL_TEXTURE_BASE_LEVEL:
            case GL_TEXTURE_MAX_LEVEL:
                if (!t)
                    break;
                if (value < 0)
                    return undefined(GL_INVALID_VALUE);
                (name == GL_TEXTURE_BASE_LEVEL ? t->baseLevel : t->maxLevel) = int(std::min(value, 1000.0));
                return undefined();
            default: break;
            }
        return undefined(GL_INVALID_ENUM);
    }
    Value parameterGet(const SamplerValues& s, const Texture* t, unsigned name)
    {
        switch (name) {
        case GL_TEXTURE_MIN_FILTER: return Value(double(s.minFilter));
        case GL_TEXTURE_MAG_FILTER: return Value(double(s.magFilter));
        case GL_TEXTURE_WRAP_S: return Value(double(s.wrapS));
        case GL_TEXTURE_WRAP_T: return Value(double(s.wrapT));
        case 0x84FE: if (has("EXT_texture_filter_anisotropic")) return Value(double(s.anisotropy)); break;
        default: break;
        }
        if (v2)
            switch (name) {
            case GL_TEXTURE_WRAP_R: return Value(double(s.wrapR));
            case GL_TEXTURE_MIN_LOD: return Value(double(s.minLod));
            case GL_TEXTURE_MAX_LOD: return Value(double(s.maxLod));
            case GL_TEXTURE_COMPARE_MODE: return Value(double(s.compareMode));
            case GL_TEXTURE_COMPARE_FUNC: return Value(double(s.compareFunc));
            case GL_TEXTURE_BASE_LEVEL: if (t) return Value(double(t->baseLevel)); break;
            case GL_TEXTURE_MAX_LEVEL: if (t) return Value(double(t->maxLevel)); break;
            case GL_TEXTURE_IMMUTABLE_FORMAT: if (t) return Value(t->immutableLevels > 0); break;
            case GL_TEXTURE_IMMUTABLE_LEVELS: if (t) return Value(double(t->immutableLevels)); break;
            default: break;
            }
        error(GL_INVALID_ENUM);
        return Value::null();
    }

    // --- programs ---
    void compile(Shader& s)
    {
        ShaderOptions o;
        o.vertex = s.type == GL_VERTEX_SHADER;
        o.webgl2 = v2;
        const std::pair<const char*, const char*> kNamesInShaders[] = {{"OES_standard_derivatives", "GL_OES_standard_derivatives"}, {"EXT_frag_depth", "GL_EXT_frag_depth"},
                                                                       {"WEBGL_draw_buffers", "GL_EXT_draw_buffers"}, {"EXT_shader_texture_lod", "GL_EXT_shader_texture_lod"}};
        for (const auto& [webgl, glsl] : kNamesInShaders)
            if (has(webgl))
                o.extensions.push_back(glsl);
        s.code = translateShader(s.source, o);
        s.compiled = s.code.ok;
        s.log = s.code.log;
    }
    void link(Program& p)
    {
        ++p.links;
        p.linked = false;
        p.log.clear();
        p.uniforms.clear();
        p.blocks.clear();
        p.native.reset();
        for (int i = 0; i < 2; ++i)
            if (!p.shaders[i] || !p.shaders[i]->compiled) {
                p.log = p.shaders[i] ? "a shader is not compiled\n" : "the program needs a vertex shader and a fragment shader\n";
                return;
            }
        const ShaderCode* code[2] = {&p.shaders[0]->code, &p.shaders[1]->code};
        p.code = linkShaders(*code[0], *code[1], p.bound, p.feedback);
        p.linkedSeparate = p.feedbackSeparate;
        if (p.code.ok) {
            int all = 0;
            for (const LinkedShaders::Feedback& f : p.code.feedback) {
                all += f.components;
                if (p.linkedSeparate ? f.components > 4 : all > 64) {
                    p.log = "too many components for the transform feedback\n";
                    return;
                }
            }
        }
        if (!p.code.ok) {
            p.log = p.code.log;
            return;
        }
        const auto uniform = [&](const std::string& name) -> Uniform* {
            for (Uniform& u : p.uniforms)
                if (u.variable.name == name)
                    return &u;
            return nullptr;
        };
        for (int i = 0; i < 2; ++i) {
            for (const ShaderVariable& v : code[i]->uniforms)
                if (v.used) {
                    Uniform* u = uniform(v.name);
                    if (!u) {
                        p.uniforms.emplace_back();
                        u = &p.uniforms.back();
                        u->variable = v;
                    }
                    u->offset[i] = v.offset;
                }
            for (const ShaderVariable& v : code[i]->samplers)
                if (v.used) {
                    Uniform* u = uniform(v.name);
                    if (!u) {
                        p.uniforms.emplace_back();
                        u = &p.uniforms.back();
                        u->variable = v;
                        u->sampler = true;
                        u->units.assign(std::size_t(v.size), 0);
                    }
                    u->slot[i] = p.code.samplerSlot[i][v.name];
                }
            for (const ShaderBlock& b : code[i]->blocks) {
                if (!b.used)
                    continue;
                auto known = std::find_if(p.blocks.begin(), p.blocks.end(), [&](const UniformBlock& o) { return o.name == b.name; });
                if (known == p.blocks.end()) {
                    UniformBlock made;
                    made.name = b.name;
                    made.size = b.size;
                    for (const ShaderVariable& v : b.members) {
                        made.uniforms.push_back(int(p.uniforms.size()));
                        p.uniforms.emplace_back();
                        p.uniforms.back().variable = v;
                        p.uniforms.back().block = int(p.blocks.size());
                    }
                    p.blocks.push_back(made);
                    known = p.blocks.end() - 1;
                }
                known->slot[i] = p.code.blockSlot[i][b.name];
            }
            p.values[i].assign(std::size_t(code[i]->uniformBytes), 0);
            p.changed[i] = true;
        }
        // (The page sees that a shader reads the range of the depth; it has no location.)
        if (code[0]->builtins.count("gl_DepthRange") || code[1]->builtins.count("gl_DepthRange"))
            for (const char* n : {"gl_DepthRange.near", "gl_DepthRange.far", "gl_DepthRange.diff"}) {
                p.uniforms.emplace_back();
                p.uniforms.back().variable.name = n;
                p.uniforms.back().variable.type = GL_FLOAT;
            }
        std::string log;
        p.linked = renderer->link(p, log);
        if (!p.linked) {
            p.log = "the shaders do not compile:\n" + log;
            impl->host.consoleMessage(ConsoleLevel::Warning, "WebGL: " + p.log);
        }
    }

    /// The uniform of a location; null after an error, or for the location null.
    Uniform* located(const Value& v, int& element)
    {
        if (v.isNullish())
            return nullptr;
        auto* l = static_cast<Location*>(v.nativeHandle(&kLocationKey));
        if (!l)
            impl->throwType("The value is not of type 'WebGLUniformLocation'.");
        if (!program || l->program.lock() != program || l->links != program->links)
            return error(GL_INVALID_OPERATION), nullptr;
        element = l->element;
        return &program->uniforms[std::size_t(l->uniform)];
    }
    static void shape(unsigned type, unsigned& base, int& rows, int& cols)
    {
        cols = 1, rows = 1, base = type;
        const auto vec = [&](unsigned first, unsigned b) { rows = int(type - first) + 2, base = b; };
        if (type >= GL_FLOAT_VEC2 && type <= GL_FLOAT_VEC4) vec(GL_FLOAT_VEC2, GL_FLOAT);
        else if (type >= GL_INT_VEC2 && type <= GL_INT_VEC4) vec(GL_INT_VEC2, GL_INT);
        else if (type >= GL_BOOL_VEC2 && type <= GL_BOOL_VEC4) vec(GL_BOOL_VEC2, GL_BOOL);
        else if (type >= GL_UNSIGNED_INT_VEC2 && type <= GL_UNSIGNED_INT_VEC4) vec(GL_UNSIGNED_INT_VEC2, GL_UNSIGNED_INT);
        else if (type >= GL_FLOAT_MAT2 && type <= GL_FLOAT_MAT4) cols = rows = int(type - GL_FLOAT_MAT2) + 2, base = GL_FLOAT;
        else if (type >= GL_FLOAT_MAT2x3 && type <= GL_FLOAT_MAT4x3) {
            static const int kShapes[][2] = {{2, 3}, {2, 4}, {3, 2}, {3, 4}, {4, 2}, {4, 3}};
            cols = kShapes[type - GL_FLOAT_MAT2x3][0], rows = kShapes[type - GL_FLOAT_MAT2x3][1], base = GL_FLOAT;
        }
    }
    /// Values of `rows` x `cols` (columns one after the other) for the elements from the location on.
    template <class T>
    void setUniform(const Value& location, const T* values, std::size_t count, int rows, int cols, bool list)
    {
        int element = 0;
        Uniform* u = located(location, element);
        if (!u)
            return;
        const std::size_t one = std::size_t(rows * cols);
        if (list && (count < one || count % one))
            return error(GL_INVALID_VALUE);
        unsigned base;
        int r, k;
        shape(u->variable.type, base, r, k);
        const std::size_t n = count / one;
        if (u->sampler) {
            if (!std::is_same_v<T, std::int32_t> || rows != 1 || cols != 1 || (n > 1 && !u->variable.array))
                return error(GL_INVALID_OPERATION);
            for (std::size_t i = 0; i < n; ++i)
                if (values[i] < T(0) || values[i] >= T(kUnits))
                    return error(GL_INVALID_VALUE);
            for (std::size_t i = 0; i < n && std::size_t(element) + i < u->units.size(); ++i)
                u->units[std::size_t(element) + i] = int(values[i]);
            return;
        }
        const unsigned mine = std::is_same_v<T, float> ? GL_FLOAT : std::is_same_v<T, std::int32_t> ? GL_INT : GL_UNSIGNED_INT;
        if (r != rows || k != cols || (base != mine && base != GL_BOOL) || (n > 1 && !u->variable.array))
            return error(GL_INVALID_OPERATION);
        for (int stage = 0; stage < 2; ++stage) {
            if (u->offset[stage] < 0)
                continue;
            program->changed[stage] = true;
            for (std::size_t i = 0; i < n && std::size_t(element) + i < std::size_t(u->variable.size); ++i)
                for (int col = 0; col < cols; ++col) {
                    std::uint8_t* to = &program->values[stage][std::size_t(u->offset[stage]) + (std::size_t(element) + i) * std::size_t(u->variable.stride) + std::size_t(col) * 16];
                    const T* from = values + i * one + std::size_t(col * rows);
                    if (base != GL_BOOL) {
                        std::memcpy(to, from, std::size_t(rows) * 4);
                        continue;
                    }
                    for (int row = 0; row < rows; ++row) {
                        const std::uint32_t yes = from[row] != T(0) ? 1 : 0;
                        std::memcpy(to + row * 4, &yes, 4);
                    }
                }
        }
    }
    template <class T>
    Value uniformNumbers(CallInfo& c, int n)
    {
        T v[4];
        for (int i = 0; i < n; ++i) {
            const double d = c.arg(std::size_t(i) + 1).toDouble();
            if constexpr (std::is_same_v<T, float>)
                v[i] = float(d);
            else
                v[i] = std::isfinite(d) ? T(std::int64_t(d)) : T(0);
        }
        setUniform(c.arg(0), v, std::size_t(n), n, 1, false);
        return undefined();
    }
    template <class T>
    Value uniformList(CallInfo& c, int rows, int cols, std::size_t at)
    {
        std::vector<T> v;
        if (!numbers(c.arg(at), v))
            impl->throwType("The value is not a list of numbers.");
        std::size_t from = 0, count = v.size();
        if (v2 && !c.arg(at + 1).isUndefined()) {
            from = std::size_t(std::max(c.arg(at + 1).toDouble(), 0.0));
            const double length = c.arg(at + 2).isUndefined() ? 0 : c.arg(at + 2).toDouble();
            if (from > v.size() || double(from) + length > double(v.size()))
                return undefined(GL_INVALID_VALUE);
            count = length > 0 ? std::size_t(length) : v.size() - from;
        }
        if (cols > 1 && c.arg(1).toBool()) {
            if (!v2)
                return undefined(GL_INVALID_VALUE);
            // (Rows one after the other.)
            const std::size_t one = std::size_t(rows * cols);
            std::vector<T> turned(v.size());
            for (std::size_t i = 0; i + one <= count; i += one)
                for (int r = 0; r < rows; ++r)
                    for (int k = 0; k < cols; ++k)
                        turned[from + i + std::size_t(k * rows + r)] = v[from + i + std::size_t(r * cols + k)];
            v = std::move(turned);
        }
        setUniform(c.arg(0), v.data() + from, count, rows, cols, true);
        return undefined();
    }
    Value uniformValue(const Program& p, const Uniform& u, int element)
    {
        if (u.sampler)
            return Value(double(u.units[std::size_t(element)]));
        unsigned base;
        int rows, cols;
        shape(u.variable.type, base, rows, cols);
        const int stage = u.offset[0] >= 0 ? 0 : 1;
        if (u.offset[stage] < 0)
            return Value::null();
        std::uint32_t v[16] = {};
        for (int c = 0; c < cols; ++c)
            std::memcpy(v + c * rows, &p.values[stage][std::size_t(u.offset[stage] + element * u.variable.stride + c * 16)], std::size_t(rows) * 4);
        const int n = rows * cols;
        if (base == GL_BOOL) {
            if (n == 1)
                return Value(v[0] != 0);
            Value list = ctx().array();
            for (int i = 0; i < n; ++i)
                list.push(Value(v[i] != 0));
            return list;
        }
        if (n > 1)
            return typed(base == GL_FLOAT ? "Float32Array" : base == GL_INT ? "Int32Array" : "Uint32Array", v, std::size_t(n) * 4);
        float f;
        std::memcpy(&f, v, 4);
        return Value(base == GL_FLOAT ? double(f) : base == GL_INT ? double(std::int32_t(v[0])) : double(v[0]));
    }

    // --- drawing ---
    static bool sampleTarget(unsigned type, int place)
    {
        switch (type) {
        case GL_SAMPLER_2D: case GL_SAMPLER_2D_SHADOW: case GL_INT_SAMPLER_2D: case GL_UNSIGNED_INT_SAMPLER_2D: return place == 0;
        case GL_SAMPLER_CUBE: case GL_SAMPLER_CUBE_SHADOW: case GL_INT_SAMPLER_CUBE: case GL_UNSIGNED_INT_SAMPLER_CUBE: return place == 1;
        case GL_SAMPLER_3D: case GL_INT_SAMPLER_3D: case GL_UNSIGNED_INT_SAMPLER_3D: return place == 2;
        default: return place == 3;
        }
    }
    void draw(unsigned mode, int first, int count, unsigned indexType, double offset, int instances, bool indexed, bool instanced = false)
    {
        if (mode > GL_TRIANGLE_FAN)
            return error(GL_INVALID_ENUM);
        if (first < 0 || count < 0 || instances < 0 || offset < 0)
            return error(GL_INVALID_VALUE);
        std::size_t indexBytes = 0;
        if (indexed) {
            if (indexType != GL_UNSIGNED_BYTE && indexType != GL_UNSIGNED_SHORT && !(indexType == GL_UNSIGNED_INT && (v2 || has("OES_element_index_uint"))))
                return error(GL_INVALID_ENUM);
            indexBytes = indexType == GL_UNSIGNED_BYTE ? 1 : indexType == GL_UNSIGNED_SHORT ? 2 : 4;
            if (std::fmod(offset, double(indexBytes)) != 0 || !vertices->elements)
                return error(GL_INVALID_OPERATION);
        }
        if (!program || !program->linked)
            return error(GL_INVALID_OPERATION);
        if (!complete(drawBuffer))
            return;
        const Level* stencilImage = drawBuffer ? drawBuffer->stencil.image() : nullptr;
        if (state.stencilTest && (drawBuffer ? stencilImage != nullptr : attributes.stencil)) {
            const StencilSide &a = state.stencil[0], &b = state.stencil[1];
            if ((a.mask & 255) != (b.mask & 255) || (a.writeMask & 255) != (b.writeMask & 255) || std::clamp(a.ref, 0, 255) != std::clamp(b.ref, 0, 255))
                return error(GL_INVALID_OPERATION);
        }
        for (const VertexAttribute& v : vertices->attributes)
            if (v.enabled && !v.buffer)
                return error(GL_INVALID_OPERATION);
        bool each = false;  // (an attribute that goes on with each vertex)
        for (const LinkedShaders::Attribute& a : program->code.attributes)
            for (int i = a.location; i < a.location + a.locations; ++i)
                each = each || !vertices->attributes[i].divisor;
        if (!v2 && instanced && !each && !program->code.attributes.empty())
            return error(GL_INVALID_OPERATION);
        for (const LinkedShaders::Attribute& a : program->code.attributes)
            for (int i = a.location; i < a.location + a.locations; ++i) {
                const VertexAttribute& v = vertices->attributes[i];
                if (!v.enabled)
                    continue;
                const std::size_t part = v.type == GL_BYTE || v.type == GL_UNSIGNED_BYTE ? 1 : v.type == GL_SHORT || v.type == GL_UNSIGNED_SHORT || v.type == GL_HALF_FLOAT ? 2 : 4;
                const std::size_t bytes = v.type == GL_INT_2_10_10_10_REV || v.type == GL_UNSIGNED_INT_2_10_10_10_REV ? 4 : part * std::size_t(v.size);
                const std::size_t stride = v.stride ? std::size_t(v.stride) : bytes;
                std::size_t last = 0;
                if (v.divisor)
                    last = instances ? std::size_t(instances - 1) / v.divisor : 0;
                else if (!indexed)
                    last = std::size_t(first) + std::size_t(std::max(count, 1)) - 1;
                if (count && instances && v.offset + last * stride + bytes > v.buffer->data.size())
                    return error(GL_INVALID_OPERATION);
            }
        if (indexed && count && instances && offset + double(count) * double(indexBytes) > double(vertices->elements->data.size()))
            return error(GL_INVALID_OPERATION);

        // Each color that the draw writes needs an output of its kind.
        if (drawBuffer && (state.colorMask[0] || state.colorMask[1] || state.colorMask[2] || state.colorMask[3]))
            for (int i = 0; i < 8; ++i) {
                const Level* l = drawBuffer->drawBuffers[i] ? drawBuffer->color[i].image() : nullptr;
                if (!l)
                    continue;
                const auto out = program->code.outputType.find(i);
                unsigned base = 0;
                int rows, cols;
                if (out != program->code.outputType.end())
                    shape(out->second, base, rows, cols);
                if (base != unsigned(l->format->kind == 'i' ? GL_INT : l->format->kind == 'u' ? GL_UNSIGNED_INT : GL_FLOAT))
                    return error(GL_INVALID_OPERATION);
            }

        const std::size_t corners = mode == GL_POINTS ? 1 : mode == GL_LINES ? 2 : 3;
        const std::size_t written = std::size_t(count) / corners * corners * std::size_t(instances);
        if (writes()) {
            if (indexed || mode != feedback->mode)
                return error(GL_INVALID_OPERATION);
            for (int i = 0; i < 4; ++i) {
                const std::size_t stride = feedbackStride(*program, i);
                const Range& r = feedback->buffers[i];
                const std::size_t size = r.buffer ? r.size ? r.size : r.buffer->data.size() - std::min(r.offset, r.buffer->data.size()) : 0;
                if (stride && (!r.buffer || r.offset + size > r.buffer->data.size() || (feedback->vertices + written) * stride > size))
                    return error(GL_INVALID_OPERATION);
                for (const VertexAttribute& v : vertices->attributes)
                    if (stride && v.enabled && v.buffer == r.buffer)
                        return error(GL_INVALID_OPERATION);
            }
        }

        DrawCall d;
        for (const UniformBlock& b : program->blocks) {
            const Range& r = uniformBuffers[b.binding];
            const std::size_t size = r.buffer ? r.size ? r.size : r.buffer->data.size() : 0;
            if (!r.buffer || size < std::size_t(b.size) || r.offset + std::size_t(b.size) > r.buffer->data.size())
                return error(GL_INVALID_OPERATION);
            for (int stage = 0; stage < 2; ++stage)
                if (b.slot[stage] >= 0)
                    d.blocks[stage][b.slot[stage]] = {r.buffer.get(), r.offset, std::size_t(b.size)};
        }
        for (const Uniform& u : program->uniforms) {
            if (!u.sampler)
                continue;
            for (std::size_t i = 0; i < u.units.size(); ++i) {
                const int unitOf = u.units[i];
                Texture* t = nullptr;
                for (int place = 0; place < 4; ++place)
                    if (sampleTarget(u.variable.type, place))
                        t = textures[unitOf][place].get();
                const SamplerValues* s = samplers[unitOf] ? &samplers[unitOf]->values : t ? &t->sampler : nullptr;
                const int linear = (has("OES_texture_float_linear") ? 4 : 0) | (v2 || has("OES_texture_half_float_linear") ? 2 : 0);
                const bool shows = t && t->complete(*s, v2, linear) && kindFits(*t, u.variable.type);
                if (shows && drawBuffer && attached(*t))
                    return error(GL_INVALID_OPERATION);
                for (int stage = 0; stage < 2; ++stage)
                    if (u.slot[stage] >= 0)
                        d.images[stage][std::size_t(u.slot[stage]) + i] = {shows ? t : nullptr, s, u.variable.type};
            }
        }
        if (!count || !instances)
            return;
        State s = state;
        s.primitiveRestart = v2;
        if (!drawBuffer && !s.rasterizerDiscard) {
            prepareCanvas();
            s.depthTest = s.depthTest && attributes.depth;
            s.stencilTest = s.stencilTest && attributes.stencil;
            if (canvasDrawBuffer == GL_NONE)
                s.colorMask[0] = s.colorMask[1] = s.colorMask[2] = s.colorMask[3] = false;
        }
        d.mode = mode, d.first = first, d.count = count, d.instances = instances;
        d.indexed = indexed, d.indexType = indexType, d.indexOffset = std::size_t(offset);
        d.state = &s;
        d.vertices = vertices.get();
        d.constants = constants;
        d.constantTypes = constantTypes;
        d.program = program.get();
        d.framebuffer = drawBuffer.get();
        std::vector<std::uint8_t> numbers;
        if (writes())
            d.feedback = &numbers;
        renderer->draw(d);
        checkLost();
        if (writes())
            wrote(numbers, written, corners);
        if (!drawBuffer && !s.rasterizerDiscard)
            changed();
    }
    /// The numbers of the transform feedback go to their buffers.
    void wrote(const std::vector<std::uint8_t>& numbers, std::size_t count, std::size_t corners)
    {
        std::size_t all = 0, at = 0;
        for (int i = 0; i < 4; ++i)
            all += feedbackStride(*program, i);
        for (int i = 0; i < 4 && numbers.size() >= count * all; ++i) {
            const std::size_t stride = feedbackStride(*program, i);
            if (!stride || !count)
                continue;
            const Range& r = feedback->buffers[i];
            const std::size_t from = r.offset + feedback->vertices * stride;
            for (std::size_t k = 0; k < count; ++k)
                std::memcpy(r.buffer->data.data() + from + k * stride, numbers.data() + k * all + at, stride);
            r.buffer->changed(from, from + count * stride);
            at += stride;
        }
        feedback->vertices += count;
        if (queries[1])
            queries[1]->primitives += double(count / corners);
    }
    bool attached(const Texture& t) const
    {
        for (int i = 0; i < 8; ++i)
            if (drawBuffer->color[i].texture.get() == &t && drawBuffer->color[i].level == t.baseLevel)
                return true;
        return (drawBuffer->depth.texture.get() == &t || drawBuffer->stencil.texture.get() == &t) && state.depthTest && state.depthMask;
    }
    static bool kindFits(const Texture& t, unsigned type)
    {
        const Level* l = t.level(0, t.immutableLevels ? std::min(t.baseLevel, t.immutableLevels - 1) : t.baseLevel);
        const char kind = l ? l->format->kind : 'f';
        const bool i = type >= GL_INT_SAMPLER_2D && type <= GL_INT_SAMPLER_2D_ARRAY, u = type >= GL_UNSIGNED_INT_SAMPLER_2D && type <= GL_UNSIGNED_INT_SAMPLER_2D_ARRAY;
        const bool shadow = type == GL_SAMPLER_2D_SHADOW || type == GL_SAMPLER_CUBE_SHADOW || type == GL_SAMPLER_2D_ARRAY_SHADOW;
        return i ? kind == 'i' : u ? kind == 'u' : shadow ? kind == 'd' : kind == 'f' || kind == 'd';
    }

    void clear(ClearCall& c)
    {
        if (!complete(drawBuffer))
            return;
        State s = state;
        if (!drawBuffer) {
            // (A clear of all needs no clear before it.)
            if (shown && c.color && c.depth && c.stencil && c.only < 0 && !s.scissorTest)
                shown = false;
            prepareCanvas();
            c.depth = c.depth && attributes.depth;
            c.stencil = c.stencil && attributes.stencil;
            c.color = c.color && canvasDrawBuffer != GL_NONE;
        }
        c.state = &s;
        c.framebuffer = drawBuffer.get();
        if (state.rasterizerDiscard)
            return;
        renderer->clear(c);
        checkLost();
        if (!drawBuffer)
            changed();
    }

    /// The format that readPixels gives without a change of the parts.
    static unsigned readFormat(const Format& f)
    {
        const bool whole = f.kind == 'i' || f.kind == 'u';
        return f.noAlpha || (!whole && f.format != GL_RED && f.format != GL_RG) ? (whole ? GL_RGBA_INTEGER : GL_RGBA) : f.format;
    }
    Value readPixels(CallInfo& c)
    {
        const int x = c.arg(0).toInt(), y = c.arg(1).toInt(), w = c.arg(2).toInt(), h = c.arg(3).toInt();
        const unsigned format = unsigned(c.arg(4).toLong()), type = unsigned(c.arg(5).toLong());
        const Attachment* from = nullptr;
        const Format* source = nullptr;
        int sw = 0, sh = 0;
        if (w < 0 || h < 0)
            return undefined(GL_INVALID_VALUE);
        if (!readSource(from, source, sw, sh))
            return undefined();
        if (!v2 && ((format != GL_ALPHA && format != GL_RGB && format != GL_RGBA) || !(typeAllowed(type) || type == GL_FLOAT || type == 0x8D61) || type == GL_UNSIGNED_SHORT ||
                    type == GL_UNSIGNED_INT || type == GL_UNSIGNED_INT_24_8))
            return undefined(GL_INVALID_ENUM);
        const int bytes = pixelBytes(format, type);
        const unsigned own = storeType(*source), ownFormat = readFormat(*source);
        const bool floats = own == GL_HALF_FLOAT || own == GL_FLOAT;
        const bool allowed = (format == ownFormat && (type == own || (!v2 && own == GL_HALF_FLOAT && type == 0x8D61))) ||
                             (source->kind == 'f' ? format == GL_RGBA && type == (floats ? GL_FLOAT : GL_UNSIGNED_BYTE)
                                                  : format == GL_RGBA_INTEGER && type == (source->kind == 'i' ? GL_INT : GL_UNSIGNED_INT));
        if (!bytes || !allowed)
            return undefined(v2 && !bytes && !pixelBytes(format, GL_UNSIGNED_BYTE) ? GL_INVALID_ENUM : GL_INVALID_OPERATION);
        std::uint8_t* out = nullptr;
        std::size_t size = 0;
        const Value& target = c.arg(6);
        std::shared_ptr<Buffer> into;
        if (v2 && pixelPack && !target.isObject()) {
            const double offset = target.toDouble();
            if (!(offset >= 0))
                return undefined(GL_INVALID_VALUE);
            into = pixelPack;
            if (offset > double(into->data.size()))
                return undefined(GL_INVALID_OPERATION);
            out = into->data.data() + std::size_t(offset), size = into->data.size() - std::size_t(offset);
        } else {
            if (!target.isTypedArray() && !target.isDataView())
                return target.isNullish() ? undefined(GL_INVALID_VALUE) : (impl->throwType("The value is not of type 'ArrayBufferView'."), Value());
            Value::Bytes b;
            if (!arrayFits(target, type))
                return undefined(GL_INVALID_OPERATION);
            if (!part(target, v2 ? c.arg(7) : Value::undefined(), Value::undefined(), b))
                return undefined();
            out = b.data, size = b.size;
        }
        const std::size_t align = std::size_t(packAlignment), rowPixels = std::size_t(v2 && packRowLength ? packRowLength : w);
        const std::size_t pitch = (rowPixels * std::size_t(bytes) + align - 1) / align * align;
        const std::size_t start = v2 ? std::size_t(packSkipRows) * pitch + std::size_t(packSkipPixels) * std::size_t(bytes) : 0;
        if (w == 0 || h == 0)
            return undefined();
        if (start + std::size_t(h - 1) * pitch + std::size_t(w) * std::size_t(bytes) > size)
            return undefined(GL_INVALID_OPERATION);
        const int x0 = std::max(x, 0), y0 = std::max(y, 0), x1 = int(std::min<long long>((long long)x + w, sw)), y1 = int(std::min<long long>((long long)y + h, sh));
        if (x1 <= x0 || y1 <= y0)
            return undefined();
        const Format* stored = nullptr;
        std::vector<std::uint8_t> texels = renderer->read(from, x0, y0, x1 - x0, y1 - y0, stored);
        checkLost();
        if (texels.empty())
            return undefined();
        if (impl->host.strictFingerprintProtection() && stored->store == 28)
            addCanvasNoise(texels.data(), x0, y0, x1 - x0, y1 - y0, impl->canvasNoiseSite());
        for (int row = y0; row < y1; ++row)
            if (!packRow(&texels[std::size_t(row - y0) * std::size_t(x1 - x0) * std::size_t(stored->bytes)], *stored, format, type, x1 - x0,
                         out + start + std::size_t(row - y) * pitch + std::size_t(x0 - x) * std::size_t(bytes)))
                return undefined(GL_INVALID_OPERATION);
        if (into)
            into->changed(0, into->data.size());
        return undefined();
    }

    Value parameter(unsigned name);
    Value extension(const std::string& name);
};

namespace {

void finalizeGL(void* p)
{
    auto* g = static_cast<WebGLContext*>(p);
    if (*g->alive) {
        auto& list = g->impl->webgls;
        list.erase(std::remove(list.begin(), list.end(), g), list.end());
    }
    delete g;
}

using Method = Value (*)(WebGLContext&, CallInfo&);

unsigned enumOf(CallInfo& c, std::size_t i) { return unsigned(c.arg(i).toLong()); }

const char* const kExtensions1[] = {"ANGLE_instanced_arrays", "EXT_blend_minmax", "EXT_color_buffer_half_float", "EXT_float_blend", "EXT_frag_depth",
                                    "EXT_shader_texture_lod", "EXT_sRGB", "EXT_texture_filter_anisotropic", "OES_element_index_uint", "OES_standard_derivatives",
                                    "OES_texture_float", "OES_texture_float_linear", "OES_texture_half_float", "OES_texture_half_float_linear",
                                    "OES_vertex_array_object", "WEBGL_color_buffer_float", "WEBGL_compressed_texture_s3tc", "WEBGL_compressed_texture_s3tc_srgb",
                                    "WEBGL_debug_renderer_info", "WEBGL_depth_texture", "WEBGL_draw_buffers", "WEBGL_lose_context"};
const char* const kExtensions2[] = {"EXT_color_buffer_float", "EXT_color_buffer_half_float", "EXT_float_blend", "EXT_texture_filter_anisotropic",
                                    "OES_texture_float_linear", "WEBGL_compressed_texture_s3tc", "WEBGL_compressed_texture_s3tc_srgb",
                                    "WEBGL_debug_renderer_info", "WEBGL_lose_context"};

}  // namespace

void WebGLContext::changed()
{
    if (listed)
        return;
    listed = true;
    impl->host.canvasChanged();
}

void WebGLContext::lose(bool byPage)
{
    if (lost)
        return;
    lost = true;
    errors.assign(1, GL_CONTEXT_LOST_WEBGL);
    // (The event comes in a task of its own.)
    Impl* d = impl;
    const Ref<Node> node = element;
    impl->host.platform().runLoop().post([d, node, alive = alive, byPage] {
        if (!*alive)
            return;
        // (fire says whether the page let the default happen, which is that the context never comes back.)
        const bool prevented = !d->fire(*node, "webglcontextlost", false, true);
        WebGLContext* g = d->webglOf(*static_cast<Element*>(node.get()));
        if (!g || !g->lost)
            return;
        g->restorable = prevented;
        if (prevented && !byPage)
            g->restore();
    });
}

void WebGLContext::restore()
{
    impl->host.platform().runLoop().post([d = impl, node = element, alive = alive] {
        WebGLContext* g = *alive ? d->webglOf(*static_cast<Element*>(node.get())) : nullptr;
        if (!g || !g->lost)
            return;
        const std::shared_ptr<Renderer> fresh = d->host.platform().createWebGL();
        if (!fresh)
            return;
        // A new context in the same object: all objects of the old one are gone.
        WebGLContext clean;
        clean.impl = d, clean.alive = g->alive, clean.element = g->element, clean.v2 = g->v2, clean.attributes = g->attributes;
        clean.generation = g->generation + 1;
        clean.listed = g->listed, clean.identity = g->identity;
        clean.renderer = fresh;
        *g = std::move(clean);
        g->sync(true);
        g->state.viewport[2] = g->state.scissor[2] = g->width, g->state.viewport[3] = g->state.scissor[3] = g->height;
        d->fire(*node, "webglcontextrestored");
    });
}

Value WebGLContext::extension(const std::string& asked)
{
    const auto lower = [](std::string s) {
        for (char& ch : s)
            ch = ch >= 'A' && ch <= 'Z' ? char(ch + 32) : ch;
        return s;
    };
    std::string name;
    const auto find = [&](const auto& list) {
        for (const char* e : list)
            if (lower(e) == lower(asked))
                name = e;
    };
    if (v2)
        find(kExtensions2);
    else
        find(kExtensions1);
    if (name.empty())
        return Value::null();
    Value self = Value::fromIdentity(script::Type::Object, wrapperOf());
    Value known = self.get("__extensions");
    if (!known.isObject()) {
        known = ctx().object();
        self.defineProperty("__extensions", known, script::PropertyFlags::None);
    }
    if (Value e = known.get(name); e.isObject())
        return e;
    extensions.insert(name);
    if (name == "WEBGL_color_buffer_float" || name == "EXT_color_buffer_half_float")
        extensions.insert("EXT_color_buffer_half_float");
    Value e = ctx().object();
    known.set(name, e);
    // (The object of the extension keeps the context.)
    e.defineProperty("__gl", self, script::PropertyFlags::None);
    const auto constants = [&](std::initializer_list<std::pair<const char*, double>> list) {
        for (const auto& [n, v] : list)
            e.defineProperty(n, Value(v), script::PropertyFlags::Enumerable);
    };
    // The functions of an extension are those of the context, under another name.
    const auto functions = [&](std::initializer_list<std::pair<const char*, const char*>> list) {
        for (const auto& [n, own] : list) {
            const Value f = impl->webglHidden.get(own);
            impl->method(e, n, [f](CallInfo& c) {
                std::vector<Value> a;
                for (std::size_t i = 0; i < c.size(); ++i)
                    a.push_back(c.arg(i));
                return f.callWithThis(c.thisValue().get("__gl"), a);
            });
        }
    };
    if (name == "ANGLE_instanced_arrays") {
        constants({{"VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE", 0x88FE}});
        functions({{"drawArraysInstancedANGLE", "drawArraysInstanced"}, {"drawElementsInstancedANGLE", "drawElementsInstanced"}, {"vertexAttribDivisorANGLE", "vertexAttribDivisor"}});
    } else if (name == "OES_vertex_array_object") {
        constants({{"VERTEX_ARRAY_BINDING_OES", 0x85B5}});
        functions({{"createVertexArrayOES", "createVertexArray"}, {"deleteVertexArrayOES", "deleteVertexArray"}, {"isVertexArrayOES", "isVertexArray"}, {"bindVertexArrayOES", "bindVertexArray"}});
    } else if (name == "WEBGL_draw_buffers") {
        for (int i = 0; i < 16; ++i) {
            e.defineProperty("COLOR_ATTACHMENT" + std::to_string(i) + "_WEBGL", Value(double(0x8CE0 + i)), script::PropertyFlags::Enumerable);
            e.defineProperty("DRAW_BUFFER" + std::to_string(i) + "_WEBGL", Value(double(0x8825 + i)), script::PropertyFlags::Enumerable);
        }
        constants({{"MAX_COLOR_ATTACHMENTS_WEBGL", 0x8CDF}, {"MAX_DRAW_BUFFERS_WEBGL", 0x8824}});
        functions({{"drawBuffersWEBGL", "drawBuffers"}});
    } else if (name == "EXT_blend_minmax") {
        constants({{"MIN_EXT", 0x8007}, {"MAX_EXT", 0x8008}});
    } else if (name == "EXT_texture_filter_anisotropic") {
        constants({{"TEXTURE_MAX_ANISOTROPY_EXT", 0x84FE}, {"MAX_TEXTURE_MAX_ANISOTROPY_EXT", 0x84FF}});
    } else if (name == "OES_standard_derivatives") {
        constants({{"FRAGMENT_SHADER_DERIVATIVE_HINT_OES", 0x8B8B}});
    } else if (name == "OES_texture_half_float") {
        constants({{"HALF_FLOAT_OES", 0x8D61}});
    } else if (name == "EXT_sRGB") {
        constants({{"SRGB_EXT", 0x8C40}, {"SRGB_ALPHA_EXT", 0x8C42}, {"SRGB8_ALPHA8_EXT", 0x8C43}, {"FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING_EXT", 0x8210}});
    } else if (name == "WEBGL_depth_texture") {
        constants({{"UNSIGNED_INT_24_8_WEBGL", 0x84FA}});
    } else if (name == "WEBGL_color_buffer_float") {
        constants({{"RGBA32F_EXT", 0x8814}, {"RGB32F_EXT", 0x8815}, {"FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT", 0x8211}, {"UNSIGNED_NORMALIZED_EXT", 0x8C17}});
    } else if (name == "EXT_color_buffer_half_float") {
        constants({{"RGBA16F_EXT", 0x881A}, {"RGB16F_EXT", 0x881B}, {"FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT", 0x8211}, {"UNSIGNED_NORMALIZED_EXT", 0x8C17}});
    } else if (name == "WEBGL_compressed_texture_s3tc") {
        constants({{"COMPRESSED_RGB_S3TC_DXT1_EXT", 0x83F0}, {"COMPRESSED_RGBA_S3TC_DXT1_EXT", 0x83F1}, {"COMPRESSED_RGBA_S3TC_DXT3_EXT", 0x83F2}, {"COMPRESSED_RGBA_S3TC_DXT5_EXT", 0x83F3}});
    } else if (name == "WEBGL_compressed_texture_s3tc_srgb") {
        constants({{"COMPRESSED_SRGB_S3TC_DXT1_EXT", 0x8C4C}, {"COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT", 0x8C4D}, {"COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT", 0x8C4E}, {"COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT", 0x8C4F}});
    } else if (name == "WEBGL_debug_renderer_info") {
        constants({{"UNMASKED_VENDOR_WEBGL", 0x9245}, {"UNMASKED_RENDERER_WEBGL", 0x9246}});
    } else if (name == "WEBGL_lose_context") {
        const auto own = [d = impl](CallInfo& c) {
            const Value v = c.thisValue().get("__gl");
            auto* g = v.isObject() ? static_cast<WebGLContext*>(v.nativeHandle(&kGLKey)) : nullptr;
            if (!g)
                d->throwType("Illegal invocation");
            return g;
        };
        impl->method(e, "loseContext", [own](CallInfo& c) { WebGLContext* g = own(c); 
            if (g->lost && std::find(g->errors.begin(), g->errors.end(), unsigned(GL_INVALID_OPERATION)) == g->errors.end())
                g->errors.push_back(GL_INVALID_OPERATION);
            g->lose(true);
            return Value::undefined();
        });
        impl->method(e, "restoreContext", [own](CallInfo& c) {
            WebGLContext* g = own(c);
            if (g->lost && g->restorable)
                g->restore();
            else if (std::find(g->errors.begin(), g->errors.end(), unsigned(GL_INVALID_OPERATION)) == g->errors.end())
                g->errors.push_back(GL_INVALID_OPERATION);  // (also of a lost context)
            return Value::undefined();
        });
    }
    return e;
}

Value WebGLContext::parameter(unsigned name)
{
    const auto number = [](double v) { return Value(v); };
    const auto floats = [&](std::initializer_list<float> v) { return typed("Float32Array", v.begin(), v.size() * 4); };
    const auto ints = [&](const int* v, std::size_t n) { return typed("Int32Array", v, n * 4); };
    const std::shared_ptr<Framebuffer>& reads = v2 ? readBuffer : drawBuffer;
    const auto bits = [&](int which) -> double {
        const Format* f = nullptr;
        if (!drawBuffer)
            return which == 3 ? (attributes.alpha ? 8 : 0) : which == 4 ? (attributes.depth ? 24 : 0) : which == 5 ? (attributes.stencil ? 8 : 0) : 8;
        const Attachment& a = which == 4 ? drawBuffer->depth : which == 5 ? drawBuffer->stencil : drawBuffer->color[0];
        if (!a.image())
            return 0;
        f = a.image()->format;
        return which == 4 ? (f->internal == GL_DEPTH_COMPONENT16 ? 16 : 24) : which == 5 ? (f->stencil ? 8 : 0) : which == 3 && f->noAlpha ? 0 : 8;
    };
    switch (name) {
    case GL_VENDOR: return impl->str("WebKit");
    case GL_RENDERER: return impl->str("WebKit WebGL");
    case GL_VERSION: return impl->str(v2 ? "WebGL 2.0" : "WebGL 1.0");
    case GL_SHADING_LANGUAGE_VERSION: return impl->str(v2 ? "WebGL GLSL ES 3.00" : "WebGL GLSL ES 1.0");
    // (The hardware of the user stays unknown to the page.)
    case 0x9245: if (has("WEBGL_debug_renderer_info")) return impl->str("WebKit"); break;
    case 0x9246: if (has("WEBGL_debug_renderer_info")) return impl->str("WebKit WebGL"); break;
    case 0x84FF: if (has("EXT_texture_filter_anisotropic")) return number(16); break;
    case GL_MAX_TEXTURE_SIZE: case GL_MAX_CUBE_MAP_TEXTURE_SIZE: case GL_MAX_RENDERBUFFER_SIZE: return number(kMaxTexture);
    case GL_MAX_VIEWPORT_DIMS: { const int v[2] = {kMaxTexture, kMaxTexture}; return ints(v, 2); }
    case GL_MAX_VERTEX_ATTRIBS: return number(kMaxAttributes);
    case GL_MAX_VERTEX_UNIFORM_VECTORS: case GL_MAX_FRAGMENT_UNIFORM_VECTORS: return number(1024);
    case GL_MAX_VARYING_VECTORS: return number(kMaxVaryings);
    case GL_MAX_TEXTURE_IMAGE_UNITS: case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: return number(kMaxSamplers);
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: return number(kUnits);
    case GL_ALIASED_POINT_SIZE_RANGE: return floats({1, 1024});
    case GL_ALIASED_LINE_WIDTH_RANGE: return floats({1, 1});
    case GL_SUBPIXEL_BITS: return number(8);
    case GL_RED_BITS: return number(bits(0));
    case GL_GREEN_BITS: return number(bits(1));
    case GL_BLUE_BITS: return number(bits(2));
    case GL_ALPHA_BITS: return number(bits(3));
    case GL_DEPTH_BITS: return number(bits(4));
    case GL_STENCIL_BITS: return number(bits(5));
    case GL_SAMPLES: return number(drawBuffer ? (drawBuffer->color[0].texture ? drawBuffer->color[0].texture->samples : 0) : renderer->samples());
    case GL_SAMPLE_BUFFERS: return number((drawBuffer ? (drawBuffer->color[0].texture ? drawBuffer->color[0].texture->samples : 0) : renderer->samples()) ? 1 : 0);
    case GL_SAMPLE_COVERAGE_VALUE: return number(sampleCoverage);
    case GL_SAMPLE_COVERAGE_INVERT: return Value(sampleInvert);
    case GL_VIEWPORT: return ints(state.viewport, 4);
    case GL_SCISSOR_BOX: return ints(state.scissor, 4);
    case GL_COLOR_CLEAR_VALUE: return typed("Float32Array", state.clearColor, 16);
    case GL_DEPTH_CLEAR_VALUE: return number(state.clearDepth);
    case GL_STENCIL_CLEAR_VALUE: return number(state.clearStencil);
    case GL_BLEND_COLOR: return typed("Float32Array", state.blendColor, 16);
    case GL_DEPTH_RANGE: return floats({state.depthNear, state.depthFar});
    case GL_COLOR_WRITEMASK: {
        Value list = ctx().array();
        for (const bool b : state.colorMask)
            list.push(Value(b));
        return list;
    }
    case GL_DEPTH_WRITEMASK: return Value(state.depthMask);
    case GL_DEPTH_FUNC: return number(state.depthFunc);
    case GL_BLEND: return Value(state.blend);
    case GL_CULL_FACE: return Value(state.cull);
    case GL_DEPTH_TEST: return Value(state.depthTest);
    case GL_DITHER: return Value(state.dither);
    case GL_SCISSOR_TEST: return Value(state.scissorTest);
    case GL_STENCIL_TEST: return Value(state.stencilTest);
    case GL_POLYGON_OFFSET_FILL: return Value(state.polygonOffset);
    case GL_SAMPLE_ALPHA_TO_COVERAGE: return Value(state.alphaToCoverage);
    case GL_SAMPLE_COVERAGE: return Value(state.sampleCoverage);
    case GL_CULL_FACE_MODE: return number(state.cullFace);
    case GL_FRONT_FACE: return number(state.frontFace);
    case GL_LINE_WIDTH: return number(lineWidth);
    case GL_POLYGON_OFFSET_FACTOR: return number(state.offsetFactor);
    case GL_POLYGON_OFFSET_UNITS: return number(state.offsetUnits);
    case GL_BLEND_EQUATION_RGB: return number(state.blendEquation[0]);
    case GL_BLEND_EQUATION_ALPHA: return number(state.blendEquation[1]);
    case GL_BLEND_SRC_RGB: return number(state.blendSource[0]);
    case GL_BLEND_SRC_ALPHA: return number(state.blendSource[1]);
    case GL_BLEND_DST_RGB: return number(state.blendTarget[0]);
    case GL_BLEND_DST_ALPHA: return number(state.blendTarget[1]);
    case GL_STENCIL_FUNC: return number(state.stencil[0].func);
    case GL_STENCIL_FAIL: return number(state.stencil[0].fail);
    case GL_STENCIL_PASS_DEPTH_FAIL: return number(state.stencil[0].depthFail);
    case GL_STENCIL_PASS_DEPTH_PASS: return number(state.stencil[0].pass);
    case GL_STENCIL_REF: return number(state.stencil[0].ref);
    case GL_STENCIL_VALUE_MASK: return number(state.stencil[0].mask);
    case GL_STENCIL_WRITEMASK: return number(state.stencil[0].writeMask);
    case GL_STENCIL_BACK_FUNC: return number(state.stencil[1].func);
    case GL_STENCIL_BACK_FAIL: return number(state.stencil[1].fail);
    case GL_STENCIL_BACK_PASS_DEPTH_FAIL: return number(state.stencil[1].depthFail);
    case GL_STENCIL_BACK_PASS_DEPTH_PASS: return number(state.stencil[1].pass);
    case GL_STENCIL_BACK_REF: return number(state.stencil[1].ref);
    case GL_STENCIL_BACK_VALUE_MASK: return number(state.stencil[1].mask);
    case GL_STENCIL_BACK_WRITEMASK: return number(state.stencil[1].writeMask);
    case GL_ACTIVE_TEXTURE: return number(GL_TEXTURE0 + unit);
    case GL_TEXTURE_BINDING_2D: return wrap(textures[unit][0]);
    case GL_TEXTURE_BINDING_CUBE_MAP: return wrap(textures[unit][1]);
    case GL_ARRAY_BUFFER_BINDING: return wrap(arrayBuffer);
    case GL_ELEMENT_ARRAY_BUFFER_BINDING: return wrap(vertices->elements);
    case GL_FRAMEBUFFER_BINDING: return wrap(drawBuffer);
    case GL_RENDERBUFFER_BINDING: return wrap(renderbuffer);
    case GL_CURRENT_PROGRAM: return wrap(program);
    case GL_PACK_ALIGNMENT: return number(packAlignment);
    case GL_UNPACK_ALIGNMENT: return number(unpackAlignment);
    case GL_UNPACK_FLIP_Y_WEBGL: return Value(flipY);
    case GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL: return Value(premultiply);
    case GL_UNPACK_COLORSPACE_CONVERSION_WEBGL: return number(colorSpace);
    case GL_GENERATE_MIPMAP_HINT: return number(mipmapHint);
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        std::vector<std::uint32_t> v;
        if (has("WEBGL_compressed_texture_s3tc"))
            v = {0x83F0, 0x83F1, 0x83F2, 0x83F3};
        if (has("WEBGL_compressed_texture_s3tc_srgb"))
            v.insert(v.end(), {0x8C4C, 0x8C4D, 0x8C4E, 0x8C4F});
        return typed("Uint32Array", v.data(), v.size() * 4);
    }
    case GL_IMPLEMENTATION_COLOR_READ_FORMAT:
    case GL_IMPLEMENTATION_COLOR_READ_TYPE: {
        if (reads && reads->status(v2) != GL_FRAMEBUFFER_COMPLETE)
            return error(GL_INVALID_OPERATION), Value::null();
        const Attachment* a = reads ? &reads->color[0] : nullptr;
        const Format* f = a && a->image() ? a->image()->format : formatOf(GL_RGBA8);
        if (name == GL_IMPLEMENTATION_COLOR_READ_FORMAT)
            return number(readFormat(*f));
        return number(!v2 && storeType(*f) == GL_HALF_FLOAT ? 0x8D61u : storeType(*f));
    }
    default: break;
    }
    if (v2 || has("WEBGL_draw_buffers")) {
        if (name == GL_MAX_DRAW_BUFFERS || name == GL_MAX_COLOR_ATTACHMENTS)
            return number(8);
        if (name >= GL_DRAW_BUFFER0 && name <= GL_DRAW_BUFFER7)
            return number(drawBuffer ? drawBuffer->drawBuffers[name - GL_DRAW_BUFFER0] : name == GL_DRAW_BUFFER0 ? canvasDrawBuffer : unsigned(GL_NONE));
    }
    if (name == GL_VERTEX_ARRAY_BINDING && (v2 || has("OES_vertex_array_object")))
        return vertices == standardVertices ? Value::null() : wrap(vertices);
    if (name == GL_FRAGMENT_SHADER_DERIVATIVE_HINT && (v2 || has("OES_standard_derivatives")))
        return number(derivativeHint);
    if (v2)
        switch (name) {
        case GL_MAX_3D_TEXTURE_SIZE: case GL_MAX_ARRAY_TEXTURE_LAYERS: return number(2048);
        case GL_MAX_SAMPLES: return number(renderer->maxSamples());
        case GL_MAX_ELEMENTS_INDICES: case GL_MAX_ELEMENTS_VERTICES: return number(1048576);
        case GL_MAX_ELEMENT_INDEX: return number(4294967294.0);
        case GL_MAX_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS: return number(4096);
        case GL_MAX_VERTEX_UNIFORM_BLOCKS: case GL_MAX_FRAGMENT_UNIFORM_BLOCKS: return number(12);
        case GL_MAX_COMBINED_UNIFORM_BLOCKS: return number(24);
        case GL_MAX_UNIFORM_BUFFER_BINDINGS: return number(kBindings);
        case GL_MAX_UNIFORM_BLOCK_SIZE: return number(65536);
        case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT: return number(16);
        case GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS: return number(4096 + 12 * 16384);
        case GL_MAX_VARYING_COMPONENTS: case GL_MAX_FRAGMENT_INPUT_COMPONENTS: return number(kMaxVaryings * 4);
        case GL_MAX_VERTEX_OUTPUT_COMPONENTS: return number(kMaxVaryings * 4 + 4);
        case GL_MIN_PROGRAM_TEXEL_OFFSET: return number(-8);
        case GL_MAX_PROGRAM_TEXEL_OFFSET: return number(7);
        case GL_MAX_TEXTURE_LOD_BIAS: return number(15);
        case GL_MAX_SERVER_WAIT_TIMEOUT: case GL_MAX_CLIENT_WAIT_TIMEOUT_WEBGL: return number(0);
        case GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS: return number(64);
        case GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS: case GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS: return number(4);
        case GL_TRANSFORM_FEEDBACK_ACTIVE: return Value(feedback->active);
        case GL_TRANSFORM_FEEDBACK_PAUSED: return Value(feedback->paused);
        case GL_TRANSFORM_FEEDBACK_BINDING: return feedback == standardFeedback ? Value::null() : wrap(feedback, kFeedback);
        case GL_RASTERIZER_DISCARD: return Value(state.rasterizerDiscard);
        case GL_READ_BUFFER: return number(readBuffer ? readBuffer->readBuffer : canvasReadBuffer);
        case GL_READ_FRAMEBUFFER_BINDING: return wrap(readBuffer);
        case GL_COPY_READ_BUFFER_BINDING: return wrap(copyRead);
        case GL_COPY_WRITE_BUFFER_BINDING: return wrap(copyWrite);
        case GL_PIXEL_PACK_BUFFER_BINDING: return wrap(pixelPack);
        case GL_PIXEL_UNPACK_BUFFER_BINDING: return wrap(pixelUnpack);
        case GL_UNIFORM_BUFFER_BINDING: return wrap(uniformBuffer);
        case GL_TRANSFORM_FEEDBACK_BUFFER_BINDING: return wrap(feedbackBuffer);
        case GL_TEXTURE_BINDING_3D: return wrap(textures[unit][2]);
        case GL_TEXTURE_BINDING_2D_ARRAY: return wrap(textures[unit][3]);
        case GL_SAMPLER_BINDING: return wrap(samplers[unit]);
        case GL_UNPACK_ROW_LENGTH: return number(unpackRowLength);
        case GL_UNPACK_SKIP_ROWS: return number(unpackSkipRows);
        case GL_UNPACK_SKIP_PIXELS: return number(unpackSkipPixels);
        case GL_UNPACK_SKIP_IMAGES: return number(unpackSkipImages);
        case GL_UNPACK_IMAGE_HEIGHT: return number(unpackImageHeight);
        case GL_PACK_ROW_LENGTH: return number(packRowLength);
        case GL_PACK_SKIP_ROWS: return number(packSkipRows);
        case GL_PACK_SKIP_PIXELS: return number(packSkipPixels);
        default: break;
        }
    error(GL_INVALID_ENUM);
    return Value::null();
}

namespace {

using G = WebGLContext;

template <class T, Kind K>
Value createObject(G& g, CallInfo&)
{
    auto o = std::make_shared<T>();
    if constexpr (std::is_same_v<T, Texture>)
        if (K == kRenderbuffer)
            o->target = GL_RENDERBUFFER;
    return g.wrap(o, K);
}
template <class T, Kind K>
Value isObject(G& g, CallInfo& c)
{
    if (c.arg(0).isNullish())
        return Value(false);
    auto* h = static_cast<Handle*>(c.arg(0).nativeHandle(&kKeys[K]));
    if (!h)
        g.impl->throwType(std::string("The value is not of type '") + kNames[K] + "'.");
    const bool named = K == kBuffer || K == kFramebuffer || K == kRenderbuffer || K == kVertexArray || K == kQuery;
    return Value(h->owner == &g && !h->object->gone() && (!named || h->object->bound));
}

bool* capability(G& g, unsigned name)
{
    switch (name) {
    case GL_BLEND: return &g.state.blend;
    case GL_CULL_FACE: return &g.state.cull;
    case GL_DEPTH_TEST: return &g.state.depthTest;
    case GL_DITHER: return &g.state.dither;
    case GL_POLYGON_OFFSET_FILL: return &g.state.polygonOffset;
    case GL_SAMPLE_ALPHA_TO_COVERAGE: return &g.state.alphaToCoverage;
    case GL_SAMPLE_COVERAGE: return &g.state.sampleCoverage;
    case GL_SCISSOR_TEST: return &g.state.scissorTest;
    case GL_STENCIL_TEST: return &g.state.stencilTest;
    case GL_RASTERIZER_DISCARD: if (g.v2) return &g.state.rasterizerDiscard; break;
    default: break;
    }
    g.error(GL_INVALID_ENUM);
    return nullptr;
}

bool blendEquationValid(G& g, unsigned e)
{
    if (e == GL_FUNC_ADD || e == GL_FUNC_SUBTRACT || e == GL_FUNC_REVERSE_SUBTRACT || ((e == GL_MIN || e == GL_MAX) && (g.v2 || g.has("EXT_blend_minmax"))))
        return true;
    g.error(GL_INVALID_ENUM);
    return false;
}
Value setBlend(G& g, unsigned sc, unsigned dc, unsigned sa, unsigned da)
{
    const auto valid = [&](unsigned f, bool target) { return f <= 1 || (f >= GL_SRC_COLOR && f <= GL_ONE_MINUS_DST_COLOR) || (f == GL_SRC_ALPHA_SATURATE && (!target || g.v2)) || (f >= GL_CONSTANT_COLOR && f <= GL_ONE_MINUS_CONSTANT_ALPHA); };
    if (!valid(sc, false) || !valid(sa, false) || !valid(dc, true) || !valid(da, true))
        return g.undefined(GL_INVALID_ENUM);
    const auto color = [](unsigned f) { return f == GL_CONSTANT_COLOR || f == GL_ONE_MINUS_CONSTANT_COLOR; };
    const auto alpha = [](unsigned f) { return f == GL_CONSTANT_ALPHA || f == GL_ONE_MINUS_CONSTANT_ALPHA; };
    if ((color(sc) && alpha(dc)) || (alpha(sc) && color(dc)))
        return g.undefined(GL_INVALID_OPERATION);
    g.state.blendSource[0] = sc, g.state.blendTarget[0] = dc, g.state.blendSource[1] = sa, g.state.blendTarget[1] = da;
    return Value::undefined();
}

template <class F>
Value forSides(G& g, unsigned face, F&& set)
{
    if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK)
        return g.undefined(GL_INVALID_ENUM);
    if (face != GL_BACK)
        set(g.state.stencil[0]);
    if (face != GL_FRONT)
        set(g.state.stencil[1]);
    return Value::undefined();
}
Value setStencilFunc(G& g, unsigned face, unsigned func, int ref, unsigned mask)
{
    if (func < GL_NEVER || func > GL_ALWAYS)
        return g.undefined(GL_INVALID_ENUM);
    return forSides(g, face, [&](StencilSide& s) { s.func = func, s.ref = ref, s.mask = mask; });
}
Value setStencilOp(G& g, unsigned face, unsigned fail, unsigned depthFail, unsigned pass)
{
    for (const unsigned op : {fail, depthFail, pass})
        if (op != GL_ZERO && (op < GL_KEEP || op > GL_DECR) && op != GL_INVERT && op != GL_INCR_WRAP && op != GL_DECR_WRAP)
            return g.undefined(GL_INVALID_ENUM);
    return forSides(g, face, [&](StencilSide& s) { s.fail = fail, s.depthFail = depthFail, s.pass = pass; });
}

Value attributePointer(G& g, CallInfo& c, bool integer)
{
    const unsigned index = enumOf(c, 0), type = enumOf(c, 2);
    const int size = c.arg(1).toInt(), stride = c.arg(integer ? 3 : 4).toInt();
    const double offset = c.arg(integer ? 4 : 5).toDouble();
    if (index >= unsigned(kMaxAttributes) || size < 1 || size > 4 || stride < 0 || stride > 255 || offset < 0)
        return g.undefined(GL_INVALID_VALUE);
    int bytes = 0;
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: bytes = 1; break;
    case GL_SHORT: case GL_UNSIGNED_SHORT: bytes = 2; break;
    case GL_INT: case GL_UNSIGNED_INT: bytes = g.v2 ? 4 : 0; break;
    case GL_FLOAT: bytes = integer ? 0 : 4; break;
    case GL_HALF_FLOAT: bytes = g.v2 && !integer ? 2 : 0; break;
    case GL_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_2_10_10_10_REV: bytes = g.v2 && !integer ? 4 : 0; break;
    default: break;
    }
    if (!bytes)
        return g.undefined(GL_INVALID_ENUM);
    if (stride % bytes || std::fmod(offset, bytes) != 0 || (!g.arrayBuffer && offset != 0) || ((type == GL_INT_2_10_10_10_REV || type == GL_UNSIGNED_INT_2_10_10_10_REV) && size != 4))
        return g.undefined(GL_INVALID_OPERATION);
    VertexAttribute& a = g.vertices->attributes[index];
    a.size = size, a.type = type, a.stride = stride, a.offset = std::size_t(offset), a.integer = integer;
    a.normalized = !integer && c.arg(3).toBool();
    a.buffer = g.arrayBuffer;
    return Value::undefined();
}
template <class T>
Value attributeValue(G& g, unsigned index, const T* v, int n, unsigned type)
{
    if (index >= unsigned(kMaxAttributes))
        return g.undefined(GL_INVALID_VALUE);
    T all[4] = {T(0), T(0), T(0), T(1)};
    std::copy(v, v + n, all);
    std::memcpy(g.constants[index], all, 16);
    g.constantTypes[index] = type;
    return Value::undefined();
}
template <int N>
Value attributeNumbers(G& g, CallInfo& c)
{
    float v[4];
    for (int i = 0; i < N; ++i)
        v[i] = float(c.arg(std::size_t(i) + 1).toDouble());
    return attributeValue(g, enumOf(c, 0), v, N, GL_FLOAT);
}
template <class T, int N>
Value attributeList(G& g, CallInfo& c)
{
    std::vector<T> v;
    if (!g.numbers(c.arg(1), v) || v.size() < std::size_t(N))
        return g.undefined(GL_INVALID_VALUE);
    return attributeValue(g, enumOf(c, 0), v.data(), N, std::is_same_v<T, float> ? unsigned(GL_FLOAT) : std::is_same_v<T, std::int32_t> ? unsigned(GL_INT) : unsigned(GL_UNSIGNED_INT));
}

Value attach(G& g, unsigned target, unsigned place, const Attachment& a)
{
    std::shared_ptr<Framebuffer>* f = g.framebufferPlace(target);
    if (!f)
        return Value::undefined();
    if (!*f)
        return g.undefined(GL_INVALID_OPERATION);
    if (!g.v2 && (place == GL_DEPTH_ATTACHMENT || place == GL_STENCIL_ATTACHMENT || place == GL_DEPTH_STENCIL_ATTACHMENT)) {
        Attachment* p = (*f)->places;
        p[place == GL_DEPTH_ATTACHMENT ? 0 : place == GL_STENCIL_ATTACHMENT ? 1 : 2] = a;
        (*f)->depth = p[2].texture ? p[2] : p[0], (*f)->stencil = p[2].texture ? p[2] : p[1];
    } else if (place >= GL_COLOR_ATTACHMENT0 && place < GL_COLOR_ATTACHMENT0 + (g.v2 || g.has("WEBGL_draw_buffers") ? 8u : 1u))
        (*f)->color[place - GL_COLOR_ATTACHMENT0] = a;
    else if (place == GL_DEPTH_ATTACHMENT)
        (*f)->depth = a;
    else if (place == GL_STENCIL_ATTACHMENT)
        (*f)->stencil = a;
    else if (place == GL_DEPTH_STENCIL_ATTACHMENT)
        (*f)->depth = (*f)->stencil = a;
    else
        return g.undefined(GL_INVALID_ENUM);
    return Value::undefined();
}

Value activeInfo(G& g, const std::string& name, unsigned type, int size)
{
    Value o = g.ctx().object();
    o.setPrototype(g.impl->webglInfoProto);
    o.defineProperty("name", g.impl->str(name), script::PropertyFlags::Enumerable);
    o.defineProperty("size", Value(double(size)), script::PropertyFlags::Enumerable);
    o.defineProperty("type", Value(double(type)), script::PropertyFlags::Enumerable);
    return o;
}

Value renderbufferStorage(G& g, unsigned target, int samples, unsigned internal, int w, int h)
{
    if (target != GL_RENDERBUFFER)
        return g.undefined(GL_INVALID_ENUM);
    const Format* f = internal == GL_DEPTH_STENCIL ? formatOf(GL_DEPTH24_STENCIL8) : formatOf(internal);
    const bool one = internal == GL_RGBA4 || internal == GL_RGB565 || internal == GL_RGB5_A1 || internal == GL_DEPTH_COMPONENT16 || internal == GL_STENCIL_INDEX8 || internal == GL_DEPTH_STENCIL ||
                     (internal == GL_RGBA32F && g.has("WEBGL_color_buffer_float")) || (internal == GL_RGBA16F && g.has("EXT_color_buffer_half_float")) || (internal == GL_SRGB8_ALPHA8 && g.has("EXT_sRGB"));
    if (!f || !f->renderable || f->block || (!g.v2 && !one))
        return g.undefined(GL_INVALID_ENUM);
    if (w < 0 || h < 0 || w > kMaxTexture || h > kMaxTexture || samples < 0)
        return g.undefined(GL_INVALID_VALUE);
    if (!g.renderbuffer || samples > g.renderer->maxSamples() || (samples && f->kind != 'f' && f->kind != 'd'))
        return g.undefined(GL_INVALID_OPERATION);
    Texture& t = *g.renderbuffer;
    t.native.reset();
    t.samples = samples ? samples > 2 ? 4 : samples : 0;
    if (t.samples == 1)
        t.samples = 2;
    t.setLevel(0, 0, Level{w, h, 1, f});
    return Value::undefined();
}

Value drawBuffers(G& g, CallInfo& c)
{
    std::vector<std::uint32_t> v;
    if (!g.numbers(c.arg(0), v))
        g.impl->throwType("The value is not a list.");
    if (v.size() > 8)
        return g.undefined(GL_INVALID_VALUE);
    if (!g.drawBuffer) {
        if (v.size() != 1 || (v[0] != GL_BACK && v[0] != GL_NONE))
            return g.undefined(GL_INVALID_OPERATION);
        g.canvasDrawBuffer = v[0];
        return Value::undefined();
    }
    for (std::size_t i = 0; i < v.size(); ++i)
        if (v[i] != GL_NONE && v[i] != GL_COLOR_ATTACHMENT0 + i)
            return g.undefined(GL_INVALID_OPERATION);
    for (std::size_t i = 0; i < 8; ++i)
        g.drawBuffer->drawBuffers[i] = i < v.size() ? v[i] : unsigned(GL_NONE);
    return Value::undefined();
}

/// bufferData and bufferSubData take an ArrayBuffer, a SharedArrayBuffer or a view.
bool bytesOf(const Value& v, Value::Bytes& b)
{
    if (!v.isObject() || !(v.isArrayBuffer() || v.isTypedArray() || v.isDataView()))
        return false;
    b = v.bytes();
    return true;
}

template <class T, Kind K>
Value deleteObject(G& g, CallInfo& c)
{
    bool ok = true;
    const std::shared_ptr<T> o = g.object<T>(c.arg(0), ok, K);
    if (!o || o->deleted)
        return Value::undefined();
    if constexpr (std::is_same_v<T, G::Feedback>)
        if (o->active)
            return g.undefined(GL_INVALID_OPERATION);
    o->deleted = true;
    const auto drop = [&](auto& place) {
        if (place == o)
            place.reset();
    };
    if constexpr (std::is_same_v<T, Buffer>) {
        for (auto* p : {&g.arrayBuffer, &g.copyRead, &g.copyWrite, &g.pixelPack, &g.pixelUnpack, &g.uniformBuffer, &g.feedbackBuffer, &g.vertices->elements})
            drop(*p);
        for (G::Range& r : g.uniformBuffers)
            drop(r.buffer);
        for (G::Range& r : g.feedback->buffers)
            drop(r.buffer);
        for (VertexAttribute& a : g.vertices->attributes)
            drop(a.buffer);
    } else if constexpr (std::is_same_v<T, Texture>) {
        drop(g.renderbuffer);
        for (auto& u : g.textures)
            for (auto& t : u)
                drop(t);
        for (Framebuffer* f : {g.drawBuffer.get(), g.readBuffer.get()})
            if (f) {
                for (Attachment& a : f->color)
                    if (a.texture == o)
                        a = Attachment();
                for (Attachment* a : {&f->depth, &f->stencil, &f->places[0], &f->places[1], &f->places[2]})
                    if (a->texture == o)
                        *a = Attachment();
            }
    } else if constexpr (std::is_same_v<T, Framebuffer>) {
        drop(g.drawBuffer);
        drop(g.readBuffer);
    } else if constexpr (std::is_same_v<T, VertexArray>) {
        if (g.vertices == o)
            g.vertices = g.standardVertices;
    } else if constexpr (std::is_same_v<T, Sampler>) {
        for (auto& s : g.samplers)
            drop(s);
    } else if constexpr (std::is_same_v<T, Query>) {
        for (auto& q : g.queries)
            if (q == o) {
                g.renderer->endQuery(*q);
                q.reset();
            }
    } else if constexpr (std::is_same_v<T, G::Feedback>) {
        if (g.feedback == o)
            g.feedback = g.standardFeedback;
    } else if constexpr (std::is_same_v<T, Program>) {
        G::release(*o);
    }
    return Value::undefined();
}

int queryPlace(G& g, unsigned target)
{
    if (target == GL_ANY_SAMPLES_PASSED || target == GL_ANY_SAMPLES_PASSED_CONSERVATIVE)
        return 0;
    if (target == GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN)
        return 1;
    g.error(GL_INVALID_ENUM);
    return -1;
}

Value none(G&, CallInfo&) { return Value::undefined(); }
Value nothing(G&, CallInfo&) { return Value::null(); }

struct Entry
{
    const char* name;
    Method call;
    int arity;
    int versions;  ///< 1: WebGL 1, 2: WebGL 2, 3: both, 4: WebGL 2, and an extension of WebGL 1 has it
};

#define GL_CALL [](G & g, CallInfo & c) -> Value
#define GL_UNUSED (void)g, (void)c

const Entry kMethods[] = {
    // --- state ---
    {"activeTexture", GL_CALL {
        const unsigned u = enumOf(c, 0) - GL_TEXTURE0;
        if (u >= unsigned(kUnits)) return g.undefined(GL_INVALID_ENUM);
        g.unit = int(u);
        return Value::undefined();
    }, 1, 3},
    {"blendColor", GL_CALL {
        for (int i = 0; i < 4; ++i) g.state.blendColor[i] = std::clamp(float(c.arg(std::size_t(i)).toDouble()), 0.f, 1.f);
        return Value::undefined();
    }, 4, 3},
    {"blendEquation", GL_CALL {
        const unsigned e = enumOf(c, 0);
        if (blendEquationValid(g, e)) g.state.blendEquation[0] = g.state.blendEquation[1] = e;
        return Value::undefined();
    }, 1, 3},
    {"blendEquationSeparate", GL_CALL {
        const unsigned a = enumOf(c, 0), b = enumOf(c, 1);
        if (blendEquationValid(g, a) && blendEquationValid(g, b)) g.state.blendEquation[0] = a, g.state.blendEquation[1] = b;
        return Value::undefined();
    }, 2, 3},
    {"blendFunc", GL_CALL { return setBlend(g, enumOf(c, 0), enumOf(c, 1), enumOf(c, 0), enumOf(c, 1)); }, 2, 3},
    {"blendFuncSeparate", GL_CALL { return setBlend(g, enumOf(c, 0), enumOf(c, 1), enumOf(c, 2), enumOf(c, 3)); }, 4, 3},
    {"clearColor", GL_CALL {
        for (int i = 0; i < 4; ++i) g.state.clearColor[i] = float(c.arg(std::size_t(i)).toDouble());
        return Value::undefined();
    }, 4, 3},
    {"clearDepth", GL_CALL { g.state.clearDepth = std::clamp(float(c.arg(0).toDouble()), 0.f, 1.f); return Value::undefined(); }, 1, 3},
    {"clearStencil", GL_CALL { g.state.clearStencil = c.arg(0).toInt(); return Value::undefined(); }, 1, 3},
    {"colorMask", GL_CALL {
        for (int i = 0; i < 4; ++i) g.state.colorMask[i] = c.arg(std::size_t(i)).toBool();
        return Value::undefined();
    }, 4, 3},
    {"cullFace", GL_CALL {
        const unsigned f = enumOf(c, 0);
        if (f != GL_FRONT && f != GL_BACK && f != GL_FRONT_AND_BACK) return g.undefined(GL_INVALID_ENUM);
        g.state.cullFace = f;
        return Value::undefined();
    }, 1, 3},
    {"depthFunc", GL_CALL {
        const unsigned f = enumOf(c, 0);
        if (f < GL_NEVER || f > GL_ALWAYS) return g.undefined(GL_INVALID_ENUM);
        g.state.depthFunc = f;
        return Value::undefined();
    }, 1, 3},
    {"depthMask", GL_CALL { g.state.depthMask = c.arg(0).toBool(); return Value::undefined(); }, 1, 3},
    {"depthRange", GL_CALL {
        const float a = float(c.arg(0).toDouble()), b = float(c.arg(1).toDouble());
        if (a > b) return g.undefined(GL_INVALID_OPERATION);
        g.state.depthNear = std::clamp(a, 0.f, 1.f), g.state.depthFar = std::clamp(b, 0.f, 1.f);
        return Value::undefined();
    }, 2, 3},
    {"disable", GL_CALL { if (bool* b = capability(g, enumOf(c, 0))) *b = false; return Value::undefined(); }, 1, 3},
    {"enable", GL_CALL { if (bool* b = capability(g, enumOf(c, 0))) *b = true; return Value::undefined(); }, 1, 3},
    {"isEnabled", GL_CALL { const bool* b = capability(g, enumOf(c, 0)); return Value(b && *b); }, 1, 3},
    {"frontFace", GL_CALL {
        const unsigned f = enumOf(c, 0);
        if (f != GL_CW && f != GL_CCW) return g.undefined(GL_INVALID_ENUM);
        g.state.frontFace = f;
        return Value::undefined();
    }, 1, 3},
    {"hint", GL_CALL {
        const unsigned t = enumOf(c, 0), m = enumOf(c, 1);
        if (m < GL_DONT_CARE || m > GL_NICEST) return g.undefined(GL_INVALID_ENUM);
        if (t == GL_GENERATE_MIPMAP_HINT && !g.v2) g.mipmapHint = m;
        else if (t == GL_FRAGMENT_SHADER_DERIVATIVE_HINT && (g.v2 || g.has("OES_standard_derivatives"))) g.derivativeHint = m;
        else return g.undefined(GL_INVALID_ENUM);
        return Value::undefined();
    }, 2, 3},
    {"lineWidth", GL_CALL {
        const double w = c.arg(0).toDouble();
        if (!(w > 0)) return g.undefined(GL_INVALID_VALUE);
        g.lineWidth = float(w);
        return Value::undefined();
    }, 1, 3},
    {"pixelStorei", GL_CALL {
        const unsigned name = enumOf(c, 0);
        const int v = c.arg(1).toInt();
        switch (name) {
        case GL_UNPACK_FLIP_Y_WEBGL: g.flipY = c.arg(1).toBool(); return Value::undefined();
        case GL_UNPACK_PREMULTIPLY_ALPHA_WEBGL: g.premultiply = c.arg(1).toBool(); return Value::undefined();
        case GL_UNPACK_COLORSPACE_CONVERSION_WEBGL: g.colorSpace = unsigned(v); return Value::undefined();
        case GL_PACK_ALIGNMENT: case GL_UNPACK_ALIGNMENT:
            if (v != 1 && v != 2 && v != 4 && v != 8) return g.undefined(GL_INVALID_VALUE);
            (name == GL_PACK_ALIGNMENT ? g.packAlignment : g.unpackAlignment) = v;
            return Value::undefined();
        default: break;
        }
        int* to = nullptr;
        if (g.v2)
            switch (name) {
            case GL_UNPACK_ROW_LENGTH: to = &g.unpackRowLength; break;
            case GL_UNPACK_SKIP_ROWS: to = &g.unpackSkipRows; break;
            case GL_UNPACK_SKIP_PIXELS: to = &g.unpackSkipPixels; break;
            case GL_UNPACK_SKIP_IMAGES: to = &g.unpackSkipImages; break;
            case GL_UNPACK_IMAGE_HEIGHT: to = &g.unpackImageHeight; break;
            case GL_PACK_ROW_LENGTH: to = &g.packRowLength; break;
            case GL_PACK_SKIP_ROWS: to = &g.packSkipRows; break;
            case GL_PACK_SKIP_PIXELS: to = &g.packSkipPixels; break;
            default: break;
            }
        if (!to) return g.undefined(GL_INVALID_ENUM);
        if (v < 0) return g.undefined(GL_INVALID_VALUE);
        *to = v;
        return Value::undefined();
    }, 2, 3},
    {"polygonOffset", GL_CALL { g.state.offsetFactor = float(c.arg(0).toDouble()), g.state.offsetUnits = float(c.arg(1).toDouble()); return Value::undefined(); }, 2, 3},
    {"sampleCoverage", GL_CALL { g.sampleCoverage = std::clamp(float(c.arg(0).toDouble()), 0.f, 1.f), g.sampleInvert = c.arg(1).toBool(); return Value::undefined(); }, 2, 3},
    {"scissor", GL_CALL {
        if (c.arg(2).toInt() < 0 || c.arg(3).toInt() < 0) return g.undefined(GL_INVALID_VALUE);
        for (int i = 0; i < 4; ++i) g.state.scissor[i] = c.arg(std::size_t(i)).toInt();
        return Value::undefined();
    }, 4, 3},
    {"viewport", GL_CALL {
        if (c.arg(2).toInt() < 0 || c.arg(3).toInt() < 0) return g.undefined(GL_INVALID_VALUE);
        for (int i = 0; i < 4; ++i) g.state.viewport[i] = std::clamp(c.arg(std::size_t(i)).toInt(), -kMaxTexture * 2, i < 2 ? kMaxTexture * 2 : kMaxTexture);
        return Value::undefined();
    }, 4, 3},
    {"stencilFunc", GL_CALL { return setStencilFunc(g, GL_FRONT_AND_BACK, enumOf(c, 0), c.arg(1).toInt(), enumOf(c, 2)); }, 3, 3},
    {"stencilFuncSeparate", GL_CALL { return setStencilFunc(g, enumOf(c, 0), enumOf(c, 1), c.arg(2).toInt(), enumOf(c, 3)); }, 4, 3},
    {"stencilMask", GL_CALL { return forSides(g, GL_FRONT_AND_BACK, [&](StencilSide& s) { s.writeMask = enumOf(c, 0); }); }, 1, 3},
    {"stencilMaskSeparate", GL_CALL { return forSides(g, enumOf(c, 0), [&](StencilSide& s) { s.writeMask = enumOf(c, 1); }); }, 2, 3},
    {"stencilOp", GL_CALL { return setStencilOp(g, GL_FRONT_AND_BACK, enumOf(c, 0), enumOf(c, 1), enumOf(c, 2)); }, 3, 3},
    {"stencilOpSeparate", GL_CALL { return setStencilOp(g, enumOf(c, 0), enumOf(c, 1), enumOf(c, 2), enumOf(c, 3)); }, 4, 3},
    {"getParameter", GL_CALL { return g.parameter(enumOf(c, 0)); }, 1, 3},
    {"flush", none, 0, 3},
    {"finish", GL_CALL { GL_UNUSED; g.renderer->finish(); return Value::undefined(); }, 0, 3},

    // --- buffers ---
    {"createBuffer", createObject<Buffer, kBuffer>, 0, 3},
    {"deleteBuffer", deleteObject<Buffer, kBuffer>, 1, 3},
    {"isBuffer", isObject<Buffer, kBuffer>, 1, 3},
    {"bindBuffer", GL_CALL {
        const unsigned target = enumOf(c, 0);
        std::shared_ptr<Buffer>* place = g.bufferPlace(target);
        if (!place) return g.undefined(GL_INVALID_ENUM);
        bool ok = true;
        const std::shared_ptr<Buffer> b = g.object<Buffer>(c.arg(1), ok);
        if (!ok) return Value::undefined();
        if (b && b->deleted) return g.undefined(GL_INVALID_OPERATION);
        if (b) {
            const unsigned kind = target == GL_ELEMENT_ARRAY_BUFFER ? target : 1u;
            const bool copy = target == GL_COPY_READ_BUFFER || target == GL_COPY_WRITE_BUFFER;
            if (!copy && b->kind && b->kind != kind) return g.undefined(GL_INVALID_OPERATION);
            if (!copy) b->kind = kind;
            b->bound = true;
        }
        *place = b;
        return Value::undefined();
    }, 2, 3},
    {"bufferData", GL_CALL {
        const std::shared_ptr<Buffer> b = g.boundBuffer(enumOf(c, 0));
        if (!b) return Value::undefined();
        const unsigned usage = enumOf(c, 2);
        if (usage < GL_STREAM_DRAW || usage > GL_DYNAMIC_COPY || (usage & 3) == 3 || (!g.v2 && (usage & 3))) return g.undefined(GL_INVALID_ENUM);
        Value::Bytes bytes;
        if (bytesOf(c.arg(1), bytes)) {
            if (g.v2 && !c.arg(3).isUndefined() && !c.arg(1).isArrayBuffer() && !g.part(c.arg(1), c.arg(3), c.arg(4), bytes)) return Value::undefined();
            b->data.assign(bytes.data, bytes.data + bytes.size);
        } else {
            const double given = c.arg(1).toDouble(), size = std::isfinite(given) ? std::trunc(given) : 0;
            if (c.arg(1).isNullish() || size < 0) return g.undefined(GL_INVALID_VALUE);
            if (size > double(1u << 30)) return g.undefined(GL_OUT_OF_MEMORY);
            b->data.assign(std::size_t(size), 0);
        }
        b->usage = usage;
        b->changed(0, b->data.size());
        return Value::undefined();
    }, 3, 3},
    {"bufferSubData", GL_CALL {
        const std::shared_ptr<Buffer> b = g.boundBuffer(enumOf(c, 0));
        if (!b) return Value::undefined();
        Value::Bytes bytes;
        if (!bytesOf(c.arg(2), bytes)) g.impl->throwType("The value is not of type '(ArrayBuffer or ArrayBufferView)'.");
        if (g.v2 && !c.arg(3).isUndefined() && !c.arg(2).isArrayBuffer() && !g.part(c.arg(2), c.arg(3), c.arg(4), bytes)) return Value::undefined();
        const double at = c.arg(1).toDouble();
        if (!(at >= 0) || at + double(bytes.size) > double(b->data.size())) return g.undefined(GL_INVALID_VALUE);
        if (!bytes.size) return Value::undefined();
        std::memcpy(b->data.data() + std::size_t(at), bytes.data, bytes.size);
        b->changed(std::size_t(at), std::size_t(at) + bytes.size);
        return Value::undefined();
    }, 3, 3},
    {"getBufferParameter", GL_CALL {
        const std::shared_ptr<Buffer> b = g.boundBuffer(enumOf(c, 0));
        if (!b) return Value::null();
        const unsigned n = enumOf(c, 1);
        if (n != GL_BUFFER_SIZE && n != GL_BUFFER_USAGE) return g.error(GL_INVALID_ENUM), Value::null();
        return Value(n == GL_BUFFER_SIZE ? double(b->data.size()) : double(b->usage));
    }, 2, 3},
    {"copyBufferSubData", GL_CALL {
        const std::shared_ptr<Buffer> a = g.boundBuffer(enumOf(c, 0)), b = a ? g.boundBuffer(enumOf(c, 1)) : nullptr;
        if (!a || !b) return Value::undefined();
        const double from = c.arg(2).toDouble(), to = c.arg(3).toDouble(), size = c.arg(4).toDouble();
        if (from < 0 || to < 0 || size < 0 || from + size > double(a->data.size()) || to + size > double(b->data.size()) || (a == b && std::abs(from - to) < size))
            return g.undefined(GL_INVALID_VALUE);
        if (a->kind && b->kind && a->kind != b->kind) return g.undefined(GL_INVALID_OPERATION);
        if (!size) return Value::undefined();
        std::memmove(b->data.data() + std::size_t(to), a->data.data() + std::size_t(from), std::size_t(size));
        b->changed(std::size_t(to), std::size_t(to + size));
        return Value::undefined();
    }, 5, 2},
    {"getBufferSubData", GL_CALL {
        const std::shared_ptr<Buffer> b = g.boundBuffer(enumOf(c, 0));
        Value::Bytes bytes;
        if (!b || !bytesOf(c.arg(2), bytes)) return Value::undefined();
        if (!c.arg(2).isArrayBuffer() && !g.part(c.arg(2), c.arg(3), c.arg(4), bytes)) return Value::undefined();
        const double at = c.arg(1).toDouble();
        if (!(at >= 0) || at + double(bytes.size) > double(b->data.size())) return g.undefined(GL_INVALID_VALUE);
        if (bytes.size) std::memcpy(bytes.data, b->data.data() + std::size_t(at), bytes.size);
        return Value::undefined();
    }, 3, 2},
    {"bindBufferBase", GL_CALL {
        const unsigned target = enumOf(c, 0), index = enumOf(c, 1);
        if (target != GL_UNIFORM_BUFFER && target != GL_TRANSFORM_FEEDBACK_BUFFER) return g.undefined(GL_INVALID_ENUM);
        if (index >= (target == GL_UNIFORM_BUFFER ? unsigned(kBindings) : 4u)) return g.undefined(GL_INVALID_VALUE);
        if (target == GL_TRANSFORM_FEEDBACK_BUFFER && g.feedback->active) return g.undefined(GL_INVALID_OPERATION);
        bool ok = true;
        const std::shared_ptr<Buffer> b = g.object<Buffer>(c.arg(2), ok);
        if (!ok) return Value::undefined();
        if (b && (b->deleted || b->kind == GL_ELEMENT_ARRAY_BUFFER)) return g.undefined(GL_INVALID_OPERATION);
        if (b) b->kind = 1, b->bound = true;
        *g.bufferPlace(target) = b;
        (target == GL_UNIFORM_BUFFER ? g.uniformBuffers[index] : g.feedback->buffers[index]) = {b, 0, 0};
        return Value::undefined();
    }, 3, 2},
    {"bindBufferRange", GL_CALL {
        const unsigned target = enumOf(c, 0), index = enumOf(c, 1);
        if (target != GL_UNIFORM_BUFFER && target != GL_TRANSFORM_FEEDBACK_BUFFER) return g.undefined(GL_INVALID_ENUM);
        const double offset = c.arg(3).toDouble(), size = c.arg(4).toDouble();
        bool ok = true;
        const std::shared_ptr<Buffer> b = g.object<Buffer>(c.arg(2), ok);
        if (!ok) return Value::undefined();
        if (index >= (target == GL_UNIFORM_BUFFER ? unsigned(kBindings) : 4u) || offset < 0 || (b && size <= 0) || std::fmod(offset, target == GL_UNIFORM_BUFFER ? 16 : 4) != 0) return g.undefined(GL_INVALID_VALUE);
        if (target == GL_TRANSFORM_FEEDBACK_BUFFER && std::fmod(size, 4) != 0) return g.undefined(GL_INVALID_VALUE);
        if (target == GL_TRANSFORM_FEEDBACK_BUFFER && g.feedback->active) return g.undefined(GL_INVALID_OPERATION);
        if (b && (b->deleted || b->kind == GL_ELEMENT_ARRAY_BUFFER)) return g.undefined(GL_INVALID_OPERATION);
        if (b) b->kind = 1, b->bound = true;
        *g.bufferPlace(target) = b;
        (target == GL_UNIFORM_BUFFER ? g.uniformBuffers[index] : g.feedback->buffers[index]) = {b, std::size_t(offset), std::size_t(size)};
        return Value::undefined();
    }, 5, 2},
    {"getIndexedParameter", GL_CALL {
        const unsigned name = enumOf(c, 0), i = enumOf(c, 1);
        const bool uniforms = name == GL_UNIFORM_BUFFER_BINDING || name == GL_UNIFORM_BUFFER_START || name == GL_UNIFORM_BUFFER_SIZE;
        if (!uniforms && name != GL_TRANSFORM_FEEDBACK_BUFFER_BINDING && name != GL_TRANSFORM_FEEDBACK_BUFFER_START && name != GL_TRANSFORM_FEEDBACK_BUFFER_SIZE) return g.error(GL_INVALID_ENUM), Value::null();
        if (i >= (uniforms ? unsigned(kBindings) : 4u)) return g.error(GL_INVALID_VALUE), Value::null();
        const G::Range& r = uniforms ? g.uniformBuffers[i] : g.feedback->buffers[i];
        if (name == GL_UNIFORM_BUFFER_BINDING || name == GL_TRANSFORM_FEEDBACK_BUFFER_BINDING) return g.wrap(r.buffer);
        return Value(double(name == GL_UNIFORM_BUFFER_START || name == GL_TRANSFORM_FEEDBACK_BUFFER_START ? r.offset : r.size));
    }, 2, 2},

    // --- vertex attributes ---
    {"enableVertexAttribArray", GL_CALL {
        if (enumOf(c, 0) >= unsigned(kMaxAttributes)) return g.undefined(GL_INVALID_VALUE);
        g.vertices->attributes[enumOf(c, 0)].enabled = true;
        return Value::undefined();
    }, 1, 3},
    {"disableVertexAttribArray", GL_CALL {
        if (enumOf(c, 0) >= unsigned(kMaxAttributes)) return g.undefined(GL_INVALID_VALUE);
        g.vertices->attributes[enumOf(c, 0)].enabled = false;
        return Value::undefined();
    }, 1, 3},
    {"vertexAttribPointer", GL_CALL { return attributePointer(g, c, false); }, 6, 3},
    {"vertexAttribIPointer", GL_CALL { return attributePointer(g, c, true); }, 5, 2},
    {"vertexAttribDivisor", GL_CALL {
        if (enumOf(c, 0) >= unsigned(kMaxAttributes)) return g.undefined(GL_INVALID_VALUE);
        g.vertices->attributes[enumOf(c, 0)].divisor = enumOf(c, 1);
        return Value::undefined();
    }, 2, 4},
    {"vertexAttrib1f", attributeNumbers<1>, 2, 3}, {"vertexAttrib2f", attributeNumbers<2>, 3, 3}, {"vertexAttrib3f", attributeNumbers<3>, 4, 3}, {"vertexAttrib4f", attributeNumbers<4>, 5, 3},
    {"vertexAttrib1fv", attributeList<float, 1>, 2, 3}, {"vertexAttrib2fv", attributeList<float, 2>, 2, 3}, {"vertexAttrib3fv", attributeList<float, 3>, 2, 3}, {"vertexAttrib4fv", attributeList<float, 4>, 2, 3},
    {"vertexAttribI4iv", attributeList<std::int32_t, 4>, 2, 2}, {"vertexAttribI4uiv", attributeList<std::uint32_t, 4>, 2, 2},
    {"vertexAttribI4i", GL_CALL {
        const std::int32_t v[4] = {c.arg(1).toInt(), c.arg(2).toInt(), c.arg(3).toInt(), c.arg(4).toInt()};
        return attributeValue(g, enumOf(c, 0), v, 4, GL_INT);
    }, 5, 2},
    {"vertexAttribI4ui", GL_CALL {
        const std::uint32_t v[4] = {enumOf(c, 1), enumOf(c, 2), enumOf(c, 3), enumOf(c, 4)};
        return attributeValue(g, enumOf(c, 0), v, 4, GL_UNSIGNED_INT);
    }, 5, 2},
    {"getVertexAttrib", GL_CALL {
        const unsigned i = enumOf(c, 0), name = enumOf(c, 1);
        if (i >= unsigned(kMaxAttributes)) return g.error(GL_INVALID_VALUE), Value::null();
        const VertexAttribute& a = g.vertices->attributes[i];
        switch (name) {
        case GL_VERTEX_ATTRIB_ARRAY_ENABLED: return Value(a.enabled);
        case GL_VERTEX_ATTRIB_ARRAY_SIZE: return Value(double(a.size));
        case GL_VERTEX_ATTRIB_ARRAY_STRIDE: return Value(double(a.stride));
        case GL_VERTEX_ATTRIB_ARRAY_TYPE: return Value(double(a.type));
        case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED: return Value(a.normalized);
        case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: return g.wrap(a.buffer);
        case GL_CURRENT_VERTEX_ATTRIB: return g.typed(g.constantTypes[i] == GL_FLOAT ? "Float32Array" : g.constantTypes[i] == GL_INT ? "Int32Array" : "Uint32Array", g.constants[i], 16);
        case GL_VERTEX_ATTRIB_ARRAY_DIVISOR: if (g.v2 || g.has("ANGLE_instanced_arrays")) return Value(double(a.divisor)); break;
        case GL_VERTEX_ATTRIB_ARRAY_INTEGER: if (g.v2) return Value(a.integer); break;
        default: break;
        }
        return g.error(GL_INVALID_ENUM), Value::null();
    }, 2, 3},
    {"getVertexAttribOffset", GL_CALL {
        if (enumOf(c, 0) >= unsigned(kMaxAttributes) || enumOf(c, 1) != GL_VERTEX_ATTRIB_ARRAY_POINTER) return g.error(enumOf(c, 1) == GL_VERTEX_ATTRIB_ARRAY_POINTER ? GL_INVALID_VALUE : GL_INVALID_ENUM), Value(0.0);
        return Value(double(g.vertices->attributes[enumOf(c, 0)].offset));
    }, 2, 3},
    {"createVertexArray", createObject<VertexArray, kVertexArray>, 0, 4},
    {"deleteVertexArray", deleteObject<VertexArray, kVertexArray>, 1, 4},
    {"isVertexArray", isObject<VertexArray, kVertexArray>, 1, 4},
    {"bindVertexArray", GL_CALL {
        bool ok = true;
        const std::shared_ptr<VertexArray> v = g.object<VertexArray>(c.arg(0), ok);
        if (!ok) return Value::undefined();
        if (v && v->deleted) return g.undefined(GL_INVALID_OPERATION);
        if (v) v->bound = true;
        g.vertices = v ? v : g.standardVertices;
        return Value::undefined();
    }, 1, 4},

    // --- textures ---
    {"createTexture", createObject<Texture, kTexture>, 0, 3},
    {"deleteTexture", deleteObject<Texture, kTexture>, 1, 3},
    {"isTexture", GL_CALL {
        if (c.arg(0).isNullish()) return Value(false);
        auto* h = static_cast<Handle*>(c.arg(0).nativeHandle(&kKeys[kTexture]));
        if (!h) g.impl->throwType("The value is not of type 'WebGLTexture'.");
        return Value( h->owner == &g && !h->object->deleted && static_cast<Texture*>(h->object.get())->target);
    }, 1, 3},
    {"bindTexture", GL_CALL {
        const unsigned target = enumOf(c, 0);
        const int place = bindingPlace(target);
        if (place < 0 || (!g.v2 && place > 1)) return g.undefined(GL_INVALID_ENUM);
        bool ok = true;
        const std::shared_ptr<Texture> t = g.object<Texture>(c.arg(1), ok);
        if (!ok) return Value::undefined();
        if (t && (t->deleted || (t->target && t->target != target))) return g.undefined(GL_INVALID_OPERATION);
        if (t) t->target = target;
        g.textures[g.unit][place] = t;
        return Value::undefined();
    }, 2, 3},
    {"texParameteri", GL_CALL {
        const std::shared_ptr<Texture> t = g.boundTexture(enumOf(c, 0));
        return t ? g.parameterSet(t->sampler, t.get(), enumOf(c, 1), c.arg(2).toDouble()) : Value::undefined();
    }, 3, 3},
    {"texParameterf", GL_CALL {
        const std::shared_ptr<Texture> t = g.boundTexture(enumOf(c, 0));
        return t ? g.parameterSet(t->sampler, t.get(), enumOf(c, 1), c.arg(2).toDouble()) : Value::undefined();
    }, 3, 3},
    {"getTexParameter", GL_CALL {
        const std::shared_ptr<Texture> t = g.boundTexture(enumOf(c, 0));
        return t ? g.parameterGet(t->sampler, t.get(), enumOf(c, 1)) : Value::null();
    }, 2, 3},
    {"generateMipmap", GL_CALL {
        const std::shared_ptr<Texture> t = g.boundTexture(enumOf(c, 0));
        if (!t) return Value::undefined();
        const int base = t->immutableLevels ? std::min(t->baseLevel, t->immutableLevels - 1) : t->baseLevel;
        const Level* l = t->level(0, base);
        const auto power = [](int v) { return (v & (v - 1)) == 0; };
        if (!l || l->width < 1 || l->height < 1 || l->format->block || l->format->kind != 'f' || (!g.v2 && (!power(l->width) || !power(l->height))) ||
            (!l->format->renderable && !(l->format->format == GL_LUMINANCE || l->format->format == GL_LUMINANCE_ALPHA || l->format->format == GL_ALPHA || l->format->bytes >= 8)))
            return g.undefined(GL_INVALID_OPERATION);
        for (int face = 0; face < t->faces(); ++face)
            if (const Level* o = t->level(face, base); !o || o->width != l->width || o->format != l->format) return g.undefined(GL_INVALID_OPERATION);
        if (!t->immutableLevels) {
            const Level first = *l;
            for (int face = 0; face < t->faces(); ++face)
                for (int i = 1; std::max({first.width, first.height, t->target == GL_TEXTURE_3D ? first.depth : 1}) >> i && base + i <= t->maxLevel; ++i)
                    t->setLevel(face, base + i, Level{std::max(1, first.width >> i), std::max(1, first.height >> i), t->target == GL_TEXTURE_3D ? std::max(1, first.depth >> i) : first.depth, first.format});
        }
        g.renderer->generateMipmap(*t);
        return Value::undefined();
    }, 1, 3},
    {"texImage2D", GL_CALL {
        G::Upload u;
        const unsigned target = enumOf(c, 0);
        if (texture2DTarget(target) < 0) return g.undefined(GL_INVALID_ENUM);
        u.level = c.arg(1).toInt(), u.internal = enumOf(c, 2);
        if (c.size() < 9) {
            if (c.size() < 6) g.impl->throwType("Failed to execute 'texImage2D': the arguments are not valid.");
            u.format = enumOf(c, 3), u.type = enumOf(c, 4);
            u.w = u.h = -1;
            return g.uploadDom(target, u, c.arg(5));
        }
        u.w = c.arg(3).toInt(), u.h = c.arg(4).toInt(), u.format = enumOf(c, 6), u.type = enumOf(c, 7);
        if (c.arg(5).toInt() != 0) return g.undefined(GL_INVALID_VALUE);
        return g.uploadFrom(c, target, u, 8);
    }, 6, 3},
    {"texSubImage2D", GL_CALL {
        G::Upload u;
        u.sub = true;
        const unsigned target = enumOf(c, 0);
        if (texture2DTarget(target) < 0) return g.undefined(GL_INVALID_ENUM);
        u.level = c.arg(1).toInt(), u.x = c.arg(2).toInt(), u.y = c.arg(3).toInt();
        if (c.size() < 9) {
            if (c.size() < 7) g.impl->throwType("Failed to execute 'texSubImage2D': the arguments are not valid.");
            u.format = enumOf(c, 4), u.type = enumOf(c, 5);
            u.w = u.h = -1;
            return g.uploadDom(target, u, c.arg(6));
        }
        u.w = c.arg(4).toInt(), u.h = c.arg(5).toInt(), u.format = enumOf(c, 6), u.type = enumOf(c, 7);
        return g.uploadFrom(c, target, u, 8);
    }, 7, 3},
    {"texImage3D", GL_CALL {
        G::Upload u;
        u.volume = true;
        u.level = c.arg(1).toInt(), u.internal = enumOf(c, 2), u.w = c.arg(3).toInt(), u.h = c.arg(4).toInt(), u.d = c.arg(5).toInt(), u.format = enumOf(c, 7), u.type = enumOf(c, 8);
        if (bindingPlace(enumOf(c, 0)) < 2) return g.undefined(GL_INVALID_ENUM);
        if (c.arg(6).toInt() != 0) return g.undefined(GL_INVALID_VALUE);
        return g.uploadFrom(c, enumOf(c, 0), u, 9);
    }, 10, 2},
    {"texSubImage3D", GL_CALL {
        G::Upload u;
        u.volume = u.sub = true;
        u.level = c.arg(1).toInt(), u.x = c.arg(2).toInt(), u.y = c.arg(3).toInt(), u.z = c.arg(4).toInt(), u.w = c.arg(5).toInt(), u.h = c.arg(6).toInt(), u.d = c.arg(7).toInt();
        u.format = enumOf(c, 8), u.type = enumOf(c, 9);
        if (bindingPlace(enumOf(c, 0)) < 2) return g.undefined(GL_INVALID_ENUM);
        return g.uploadFrom(c, enumOf(c, 0), u, 10);
    }, 11, 2},
    {"compressedTexImage2D", GL_CALL {
        G::Upload u;
        u.level = c.arg(1).toInt(), u.internal = enumOf(c, 2), u.w = c.arg(3).toInt(), u.h = c.arg(4).toInt();
        Value::Bytes b;
        if (texture2DTarget(enumOf(c, 0)) < 0) return g.undefined(GL_INVALID_ENUM);
        if (c.arg(5).toInt() != 0) return g.undefined(GL_INVALID_VALUE);
        if (!g.blocksOf(c, 6, b)) return Value::undefined();
        g.uploadCompressed(enumOf(c, 0), u, b);
        return Value::undefined();
    }, 7, 3},
    {"compressedTexSubImage2D", GL_CALL {
        G::Upload u;
        u.sub = true;
        u.level = c.arg(1).toInt(), u.x = c.arg(2).toInt(), u.y = c.arg(3).toInt(), u.w = c.arg(4).toInt(), u.h = c.arg(5).toInt(), u.internal = enumOf(c, 6);
        Value::Bytes b;
        if (texture2DTarget(enumOf(c, 0)) < 0) return g.undefined(GL_INVALID_ENUM);
        if (!g.blocksOf(c, 7, b)) return Value::undefined();
        g.uploadCompressed(enumOf(c, 0), u, b);
        return Value::undefined();
    }, 8, 3},
    {"compressedTexImage3D", GL_CALL {
        G::Upload u;
        u.volume = true;
        u.level = c.arg(1).toInt(), u.internal = enumOf(c, 2), u.w = c.arg(3).toInt(), u.h = c.arg(4).toInt(), u.d = c.arg(5).toInt();
        Value::Bytes b;
        if (enumOf(c, 0) != GL_TEXTURE_2D_ARRAY) return g.undefined(GL_INVALID_ENUM);
        if (!g.blocksOf(c, 7, b)) return Value::undefined();
        g.uploadCompressed(enumOf(c, 0), u, b);
        return Value::undefined();
    }, 8, 2},
    {"compressedTexSubImage3D", GL_CALL {
        G::Upload u;
        u.volume = u.sub = true;
        u.level = c.arg(1).toInt(), u.x = c.arg(2).toInt(), u.y = c.arg(3).toInt(), u.z = c.arg(4).toInt(), u.w = c.arg(5).toInt(), u.h = c.arg(6).toInt(), u.d = c.arg(7).toInt(), u.internal = enumOf(c, 8);
        Value::Bytes b;
        if (enumOf(c, 0) != GL_TEXTURE_2D_ARRAY) return g.undefined(GL_INVALID_ENUM);
        if (!g.blocksOf(c, 9, b)) return Value::undefined();
        g.uploadCompressed(enumOf(c, 0), u, b);
        return Value::undefined();
    }, 10, 2},
    {"copyTexImage2D", GL_CALL {
        G::Upload u;
        u.level = c.arg(1).toInt(), u.internal = enumOf(c, 2), u.w = c.arg(5).toInt(), u.h = c.arg(6).toInt();
        if (texture2DTarget(enumOf(c, 0)) < 0) return g.undefined(GL_INVALID_ENUM);
        if (c.arg(7).toInt() != 0) return g.undefined(GL_INVALID_VALUE);
        g.copyImage(enumOf(c, 0), u, c.arg(3).toInt(), c.arg(4).toInt());
        return Value::undefined();
    }, 8, 3},
    {"copyTexSubImage2D", GL_CALL {
        G::Upload u;
        u.sub = true;
        u.level = c.arg(1).toInt(), u.x = c.arg(2).toInt(), u.y = c.arg(3).toInt(), u.w = c.arg(6).toInt(), u.h = c.arg(7).toInt();
        if (texture2DTarget(enumOf(c, 0)) < 0) return g.undefined(GL_INVALID_ENUM);
        g.copyImage(enumOf(c, 0), u, c.arg(4).toInt(), c.arg(5).toInt());
        return Value::undefined();
    }, 8, 3},
    {"copyTexSubImage3D", GL_CALL {
        G::Upload u;
        u.sub = u.volume = true;
        u.level = c.arg(1).toInt(), u.x = c.arg(2).toInt(), u.y = c.arg(3).toInt(), u.z = c.arg(4).toInt(), u.w = c.arg(7).toInt(), u.h = c.arg(8).toInt();
        if (bindingPlace(enumOf(c, 0)) < 2) return g.undefined(GL_INVALID_ENUM);
        g.copyImage(enumOf(c, 0), u, c.arg(5).toInt(), c.arg(6).toInt());
        return Value::undefined();
    }, 9, 2},
    {"texStorage2D", GL_CALL { g.texStorage(enumOf(c, 0), c.arg(1).toInt(), enumOf(c, 2), c.arg(3).toInt(), c.arg(4).toInt(), 1, false); return Value::undefined(); }, 5, 2},
    {"texStorage3D", GL_CALL { g.texStorage(enumOf(c, 0), c.arg(1).toInt(), enumOf(c, 2), c.arg(3).toInt(), c.arg(4).toInt(), c.arg(5).toInt(), true); return Value::undefined(); }, 6, 2},
    {"createSampler", createObject<Sampler, kSampler>, 0, 2},
    {"deleteSampler", deleteObject<Sampler, kSampler>, 1, 2},
    {"isSampler", isObject<Sampler, kSampler>, 1, 2},
    {"bindSampler", GL_CALL {
        if (enumOf(c, 0) >= unsigned(kUnits)) return g.undefined(GL_INVALID_VALUE);
        bool ok = true;
        const std::shared_ptr<Sampler> s = g.object<Sampler>(c.arg(1), ok);
        if (!ok) return Value::undefined();
        if (s && s->deleted) return g.undefined(GL_INVALID_OPERATION);
        g.samplers[enumOf(c, 0)] = s;
        return Value::undefined();
    }, 2, 2},
    {"samplerParameteri", GL_CALL { const auto s = g.needed<Sampler>(c.arg(0)); return s ? g.parameterSet(s->values, nullptr, enumOf(c, 1), c.arg(2).toDouble()) : Value::undefined(); }, 3, 2},
    {"samplerParameterf", GL_CALL { const auto s = g.needed<Sampler>(c.arg(0)); return s ? g.parameterSet(s->values, nullptr, enumOf(c, 1), c.arg(2).toDouble()) : Value::undefined(); }, 3, 2},
    {"getSamplerParameter", GL_CALL { const auto s = g.needed<Sampler>(c.arg(0)); return s ? g.parameterGet(s->values, nullptr, enumOf(c, 1)) : Value::null(); }, 2, 2},

    // --- framebuffers and renderbuffers ---
    {"createFramebuffer", createObject<Framebuffer, kFramebuffer>, 0, 3},
    {"deleteFramebuffer", deleteObject<Framebuffer, kFramebuffer>, 1, 3},
    {"isFramebuffer", isObject<Framebuffer, kFramebuffer>, 1, 3},
    {"bindFramebuffer", GL_CALL {
        const unsigned target = enumOf(c, 0);
        if (!g.framebufferPlace(target)) return Value::undefined();
        bool ok = true;
        const std::shared_ptr<Framebuffer> f = g.object<Framebuffer>(c.arg(1), ok);
        if (!ok) return Value::undefined();
        if (f && f->deleted) return g.undefined(GL_INVALID_OPERATION);
        if (f) f->bound = true;
        if (target != GL_READ_FRAMEBUFFER) g.drawBuffer = f;
        if (target != GL_DRAW_FRAMEBUFFER) g.readBuffer = f;
        return Value::undefined();
    }, 2, 3},
    {"checkFramebufferStatus", GL_CALL {
        const std::shared_ptr<Framebuffer>* f = g.framebufferPlace(enumOf(c, 0));
        return Value(!f ? 0.0 : *f ? double((*f)->status(g.v2)) : double(GL_FRAMEBUFFER_COMPLETE));
    }, 1, 3},
    {"framebufferTexture2D", GL_CALL {
        bool ok = true;
        const std::shared_ptr<Texture> t = g.object<Texture>(c.arg(3), ok);
        if (!ok) return Value::undefined();
        const int face = texture2DTarget(enumOf(c, 2));
        if (t) {
            if (face < 0) return g.undefined(GL_INVALID_ENUM);
            if (t->deleted || t->target != (enumOf(c, 2) == GL_TEXTURE_2D ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP)) return g.undefined(GL_INVALID_OPERATION);
            if (c.arg(4).toInt() < 0 || c.arg(4).toInt() > (g.v2 ? 13 : 0)) return g.undefined(GL_INVALID_VALUE);
        }
        Attachment a;
        if (t) a.texture = t, a.face = face, a.level = c.arg(4).toInt();
        return attach(g, enumOf(c, 0), enumOf(c, 1), a);
    }, 5, 3},
    {"framebufferTextureLayer", GL_CALL {
        bool ok = true;
        const std::shared_ptr<Texture> t = g.object<Texture>(c.arg(2), ok);
        if (!ok) return Value::undefined();
        if (t && (t->deleted || bindingPlace(t->target) < 2)) return g.undefined(GL_INVALID_OPERATION);
        if (t && (c.arg(3).toInt() < 0 || c.arg(4).toInt() < 0 || c.arg(4).toInt() >= 2048)) return g.undefined(GL_INVALID_VALUE);
        Attachment a;
        if (t) a.texture = t, a.level = c.arg(3).toInt(), a.layer = c.arg(4).toInt();
        return attach(g, enumOf(c, 0), enumOf(c, 1), a);
    }, 5, 2},
    {"framebufferRenderbuffer", GL_CALL {
        bool ok = true;
        const std::shared_ptr<Texture> t = g.object<Texture>(c.arg(3), ok, kRenderbuffer);
        if (!ok) return Value::undefined();
        if (enumOf(c, 2) != GL_RENDERBUFFER) return g.undefined(GL_INVALID_ENUM);
        if (t && (t->deleted || !t->bound)) return g.undefined(GL_INVALID_OPERATION);
        Attachment a;
        a.texture = t;
        return attach(g, enumOf(c, 0), enumOf(c, 1), a);
    }, 4, 3},
    {"getFramebufferAttachmentParameter", GL_CALL {
        const std::shared_ptr<Framebuffer>* f = g.framebufferPlace(enumOf(c, 0));
        if (!f) return Value::null();
        const unsigned place = enumOf(c, 1), name = enumOf(c, 2);
        const Attachment* a = nullptr;
        if (*f) {
            a = place >= GL_COLOR_ATTACHMENT0 && place <= GL_COLOR_ATTACHMENT7 ? &(*f)->color[place - GL_COLOR_ATTACHMENT0] : place == GL_DEPTH_ATTACHMENT || place == GL_DEPTH_STENCIL_ATTACHMENT ? &(*f)->depth : place == GL_STENCIL_ATTACHMENT ? &(*f)->stencil : nullptr;
            if (!g.v2 && (place == GL_DEPTH_ATTACHMENT || place == GL_STENCIL_ATTACHMENT || place == GL_DEPTH_STENCIL_ATTACHMENT)) a = &(*f)->places[place == GL_DEPTH_ATTACHMENT ? 0 : place == GL_STENCIL_ATTACHMENT ? 1 : 2];
            if (g.v2 && place == GL_DEPTH_STENCIL_ATTACHMENT && (*f)->depth.texture != (*f)->stencil.texture) return g.error(GL_INVALID_OPERATION), Value::null();
            if (!a || (place > GL_COLOR_ATTACHMENT0 && place <= GL_COLOR_ATTACHMENT7 && !g.v2 && !g.has("WEBGL_draw_buffers"))) return g.error(GL_INVALID_ENUM), Value::null();
        } else if (!g.v2) {
            return g.error(GL_INVALID_OPERATION), Value::null();
        }
        const Format* form = a ? (a->image() ? a->image()->format : nullptr) : formatOf(place == GL_BACK ? GL_RGBA8 : GL_DEPTH24_STENCIL8);
        if (name == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE)
            return Value(double(!a ? unsigned(GL_FRAMEBUFFER_DEFAULT) : !a->texture ? unsigned(GL_NONE) : a->texture->target == GL_RENDERBUFFER ? unsigned(GL_RENDERBUFFER) : unsigned(GL_TEXTURE)));
        if (a && !a->texture) return g.error(name == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME && g.v2 ? 0 : g.v2 ? GL_INVALID_OPERATION : GL_INVALID_ENUM), Value::null();
        if (!g.v2 && ((name == GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING && !g.has("EXT_sRGB")) || name == GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER ||
                      (name == GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE && !g.has("EXT_color_buffer_half_float")) ||
                      (name >= GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE && name <= GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE)))
            return g.error(GL_INVALID_ENUM), Value::null();
        switch (name) {
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: return a ? g.wrap(a->texture) : Value::null();
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL: return Value(double(a ? a->level : 0));
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE: return Value(a && a->texture->target == GL_TEXTURE_CUBE_MAP ? double(GL_TEXTURE_CUBE_MAP_POSITIVE_X + a->face) : 0.0);
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER: return Value(double(a ? a->layer : 0));
        case GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING: return Value(double(form && form->store == 29 ? unsigned(GL_SRGB) : unsigned(GL_LINEAR)));
        case GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE: return Value(double(!form ? 0u : form->kind == 'i' ? unsigned(GL_INT) : form->kind == 'u' ? unsigned(GL_UNSIGNED_INT) : form->bytes >= 8 ? unsigned(GL_FLOAT) : unsigned(GL_UNSIGNED_NORMALIZED)));
        default: break;
        }
        if (name >= GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE && name <= GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE && form) {
            const bool depth = form->kind == 'd';
            if (name == GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE) return Value(depth ? 24.0 : 0.0);
            if (name == GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE) return Value(form->stencil ? 8.0 : 0.0);
            return Value(depth || (name == GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE && form->noAlpha) ? 0.0 : form->bytes >= 16 ? 32.0 : form->bytes >= 8 ? 16.0 : 8.0);
        }
        return g.error(GL_INVALID_ENUM), Value::null();
    }, 3, 3},
    {"createRenderbuffer", createObject<Texture, kRenderbuffer>, 0, 3},
    {"deleteRenderbuffer", deleteObject<Texture, kRenderbuffer>, 1, 3},
    {"isRenderbuffer", isObject<Texture, kRenderbuffer>, 1, 3},
    {"bindRenderbuffer", GL_CALL {
        if (enumOf(c, 0) != GL_RENDERBUFFER) return g.undefined(GL_INVALID_ENUM);
        bool ok = true;
        const std::shared_ptr<Texture> t = g.object<Texture>(c.arg(1), ok, kRenderbuffer);
        if (!ok) return Value::undefined();
        if (t && t->deleted) return g.undefined(GL_INVALID_OPERATION);
        if (t) t->bound = true;
        g.renderbuffer = t;
        return Value::undefined();
    }, 2, 3},
    {"renderbufferStorage", GL_CALL { return renderbufferStorage(g, enumOf(c, 0), 0, enumOf(c, 1), c.arg(2).toInt(), c.arg(3).toInt()); }, 4, 3},
    {"renderbufferStorageMultisample", GL_CALL { return renderbufferStorage(g, enumOf(c, 0), c.arg(1).toInt(), enumOf(c, 2), c.arg(3).toInt(), c.arg(4).toInt()); }, 5, 2},
    {"getRenderbufferParameter", GL_CALL {
        if (enumOf(c, 0) != GL_RENDERBUFFER) return g.error(GL_INVALID_ENUM), Value::null();
        if (!g.renderbuffer) return g.error(GL_INVALID_OPERATION), Value::null();
        const Level* l = g.renderbuffer->level(0, 0);
        const unsigned name = enumOf(c, 1);
        const Format* f = l ? l->format : nullptr;
        switch (name) {
        case GL_RENDERBUFFER_WIDTH: return Value(double(l ? l->width : 0));
        case GL_RENDERBUFFER_HEIGHT: return Value(double(l ? l->height : 0));
        case GL_RENDERBUFFER_INTERNAL_FORMAT: return Value(double(!f ? unsigned(GL_RGBA4) : f->internal == GL_DEPTH24_STENCIL8 && !g.v2 ? unsigned(GL_DEPTH_STENCIL) : f->internal));
        case GL_RENDERBUFFER_SAMPLES: if (g.v2) return Value(double(g.renderbuffer->samples)); break;
        case GL_RENDERBUFFER_DEPTH_SIZE: return Value(f && f->kind == 'd' && f->internal != GL_STENCIL_INDEX8 ? 24.0 : 0.0);
        case GL_RENDERBUFFER_STENCIL_SIZE: return Value(f && f->stencil ? 8.0 : 0.0);
        case GL_RENDERBUFFER_RED_SIZE: case GL_RENDERBUFFER_GREEN_SIZE: case GL_RENDERBUFFER_BLUE_SIZE: return Value(f && f->kind != 'd' ? 8.0 : 0.0);
        case GL_RENDERBUFFER_ALPHA_SIZE: return Value(f && f->kind != 'd' && !f->noAlpha ? 8.0 : 0.0);
        default: break;
        }
        return g.error(GL_INVALID_ENUM), Value::null();
    }, 2, 3},
    {"getInternalformatParameter", GL_CALL {
        const Format* f = formatOf(enumOf(c, 1));
        if (enumOf(c, 0) != GL_RENDERBUFFER || !f || !f->renderable || enumOf(c, 2) != GL_SAMPLES) return g.error(GL_INVALID_ENUM), Value::null();
        const std::int32_t v[2] = {4, 2};
        return g.typed("Int32Array", v, f->kind == 'f' || f->kind == 'd' ? 8 : 0);
    }, 3, 2},
    {"readBuffer", GL_CALL {
        const unsigned b = enumOf(c, 0);
        if (!g.readBuffer) {
            if (b != GL_BACK && b != GL_NONE) return g.undefined(GL_INVALID_OPERATION);
            g.canvasReadBuffer = b;
        } else {
            if (b != GL_NONE && (b < GL_COLOR_ATTACHMENT0 || b > GL_COLOR_ATTACHMENT7)) return g.undefined(b == GL_BACK ? GL_INVALID_OPERATION : GL_INVALID_ENUM);
            g.readBuffer->readBuffer = b;
        }
        return Value::undefined();
    }, 1, 2},
    {"drawBuffers", drawBuffers, 1, 4},
    {"invalidateFramebuffer", none, 2, 2},
    {"invalidateSubFramebuffer", none, 6, 2},
    {"blitFramebuffer", GL_CALL {
        Renderer::Blit b;
        for (int i = 0; i < 4; ++i) b.source[i] = c.arg(std::size_t(i)).toInt(), b.target[i] = c.arg(std::size_t(i) + 4).toInt();
        const unsigned mask = enumOf(c, 8), filter = enumOf(c, 9);
        if (mask & ~unsigned(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) return g.undefined(GL_INVALID_VALUE);
        if (filter != GL_NEAREST && filter != GL_LINEAR) return g.undefined(GL_INVALID_ENUM);
        if (!g.complete(g.readBuffer) || !g.complete(g.drawBuffer)) return Value::undefined();
        if ((mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) && filter != GL_NEAREST) return g.undefined(GL_INVALID_OPERATION);
        if (!g.readBuffer && !g.drawBuffer) return g.undefined(GL_INVALID_OPERATION);
        if (!g.readBuffer || !g.drawBuffer) g.prepareCanvas();
        b.linear = filter == GL_LINEAR;
        b.state = &g.state;
        b.to = g.drawBuffer.get();
        b.fromCanvas = !g.readBuffer;
        if (g.readBuffer) {
            const unsigned from = g.readBuffer->readBuffer;
            b.from = from ? &g.readBuffer->color[from - GL_COLOR_ATTACHMENT0] : nullptr;
            b.fromDepth = g.readBuffer->depth.texture ? &g.readBuffer->depth : &g.readBuffer->stencil;
            b.color = (mask & GL_COLOR_BUFFER_BIT) && b.from && b.from->image();
            b.depth = (mask & GL_DEPTH_BUFFER_BIT) && g.readBuffer->depth.image();
            b.stencil = (mask & GL_STENCIL_BUFFER_BIT) && g.readBuffer->stencil.image();
        } else {
            b.color = mask & GL_COLOR_BUFFER_BIT, b.depth = mask & GL_DEPTH_BUFFER_BIT, b.stencil = mask & GL_STENCIL_BUFFER_BIT;
        }
        g.renderer->blit(b);
        g.checkLost();
        if (!g.drawBuffer) g.changed();
        return Value::undefined();
    }, 10, 2},

    // --- drawing ---
    {"clear", GL_CALL {
        const unsigned mask = enumOf(c, 0);
        if (mask & ~unsigned(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) return g.undefined(GL_INVALID_VALUE);
        ClearCall call;
        call.color = mask & GL_COLOR_BUFFER_BIT, call.depth = mask & GL_DEPTH_BUFFER_BIT, call.stencil = mask & GL_STENCIL_BUFFER_BIT;
        std::copy(g.state.clearColor, g.state.clearColor + 4, call.values);
        call.depthValue = g.state.clearDepth, call.stencilValue = g.state.clearStencil;
        g.clear(call);
        return Value::undefined();
    }, 1, 3},
    {"clearBufferfv", GL_CALL {
        std::vector<float> v;
        const unsigned buffer = enumOf(c, 0);
        const int at = c.arg(1).toInt();
        const std::size_t from = std::size_t(std::max(c.arg(3).isUndefined() ? 0.0 : c.arg(3).toDouble(), 0.0));
        if (buffer != GL_COLOR && buffer != GL_DEPTH) return g.undefined(GL_INVALID_ENUM);
        if (!g.numbers(c.arg(2), v) || v.size() < from + (buffer == GL_COLOR ? 4 : 1) || at < 0 || at > (buffer == GL_COLOR ? 7 : 0)) return g.undefined(GL_INVALID_VALUE);
        ClearCall call;
        call.color = buffer == GL_COLOR, call.depth = !call.color, call.only = at;
        if (call.color) std::copy_n(v.begin() + std::ptrdiff_t(from), 4, call.values);
        call.depthValue = v[from];
        g.clear(call);
        return Value::undefined();
    }, 3, 2},
    {"clearBufferiv", GL_CALL {
        std::vector<std::int32_t> v;
        const unsigned buffer = enumOf(c, 0);
        const int at = c.arg(1).toInt();
        const std::size_t from = std::size_t(std::max(c.arg(3).isUndefined() ? 0.0 : c.arg(3).toDouble(), 0.0));
        if (buffer != GL_COLOR && buffer != GL_STENCIL) return g.undefined(GL_INVALID_ENUM);
        if (!g.numbers(c.arg(2), v) || v.size() < from + (buffer == GL_COLOR ? 4 : 1) || at < 0 || at > (buffer == GL_COLOR ? 7 : 0)) return g.undefined(GL_INVALID_VALUE);
        ClearCall call;
        call.color = buffer == GL_COLOR, call.stencil = !call.color, call.only = at, call.kind = 'i';
        if (call.color) std::memcpy(call.integers, &v[from], 16);
        call.stencilValue = v[from];
        g.clear(call);
        return Value::undefined();
    }, 3, 2},
    {"clearBufferuiv", GL_CALL {
        std::vector<std::uint32_t> v;
        const int at = c.arg(1).toInt();
        const std::size_t from = std::size_t(std::max(c.arg(3).isUndefined() ? 0.0 : c.arg(3).toDouble(), 0.0));
        if (enumOf(c, 0) != GL_COLOR) return g.undefined(GL_INVALID_ENUM);
        if (!g.numbers(c.arg(2), v) || v.size() < from + 4 || at < 0 || at > 7) return g.undefined(GL_INVALID_VALUE);
        ClearCall call;
        call.color = true, call.only = at, call.kind = 'u';
        std::copy_n(v.begin() + std::ptrdiff_t(from), 4, call.integers);
        g.clear(call);
        return Value::undefined();
    }, 3, 2},
    {"clearBufferfi", GL_CALL {
        if (enumOf(c, 0) != GL_DEPTH_STENCIL) return g.undefined(GL_INVALID_ENUM);
        ClearCall call;
        call.depth = call.stencil = true, call.only = 0;
        call.depthValue = float(c.arg(2).toDouble()), call.stencilValue = c.arg(3).toInt();
        g.clear(call);
        return Value::undefined();
    }, 4, 2},
    {"drawArrays", GL_CALL { g.draw(enumOf(c, 0), c.arg(1).toInt(), c.arg(2).toInt(), 0, 0, 1, false); return Value::undefined(); }, 3, 3},
    {"drawElements", GL_CALL { g.draw(enumOf(c, 0), 0, c.arg(1).toInt(), enumOf(c, 2), c.arg(3).toDouble(), 1, true); return Value::undefined(); }, 4, 3},
    {"drawArraysInstanced", GL_CALL { g.draw(enumOf(c, 0), c.arg(1).toInt(), c.arg(2).toInt(), 0, 0, c.arg(3).toInt(), false, true); return Value::undefined(); }, 4, 4},
    {"drawElementsInstanced", GL_CALL { g.draw(enumOf(c, 0), 0, c.arg(1).toInt(), enumOf(c, 2), c.arg(3).toDouble(), c.arg(4).toInt(), true, true); return Value::undefined(); }, 5, 4},
    {"drawRangeElements", GL_CALL {
        if (enumOf(c, 2) < enumOf(c, 1)) return g.undefined(GL_INVALID_VALUE);
        g.draw(enumOf(c, 0), 0, c.arg(3).toInt(), enumOf(c, 4), c.arg(5).toDouble(), 1, true);
        return Value::undefined();
    }, 6, 2},
    {"readPixels", GL_CALL { return g.readPixels(c); }, 7, 3},

    // --- shaders and programs ---
    {"createShader", GL_CALL {
        const unsigned type = enumOf(c, 0);
        if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) return g.error(GL_INVALID_ENUM), Value::null();
        auto s = std::make_shared<Shader>();
        s->type = type;
        return g.wrap(s);
    }, 1, 3},
    {"deleteShader", deleteObject<Shader, kShader>, 1, 3},
    {"isShader", isObject<Shader, kShader>, 1, 3},
    {"shaderSource", GL_CALL { if (const auto s = g.needed<Shader>(c.arg(0))) s->source = c.arg(1).toString(); return Value::undefined(); }, 2, 3},
    {"getShaderSource", GL_CALL { const auto s = g.needed<Shader>(c.arg(0)); return s ? g.impl->str(s->source) : Value::null(); }, 1, 3},
    {"compileShader", GL_CALL { if (const auto s = g.needed<Shader>(c.arg(0))) g.compile(*s); return Value::undefined(); }, 1, 3},
    {"getShaderInfoLog", GL_CALL { const auto s = g.needed<Shader>(c.arg(0)); return s ? g.impl->str(s->log) : Value::null(); }, 1, 3},
    {"getShaderParameter", GL_CALL {
        const auto s = g.needed<Shader>(c.arg(0));
        if (!s) return Value::null();
        switch (enumOf(c, 1)) {
        case GL_COMPILE_STATUS: return Value(s->compiled);
        case GL_DELETE_STATUS: return Value(s->deleted);
        case GL_SHADER_TYPE: return Value(double(s->type));
        default: return g.error(GL_INVALID_ENUM), Value::null();
        }
    }, 2, 3},
    {"getShaderPrecisionFormat", GL_CALL {
        const unsigned p = enumOf(c, 1);
        if ((enumOf(c, 0) != GL_VERTEX_SHADER && enumOf(c, 0) != GL_FRAGMENT_SHADER) || p < GL_LOW_FLOAT || p > GL_HIGH_INT) return g.error(GL_INVALID_ENUM), Value::null();
        const bool whole = p >= GL_LOW_INT;
        Value o = g.ctx().object();
        o.setPrototype(g.impl->webglPrecisionProto);
        o.defineProperty("rangeMin", Value(whole ? 31.0 : 127.0), script::PropertyFlags::Enumerable);
        o.defineProperty("rangeMax", Value(whole ? 30.0 : 127.0), script::PropertyFlags::Enumerable);
        o.defineProperty("precision", Value(whole ? 0.0 : 23.0), script::PropertyFlags::Enumerable);
        return o;
    }, 2, 3},
    {"createProgram", createObject<Program, kProgram>, 0, 3},
    {"deleteProgram", deleteObject<Program, kProgram>, 1, 3},
    {"isProgram", isObject<Program, kProgram>, 1, 3},
    {"attachShader", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        const auto s = p ? g.needed<Shader>(c.arg(1)) : nullptr;
        if (!s) return Value::undefined();
        std::shared_ptr<Shader>& place = p->shaders[s->type == GL_VERTEX_SHADER ? 0 : 1];
        if (place) return g.undefined(GL_INVALID_OPERATION);
        place = s;
        ++s->uses;
        return Value::undefined();
    }, 2, 3},
    {"detachShader", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        const auto s = p ? g.needed<Shader>(c.arg(1)) : nullptr;
        if (!s) return Value::undefined();
        std::shared_ptr<Shader>& place = p->shaders[s->type == GL_VERTEX_SHADER ? 0 : 1];
        if (place != s) return g.undefined(GL_INVALID_OPERATION);
        --s->uses;
        place.reset();
        return Value::undefined();
    }, 2, 3},
    {"getAttachedShaders", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::null();
        Value list = g.ctx().array();
        for (const auto& s : p->shaders)
            if (s) list.push(g.wrap(s));
        return list;
    }, 1, 3},
    {"bindAttribLocation", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::undefined();
        const std::string name = c.arg(2).toString();
        if (enumOf(c, 1) >= unsigned(kMaxAttributes)) return g.undefined(GL_INVALID_VALUE);
        if (!g.nameAllowed(name)) return Value::undefined();
        if (name.compare(0, 3, "gl_") == 0 || G::reserved(name)) return g.undefined(GL_INVALID_OPERATION);
        p->bound[name] = int(enumOf(c, 1));
        return Value::undefined();
    }, 3, 3},
    {"linkProgram", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (p && g.feedback->program == p) return g.undefined(GL_INVALID_OPERATION);
        if (p) g.link(*p);
        return Value::undefined();
    }, 1, 3},
    {"validateProgram", GL_CALL { if (const auto p = g.needed<Program>(c.arg(0))) p->validated = p->linked; return Value::undefined(); }, 1, 3},
    {"useProgram", GL_CALL {
        bool ok = true;
        const auto p = g.object<Program>(c.arg(0), ok);
        if (!ok) return Value::undefined();
        if (g.writes()) return g.undefined(GL_INVALID_OPERATION);
        if (p == g.program) return Value::undefined();
        if (p && (p->deleted || !p->linked)) return g.undefined(p->deleted ? GL_INVALID_VALUE : GL_INVALID_OPERATION);
        if (g.program) --g.program->uses, G::release(*g.program);
        if (p) ++p->uses;
        g.program = p;
        return Value::undefined();
    }, 1, 3},
    {"getProgramInfoLog", GL_CALL { const auto p = g.needed<Program>(c.arg(0)); return p ? g.impl->str(p->log) : Value::null(); }, 1, 3},
    {"getProgramParameter", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::null();
        switch (enumOf(c, 1)) {
        case GL_LINK_STATUS: return Value(p->linked);
        case GL_DELETE_STATUS: return Value(p->deleted);
        case GL_VALIDATE_STATUS: return Value(p->validated);
        case GL_ATTACHED_SHADERS: return Value(double((p->shaders[0] ? 1 : 0) + (p->shaders[1] ? 1 : 0)));
        case GL_ACTIVE_ATTRIBUTES: return Value(double(p->code.attributes.size()));
        case GL_ACTIVE_UNIFORMS: return Value(double(p->uniforms.size()));
        case GL_ACTIVE_UNIFORM_BLOCKS: if (g.v2) return Value(double(p->blocks.size())); break;
        case GL_TRANSFORM_FEEDBACK_VARYINGS: if (g.v2) return Value(double(p->code.feedback.size())); break;
        case GL_TRANSFORM_FEEDBACK_BUFFER_MODE: if (g.v2) return Value(double(p->linkedSeparate ? GL_SEPARATE_ATTRIBS : GL_INTERLEAVED_ATTRIBS)); break;
        default: break;
        }
        return g.error(GL_INVALID_ENUM), Value::null();
    }, 2, 3},
    {"getActiveAttrib", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::null();
        const unsigned i = enumOf(c, 1);
        if (i >= p->code.attributes.size()) return g.error(GL_INVALID_VALUE), Value::null();
        return activeInfo(g, p->code.attributes[i].name, p->code.attributes[i].type, 1);
    }, 2, 3},
    {"getAttribLocation", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value(-1.0);
        if (!p->linked) return g.error(GL_INVALID_OPERATION), Value(-1.0);
        const std::string name = c.arg(1).toString();
        if (!g.nameAllowed(name)) return Value(-1.0);
        for (const auto& a : p->code.attributes)
            if (a.name == name) return Value(double(a.location));
        return Value(-1.0);
    }, 2, 3},
    {"getActiveUniform", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::null();
        const unsigned i = enumOf(c, 1);
        if (i >= p->uniforms.size()) return g.error(GL_INVALID_VALUE), Value::null();
        const ShaderVariable& v = p->uniforms[i].variable;
        return activeInfo(g, v.name + (v.array ? "[0]" : ""), v.type, v.size);
    }, 2, 3},
    {"getUniformLocation", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::null();
        if (!p->linked) return g.error(GL_INVALID_OPERATION), Value::null();
        std::string name = c.arg(1).toString();
        if (!g.nameAllowed(name) || name.compare(0, 3, "gl_") == 0) return Value::null();
        int element = 0;
        bool indexed = false;
        const auto look = [&]() -> int {
            for (std::size_t i = 0; i < p->uniforms.size(); ++i)
                if (p->uniforms[i].variable.name == name && p->uniforms[i].block < 0) return int(i);
            return -1;
        };
        int at = look();
        if (at < 0 && !name.empty() && name.back() == ']') {
            const std::size_t open = name.rfind('[');
            const std::string digits = open == std::string::npos ? std::string() : name.substr(open + 1, name.size() - open - 2);
            if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) return Value::null();
            element = std::stoi(digits);
            name.resize(open);
            indexed = true;
            at = look();
        }
        if (at < 0) return Value::null();
        const ShaderVariable& v = p->uniforms[std::size_t(at)].variable;
        if (indexed && (!v.array || element >= v.size)) return Value::null();
        auto* l = new Location{p, p->links, at, element};
        Value o = g.ctx().native(&kLocationKey, l, [](void* x) { delete static_cast<Location*>(x); }, l);
        o.setPrototype(g.impl->webglLocationProto);
        return o;
    }, 2, 3},
    {"getUniform", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        auto* l = c.arg(1).isObject() ? static_cast<Location*>(c.arg(1).nativeHandle(&kLocationKey)) : nullptr;
        if (!l) g.impl->throwType("The value is not of type 'WebGLUniformLocation'.");
        if (!p || l->program.lock() != p || l->links != p->links) return g.error(GL_INVALID_OPERATION), Value::null();
        return g.uniformValue(*p, p->uniforms[std::size_t(l->uniform)], l->element);
    }, 2, 3},
    {"getFragDataLocation", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p || !p->linked) return Value(-1.0);
        std::string name = c.arg(1).toString();
        const auto find = [&] { const auto it = p->code.outputLocation.find(name); return it == p->code.outputLocation.end() ? -1.0 : double(it->second); };
        if (name.size() > 3 && name.compare(name.size() - 3, 3, "[0]") == 0 && find() < 0)
            name.resize(name.size() - 3);
        return Value(find());
    }, 2, 2},
    {"uniform1f", GL_CALL { return g.uniformNumbers<float>(c, 1); }, 2, 3}, {"uniform2f", GL_CALL { return g.uniformNumbers<float>(c, 2); }, 3, 3},
    {"uniform3f", GL_CALL { return g.uniformNumbers<float>(c, 3); }, 4, 3}, {"uniform4f", GL_CALL { return g.uniformNumbers<float>(c, 4); }, 5, 3},
    {"uniform1i", GL_CALL { return g.uniformNumbers<std::int32_t>(c, 1); }, 2, 3}, {"uniform2i", GL_CALL { return g.uniformNumbers<std::int32_t>(c, 2); }, 3, 3},
    {"uniform3i", GL_CALL { return g.uniformNumbers<std::int32_t>(c, 3); }, 4, 3}, {"uniform4i", GL_CALL { return g.uniformNumbers<std::int32_t>(c, 4); }, 5, 3},
    {"uniform1ui", GL_CALL { return g.uniformNumbers<std::uint32_t>(c, 1); }, 2, 2}, {"uniform2ui", GL_CALL { return g.uniformNumbers<std::uint32_t>(c, 2); }, 3, 2},
    {"uniform3ui", GL_CALL { return g.uniformNumbers<std::uint32_t>(c, 3); }, 4, 2}, {"uniform4ui", GL_CALL { return g.uniformNumbers<std::uint32_t>(c, 4); }, 5, 2},
    {"uniform1fv", GL_CALL { return g.uniformList<float>(c, 1, 1, 1); }, 2, 3}, {"uniform2fv", GL_CALL { return g.uniformList<float>(c, 2, 1, 1); }, 2, 3},
    {"uniform3fv", GL_CALL { return g.uniformList<float>(c, 3, 1, 1); }, 2, 3}, {"uniform4fv", GL_CALL { return g.uniformList<float>(c, 4, 1, 1); }, 2, 3},
    {"uniform1iv", GL_CALL { return g.uniformList<std::int32_t>(c, 1, 1, 1); }, 2, 3}, {"uniform2iv", GL_CALL { return g.uniformList<std::int32_t>(c, 2, 1, 1); }, 2, 3},
    {"uniform3iv", GL_CALL { return g.uniformList<std::int32_t>(c, 3, 1, 1); }, 2, 3}, {"uniform4iv", GL_CALL { return g.uniformList<std::int32_t>(c, 4, 1, 1); }, 2, 3},
    {"uniform1uiv", GL_CALL { return g.uniformList<std::uint32_t>(c, 1, 1, 1); }, 2, 2}, {"uniform2uiv", GL_CALL { return g.uniformList<std::uint32_t>(c, 2, 1, 1); }, 2, 2},
    {"uniform3uiv", GL_CALL { return g.uniformList<std::uint32_t>(c, 3, 1, 1); }, 2, 2}, {"uniform4uiv", GL_CALL { return g.uniformList<std::uint32_t>(c, 4, 1, 1); }, 2, 2},
    {"uniformMatrix2fv", GL_CALL { return g.uniformList<float>(c, 2, 2, 2); }, 3, 3}, {"uniformMatrix3fv", GL_CALL { return g.uniformList<float>(c, 3, 3, 2); }, 3, 3},
    {"uniformMatrix4fv", GL_CALL { return g.uniformList<float>(c, 4, 4, 2); }, 3, 3},
    {"uniformMatrix2x3fv", GL_CALL { return g.uniformList<float>(c, 3, 2, 2); }, 3, 2}, {"uniformMatrix2x4fv", GL_CALL { return g.uniformList<float>(c, 4, 2, 2); }, 3, 2},
    {"uniformMatrix3x2fv", GL_CALL { return g.uniformList<float>(c, 2, 3, 2); }, 3, 2}, {"uniformMatrix3x4fv", GL_CALL { return g.uniformList<float>(c, 4, 3, 2); }, 3, 2},
    {"uniformMatrix4x2fv", GL_CALL { return g.uniformList<float>(c, 2, 4, 2); }, 3, 2}, {"uniformMatrix4x3fv", GL_CALL { return g.uniformList<float>(c, 3, 4, 2); }, 3, 2},
    {"getUniformBlockIndex", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        const std::string name = c.arg(1).toString();
        if (p)
            for (std::size_t i = 0; i < p->blocks.size(); ++i)
                if (p->blocks[i].name == name) return Value(double(i));
        return Value(double(GL_INVALID_INDEX));
    }, 2, 2},
    {"uniformBlockBinding", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::undefined();
        if (enumOf(c, 1) >= p->blocks.size() || enumOf(c, 2) >= unsigned(kBindings)) return g.undefined(GL_INVALID_VALUE);
        p->blocks[enumOf(c, 1)].binding = enumOf(c, 2);
        return Value::undefined();
    }, 3, 2},
    {"getActiveUniformBlockName", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p || enumOf(c, 1) >= p->blocks.size()) return g.error(p ? GL_INVALID_VALUE : 0), Value::null();
        return g.impl->str(p->blocks[enumOf(c, 1)].name);
    }, 2, 2},
    {"getActiveUniformBlockParameter", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p || enumOf(c, 1) >= p->blocks.size()) return g.error(p ? GL_INVALID_VALUE : 0), Value::null();
        const UniformBlock& b = p->blocks[enumOf(c, 1)];
        switch (enumOf(c, 2)) {
        case GL_UNIFORM_BLOCK_BINDING: return Value(double(b.binding));
        case GL_UNIFORM_BLOCK_DATA_SIZE: return Value(double(b.size));
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS: return Value(double(b.uniforms.size()));
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES: return g.typed("Uint32Array", b.uniforms.data(), b.uniforms.size() * 4);
        case GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER: return Value(b.slot[0] >= 0);
        case GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER: return Value(b.slot[1] >= 0);
        default: return g.error(GL_INVALID_ENUM), Value::null();
        }
    }, 3, 2},
    {"getUniformIndices", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p || !c.arg(1).isObject()) return Value::null();
        Value list = g.ctx().array();
        const std::uint32_t n = std::min<std::uint32_t>(c.arg(1).length(), 10000);
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::string name = c.arg(1).get(k).toString();
            double found = double(GL_INVALID_INDEX);
            for (std::size_t i = 0; i < p->uniforms.size(); ++i)
                if (p->uniforms[i].variable.name == name || (p->uniforms[i].variable.array && p->uniforms[i].variable.name + "[0]" == name)) found = double(i);
            list.push(Value(found));
        }
        return list;
    }, 2, 2},
    {"getActiveUniforms", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        std::vector<std::uint32_t> indices;
        if (!p || !g.numbers(c.arg(1), indices)) return Value::null();
        Value list = g.ctx().array();
        for (const std::uint32_t i : indices) {
            if (i >= p->uniforms.size()) return g.error(GL_INVALID_VALUE), Value::null();
            const Uniform& u = p->uniforms[i];
            const bool block = u.block >= 0;
            unsigned base;
            int rows, cols;
            G::shape(u.variable.type, base, rows, cols);
            switch (enumOf(c, 2)) {
            case GL_UNIFORM_TYPE: list.push(Value(double(u.variable.type))); break;
            case GL_UNIFORM_SIZE: list.push(Value(double(u.variable.size))); break;
            case GL_UNIFORM_BLOCK_INDEX: list.push(Value(double(u.block))); break;
            case GL_UNIFORM_OFFSET: list.push(Value(block ? double(u.variable.offset) : -1.0)); break;
            case GL_UNIFORM_ARRAY_STRIDE: list.push(Value(block ? u.variable.array ? double(u.variable.stride) : 0.0 : -1.0)); break;
            case GL_UNIFORM_MATRIX_STRIDE: list.push(Value(block ? cols > 1 ? 16.0 : 0.0 : -1.0)); break;
            case GL_UNIFORM_IS_ROW_MAJOR: list.push(Value(u.variable.rowMajor)); break;
            default: return g.error(GL_INVALID_ENUM), Value::null();
            }
        }
        return list;
    }, 3, 2},

    // --- queries and syncs ---
    {"createQuery", createObject<Query, kQuery>, 0, 2},
    {"deleteQuery", deleteObject<Query, kQuery>, 1, 2},
    {"isQuery", isObject<Query, kQuery>, 1, 2},
    {"beginQuery", GL_CALL {
        const int place = queryPlace(g, enumOf(c, 0));
        const auto q = place < 0 ? nullptr : g.needed<Query>(c.arg(1));
        if (!q) return Value::undefined();
        if (g.queries[place] || q->active || (q->target && q->target != enumOf(c, 0))) return g.undefined(GL_INVALID_OPERATION);
        q->target = enumOf(c, 0), q->active = q->bound = true, q->ended = false;
        g.queries[place] = q;
        q->primitives = 0;
        if (!place) g.renderer->beginQuery(*q);
        return Value::undefined();
    }, 2, 2},
    {"endQuery", GL_CALL {
        const int place = queryPlace(g, enumOf(c, 0));
        if (place < 0) return Value::undefined();
        if (!g.queries[place]) return g.undefined(GL_INVALID_OPERATION);
        g.renderer->endQuery(*g.queries[place]);
        g.queries[place]->active = false, g.queries[place]->ended = true;
        g.queries[place].reset();
        return Value::undefined();
    }, 1, 2},
    {"getQuery", GL_CALL {
        const int place = queryPlace(g, enumOf(c, 0));
        if (place < 0 || enumOf(c, 1) != GL_CURRENT_QUERY) return g.error(GL_INVALID_ENUM), Value::null();
        return g.wrap(g.queries[place]);
    }, 2, 2},
    {"getQueryParameter", GL_CALL {
        const auto q = g.needed<Query>(c.arg(0));
        if (!q) return Value::null();
        if (!q->ended) return g.error(GL_INVALID_OPERATION), Value::null();
        const unsigned name = enumOf(c, 1);
        if (name != GL_QUERY_RESULT && name != GL_QUERY_RESULT_AVAILABLE) return g.error(GL_INVALID_ENUM), Value::null();
        if (q->target == GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN) return name == GL_QUERY_RESULT ? Value(q->primitives) : Value(true);
        const int result = g.renderer->queryResult(*q, name == GL_QUERY_RESULT);
        return name == GL_QUERY_RESULT ? Value(double(std::max(result, 0))) : Value(result >= 0);
    }, 2, 2},
    {"fenceSync", GL_CALL {
        if (enumOf(c, 0) != GL_SYNC_GPU_COMMANDS_COMPLETE || enumOf(c, 1)) return g.error(enumOf(c, 1) ? GL_INVALID_VALUE : GL_INVALID_ENUM), Value::null();
        return g.wrap(std::make_shared<Plain>(), kSync);
    }, 2, 2},
    {"isSync", isObject<Plain, kSync>, 1, 2},
    {"deleteSync", deleteObject<Plain, kSync>, 1, 2},
    {"clientWaitSync", GL_CALL { return Value(double(g.needed<Plain>(c.arg(0), kSync) ? GL_ALREADY_SIGNALED : GL_WAIT_FAILED)); }, 3, 2},
    {"waitSync", none, 3, 2},
    {"getSyncParameter", GL_CALL {
        if (!g.needed<Plain>(c.arg(0), kSync)) return Value::null();
        switch (enumOf(c, 1)) {
        case GL_OBJECT_TYPE: return Value(double(GL_SYNC_FENCE));
        case GL_SYNC_STATUS: return Value(double(GL_SIGNALED));
        case GL_SYNC_CONDITION: return Value(double(GL_SYNC_GPU_COMMANDS_COMPLETE));
        case GL_SYNC_FLAGS: return Value(0.0);
        default: return g.error(GL_INVALID_ENUM), Value::null();
        }
    }, 2, 2},

    // --- transform feedback ---
    {"createTransformFeedback", createObject<G::Feedback, kFeedback>, 0, 2},
    {"deleteTransformFeedback", deleteObject<G::Feedback, kFeedback>, 1, 2},
    {"isTransformFeedback", isObject<G::Feedback, kFeedback>, 1, 2},
    {"bindTransformFeedback", GL_CALL {
        bool ok = true;
        const auto f = g.object<G::Feedback>(c.arg(1), ok, kFeedback);
        if (!ok) return Value::undefined();
        if (enumOf(c, 0) != GL_TRANSFORM_FEEDBACK) return g.undefined(GL_INVALID_ENUM);
        if ((f && f->deleted) || g.writes()) return g.undefined(GL_INVALID_OPERATION);
        g.feedback = f ? f : g.standardFeedback;
        g.feedback->bound = true;
        return Value::undefined();
    }, 2, 2},
    {"beginTransformFeedback", GL_CALL {
        const unsigned mode = enumOf(c, 0);
        if (mode != GL_POINTS && mode != GL_LINES && mode != GL_TRIANGLES) return g.undefined(GL_INVALID_ENUM);
        if (g.feedback->active || !g.program || !g.program->linked || g.program->code.feedback.empty()) return g.undefined(GL_INVALID_OPERATION);
        for (int i = 0; i < 4; ++i)
            if (G::feedbackStride(*g.program, i) && !g.feedback->buffers[i].buffer) return g.undefined(GL_INVALID_OPERATION);
        g.feedback->active = true, g.feedback->mode = mode, g.feedback->vertices = 0;
        g.feedback->program = g.program;
        ++g.program->uses;
        return Value::undefined();
    }, 1, 2},
    {"endTransformFeedback", GL_CALL {
        GL_UNUSED;
        if (!g.feedback->active) return g.undefined(GL_INVALID_OPERATION);
        g.endFeedback();
        return Value::undefined();
    }, 0, 2},
    {"pauseTransformFeedback", GL_CALL {
        GL_UNUSED;
        if (!g.writes()) return g.undefined(GL_INVALID_OPERATION);
        g.feedback->paused = true;
        return Value::undefined();
    }, 0, 2},
    {"resumeTransformFeedback", GL_CALL {
        GL_UNUSED;
        if (!g.feedback->active || !g.feedback->paused || g.feedback->program != g.program) return g.undefined(GL_INVALID_OPERATION);
        g.feedback->paused = false;
        return Value::undefined();
    }, 0, 2},
    {"transformFeedbackVaryings", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::undefined();
        const unsigned mode = enumOf(c, 2);
        if (mode != GL_INTERLEAVED_ATTRIBS && mode != GL_SEPARATE_ATTRIBS) return g.undefined(GL_INVALID_ENUM);
        std::vector<std::string> names;
        const std::uint32_t n = std::uint32_t(std::clamp(c.arg(1).get("length").toDouble(), 0.0, 1000.0));
        for (std::uint32_t i = 0; i < n; ++i) names.push_back(c.arg(1).get(i).toString());
        if (mode == GL_SEPARATE_ATTRIBS && n > 4) return g.undefined(GL_INVALID_VALUE);
        p->feedback = std::move(names);
        p->feedbackSeparate = mode == GL_SEPARATE_ATTRIBS;
        return Value::undefined();
    }, 3, 2},
    {"getTransformFeedbackVarying", GL_CALL {
        const auto p = g.needed<Program>(c.arg(0));
        if (!p) return Value::null();
        const unsigned i = enumOf(c, 1);
        if (i >= p->code.feedback.size()) return g.error(GL_INVALID_VALUE), Value::null();
        const LinkedShaders::Feedback& f = p->code.feedback[i];
        return activeInfo(g, f.name, f.type, f.size);
    }, 2, 2},
};

/// Calls that a lost context answers too.
const Entry kAlways[] = {
    {"getError", GL_CALL {
        GL_UNUSED;
        if (g.errors.empty()) return Value(0.0);
        const unsigned e = g.errors.front();
        g.errors.pop_front();
        return Value(double(e));
    }, 0, 3},
    {"isContextLost", GL_CALL { GL_UNUSED; return Value(g.lost); }, 0, 3},
    {"getExtension", GL_CALL { return g.lost ? Value::null() : g.extension(c.arg(0).toString()); }, 1, 3},
    {"getSupportedExtensions", GL_CALL {
        GL_UNUSED;
        if (g.lost) return Value::null();
        Value list = g.ctx().array();
        if (g.v2) for (const char* e : kExtensions2) list.push(g.impl->str(e));
        else for (const char* e : kExtensions1) list.push(g.impl->str(e));
        return list;
    }, 0, 3},
    {"getContextAttributes", GL_CALL {
        GL_UNUSED;
        if (g.lost) return Value::null();
        Value o = g.ctx().object();
        o.set("alpha", Value(g.attributes.alpha));
        o.set("antialias", Value(g.renderer->samples() > 0));
        o.set("depth", Value(g.attributes.depth));
        o.set("desynchronized", Value(false));
        o.set("failIfMajorPerformanceCaveat", Value(false));
        o.set("powerPreference", g.impl->str("default"));
        o.set("premultipliedAlpha", Value(g.attributes.premultipliedAlpha));
        o.set("preserveDrawingBuffer", Value(g.attributes.preserveDrawingBuffer));
        o.set("stencil", Value(g.attributes.stencil));
        o.set("xrCompatible", Value(false));
        return o;
    }, 0, 3},
};

}  // namespace

/// The names of the interfaces: each one brings all of them into the page when a script reads it.
void Bindings::Impl::installWebGL()
{
    std::vector<std::string> names = {"WebGLRenderingContext", "WebGL2RenderingContext", "WebGLUniformLocation", "WebGLActiveInfo", "WebGLShaderPrecisionFormat"};
    for (const char* n : kNames)
        names.push_back(n);
    for (const std::string& n : names)
        global.defineAccessor(n, ctx.function(n, [this, n](CallInfo&) {
            makeWebGL();
            return global.get(n);
        }), ctx.function(n, [this, n](CallInfo& c) {
            global.defineProperty(n, c.arg(0), script::PropertyFlags::Hidden);
            return Value::undefined();
        }), script::PropertyFlags::Configurable);
}

void Bindings::Impl::makeWebGL()
{
    if (webglMade)
        return;
    webglMade = true;
    Here here(*this);
    const auto tagged = [this](const char* name, Value& proto) {
        Value c = makeClass(name, proto, Value());
        Value tag = ctx.object();
        tag.set("value", str(name));
        tag.set("configurable", Value(true));
        global.get("Object").get("defineProperty").call({proto, global.get("Symbol").get("toStringTag"), tag});
        return c;
    };
    webglProtos.resize(kKinds);
    for (int i = 0; i < kKinds; ++i)
        tagged(kNames[i], webglProtos[std::size_t(i)]);
    tagged("WebGLUniformLocation", webglLocationProto);
    tagged("WebGLActiveInfo", webglInfoProto);
    tagged("WebGLShaderPrecisionFormat", webglPrecisionProto);
    webglHidden = ctx.object();
    for (int version = 1; version <= 2; ++version) {
        Value& proto = webglContextProto[version - 1];
        Value ctor = tagged(version == 1 ? "WebGLRenderingContext" : "WebGL2RenderingContext", proto);
        const auto self = [this](CallInfo& c) -> WebGLContext& {
            auto* g = static_cast<WebGLContext*>(c.thisValue().nativeHandle(&kGLKey));
            if (!g)
                throwType("Illegal invocation");
            return *g;
        };
        for (const Entry& e : kMethods) {
            const bool own = version == 1 ? (e.versions & 1) != 0 : (e.versions & 6) != 0;
            Value& to = !own && version == 1 && e.versions == 4 ? webglHidden : proto;
            if (!own && e.versions != 4)
                continue;
            // What a lost context answers.
            const std::string n = e.name;
            const Value gone = n.compare(0, 2, "is") == 0 ? Value(false) : n == "getAttribLocation" || n == "getFragDataLocation" ? Value(-1.0)
                               : n == "checkFramebufferStatus" ? Value(double(GL_FRAMEBUFFER_UNSUPPORTED)) : n == "clientWaitSync" ? Value(double(GL_WAIT_FAILED))
                               : n == "getVertexAttribOffset" ? Value(0.0) : n.compare(0, 3, "get") == 0 ? Value::null() : Value::undefined();
            const bool creates = n.compare(0, 6, "create") == 0;  // (a lost context makes objects too: they do nothing)
            method(to, e.name, [self, gone, creates, call = e.call](CallInfo& c) {
                WebGLContext& g = self(c);
                if (g.lost && !creates)
                    return gone;
                return call(g, c);
            }, e.arity);
        }
        for (const Entry& e : kAlways)
            method(proto, e.name, [self, call = e.call](CallInfo& c) { return call(self(c), c); }, e.arity);
        accessor(proto, "canvas", [this, self](CallInfo& c) { return wrap(self(c).element.get()); });
        accessor(proto, "drawingBufferWidth", [self](CallInfo& c) { WebGLContext& g = self(c); g.sync(); return Value(double(g.width)); });
        accessor(proto, "drawingBufferHeight", [self](CallInfo& c) { WebGLContext& g = self(c); g.sync(); return Value(double(g.height)); });
        accessor(proto, "drawingBufferColorSpace", [this](CallInfo&) { return str("srgb"); }, [](CallInfo&) { return Value::undefined(); });
        accessor(proto, "unpackColorSpace", [this](CallInfo&) { return str("srgb"); }, [](CallInfo&) { return Value::undefined(); });
        for (Value* to : {&ctor, &proto}) {
#define WEBGL_DEFINE(name, value) to->defineProperty(#name, Value(double(value)), script::PropertyFlags::Enumerable);
            WEBGL_CONSTANTS_1(WEBGL_DEFINE)
            if (version == 2) {
                WEBGL_CONSTANTS_2(WEBGL_DEFINE)
                WEBGL_DEFINE(TIMEOUT_IGNORED, -1)
            }
#undef WEBGL_DEFINE
        }
    }
}

Value Bindings::Impl::webglContext(Element& e, Value canvas, const std::string& type, const Value& options)
{
    makeWebGL();
    std::shared_ptr<Renderer> renderer = host.platform().createWebGL();
    if (!renderer) {
        fire(e, "webglcontextcreationerror", false, true);
        return Value::null();
    }
    auto* g = new WebGLContext;
    g->impl = this;
    g->alive = alive;
    g->element = Ref<Node>(&e);
    g->renderer = std::move(renderer);
    g->v2 = type == "webgl2";
    if (options.isObject()) {
        const auto read = [&](const char* name, bool& to) {
            if (const Value v = options.get(name); !v.isUndefined())
                to = v.toBool();
        };
        read("alpha", g->attributes.alpha);
        read("depth", g->attributes.depth);
        read("stencil", g->attributes.stencil);
        read("antialias", g->attributes.antialias);
        read("premultipliedAlpha", g->attributes.premultipliedAlpha);
        read("preserveDrawingBuffer", g->attributes.preserveDrawingBuffer);
    }
    Value v = ctx.native(&kGLKey, g, finalizeGL, g);
    g->identity = v.identity();
    v.setPrototype(webglContextProto[g->v2 ? 1 : 0]);
    webgls.push_back(g);
    g->sync(true);
    g->state.viewport[2] = g->state.scissor[2] = g->width, g->state.viewport[3] = g->state.scissor[3] = g->height;
    canvas.defineProperty("__webgl", v, script::PropertyFlags::None);
    v.defineProperty("__canvas", canvas, script::PropertyFlags::None);  // (its listeners live as long as the context)
    return v;
}

WebGLContext* Bindings::Impl::webglOf(Element& e)
{
    if (webgls.empty())
        return nullptr;
    const Value v = wrap(&e).get("__webgl");
    return v.isObject() ? static_cast<WebGLContext*>(v.nativeHandle(&kGLKey)) : nullptr;
}

std::shared_ptr<platform::Image> Bindings::Impl::webglPicture(WebGLContext& g)
{
    g.sync();
    if (!g.lost)
        g.prepareCanvas();
    return g.lost ? nullptr : g.renderer->snapshot(g.attributes.premultipliedAlpha);
}

void Bindings::Impl::webglResized(WebGLContext& g) { g.sync(); }

void Bindings::Impl::updateWebGL()
{
    for (WebGLContext* g : webgls) {
        // (A canvas outside the document is not shown: its content stays for the page.)
        if (!g->listed || !g->element->isConnected())
            continue;
        g->listed = false;
        g->sync();
        g->listed = false;
        ElementRare& r = static_cast<Element*>(g->element.get())->rare();
        if (!r.image)
            r.image = std::make_shared<ImageResource>();
        r.image->image = g->lost ? nullptr : g->renderer->snapshot(g->attributes.premultipliedAlpha);
        g->shown = true;
        g->checkLost();
    }
}

}  // namespace webkit
