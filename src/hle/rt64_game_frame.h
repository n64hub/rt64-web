//
// RT64
//

#pragma once

#include <array>

#include "preset/rt64_preset_scene.h"
#include "render/rt64_buffer_uploader.h"
#include "shared/rt64_rsp_viewport.h"

#include "rt64_projection.h"
#include "rt64_rigid_body.h"

namespace RT64 {
    struct Workload;
    struct WorkloadQueue;

    struct GameIndices {
        struct FramebufferPair {
            uint32_t workloadIndex;
            uint32_t fbPairIndex;
        };

        struct Projection {
            uint32_t workloadIndex;
            uint32_t fbPairIndex;
            uint32_t projectionIndex;
        };

        struct Call {
            uint32_t workloadIndex;
            uint32_t fbPairIndex;
            uint32_t projectionIndex;
            uint32_t callIndex;
        };
    };

    struct GameScene {
        std::vector<GameIndices::Projection> projections;
    };

    inline bool operator==(const GameIndices::FramebufferPair &lhs, const GameIndices::FramebufferPair &rhs) {
        return (lhs.workloadIndex == rhs.workloadIndex) && (lhs.fbPairIndex == rhs.fbPairIndex);
    }

    struct GameFrameMap {
        struct ViewProjectionMap {
            RigidBody rigidBody;
            uint32_t prevTransformIndex = 0;
            bool mapped = false;

            // How far the camera's eye moved from the game frame before, in its near plane's distances, for the next
            // frame's cut check (RT64_SKIP_CAMERA_CUTS); -1 when that isn't known (after a cut, or with no frame before).
            float eyeStep = -1.0f;

            // How far the eye moved in the step most of its scene's paired transforms agreed on, in the world's units, for
            // the next frame's jump check (RT64_MOVE_UNPAIRED_WITH_CAMERA); -1 when they agreed on none.
            float cameraStep = -1.0f;
        };

        struct TransformMap {
            RigidBody rigidBody;
            // Its vertices as its pair's of the frame before (RT64_SKIP_PLACE_SWAPS).
            bool verticesStill = false;
            // Its vertices moved as one from a transform's of the frame before that it wasn't paired with for them
            // alone, for the pairs of the next frame (RT64_SKIP_PLACE_SWAPS).
            bool verticesMoved = false;
            uint32_t prevTransformIndex = 0;
            bool mapped = false;
            // Unpaired, drawn in the frames between from this matrix as holding still in the world
            // (RT64_MOVE_UNPAIRED_WITH_CAMERA).
            bool moved = false;
            hlslpp::float4x4 movedPrev;
        };

        struct TileMap {
            float deltaUls = 0;
            float deltaUlt = 0;
            float deltaLrs = 0;
            float deltaLrt = 0;
            float prevUls = 0;
            float prevUlt = 0;
            float prevLrs = 0;
            float prevLrt = 0;
            float curUls = 0;
            float curUlt = 0;
            float curLrs = 0;
            float curLrt = 0;

            // Each edge's slow scroll (uls, ult, lrs, lrt): how far it moved over how many frames, which of its last
            // 16 frames it stepped on, its largest step, and how far behind the game's place the last frame left it.
            float slowMoved[4] = {};
            float slowLargest[4] = {};
            float slowBehind[4] = {};
            uint16_t slowFrames[4] = {};
            uint16_t slowSteps[4] = {};
            bool mapped = false;

            // RT64_INTERPOLATE_RECT_SCROLLS: the tile's texels a texcoord (shifts, shiftt) in the frame before, as a
            // multiple of its own, interpolated like the corners above: a rect cut at an edge it holds is drawn wider
            // or narrower in the frames between, and its texture is scaled to keep its texels a pixel.
            float prevShiftsScale = 1.0f;
            float prevShifttScale = 1.0f;
        };

        struct LookAtMap {
            hlslpp::float3 deltaX = {};
            hlslpp::float3 deltaY = {};
            bool mapped = false;
        };

        struct WorkloadMap {
            // RT64_INTERPOLATE_RECT_SCROLLS: by a rect's call index, how far from where this frame draws its edges the
            // frame before drew them, in pixels, its upper left's in xy and its lower right's in zw, for one that moved
            // and kept its textures; empty past the last that moved.
            std::vector<hlslpp::float4> rectMoves;

            // RT64_INTERPOLATE_SCISSORS: the scissors the workload's paired scenes draw under, each with how far from where
            // this frame has its edges the frame before had them, in a scissor's quarter pixels (left, top, right, bottom),
            // and how far its left and right origins were, where its edges are placed by them; and by a call's index, that
            // move for a call under one that slid; empty past the last such call. One placed by its origins has the shape
            // (width over height) of the scissors of the framebuffer pair it was in the frame before, 0 for any other: the
            // renderer fits a pair to 4:3 by it, and judges there whether such an edge slid, by where it is drawn.
            struct ScissorShift {
                std::array<int32_t, 4> edges = {};
                int32_t leftOrigin = 0;
                int32_t rightOrigin = 0;
                float prevPairRatio = 0.0f;

                // Whether they moved alike, whatever pair each was in.
                bool operator==(const ScissorShift &other) const {
                    return (edges == other.edges) && (leftOrigin == other.leftOrigin) && (rightOrigin == other.rightOrigin);
                }

                bool operator!=(const ScissorShift &other) const {
                    return !(*this == other);
                }
            };

            struct ScissorMove {
                FixedRect rect;
                uint16_t leftOrigin = 0;
                uint16_t rightOrigin = 0;
                ScissorShift move;
            };

            std::vector<ScissorMove> scenesScissors;
            std::vector<ScissorShift> scissorMoves;

            // And the viewports that slid with such a scissor, each with the one the frame before had in its place, and by a
            // projection's transform index, that one for a projection through a viewport that slid; empty past the last such.
            struct ViewportMove {
                interop::RSPViewport cur;
                interop::RSPViewport prev;
                uint16_t origin = 0;
                bool slid = false;
            };

            std::vector<ViewportMove> scenesViewports;
            std::vector<ViewportMove> viewportMoves;

            // The viewport the frame before had for a projection whose viewport slid, or null for any other.
            const interop::RSPViewport *viewportBefore(uint32_t transformsIndex) const {
                return ((transformsIndex < viewportMoves.size()) && viewportMoves[transformsIndex].slid) ? &viewportMoves[transformsIndex].prev : nullptr;
            }

            // RT64_SKIP_CAMERA_CUTS: the calls of the workload's scenes whose camera was judged for a cut (isCameraCut())
            // and of those whose camera cut, and whether the workload cut to another shot, the scenes that cut drawing
            // more than half of the calls judged, so its rects pair with none of the frame before either.
            uint32_t callsJudged = 0;
            uint32_t callsCut = 0;
            bool cameraCut = false;

            std::vector<ViewProjectionMap> viewProjections;
            std::vector<TransformMap> transforms;
            std::vector<TileMap> tiles;
            std::vector<LookAtMap> lookAt;
            std::vector<bool> prevTransformsMapped;
            std::vector<bool> prevTilesMapped;
            std::vector<bool> prevLookAtMapped;
            uint32_t prevWorkloadIndex = 0;
            bool mapped = false;
        };

        std::vector<WorkloadMap> workloads;

        void clear() {
            workloads.clear();
        }
    };

    struct GameCallMap {
        uint32_t sceneProjIndex : 10;
        uint32_t callIndex : 20;
        uint32_t doTransformMatching : 1;
        uint32_t doTileInterpolation : 1;
        uint32_t doTileMatching : 1;
    };

    struct ModifiedBuffers {
        bool positionVelocity = false;
        bool texcoordVelocity = false;

        void merge(const ModifiedBuffers &modifiedBuffers) {
            positionVelocity |= modifiedBuffers.positionVelocity;
            texcoordVelocity |= modifiedBuffers.texcoordVelocity;
        }

        bool empty() const {
            return !positionVelocity && !texcoordVelocity;
        }
    };

    struct GameFrame {
        PresetScene presetScene;
        GameFrameMap frameMap;
        std::vector<GameScene> perspectiveScenes;
        std::vector<GameScene> orthographicScenes;
        std::vector<uint32_t> workloads;
        bool matched = false;

        bool areFramebufferPairsCompatible(const WorkloadQueue &workloadQueue, const GameIndices::FramebufferPair &first, const GameIndices::FramebufferPair &second);
        bool isSceneCompatible(const WorkloadQueue &workloadQueue, const GameScene &scene, const GameIndices::Projection &proj);
        void set(WorkloadQueue &workloadQueue, const uint32_t *workloadIndices, uint32_t indicesCount);
        void match(RenderWorker *worker, WorkloadQueue &workloadQueue, const GameFrame &prevFrame, BufferUploader *velocityUploader, bool &velocityUploaderUsed, bool &tileInterpolationUsed, bool &lookAtInterpolationUsed);
#if RT64_GAME_FRAME_WORKLOADS
        static void alignDrawnWorkloads(const WorkloadQueue &workloadQueue, const std::vector<uint32_t> &curDrawn, const std::vector<uint32_t> &prevDrawn, std::vector<std::pair<uint32_t, uint32_t>> &drawnPairs);
#endif
        void matchScene(WorkloadQueue &workloadQueue, const GameFrame &prevFrame, const GameScene &curScene, const GameScene &prevScene, std::unordered_map<uint32_t, ModifiedBuffers> &workloadsModified, bool &tileInterpolationUsed, bool &lookAtInterpolationUsed);
        void matchTransform(Workload &curWorkload, const Workload &prevWorkload, GameFrameMap::WorkloadMap &curWorkloadMap, const GameFrameMap::WorkloadMap *prevWorkloadMap, uint32_t curTransformIndex, uint32_t prevTransformIndex, ModifiedBuffers &modifiedBuffers);
        void buildCallHashMap(uint32_t sceneProjIndex, const Workload &workload, const Projection &proj, std::vector<std::pair<uint64_t, GameCallMap>> &hashMap) const;
        void buildTransformIdMap(const Workload &workload, std::multimap<uint32_t, uint32_t> &idMap, std::vector<uint32_t> &ignoredIdVector) const;
        uint64_t hashFromCall(const GameCall &call, uint32_t matrixIdHash) const;
        bool isDebuggerCameraEnabled(const WorkloadQueue &workloadQueue);
    };
};