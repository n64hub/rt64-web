//
// RT64
//

#pragma once

#include "FbRendererCommon.hlsli"
#include "FlatDrawParams.hlsli"

#ifdef FLAT_DRAW_PARAMS
// The parts of a tile FlatDrawParams holds for it, as its members are.
struct FlatTile {
    float4 scales;
    uint4 texels;
    float4 origin;
    uint4 texture;
    uint4 end;
};

FlatTile packFlatTile(uint globalTileIndex) {
    const RDPTile rdpTile = RDPTiles[globalTileIndex];
    const GPUTile gpuTile = GPUTiles[globalTileIndex];
    FlatTile flatTile;
    flatTile.scales = float4(gpuTile.ulScale, gpuTile.tcScale);
    flatTile.texels = uint4(gpuTile.texelShift, gpuTile.texelMask);
    flatTile.origin = float4(rdpTile.shifts, rdpTile.shiftt, rdpTile.uls, rdpTile.ult);
    flatTile.texture = uint4(asuint(gpuTile.textureDimensions), gpuTile.textureIndex);
    // masks and maskt are 0 or a power of two up to 1 << 15 (rt64_state.cpp).
    flatTile.end = uint4(asuint(rdpTile.lrs), asuint(rdpTile.lrt), uint(rdpTile.masks) | (uint(rdpTile.maskt) << 16), gpuTile.flags);
    return flatTile;
}

FlatTile emptyFlatTile() {
    FlatTile flatTile;
    flatTile.scales = 0.0f;
    flatTile.texels = 0;
    flatTile.origin = 0.0f;
    flatTile.texture = 0;
    flatTile.end = 0;
    return flatTile;
}

FlatTile flatTileOf(const FlatDrawParams params, bool second) {
    FlatTile flatTile;
    flatTile.scales = select(second, params.tileScalesB, params.tileScalesA);
    flatTile.texels = select(second, params.tileTexelsB, params.tileTexelsA);
    flatTile.origin = select(second, params.tileOriginB, params.tileOriginA);
    flatTile.texture = select(second, params.tileTextureB, params.tileTextureA);
    flatTile.end = select(second, params.tileEndB, params.tileEndA);
    return flatTile;
}

// Without what only decoding TMEM reads (fmt, siz, stride, address and palette), and without the addressing modes, which
// a draw whose tiles come from here takes from its render flags.
RDPTile unpackRDPTile(const FlatTile flatTile) {
    RDPTile rdpTile = (RDPTile)(0);
    rdpTile.masks = int(flatTile.end.z & 0xFFFFU);
    rdpTile.maskt = int(flatTile.end.z >> 16);
    rdpTile.shifts = flatTile.origin.x;
    rdpTile.shiftt = flatTile.origin.y;
    rdpTile.uls = flatTile.origin.z;
    rdpTile.ult = flatTile.origin.w;
    rdpTile.lrs = asfloat(flatTile.end.x);
    rdpTile.lrt = asfloat(flatTile.end.y);
    return rdpTile;
}

// tileIndex is the tile's number within the draw, as drawGPUTile()'s is.
GPUTile unpackGPUTile(const FlatTile flatTile, uint tileIndex) {
    GPUTile gpuTile = (GPUTile)(0);
    gpuTile.ulScale = flatTile.scales.xy;
    gpuTile.tcScale = flatTile.scales.zw;
    gpuTile.texelShift = flatTile.texels.xy;
    gpuTile.texelMask = flatTile.texels.zw;
    gpuTile.textureDimensions = asfloat(flatTile.texture.xyz);
    gpuTile.textureIndex = flatTile.texture.w;
    gpuTile.flags = flatTile.end.w;
#ifdef PER_DRAW_TEXTURES
    gpuTile.drawSlot = tileIndex;
#endif
    return gpuTile;
}

// The tiles' part only of a draw whose tiles RasterPS takes from here: not one that picks them per pixel (mip LOD), and
// not one that may decode TMEM, which needs more of a tile.
FlatDrawParams packFlatDrawParams(uint renderIndex, bool rect, bool tileA, bool tileB) {
    const RenderIndices renderIndices = instanceRenderIndices[renderIndex];
    FlatDrawParams params;
    params.indices = uint4(renderIndices.instanceIndex, renderIndices.rdpTileIndex, renderIndices.rdpTileCount, renderIndices.highlightColor);
    params.rectGrid = 0.0f;
    params.rectTexels = float4(0.0f, 0.0f, -1.0f, -1.0f);
    if (rect) {
        params.rectGrid = float4(renderIndices.rectGridU, renderIndices.rectGridV, renderIndices.rectGridStepU, renderIndices.rectGridStepV);
        params.rectTexels = float4(renderIndices.rectTexelMinU, renderIndices.rectTexelMinV, renderIndices.rectTexelMaxU, renderIndices.rectTexelMaxV);
    }

    FlatTile flatTileA = emptyFlatTile();
    if (tileA) {
        flatTileA = packFlatTile(renderIndices.rdpTileIndex);
    }

    FlatTile flatTileB = emptyFlatTile();
    if (tileB) {
        flatTileB = packFlatTile(renderIndices.rdpTileIndex + 1);
    }

    params.tileScalesA = flatTileA.scales;
    params.tileScalesB = flatTileB.scales;
    params.tileTexelsA = flatTileA.texels;
    params.tileTexelsB = flatTileB.texels;
    params.tileOriginA = flatTileA.origin;
    params.tileOriginB = flatTileB.origin;
    params.tileTextureA = flatTileA.texture;
    params.tileTextureB = flatTileB.texture;
    params.tileEndA = flatTileA.end;
    params.tileEndB = flatTileB.end;
    return params;
}

RenderIndices unpackRenderIndices(const FlatDrawParams params) {
    RenderIndices renderIndices = (RenderIndices)(0);
    renderIndices.instanceIndex = params.indices.x;
    renderIndices.rdpTileIndex = params.indices.y;
    renderIndices.rdpTileCount = params.indices.z;
    renderIndices.highlightColor = params.indices.w;
    renderIndices.rectGridU = params.rectGrid.x;
    renderIndices.rectGridV = params.rectGrid.y;
    renderIndices.rectGridStepU = params.rectGrid.z;
    renderIndices.rectGridStepV = params.rectGrid.w;
    renderIndices.rectTexelMinU = params.rectTexels.x;
    renderIndices.rectTexelMinV = params.rectTexels.y;
    renderIndices.rectTexelMaxU = params.rectTexels.z;
    renderIndices.rectTexelMaxV = params.rectTexels.w;
    return renderIndices;
}
#endif
