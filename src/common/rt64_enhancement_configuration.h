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

            // A game frame whose workload is done is presented at the display's next refresh, in place of the frames
            // interpolated from the frame before that still wait to be shown. Without it those are each shown at their
            // own refresh first, so the new frame waits a refresh more. Off unless a game sets it (its input lag option).
            bool newestFrameFirst = false;

            // How many times as fast as its console the game runs just now (a fast-forward): its frames come that many
            // times as often as the VIs each takes say, which the frames interpolated and the presents are timed by.
            uint32_t gameSpeed = 1;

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
        // or G_TF_POINT), for a game that mixes point-sampled and filtered art and a player who wants it one way. Off
        // unless a game sets it: the constructor sets only upstream's fields.
        struct TextureFilter {
            bool forcePoint = false;
        };

        // The console's grain: the RDP adds noise to every pixel a draw with G_CD_NOISE (its rgbDither) writes, before
        // it rounds the colour to the framebuffer's 5 bits, so a draw asking for it shows grain a console pixel big.
        // Upstream draws that noise only for rects that neither test nor write depth, a pixel of the output each. With
        // a strength above 0, every such draw gets it, 3D and depth-tested ones too (only where the draw passed its
        // depth test), one value per console pixel, held over the frames interpolated from one game frame, at this
        // many times upstream's range (2 is about a console's grain at a console pixel's scale). Off unless a game sets
        // it: the constructor sets only upstream's fields.
        struct DitherNoise {
            float consoleStrength = 0.0f;
        };

        Framebuffer framebuffer;
        Presentation presentation;
        Rect rect;
        F3DEX f3dex;
        S2DEX s2dex;
        TextureLOD textureLOD;
        TextureFilter textureFilter;
        DitherNoise ditherNoise;

        EnhancementConfiguration();
    };
};