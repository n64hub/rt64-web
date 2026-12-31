//
// RT64
//

#include "shared/rt64_other_mode.h"
#include "shared/rt64_raster_params.h"
#include "RasterRenderIndex.hlsli"
#include "shared/rt64_render_flags.h"

#include "FbRendererCommon.hlsli"
#include "FlatDrawParamsPacking.hlsli"
#include "Library.hlsli"

// With RT64_FLAT_DRAW_PARAMS, RasterVS hands over the draw's params last: here, and where VSMain calls it below. A macro
// puts them there, as RasterPS.hlsl's does.
#ifdef FLAT_DRAW_PARAMS
#   define RasterVS(...) RasterVS(__VA_ARGS__, out FlatDrawParams oDrawParams)
#endif

[[vk::push_constant]] ConstantBuffer<RasterParams> gConstants : register(b0, space0);

LIBRARY_EXPORT void RasterVS(const RenderParams rp, in float4 iPosition, in float2 iUV, in float4 iColor, out float4 oPosition, out float2 oUV, out float4 oSmoothColor, out float4 oFlatColor) {
    float4 ndcPos = iPosition;
    
    // Skip any sort of transformation on the coordinates when rendering rects.
    if (!renderFlagRect(rp.flags)) {
        ndcPos.xy -= float2(FbParams.resolution / 2);
        ndcPos.xy /= float2(FbParams.resolution.x / 2.0f, FbParams.resolution.y / -2.0f);
        ndcPos.xyz *= ndcPos.w;
    }
    
    // Apply screen scale and offset.
    ndcPos.xy = (ndcPos.xy * gConstants.screenScale) + gConstants.screenOffset * ndcPos.w;
    
    // Output a fixed depth value for the entire triangle.
    const OtherMode otherMode = { rp.omL, rp.omH };
    const bool copyMode = (otherMode.cycleType() == G_CYC_COPY);
    const bool zSourcePrim = (otherMode.zSource() == G_ZS_PRIM);
    if (!copyMode && zSourcePrim) {
        const uint instanceIndex = instanceRenderIndices[RENDER_INDEX].instanceIndex;
        ndcPos.z = instanceRDPParams[instanceIndex].primDepth.x * ndcPos.w;
    }

    oPosition = ndcPos;
    oUV = iUV;
    oSmoothColor = iColor;
    oFlatColor = iColor;

#ifdef FLAT_DRAW_PARAMS
    // The tiles RasterPS takes from here (its flatTiles), and of those only the ones it samples.
    const bool flatTiles = (otherMode.textLOD() != G_TL_LOD) && !renderFlagDynamicTiles(rp.flags) && !renderFlagCanDecodeTMEM(rp.flags);
    const bool oneCycle = (otherMode.cycleType() == G_CYC_1CYCLE);
    const bool usesTileA = renderFlagUsesTexture0(rp.flags) || (renderFlagUsesTexture1(rp.flags) && oneCycle);
    const bool usesTileB = renderFlagUsesTexture1(rp.flags) && !oneCycle;
    oDrawParams = packFlatDrawParams(RENDER_INDEX, renderFlagRect(rp.flags), flatTiles && usesTileA, flatTiles && usesTileB);
#endif
}

#ifdef FLAT_DRAW_PARAMS
#   undef RasterVS
#   define RasterVS(...) RasterVS(__VA_ARGS__, oDrawParams)
#endif

#if defined(DYNAMIC_RENDER_PARAMS)
RenderParams getRenderParams() {
    uint instanceIndex = instanceRenderIndices[RENDER_INDEX].instanceIndex;
    return DynamicRenderParams[instanceIndex];
}
#elif defined(SPEC_CONSTANT_RENDER_PARAMS)
#   include "RenderParamsSpecConstants.hlsli"
#endif

#if defined(DYNAMIC_RENDER_PARAMS) || defined(SPEC_CONSTANT_RENDER_PARAMS)
void VSMain(
    in float4 iPosition : POSITION
    , in float2 iUV : TEXCOORD
    , in float4 iColor : COLOR
#ifdef RT64_RENDER_INDEX_BY_INSTANCE
    , in uint iInstance : SV_InstanceID
#endif
    , out float4 oPosition : SV_POSITION
    , out float2 oUV : TEXCOORD
    , out float4 oSmoothColor : COLOR0
#if defined(DYNAMIC_RENDER_PARAMS) || defined(VERTEX_FLAT_COLOR)
#ifdef WEBGPU
    // WebGPU requires a vertex output's interpolation to match the fragment input's, which RasterPS declares flat.
    , nointerpolation out float4 oFlatColor : COLOR1
#else
    , out float4 oFlatColor : COLOR1
#endif
#endif
#ifdef RT64_RENDER_INDEX_BY_INSTANCE
    // Last, so that it takes the same location as the pixel shaders' (RasterRenderIndex.hlsli).
    , nointerpolation out uint oRenderIndex : RENDERINDEX
#endif
#ifdef FLAT_DRAW_PARAMS
    , out FlatDrawParams oDrawParams
#endif
)
{
#if !defined(DYNAMIC_RENDER_PARAMS) && !defined(VERTEX_FLAT_COLOR)
    float4 oFlatColor;
#endif
#ifdef RT64_RENDER_INDEX_BY_INSTANCE
    gRenderIndex = iInstance;
    oRenderIndex = iInstance;
#endif
    RasterVS(getRenderParams(), iPosition, iUV, iColor, oPosition, oUV, oSmoothColor, oFlatColor);
}
#endif