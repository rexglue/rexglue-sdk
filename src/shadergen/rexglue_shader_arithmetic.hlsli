#ifndef REXGLUE_SHADER_ARITHMETIC_HLSLI
#define REXGLUE_SHADER_ARITHMETIC_HLSLI

#define REX_FLT_MAX asfloat(0x7f7fffff)
#define REX_INFINITY asfloat(0x7f800000)

#ifdef __METAL_VERSION__

// Metal Shading Language. The code that follows is HLSL text that Apple's compiler reads as
// members of the struct rexProgram. The generated file closes the struct after its main function
// and adds the entry point, which fills the members from its parameters. The constants are read by
// address, as in the Vulkan branch.
#include <metal_stdlib>
using namespace metal;

#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunknown-attributes"

#define __spirv__ 1
#define __SHADER_STAGE_VERTEX 1
#define __SHADER_STAGE_PIXEL 0
#ifdef REX_VERTEX_SHADER
#define __SHADER_TARGET_STAGE __SHADER_STAGE_VERTEX
#else
#define __SHADER_TARGET_STAGE __SHADER_STAGE_PIXEL
#endif

#define REX_OUT(type) thread type&
#define REX_INOUT(type) thread type&
#define REX_BRANCH
#define REX_FLATTEN
#define REX_UNROLL
#define REX_LOOP
#define REX_NOINLINE [[clang::noinline]]
#define REX_TABLE static constexpr constant

#define precise
#define discard discard_fragment()
#define ddx dfdx
#define ddy dfdy
#define ddx_fine dfdx
#define ddy_fine dfdy
#define ddx_coarse dfdx
#define ddy_coarse dfdy
#define lerp mix
#define frac rexFrac

// The element count of a texture heap and of the sampler heap, which bounds the indexes only.
#ifndef REX_TEXTURE_HEAP_SIZE
#define REX_TEXTURE_HEAP_SIZE 65536
#endif
#ifndef REX_SAMPLER_HEAP_SIZE
#define REX_SAMPLER_HEAP_SIZE 2048
#endif

inline uint asuint(uint value) { return value; }
inline uint2 asuint(uint2 value) { return value; }
inline uint3 asuint(uint3 value) { return value; }
inline uint4 asuint(uint4 value) { return value; }
inline uint asuint(int value) { return as_type<uint>(value); }
inline uint2 asuint(int2 value) { return as_type<uint2>(value); }
inline uint3 asuint(int3 value) { return as_type<uint3>(value); }
inline uint4 asuint(int4 value) { return as_type<uint4>(value); }
inline uint asuint(float value) { return as_type<uint>(value); }
inline uint2 asuint(float2 value) { return as_type<uint2>(value); }
inline uint3 asuint(float3 value) { return as_type<uint3>(value); }
inline uint4 asuint(float4 value) { return as_type<uint4>(value); }
inline int asint(int value) { return value; }
inline int2 asint(int2 value) { return value; }
inline int3 asint(int3 value) { return value; }
inline int4 asint(int4 value) { return value; }
inline int asint(uint value) { return as_type<int>(value); }
inline int2 asint(uint2 value) { return as_type<int2>(value); }
inline int3 asint(uint3 value) { return as_type<int3>(value); }
inline int4 asint(uint4 value) { return as_type<int4>(value); }
inline int asint(float value) { return as_type<int>(value); }
inline int2 asint(float2 value) { return as_type<int2>(value); }
inline int3 asint(float3 value) { return as_type<int3>(value); }
inline int4 asint(float4 value) { return as_type<int4>(value); }
inline float asfloat(float value) { return value; }
inline float2 asfloat(float2 value) { return value; }
inline float3 asfloat(float3 value) { return value; }
inline float4 asfloat(float4 value) { return value; }
inline float asfloat(uint value) { return as_type<float>(value); }
inline float2 asfloat(uint2 value) { return as_type<float2>(value); }
inline float3 asfloat(uint3 value) { return as_type<float3>(value); }
inline float4 asfloat(uint4 value) { return as_type<float4>(value); }
inline float asfloat(int value) { return as_type<float>(value); }
inline float2 asfloat(int2 value) { return as_type<float2>(value); }
inline float3 asfloat(int3 value) { return as_type<float3>(value); }
inline float4 asfloat(int4 value) { return as_type<float4>(value); }

// The bit number of the highest set bit as HLSL types it, or 0xFFFFFFFF for 0.
inline uint firstbithigh(uint value) { return 31u - clz(value); }
template <typename T> inline T mad(T a, T b, T c) { return a * b + c; }
template <typename T> inline T rexFrac(T value) { return value - floor(value); }

// The loads by address. A vector is read with the alignment of its components.
namespace vk
{
template <typename T> inline T RawBufferLoad(ulong address, uint alignment = 4) { return *reinterpret_cast<const device T*>(address); }
template <> inline float2 RawBufferLoad<float2>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_float2*>(address); }
template <> inline float3 RawBufferLoad<float3>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_float3*>(address); }
template <> inline float4 RawBufferLoad<float4>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_float4*>(address); }
template <> inline uint2 RawBufferLoad<uint2>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_uint2*>(address); }
template <> inline uint3 RawBufferLoad<uint3>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_uint3*>(address); }
template <> inline uint4 RawBufferLoad<uint4>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_uint4*>(address); }
template <> inline int2 RawBufferLoad<int2>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_int2*>(address); }
template <> inline int3 RawBufferLoad<int3>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_int3*>(address); }
template <> inline int4 RawBufferLoad<int4>(ulong address, uint alignment) { return *reinterpret_cast<const device packed_int4*>(address); }
}

// The three buffer addresses, which the host writes to the buffer of the entry point.
struct PushConstants
{
    ulong VertexShaderConstants;
    ulong PixelShaderConstants;
    ulong SharedConstants;
};

// The textures of the heaps with the methods the HLSL text calls.
struct rexTexture2D
{
    texture2d<float> view;
    void GetDimensions(uint mip, thread uint& width, thread uint& height, thread uint& levelCount) const
    {
        width = view.get_width(mip);
        height = view.get_height(mip);
        levelCount = view.get_num_mip_levels();
    }
    float4 Sample(sampler state, float2 location) const { return view.sample(state, location); }
    float4 SampleBias(sampler state, float2 location, float lodBias) const { return view.sample(state, location, bias(lodBias)); }
    float4 SampleLevel(sampler state, float2 location, float lod) const { return view.sample(state, location, level(lod)); }
    float4 SampleGrad(sampler state, float2 location, float2 gradientH, float2 gradientV) const { return view.sample(state, location, gradient2d(gradientH, gradientV)); }
    float CalculateLevelOfDetailUnclamped(sampler state, float2 location) const { return view.calculate_unclamped_lod(state, location); }
};

struct rexTexture3D
{
    texture3d<float> view;
    float4 Sample(sampler state, float3 location) const { return view.sample(state, location); }
    float4 SampleBias(sampler state, float3 location, float lodBias) const { return view.sample(state, location, bias(lodBias)); }
    float4 SampleLevel(sampler state, float3 location, float lod) const { return view.sample(state, location, level(lod)); }
    float4 SampleGrad(sampler state, float3 location, float3 gradientH, float3 gradientV) const { return view.sample(state, location, gradient3d(gradientH, gradientV)); }
    float CalculateLevelOfDetailUnclamped(sampler state, float3 location) const { return view.calculate_unclamped_lod(state, location); }
};

// The gradients of a cube map sample. The derivatives of the two face coordinates of the location
// go to the components that an Apple GPU reads on the face, both before Metal 4 and from it.
inline gradientcube rexCubeGradient(float3 location, float3 gradientH, float3 gradientV)
{
    float3 size = abs(location);
    bool isX = size.x >= max(size.y, size.z);
    bool isY = size.y >= size.z;
    float3 q = isX ? location.yzx : (isY ? location.xzy : location);
    float3 h = isX ? gradientH.yzx : (isY ? gradientH.xzy : gradientH);
    float3 v = isX ? gradientV.yzx : (isY ? gradientV.xzy : gradientV);
    float4 d = float4(h.xy, v.xy) - (q.xy / q.z).xyxy * float4(h.zz, v.zz);
    return isX ? gradientcube(d.xxy, d.zzw) : (isY ? gradientcube(d.xyy, d.zww) : gradientcube(d.xyx, d.zwz));
}

struct rexTextureCube
{
    texturecube<float> view;
    float4 Sample(sampler state, float3 location) const { return view.sample(state, location); }
    float4 SampleBias(sampler state, float3 location, float lodBias) const { return view.sample(state, location, bias(lodBias)); }
    float4 SampleLevel(sampler state, float3 location, float lod) const { return view.sample(state, location, level(lod)); }
    float4 SampleGrad(sampler state, float3 location, float3 gradientH, float3 gradientV) const { return view.sample(state, location, rexCubeGradient(location, gradientH, gradientV)); }
    float CalculateLevelOfDetailUnclamped(sampler state, float3 location) const { return view.calculate_unclamped_lod(state, location); }
};

// The layer is the z of the location, rounded to the nearest layer as Direct3D does.
struct rexTexture2DArray
{
    texture2d_array<float> view;
    static uint Layer(float layer) { return (uint)max(rint(layer), 0.0f); }
    float4 Sample(sampler state, float3 location) const { return view.sample(state, location.xy, Layer(location.z)); }
    float4 SampleBias(sampler state, float3 location, float lodBias) const { return view.sample(state, location.xy, Layer(location.z), bias(lodBias)); }
    float4 SampleLevel(sampler state, float3 location, float lod) const { return view.sample(state, location.xy, Layer(location.z), level(lod)); }
    float4 SampleGrad(sampler state, float3 location, float2 gradientH, float2 gradientV) const { return view.sample(state, location.xy, Layer(location.z), gradient2d(gradientH, gradientV)); }
    float CalculateLevelOfDetailUnclamped(sampler state, float2 location) const { return view.calculate_unclamped_lod(state, location); }
};

struct rexExactTexture2D
{
    texture2d<uint> view;
    void GetDimensions(uint mip, thread uint& width, thread uint& height, thread uint& levelCount) const
    {
        width = view.get_width(mip);
        height = view.get_height(mip);
        levelCount = view.get_num_mip_levels();
    }
    uint4 Load(int3 location) const { return view.read((uint2)location.xy, (uint)location.z); }
};

struct rexExactTexture3D
{
    texture3d<uint> view;
    void GetDimensions(uint mip, thread uint& width, thread uint& height, thread uint& depth, thread uint& levelCount) const
    {
        width = view.get_width(mip);
        height = view.get_height(mip);
        depth = view.get_depth(mip);
        levelCount = view.get_num_mip_levels();
    }
    uint4 Load(int4 location) const { return view.read((uint3)location.xyz, (uint)location.w); }
};

struct rexExactTexture2DArray
{
    texture2d_array<uint> view;
    void GetDimensions(uint mip, thread uint& width, thread uint& height, thread uint& depth, thread uint& levelCount) const
    {
        width = view.get_width(mip);
        height = view.get_height(mip);
        depth = view.get_array_size();
        levelCount = view.get_num_mip_levels();
    }
    uint4 Load(int4 location) const { return view.read((uint2)location.xy, (uint)location.z, (uint)location.w); }
};

#ifdef REX_METAL_TABLE_OFFSET

// The sample mask of the pipeline. The Metal backend of NRI finds the constant by this name.
constant uint NriPipelineSampleMask [[function_constant(65535)]];

// A table is an array of entries of 24 bytes. The entry point takes the block that holds the
// addresses of the constant blocks and, from the byte REX_METAL_TABLE_OFFSET, of the tables.
template <typename View> struct rexTableEntry
{
    constant uchar* address [[id(0)]];
    View view [[id(1)]];
    ulong metadata [[id(2)]];
};

struct rexSamplerEntry
{
    sampler state [[id(0)]];
    ulong unused [[id(1)]];
    ulong metadata [[id(2)]];
};

struct rexRootData
{
    PushConstants constants;
#if REX_METAL_TABLE_OFFSET > 24
    uchar reserved[REX_METAL_TABLE_OFFSET - 24];
#endif
    constant rexTableEntry<texture2d<float> >* texture2D;
    constant rexTableEntry<texture3d<float> >* texture3D;
    constant rexTableEntry<texturecube<float> >* textureCube;
    constant rexTableEntry<texture2d_array<float> >* texture2DArray;
    constant rexSamplerEntry* samplers;
};

template <typename View, typename Texture> struct rexHeap
{
    constant rexTableEntry<View>* buffer;
    Texture operator[](uint index) const { return Texture{buffer[index].view}; }
};

struct rexSamplerHeap
{
    constant rexSamplerEntry* buffer;
    sampler operator[](uint index) const { return buffer[index].state; }
};

#else

// A heap is an argument buffer that holds one array, which the entry point takes as a buffer.
template <typename View> struct rexHeapBuffer
{
    array<View, REX_TEXTURE_HEAP_SIZE> views;
};

struct rexSamplerHeapBuffer
{
    array<sampler, REX_SAMPLER_HEAP_SIZE> states;
};

typedef rexHeapBuffer<texture2d<float> > rexTexture2DHeapBuffer;
typedef rexHeapBuffer<texture3d<float> > rexTexture3DHeapBuffer;
typedef rexHeapBuffer<texturecube<float> > rexTextureCubeHeapBuffer;
typedef rexHeapBuffer<texture2d_array<float> > rexTexture2DArrayHeapBuffer;
typedef rexHeapBuffer<texture2d<uint> > rexExactTexture2DHeapBuffer;
typedef rexHeapBuffer<texture3d<uint> > rexExactTexture3DHeapBuffer;
typedef rexHeapBuffer<texture2d_array<uint> > rexExactTexture2DArrayHeapBuffer;

template <typename View, typename Texture> struct rexHeap
{
    const device rexHeapBuffer<View>* buffer;
    Texture operator[](uint index) const { return Texture{buffer->views[index]}; }
};

struct rexSamplerHeap
{
    const device rexSamplerHeapBuffer* buffer;
    sampler operator[](uint index) const { return buffer->states[index]; }
};

#endif

struct rexProgram
{

PushConstants g_PushConstants;
rexHeap<texture2d<float>, rexTexture2D> g_Texture2DDescriptorHeap;
rexHeap<texture3d<float>, rexTexture3D> g_Texture3DDescriptorHeap;
rexHeap<texturecube<float>, rexTextureCube> g_TextureCubeDescriptorHeap;
rexHeap<texture2d_array<float>, rexTexture2DArray> g_Texture2DArrayDescriptorHeap;
rexSamplerHeap g_SamplerDescriptorHeap;
rexHeap<texture2d<uint>, rexExactTexture2D> g_ExactTexture2DDescriptorHeap;
rexHeap<texture3d<uint>, rexExactTexture3D> g_ExactTexture3DDescriptorHeap;
rexHeap<texture2d_array<uint>, rexExactTexture2DArray> g_ExactTextureCubeDescriptorHeap;
rexHeap<texture2d_array<uint>, rexExactTexture2DArray> g_ExactTexture2DArrayDescriptorHeap;

// HLSL takes the condition first.
template <typename Condition, typename Value> static Value select(Condition condition, Value ifTrue, Value ifFalse)
{
    return metal::select(ifFalse, ifTrue, condition);
}

#else

#define REX_OUT(type) out type
#define REX_INOUT(type) inout type
#define REX_BRANCH [branch]
#define REX_FLATTEN [flatten]
#define REX_UNROLL [unroll]
#define REX_LOOP [loop]
#define REX_NOINLINE [noinline]
#define REX_TABLE static const

#ifdef __spirv__

struct PushConstants
{
    uint64_t VertexShaderConstants;
    uint64_t PixelShaderConstants;
    uint64_t SharedConstants;
};

struct PushConstantWords
{
    uint2 VertexShaderConstants;
    uint2 PixelShaderConstants;
    uint2 SharedConstants;
};

[[vk::push_constant]] ConstantBuffer<PushConstantWords> g_PushConstantWords;

uint64_t rexMakeAddress(uint2 words)
{
    return (uint64_t(words.y) << 32) | uint64_t(words.x);
}

static const PushConstants g_PushConstants = {
    rexMakeAddress(g_PushConstantWords.VertexShaderConstants),
    rexMakeAddress(g_PushConstantWords.PixelShaderConstants),
    rexMakeAddress(g_PushConstantWords.SharedConstants)
};

#endif

#endif

#include "shared_constants.hlsli"

#ifdef __spirv__

#define g_Booleans(i) (g_BooleansArray((i) / 4)[(i) % 4])

#else

#define g_Booleans(i) (g_BooleansArray[(i) / 4][(i) % 4])

#endif

#define BOOL_BIT(n) ((g_Booleans((n) / 32u) & (1u << ((n) & 31u))) != 0)

void rexAlphaTestCompare(uint function, float reference, float alpha)
{
    if (function == 7u)
    {
        return;
    }
    uint alphaBits = asuint(alpha);
    uint referenceBits = asuint(reference);
    bool unordered = max(alphaBits & 0x7FFFFFFFu, referenceBits & 0x7FFFFFFFu) > 0x7F800000u;
    bool equal = alphaBits == referenceBits || ((alphaBits | referenceBits) & 0x7FFFFFFFu) == 0u;
    bool less = (int)(alphaBits & referenceBits) < 0 || (int)alphaBits < (int)referenceBits;
    uint relation = equal ? 2u : (less ? 1u : 4u);
    bool pass = unordered ? function == 5u : (function & relation) != 0u;
    if (!pass)
    {
        discard;
    }
}

#define rexAlphaTest(alpha) rexAlphaTestCompare(g_AlphaTestFunction, g_AlphaTestReference, (alpha))

float4 cube(float4 value, float4 negated, float4 compare, float3 twice)
{
    float x = value.x;
    float y = value.y;
    float z = value.z;
    float t;
    float s;
    float major;
    float doubled;
    float face;
    if (abs(compare.z) >= abs(compare.x) && abs(compare.z) >= abs(compare.y))
    {
        t = negated.y;
        s = compare.z < 0.0 ? negated.x : x;
        major = z;
        doubled = twice.z;
        face = compare.z < 0.0 ? 5.0 : 4.0;
    }
    else if (abs(compare.y) >= abs(compare.x))
    {
        t = compare.y < 0.0 ? negated.z : z;
        s = x;
        major = y;
        doubled = twice.y;
        face = compare.y < 0.0 ? 3.0 : 2.0;
    }
    else
    {
        t = negated.y;
        s = compare.x < 0.0 ? z : negated.z;
        major = x;
        doubled = twice.x;
        face = compare.x < 0.0 ? 1.0 : 0.0;
    }
    doubled = max(min(doubled, REX_FLT_MAX), -REX_FLT_MAX);
    doubled = abs(major) <= REX_FLT_MAX ? doubled : major;
    doubled = major == 0.0 ? 0.0 : doubled;
    return float4(t, s, doubled, face);
}

float4 cube(float4 value)
{
    return cube(value, -value, value, value.xyz * 2.0);
}

// The host max and min for DXIL. For SPIR-V a compare, which gives b for a NaN in either operand.
template<typename T> T rexMax(T a, T b)
{
#ifdef __spirv__
    return select(a >= b, a, b);
#else
    return max(a, b);
#endif
}

template<typename T> T rexMin(T a, T b)
{
#ifdef __spirv__
    return select(a < b, a, b);
#else
    return min(a, b);
#endif
}

int rexAddress(float value)
{
    return (int)(value >= -256.0 ? min(value, 256.0) : -256.0);
}

#endif
