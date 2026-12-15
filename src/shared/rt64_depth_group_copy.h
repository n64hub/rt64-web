//
// RT64
//

#pragma once

#include "shared/rt64_hlsl.h"

#ifdef HLSL_CPU
namespace interop {
#endif
    // A depth group's copy draw (DepthGroupCopyVS.hlsl): the framebuffer's resolution as RasterVS reads it from FbParams,
    // and the call's screen scale and offset, so that it lands where the call's own draw did.
    struct DepthGroupCopyCB {
        float2 resolution;
        float2 screenScale;
        float2 screenOffset;
        float2 padding;
    };
#ifdef HLSL_CPU
    static_assert(sizeof(DepthGroupCopyCB) == 32, "DepthGroupCopyCB must keep the layout WGSL gives it.");
#endif
#ifdef HLSL_CPU
};
#endif
