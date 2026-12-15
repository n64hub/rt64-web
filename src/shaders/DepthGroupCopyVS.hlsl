//
// RT64
//

#include "shared/rt64_depth_group_copy.h"

[[vk::push_constant]] ConstantBuffer<DepthGroupCopyCB> gConstants : register(b0);

// A depth group's copy (gEXPushDepth; RenderTarget::beginDepthGroupCopy()) draws the group's own triangles again, placed
// as RasterVS places them, so that it covers every sample the group's draws can write. Its depth is the middle of the
// clip range, so only a vertex behind the camera clips it: it covers whatever the draws themselves cover after clipping.
void VSMain(in float4 iPosition : POSITION, out float4 oPosition : SV_POSITION) {
    float4 ndcPos = iPosition;
    ndcPos.xy -= gConstants.resolution / 2.0f;
    ndcPos.xy /= float2(gConstants.resolution.x / 2.0f, gConstants.resolution.y / -2.0f);
    ndcPos.xyz *= ndcPos.w;
    ndcPos.xy = (ndcPos.xy * gConstants.screenScale) + gConstants.screenOffset * ndcPos.w;
    ndcPos.z = 0.5f * ndcPos.w;
    oPosition = ndcPos;
}
