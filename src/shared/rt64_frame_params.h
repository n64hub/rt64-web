//
// RT64
//

#pragma once

#include "shared/rt64_hlsl.h"

#ifdef HLSL_CPU
namespace interop {
#endif
    struct FrameParams {
        uint frameCount;
        uint viewUbershaders;
        float ditherNoiseStrength;
        // EnhancementConfiguration::DitherNoise's consoleStrength: 0 off, else the noise is one value per native pixel,
        // this times upstream's range, seeded by grainFrame (the workload's, the same in each frame interpolated from it).
        float consoleGrain;
        uint grainFrame;
    };
#ifdef HLSL_CPU
};
#endif