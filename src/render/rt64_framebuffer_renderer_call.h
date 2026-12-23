//
// RT64
//

#pragma once

#include <stdint.h>

#include "render/rt64_shader_common.h"
#include "shared/rt64_rsp_vertex_test_z.h"

#if RT64_COPLANAR_OVERLAYS
#   include "render/rt64_coplanar_overlays.h"
#endif

namespace RT64 {
    struct InstanceDrawCall {
        // How a depth group's save or restore copies: the whole target, where the group's own triangles land, or not at
        // all (a save whose run's first save already copied where the group draws).
        enum class DepthGroupCopy : uint32_t {
            Whole,
            Triangles,
            None
        };

        enum class Type {
            Unknown,
            Raytracing,
            IndexedTriangles,
            RawTriangles,
            RegularRect,
            FillRect,
            VertexTestZ,
            DepthSave,
            DepthRestore
        };

        Type type;

        union {
            struct {
                uint32_t hitGroupIndex;
                uint32_t queryMask;
                bool cullDisable;
            } raytracing;
            
            struct {
                ShaderDescription shaderDesc;
                const RenderPipeline *pipeline;
                // A prebuilt decal's first draw on WebGPU, which marks where it passes (RasterShader::decalMarkPipeline).
                const RenderPipeline *decalMarkPipeline;
                interop::float2 screenScale;
                interop::float2 screenOffset;
                RenderRect scissor;

                // A call in a depth group that compares depth and writes none draws a hair nearer (GroupNearerScale in
                // FramebufferRenderer::submitRasterScene()), so that it passes where its group wrote the same surface's
                // depth before it.
                bool groupNearer;

                // The dither noise passes test depth as the draw did (the console's grain, EnhancementConfiguration::DitherNoise).
                bool postBlendDitherNoiseDepth;

#           if RT64_EXACT_PRIM_DEPTH
                // The depth a G_ZS_PRIM draw's viewport range is narrowed to (RT64_EXACT_PRIM_DEPTH), or -1.
                float primDepth;
#           endif
#           if RT64_VIEWPORT_FAR_CLIP
                // The depth past which the call's triangles are clipped (RT64_VIEWPORT_FAR_CLIP).
                float farDepth;
#           endif
#           if RT64_COPLANAR_OVERLAYS
                // How much nearer than its own depths a call that lays triangles over an earlier call's corners draws
                // (RT64_COPLANAR_OVERLAYS), in the depth range's units, or 0. Set and read only for indexed triangles.
                float overlayDepth;

                // A call with layers of its own is drawn in runs instead, each its own overlay depth: overlayRunCount of
                // them, from overlayRunStart in the renderer's coplanarRunVector, or none.
                uint32_t overlayRunStart;
                uint32_t overlayRunCount;
#           endif
                uint32_t indexStart;
                uint32_t faceCount;
                bool vertexTestZ : 1;
                bool postBlendDitherNoise : 1;
                bool postBlendDitherNoiseNegative : 1;
            } triangles;

            struct {
                RenderRect rect;

                union {
                    RenderColor color;
                    float depth;
                };
            } clearRect;

            interop::RSPVertexTestZCB vertexTestZ;

            // A depth group's save or restore: where its calls are in the scene's instance indices, count of them from
            // first, and which copy it makes (FramebufferRenderer::submitRasterScene()). A save that begins a run of
            // groups covers every group in the run, and the run's other saves copy nothing. And FbParams.resolution, which
            // the copy (DepthGroupCopyVS.hlsl) places the group's triangles with as RasterVS does.
            struct {
                uint32_t first;
                uint32_t count;
                DepthGroupCopy copy;
                interop::float2 resolution;
            } depthGroup;
        };

        InstanceDrawCall() {
            type = Type::Unknown;
        }

        ~InstanceDrawCall() { }
    };
};