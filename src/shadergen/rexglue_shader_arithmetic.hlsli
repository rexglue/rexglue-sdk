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

[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;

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

float4 cube(float4 value)
{
    float x = value.x;
    float y = value.y;
    float z = value.z;
    float t;
    float s;
    float major;
    float face;
    if (abs(z) >= abs(x) && abs(z) >= abs(y))
    {
        t = -y;
        s = z < 0.0 ? -x : x;
        major = z;
        face = z < 0.0 ? 5.0 : 4.0;
    }
    else if (abs(y) >= abs(x))
    {
        t = y < 0.0 ? -z : z;
        s = x;
        major = y;
        face = y < 0.0 ? 3.0 : 2.0;
    }
    else
    {
        t = -y;
        s = x < 0.0 ? z : -z;
        major = x;
        face = x < 0.0 ? 1.0 : 0.0;
    }
    float doubled = max(min(2.0 * major, REX_FLT_MAX), -REX_FLT_MAX);
    doubled = abs(major) <= REX_FLT_MAX ? doubled : major;
    doubled = major == 0.0 ? 0.0 : doubled;
    return float4(t, s, doubled, face);
}

template<typename T> T rexMul(T a, T b)
{
    return select(min(asuint(a) & 0x7F800000u, asuint(b) & 0x7F800000u) == 0u, (T)0.0, a * b);
}

template<typename T> T rexMax(T a, T b)
{
    return select(a >= b, a, b);
}

template<typename T> T rexMin(T a, T b)
{
    return select(a < b, a, b);
}

float rexMaxNum(float a, float b)
{
    return (a >= b || (asuint(b) & 0x7FFFFFFFu) > 0x7F800000u) ? a : b;
}

int rexAddress(float value)
{
    return (int)(value >= -256.0 ? min(value, 256.0) : -256.0);
}

#endif
