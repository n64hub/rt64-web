//
// RT64
//

#pragma once

// RT64_FLAT_DRAW_PARAMS: what RasterPS reads of a draw's render indices and of its two tiles, read by RasterVS once a
// vertex instead and handed over as flat varyings (FlatDrawParamsPacking.hlsli packs and unpacks them), so that a pixel
// does not fetch them from three buffers. Only declarations here: the D3D12 entry points generated at run time include
// this file (RenderParams.hlsli), and link against the libraries' functions by these types.
//
// 13 varyings beside a draw's own 2 or 3, 62 components with them, so that they fit the 16 locations and 64 components
// Vulkan guarantees. Everything a tile needs past that (what decodes TMEM) is left in the buffers.
#ifdef FLAT_DRAW_PARAMS
struct FlatDrawParams {
    // instanceIndex, rdpTileIndex, rdpTileCount, highlightColor.
    nointerpolation uint4 indices : DRAW_INDICES;
    // rectGridU, rectGridV, rectGridStepU, rectGridStepV.
    nointerpolation float4 rectGrid : DRAW_RECT_GRID;
    // rectTexelMinU, rectTexelMinV, rectTexelMaxU, rectTexelMaxV.
    nointerpolation float4 rectTexels : DRAW_RECT_TEXELS;
    // Of each of the draw's first two tiles: ulScale and tcScale; texelShift and texelMask; shifts, shiftt, uls and ult;
    // textureDimensions and textureIndex; lrs, lrt, masks and maskt in 16 bits each, and the GPU tile's flags.
    nointerpolation float4 tileScalesA : DRAW_TILE_SCALES_A;
    nointerpolation float4 tileScalesB : DRAW_TILE_SCALES_B;
    nointerpolation uint4 tileTexelsA : DRAW_TILE_TEXELS_A;
    nointerpolation uint4 tileTexelsB : DRAW_TILE_TEXELS_B;
    nointerpolation float4 tileOriginA : DRAW_TILE_ORIGIN_A;
    nointerpolation float4 tileOriginB : DRAW_TILE_ORIGIN_B;
    nointerpolation uint4 tileTextureA : DRAW_TILE_TEXTURE_A;
    nointerpolation uint4 tileTextureB : DRAW_TILE_TEXTURE_B;
    nointerpolation uint4 tileEndA : DRAW_TILE_END_A;
    nointerpolation uint4 tileEndB : DRAW_TILE_END_B;
};
#endif
