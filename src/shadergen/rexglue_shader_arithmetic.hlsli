#ifndef REXGLUE_SHADER_ARITHMETIC_HLSLI
#define REXGLUE_SHADER_ARITHMETIC_HLSLI

#define REX_FLT_MAX asfloat(0x7f7fffff)
#define REX_INFINITY asfloat(0x7f800000)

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

#define rexMul(a, b)                                                                     \
    select(min(asuint(a) & 0x7FFFFFFFu, asuint(b) & 0x7FFFFFFFu) < 0x00800000u,          \
           asfloat(asuint(a) & 0u), (a) * (b))

// The product with a factor k that is finite and not a zero or a denormal.
#define rexMulK(a, k) \
    select((asuint(a) & 0x7FFFFFFFu) < 0x00800000u, asfloat(asuint(a) & 0u), (a) * (k))

// A NaN in either operand gives b.
template<typename T> T rexMax(T a, T b)
{
    return select(max(asuint(a) & 0x7FFFFFFFu, asuint(b) & 0x7FFFFFFFu) > 0x7F800000u, b,
                  select(a >= b, a, b));
}

template<typename T> T rexMin(T a, T b)
{
    return select(max(asuint(a) & 0x7FFFFFFFu, asuint(b) & 0x7FFFFFFFu) > 0x7F800000u, b,
                  select(a < b, a, b));
}

int rexAddress(float value)
{
    return (int)(value >= -256.0 ? min(value, 256.0) : -256.0);
}

#endif
