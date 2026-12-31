//
// RT64
//

#pragma once

#include "shared/rt64_hlsl.h"

// FrameParams' ditherNoiseMode: what the noise dither RasterPS adds to a G_CD_NOISE draw does to its color.
#define DITHER_NOISE_NONE     0
#define DITHER_NOISE_BOTH     1
#define DITHER_NOISE_NEGATIVE 2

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
        uint ditherNoiseMode;
    };
#ifdef HLSL_CPU
};
#endif