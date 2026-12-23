#ifndef REXGLUE_SHADER_TEXTURE_HLSLI
#define REXGLUE_SHADER_TEXTURE_HLSLI

// The texture functions that read no view. getWeights returns 0 when the fetch constant holds
// another data dimension than the instruction reads. getWeights3D takes a stacked and a 3D
// texture.

float4 getWeights1D(rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights2D(fetch, float2(texCoord, 0.5), isUnnormalized, uint2(offset, 0u), filters, hasComputedLOD, uint2(gradients.horizontal.x, 0u), uint2(gradients.vertical.x, 0u), hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights2D(fetch, texCoord, isUnnormalized, offset, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights3D(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u && rexGetTextureDimension(fetch) != 2u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights3D(fetch, texCoord, isUnnormalized, offset, filters, volumeFilters, hasComputedLOD, gradients.horizontal, gradients.vertical, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeightsCube(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeightsCube(fetch, texCoord.xy, isUnnormalized, offset.xy, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getGradients(float2 texCoord, float2 pixel, bool isCube)
{
    rexGradients gradients = rexGetQuadGradients(asuint(float3(texCoord, 0.0)), pixel, isCube);
    return asfloat(uint4(gradients.horizontal.x, gradients.vertical.x, gradients.horizontal.y, gradients.vertical.y));
}

#endif
