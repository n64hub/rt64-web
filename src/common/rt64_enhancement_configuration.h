//
// RT64
//

#pragma once

#include "rt64_common.h"

namespace RT64 {
    struct EnhancementConfiguration {
        struct Framebuffer {
            bool reinterpretFixULS;
        };

        struct Presentation {
            enum class Mode {
                Console,
                SkipBuffering,
                PresentEarly
            };

            Mode mode;
            bool removeBlackBorders;
        };
        
        struct Rect {
            bool fixRectLR;
        };

        struct F3DEX {
            bool forceBranch;
        };

        struct S2DEX {
            bool fixBilerpMismatch;
            bool framebufferFastPath;
        };

        struct TextureLOD {
            bool scale;
        };

        // Every draw's texture sampled at its nearest texel, whatever filter the game set (G_TF_BILERP, G_TF_AVERAGE
        // or G_TF_POINT), for a game that mixes point-sampled and filtered art and a player who wants it one way.
        struct TextureFilter {
            bool forcePoint;
        };

        Framebuffer framebuffer;
        Presentation presentation;
        Rect rect;
        F3DEX f3dex;
        S2DEX s2dex;
        TextureLOD textureLOD;
        TextureFilter textureFilter;

        EnhancementConfiguration();
    };
};