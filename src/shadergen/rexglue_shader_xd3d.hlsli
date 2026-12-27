// The header of the XD3D layout. With REX_GEOMETRY_SHADER defined it holds the geometry
// shader that expands points (1) or rectangles (2) or applies the user clip planes (3), after the
// declarations shadergen writes.
// With REX_FULLSCREEN_CONSTANTS defined as a struct of the project, it holds the declarations of
// a full screen pass.

#ifdef REX_GEOMETRY_SHADER

#if REX_GEOMETRY_SHADER == 1

[maxvertexcount(4)]
void main(point rexGeometryInput input[1], inout TriangleStream<rexGeometryOutput> stream)
{
    float size = clamp(input[0].pointSize, (float)g_PointSizeMin * 0.125,
                       (float)g_PointSizeMax * 0.125);
    float4 center = input[0].position;
    // Half a pixel in clip space is 1 divided by the viewport size.
    float2 extent = size * abs(g_HalfPixelOffset) * center.w;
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

#ifdef __spirv__
#define rexClipPlane(i) g_ClipPlanes(i)
#else
#define rexClipPlane(i) g_ClipPlanes[i]
#endif

struct rexClippedOutput
{
    float4 position : SV_Position;
    rexInterpolators interpolators;
    float4 clipDistances0 : SV_ClipDistance0;
    float2 clipDistances1 : SV_ClipDistance1;
};

// A disabled plane is 0 and clips nothing.
[maxvertexcount(3)]
void main(triangle rexGeometryInput input[3], inout TriangleStream<rexClippedOutput> stream)
{
    [unroll] for (uint i = 0u; i < 3u; ++i)
    {
        float4 position = input[i].position;
        rexClippedOutput output;
        output.position = position;
        output.interpolators = input[i].interpolators;
        output.clipDistances0 = float4(dot(position, rexClipPlane(0)), dot(position, rexClipPlane(1)),
                                       dot(position, rexClipPlane(2)), dot(position, rexClipPlane(3)));
        output.clipDistances1 = float2(dot(position, rexClipPlane(4)), dot(position, rexClipPlane(5)));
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

// The host has this sampler when RenderDevice::HasComparisonSampler returns true.
#ifdef __spirv__
[[vk::binding(0, 4)]]
#endif
SamplerComparisonState g_ComparisonSampler : register(s0, space10);

// With g_AlphaToCoverage set, the alpha of a pixel that passes the test gives its coverage.
#undef rexAlphaTest
#define rexAlphaTest(alpha) \
    { \
        float coverage = saturate(((alpha) - g_AlphaTestReference) / max(fwidth(alpha), 0.0001) + 0.5); \
        rexAlphaTestCompare(g_AlphaTestFunction, g_AlphaTestReference, (alpha)); \
        if (g_AlphaToCoverage != 0u) \
        { \
            oC0.w = coverage; \
        } \
    }

#endif

#endif
