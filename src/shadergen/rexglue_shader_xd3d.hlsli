// The header of the XD3D layout. With REX_GEOMETRY_SHADER defined it holds the geometry
// shader that expands points (1) or rectangles (2), applies the user clip planes to triangles (3)
// or lines (4), or expands the points that the user clip planes keep (5), after the declarations
// shadergen writes.
// With REX_FULLSCREEN_CONSTANTS defined as a struct of the project, it holds the declarations of
// a full screen pass.
// With REX_REPLACEMENT_SHADER defined, a shader of the project reads the float constants and the
// descriptor indexes of the draw by their numbers.

#ifdef REX_GEOMETRY_SHADER

#if REX_GEOMETRY_SHADER >= 3

#ifdef __spirv__
#define rexClipPlane(i) g_ClipPlanes(i)
#else
#define rexClipPlane(i) g_ClipPlanes[i]
#endif

struct rexClipDistances
{
    float4 planes0;
    float2 planes1;
};

// A disabled plane is 0 and clips nothing.
rexClipDistances rexGetClipDistances(float4 position)
{
    rexClipDistances distances;
    distances.planes0 = float4(dot(position, rexClipPlane(0)), dot(position, rexClipPlane(1)),
                               dot(position, rexClipPlane(2)), dot(position, rexClipPlane(3)));
    distances.planes1 = float2(dot(position, rexClipPlane(4)), dot(position, rexClipPlane(5)));
    return distances;
}

bool rexIsAnyNegative(rexClipDistances distances)
{
    return any(distances.planes0 < 0.0) || any(distances.planes1 < 0.0);
}

#endif

#if REX_GEOMETRY_SHADER == 1 || REX_GEOMETRY_SHADER == 5

[maxvertexcount(4)]
void main(point rexGeometryInput input[1], inout TriangleStream<rexGeometryOutput> stream)
{
#if REX_GEOMETRY_SHADER == 5
    // The planes keep or remove a whole point by its center.
    if (rexIsAnyNegative(rexGetClipDistances(input[0].position)))
    {
        return;
    }
#endif
    float size = clamp(input[0].pointSize, (float)g_PointSizeMin * 0.125,
                       (float)g_PointSizeMax * 0.125);
    float4 center = input[0].position;
    float2 extent = size * g_HalfPixelSize * center.w;
#ifdef __spirv__
    // The vertex shaders negate y.
    const float top = -1.0;
#else
    const float top = 1.0;
#endif
    rexGeometryOutput output;
    output.interpolators = input[0].interpolators;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        float2 corner = float2(i & 1u, i >> 1u);
        output.position = center;
        output.position.x += (corner.x * 2.0 - 1.0) * extent.x;
        output.position.y += (1.0 - corner.y * 2.0) * extent.y * top;
#ifdef REX_POINT_COORD
        output.interpolators.REX_POINT_COORD = float4(corner, 0.0, 0.0);
#endif
        stream.Append(output);
    }
}

#elif REX_GEOMETRY_SHADER == 2

[maxvertexcount(4)]
void main(triangle rexGeometryInput input[3], inout TriangleStream<rexGeometryOutput> stream)
{
    float2 p0 = input[0].position.xy / input[0].position.w;
    float2 p1 = input[1].position.xy / input[1].position.w;
    float2 p2 = input[2].position.xy / input[2].position.w;
    float length01 = dot(p1 - p0, p1 - p0);
    float length12 = dot(p2 - p1, p2 - p1);
    float length20 = dot(p0 - p2, p0 - p2);
    // The vertex opposite the longest edge comes first.
    uint first = 0u;
    if (length20 > length12 && length20 >= length01)
    {
        first = 1u;
    }
    else if (length01 > length12 && length01 > length20)
    {
        first = 2u;
    }
    rexGeometryInput a = input[first];
    rexGeometryInput b = input[(first + 1u) % 3u];
    rexGeometryInput c = input[(first + 2u) % 3u];
    rexGeometryOutput output;
    output.position = a.position;
    output.interpolators = a.interpolators;
    stream.Append(output);
    output.position = b.position;
    output.interpolators = b.interpolators;
    stream.Append(output);
    output.position = c.position;
    output.interpolators = c.interpolators;
    stream.Append(output);
    output.position = b.position + c.position - a.position;
    output.interpolators = rexExtrapolate(a.interpolators, b.interpolators, c.interpolators);
    stream.Append(output);
}

#else

#if REX_GEOMETRY_SHADER == 3
#define REX_CLIP_VERTICES 3
#define REX_CLIP_INPUT triangle
#define REX_CLIP_STREAM TriangleStream
#else
#define REX_CLIP_VERTICES 2
#define REX_CLIP_INPUT line
#define REX_CLIP_STREAM LineStream
#endif

struct rexClippedOutput
{
    float4 position : SV_Position;
    rexInterpolators interpolators;
    float4 clipDistances0 : SV_ClipDistance0;
    float2 clipDistances1 : SV_ClipDistance1;
};

[maxvertexcount(REX_CLIP_VERTICES)]
void main(REX_CLIP_INPUT rexGeometryInput input[REX_CLIP_VERTICES],
          inout REX_CLIP_STREAM<rexClippedOutput> stream)
{
    rexClipDistances distances[REX_CLIP_VERTICES];
    rexClipDistances largest = rexGetClipDistances(input[0].position);
    distances[0] = largest;
    [unroll] for (uint i = 1u; i < REX_CLIP_VERTICES; ++i)
    {
        distances[i] = rexGetClipDistances(input[i].position);
        largest.planes0 = max(largest.planes0, distances[i].planes0);
        largest.planes1 = max(largest.planes1, distances[i].planes1);
    }
    const bool cullOnly = g_ClipPlaneCullOnly != 0u;
    // Every vertex is beyond one plane.
    if (cullOnly && rexIsAnyNegative(largest))
    {
        return;
    }
    [unroll] for (uint j = 0u; j < REX_CLIP_VERTICES; ++j)
    {
        rexClippedOutput output;
        output.position = input[j].position;
        output.interpolators = input[j].interpolators;
        output.clipDistances0 = cullOnly ? float4(0.0, 0.0, 0.0, 0.0) : distances[j].planes0;
        output.clipDistances1 = cullOnly ? float2(0.0, 0.0) : distances[j].planes1;
        stream.Append(output);
    }
}

#endif

#elif defined(REX_FULLSCREEN_CONSTANTS)

#ifndef REXGLUE_SHADER_XD3D_FULLSCREEN_HLSLI
#define REXGLUE_SHADER_XD3D_FULLSCREEN_HLSLI

// A pixel shader of a pass declares its inputs in this order:
//     float2 texcoord : TEXCOORD0, float4 position : SV_Position
// The constants take at most 80 bytes. On Vulkan they start at byte 40 of the push constants,
// which needs -fvk-use-dx-layout and the scalar block layout of the device.

#ifdef __spirv__

struct rexFullscreenPushConstants
{
    [[vk::offset(24)]] uint textureIndex0;
    [[vk::offset(28)]] uint textureIndex1;
    [[vk::offset(32)]] uint textureIndex2;
    [[vk::offset(36)]] uint textureIndex3;
    [[vk::offset(40)]] REX_FULLSCREEN_CONSTANTS constants;
};

[[vk::push_constant]] ConstantBuffer<rexFullscreenPushConstants> g_FullscreenPushConstants;

#define g_FullscreenTextureIndexes                                                     \
    uint4(g_FullscreenPushConstants.textureIndex0, g_FullscreenPushConstants.textureIndex1, \
          g_FullscreenPushConstants.textureIndex2, g_FullscreenPushConstants.textureIndex3)
#define g_FullscreenConstants g_FullscreenPushConstants.constants

#else

cbuffer rexFullscreenRootConstants : register(b3, space10)
{
    uint4 g_FullscreenTextureIndexes;
    REX_FULLSCREEN_CONSTANTS g_FullscreenConstants;
};

#endif

Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
Texture3D<float4> g_Texture3DDescriptorHeap[] : register(t0, space1);
TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space2);
SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);
#ifdef __spirv__
[[vk::binding(1, 1)]]
#endif
Texture2DArray<float4> g_Texture2DArrayDescriptorHeap[] : register(t0, space4);

// The host has this sampler when RenderDevice::HasComparisonSampler returns true.
#ifdef __spirv__
[[vk::binding(0, 4)]]
#endif
SamplerComparisonState g_ComparisonSampler : register(s0, space10);

struct rexFullscreenOutput
{
    float2 texcoord : TEXCOORD0;
    float4 position : SV_Position;
};

// One triangle that covers the target. The texture coordinate is 0 at the top left corner.
rexFullscreenOutput rexFullscreenVertex(uint vertexIndex : SV_VertexID)
{
    rexFullscreenOutput output;
    output.texcoord = float2((vertexIndex << 1) & 2, vertexIndex & 2);
#ifdef __spirv__
    output.position = float4(output.texcoord * 2.0 - 1.0, 0.0, 1.0);
#else
    output.position = float4(output.texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
#endif
    return output;
}

#endif

#else

#ifndef REXGLUE_SHADER_XD3D_HLSLI
#define REXGLUE_SHADER_XD3D_HLSLI

#include "rexglue_shader.hlsli"

#ifdef __spirv__
#define rexVertexInputType(i) (g_VertexInputTypes((i) / 4)[(i) % 4])
#define rexLoopConstant(i) g_LoopConstants(i)
#else
#define rexVertexInputType(i) (g_VertexInputTypes[(i) / 4][(i) % 4])
#define rexLoopConstant(i) g_LoopConstants[i]
#endif

#ifdef REX_REPLACEMENT_SHADER

#ifdef __spirv__

#define g_VertexConstants(i) \
    vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + (i) * 16, 0x10)
#define g_PixelConstants(i) \
    vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + (i) * 16, 0x10)
#define rexDescriptorIndex(table, slot) \
    vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + (table) * 128 + (slot) * 4)

#else

cbuffer VertexShaderConstants : register(b0, space10)
{
    float4 rexVertexConstants[256];
};

cbuffer PixelShaderConstants : register(b1, space10)
{
    float4 rexPixelConstants[256];
};

cbuffer SharedConstants : register(b2, space10)
{
    uint4 rexDescriptorIndexes[32] : packoffset(c0);
    REX_SHARED_CONSTANT_MEMBERS
};

#define g_VertexConstants(i) rexVertexConstants[i]
#define g_PixelConstants(i) rexPixelConstants[i]
#define rexDescriptorIndex(table, slot) \
    (rexDescriptorIndexes[(table) * 8 + (slot) / 4][(slot) % 4])

#endif

#define g_Texture2DIndexes(slot) rexDescriptorIndex(0, slot)
#define g_Texture3DIndexes(slot) rexDescriptorIndex(1, slot)
#define g_TextureCubeIndexes(slot) rexDescriptorIndex(2, slot)
#define g_SamplerIndexes(slot) rexDescriptorIndex(3, slot)

#endif

// The host has this sampler when RenderDevice::HasComparisonSampler returns true.
#ifdef __spirv__
[[vk::binding(0, 4)]]
#endif
SamplerComparisonState g_ComparisonSampler : register(s0, space10);

float rexAlphaTestCoverage(uint function, float reference, float alpha, float alphaWidth)
{
    uint order = function & 5u;
    // True for a width of 0, an infinity and a NaN.
    bool isFlat = asuint(alphaWidth) - 1u >= 0x7F7FFFFFu;
    if (isFlat || (order != 1u && order != 4u))
    {
        rexAlphaTestCompare(function, reference, alpha);
        return function == 7u ? alpha : 1.0;
    }
    float margin = order == 4u ? alpha - reference : reference - alpha;
    float coverage = saturate(margin / max(alphaWidth, 0.0001) + 0.5);
    if (coverage == 0.0)
    {
        discard;
    }
    return coverage;
}

// With g_AlphaToCoverage set, the distance of the alpha from the reference gives the coverage of a
// pixel, half of it at the reference. Without an alpha test the alpha is the coverage.
#undef rexAlphaTest
#define rexAlphaTest(alpha) \
    { \
        if (g_AlphaToCoverage != 0u) \
        { \
            oC0.w = rexAlphaTestCoverage(g_AlphaTestFunction, g_AlphaTestReference, (alpha), \
                                         fwidth(alpha)); \
        } \
        else \
        { \
            rexAlphaTestCompare(g_AlphaTestFunction, g_AlphaTestReference, (alpha)); \
        } \
    }

#endif

#endif
