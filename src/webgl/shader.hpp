// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The shaders of WebGL (WEBKIT_WITH_WEBGL): GLSL ES 1.00 and 3.00 in, HLSL (shader model 5) out. A page's shader never
// reaches the system as it is: this parser checks its names and types, and writes the HLSL itself.
//
// A matrix of GLSL (columns) is the transposed matrix in HLSL: column i of GLSL is row i of HLSL, so m[i] and the
// constructors stay as they are, and a product changes its order. All uniforms have the layout std140.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace webkit::webgl {

/// A variable that the program shows to the page. `type` is the enum of WebGL (FLOAT_VEC4, SAMPLER_2D ...).
struct ShaderVariable
{
    std::string name;  ///< as in the source; a member of a struct is "s.member" or "s[2].member"
    std::string hlsl;  ///< the name in the HLSL
    std::string hlslType;
    unsigned type = 0;
    int size = 1;       ///< the elements of an array
    bool array = false;
    bool used = false;  ///< the code refers to it
    bool flat = false;
    bool invariant = false;
    int location = -1;  ///< of layout(location = n)
    int offset = 0;     ///< of a uniform in its buffer, in bytes
    int stride = 0;     ///< from one element of the array to the next, in bytes
    bool rowMajor = false;
};

struct ShaderBlock
{
    std::string name, hlsl;
    std::string text;  ///< the members in HLSL
    int size = 0;
    bool used = false;
    std::vector<ShaderVariable> members;
};

struct ShaderCode
{
    bool ok = false;
    std::string log;
    bool vertex = false;
    int version = 100;
    std::string structs, body;  ///< HLSL without its entry point
    std::string uniformText;    ///< the members of the buffer of the uniforms outside blocks
    int uniformBytes = 0;
    std::vector<ShaderVariable> inputs, outputs;  ///< attributes and varyings, varyings and colors
    std::vector<ShaderVariable> uniforms, samplers;
    std::vector<ShaderBlock> blocks;
    std::set<std::string> builtins;  ///< the gl_ variables that the code uses
    bool broadcast = false;          ///< gl_FragColor is for all colors (GL_EXT_draw_buffers)
    bool fetches = false;            ///< it uses texelFetch or textureSize
    bool ieee = false;               ///< it tests for NaN or infinity
};

struct ShaderOptions
{
    bool vertex = false;
    bool webgl2 = false;
    std::vector<std::string> extensions;  ///< that are on, as GLSL names them (GL_OES_standard_derivatives)
    int maxDrawBuffers = 8;
};

ShaderCode translateShader(const std::string& source, const ShaderOptions& options);

/// A program: two shaders whose variables match.
struct LinkedShaders
{
    bool ok = false;
    std::string log;
    std::string vertex, geometry, pixel;  ///< HLSL; each has the entry point `main`. `geometry`: for points
    struct Attribute
    {
        std::string name;
        unsigned type = 0;
        int location = -1, locations = 1;
    };
    std::vector<Attribute> attributes;
    int samplerSlots[2] = {0, 0};
    std::map<std::string, int> samplerSlot[2];  ///< the first slot of a sampler, by stage (0 vertex, 1 pixel)
    std::map<std::string, int> blockSlot[2];    ///< the constant buffer of a block, by stage
    std::map<std::string, int> outputLocation;
    std::map<int, unsigned> outputType;  ///< the type of a color by its location
    /// What the transform feedback writes for each vertex.
    struct Feedback
    {
        std::string name;
        unsigned type = 0;
        int size = 1, components = 0;  ///< components: 32-bit numbers in all
        bool array = false;
    };
    std::vector<Feedback> feedback;
    std::vector<int> feedbackParts;  ///< the numbers in each result of `feedbackVertex`
    std::string feedbackVertex;      ///< HLSL
};
/// `feedback`: the names for the transform feedback.
LinkedShaders linkShaders(const ShaderCode& vertex, const ShaderCode& fragment, const std::map<std::string, int>& bound, const std::vector<std::string>& feedback);

inline constexpr int kMaxAttributes = 16;
inline constexpr int kMaxSamplers = 16;  ///< for a stage
inline constexpr int kMaxVaryings = 15;  ///< vectors of four
inline constexpr int kDriverSlot = 13;   ///< the constant buffer with the values of this engine

}  // namespace webkit::webgl
