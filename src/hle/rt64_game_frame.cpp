//
// RT64
//

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cfloat>
#include <limits>

#include "common/rt64_math.h"

#include "rt64_game_frame.h"
#include "rt64_workload_queue.h"

#include "xxHash/xxh3.h"

namespace RT64 {
    // GameFrame
    
    bool GameFrame::areFramebufferPairsCompatible(const WorkloadQueue &workloadQueue, const GameIndices::FramebufferPair &first, const GameIndices::FramebufferPair &second) {
        if (first == second) {
            return true;
        }

        const Workload &firstWorkload = workloadQueue.workloads[first.workloadIndex];
        const Workload &secondWorkload = workloadQueue.workloads[second.workloadIndex];
        const auto &firstFbPair = firstWorkload.fbPairs[first.fbPairIndex];
        const auto &secondFbPair = secondWorkload.fbPairs[second.fbPairIndex];
        if ((firstFbPair.depthRead || firstFbPair.depthWrite) && (secondFbPair.depthRead || secondFbPair.depthWrite)) {
            if (firstFbPair.depthImage.address != secondFbPair.depthImage.address) {
                return false;
            }
        }

        const auto &firstColorImage = firstFbPair.colorImage;
        const auto &secondColorImage = secondFbPair.colorImage;
        if ((firstColorImage.address != secondColorImage.address) ||
            (firstColorImage.fmt != secondColorImage.fmt) ||
            (firstColorImage.siz != secondColorImage.siz) ||
            (firstColorImage.width != secondColorImage.width))
        {
            return false;
        }

        return true;
    }

    bool GameFrame::isSceneCompatible(const WorkloadQueue &workloadQueue, const GameScene &scene, const GameIndices::Projection &proj) {
        assert(!scene.projections.empty());

        const float MatrixDiffTolerance = 1e-6f;
        const Workload &workload = workloadQueue.workloads[proj.workloadIndex];
        const FramebufferPair &fbPair = workload.fbPairs[proj.fbPairIndex];
        const Projection &fbProj = fbPair.projections[proj.projectionIndex];
        const GameIndices::Projection &firstProj = scene.projections.front();
#if RT64_GAME_FRAME_WORKLOADS
        // A frame can be several workloads, but a scene is matched through its first workload's maps alone (matchScene),
        // so it stays in one workload, as it is when every workload is a frame of its own.
        if (firstProj.workloadIndex != proj.workloadIndex) {
            return false;
        }
#endif
        if (!areFramebufferPairsCompatible(workloadQueue, { firstProj.workloadIndex, firstProj.fbPairIndex }, { proj.workloadIndex, proj.fbPairIndex })) {
            return false;
        }

        const Workload &cmpWorkload = workloadQueue.workloads[firstProj.workloadIndex];
        const FramebufferPair &cmpFbPair = cmpWorkload.fbPairs[firstProj.fbPairIndex];
        const Projection &cmpProj = cmpFbPair.projections[firstProj.projectionIndex];
        const interop::float4x4 &cmpViewMatrix = cmpWorkload.drawData.viewTransforms[cmpProj.transformsIndex];
        const interop::float4x4 &fbViewMatrix = workload.drawData.viewTransforms[fbProj.transformsIndex];
        const float viewMatrixDiff = matrixDifference(cmpViewMatrix, fbViewMatrix);
        if (viewMatrixDiff > MatrixDiffTolerance) {
            return false;
        }

        const interop::float4x4 &cmpProjMatrix = cmpWorkload.drawData.projTransforms[cmpProj.transformsIndex];
        const interop::float4x4 &fbProjMatrix = workload.drawData.projTransforms[fbProj.transformsIndex];
        const float projMatrixDiff = matrixDifference(cmpProjMatrix, fbProjMatrix);
        if (projMatrixDiff > MatrixDiffTolerance) {
            return false;
        }

        return true;
    }

    void GameFrame::set(WorkloadQueue &workloadQueue, const uint32_t *workloadIndices, uint32_t indicesCount) {
        assert(workloadIndices != nullptr);
        assert(indicesCount > 0);

        matched = false;
        perspectiveScenes.clear();
        orthographicScenes.clear();
        workloads.clear();
        workloads.insert(workloads.end(), workloadIndices, workloadIndices + indicesCount);

        auto addProjection = [&](const WorkloadQueue &workloadQueue, const GameIndices::Projection &newProj, std::vector<GameScene> &gameScenes) {
            bool added = false;
            for (auto &gameScene : gameScenes) {
                if (isSceneCompatible(workloadQueue, gameScene, newProj)) {
                    gameScene.projections.emplace_back(newProj);
                    added = true;
                    break;
                }
            }

            if (!added) {
                gameScenes.emplace_back(GameScene());
                gameScenes.back().projections.emplace_back(newProj);
            }
        };

        for (uint32_t i = 0; i < indicesCount; i++) {
            uint32_t w = workloadIndices[i];
            const Workload &workload = workloadQueue.workloads[w];
            for (uint32_t f = 0; f < workload.fbPairCount; f++) {
                const FramebufferPair &fbPair = workload.fbPairs[f];
                for (uint32_t p = 0; p < fbPair.projectionCount; p++) {
                    const GameIndices::Projection newProj = { w, f, p };
                    const auto &fbPairProj = fbPair.projections[p];
                    switch (fbPairProj.type) {
                    case Projection::Type::Perspective:
                        addProjection(workloadQueue, newProj, perspectiveScenes);
                        break;
                    case Projection::Type::Orthographic:
                        addProjection(workloadQueue, newProj, orthographicScenes);
                        break;
                    default:
                        break;
                    }
                }
            }
        }

        // Use the default values for the preset scene.
        presetScene = PresetScene();

        /*
        // Use the settings from all enabled presets. Use the last one sorted by name enabled.
        // TODO: Figure out a way to skip the linear lookup on the map.
        for (const auto &it : sceneLibrary.presetMap) {
            if (!it.second.enabled) {
                continue;
            }

            gameFrame.presetScene = it.second;
        }
        */

        /*
        TODO: Must be per projection.
        if (presetScene.estimateAmbientLight && (lightManager.ambientSum > 0)) {
            hlslpp::float3 ambientLight = { 0.01f, 0.01f, 0.01f };
            ambientLight = lightManager.estimatedAmbientLight(gameFrame.presetScene.ambientLightIntensity);
            presetScene.ambientBaseColor = ambientLight;
            presetScene.ambientNoGIColor = ambientLight;
        }
        */

        for (const GameScene &scene : perspectiveScenes) {
            for (const GameIndices::Projection &projection : scene.projections) {
                Workload &workload = workloadQueue.workloads[projection.workloadIndex];
                FramebufferPair &fbPair = workload.fbPairs[projection.fbPairIndex];
                Projection &proj = fbPair.projections[projection.projectionIndex];

                // Add all the lights stored in the workload.
                for (const interop::PointLight &light : workload.pointLights) {
                    proj.addPointLight(light);
                }
            }
        }

        frameMap.clear();
        frameMap.workloads.resize(workloadQueue.workloads.size());
    }
    
    typedef std::pair<uint32_t, uint32_t> IndexPair;

    bool operator<(const IndexPair &lhs, const IndexPair &rhs) {
        return (lhs.first < rhs.first) || ((lhs.first == rhs.first) && lhs.second < rhs.second);
    }

    // Sorts the pairs in the order operator< gives and drops the repeats. Each pair becomes a 64-bit key that sorts the same way,
    // and the keys are sorted a byte at a time, skipping the bytes no key uses: the indices are small, so that is a few passes.
    static void sortUniqueIndexPairs(std::vector<IndexPair> &pairs) {
        thread_local std::vector<uint64_t> keys;
        thread_local std::vector<uint64_t> sortedKeys;
        const size_t count = pairs.size();
        keys.resize(count);
        sortedKeys.resize(count);
        uint64_t keyBits = 0;
        for (size_t i = 0; i < count; i++) {
            keys[i] = (uint64_t(pairs[i].first) << 32) | pairs[i].second;
            keyBits |= keys[i];
        }

        for (uint32_t shift = 0; shift < 64; shift += 8) {
            // A byte that is zero in every key leaves the order as it is.
            if (((keyBits >> shift) & 0xFFU) == 0) {
                continue;
            }

            uint32_t offsets[256] = {};
            for (size_t i = 0; i < count; i++) {
                offsets[(keys[i] >> shift) & 0xFFU]++;
            }

            uint32_t offset = 0;
            for (uint32_t &o : offsets) {
                const uint32_t bucketCount = o;
                o = offset;
                offset += bucketCount;
            }

            for (size_t i = 0; i < count; i++) {
                sortedKeys[offsets[(keys[i] >> shift) & 0xFFU]++] = keys[i];
            }

            keys.swap(sortedKeys);
        }

        size_t uniqueCount = 0;
        for (size_t i = 0; i < count; i++) {
            if ((i == 0) || (keys[i] != keys[i - 1])) {
                pairs[uniqueCount++] = IndexPair(uint32_t(keys[i] >> 32), uint32_t(keys[i]));
            }
        }

        pairs.resize(uniqueCount);
    }

    struct MatchCandidate {
        uint32_t curIndex = 0;
        uint32_t prevIndex = 0;
        float difference = FLT_MAX;

        MatchCandidate(uint32_t curIndex, uint32_t prevIndex, float difference) {
            this->curIndex = curIndex;
            this->prevIndex = prevIndex;
            this->difference = difference;
        }
    };

    bool operator<(const MatchCandidate &lhs, const MatchCandidate &rhs) {
        return lhs.difference < rhs.difference;
    }

    struct TransformMatchResult {
        float positionDifference = FLT_MAX;
        float orientationDifference = FLT_MAX;
        float screenSpaceDifference = FLT_MAX;
        float scaleDifference = FLT_MAX;
        bool valid = false;

        float computeDifference() const {
            if (!valid) {
                return FLT_MAX;
            }

            float totalDiff = 0.0f;

            const float PositionDiffScale = 1.0f;
            if (positionDifference < FLT_MAX) {
                totalDiff += positionDifference * PositionDiffScale;
            }

            const float OrientationDiffScale = 1.0f;
            if (orientationDifference < FLT_MAX) {
                totalDiff += orientationDifference * OrientationDiffScale;
            }

            const float ScreenSpaceDiffScale = 1.0f;
            if (screenSpaceDifference < FLT_MAX) {
                totalDiff += screenSpaceDifference * ScreenSpaceDiffScale;
            }

            const float ScaleDiffScale = 1.0f;
            if (scaleDifference < FLT_MAX) {
                totalDiff += scaleDifference * ScaleDiffScale;
            }

            return totalDiff;
        }
    };

#if RT64_SKIP_CAMERA_CUTS
    // Whether a perspective camera cut from one shot to another between two game frames, rather than moved: it turned
    // more than 45 degrees in one game frame, or its eye jumped more than 8 of its near plane's distances and more than
    // 4 times as far as it moved the frame before, or it held still the frame before (its eye moved less than a
    // twentieth of a near plane distance) and now turned more than 20 degrees or jumped more than 4. The eye's step is
    // kept for the next frame's check, a cut's jump too, as prevEyeStep, -1 when the frame before's isn't known. A cut
    // once left it -1, so a camera that went on moving over 8 near plane distances a game frame after a cut was called
    // a cut again on every frame until it slowed, and drawn without the frames between: Mario Golf's flyovers of
    // Yoshi's Island's holes 14 and 17 fly low and fast from the doors that open on them, and stepped at the game's 30
    // a second for one to two seconds.
    //
    // A game that draws its frames with no matrix groups of its own pairs the camera of each frame with the one before,
    // and RT64's frames between drew the cut halfway: Mario Golf cuts from the golfer to the ball and from the ball to
    // where it lands, its eye 8-760 near plane distances away and often turned more than 90 degrees, and the frames
    // between drew its trees stretched to several times their height for a frame. Its cameras that move (its flyovers,
    // the ball's flight) moved at most about 7 near plane distances and turned at most about 24 degrees a game frame, and
    // its fastest moved as fast for many frames running, which the second check's ratio to the frame before leaves out.
    // Its end credits cut from one golfer's shot to the next, each shot a camera that holds still, by turning it 30-43
    // degrees and moving its eye 1-7 near plane distances, under both of those, and the frames between drew the next
    // golfer partway from one camera to the other: a camera that moves from rest by that much in one game frame cut.
    //
    // The turn is the whole turn from one camera to the other, the angle of the rotation between their axes, and not
    // only how far the way the camera looks moved: San Francisco Rush 2049's attract race cuts between cameras that
    // look straight down at the cars by rolling about the way they look, turning the picture 86-180 degrees, which left
    // the way they look where it was.
    //
    // A step of -1 is one that isn't known (measureCameraMove(), worldEyeStep()), and only the turn is judged. A
    // camera whose step the frame before isn't known (it paired with nothing then, or only its turn was judged) is
    // taken to have moved 8 near plane distances then, so a jump cuts only past 32 and it isn't taken to have held
    // still. Taken as 0, it called any jump past 8 a cut: Excitebike 64 draws its riders under projections of their
    // own, cameras that go with the race 8-15 near plane distances a game frame, and in a race of its a few were cut on
    // the first game frame they paired again, a rider and the workload's rects drawn without the frames between.
    static bool isCameraCut(float turnCosine, float step, float prevEyeStep) {
        const float MaxTurnCosine = 0.7071f;
        const float MinJump = 8.0f;
        const float MinJumpRatio = 4.0f;
        const float prevJumpStep = (prevEyeStep >= 0.0f) ? prevEyeStep : MinJump;
        if ((turnCosine < MaxTurnCosine) || ((step > MinJump) && (step > (prevJumpStep * MinJumpRatio)))) {
            return true;
        }

        const float MaxStillStep = 0.05f;
        const float MaxStillTurnCosine = 0.9397f;
        const float MinStillJump = 4.0f;
        const bool wasStill = (prevEyeStep >= 0.0f) && (prevEyeStep < MaxStillStep);
        if (wasStill && ((turnCosine < MaxStillTurnCosine) || (step > MinStillJump))) {
            return true;
        }

        return false;
    }

    struct CameraMove {
        float nearDistance = 0.0f;
        float turnCosine = 1.0f;
        float step = -1.0f;
        hlslpp::float3x3 rotation;
    };

    // How a perspective camera moved from one game frame to the next: its turn, and its eye's step in near plane
    // distances. False for a camera these can't be read from (no near plane, a matrix that isn't finite or can't be
    // inverted), which is never called a cut.
    //
    // A game can put only the camera's turn in the projection, and its place in each world matrix, so that the world
    // moves past a camera that never moves. Excitebike 64 does on its outdoor tracks (each section of the track is
    // drawn at its place less the camera's). A perspective turned by a view with no translation keeps a perspective's
    // last row, so RT64 leaves it whole as the projection, with no view (isMatrixViewProj()), and the turn read 0: the
    // turn is split from it here. The step is -1 when the view leaves the eye at the world's origin in both frames, and
    // worldEyeStep() reads it from the world. Excitebike's credits fly-through cuts from one camera to another on the
    // same track, by turning it 19-173 degrees, and each section and tree, paired with itself or a tree of the same
    // model in the other shot, was drawn halfway between the two places: a trunk filled the picture for a frame. The
    // cut of 19 degrees moves the world 49 near plane distances from a camera that held still.
    static bool measureCameraMove(const hlslpp::float4x4 &curViewProj, const hlslpp::float4x4 &prevViewProj, const hlslpp::float4x4 &curSplitView, const hlslpp::float4x4 &curSplitProj, const hlslpp::float4x4 &prevSplitView, CameraMove &move) {
        hlslpp::float4x4 curView = curSplitView;
        hlslpp::float4x4 curProj = curSplitProj;
        hlslpp::float4x4 prevView = prevSplitView;
        if (isMatrixIdentity(curView) && isMatrixIdentity(prevView)) {
            hlslpp::float4x4 prevProj;
            matrixDecomposeViewProj(curViewProj, curView, curProj);
            matrixDecomposeViewProj(prevViewProj, prevView, prevProj);
        }

        // The near plane's distance from a GL-style perspective (w = z * m23), whatever the scale it was built at.
        const float nearDenominator = float(curProj[2][2]) + float(curProj[2][3]);
        const float nearDistance = (nearDenominator != 0.0f) ? fabsf(float(curProj[3][2]) / nearDenominator) : 0.0f;
        if (!std::isfinite(nearDistance) || (nearDistance <= 0.0f)) {
            return false;
        }

        const hlslpp::float3x3 curRotation = extract3x3(curView);
        const hlslpp::float3x3 prevRotation = extract3x3(prevView);
        const float curDeterminant = hlslpp::determinant(curRotation);
        const float prevDeterminant = hlslpp::determinant(prevRotation);
        if (!std::isfinite(curDeterminant) || !std::isfinite(prevDeterminant) || (curDeterminant == 0.0f) || (prevDeterminant == 0.0f)) {
            return false;
        }

        // The inverse's rows are the camera's axes in the world, and its eye is where the view moves the origin from.
        const hlslpp::float3x3 curInverse = hlslpp::inverse(curRotation);
        const hlslpp::float3x3 prevInverse = hlslpp::inverse(prevRotation);
        const hlslpp::float3 curEye = -hlslpp::mul(hlslpp::float3(curView[3].xyz), curInverse);
        const hlslpp::float3 prevEye = -hlslpp::mul(hlslpp::float3(prevView[3].xyz), prevInverse);
        auto atOrigin = [](const hlslpp::float4x4 &view) {
            return (float(view[3][0]) == 0.0f) && (float(view[3][1]) == 0.0f) && (float(view[3][2]) == 0.0f);
        };

        const float step = (atOrigin(curView) && atOrigin(prevView)) ? -1.0f : float(hlslpp::length(curEye - prevEye)) / nearDistance;
        // The cosine of the rotation's angle, from its trace: the sum of each axis's cosine to its old place is 1 + 2 cos.
        float axisCosines = 0.0f;
        for (int a = 0; a < 3; a++) {
            axisCosines += float(hlslpp::dot(hlslpp::normalize(curInverse[a]), hlslpp::normalize(prevInverse[a])));
        }

        const float turnCosine = (axisCosines - 1.0f) / 2.0f;
        if (!std::isfinite(step) || !std::isfinite(turnCosine)) {
            return false;
        }

        move.nearDistance = nearDistance;
        move.turnCosine = turnCosine;
        move.step = step;
        move.rotation = curRotation;
        return true;
    }

    // The step of a camera whose eye the view leaves at the world's origin (measureCameraMove()), in near plane
    // distances along the view's axes: what most of the scene's paired transforms moved by from the frame before,
    // exactly alike, since what holds still in the world moves by the camera's step alone. -1 when fewer than 4 moved
    // alike: a game whose world matrices hold the camera's turn as well moves each by another step as it turns.
    static float worldEyeStep(const std::vector<MatchCandidate> &candidates, const DrawData &curDrawData, const DrawData &prevDrawData, const hlslpp::float3x3 &viewRotation, float nearDistance) {
        struct TransformMove {
            float x;
            float y;
            float z;
            uint32_t curIndex;

            bool operator<(const TransformMove &o) const {
                if (x != o.x) {
                    return x < o.x;
                }

                if (y != o.y) {
                    return y < o.y;
                }

                return (z != o.z) ? (z < o.z) : (curIndex < o.curIndex);
            }

            bool sameMove(const TransformMove &o) const {
                return (x == o.x) && (y == o.y) && (z == o.z);
            }
        };

        thread_local std::vector<TransformMove> moves;
        moves.clear();
        for (const MatchCandidate &candidate : candidates) {
            const interop::float4x4 &curTransform = curDrawData.worldTransforms[candidate.curIndex];
            const interop::float4x4 &prevTransform = prevDrawData.worldTransforms[candidate.prevIndex];
            const TransformMove move = { curTransform.m[3][0] - prevTransform.m[3][0], curTransform.m[3][1] - prevTransform.m[3][1], curTransform.m[3][2] - prevTransform.m[3][2], candidate.curIndex };
            if (std::isfinite(move.x) && std::isfinite(move.y) && std::isfinite(move.z)) {
                moves.emplace_back(move);
            }
        }

        // The move the most transforms made, each counted once.
        std::sort(moves.begin(), moves.end());
        const uint32_t MinAlike = 4;
        uint32_t bestCount = 0;
        size_t bestIndex = 0;
        for (size_t i = 0; i < moves.size();) {
            size_t j = i;
            uint32_t count = 0;
            while ((j < moves.size()) && moves[j].sameMove(moves[i])) {
                if ((j == i) || (moves[j].curIndex != moves[j - 1].curIndex)) {
                    count++;
                }

                j++;
            }

            if (count > bestCount) {
                bestCount = count;
                bestIndex = i;
            }

            i = j;
        }

        if (bestCount < MinAlike) {
            return -1.0f;
        }

        const TransformMove &best = moves[bestIndex];
        const float step = float(hlslpp::length(hlslpp::mul(hlslpp::float3(best.x, best.y, best.z), viewRotation))) / nearDistance;
        return std::isfinite(step) ? step : -1.0f;
    }
#endif

#if RT64_SKIP_PLACE_SWAPS
    // A transform's place, its world matrix's translation, to find whether a frame drew anything at exactly that place:
    // what stands still in a game's world is drawn at the very same translation each frame.
    struct TransformPlace {
        float x;
        float y;
        float z;

        bool operator<(const TransformPlace &o) const {
            if (x != o.x) {
                return x < o.x;
            }

            return (y != o.y) ? (y < o.y) : (z < o.z);
        }

        bool operator==(const TransformPlace &o) const {
            return (x == o.x) && (y == o.y) && (z == o.z);
        }

        bool isFinite() const {
            return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
        }
    };

    static TransformPlace transformPlace(const interop::float4x4 &transform) {
        return { transform.m[3][0], transform.m[3][1], transform.m[3][2] };
    }

    // Every finite place a workload drew a transform at, sorted, without repeats.
    static void collectTransformPlaces(const Workload &workload, std::vector<TransformPlace> &places) {
        places.clear();
        for (const interop::float4x4 &transform : workload.drawData.worldTransforms) {
            const TransformPlace place = transformPlace(transform);
            if (place.isFinite()) {
                places.emplace_back(place);
            }
        }

        std::sort(places.begin(), places.end());
        places.erase(std::unique(places.begin(), places.end()), places.end());
    }

    // A hash of each transform's vertices, as many and where they are: one mesh from another.
    static void collectTransformMeshes(const Workload &workload, std::vector<uint64_t> &meshes) {
        const DrawData &drawData = workload.drawData;
        const uint32_t transformCount = uint32_t(drawData.worldTransformVertexIndices.size());
        meshes.resize(transformCount);
        for (uint32_t i = 0; i < transformCount; i++) {
            const uint32_t vertexIndex = drawData.worldTransformVertexIndices[i];
            const uint32_t vertexCount = drawData.worldTransformVertexCount(i);
            meshes[i] = (vertexCount > 0) ? XXH3_64bits_withSeed(&drawData.posFloats[vertexIndex * 3], vertexCount * 3 * sizeof(float), vertexCount) : 0;
        }
    }
#endif

    // Whether the vertices of two frames are the same thing moving, not a buffer the game filled with something else:
    // none moved further than the largest side of the box they span, and those paired in order are each other. A buffer
    // refilled with as many other vertices of the same model (a golf course's terrain, its chunks in another order as a
    // flyover pans) passes the first test, and the frames between would draw each vertex on its way to another's place,
    // the model torn into loose triangles. So a sample of up to 64 of the vertices that moved is each checked against
    // every vertex of the frame before, and one that has another of those at less than a quarter of the distance to its
    // pair is paired with something else; 3 or more such, and one in 20 of the sample, and they aren't the same thing. A
    // mesh that moves or bends keeps each vertex nearest to its own last place. Only those that moved are sampled: a
    // model that holds still and draws its parts in another order (a Paper Mario house's walls, sorted by depth, two of
    // them swapped from one frame to the next) moves only the vertices of the parts that swapped, which a sample of all
    // of them mostly missed, and the frames between drew each of those walls halfway to the other's place, a wall gone
    // and a beam across the room. A part that moves on a model that holds still (a door) may now find its new place near
    // another vertex's last one, and then moves only on the game's own frames: never torn, at worst at the game's rate.
    static bool verticesMoveAsOne(const DrawData &curDrawData, uint32_t curVertexIndex, const DrawData &prevDrawData, uint32_t prevVertexIndex, uint32_t vertexCount) {
        const float *curPosFloatsRef = &curDrawData.posFloats[curVertexIndex * 3];
        const float *prevPosFloatsRef = &prevDrawData.posFloats[prevVertexIndex * 3];
        float minPos[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
        float maxPos[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
        float maxMove = 0.0f;
        uint32_t movedCount = 0;
        for (uint32_t i = 0; i < vertexCount; i++) {
            bool moved = false;
            for (uint32_t j = 0; j < 3; j++) {
                const float pos = curPosFloatsRef[i * 3 + j];
                minPos[j] = std::min(minPos[j], pos);
                maxPos[j] = std::max(maxPos[j], pos);
                maxMove = std::max(maxMove, fabsf(pos - prevPosFloatsRef[i * 3 + j]));
                moved = moved || (pos != prevPosFloatsRef[i * 3 + j]);
            }

            movedCount += moved ? 1 : 0;
        }

        const float extent = std::max(std::max(maxPos[0] - minPos[0], maxPos[1] - minPos[1]), maxPos[2] - minPos[2]);
        auto distanceSquared = [](const float *a, const float *b) {
            const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
            return (x * x) + (y * y) + (z * z);
        };

        auto pairedInOrder = [&]() {
            const uint32_t sampleStep = std::max(movedCount / 64, 1U);
            uint32_t movedIndex = 0;
            uint32_t sampled = 0;
            uint32_t mispaired = 0;
            for (uint32_t i = 0; i < vertexCount; i++) {
                const float *curPos = &curPosFloatsRef[i * 3];
                const float *prevPos = &prevPosFloatsRef[i * 3];
                if ((curPos[0] == prevPos[0]) && (curPos[1] == prevPos[1]) && (curPos[2] == prevPos[2])) {
                    continue;
                }

                if ((movedIndex++ % sampleStep) != 0) {
                    continue;
                }

                const float limit = distanceSquared(curPos, prevPos) / 16.0f;
                for (uint32_t j = 0; j < vertexCount; j++) {
                    if (distanceSquared(curPos, &prevPosFloatsRef[j * 3]) < limit) {
                        mispaired++;
                        break;
                    }
                }

                sampled++;
            }

            return (mispaired < 3) || ((mispaired * 20) < sampled);
        };

        // Nor when their texture coordinates changed other than all by the same amount (a scroll): that is
        // another picture's quad, not the same one moving. Paper Mario keeps a quad for each size of sprite
        // raster, its texture coordinates spanning the raster, and draws a sprite's frame on the one of its size;
        // moved from the last frame's quad, the frames between drew the new frame's picture on a quad sized
        // between the two, the sprite stretched and squashed on every other frame drawn as it walked.
        auto texcoordsReshaped = [&]() {
            const float *curTcRef = &curDrawData.tcFloats[curVertexIndex * 2];
            const float *prevTcRef = &prevDrawData.tcFloats[prevVertexIndex * 2];
            const float du = curTcRef[0] - prevTcRef[0];
            const float dv = curTcRef[1] - prevTcRef[1];
            for (uint32_t i = 1; i < vertexCount; i++) {
                if ((fabsf((curTcRef[i * 2 + 0] - prevTcRef[i * 2 + 0]) - du) > 1e-3f) || (fabsf((curTcRef[i * 2 + 1] - prevTcRef[i * 2 + 1]) - dv) > 1e-3f)) {
                    return true;
                }
            }

            return false;
        };

        return (maxMove > 0.0f) && (maxMove <= extent) && !texcoordsReshaped() && pairedInOrder();
    }

#if RT64_SKIP_PLACE_SWAPS
    // Whether a mesh whose vertices changed is still the frame before's, some of it come or gone: at least half of the
    // points of the one with more of them, and 8 or more, are where the other frame has a vertex too. A map a game draws
    // in one call adds and drops lines as the player turns, under a matrix that turns them all. Also counts the vertices
    // at the end of both that neither frame has in the other's (movedTail), after the last one they share: what else the
    // game draws in that mesh and moves itself (the map's arrow).
    static bool keepsMostVertices(const DrawData &curDrawData, uint32_t curTransformIndex, const DrawData &prevDrawData, uint32_t prevTransformIndex, uint32_t &movedTail) {
        thread_local std::vector<TransformPlace> curPoints;
        thread_local std::vector<TransformPlace> prevPoints;
        const uint32_t curCount = curDrawData.worldTransformVertexCount(curTransformIndex);
        const uint32_t prevCount = prevDrawData.worldTransformVertexCount(prevTransformIndex);
        const uint32_t MinShared = 8;
        movedTail = 0;
        if ((curCount < MinShared) || (prevCount < MinShared)) {
            return false;
        }

        auto pointAt = [](const DrawData &drawData, uint32_t vertexIndex) {
            const float *pos = &drawData.posFloats[vertexIndex * 3];
            return TransformPlace{ pos[0], pos[1], pos[2] };
        };

        auto collectPoints = [&](const DrawData &drawData, uint32_t vertexIndex, uint32_t vertexCount, std::vector<TransformPlace> &points) {
            points.clear();
            for (uint32_t i = 0; i < vertexCount; i++) {
                points.emplace_back(pointAt(drawData, vertexIndex + i));
            }

            std::sort(points.begin(), points.end());
            points.erase(std::unique(points.begin(), points.end()), points.end());
        };

        const uint32_t curIndex = curDrawData.worldTransformVertexIndices[curTransformIndex];
        const uint32_t prevIndex = prevDrawData.worldTransformVertexIndices[prevTransformIndex];
        collectPoints(curDrawData, curIndex, curCount, curPoints);
        collectPoints(prevDrawData, prevIndex, prevCount, prevPoints);
        size_t shared = 0;
        for (const TransformPlace &point : curPoints) {
            shared += std::binary_search(prevPoints.begin(), prevPoints.end(), point) ? 1 : 0;
        }

        if ((shared < MinShared) || ((shared * 2) < std::max(curPoints.size(), prevPoints.size()))) {
            return false;
        }

        while ((movedTail < std::min(curCount, prevCount)) &&
            !std::binary_search(prevPoints.begin(), prevPoints.end(), pointAt(curDrawData, curIndex + curCount - 1 - movedTail)) &&
            !std::binary_search(curPoints.begin(), curPoints.end(), pointAt(prevDrawData, prevIndex + prevCount - 1 - movedTail)))
        {
            movedTail++;
        }

        return true;
    }
#endif

    TransformMatchResult computeTransformMatch(const hlslpp::float4x4 &curTransform, const hlslpp::float4x4 &curViewProj, const hlslpp::float4x4 &prevTransform, const hlslpp::float4x4 &prevViewProj, const RigidBody *prevRigidBody) {
        TransformMatchResult matchResult;

        // Do not accept a match between these transforms if the determinant is different, which indicates they're mirrored from each other.
        const float m0det = hlslpp::determinant(extract3x3(prevTransform));
        const float m1det = hlslpp::determinant(extract3x3(curTransform));
        if ((m0det * m1det) < 0.0f) {
            return matchResult;
        }

#   if RT64_SKIP_COLLAPSED_MATCHES
        // Nor between one that collapses what it draws (a zero determinant) and one that doesn't: a game hides an object
        // by scaling it to 0 or loading a matrix of zeros, and the frames between drew a matrix that no game frame had.
        // Mario Party 2's board hides the star it hands out with matrices of zeros, which were paired with matrices of
        // the frame before that still drew it, and the frames between drew its triangles across the whole view in
        // front of the board. Unpaired, each is drawn at its own matrix between the frames: what the game hid draws
        // nothing there, as in the game's frame, and what comes back from 0 is at its place from the frame it comes.
        if ((m0det == 0.0f) != (m1det == 0.0f)) {
            return matchResult;
        }
#   endif

        // Compute the difference between the translation components of the 4x4 matrices.
        const hlslpp::float3 curPos = curTransform[3].xyz;
        hlslpp::float3 prevPos = prevTransform[3].xyz;
        if (prevRigidBody != nullptr) {
            prevPos += prevRigidBody->linearVelocity;
        }

        matchResult.positionDifference = hlslpp::length(curPos - prevPos);

        // Compute the dot product difference between the normalized XYZ vectors of the 3x3 matrices.
        matchResult.orientationDifference =
            (1.0f - hlslpp::dot(hlslpp::normalize(curTransform[0].xyz), hlslpp::normalize(prevTransform[0].xyz))) +
            (1.0f - hlslpp::dot(hlslpp::normalize(curTransform[1].xyz), hlslpp::normalize(prevTransform[1].xyz))) +
            (1.0f - hlslpp::dot(hlslpp::normalize(curTransform[2].xyz), hlslpp::normalize(prevTransform[2].xyz)));

        // And how far apart their scales are, as the ratio of each axis's length, since the orientation's axes are
        // normalized. Parts of one object that a game draws at one place and orientation and only scales apart tied
        // without it, and were paired across, one part's frames between drawn toward another's size and place.
        matchResult.scaleDifference = 0.0f;
        for (int i = 0; i < 3; i++) {
            const float curLength = hlslpp::length(curTransform[i].xyz);
            const float prevLength = hlslpp::length(prevTransform[i].xyz);
            if ((curLength > 0.0f) && (prevLength > 0.0f)) {
                matchResult.scaleDifference += fabsf(logf(curLength / prevLength));
            }
        }

        // Compute the difference between the screen-space position of both transforms on their respective projections.
        hlslpp::float4 prevScreenPos = hlslpp::mul(prevTransform[3], prevViewProj);
        hlslpp::float4 curScreenPos = hlslpp::mul(curTransform[3], curViewProj);
        prevScreenPos = (fabs(prevScreenPos.w) < 1e-6f) ? prevScreenPos : prevScreenPos / prevScreenPos.w;
        curScreenPos = (fabs(curScreenPos.w) < 1e-6f) ? curScreenPos : curScreenPos / curScreenPos.w;
        matchResult.screenSpaceDifference = hlslpp::length(curScreenPos.xyz - prevScreenPos.xyz);
        
        matchResult.valid = true;
        return matchResult;
    }

#if RT64_GAME_FRAME_WORKLOADS
    void GameFrame::alignDrawnWorkloads(const WorkloadQueue &workloadQueue, const std::vector<uint32_t> &curDrawn, const std::vector<uint32_t> &prevDrawn, std::vector<std::pair<uint32_t, uint32_t>> &drawnPairs) {
        // Two frames with as many drawn workloads pair them in order. When one draws more (a close-up in a corner that
        // comes or goes), pairing in order would match every workload after the one that is missing with another's,
        // and what it draws would be interpolated from another camera's place for a frame. So the longer list's extra
        // workloads are left out where the cameras of the pairs that are left differ the least, still in order.
        //
        // Two lists can also be shifted by one with as many workloads or not: a split screen's frame that begins a
        // workload later or earlier than the frame before (Mario Party 3's four-player races, several times a minute
        // where a frame draws one workload less, and about once in 11,000 frames where both draw all eight) paired
        // every quarter with another's. So one workload more is also left out of each list, again where the cameras of
        // the pairs left differ the least, and that pairing is taken when its pairs' cameras differ on average less
        // than a quarter as much as the other's. Only the ratio counts: those races' quarters have cameras that differ
        // by less than 1.5 in all, so no difference is too small to tell two cameras apart. A pairing that only leaves
        // out pairs of the first (the same workloads of both lists, a camera that moved far or cut) is never taken:
        // those pairs' cameras just moved, and the lists aren't shifted.
        //
        // A workload's camera is its first perspective projection's, or its first orthographic one's if it has none.
        auto workloadCamera = [&](uint32_t workloadIndex) -> const Projection * {
            const Workload &workload = workloadQueue.workloads[workloadIndex];
            const Projection *orthographic = nullptr;
            for (uint32_t f = 0; f < workload.fbPairCount; f++) {
                const FramebufferPair &fbPair = workload.fbPairs[f];
                for (uint32_t p = 0; p < fbPair.projectionCount; p++) {
                    const Projection &proj = fbPair.projections[p];
                    if (proj.type == Projection::Type::Perspective) {
                        return &proj;
                    }
                    else if ((proj.type == Projection::Type::Orthographic) && (orthographic == nullptr)) {
                        orthographic = &proj;
                    }
                }
            }

            return orthographic;
        };

        auto cameraDifference = [&](uint32_t curIndex, uint32_t prevIndex) -> double {
            const Projection *curProj = workloadCamera(curIndex);
            const Projection *prevProj = workloadCamera(prevIndex);
            if ((curProj == nullptr) || (prevProj == nullptr)) {
                return (curProj == prevProj) ? 0.0 : 1e12;
            }
            else if (curProj->type != prevProj->type) {
                return 1e12;
            }

            // A camera that isn't finite (one a game draws a shadow into a texture with can have a projection of NaNs)
            // would make every cost after it NaN: it differs as much as cameras of two types do.
            const Workload &curWorkload = workloadQueue.workloads[curIndex];
            const Workload &prevWorkload = workloadQueue.workloads[prevIndex];
            const double difference = double(matrixDifference(curWorkload.drawData.viewTransforms[curProj->transformsIndex], prevWorkload.drawData.viewTransforms[prevProj->transformsIndex])) +
                double(matrixDifference(curWorkload.drawData.projTransforms[curProj->transformsIndex], prevWorkload.drawData.projTransforms[prevProj->transformsIndex]));
            return std::isfinite(difference) ? difference : 1e12;
        };

        // A pairing leaves out s of the shorter list's workloads and n - m + s of the longer's, in order, for the least
        // difference in all: cost(s, i, j) is the least for the longer's first i and the shorter's first j, infinite
        // where they can't leave out that many.
        const bool curLonger = curDrawn.size() > prevDrawn.size();
        const std::vector<uint32_t> &longer = curLonger ? curDrawn : prevDrawn;
        const std::vector<uint32_t> &shorter = curLonger ? prevDrawn : curDrawn;
        const size_t n = longer.size();
        const size_t m = shorter.size();
        thread_local std::vector<double> differences;
        differences.resize(n * m);
        for (size_t i = 0; i < n; i++) {
            for (size_t j = 0; j < m; j++) {
                differences[i * m + j] = curLonger ? cameraDifference(longer[i], shorter[j]) : cameraDifference(shorter[j], longer[i]);
            }
        }

        thread_local std::vector<double> costs;
        costs.assign(2 * (n + 1) * (m + 1), std::numeric_limits<double>::infinity());
        auto cost = [&](size_t s, size_t i, size_t j) -> double & { return costs[(s * (n + 1) + i) * (m + 1) + j]; };
        cost(0, 0, 0) = 0.0;
        for (size_t s = 0; s < 2; s++) {
            for (size_t i = 0; i <= n; i++) {
                for (size_t j = 0; j <= m; j++) {
                    double &c = cost(s, i, j);
                    if ((i > 0) && (j > 0)) {
                        c = std::min(c, cost(s, i - 1, j - 1) + differences[(i - 1) * m + (j - 1)]);
                    }

                    if (i > 0) {
                        c = std::min(c, cost(s, i - 1, j));
                    }

                    if ((s > 0) && (j > 0)) {
                        c = std::min(c, cost(s - 1, i, j - 1));
                    }
                }
            }
        }

        // Walked back from the end, a tie leaves out the later workload, so lists whose cameras all agree keep the
        // pairing in order.
        auto walk = [&](size_t s, std::vector<std::pair<uint32_t, uint32_t>> &pairs) {
            pairs.clear();
            size_t i = n;
            size_t j = m;
            while (j > 0) {
                if ((i > 0) && (cost(s, i - 1, j) <= cost(s, i, j))) {
                    i--;
                }
                else if ((s > 0) && (cost(s - 1, i, j - 1) <= cost(s, i, j))) {
                    s--;
                    j--;
                }
                else {
                    pairs.emplace_back(curLonger ? longer[i - 1] : shorter[j - 1], curLonger ? shorter[j - 1] : longer[i - 1]);
                    i--;
                    j--;
                }
            }

            std::reverse(pairs.begin(), pairs.end());
        };

        walk(0, drawnPairs);
        if ((m >= 2) && ((cost(1, n, m) / double(m - 1)) * 4.0 < (cost(0, n, m) / double(m)))) {
            thread_local std::vector<std::pair<uint32_t, uint32_t>> shiftedPairs;
            walk(1, shiftedPairs);
            const bool shifted = std::any_of(shiftedPairs.begin(), shiftedPairs.end(), [&](const std::pair<uint32_t, uint32_t> &pair) {
                return std::find(drawnPairs.begin(), drawnPairs.end(), pair) == drawnPairs.end();
            });

            if (shifted) {
                drawnPairs.swap(shiftedPairs);
            }
        }
    }
#endif

#if RT64_INTERPOLATE_RECT_SCROLLS
    // The rects matchRectScrolls pairs, of this frame and the frame before, in groups of one key each (a hash of what it
    // compares of their tiles), each frame's rects in the order they were drawn. Rects of two groups never have the same
    // tiles, so a search for a rect with another's tiles only has to look through that one's group, and finds the same
    // rects in the same order as one through them all. Looking through them all took 165 ms of every second on a desktop
    // CPU, and up to 13 ms a frame, as Mario Party's Memory Match opens with 300 rects a frame, and takes 35 ms this way
    // (n64hub/mario-party-trinity-recomp#1105).
    struct RectGroups {
        struct Span {
            const uint32_t *first;
            const uint32_t *last;

            const uint32_t *begin() const {
                return first;
            }

            const uint32_t *end() const {
                return last;
            }

            size_t size() const {
                return size_t(last - first);
            }
        };

        struct Group {
            uint32_t cur;
            uint32_t prev;
            uint32_t end;
        };

        // This frame's rects first in the keys and in groupOf, then the frame before's.
        std::vector<std::pair<uint64_t, uint32_t>> keys;
        std::vector<uint32_t> groupOf;
        std::vector<uint32_t> members;
        std::vector<Group> groups;
        size_t curCount = 0;
        bool built = false;

        template<typename CurKey, typename PrevKey>
        void build(size_t curSize, size_t prevSize, CurKey curKey, PrevKey prevKey) {
            curCount = curSize;
            keys.clear();
            for (size_t r = 0; r < curSize; r++) {
                keys.emplace_back(curKey(r), uint32_t(r));
            }

            for (size_t j = 0; j < prevSize; j++) {
                keys.emplace_back(prevKey(j), uint32_t(curSize + j));
            }

            std::sort(keys.begin(), keys.end());
            groupOf.resize(keys.size());
            members.resize(keys.size());
            groups.clear();
            for (size_t k = 0; k < keys.size(); k++) {
                const bool prev = (keys[k].second >= curSize);
                if ((k == 0) || (keys[k].first != keys[k - 1].first)) {
                    groups.push_back({ uint32_t(k), uint32_t(k), uint32_t(k) });
                }

                Group &group = groups.back();
                group.prev += prev ? 0 : 1;
                group.end++;
                groupOf[keys[k].second] = uint32_t(groups.size() - 1);
                members[k] = prev ? uint32_t(keys[k].second - curSize) : keys[k].second;
            }

            built = true;
        }

        Span curIn(uint32_t group) const {
            return { members.data() + groups[group].cur, members.data() + groups[group].prev };
        }

        Span prevIn(uint32_t group) const {
            return { members.data() + groups[group].prev, members.data() + groups[group].end };
        }

        uint32_t ofCur(size_t r) const {
            return groupOf[r];
        }

        uint32_t ofPrev(size_t j) const {
            return groupOf[curCount + j];
        }
    };

    // A rectangle (a texrect, drawn without a viewport) is never paired with one of the game frame before, so a
    // texture the game scrolls inside a rect that stays put (a horizon panorama that turns with the camera, a sky or a
    // menu's backdrop) steps once a game frame, and so does a rect the game moves (the same panorama as the camera
    // pitches), while the world interpolated around it moves on every frame. Each rect here is paired with the next of
    // the frame before's in its order that drew the same place with the same textures (its rect, scale and tiles, and
    // each tile's TMEM hash), or, with none, with the nearest that drew the same textures at the same size and scale
    // less than its longer side away each way: a strip as wide as the screen and a few rows high follows a camera that
    // pitches fast, and a glyph of a font doesn't pair with the same glyph a cell or more away. One that far, farther
    // than its shorter side, is passed over when one of another size with the same textures lies nearer: the same
    // textures drawn in several places, each cut by the screen's edge as they slide off it, a frame or two apart (Mario
    // Golf's save menu, three slots of one wooden strip), take on each other's sizes, and a slot paired with the one
    // above it, its own cut strip being nearer. That is the rect itself, cut to another size, with the same texels at
    // a corner each way, which the last pass pairs; another glyph of a font page as near isn't. A rect drawn in the
    // same place in both frames' order of rects, the frames having drawn the same ones in the same order before and
    // after it, pairs with that one alone, in every pass, or with none (but by place first, or by the move it shares
    // with look-alikes that moved together, below, or
    // when another rect now stands in that one's place with its look, the same things drawn in another order): a
    // glyph of a line of text the game slides faster than a glyph's size a game frame paired with the same letter of
    // another word, or its shadow's, so the frames between drew those letters a few pixels from the rest. When every corner's
    // texcoords moved by the same amount, less than a quarter of the texels the rect spans in each direction (a step
    // across a wrapped tile's period taken inside it), its tiles are placed that much back in the frame before, so the
    // tile processor slides the texture there in the frames between, and a rect that moved is drawn that much nearer
    // where it stood (rectMoves, which the framebuffer renderer reads). A rect whose texture jumped (another glyph of a
    // font, another frame of an animation) shows its new texels unslid, and is still drawn nearer where it stood when it
    // moved. Last, a rect still unpaired pairs with the nearest that drew the same textures at the same scale with a
    // size of its own, where each way its edges stayed, moved together less than its side, one stayed and the other
    // moved less than a quarter of its side, both moved the same way less than its side and a pixel apart at most, or
    // one stayed and the other moved less than its longer side with its texels: a panorama's last strip that the game
    // draws on to the bottom of the screen, its top following the strips above as the camera pitches and its bottom
    // held there, a strip of a sprite that moves by fractions of a pixel with its edges put on whole pixels, a pixel
    // taller in some frames than in others, or a panorama's strip that crosses the top of the picture, a few rows high,
    // its top held at the scissor's and its texcoord there stepping a row as its bottom moves a pixel (Mario Golf's
    // hills as the camera pans: left unpaired, a row of the sky showed under it and its hills stood aside of those
    // below in the frames between). That strip's texture slides by its step, however much of the rect's few rows it
    // is. Each of a rect's
    // edges is drawn between where it was and where it is, its texcoords at its upper left, so it meets the strip above
    // in every frame between and leaves no row of what is behind it showing. One still unpaired pairs with the nearest,
    // its centre less than its longer side away, that drew the same textures at another scale with the same texels at
    // its corners, within a texel and a pixel's texels of each: a sprite the game grows or shrinks as it moves it, or a
    // picture it zooms (Mario Golf's Play Modes wheel, each mode's
    // icon drawn in two strips at a scale of its own as the wheel turns), each of whose edges is drawn between where it
    // was and where it is, its texture stretched across it as the game stretches it. Left unpaired, its strips slid in
    // the game frames whose scale stayed and stepped in the rest, off the pace of the wheel. A rect that changed
    // texture, or its size any other way, is drawn where the game put it. Places and sizes are compared as the game
    // drew them, before the enhancement that moves an edge within a pixel of the scissor's onto it (rect.fixRectLR): it
    // grows or shrinks a rect by a pixel in the frames its edge passes the scissor's, and a glyph that changed size
    // there paired with its shadow, the same glyph drawn a pixel aside, so the frames between drew the line a pixel to
    // the side. One still unpaired that meets rects of its picture which moved alike moves with them, its edges across
    // the one it shares moving as theirs do, and last, a
    // strip still unpaired that the frame before drew nothing of slides with the strip of its panorama it adjoins
    // (both below). A rect's edge that came onto the scissor's from inside it, where the game cuts it as
    // the panorama moves on, is held there in the frames between, its texels moving with its other edge, as at an edge
    // that stayed: the strip of Mario Golf's hills under one that has just left the picture over the top as the camera
    // pitches down, drawn between where its top was and the scissor, showed the clear color's dark blue in the
    // picture's top row. A rect drawn from a tile copy (a picture of the framebuffer) pairs by what the copy holds,
    // the framebuffer and the part of it copied (DrawCallTile::tileCopySource), not by the copy's ID, which stands in
    // for its TMEM hash: a copy is reused for whichever copy of its size is made next, so the same ID in the frame
    // before is another picture or another part of it. Mario Golf's intro fades one shot into the next by copying the
    // old shot into a buffer in 38 strips the first frame and drawing them back over the new shot every frame, each
    // strip a copy of its part of the buffer: in the second frame each strip paired by its ID with a copy strip of the
    // first that many rows lower, and the frames between drew the top half of the old shot slid down, the new shot
    // uncovered above it.
    // Rects that sample no texture are paired among themselves, apart from the textured ones, so a rect of either kind
    // never changes what the other's runs of owns are: one that draws a colour (a combiner of primitive or environment
    // colour alone, or a fill) has the same look as one that draws it with the same combiner, other modes and colours,
    // and pairs, as a textured one does, in its place, or with the nearest of its size less than its longer side or 16
    // pixels away. It is never paired with one of another size, having no texels to say it is the same thing cut. One
    // that moved is drawn between where it was and where it is, and at the corners the game gave it to a quarter pixel
    // (the framebuffer renderer): Mario Golf draws a ball far from the camera as a dot of primitive colour two pixels
    // by one, which held its place for a game frame and then stepped a pixel. One the frame before drew a rect of
    // colour of its size in the same place, in another colour, changed colour where it stands, and pairs with no
    // look-alike elsewhere: a fade drawn in columns whose alpha ramps across the screen as it sweeps (Excitebike 64's,
    // 64 columns as high as the screen) paired each column with the one that had its alpha a game frame before, up to
    // the screen's height away, and the frames between slid the columns from there, a strip of the picture uncovered
    // where the ramp met the black.
    // A textured rect whose texture jumped as it changed size or moved half of itself along its row, where the frame
    // before drew other rects with its look (the glyphs of a font packed into one texture page), is another picture there,
    // drawn where the game put it, unless the jump is a cut at the scissor's edge (below). So is one that moved along its
    // row onto the place of a rect nothing paired with while another took the place it left, a line of glyphs whose values
    // changed.
    static void matchRectScrolls(const Workload &curWorkload, const Workload &prevWorkload, GameFrameMap::WorkloadMap &workloadMap, bool &tileInterpolationUsed, bool untextured) {
        struct RectCall {
            const DrawCall *call;
            uint32_t rawVertex;
        };

        auto collect = [](const Workload &workload, std::vector<RectCall> &rects, bool untexturedKind) {
            rects.clear();
            uint32_t rawVertex = 0;
            const size_t rawVertexCount = workload.drawData.triTcFloats.size() / 2;
            for (uint32_t f = 0; f < workload.fbPairCount; f++) {
                const FramebufferPair &fbPair = workload.fbPairs[f];
                for (uint32_t p = 0; p < fbPair.projectionCount; p++) {
                    const Projection &proj = fbPair.projections[p];
                    if (proj.usesViewport()) {
                        continue;
                    }

                    for (uint32_t c = 0; c < proj.gameCallCount; c++) {
                        const DrawCall &call = proj.gameCalls[c].callDesc;
                        const bool oneRect = (call.triangleCount == 2) && ((rawVertex + 6) <= rawVertexCount);
                        const bool kind = untexturedKind ? (call.tileCount == 0) : (call.textureOn && (call.tileCount > 0) && (call.tileCount <= 8));
                        if ((proj.type == Projection::Type::Rectangle) && oneRect && kind) {
                            rects.push_back({ &call, rawVertex });
                        }

                        rawVertex += call.triangleCount * 3;
                    }
                }
            }
        };

        thread_local std::vector<RectCall> curRects;
        thread_local std::vector<RectCall> prevRects;
        thread_local std::vector<bool> prevUsed;
        collect(curWorkload, curRects, untextured);
        collect(prevWorkload, prevRects, untextured);
        prevUsed.assign(prevRects.size(), false);

        const DrawData &curData = curWorkload.drawData;
        const DrawData &prevData = prevWorkload.drawData;

        // Calls share tile entries: RT64 gives a call new ones only when the texture's state changed since the last
        // (State::loadDrawState()), so rects the game draws one after another from one texture, changing only their
        // colours or places between them, are drawn from one set. A slide written to a shared entry moves every one of
        // their textures, so each rect asks for its slide (askSlide()), and it is written once they all have, only to an
        // entry that every paired rect drawn from it asked the same of: a paired rect that asks nothing asks for no
        // slide, and one unpaired (a glyph of a scrolling line just come in) has no say. Mario Golf's lens flare draws
        // its eight circles from one texture, and as the one beyond the sun was cut a few rows further at the screen's
        // corner each frame, its texture's slide moved the other seven's too: between the game's frames each showed the
        // rim of its mirrored texture as a cap over it.
        struct TileSlide {
            float moveS, moveT, scaleS, scaleT;
        };

        thread_local std::vector<uint16_t> tileUsers;
        thread_local std::vector<uint16_t> tileAsks;
        thread_local std::vector<bool> tileSeen;
        thread_local std::vector<bool> tileDiffers;
        thread_local std::vector<TileSlide> tileSlides;
        thread_local std::vector<uint32_t> tilesAsked;
        tileUsers.assign(curData.rdpTiles.size(), 0);
        tileAsks.assign(curData.rdpTiles.size(), 0);
        tileSeen.assign(curData.rdpTiles.size(), false);
        tileDiffers.assign(curData.rdpTiles.size(), false);
        tileSlides.resize(curData.rdpTiles.size());
        tilesAsked.clear();

        // paired: the rect asking has its own in the frame before, so it is one of tileUsers.
        auto askSlide = [&](uint32_t tileIndex, float moveS, float moveT, float scaleS, float scaleT, bool paired) {
            if (tileIndex >= tileAsks.size()) {
                return;
            }

            const TileSlide slide = { moveS, moveT, scaleS, scaleT };
            if (!tileSeen[tileIndex]) {
                tileSeen[tileIndex] = true;
                tileSlides[tileIndex] = slide;
                tilesAsked.push_back(tileIndex);
            }
            else {
                const TileSlide &asked = tileSlides[tileIndex];
                if ((asked.moveS != moveS) || (asked.moveT != moveT) || (asked.scaleS != scaleS) || (asked.scaleT != scaleT)) {
                    tileDiffers[tileIndex] = true;
                }
            }

            if (paired) {
                tileAsks[tileIndex]++;
            }
        };

        auto sameSize = [](const DrawCall &a, const DrawCall &b) {
            return ((a.gameRect.lrx - a.gameRect.ulx) == (b.gameRect.lrx - b.gameRect.ulx)) && ((a.gameRect.lry - a.gameRect.uly) == (b.gameRect.lry - b.gameRect.uly));
        };

        // The same colours drawn the same way, for a rect that samples no texture.
        auto sameColor = [](const hlslpp::float4 &a, const hlslpp::float4 &b) {
            return (float(a.x) == float(b.x)) && (float(a.y) == float(b.y)) && (float(a.z) == float(b.z)) && (float(a.w) == float(b.w));
        };

        // A tile's addressing on one axis as it samples: with a mask of 0 the RDP clamps whatever the clamp bit says
        // (the stored tile has it set then) and mirrors nothing, so the mirror bit is left out. Mario Party 3's message
        // boxes set it on the frame a box grows a strip and not on the frame before: its strips went unpaired, and the
        // frame between drew the box opened to the new frame's size, held for a present as the game's frame came.
        auto sampledAddressing = [](int cm, int mask) {
            return (mask == 0) ? G_TX_CLAMP : cm;
        };

        // A tile's mask on one axis as it samples (the stored tile's, its period in texels, 0 for none): one the
        // tile's texcoords never reach, clamped inside a tile no longer than the period, wraps and mirrors nothing, and
        // samples as none does. Mario Party 3's Story Mode setup draws its character cloud as strips 136 texels wide,
        // clamped, with a mask of 1024 texels in some game frames and none in others as the cloud flies in and grows:
        // those strips went unpaired in two game frames of three, and the frames between drew the cloud's body where
        // the game put it while its puffs slid, the body stepping at the game's rate.
        auto sampledMask = [](int mask, int cm, float ul, float lr) {
            const float texels = (lr - ul) / 4.0f + 1.0f;
            return ((mask != 0) && (cm & G_TX_CLAMP) && (float(mask) >= texels)) ? 0 : mask;
        };

        // The same textures, whatever the rect's size and scale; a tile copy's by what it holds, not by its ID, and a raw
        // TMEM tile's by what its texcoords sample of TMEM where it has that hash (DrawCallTile::sampledHash). Each call's
        // tiles are its own frame's: aData's for a, bData's for b (sameTiles() is a rect of this frame against one of the
        // frame before, sameLookNow() two of this frame). Two of this frame looked up as one of each read b's tiles past
        // the end of the frame before's when this frame had more: Excitebike 64's Canyon Chasm at 4K and 120 Hz crashed
        // there 15 s into its race in one run in six, and the game froze behind the crash. The fields the RDP doesn't
        // read for them are left out: the mirror bit (sampledAddressing), a mask a clamped tile never reaches
        // (sampledMask), and the palette but for a 4-bit texture drawn
        // through the TLUT (an 8-bit one indexes the whole TLUT, a wider one none, and with the TLUT off a 4-bit one is
        // its own colour or intensity). Mario Party 3's title picture, 32-bit, sets palette 1 on the frame it starts
        // zooming in and 0 before, and Mario Party 2's MISS! banner draws its outline, a 4-bit intensity picture, with
        // palette 1 in some game frames and 0 in others as it zooms: those outline strips went unpaired while the fill
        // inside them grew, the outline a step ahead of the letters in the frame between. With fromTileStart, a tile's
        // window may start elsewhere in each frame, as long as it is as wide and tall and every tile's moved alike: the
        // RDP samples a texcoord less the tile's start, so texcoords compared from that start (tileStart) sample the
        // same texels where they meet. With anyTexels, the texels themselves are left out: the same tiles set up the same
        // way, whatever they hold (the next picture of an animated sprite, below). Tiles of two pair keys
        // (LoadTile::pairKey) are never the same: a port gives a rect's tile a key where it knows the rect isn't the one
        // it looks like, and has no other field to say so in, as tiles that sample the same are the same here whatever
        // their fields. The Mario Party ports said it with a mirror bit or the palette, then with a mask past the tile's
        // end, and as each was left out above, black lines came back between the strips of Mario Party 2's shaken
        // backdrops (n64hub/mario-party-trinity-recomp#327).
        auto samePairKey = [](const DrawCallTile &a, const DrawCallTile &b) {
            return !a.valid || !b.valid || (a.loadTile.pairKey == b.loadTile.pairKey);
        };

        auto sameTilesIn = [&](const DrawCall &a, const DrawData &aData, const DrawCall &b, const DrawData &bData, bool fromTileStart = false, bool anyTexels = false) {
            if (a.tileCount != b.tileCount) {
                return false;
            }

            if (untextured) {
                return (a.colorCombiner.L == b.colorCombiner.L) && (a.colorCombiner.H == b.colorCombiner.H) && (a.otherMode.L == b.otherMode.L) &&
                    (a.otherMode.H == b.otherMode.H) && (a.fillColor == b.fillColor) && sameColor(a.rdpParams.primColor, b.rdpParams.primColor) &&
                    sameColor(a.rdpParams.envColor, b.rdpParams.envColor);
            }

            const size_t aEnd = size_t(a.tileIndex) + a.tileCount;
            const size_t bEnd = size_t(b.tileIndex) + b.tileCount;
            if ((aEnd > aData.callTiles.size()) || (aEnd > aData.rdpTiles.size()) || (bEnd > bData.callTiles.size()) || (bEnd > bData.rdpTiles.size())) {
                return false;
            }

            for (uint32_t t = 0; t < a.tileCount; t++) {
                const DrawCallTile &ca = aData.callTiles[a.tileIndex + t];
                const DrawCallTile &cb = bData.callTiles[b.tileIndex + t];
                const bool sameTexels = (ca.tileCopyUsed || cb.tileCopyUsed) ?
                    (ca.tileCopyUsed && cb.tileCopyUsed && (ca.tileCopySource == cb.tileCopySource)) :
                    (((ca.sampledHash != 0) ? ca.sampledHash : ca.tmemHashOrID) == ((cb.sampledHash != 0) ? cb.sampledHash : cb.tmemHashOrID));
                const interop::RDPTile &ta = aData.rdpTiles[a.tileIndex + t];
                const interop::RDPTile &tb = bData.rdpTiles[b.tileIndex + t];
                const int aMasks = sampledMask(ta.masks, ta.cms, ta.uls, ta.lrs);
                const int aMaskt = sampledMask(ta.maskt, ta.cmt, ta.ult, ta.lrt);
                const int bMasks = sampledMask(tb.masks, tb.cms, tb.uls, tb.lrs);
                const int bMaskt = sampledMask(tb.maskt, tb.cmt, tb.ult, tb.lrt);
                if ((!sameTexels && !anyTexels) || !samePairKey(ca, cb) ||
                    (ta.fmt != tb.fmt) || (ta.siz != tb.siz) || (a.otherMode.textLUT() != b.otherMode.textLUT()) ||
                    ((ta.siz == G_IM_SIZ_4b) && (a.otherMode.textLUT() != G_TT_NONE) && (ta.palette != tb.palette)) ||
                    (aMasks != bMasks) || (aMaskt != bMaskt) ||
                    (sampledAddressing(ta.cms, aMasks) != sampledAddressing(tb.cms, bMasks)) ||
                    (sampledAddressing(ta.cmt, aMaskt) != sampledAddressing(tb.cmt, bMaskt)) || (ta.shifts != tb.shifts) || (ta.shiftt != tb.shiftt))
                {
                    return false;
                }

                if (fromTileStart) {
                    const interop::RDPTile &firstA = aData.rdpTiles[a.tileIndex];
                    const interop::RDPTile &firstB = bData.rdpTiles[b.tileIndex];
                    if (((ta.lrs - ta.uls) != (tb.lrs - tb.uls)) || ((ta.lrt - ta.ult) != (tb.lrt - tb.ult)) ||
                        ((ta.uls - tb.uls) != (firstA.uls - firstB.uls)) || ((ta.ult - tb.ult) != (firstA.ult - firstB.ult)))
                    {
                        return false;
                    }
                }
                else if ((ta.uls != tb.uls) || (ta.ult != tb.ult) || (ta.lrs != tb.lrs) || (ta.lrt != tb.lrt)) {
                    return false;
                }
            }

            return true;
        };

        // The key of a rect's tiles, for the groups of rects that can be the same to sameTilesIn() with the same two flags:
        // a hash of every field it compares one by one, so two rects it calls the same have the same key. What it compares
        // otherwise is left out, for it to decide: the pair key, which a tile that isn't valid shares with any, and, with
        // fromTileStart, how each tile's start moved beside the first's. A 0 and a -0 compare the same and hash apart, so a
        // key takes both as 0. A field sameTilesIn() comes to compare can be left out here at the cost of a longer search,
        // but one it stops comparing, or compares more loosely, has to go from here too.
        auto tilesKey = [&](const DrawCall &call, const DrawData &data, bool fromTileStart, bool anyTexels) {
            thread_local std::vector<uint32_t> words;
            auto addFloat = [&](float value) {
                const float plain = (value == 0.0f) ? 0.0f : value;
                uint32_t bits;
                memcpy(&bits, &plain, sizeof(bits));
                words.push_back(bits);
            };

            auto addLong = [&](uint64_t value) {
                words.push_back(uint32_t(value));
                words.push_back(uint32_t(value >> 32));
            };

            words.clear();
            words.push_back(call.tileCount);
            if (untextured) {
                words.insert(words.end(), { uint32_t(call.colorCombiner.L), uint32_t(call.colorCombiner.H), uint32_t(call.otherMode.L), uint32_t(call.otherMode.H), uint32_t(call.fillColor) });
                for (const hlslpp::float4 &color : { call.rdpParams.primColor, call.rdpParams.envColor }) {
                    addFloat(color.x);
                    addFloat(color.y);
                    addFloat(color.z);
                    addFloat(color.w);
                }

                return XXH3_64bits(words.data(), words.size() * sizeof(uint32_t));
            }

            // One whose tiles aren't all there is the same as none.
            const size_t end = size_t(call.tileIndex) + call.tileCount;
            const bool tilesThere = (end <= data.callTiles.size()) && (end <= data.rdpTiles.size());
            const uint32_t textLUT = call.otherMode.textLUT();
            words.push_back(textLUT);
            for (uint32_t t = 0; (t < call.tileCount) && tilesThere; t++) {
                const DrawCallTile &callTile = data.callTiles[call.tileIndex + t];
                const interop::RDPTile &tile = data.rdpTiles[call.tileIndex + t];
                const int masks = sampledMask(tile.masks, tile.cms, tile.uls, tile.lrs);
                const int maskt = sampledMask(tile.maskt, tile.cmt, tile.ult, tile.lrt);
                if (!anyTexels) {
                    words.push_back(callTile.tileCopyUsed ? 1 : 0);
                    addLong(callTile.tileCopyUsed ? callTile.tileCopySource : ((callTile.sampledHash != 0) ? callTile.sampledHash : callTile.tmemHashOrID));
                }

                words.insert(words.end(), { uint32_t(tile.fmt), uint32_t(tile.siz), uint32_t(((tile.siz == G_IM_SIZ_4b) && (textLUT != G_TT_NONE)) ? tile.palette : 0),
                    uint32_t(masks), uint32_t(maskt), uint32_t(sampledAddressing(tile.cms, masks)), uint32_t(sampledAddressing(tile.cmt, maskt)) });
                addFloat(tile.shifts);
                addFloat(tile.shiftt);
                if (fromTileStart) {
                    addFloat(tile.lrs - tile.uls);
                    addFloat(tile.lrt - tile.ult);
                }
                else {
                    addFloat(tile.uls);
                    addFloat(tile.ult);
                    addFloat(tile.lrs);
                    addFloat(tile.lrt);
                }
            }

            return XXH3_64bits(words.data(), words.size() * sizeof(uint32_t));
        };

        // The groups for each pair of sameTilesIn()'s flags, made when a pass first asks for them.
        thread_local std::array<RectGroups, 4> rectGroups;
        for (RectGroups &groups : rectGroups) {
            groups.built = false;
        }

        auto groupsBy = [&](bool fromTileStart, bool anyTexels) -> const RectGroups & {
            RectGroups &groups = rectGroups[(fromTileStart ? 1 : 0) + (anyTexels ? 2 : 0)];
            if (!groups.built) {
                groups.build(curRects.size(), prevRects.size(), [&](size_t r) {
                    return tilesKey(*curRects[r].call, curData, fromTileStart, anyTexels);
                }, [&](size_t j) {
                    return tilesKey(*prevRects[j].call, prevData, fromTileStart, anyTexels);
                });
            }

            return groups;
        };

        // The only rects that can have the same tiles (sameTilesIn() with the same flags) as this frame's rect r, of the
        // frame before (prevLike) and of this one, r among them (curLike), and those of this frame that can have the same
        // as the frame before's rect j (curLikePrev), each in the order they were drawn.
        auto prevLike = [&](size_t r, bool fromTileStart = false, bool anyTexels = false) {
            const RectGroups &groups = groupsBy(fromTileStart, anyTexels);
            return groups.prevIn(groups.ofCur(r));
        };

        auto curLike = [&](size_t r) {
            const RectGroups &groups = groupsBy(false, false);
            return groups.curIn(groups.ofCur(r));
        };

        auto curLikePrev = [&](size_t j, bool fromTileStart = false, bool anyTexels = false) {
            const RectGroups &groups = groupsBy(fromTileStart, anyTexels);
            return groups.curIn(groups.ofPrev(j));
        };

        auto sameTiles = [&](const DrawCall &a, const DrawCall &b) {
            return sameTilesIn(a, curData, b, prevData);
        };

        // The same textures at the same scale, whatever the rect's size: a rect of this frame and one of the frame before.
        auto sameLook = [&](const DrawCall &a, const DrawCall &b) {
            return (a.rectDsdx == b.rectDsdx) && (a.rectDtdy == b.rectDtdy) && sameTiles(a, b);
        };

        // The same, for two rects of this frame.
        auto sameLookNow = [&](const DrawCall &a, const DrawCall &b) {
            return (a.rectDsdx == b.rectDsdx) && (a.rectDtdy == b.rectDtdy) && sameTilesIn(a, curData, b, curData);
        };

        auto sameTextures = [&](const DrawCall &a, const DrawCall &b) {
            return sameSize(a, b) && sameLook(a, b);
        };

        auto sameRect = [&](const DrawCall &a, const DrawCall &b) {
            return (a.gameRect.ulx == b.gameRect.ulx) && (a.gameRect.uly == b.gameRect.uly) && sameTextures(a, b);
        };

        // Moved by less than half the scissor each way: a rect that crossed half the picture in a game frame is one
        // gone at one edge and a look-alike come in at the other, not one rect moved. Mario Party 3's Parasol Plummet
        // draws its wall as strips the width of the screen and 6 rows high, the wall's texture repeating down it, and
        // as the wall scrolls a strip leaves over the top in the game frame one of the same texels comes in at the
        // bottom: their longer side the screen's width, the one at the bottom paired with the one gone 234 rows above,
        // and the frame between drew it halfway up the screen, leaving the picture's bottom rows uncovered, a black
        // line for a frame.
        auto withinHalfScissor = [](const DrawCall &a, const DrawCall &b) {
            const int32_t halfX = (a.scissorRect.lrx - a.scissorRect.ulx) / 2;
            const int32_t halfY = (a.scissorRect.lry - a.scissorRect.uly) / 2;
            return (abs(b.gameRect.ulx - a.gameRect.ulx) < halfX) && (abs(b.gameRect.uly - a.gameRect.uly) < halfY);
        };

        // Moved by less than the rect's longer side each way, in quarter pixels, or, for one with no texture, less than
        // 16 pixels: a dot of colour has no glyph of a font to be taken for, and Mario Golf's far ball, two pixels by
        // one, falls 3 to 6 pixels a game frame at the end of a drive. And less than half the scissor (withinHalfScissor).
        auto movedLess = [untextured, withinHalfScissor](const DrawCall &a, const DrawCall &b) {
            const int32_t side = std::max(untextured ? (16 * 4) : 0, std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly));
            return (abs(b.gameRect.ulx - a.gameRect.ulx) < side) && (abs(b.gameRect.uly - a.gameRect.uly) < side) && withinHalfScissor(a, b);
        };

        // Farther than that, less than four times its longer side each way, a rect pairs with one of the frame before
        // that drew the same textures at the same size and scale when it is the only rect of each frame with those
        // textures, at any scale: with nothing to be taken for, it is the same thing however fast the game moves it, and
        // four of its sides still leave out a jump to another place on the screen. Mario Golf's pin flag in the sky, 8
        // by 16 pixels, which a fast turn of the view moves 22 to 26 pixels a game frame, was left unpaired, held still
        // in the frames between and stepped once a game frame against the course turning behind it. At any scale, since
        // sprites the game grows and shrinks as they twinkle (Mario Golf's sparkles over the pictures of its credits, a
        // few textures at a dozen sizes) are each the only one of their size in a frame: a sparkle paired with another
        // of its size 20 to 36 pixels away, and the frames between slid it across the picture. The passes after pair
        // each with itself at its size in the frame before.
        auto onlyOneFar = [&](size_t r, size_t j) {
            const DrawCall &a = *curRects[r].call;
            const DrawCall &b = *prevRects[j].call;
            const int32_t side = std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly) * 4;
            if (untextured || (abs(b.gameRect.ulx - a.gameRect.ulx) >= side) || (abs(b.gameRect.uly - a.gameRect.uly) >= side) || !withinHalfScissor(a, b) || !sameTextures(a, b)) {
                return false;
            }
            for (size_t k : prevLike(r)) {
                if ((k != j) && sameTiles(a, *prevRects[k].call)) {
                    return false;
                }
            }
            for (size_t c : curLikePrev(j)) {
                if ((c != r) && sameTiles(*curRects[c].call, b)) {
                    return false;
                }
            }
            return true;
        };

        // The edge the game holds one way, of a rect (a) and the one it pairs with in the frame before (b): 1 its upper
        // left, 2 its lower right, 0 neither. One that stayed while the other moved, or, with both moved by different
        // amounts, one that came onto the scissor's from inside it, where the game cuts the rect: the strip of a
        // panorama under one that left the picture over the top, whole in the frame before and cut at the top in this
        // one (Mario Golf's hills as the camera pitches down). A rect whose edges both moved by the same amount kept its
        // size, so the game moved it whole and cut nothing, wherever the scissor cuts what is drawn of it: Excitebike
        // 64 slides the glyphs of its Rider Select bio up and down through its box's scissor as the box opens and
        // closes, and its stats' labels sideways out through their panel's, and with the edge past the scissor held
        // there the frames between stretched each glyph from its other edge, its texels sliding across it as columns.
        auto heldEdge = [](const DrawCall &ca, const DrawCall &cb, bool vertical) {
            const int32_t aUl = vertical ? ca.gameRect.uly : ca.gameRect.ulx;
            const int32_t aLr = vertical ? ca.gameRect.lry : ca.gameRect.lrx;
            const int32_t bUl = vertical ? cb.gameRect.uly : cb.gameRect.ulx;
            const int32_t bLr = vertical ? cb.gameRect.lry : cb.gameRect.lrx;
            const int32_t ulMove = bUl - aUl;
            const int32_t lrMove = bLr - aLr;
            if ((ulMove == 0) != (lrMove == 0)) {
                return (ulMove == 0) ? 1 : 2;
            }

            if (ulMove == lrMove) {
                return 0;
            }

            const bool ulOnto = (aUl <= (vertical ? ca.scissorRect.uly : ca.scissorRect.ulx)) && (ulMove > 0);
            const bool lrOnto = (aLr >= (vertical ? ca.scissorRect.lry : ca.scissorRect.lrx)) && (lrMove < 0);
            return (ulOnto == lrOnto) ? 0 : (ulOnto ? 1 : 2);
        };

        // Whether the edge the game holds one way (heldEdge) lies on the scissor's, within a pixel: where it cuts a rect
        // at the screen's edge, as a panorama or a sliding menu goes on past it.
        auto heldAtScissor = [&](const DrawCall &ca, const DrawCall &cb, bool vertical) {
            const int held = heldEdge(ca, cb, vertical);
            if (held == 1) {
                return (vertical ? ca.gameRect.uly : ca.gameRect.ulx) <= ((vertical ? ca.scissorRect.uly : ca.scissorRect.ulx) + 4);
            }

            if (held == 2) {
                return (vertical ? ca.gameRect.lry : ca.gameRect.lrx) >= ((vertical ? ca.scissorRect.lry : ca.scissorRect.lrx) - 4);
            }

            return false;
        };

        // A rect the game cuts at an edge it holds (a strip of a panorama that crosses the top of the picture, held at
        // the scissor as the panorama moves on under it): that edge held (heldEdge) and the other moved less than the
        // rect's longer side, either way and in either frame, as a rect moved whole pairs (movedLess), and less than half
        // the scissor (withinHalfScissor), and its texels moved with that edge, the texcoord at the held edge stepping by
        // what it moved (where the texture's texel 0 falls, in pixels, moved by as much as the edge, within a quarter
        // pixel). Its texture slides by that step, however large a part of the few texels the rect spans it is. Mario
        // Party 3's Parasol Plummet scrolls its wall's strips, the screen's width and 5 rows high, up 5 rows a game frame
        // at its fastest: with the bound the strip's side the way it was cut, the one crossing the top, its lower edge
        // moved its 5 rows, went unpaired and was drawn where the game put it, while the strip under it was drawn
        // between, leaving a row of black across the top of the picture for a frame.
        auto cutAt = [&](const RectCall &a, const RectCall &b, bool vertical) {
            const DrawCall &ca = *a.call;
            const DrawCall &cb = *b.call;
            const int32_t aUl = vertical ? ca.gameRect.uly : ca.gameRect.ulx;
            const int32_t aLr = vertical ? ca.gameRect.lry : ca.gameRect.lrx;
            const int32_t bUl = vertical ? cb.gameRect.uly : cb.gameRect.ulx;
            const int32_t bLr = vertical ? cb.gameRect.lry : cb.gameRect.lrx;
            const int held = heldEdge(ca, cb, vertical);
            const int32_t edgeMove = (held == 1) ? (bLr - aLr) : (bUl - aUl);
            const int32_t longer = std::max({ ca.gameRect.lrx - ca.gameRect.ulx, ca.gameRect.lry - ca.gameRect.uly, cb.gameRect.lrx - cb.gameRect.ulx, cb.gameRect.lry - cb.gameRect.uly });
            const int32_t halfScissor = (vertical ? (ca.scissorRect.lry - ca.scissorRect.uly) : (ca.scissorRect.lrx - ca.scissorRect.ulx)) / 2;
            if ((held == 0) || (abs(edgeMove) >= longer) || (abs(edgeMove) >= halfScissor)) {
                return false;
            }

            const float aScale = float(vertical ? ca.rectDtdy : ca.rectDsdx) / 1024.0f;
            const float bScale = float(vertical ? cb.rectDtdy : cb.rectDsdx) / 1024.0f;
            if ((aScale == 0.0f) || (aScale != bScale)) {
                return false;
            }

            // Texcoords follow the rect drawn, so texel 0's place is the drawn upper left's less its texcoord.
            const uint32_t axis = vertical ? 1 : 0;
            const float aAt = (float(vertical ? ca.rect.uly : ca.rect.ulx) / 4.0f) - (curData.triTcFloats[a.rawVertex * 2 + axis] / aScale);
            const float bAt = (float(vertical ? cb.rect.uly : cb.rect.ulx) / 4.0f) - (prevData.triTcFloats[b.rawVertex * 2 + axis] / bScale);
            return fabsf((bAt - aAt) - (float(edgeMove) / 4.0f)) <= 0.25f;
        };

        // A rect the game cuts shorter or longer at one edge, the other where it was and its texels where they were
        // (where its texture's texel 0 falls, within a quarter pixel), at the same scale: a strip of a picture the game
        // splits into strips differently from one frame to the next. Mario Party 3's message boxes draw their
        // background as strips 17, 17 and 8 rows high on one frame and 16, 2, 15, 2 and 7 on the next, the box itself
        // still: the top strip paired with the one at its place a row taller, and the frame between drew it half a row
        // taller with its texcoords at its corners as this frame has them, its texture stretched, a row of the box's
        // edge showing as ticks along its top. It is cut as a strip held at the scissor is (cutAt), its texels kept a
        // pixel, but they stay with its held edge.
        auto anchoredAt = [&](const RectCall &a, const RectCall &b, bool vertical) {
            const DrawCall &ca = *a.call;
            const DrawCall &cb = *b.call;
            const int32_t ulMove = vertical ? (cb.rect.uly - ca.rect.uly) : (cb.rect.ulx - ca.rect.ulx);
            const int32_t lrMove = vertical ? (cb.rect.lry - ca.rect.lry) : (cb.rect.lrx - ca.rect.lrx);
            if ((ulMove == 0) == (lrMove == 0)) {
                return false;
            }

            const float aScale = float(vertical ? ca.rectDtdy : ca.rectDsdx) / 1024.0f;
            const float bScale = float(vertical ? cb.rectDtdy : cb.rectDsdx) / 1024.0f;
            if ((aScale == 0.0f) || (aScale != bScale)) {
                return false;
            }

            const uint32_t axis = vertical ? 1 : 0;
            const float aAt = (float(vertical ? ca.rect.uly : ca.rect.ulx) / 4.0f) - (curData.triTcFloats[a.rawVertex * 2 + axis] / aScale);
            const float bAt = (float(vertical ? cb.rect.uly : cb.rect.ulx) / 4.0f) - (prevData.triTcFloats[b.rawVertex * 2 + axis] / bScale);
            return fabsf(bAt - aAt) <= 0.25f;
        };

        // Each way, in quarter pixels, its edges stayed, moved together less than its side, one stayed and the other
        // moved less than a quarter of its side, or both moved the same way less than its side and a pixel apart at
        // most: a strip of a sprite drawn in strips, each edge put on a whole pixel as the sprite moves by fractions of
        // one (a 2D screen the game or its recomp scales), grows or shrinks by a pixel in the frames an edge rounds the
        // other way, and left unpaired it is drawn where the game put it while the strips beside it are drawn between,
        // a row of what is behind them showing. Or, one way, the rect was cut there (cutAt).
        auto edgesFollow = [&](const RectCall &ra, const RectCall &rb) {
            auto follows = [](int32_t aUl, int32_t aLr, int32_t bUl, int32_t bLr) {
                const int32_t side = std::min(aLr - aUl, bLr - bUl);
                const int32_t ulMove = bUl - aUl;
                const int32_t lrMove = bLr - aLr;
                if (ulMove == lrMove) {
                    return abs(ulMove) < side;
                }

                if (((ulMove == 0) && ((abs(lrMove) * 4) < side)) || ((lrMove == 0) && ((abs(ulMove) * 4) < side))) {
                    return true;
                }

                const bool sameWay = (ulMove != 0) && (lrMove != 0) && ((ulMove > 0) == (lrMove > 0));
                return sameWay && (abs(ulMove) < side) && (abs(lrMove) < side) && (abs(lrMove - ulMove) <= 4);
            };

            const DrawCall &a = *ra.call;
            const DrawCall &b = *rb.call;
            return (follows(a.gameRect.ulx, a.gameRect.lrx, b.gameRect.ulx, b.gameRect.lrx) || cutAt(ra, rb, false)) &&
                (follows(a.gameRect.uly, a.gameRect.lry, b.gameRect.uly, b.gameRect.lry) || cutAt(ra, rb, true));
        };

        // The least and most texcoord over a rect's vertices, each way. With RT64_SUBPIXEL_TEXRECTS, a texrect that steps
        // a texture in 1 or 2 cycle mode has texcoords spanning its own size from its top (RDP::drawRect), so a rect
        // whose top or bottom is inside a pixel has corners a fraction of a texel row off the ones it had on the whole
        // pixels it rounds out to, with a row added for a top inside a pixel. Those are what the texel tolerance below
        // was judged by, so they are what it compares: the texcoords such a rect had there, from its tile's start. With
        // its own, a strip of Mario Party 3's 2D brick wall, re-cut into strips of other heights every game frame as the
        // wall zooms out in Bobbing Bow-loons' intro, missed a strip it had paired by a few hundredths of a texel (16.03
        // against 15.00, the frame before's top a quarter pixel above the screen: 16.00 with the row added), and the
        // frames between drew that strip where the game put it while the strips beside it slid, a tear across the wall.
        // Without topRow, the row a top inside a pixel adds is left out (sameCorners, atScale).
        auto cornerTexcoords = [](const DrawCall &call, const float *tc, float tcMin[2], float tcMax[2], bool topRow = true) {
            for (uint32_t axis = 0; axis < 2; axis++) {
                tcMin[axis] = tcMax[axis] = tc[axis];
                for (uint32_t v = 1; v < 6; v++) {
                    tcMin[axis] = std::min(tcMin[axis], tc[v * 2 + axis]);
                    tcMax[axis] = std::max(tcMax[axis], tc[v * 2 + axis]);
                }
            }

#       if RT64_SUBPIXEL_TEXRECTS
            const uint32_t cycleType = call.otherMode.cycleType();
            if ((cycleType == G_CYC_FILL) || (cycleType == G_CYC_COPY) || ((call.rectDsdx == 0) && (call.rectDtdy == 0))) {
                return;
            }

            // Its first vertex is the tile's start, its fourth the far corner, and a flipped rect's second shares the
            // first's s (RDP::drawRect).
            const bool flip = (tc[2] == tc[0]) && (tc[3] != tc[1]);
            const int32_t uls = int32_t(lroundf(tc[0] * 32.0f));
            const int32_t ult = int32_t(lroundf(tc[1] * 32.0f));
            const int32_t rectWidth = call.rect.width(true, true);
            const int32_t rectHeight = call.rect.height(true, true);
            const int32_t uvWidth = (flip ? rectHeight : rectWidth) << 2;
            const int32_t uvHeight = (flip ? rectWidth : rectHeight) << 2;
            const float vFractionOffset = (topRow && (call.rect.uly & 0x3)) ? (call.rectDtdy >> 5) / 32.0f : 0.0f;
            const float u1 = uls / 32.0f;
            const float v1 = ult / 32.0f + vFractionOffset;
            const float u2 = (((uls << 7) + call.rectDsdx * uvWidth) >> 7) / 32.0f;
            const float v2 = (((ult << 7) + call.rectDtdy * uvHeight) >> 7) / 32.0f + vFractionOffset;
            tcMin[0] = std::min(u1, u2);
            tcMax[0] = std::max(u1, u2);
            tcMin[1] = std::min(v1, v2);
            tcMax[1] = std::max(v1, v2);
#       endif
        };

        // Where a call's first tile starts, in its texcoords: the RDP samples a texcoord times the tile's shift less its
        // start (10.2 in the tile, a texel a 4).
        auto tileStart = [](const DrawCall &call, const DrawData &data, uint32_t axis) {
            if ((call.tileCount == 0) || (call.tileIndex >= data.rdpTiles.size())) {
                return 0.0f;
            }

            const interop::RDPTile &tile = data.rdpTiles[call.tileIndex];
            const float shift = (axis == 0) ? tile.shifts : tile.shiftt;
            const float start = ((axis == 0) ? tile.uls : tile.ult) / 4.0f;
            return (shift > 0.0f) ? (start / shift) : start;
        };

        // The same texels at its corners, within a texel each way: the least and most texcoord over its vertices
        // (cornerTexcoords). Or, with either, the same at one of the two each way: the same glyph of a font page, a
        // pixel wider or narrower as the game rounds where it lands or cut at one edge, where another glyph of the page
        // differs at both. With atScale, within a texel and what a pixel of one rect and a pixel of the other span at
        // their scales: a rect drawn from the start of its texture at a scale that fits the texture to it is narrower
        // or wider than that fit by less than a pixel, as the game rounds both of its edges to whole pixels, so its far
        // corner is less than a pixel's texels off the texture's end, either way, in each frame. A rect drawn smaller
        // than its texture spans more than a texel in a pixel. The texel more: Mario Party 3's title picture zooms in
        // as 60 strips of one texture, 211 pixels wide at 1.39 texels a pixel and then 590 at 0.49, ending a texel past
        // the texture's 292 and then a texel short of it, 2.03 texels apart. That pixel is the rounding of its edges,
        // so at another scale its corners are compared without the row a top inside a pixel adds (cornerTexcoords):
        // that row is itself a pixel's texels, there in one frame and not the next as a zooming rect's top moves
        // between a quarter pixel and a whole one, and with it a strip's corners were off by up to a pixel's texels of
        // each scale and one more. Mario Party 2 draws its result banners (GOAL, MISS!) as strips of a picture that
        // grows and shrinks every game frame, and a strip whose top had just come onto a quarter pixel (from 1268 to
        // 1383 in 1024ths of a texel a pixel) ended 2.94 texels from its end the frame before, beyond the 2.59 its
        // pixels span: those strips went unpaired, and the frames between drew them where the game put them while the
        // strips beside them grew, the banner torn into bands. Without the row the same strips were 1.72 texels off at
        // most.
        // With cutToo, a corner on an edge that lies on its scissor's in either frame may differ where the one across from
        // it doesn't: the game cut the rect there.
        auto sameCorners = [&](const RectCall &a, const RectCall &b, bool either, bool atScale = false, bool cutToo = false) {
            float aMins[2], aMaxs[2], bMins[2], bMaxs[2];
            cornerTexcoords(*a.call, &curData.triTcFloats[a.rawVertex * 2], aMins, aMaxs, !atScale);
            cornerTexcoords(*b.call, &prevData.triTcFloats[b.rawVertex * 2], bMins, bMaxs, !atScale);
            for (uint32_t axis = 0; axis < 2; axis++) {
                const float aStart = atScale ? tileStart(*a.call, curData, axis) : 0.0f;
                const float bStart = atScale ? tileStart(*b.call, prevData, axis) : 0.0f;
                const float aMin = aMins[axis] - aStart, aMax = aMaxs[axis] - aStart, bMin = bMins[axis] - bStart, bMax = bMaxs[axis] - bStart;
                float within = 1.0f;
                if (atScale) {
                    const int32_t aStep = abs(int32_t((axis == 0) ? a.call->rectDsdx : a.call->rectDtdy));
                    const int32_t bStep = abs(int32_t((axis == 0) ? b.call->rectDsdx : b.call->rectDtdy));
                    within = 1.0f + (aStep + bStep) / 1024.0f;
                }
                const bool sameMin = (fabsf(aMin - bMin) <= within);
                const bool sameMax = (fabsf(aMax - bMax) <= within);
                if (cutToo && (sameMin != sameMax)) {
                    const DrawCall &ca = *a.call;
                    const DrawCall &cb = *b.call;
                    const int32_t aStep = int32_t((axis == 0) ? ca.rectDsdx : ca.rectDtdy);
                    const int32_t bStep = int32_t((axis == 0) ? cb.rectDsdx : cb.rectDtdy);
                    const bool atUl = (axis == 0) ? ((ca.rect.ulx <= ca.scissorRect.ulx) || (cb.rect.ulx <= cb.scissorRect.ulx)) :
                        ((ca.rect.uly <= ca.scissorRect.uly) || (cb.rect.uly <= cb.scissorRect.uly));
                    const bool atLr = (axis == 0) ? ((ca.rect.lrx >= ca.scissorRect.lrx) || (cb.rect.lrx >= cb.scissorRect.lrx)) :
                        ((ca.rect.lry >= ca.scissorRect.lry) || (cb.rect.lry >= cb.scissorRect.lry));
                    if ((aStep > 0) && (bStep > 0) && (sameMin ? atLr : atUl)) {
                        continue;
                    }
                }

                if (either ? (!sameMin && !sameMax) : (!sameMin || !sameMax)) {
                    return false;
                }
            }

            return true;
        };

        // A step in a tile's texels, taken inside its period when it wraps or mirrors.
        auto insidePeriod = [](float step, int mask, int cm) {
            const float period = float(mask) * ((cm & G_TX_MIRROR) ? 2.0f : 1.0f);
            if ((cm & G_TX_CLAMP) || (period <= 0.0f)) {
                return step;
            }

            step = fmodf(step, period);
            if (step > (period / 2.0f)) {
                step -= period;
            }
            else if (step < -(period / 2.0f)) {
                step += period;
            }

            return step;
        };

        // A rect's own in the frame before: where both frames drew the same rects in the same order (the same textures
        // at the same scale, call by call, from the start and from the end), the rect drawn in its place in that
        // order. One that has its own pairs with it alone, moved or cut, never with a look-alike: a line of text is
        // the same few glyphs over and over, a glyph's rect is often wider than the space it takes, and the line may
        // be drawn twice, a pixel apart, for its shadow, so a line the game slides faster than a glyph's size a game
        // frame paired a glyph with the same letter of another word, or with its shadow, and the frames between drew
        // those letters a few pixels from where the game put the rest (Mario Golf's save menu as it slides off:
        // "There is no saved data" drawn "Ther eis nos aved dta"). Unpaired, it is drawn where the game put it, as the
        // rest of its line is. Where the frames drew a different number of rects, a rect that both the run from the
        // start and the run from the end reach has two places, one rect apart or more, with the same look in each (a
        // repeated letter where a glyph came or went): it has no own, and pairs as it did before there were owns. And
        // there, the runs compare the glyph too (sameCorners, at one corner or the other each way): every glyph of a
        // font page has the same look, so a run of them went on past where one came or went, each glyph after it
        // taking the one a place along for its own, another glyph too far away or of another size to pair with.
        // Excitebike 64 culls each row of its Rider Select bio as it scrolls out over the box's top, 4 pixels a game
        // frame as the box opens and closes, and the run from the start went on past a culled glyph to the next font
        // page: 18 of the bio's glyphs had another glyph for their own and were drawn where the game put them in the
        // frames between, the rest of their lines gliding past them.
        // And there, a run stops at a pair that moved farther than the rect's shorter side where a look-alike of either
        // is a quarter as far or less from the other, and less than the rect's longer side (movedLess): the order went
        // on past a rect come or gone of the same picture as those beside it, each taking the one a place along, which
        // the look-alike beside it is. Mario Party 3's Vine With Me draws its canopy and its trunks as rows of strips
        // 124 and 150 pixels wide, and as a row scrolls a strip comes in past the scissor's right edge at its end: the
        // run from the end paired that strip with the one 139.5 or 148 pixels left of it, and each strip before it
        // with the one before its own, a few pixels away, so in the frames between the strips slid most of their
        // width across the picture against the leaves around them, the background snapping sideways a few times a
        // second. A quarter as far, not just nearer: a line of text drawn twice for its shadow, a pixel apart, has a
        // look-alike of every glyph nearer than the glyph's own as the line slides a few pixels a game frame.
        // Where the frames drew as many rects, the runs stop the same way at a look-alike one place along in the order,
        // and only there: a strip left past one end of its row and another came in past the other in the same game
        // frame, so the count held and every strip of the row took its neighbour's place. Vine With Me drew 216 rects in
        // both frames as its canopy rows turned over, and every 150-pixel strip of them paired with the one 148 pixels
        // from it, the canopy sliding most of a strip each frame between. A line of text slid farther than a glyph a
        // game frame has the same letter one place along only where the letter is doubled.
        auto nearerLookAlike = [&](size_t c, size_t p) {
            const DrawCall &a = *curRects[c].call;
            const DrawCall &b = *prevRects[p].call;
            const bool sameCount = (curRects.size() == prevRects.size());
            if (untextured) {
                return false;
            }

            auto moveOf = [](const DrawCall &x, const DrawCall &y) {
                return std::max(abs(y.gameRect.ulx - x.gameRect.ulx), abs(y.gameRect.uly - x.gameRect.uly));
            };

            const int32_t shorter = std::min(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly);
            const int32_t move = moveOf(a, b);
            if (move <= shorter) {
                return false;
            }

            for (size_t j : prevLike(c)) {
                const DrawCall &o = *prevRects[j].call;
                if ((j != p) && (!sameCount || (j + 1 == p) || (j == p + 1)) && ((moveOf(a, o) * 4) <= move) && movedLess(a, o) && sameLook(a, o) && sameCorners(curRects[c], prevRects[j], true)) {
                    return true;
                }
            }

            for (size_t k : curLikePrev(p)) {
                const DrawCall &o = *curRects[k].call;
                if ((k != c) && (!sameCount || (k + 1 == c) || (k == c + 1)) && ((moveOf(o, b) * 4) <= move) && movedLess(o, b) && sameLook(o, b) && sameCorners(curRects[k], prevRects[p], true)) {
                    return true;
                }
            }

            return false;
        };

        auto sameInOrder = [&](size_t c, size_t p) {
            return sameLook(*curRects[c].call, *prevRects[p].call) &&
                (untextured || (curRects.size() == prevRects.size()) || sameCorners(curRects[c], prevRects[p], true)) &&
                !nearerLookAlike(c, p);
        };

        const size_t commonCount = std::min(curRects.size(), prevRects.size());
        size_t head = 0;
        while ((head < commonCount) && sameInOrder(head, head)) {
            head++;
        }

        size_t tail = 0;
        while ((tail < commonCount) && sameInOrder(curRects.size() - 1 - tail, prevRects.size() - 1 - tail)) {
            tail++;
        }

        thread_local std::vector<size_t> curOwn;
        curOwn.assign(curRects.size(), prevRects.size());
        for (size_t r = 0; r < head; r++) {
            curOwn[r] = r;
        }

        for (size_t t = 0; t < tail; t++) {
            const size_t c = curRects.size() - 1 - t;
            const size_t p = prevRects.size() - 1 - t;
            curOwn[c] = ((c < head) && (c != p)) ? prevRects.size() : p;
        }

        thread_local std::vector<size_t> prevOwner;
        prevOwner.assign(prevRects.size(), curRects.size());
        for (size_t r = 0; r < curRects.size(); r++) {
            if (curOwn[r] < prevRects.size()) {
                prevOwner[curOwn[r]] = r;
            }
        }

        // Two moves alike, of rects of a's size: within 3/8 of its longer side each way together, or a third of the
        // move, where a view turning in perspective moves what is nearer the screen's edge farther: Mario Party 2's tree
        // room, turning, moved an apple at the window's right edge 58 pixels and 12 down, and the nearest one paired 42
        // and 10, 64 pixels in from it.
        auto movesAlike = [](const DrawCall &a, int32_t dx, int32_t dy, int32_t nx, int32_t ny) {
            const int32_t side = std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly);
            const int32_t alikeBy = std::max(std::max(side * 3 / 8, (abs(dx) + abs(dy)) / 3), 8);
            return (abs(nx - dx) + abs(ny - dy)) <= alikeBy;
        };

        // Farther than its longer side, less than four times it each way, a textured rect pairs with its own where it
        // drew the same picture (the same textures, size and scale, the same texels at its corners) and the rect of its
        // size and scale nearest it on the screen drew its own's picture too and moved alike (movesAlike): sprites of
        // one thing that the game moves together faster than their size are each the same sprite moved, not one gone
        // and another come. Of its size, not its look, since a few of a set can each be the only one of their picture.
        // Mario Party 2's tree room draws a tree's apples as sprites 24 pixels by 26, in no order of where they hang,
        // some of them of a picture no other apple on the screen has, and as the view turns from one tree to the next
        // they move 26 to 64 pixels a game frame, farther nearer the screen's edge: each was left unpaired, held still
        // in the frames between and stepped once a game frame against the tree turning under it. A rect come in the
        // place of one gone (a particle in a slot) moved by another amount than those beside it, so it is still drawn
        // where the game put it.
        auto farMove = [&](size_t r, int32_t &dx, int32_t &dy) {
            const size_t own = curOwn[r];
            if (own >= prevRects.size()) {
                return false;
            }

            const DrawCall &a = *curRects[r].call;
            const DrawCall &b = *prevRects[own].call;
            if (!sameTextures(a, b) || !sameCorners(curRects[r], prevRects[own], false)) {
                return false;
            }

            const int32_t side = std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly) * 4;
            dx = a.gameRect.ulx - b.gameRect.ulx;
            dy = a.gameRect.uly - b.gameRect.uly;
            return (abs(dx) < side) && (abs(dy) < side) && withinHalfScissor(a, b);
        };

        auto movedWithRun = [&](size_t r) {
            int32_t dx = 0, dy = 0;
            if (untextured || !farMove(r, dx, dy)) {
                return false;
            }

            const DrawCall &a = *curRects[r].call;
            int32_t nearest = INT32_MAX, nearX = 0, nearY = 0;
            for (size_t n = 0; n < curRects.size(); n++) {
                const DrawCall &c = *curRects[n].call;
                const int32_t distance = abs(c.gameRect.ulx - a.gameRect.ulx) + abs(c.gameRect.uly - a.gameRect.uly);
                int32_t nx = 0, ny = 0;
                if ((n != r) && (distance < nearest) && sameSize(c, a) && (c.rectDsdx == a.rectDsdx) && (c.rectDtdy == a.rectDtdy) && farMove(n, nx, ny)) {
                    nearest = distance;
                    nearX = nx;
                    nearY = ny;
                }
            }

            return (nearest < INT32_MAX) && movesAlike(a, dx, dy, nearX, nearY);
        };

        thread_local std::vector<size_t> curFound;
        curFound.assign(curRects.size(), prevRects.size());

        // A row of tiles: eight or more textured rects of one size and scale drawn one after another, each beginning
        // where the one before ends, on one line, as a tile map is drawn (a 2D game's scrolling background, a rect per
        // tile of its name table). The game scrolls the row whole, so it pairs whole, first and before anything else:
        // with the row the frame before drew on the same line at the same tile size, shifted by the one step less than
        // a tile either way that leaves the fewest of the tiles the two rows share on a tile of another look
        // (sameTextures), where most of them are on one of the same look. A tile map is the same few tiles over and
        // over (a track's dirt, a crowd), and as the scroll crossed a tile's width the rect in a tile's place in the
        // order (its own) or the nearest look-alike was the tile beside it: Excitebike 64's Original Excitebike draws
        // its playfield a row of 8 pixel tiles at a time, scrolled 1 to 5 pixels a game frame, and the frames between
        // slid a tile 5 pixels back where its row moved 3 forward, or left a row unpaired, held still while the rows
        // above and below it slid, so the playfield wobbled and shimmered as it scrolled. By the fewest left over, not
        // the most matched: a row 31 tiles long in one frame and 32 in the next shares a tile more one way than the
        // other, and a row of one tile throughout went that way, a tile's width off the rows around it. Where both
        // steps leave as few (a row of one tile throughout), the step most of the frame's decided rows of that tile
        // size took decides, or else the smaller; a row whose two steps are half a tile each way and tie stays to the
        // passes below. A tile of the row on no tile of its look (one just come in at the screen's edge, or changed)
        // has no pair, and is still drawn the row's step from where it is, so it comes in with the row (rowMoves,
        // below).
        thread_local std::vector<bool> curInRow;
        thread_local std::vector<int32_t> curRowMove;
        curInRow.assign(curRects.size(), false);
        curRowMove.assign(curRects.size(), 0);
        if (!untextured) {
            struct TileRow {
                size_t first;
                size_t count;
            };

            auto rowsOf = [](const std::vector<RectCall> &rects, std::vector<TileRow> &rows) {
                const size_t MinRowTiles = 8;
                rows.clear();
                size_t start = 0;
                while (start < rects.size()) {
                    size_t end = start + 1;
                    while (end < rects.size()) {
                        const DrawCall &a = *rects[end - 1].call;
                        const DrawCall &b = *rects[end].call;
                        if ((b.gameRect.ulx != a.gameRect.lrx) || (b.gameRect.uly != a.gameRect.uly) || (b.gameRect.lry != a.gameRect.lry) ||
                            ((b.gameRect.lrx - b.gameRect.ulx) != (a.gameRect.lrx - a.gameRect.ulx)) || (b.rectDsdx != a.rectDsdx) || (b.rectDtdy != a.rectDtdy))
                        {
                            break;
                        }

                        end++;
                    }

                    const DrawCall &first = *rects[start].call;
                    if (((end - start) >= MinRowTiles) && (first.gameRect.lrx > first.gameRect.ulx) && (first.gameRect.lry > first.gameRect.uly)) {
                        rows.push_back({ start, end - start });
                    }

                    start = end;
                }
            };

            thread_local std::vector<TileRow> curRows;
            thread_local std::vector<TileRow> prevRows;
            rowsOf(curRects, curRows);
            rowsOf(prevRects, prevRows);

            // By row of this frame: its row of the frame before, its two steps (in quarter pixels, the frame before's
            // place less this one's) and how many tiles each puts on a tile of the same look, of how many shared.
            struct RowPair {
                size_t prevRow;
                int32_t step[2];
                size_t same[2];
                size_t shared[2];
                int chosen;
            };

            thread_local std::vector<RowPair> rowPairs;
            rowPairs.clear();
            const size_t NoRow = SIZE_MAX;
            for (const TileRow &row : curRows) {
                const DrawCall &cFirst = *curRects[row.first].call;
                const int32_t width = cFirst.gameRect.lrx - cFirst.gameRect.ulx;
                const int32_t cUl = cFirst.gameRect.ulx;
                const int32_t cLr = cUl + width * int32_t(row.count);
                RowPair pair = { NoRow, { 0, 0 }, { 0, 0 }, { 0, 0 }, -1 };
                int32_t bestOverlap = 0;
                for (size_t q = 0; q < prevRows.size(); q++) {
                    const DrawCall &pFirst = *prevRects[prevRows[q].first].call;
                    const int32_t pUl = pFirst.gameRect.ulx;
                    const int32_t pLr = pUl + width * int32_t(prevRows[q].count);
                    const int32_t overlap = std::min(cLr, pLr) - std::max(cUl, pUl);
                    if ((pFirst.gameRect.uly != cFirst.gameRect.uly) || (pFirst.gameRect.lry != cFirst.gameRect.lry) ||
                        ((pFirst.gameRect.lrx - pFirst.gameRect.ulx) != width) || (pFirst.rectDsdx != cFirst.rectDsdx) || (pFirst.rectDtdy != cFirst.rectDtdy) ||
                        (overlap <= bestOverlap))
                    {
                        continue;
                    }

                    bestOverlap = overlap;
                    pair.prevRow = q;
                }

                if (pair.prevRow != NoRow) {
                    const TileRow &prevRow = prevRows[pair.prevRow];
                    const int32_t pUl = prevRects[prevRow.first].call->gameRect.ulx;
                    const int32_t forward = (((pUl - cUl) % width) + width) % width;
                    pair.step[0] = forward;
                    pair.step[1] = forward - width;
                    for (int s = 0; s < ((forward == 0) ? 1 : 2); s++) {
                        for (size_t i = 0; i < row.count; i++) {
                            const int32_t at = cUl + width * int32_t(i) + pair.step[s] - pUl;
                            const int32_t j = at / width;
                            if ((at < 0) || (j >= int32_t(prevRow.count))) {
                                continue;
                            }

                            pair.shared[s]++;
                            pair.same[s] += sameTextures(*curRects[row.first + i].call, *prevRects[prevRow.first + j].call) ? 1 : 0;
                        }
                    }

                    const bool both = (forward != 0);
                    const bool decided0 = (pair.same[0] * 2) > pair.shared[0];
                    const bool decided1 = both && ((pair.same[1] * 2) > pair.shared[1]);
                    const size_t off0 = pair.shared[0] - pair.same[0];
                    const size_t off1 = pair.shared[1] - pair.same[1];
                    if (decided0 && (!decided1 || (off0 < off1))) {
                        pair.chosen = 0;
                    }
                    else if (decided1 && (!decided0 || (off1 < off0))) {
                        pair.chosen = 1;
                    }
                    else if (decided0 && decided1) {
                        pair.chosen = 2; // A tie, decided below.
                    }
                }

                rowPairs.push_back(pair);
            }

            // A tie takes the step most rows of its tile size decided on took, or else the smaller.
            for (size_t k = 0; k < curRows.size(); k++) {
                RowPair &pair = rowPairs[k];
                if (pair.chosen != 2) {
                    continue;
                }

                const DrawCall &cFirst = *curRects[curRows[k].first].call;
                const int32_t width = cFirst.gameRect.lrx - cFirst.gameRect.ulx;
                size_t votes[2] = { 0, 0 };
                for (size_t m = 0; m < curRows.size(); m++) {
                    const RowPair &other = rowPairs[m];
                    const DrawCall &oFirst = *curRects[curRows[m].first].call;
                    if ((other.chosen != 0) && (other.chosen != 1)) {
                        continue;
                    }

                    if ((oFirst.gameRect.lrx - oFirst.gameRect.ulx) != width) {
                        continue;
                    }

                    const int32_t step = other.step[other.chosen];
                    votes[0] += (step == pair.step[0]) ? 1 : 0;
                    votes[1] += (step == pair.step[1]) ? 1 : 0;
                }

                if (votes[0] != votes[1]) {
                    pair.chosen = (votes[0] > votes[1]) ? 0 : 1;
                }
                else if (abs(pair.step[0]) != abs(pair.step[1])) {
                    pair.chosen = (abs(pair.step[0]) < abs(pair.step[1])) ? 0 : 1;
                }
                else {
                    pair.chosen = -1;
                }
            }

            for (size_t k = 0; k < curRows.size(); k++) {
                const RowPair &pair = rowPairs[k];
                if ((pair.chosen != 0) && (pair.chosen != 1)) {
                    continue;
                }

                const TileRow &row = curRows[k];
                const TileRow &prevRow = prevRows[pair.prevRow];
                const DrawCall &cFirst = *curRects[row.first].call;
                const int32_t width = cFirst.gameRect.lrx - cFirst.gameRect.ulx;
                const int32_t cUl = cFirst.gameRect.ulx;
                const int32_t pUl = prevRects[prevRow.first].call->gameRect.ulx;
                const int32_t step = pair.step[pair.chosen];
                for (size_t i = 0; i < row.count; i++) {
                    const size_t r = row.first + i;
                    curInRow[r] = true;
                    curRowMove[r] = step;
                    const int32_t at = cUl + width * int32_t(i) + step - pUl;
                    const int32_t j = at / width;
                    if ((at < 0) || (j >= int32_t(prevRow.count))) {
                        continue;
                    }

                    const size_t p = prevRow.first + size_t(j);
                    if (!prevUsed[p] && sameTextures(*curRects[r].call, *prevRects[p].call)) {
                        curFound[r] = p;
                        prevUsed[p] = true;
                    }
                }
            }
        }

        // Every rect that drew the same place pairs first, so one that stayed put never pairs with a look-alike that moved.
        size_t searchStart = 0;
        for (size_t r = 0; r < curRects.size(); r++) {
            if (curInRow[r]) {
                continue;
            }

            const size_t own = curOwn[r];
            if (own < prevRects.size()) {
                const DrawCall &ownCall = *prevRects[own].call;
                if (!prevUsed[own] && sameRect(*curRects[r].call, ownCall)) {
                    curFound[r] = own;
                    prevUsed[own] = true;
                    searchStart = own + 1;
                    continue;
                }

                // Its own moved, unless another rect of this frame stands in its place with its look: then the frames
                // drew the same things in the same places in another order (two sprites swapped in the list), and it
                // pairs by place, as one with no own does.
                bool ownStayed = false;
                for (size_t c : curLikePrev(own)) {
                    if ((c != r) && sameRect(*curRects[c].call, ownCall)) {
                        ownStayed = true;
                        break;
                    }
                }

                if (!ownStayed) {
                    continue;
                }
            }

            // From searchStart on, and round to those before it.
            const RectGroups::Span like = prevLike(r);
            const size_t from = size_t(std::lower_bound(like.begin(), like.end(), uint32_t(searchStart % std::max(prevRects.size(), size_t(1)))) - like.begin());
            for (size_t i = 0; i < like.size(); i++) {
                const size_t j = like.begin()[(from + i) % like.size()];
                if (!prevUsed[j] && sameRect(*curRects[r].call, *prevRects[j].call)) {
                    curFound[r] = j;
                    prevUsed[j] = true;
                    searchStart = j + 1;
                    break;
                }
            }
        }

        // A look-alike of a rect's exact size that moved farther than its shorter side is not the rect moved where either
        // of the two has a look-alike in the other frame, the same texels at a corner each way, a quarter as far or less
        // away and a quarter pixel wider, narrower, taller or shorter: that is the rect, its edges rounded otherwise
        // where it moved. A row of strips whose width is not a whole number of quarter pixels has strips of two sizes
        // in turn, and as the row scrolls each takes the other size. Mario Party 3's Vine With Me fills a wide window
        // with canopy rows of strips 174.375 pixels wide, 697 and 698 quarter pixels in turn: in the game frames where
        // they turned over, the strips of one size were the size of the ones beside them the frame before, the step of a
        // strip's width was the move they shared, and the frames between drew the row most of a strip from the rest of
        // the canopy, five rows of each player's half in some 30 game frames of a race. A strip come in at a row's end
        // took the one beside it the same way, by the nearest look-alike. Refused, each strip pairs with itself below, by
        // its edges. How far each rect's nearest such look-alike is, is found once, when first asked for.
        thread_local std::vector<int32_t> curRounded;
        thread_local std::vector<int32_t> prevRounded;
        curRounded.assign(curRects.size(), -1);
        prevRounded.assign(prevRects.size(), -1);
        auto farthestMove = [](const DrawCall &a, const DrawCall &b) {
            return std::max(abs(a.gameRect.ulx - b.gameRect.ulx), abs(a.gameRect.uly - b.gameRect.uly));
        };

        auto roundedAlike = [&](size_t c, size_t j) {
            const DrawCall &a = *curRects[c].call;
            const DrawCall &b = *prevRects[j].call;
            const int32_t wider = abs((a.gameRect.lrx - a.gameRect.ulx) - (b.gameRect.lrx - b.gameRect.ulx));
            const int32_t taller = abs((a.gameRect.lry - a.gameRect.uly) - (b.gameRect.lry - b.gameRect.uly));
            return (wider <= 1) && (taller <= 1) && ((wider + taller) > 0) && sameLook(a, b) && sameCorners(curRects[c], prevRects[j], true);
        };

        auto roundedNearer = [&](size_t c, size_t j) {
            const DrawCall &a = *curRects[c].call;
            const int32_t move = farthestMove(a, *prevRects[j].call);
            if (untextured || (move <= std::min(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly))) {
                return false;
            }

            if (curRounded[c] < 0) {
                curRounded[c] = INT32_MAX;
                for (size_t k : prevLike(c)) {
                    const int32_t distance = farthestMove(a, *prevRects[k].call);
                    if ((distance < curRounded[c]) && roundedAlike(c, k)) {
                        curRounded[c] = distance;
                    }
                }
            }

            if (prevRounded[j] < 0) {
                prevRounded[j] = INT32_MAX;
                for (size_t k : curLikePrev(j)) {
                    const int32_t distance = farthestMove(*curRects[k].call, *prevRects[j].call);
                    if ((distance < prevRounded[j]) && roundedAlike(k, j)) {
                        prevRounded[j] = distance;
                    }
                }
            }

            return std::min(curRounded[c], prevRounded[j]) <= (move / 4);
        };

        // Look-alikes that moved together pair by the move they share: where three or more textured rects still
        // unpaired drew the same textures at the same size and scale, the move (in quarter pixels, less than their
        // longer side each way) that takes the most of them onto a rect of the frame before with their look, within an
        // eighth of the move or a pixel, and the least far off in all, then the least, is the one they share when more
        // than half of them, and three or more, are taken onto one. Each then pairs with its own where the move takes
        // it there, and the rest, nearest first, each with the rect the move takes it nearest, within a quarter of the
        // move or two pixels; one the move takes onto none is left to the passes below. A particle system draws its
        // particles in the order of their slots and puts a new one in the slot of one gone, so where particles came or
        // went a rect's own is another particle, and a particle that moved farther than the particles are apart is
        // nearest another: Excitebike 64 draws the smoke over a campfire as a column of 14 to 18 puffs, 20 pixels by
        // 12 and 3 pixels apart, one born at the bottom as one goes at the top every few game frames, and as the bike
        // turns the camera moves the column up to 9 pixels a game frame. Its own or the nearest look-alike was a puff
        // beside it for up to 8 of the column's puffs a game frame, left unpaired (the stray in a run, below) and drawn
        // where the game put it as the rest glided, so the column's puffs flickered at the game's rate: 430 of 1921
        // in the game frames where the column moved 2 pixels or more (a camera cut's, which interpolates nothing, left
        // out). With the move its look-alikes share, 17 of 733 there. Dust of the same texture elsewhere on the screen,
        // moved otherwise, pairs below, as before.
        // Where no near move is shared, sprites that moved farther than their side share a far one (fartherMove): the
        // move that takes the most of them onto a look-alike within a quarter of it, when it takes three or more, twice
        // as many as the best near move at least (a group packed closer than its moves are long lies on look-alikes of
        // the frame before at many moves, and those take a few more than the near move at most where the group moved
        // less than its side), and three quarters of the fewer of the two frames' rects of the group at least, or more
        // than half of them where the move is within the group's longer side, each way, of the move of its mean (each
        // frame's rects' average place, withMean): as a view turns, the rects at the screen's edge come and go and move
        // farther than the rest, and a move that lies the group on look-alikes by chance is far from where it went. Each pairs
        // only with its own where it has one, and only with a look-alike of the same texels at its corners. After either
        // move, a rect left that moved farther than its side pairs by the move of the paired rect nearest it (movesAlike).
        // Mario Party 2's tree room draws a tree's apples as 21 sprites 24 pixels by 26, packed closer than they move as
        // the view turns from one tree to the next, 26 to 39 pixels a game frame, and the game draws them in an order of
        // its own that changes as the view turns: the order (their own) went no further than the third, where another
        // apple stood within a quarter of the move of where the third had been (nearerLookAlike), and of the rest some
        // were left unpaired and others paired with an apple beside them. In the game frames the view moved them
        // farthest, 8 or 9 of the 21 moved in the frames between, some of them the wrong way, and the rest held still and
        // stepped once a game frame. With the far move they share and out from it, all 21. The next tree's red apples,
        // 8 to 10 of them as they came in at the screen's edge, took 5 of 8 and 6 of 9 with their far move, and held
        // still in the frames between: of the 189 groups the room's two turns tried, the mean let 11 more take a far
        // move, each within 25 pixels of the group's, and turned away 4, each 40 pixels or more from it.
        // A move takes no rect onto a look-alike that is another rounded to its size (roundedNearer).
        if (!untextured) {
            thread_local std::vector<size_t> groupCur;
            thread_local std::vector<size_t> groupPrev;
            thread_local std::vector<std::pair<int32_t, int32_t>> groupMoves;
            thread_local std::vector<bool> curGrouped;
            curGrouped.assign(curRects.size(), false);

            // Moved farther than the rect's longer side either way, less than four times it each way and less than half
            // the scissor (withinHalfScissor), as far as farMove reaches.
            auto fartherMove = [&](const DrawCall &a, const DrawCall &b) {
                const int32_t side = std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly);
                const int32_t dx = abs(a.gameRect.ulx - b.gameRect.ulx);
                const int32_t dy = abs(a.gameRect.uly - b.gameRect.uly);
                return !movedLess(a, b) && (dx < (side * 4)) && (dy < (side * 4)) && withinHalfScissor(a, b);
            };

            // How far a rect of this frame, moved back by a move, lands from one of the frame before.
            auto offBy = [&](size_t c, size_t j, int32_t mx, int32_t my) {
                const DrawCall &a = *curRects[c].call;
                const DrawCall &b = *prevRects[j].call;
                return abs(a.gameRect.ulx - mx - b.gameRect.ulx) + abs(a.gameRect.uly - my - b.gameRect.uly);
            };

            for (size_t r = 0; r < curRects.size(); r++) {
                if (curGrouped[r] || (curFound[r] < prevRects.size()) || curInRow[r]) {
                    continue;
                }

                curGrouped[r] = true;
                groupPrev.clear();
                for (size_t j : prevLike(r)) {
                    if (!prevUsed[j] && sameTextures(*curRects[r].call, *prevRects[j].call)) {
                        groupPrev.push_back(j);
                    }
                }

                if (groupPrev.size() < 3) {
                    continue;
                }

                const DrawCall &model = *prevRects[groupPrev[0]].call;
                groupCur.clear();
                groupCur.push_back(r);
                for (size_t c : curLikePrev(groupPrev[0])) {
                    if ((c > r) && !curGrouped[c] && (curFound[c] == prevRects.size()) && !curInRow[c] && sameTextures(*curRects[c].call, model)) {
                        curGrouped[c] = true;
                        groupCur.push_back(c);
                    }
                }

                // A few dozen at most: each move is tried on every rect of the group against every one of the frame before.
                if ((groupCur.size() < 3) || ((groupCur.size() * groupPrev.size()) > 1024)) {
                    continue;
                }

                // The move of the group's rects, near (movedLess, taken within an eighth of the move) or far (fartherMove,
                // within a quarter), that takes the most of them onto a rect of the frame before with their look. Of
                // those that drew something: a rect wholly outside its scissor draws nothing, and where the game draws
                // one strip of a row past the scissor's edge, the step of the row's width that drops it takes it onto a
                // look-alike too, one more than the row's own step takes. Mario Party 3's Vine With Me in its original
                // aspect draws each canopy row as four strips 150 pixels wide on a scissor 320 wide, the last wholly
                // past its right edge, and as a row scrolled 2 pixels past a strip's width (from -149, 1, 151 and 301 to
                // -1, 149, 299 and 449) the step of 148 took all four onto a strip and the row's own step of 2 three:
                // every strip of the row paired with the one left of it, and the frames between drew the canopy up to
                // 111 pixels left of where it was, sliding it back over the game frame, twice in a race of a minute.
                // Counting those that drew, both take three, and the smaller, the row's own, is the one they share.
                auto drewNothing = [](const DrawCall &a) {
                    return (a.gameRect.lrx <= a.scissorRect.ulx) || (a.gameRect.ulx >= a.scissorRect.lrx) ||
                        (a.gameRect.lry <= a.scissorRect.uly) || (a.gameRect.uly >= a.scissorRect.lry);
                };

                size_t bestTaken = 0;
                int64_t bestOff = 0;
                int32_t bestSize = 0, bestX = 0, bestY = 0;
                auto findShared = [&](bool farther) {
                    groupMoves.clear();
                    for (size_t c : groupCur) {
                        for (size_t j : groupPrev) {
                            const DrawCall &a = *curRects[c].call;
                            const DrawCall &b = *prevRects[j].call;
                            if ((movedLess(a, b) || (farther && fartherMove(a, b))) && !roundedNearer(c, j)) {
                                groupMoves.emplace_back(a.gameRect.ulx - b.gameRect.ulx, a.gameRect.uly - b.gameRect.uly);
                            }
                        }
                    }

                    std::sort(groupMoves.begin(), groupMoves.end());
                    groupMoves.erase(std::unique(groupMoves.begin(), groupMoves.end()), groupMoves.end());
                    bestTaken = 0;
                    bestOff = 0;
                    bestSize = bestX = bestY = 0;
                    for (const std::pair<int32_t, int32_t> &move : groupMoves) {
                        const int32_t size = abs(move.first) + abs(move.second);
                        const int32_t takenBy = std::max(4, size / (farther ? 4 : 8));
                        size_t taken = 0;
                        int64_t off = 0;
                        for (size_t c : groupCur) {
                            if (drewNothing(*curRects[c].call)) {
                                continue;
                            }

                            int32_t least = INT32_MAX;
                            for (size_t j : groupPrev) {
                                const int32_t moveOff = offBy(c, j, move.first, move.second);
                                if ((moveOff < least) && (moveOff <= takenBy) && !roundedNearer(c, j)) {
                                    least = moveOff;
                                }
                            }

                            if (least <= takenBy) {
                                taken++;
                                off += least;
                            }
                        }

                        if ((taken > bestTaken) || ((taken == bestTaken) && ((off < bestOff) || ((off == bestOff) && (size < bestSize))))) {
                            bestTaken = taken;
                            bestOff = off;
                            bestSize = size;
                            bestX = move.first;
                            bestY = move.second;
                        }
                    }
                };

                // The move within the group's longer side, each way, of the move of its mean.
                auto withMean = [&]() {
                    int64_t curX = 0, curY = 0, prevX = 0, prevY = 0;
                    for (size_t c : groupCur) {
                        curX += curRects[c].call->gameRect.ulx;
                        curY += curRects[c].call->gameRect.uly;
                    }

                    for (size_t j : groupPrev) {
                        prevX += prevRects[j].call->gameRect.ulx;
                        prevY += prevRects[j].call->gameRect.uly;
                    }

                    const DrawCall &a = *curRects[groupCur[0]].call;
                    const int64_t nc = int64_t(groupCur.size());
                    const int64_t np = int64_t(groupPrev.size());
                    const int64_t side = std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly) * nc * np;
                    const int64_t offX = int64_t(bestX) * nc * np - (curX * np - prevX * nc);
                    const int64_t offY = int64_t(bestY) * nc * np - (curY * np - prevY * nc);
                    return (offX < side) && (-offX < side) && (offY < side) && (-offY < side);
                };

                findShared(false);
                bool farther = false, asNear = false;
                if ((bestTaken < 3) || ((bestTaken * 2) <= groupCur.size())) {
                    const size_t nearTaken = bestTaken;
                    const int32_t nearX = bestX, nearY = bestY;
                    findShared(true);
                    farther = true;

                    // The far round's move, where the near round's best is within its reach, is the same move taken
                    // wider: a view turning in perspective moves a tree's apples a few pixels apart, so an eighth of the
                    // move took half of them and a quarter takes nearly all. Mario Party 2's tree room turned its right
                    // tree with nine of ten apples taken that way, and refused for the near round's five, paired the
                    // apples with their neighbours (the nearest look-alike, below) and shook them on their leaves.
                    asNear = (nearTaken > 0) && ((abs(bestX - nearX) + abs(bestY - nearY)) <= std::max(4, bestSize / 4));
                    const size_t fewer = std::min(groupCur.size(), groupPrev.size());
                    if ((bestTaken < 3) || ((bestTaken < (nearTaken * 2)) && !asNear) || (((bestTaken * 4) < (fewer * 3)) && (((bestTaken * 2) <= fewer) || !withMean()))) {
                        continue;
                    }
                }

                // A far move pairs a rect only with its own where it has one, and with a look-alike of the same texels at
                // its corners that it moved farther than its side from (fartherMove). The near move taken wider (asNear)
                // pairs past the own too, as the near round does: an apple coming into the tree room's view is drawn
                // among the rest, every one after it takes the own of the one before it in the order, and held to those,
                // thirteen apples of the left tree went unpaired at once. Nor does an own hold that neither stayed
                // (movedLess) nor moved with the group (within pairBy of its move): the same shift in the order, on a
                // move of the view the near round doesn't share.
                auto ownHolds = [&](size_t c) {
                    const size_t own = curOwn[c];
                    return (own < prevRects.size()) && !asNear &&
                        (movedLess(*curRects[c].call, *prevRects[own].call) || (offBy(c, own, bestX, bestY) <= std::max(8, bestSize / 4)));
                };

                auto mayPair = [&](size_t c, size_t j) {
                    return !farther || ((!ownHolds(c) || (curOwn[c] == j)) && (fartherMove(*curRects[c].call, *prevRects[j].call) || movedLess(*curRects[c].call, *prevRects[j].call)) &&
                        sameCorners(curRects[c], prevRects[j], false));
                };

                const int32_t ownBy = std::max(4, bestSize / (farther ? 4 : 8));
                for (size_t c : groupCur) {
                    const size_t own = curOwn[c];
                    if ((own < prevRects.size()) && !prevUsed[own] && sameTextures(*curRects[c].call, *prevRects[own].call) && (offBy(c, own, bestX, bestY) <= ownBy) && mayPair(c, own)) {
                        curFound[c] = own;
                        prevUsed[own] = true;
                    }
                }

                const int32_t pairBy = std::max(8, bestSize / 4);
                while (true) {
                    int32_t least = pairBy + 1;
                    size_t leastC = 0, leastJ = 0;
                    for (size_t c : groupCur) {
                        if (curFound[c] < prevRects.size()) {
                            continue;
                        }

                        for (size_t j : groupPrev) {
                            const int32_t off = (prevUsed[j] || !mayPair(c, j) || roundedNearer(c, j)) ? INT32_MAX : offBy(c, j, bestX, bestY);
                            if (off < least) {
                                least = off;
                                leastC = c;
                                leastJ = j;
                            }
                        }
                    }

                    if (least > pairBy) {
                        break;
                    }

                    curFound[leastC] = leastJ;
                    prevUsed[leastJ] = true;
                }

                // Out from the move they share, a rect left that moved farther than its side pairs by the move of the
                // paired rect of its group nearest it on the screen: with the look-alike, of the same texels at its
                // corners, that it moved from alike with that one (movesAlike), the most alike first, a rect at a time
                // until none pairs. A view turning in perspective moves what is nearer the screen's edge farther.
                bool grew = true;
                while (grew) {
                    grew = false;
                    for (size_t c : groupCur) {
                        if (curFound[c] < prevRects.size()) {
                            continue;
                        }

                        const DrawCall &a = *curRects[c].call;
                        int32_t nearest = INT32_MAX, nearX = 0, nearY = 0;
                        for (size_t k : groupCur) {
                            if (curFound[k] >= prevRects.size()) {
                                continue;
                            }

                            const DrawCall &n = *curRects[k].call;
                            const DrawCall &m = *prevRects[curFound[k]].call;
                            const int32_t distance = abs(n.gameRect.ulx - a.gameRect.ulx) + abs(n.gameRect.uly - a.gameRect.uly);
                            if (distance < nearest) {
                                nearest = distance;
                                nearX = n.gameRect.ulx - m.gameRect.ulx;
                                nearY = n.gameRect.uly - m.gameRect.uly;
                            }
                        }

                        int32_t least = INT32_MAX;
                        size_t leastJ = prevRects.size();
                        for (size_t j : groupPrev) {
                            const DrawCall &b = *prevRects[j].call;
                            const int32_t dx = a.gameRect.ulx - b.gameRect.ulx;
                            const int32_t dy = a.gameRect.uly - b.gameRect.uly;
                            const int32_t off = abs(dx - nearX) + abs(dy - nearY);
                            if ((nearest < INT32_MAX) && !prevUsed[j] && (!ownHolds(c) || (curOwn[c] == j)) && (off < least) && (fartherMove(a, b) || movedLess(a, b)) && movesAlike(a, dx, dy, nearX, nearY) &&
                                sameCorners(curRects[c], prevRects[j], false) && !roundedNearer(c, j))
                            {
                                least = off;
                                leastJ = j;
                            }
                        }

                        if (leastJ < prevRects.size()) {
                            curFound[c] = leastJ;
                            prevUsed[leastJ] = true;
                            grew = true;
                        }
                    }
                }
            }
        }

        for (size_t r = 0; r < curRects.size(); r++) {
            if ((curFound[r] < prevRects.size()) || curInRow[r]) {
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            if (untextured) {
                // A rect of colour where the frame before drew one of its size, in another colour, stays (above).
                bool placeDrawn = false;
                for (size_t j = 0; (j < prevRects.size()) && !placeDrawn; j++) {
                    const DrawCall &prevCall = *prevRects[j].call;
                    placeDrawn = (prevCall.gameRect.ulx == curCall.gameRect.ulx) && (prevCall.gameRect.uly == curCall.gameRect.uly) && sameSize(curCall, prevCall);
                }

                if (placeDrawn) {
                    continue;
                }
            }

            const size_t own = curOwn[r];
            if (own < prevRects.size()) {
                const DrawCall &ownCall = *prevRects[own].call;
                if (!prevUsed[own] && ((movedLess(curCall, ownCall) && sameTextures(curCall, ownCall)) || onlyOneFar(r, own) || movedWithRun(r))) {
                    curFound[r] = own;
                    prevUsed[own] = true;
                }

                continue;
            }

            // The nearest look-alike, but not one that is another rect's own (drawn in its place in the order): that
            // rect moved farther than it, and a cut pass below pairs it. Mario Party 2's tree room turning drew an apple
            // new at the window's top beside one cut there, took the cut one's own for the new one, and shook the cut
            // one on its leaves. Nor one that is another rect rounded to this one's size (roundedNearer).
            int32_t nearest = INT32_MAX;
            for (size_t j : prevLike(r)) {
                const DrawCall &prevCall = *prevRects[j].call;
                if (prevUsed[j] || ((prevOwner[j] < curRects.size()) && (prevOwner[j] != r)) || !movedLess(curCall, prevCall) || !sameTextures(curCall, prevCall)) {
                    continue;
                }

                const int32_t distance = abs(prevCall.gameRect.ulx - curCall.gameRect.ulx) + abs(prevCall.gameRect.uly - curCall.gameRect.uly);
                if ((distance < nearest) && !roundedNearer(r, j)) {
                    nearest = distance;
                    curFound[r] = j;
                }
            }

            // None near: the one look-alike of a rect no other shares, farther (onlyOneFar).
            if (curFound[r] == prevRects.size()) {
                for (size_t j : prevLike(r)) {
                    if (!prevUsed[j] && onlyOneFar(r, j)) {
                        curFound[r] = j;
                        break;
                    }
                }
            }

            // Farther than its shorter side, a look-alike of another size nearer is the rect itself, cut to that size,
            // where it shows the same texels at one of its corners each way (sameCorners): another glyph of its font
            // page has the same look and differs at both. Excitebike 64 slides its Rider Select stats card 7 pixels a
            // game frame, the width of its font's r, and the b beside Turbo's r, a pixel from where the r was, passed
            // for the r cut wider: the r went unpaired, and the frames between drew it where the game put it, on the b.
            if (curFound[r] < prevRects.size()) {
                const DrawCall &foundCall = *prevRects[curFound[r]].call;
                const int32_t shorter = std::min(curCall.gameRect.lrx - curCall.gameRect.ulx, curCall.gameRect.lry - curCall.gameRect.uly);
                if ((abs(foundCall.gameRect.ulx - curCall.gameRect.ulx) >= shorter) || (abs(foundCall.gameRect.uly - curCall.gameRect.uly) >= shorter)) {
                    for (size_t j : prevLike(r)) {
                        const DrawCall &prevCall = *prevRects[j].call;
                        const int32_t distance = abs(prevCall.gameRect.ulx - curCall.gameRect.ulx) + abs(prevCall.gameRect.uly - curCall.gameRect.uly);
                        if ((distance < nearest) && !sameSize(curCall, prevCall) && sameLook(curCall, prevCall) && sameCorners(curRects[r], prevRects[j], true)) {
                            curFound[r] = prevRects.size();
                            break;
                        }
                    }
                }
            }

            if (curFound[r] < prevRects.size()) {
                prevUsed[curFound[r]] = true;
            }
        }

        // Where the paired look-alike nearest it on the screen moved farther than its side, as a view turning fast moves
        // them, a rect moved from j alike with that one (movesAlike), by the edge each way that moved nearer its move: the
        // other edge of a rect cut there moved by the cut too. Mario Party 2's tree room, turning, paired an apple cut at
        // the window's top with its own in draw order, 11 pixels left, as the apples beside it moved 46 right. That
        // look-alike and its move are r's alone, so they are found once for r (nearAlike), not again for each j: found
        // for each, the search below asked every rect of the frame for each pair of one of this frame and one before,
        // 27 million look comparisons a frame for the 300 strips of Mario Party's Memory Match intro, 35-60 ms each.
        struct NearAlike {
            int32_t nearest = INT32_MAX;
            int32_t x = 0;
            int32_t y = 0;
        };

        auto nearAlike = [&](size_t r) {
            const DrawCall &a = *curRects[r].call;
            NearAlike alike;
            for (size_t n : curLike(r)) {
                if ((n == r) || (curFound[n] >= prevRects.size())) {
                    continue;
                }

                const DrawCall &c = *curRects[n].call;
                const DrawCall &d = *prevRects[curFound[n]].call;
                const int32_t distance = abs(c.gameRect.ulx - a.gameRect.ulx) + abs(c.gameRect.uly - a.gameRect.uly);
                if ((distance < alike.nearest) && sameLookNow(c, a)) {
                    alike.nearest = distance;
                    alike.x = c.gameRect.ulx - d.gameRect.ulx;
                    alike.y = c.gameRect.uly - d.gameRect.uly;
                }
            }

            return alike;
        };

        auto edgeAlike = [&](size_t r, size_t j, const NearAlike &alike) {
            const DrawCall &a = *curRects[r].call;
            const DrawCall &b = *prevRects[j].call;
            const int32_t nearest = alike.nearest, nearX = alike.x, nearY = alike.y;
            const int32_t side = std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly);
            if ((nearest == INT32_MAX) || ((abs(nearX) + abs(nearY)) <= side)) {
                return true;
            }

            auto nearer = [](int32_t ulMove, int32_t lrMove, int32_t move) {
                return (abs(ulMove - move) <= abs(lrMove - move)) ? ulMove : lrMove;
            };

            const int32_t dx = nearer(a.gameRect.ulx - b.gameRect.ulx, a.gameRect.lrx - b.gameRect.lrx, nearX);
            const int32_t dy = nearer(a.gameRect.uly - b.gameRect.uly, a.gameRect.lry - b.gameRect.lry, nearY);
            return movesAlike(a, dx, dy, nearX, nearY);
        };

        // A look-alike of another size whose edges follow it (edgesFollow) and moved alike (edgeAlike), but not another
        // rect's own (above), and its own where that moved alike. Its own that is the same rect rounded otherwise
        // (roundedAlike) need only have moved as little as one of the same size does (movedLess): a strip a few rows
        // high moves farther than its height, which edgesFollow doesn't take. Mario Party 2's Rainbow Run scrolls its
        // sky, strips of 3 and 2 rows drawn 1.42 times as large in a wide window, 5.75 pixels a game frame, and each
        // strip's height, 4.25 pixels or 4.5, 2.75 or 3, turned over as its edges were rounded to quarter pixels: of
        // 57 strips on the screen 21 did in one game frame. The most of them followed the strips they meet (below), and
        // the others were drawn where the game put them while the rest slid, a black line beside each. A strip come in at
        // one end and one gone at the other break the order the rects' own are found by, and those between have none:
        // there it is its own that is drawn next to the same strip in both frames, before it or after it (besideAlike),
        // whatever that strip's scale: the game fits a strip's texels to its rounded height, so the thin ones are drawn
        // at 0.70 texels a pixel in one frame and 0.79 in the next, and the strip between two of those had none beside
        // it of the same look.
        auto besideAlike = [&](size_t r, size_t j) {
            auto alikeAt = [&](size_t c, size_t p) {
                if ((c >= curRects.size()) || (p >= prevRects.size())) {
                    return false;
                }

                const DrawCall &a = *curRects[c].call;
                const DrawCall &b = *prevRects[p].call;
                const bool sameScale = (a.rectDsdx == b.rectDsdx) && (a.rectDtdy == b.rectDtdy);
                return sameTiles(a, b) && sameCorners(curRects[c], prevRects[p], true, !sameScale);
            };

            return (curOwn[r] == prevRects.size()) && (((r > 0) && (j > 0) && alikeAt(r - 1, j - 1)) || alikeAt(r + 1, j + 1));
        };

        for (size_t r = 0; (r < curRects.size()) && !untextured; r++) {
            if ((curFound[r] < prevRects.size()) || curInRow[r]) {
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            const NearAlike alike = nearAlike(r);
            const bool ownAlike = (curOwn[r] < prevRects.size()) && edgeAlike(r, curOwn[r], alike);
            int32_t nearest = INT32_MAX;
            for (size_t j : prevLike(r)) {
                const DrawCall &prevCall = *prevRects[j].call;
                if ((ownAlike && (j != curOwn[r])) || !edgeAlike(r, j, alike) || ((prevOwner[j] < curRects.size()) && (prevOwner[j] != r)) || prevUsed[j] ||
                    sameSize(curCall, prevCall) || !sameLook(curCall, prevCall) ||
                    (!edgesFollow(curRects[r], prevRects[j]) && (((j != curOwn[r]) && !besideAlike(r, j)) || !movedLess(curCall, prevCall) || !roundedAlike(r, j))))
                {
                    continue;
                }

                const int32_t distance = abs(prevCall.gameRect.ulx - curCall.gameRect.ulx) + abs(prevCall.gameRect.uly - curCall.gameRect.uly) +
                    abs(prevCall.gameRect.lrx - curCall.gameRect.lrx) + abs(prevCall.gameRect.lry - curCall.gameRect.lry);
                if (distance < nearest) {
                    nearest = distance;
                    curFound[r] = j;
                }
            }

            if (curFound[r] < prevRects.size()) {
                prevUsed[curFound[r]] = true;
            }
        }

        // A rect left of a size its look-alike before it was not, cut at an edge of the screen as the view moves it out
        // or in, pairs by the move of the paired rect of its look nearest it on the screen: with the look-alike, the
        // same texels at a corner each way, that it moved from alike with that one at an edge each way (movesAlike), the
        // most alike. Sprites of a view turning fast move farther than their side, past what edgesFollow takes, and one
        // cut where the screen ends, left unpaired, is drawn where the game put it while the rest slide.
        for (size_t r = 0; (r < curRects.size()) && !untextured; r++) {
            if ((curFound[r] < prevRects.size()) || curInRow[r]) {
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            int32_t nearest = INT32_MAX, nearX = 0, nearY = 0;
            for (size_t k : curLike(r)) {
                if ((k == r) || (curFound[k] >= prevRects.size())) {
                    continue;
                }

                const DrawCall &n = *curRects[k].call;
                const DrawCall &m = *prevRects[curFound[k]].call;
                const int32_t distance = abs(n.gameRect.ulx - curCall.gameRect.ulx) + abs(n.gameRect.uly - curCall.gameRect.uly);
                if ((distance < nearest) && sameTextures(n, m) && sameLookNow(n, curCall)) {
                    nearest = distance;
                    nearX = n.gameRect.ulx - m.gameRect.ulx;
                    nearY = n.gameRect.uly - m.gameRect.uly;
                }
            }

            const int32_t side = std::max(curCall.gameRect.lrx - curCall.gameRect.ulx, curCall.gameRect.lry - curCall.gameRect.uly);
            if ((nearest == INT32_MAX) || (abs(nearX) >= (side * 4)) || (abs(nearY) >= (side * 4))) {
                continue;
            }

            const int32_t alikeBy = std::max(std::max(side * 3 / 8, (abs(nearX) + abs(nearY)) / 4), 8);
            int32_t least = INT32_MAX;
            for (size_t j : prevLike(r)) {
                const DrawCall &prevCall = *prevRects[j].call;
                if (((curOwn[r] < prevRects.size()) && (j != curOwn[r])) || prevUsed[j] || sameSize(curCall, prevCall) || !sameLook(curCall, prevCall) ||
                    !withinHalfScissor(curCall, prevCall) || !sameCorners(curRects[r], prevRects[j], true))
                {
                    continue;
                }

                const int32_t offX = std::min(abs(curCall.gameRect.ulx - prevCall.gameRect.ulx - nearX), abs(curCall.gameRect.lrx - prevCall.gameRect.lrx - nearX));
                const int32_t offY = std::min(abs(curCall.gameRect.uly - prevCall.gameRect.uly - nearY), abs(curCall.gameRect.lry - prevCall.gameRect.lry - nearY));

                // Its own, drawn in its place in the order, may move alike within half the nearest one's move: the
                // nearest of its look can be on another tree, nearer or farther, that the view turns slower or faster.
                const int32_t bar = (j == curOwn[r]) ? std::max(alikeBy, (abs(nearX) + abs(nearY)) / 2) : alikeBy;
                if (((offX + offY) <= bar) && ((offX + offY) < least)) {
                    least = offX + offY;
                    curFound[r] = j;
                }
            }

            if (curFound[r] < prevRects.size()) {
                prevUsed[curFound[r]] = true;
            }
        }

        // At another scale: the same tiles, moved less than its longer side, the same texels at its corners at its
        // scale (sameCorners). Mario Party 3's Story Mode setup flies its clouds in and out, each puff a sprite drawn at
        // a little over half its texture's size and zoomed a little every game frame, and a puff a pixel narrower as
        // its edges rounded (35 pixels at 1.86 texels a pixel, then 34 at 1.85) ended 2 texels from where it ended
        // before, more than the texel the corners were held to: those puffs went unpaired, and the frames between drew
        // them where the game put them while Lakitu and the rest of the clouds slid, sky opening between them. Its move
        // is its centre's, less than the longer side of the larger of the two each way and than half the scissor: a
        // zoom moves a rect's edges far where its centre stays. Mario Party 3's title picture zooms in from 211 pixels
        // wide to 590 in a game frame, about its middle, each strip's left edge 189 pixels farther left, more than half
        // the scissor (withinHalfScissor's test of a rect's corner): its strips went unpaired, and the frame between
        // drew the picture at its new size, held for a present as the game's frame came. Its tiles and corners are
        // compared from the tile's start (sameTilesIn's fromTileStart): a rect paired here is drawn with its own
        // texcoords and tiles, its texture stretched across where it is drawn between, so only the texels it samples
        // matter. The same setup's level cloud starts each puff's tile, 47 texels wide, somewhere else every game frame
        // (27 texels in, then 54) with the puff's texcoords moved alike, the same texels sampled: those puffs went
        // unpaired while the cloud slid in, the puffs stepping at the game's rate.
        auto centreMovedLess = [](const DrawCall &a, const DrawCall &b, int32_t sides = 1) {
            const int32_t side = sides * std::max(std::max(a.gameRect.lrx - a.gameRect.ulx, a.gameRect.lry - a.gameRect.uly),
                std::max(b.gameRect.lrx - b.gameRect.ulx, b.gameRect.lry - b.gameRect.uly));
            const int32_t moveX = abs((a.gameRect.ulx + a.gameRect.lrx) - (b.gameRect.ulx + b.gameRect.lrx)) / 2;
            const int32_t moveY = abs((a.gameRect.uly + a.gameRect.lry) - (b.gameRect.uly + b.gameRect.lry)) / 2;
            const int32_t halfX = (a.scissorRect.lrx - a.scissorRect.ulx) / 2;
            const int32_t halfY = (a.scissorRect.lry - a.scissorRect.uly) / 2;
            return (moveX < side) && (moveY < side) && (moveX < halfX) && (moveY < halfY);
        };

        // Farther than that, less than four times its longer side, as onlyOneFar at one scale, but only a rect whose first
        // tile has a pair key (LoadTile::pairKey), the port's word that it is one thing from frame to frame: without one,
        // a sparkle the game grows and shrinks is a dozen others at another size (onlyOneFar). It is the only rect of each
        // frame with those tiles, at any scale. Mario Party 3's Mario's Puzzle Party flies four Lakitus in, growing, each
        // with a cloud, a box and a digit on it: the digit, 5 to 20 pixels tall, moves up to 2.3 times its height a game
        // frame, went unpaired, and shook in its box while the rest slid (n64hub/mario-party-trinity-recomp#895).
        auto onlyOneFarAtScale = [&](size_t r, size_t j) {
            const DrawCall &a = *curRects[r].call;
            const DrawCall &b = *prevRects[j].call;
            if ((a.tileCount == 0) || (a.tileIndex >= curData.callTiles.size()) || (curData.callTiles[a.tileIndex].loadTile.pairKey == 0) ||
                !centreMovedLess(a, b, 4) || !sameTiles(a, b))
            {
                return false;
            }

            for (size_t k : prevLike(r)) {
                if ((k != j) && sameTiles(a, *prevRects[k].call)) {
                    return false;
                }
            }

            for (size_t c : curLikePrev(j)) {
                if ((c != r) && sameTiles(*curRects[c].call, b)) {
                    return false;
                }
            }

            return true;
        };

        thread_local std::vector<bool> curScaled;
        curScaled.assign(curRects.size(), false);
        thread_local std::vector<bool> curJoined;
        thread_local std::vector<FixedRect> curPrevRect;
        curJoined.assign(curRects.size(), false);
        curPrevRect.resize(curRects.size());
        auto pairAtScale = [&](bool fromTileStart, bool cutToo) {
            for (size_t r = 0; r < curRects.size(); r++) {
                if ((curFound[r] < prevRects.size()) || curInRow[r]) {
                    continue;
                }

                const DrawCall &curCall = *curRects[r].call;
                int32_t nearest = INT32_MAX;
                for (size_t j : prevLike(r, fromTileStart)) {
                    const DrawCall &prevCall = *prevRects[j].call;
                    const bool sameScale = (curCall.rectDsdx == prevCall.rectDsdx) && (curCall.rectDtdy == prevCall.rectDtdy);
                    if (((curOwn[r] < prevRects.size()) && (j != curOwn[r])) || prevUsed[j] || sameScale ||
                        (!centreMovedLess(curCall, prevCall) && !onlyOneFarAtScale(r, j)) ||
                        !sameTilesIn(curCall, curData, prevCall, prevData, fromTileStart) || !sameCorners(curRects[r], prevRects[j], false, true, cutToo))
                    {
                        continue;
                    }

                    const int32_t distance = abs(prevCall.gameRect.ulx - curCall.gameRect.ulx) + abs(prevCall.gameRect.uly - curCall.gameRect.uly) +
                        abs(prevCall.gameRect.lrx - curCall.gameRect.lrx) + abs(prevCall.gameRect.lry - curCall.gameRect.lry);
                    if (distance < nearest) {
                        nearest = distance;
                        curFound[r] = j;
                    }
                }

                if (curFound[r] < prevRects.size()) {
                    prevUsed[curFound[r]] = true;
                    curScaled[r] = true;
                }
            }
        };

        // How b meets a: 1 above it, 2 below it, 3 left of it, 4 right of it, along the whole of an edge, within a pixel
        // of it, or 0, not at all.
        auto meetsAt = [](const FixedRect &a, const FixedRect &b) {
            if ((abs(a.ulx - b.ulx) <= 1) && (abs(a.lrx - b.lrx) <= 1)) {
                return (abs(b.lry - a.uly) <= 4) ? 1 : ((abs(b.uly - a.lry) <= 4) ? 2 : 0);
            }

            if ((abs(a.uly - b.uly) <= 1) && (abs(a.lry - b.lry) <= 1)) {
                return (abs(b.lrx - a.ulx) <= 4) ? 3 : ((abs(b.ulx - a.lrx) <= 4) ? 4 : 0);
            }

            return 0;
        };

        // A strip of a picture the game scales that it also drew something new into: drawn just before or just after a
        // strip that paired at another scale and meeting it, as the rect drawn there the frame before met that strip's
        // pair, on the same side of it, its tiles set up the same but for their texels. It is that strip, drawn between
        // where it was and here with this frame's texels, and so is one that meets it in turn. Mario Party's speech
        // boxes open and close as strips of rows, each layer 5 or 6 of them, and their text is drawn into the strips as
        // they do: a strip whose text had just changed went unpaired and was drawn at the box's new size while the rest
        // was drawn between, its row wider than the box (n64hub/mario-party-trinity-recomp#334).
        auto pairBeside = [&]() {
            bool more = true;
            while (more) {
                more = false;
                for (size_t r = 0; r < curRects.size(); r++) {
                    for (int side = 0; (side < 2) && (curFound[r] == prevRects.size()) && !curInRow[r]; side++) {
                        const size_t c = (side == 0) ? (r - 1) : (r + 1);
                        if (((side == 0) && (r == 0)) || (c >= curRects.size()) || !curScaled[c]) {
                            continue;
                        }

                        const size_t beside = curFound[c];
                        const size_t j = (side == 0) ? (beside + 1) : (beside - 1);
                        if (((side == 1) && (beside == 0)) || (j >= prevRects.size()) || prevUsed[j] || ((curOwn[r] < prevRects.size()) && (j != curOwn[r]))) {
                            continue;
                        }

                        const int at = meetsAt(curRects[c].call->rect, curRects[r].call->rect);
                        if ((at == 0) || (at != meetsAt(prevRects[beside].call->rect, prevRects[j].call->rect)) ||
                            !sameTilesIn(*curRects[r].call, curData, *prevRects[j].call, prevData, true, true))
                        {
                            continue;
                        }

                        curFound[r] = j;
                        prevUsed[j] = true;
                        curScaled[r] = true;
                        more = true;
                    }
                }
            }
        };

        // A small picture lying on one the game scales, scaled with it: a rect at another scale than one of the frame
        // before, each of its edges there within two pixels (the game rounds them) of where the picture under its middle
        // takes it. That picture is the rect paired at another scale drawn last before it there, with those that meet it
        // (meetsAt), the strips it is drawn as. However far it moved, it is that one: the edges say so, where the passes
        // above have only how far its middle moved against its own size to tell it by. So its texels may be others, the
        // next picture of a sprite that is animated as it moves, but one with its own texels is taken first. The arrow in
        // the corner of Mario Party 2's speech boxes, 3 to 10 pixels wide as a box opens, moves up to 35 pixels a game
        // frame with that corner, and it went unpaired: the frames between drew the box halfway and its arrow already at
        // its next place, outside the box.
        auto pairRiding = [&]() {
            bool anyScaled = false;
            for (size_t r = 0; (r < curRects.size()) && !anyScaled; r++) {
                anyScaled = curScaled[r];
            }

            // Those paired before this pass: a rect paired here is no part of a picture under another.
            // The picture last looked up is kept, as what lies on one is most often drawn together.
            thread_local std::vector<bool> under;
            thread_local std::vector<bool> inPicture;
            thread_local std::vector<size_t> strips;
            under = curScaled;
            inPicture.assign(curRects.size(), false);
            strips.clear();
            FixedRect here, there;
            for (int anyTexels = 0; (anyTexels < 2) && anyScaled; anyTexels++) {
                for (size_t r = 0; r < curRects.size(); r++) {
                    if ((curFound[r] < prevRects.size()) || curInRow[r]) {
                        continue;
                    }

                    const DrawCall &curCall = *curRects[r].call;
                    const FixedRect &a = curCall.rect;
                    const int32_t middleX = (a.ulx + a.lrx) / 2;
                    const int32_t middleY = (a.uly + a.lry) / 2;
                    size_t on = curRects.size();
                    for (size_t c = r; (c > 0) && (on == curRects.size()); c--) {
                        const FixedRect &b = curRects[c - 1].call->rect;
                        if (under[c - 1] && (middleX >= b.ulx) && (middleX < b.lrx) && (middleY >= b.uly) && (middleY < b.lry)) {
                            on = c - 1;
                        }
                    }

                    if (on == curRects.size()) {
                        continue;
                    }

                    if (!inPicture[on]) {
                        inPicture.assign(curRects.size(), false);
                        inPicture[on] = true;
                        strips.assign(1, on);
                        here = curRects[on].call->rect;
                        there = prevRects[curFound[on]].call->rect;
                        for (size_t n = 0; n < strips.size(); n++) {
                            const FixedRect &strip = curRects[strips[n]].call->rect;
                            for (size_t c = 0; c < curRects.size(); c++) {
                                if (!under[c] || inPicture[c] || (meetsAt(strip, curRects[c].call->rect) == 0)) {
                                    continue;
                                }

                                inPicture[c] = true;
                                strips.push_back(c);
                                here.merge(curRects[c].call->rect);
                                there.merge(prevRects[curFound[c]].call->rect);
                            }
                        }
                    }

                    const int32_t hereX = here.lrx - here.ulx, hereY = here.lry - here.uly;
                    const int32_t thereX = there.lrx - there.ulx, thereY = there.lry - there.uly;
                    if ((hereX <= 0) || (hereY <= 0) || (thereX <= 0) || (thereY <= 0) || ((a.lrx - a.ulx) > hereX) || ((a.lry - a.uly) > hereY)) {
                        continue;
                    }

                    const int32_t ulx = there.ulx + int32_t(int64_t(a.ulx - here.ulx) * thereX / hereX);
                    const int32_t lrx = there.ulx + int32_t(int64_t(a.lrx - here.ulx) * thereX / hereX);
                    const int32_t uly = there.uly + int32_t(int64_t(a.uly - here.uly) * thereY / hereY);
                    const int32_t lry = there.uly + int32_t(int64_t(a.lry - here.uly) * thereY / hereY);
                    int32_t nearest = INT32_MAX;
                    for (size_t j : prevLike(r, true, anyTexels != 0)) {
                        const DrawCall &prevCall = *prevRects[j].call;
                        const FixedRect &b = prevCall.rect;
                        const int32_t offUlx = abs(b.ulx - ulx), offUly = abs(b.uly - uly), offLrx = abs(b.lrx - lrx), offLry = abs(b.lry - lry);
                        const bool sameScale = (curCall.rectDsdx == prevCall.rectDsdx) && (curCall.rectDtdy == prevCall.rectDtdy);
                        if (prevUsed[j] || sameScale || ((curOwn[r] < prevRects.size()) && (j != curOwn[r])) ||
                            (std::max(std::max(offUlx, offUly), std::max(offLrx, offLry)) > 8) || ((offUlx + offUly + offLrx + offLry) >= nearest) ||
                            !sameTilesIn(curCall, curData, prevCall, prevData, true, anyTexels != 0) || !sameCorners(curRects[r], prevRects[j], false, true))
                        {
                            continue;
                        }

                        nearest = offUlx + offUly + offLrx + offLry;
                        curFound[r] = j;
                    }

                    if (curFound[r] < prevRects.size()) {
                        prevUsed[curFound[r]] = true;
                        curScaled[r] = true;
                    }
                }
            }
        };

        // First with each tile's window where it was, and the strips beside those. Then, of the rects left, from the
        // tile's start: the strips of one picture that hold nothing but its background are all alike from there. A strip
        // of Mario Party's speech box whose text had just gone took the box's empty top strip, 56 pixels above it, for
        // itself, and the strips that meet it here (below) were drawn halfway to there with it: a band of the box two
        // strips high was missing for a frame as it opened (n64hub/mario-party-trinity-recomp#334). Then, of those left,
        // one cut at the screen's edge in either frame, its corners there apart (cutToo). Mario Party 2 zooms the picture
        // behind Totem Pole Pound's winner, strips of 9 and 10 rows, and in the game frame the one at the top was first
        // cut there (3 to 13, then 0 to 7) it went unpaired: the frames between drew it at its new place while the strips
        // under it moved up from 12 to 6, a black line between them. Last, what lies on a picture paired so (pairRiding).
        if (!untextured) {
            pairAtScale(false, false);
            pairBeside();
            pairAtScale(true, false);
            pairAtScale(true, true);
            pairBeside();
            pairRiding();
        }

        // Two rects paired at another scale that meet here along the whole of an edge (meetsAt), as the strips of one
        // picture do, and did not meet in the frame before are drawn meeting in the frames between too, that edge of
        // each between there and the middle of where the two were: drawn each between its own, they would open a gap
        // where they meet, or lay one over the other. Mario Party 2 shrinks a speech box as it closes, its picture
        // drawn as strips of rows, and re-cuts the strips as it does: the frame before drew a 2-pixel strip between
        // each two that it no longer draws, the strips left moved apart at their meeting edges (a pixel up above, a
        // pixel down below), and the frame between showed a row of what is behind across the text at each. Not along a
        // part of an edge, which is another picture lying there: the same box opens and closes with an arrow and the
        // speaker's portrait over it, and in a game frame where the edge of one of those came to the row two strips
        // meet at, one strip took its move for that edge and the other kept its own, a line of what is behind across
        // the whole box (n64hub/mario-party-trinity-recomp#977).
        if (!untextured) {
            for (size_t a = 0; a < curRects.size(); a++) {
                if (curScaled[a] && !curJoined[a]) {
                    curPrevRect[a] = prevRects[curFound[a]].call->rect;
                }
            }

            for (size_t a = 0; a < curRects.size(); a++) {
                for (size_t b = 0; (b < curRects.size()) && curScaled[a]; b++) {
                    if ((a == b) || !curScaled[b]) {
                        continue;
                    }

                    const FixedRect &ca = curRects[a].call->rect;
                    const FixedRect &cb = curRects[b].call->rect;
                    const FixedRect &pa = prevRects[curFound[a]].call->rect;
                    const FixedRect &pb = prevRects[curFound[b]].call->rect;
                    if ((meetsAt(ca, cb) == 2) && (ca.lry == cb.uly) && (pa.lry != pb.uly)) {
                        curPrevRect[a].lry = curPrevRect[b].uly = (pa.lry + pb.uly) / 2;
                        curJoined[a] = curJoined[b] = true;
                    }

                    if ((meetsAt(ca, cb) == 4) && (ca.lrx == cb.ulx) && (pa.lrx != pb.ulx)) {
                        curPrevRect[a].lrx = curPrevRect[b].ulx = (pa.lrx + pb.ulx) / 2;
                        curJoined[a] = curJoined[b] = true;
                    }
                }
            }
        }

        // A rect of colour of another size than its look-alike before it, each edge where that one's was or where an
        // edge of a textured rect given a move (in the pass before this one) is and was: a frame around a picture that
        // zooms, drawn as rects of colour that meet it, grows and shrinks with it. Mario Party 2 opens a board with a
        // star wipe, a star picture zoomed out from the screen's middle at another scale every game frame and four
        // white rects around it out to the screen's edges, and with the star paired at its scale (centreMovedLess) and
        // the white rects, each of another size every game frame, unpaired, the frame between drew the star between
        // its sizes and the white at the game's new size, a square ring of the board showing between them.
        if (untextured) {
            thread_local std::vector<RectCall> movers;
            thread_local std::vector<bool> moverDropped;
            collect(curWorkload, movers, false);
            moverDropped.assign(movers.size(), false);
            auto edgeFollows = [&](int32_t curEdge, int32_t prevEdge, bool vertical) {
                for (size_t k = 0; k < movers.size(); k++) {
                    const DrawCall &mc = *movers[k].call;
                    if (moverDropped[k] || (mc.callIndex >= workloadMap.rectMoves.size())) {
                        continue;
                    }

                    const hlslpp::float4 mv = workloadMap.rectMoves[mc.callIndex];
                    const int32_t ul = vertical ? mc.rect.uly : mc.rect.ulx;
                    const int32_t lr = vertical ? mc.rect.lry : mc.rect.lrx;
                    const int32_t ulMove = int32_t(lroundf((vertical ? float(mv.y) : float(mv.x)) * 4.0f));
                    const int32_t lrMove = int32_t(lroundf((vertical ? float(mv.w) : float(mv.z)) * 4.0f));
                    if (((ulMove != 0) && (ul == curEdge) && ((ul + ulMove) == prevEdge)) || ((lrMove != 0) && (lr == curEdge) && ((lr + lrMove) == prevEdge))) {
                        return true;
                    }
                }

                return false;
            };

            auto edgesFrame = [&](const DrawCall &a, const DrawCall &b) {
                const int32_t aEdges[4] = { a.rect.ulx, a.rect.uly, a.rect.lrx, a.rect.lry };
                const int32_t bEdges[4] = { b.rect.ulx, b.rect.uly, b.rect.lrx, b.rect.lry };
                bool moved = false;
                for (uint32_t e = 0; e < 4; e++) {
                    if (aEdges[e] == bEdges[e]) {
                        continue;
                    }

                    if (!edgeFollows(aEdges[e], bEdges[e], (e & 1) != 0)) {
                        return false;
                    }

                    moved = true;
                }

                return moved;
            };

            // A picture that changed size whose frame before had a rect of colour on an edge that moved, one that no
            // rect of this frame follows (above), lost its frame: it is drawn where the game put it, with its frame.
            // The star of Mario Party 2's wipe reaches the screen's top and bottom in its last game frame, where the
            // white above and below it is gone, and drawn between its sizes there it showed the board above and below
            // it, where the frame before was white.
            auto lostFrame = [&](size_t k) {
                const DrawCall &mc = *movers[k].call;
                if (moverDropped[k] || (mc.callIndex >= workloadMap.rectMoves.size())) {
                    return false;
                }

                const hlslpp::float4 mv = workloadMap.rectMoves[mc.callIndex];
                const int32_t moves[4] = { int32_t(lroundf(float(mv.x) * 4.0f)), int32_t(lroundf(float(mv.y) * 4.0f)),
                    int32_t(lroundf(float(mv.z) * 4.0f)), int32_t(lroundf(float(mv.w) * 4.0f)) };
                if ((moves[0] == moves[2]) && (moves[1] == moves[3])) {
                    return false;
                }

                const int32_t pm[4] = { mc.rect.ulx + moves[0], mc.rect.uly + moves[1], mc.rect.lrx + moves[2], mc.rect.lry + moves[3] };
                for (size_t j = 0; j < prevRects.size(); j++) {
                    if (prevUsed[j]) {
                        continue;
                    }

                    const FixedRect &pj = prevRects[j].call->rect;
                    const bool alongX = (pj.ulx < pm[2]) && (pm[0] < pj.lrx);
                    const bool alongY = (pj.uly < pm[3]) && (pm[1] < pj.lry);
                    if ((alongX && (((moves[1] != 0) && (pj.lry == pm[1])) || ((moves[3] != 0) && (pj.uly == pm[3])))) ||
                        (alongY && (((moves[0] != 0) && (pj.lrx == pm[0])) || ((moves[2] != 0) && (pj.ulx == pm[2])))))
                    {
                        return true;
                    }
                }

                return false;
            };

            thread_local std::vector<size_t> followers;
            for (bool again = !movers.empty(); again; ) {
                followers.clear();
                for (size_t r = 0; r < curRects.size(); r++) {
                    if (curFound[r] < prevRects.size()) {
                        continue;
                    }

                    const DrawCall &curCall = *curRects[r].call;
                    for (size_t j : prevLike(r)) {
                        const DrawCall &prevCall = *prevRects[j].call;
                        if (prevUsed[j] || sameSize(curCall, prevCall) || !sameTiles(curCall, prevCall) || !edgesFrame(curCall, prevCall)) {
                            continue;
                        }

                        // Drawn between there and here, as one at another scale is.
                        curFound[r] = j;
                        prevUsed[j] = true;
                        curScaled[r] = true;
                        followers.push_back(r);
                        break;
                    }
                }

                again = false;
                for (size_t k = 0; k < movers.size(); k++) {
                    if (lostFrame(k)) {
                        moverDropped[k] = true;
                        workloadMap.rectMoves[movers[k].call->callIndex] = hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f);
                        again = true;
                    }
                }

                for (size_t f = 0; (f < followers.size()) && again; f++) {
                    const size_t r = followers[f];
                    prevUsed[curFound[r]] = false;
                    curFound[r] = prevRects.size();
                    curScaled[r] = false;
                }
            }
        }

        // A stray in a run of look-alikes: where three or more paired rects drawn one after another drew the same
        // picture (the same textures, size and scale, the same texels at their corners), and more than half of them
        // moved alike, within 3/8 of their longer side of the run's middle move each way together, one that moved
        // farther from it is a rect gone and another come, not one rect moved, and is left unpaired, drawn where the
        // game put it. A particle system draws its particles in the order of their slots and puts a new one in the slot
        // of one gone, so the order (a rect's own) gives a particle come for its own one gone elsewhere, and where
        // particles came or went the nearest look-alike is often another: Excitebike 64 draws the smoke over a campfire
        // as a column of a dozen and more puffs, one born at the bottom as one goes at the top every few game frames,
        // and the frames between slid a puff or two 8 to 19 pixels up or down the column, or two past each other, as
        // the rest drifted a pixel or stayed, so the column stepped once a game frame (those puffs pair first, by the
        // move the column's look-alikes share, above). Text is drawn a glyph at a time,
        // and three of a glyph one after another are of one word, which moves whole. A rect that moved farther than
        // its longer side either way and alike (movesAlike) with the one nearest it on the screen of those that moved
        // alike, out from the middle's, is alike too: a view turning in perspective moves the sprites nearer the
        // screen's edge farther, and Mario Party 2's tree room left the apples nearer its right edge unpaired, 37 to 64
        // pixels a game frame where the middle's moved 26 to 30. A particle come in moved unlike the ones beside it, two
        // come in together are reached from neither, and a slower one (a puff of smoke) is judged by the middle alone.
        if (!untextured) {
            thread_local std::vector<size_t> runPaired;
            thread_local std::vector<int32_t> runMoveX;
            thread_local std::vector<int32_t> runMoveY;
            thread_local std::vector<bool> runAlike;
            auto moveOf = [&](size_t r, bool vertical) {
                const DrawCall &curCall = *curRects[r].call;
                const DrawCall &prevCall = *prevRects[curFound[r]].call;
                return vertical ? (curCall.gameRect.uly - prevCall.gameRect.uly) : (curCall.gameRect.ulx - prevCall.gameRect.ulx);
            };

            size_t start = 0;
            while (start < curRects.size()) {
                if ((curFound[start] == prevRects.size()) || !sameTextures(*curRects[start].call, *prevRects[curFound[start]].call) ||
                    !sameCorners(curRects[start], prevRects[curFound[start]], false))
                {
                    start++;
                    continue;
                }

                // The run, named by its first rect's pair; a rect of it left unpaired stays in it.
                const RectCall &named = prevRects[curFound[start]];
                runPaired.clear();
                runMoveX.clear();
                runMoveY.clear();
                size_t end = start;
                while ((end < curRects.size()) && sameTextures(*curRects[end].call, *named.call) && sameCorners(curRects[end], named, false)) {
                    if ((curFound[end] < prevRects.size()) && sameTextures(*curRects[end].call, *prevRects[curFound[end]].call)) {
                        runPaired.push_back(end);
                        runMoveX.push_back(moveOf(end, false));
                        runMoveY.push_back(moveOf(end, true));
                    }

                    end++;
                }

                const size_t n = runPaired.size();
                if (n >= 3) {
                    std::nth_element(runMoveX.begin(), runMoveX.begin() + n / 2, runMoveX.end());
                    std::nth_element(runMoveY.begin(), runMoveY.begin() + n / 2, runMoveY.end());
                    const int32_t middleX = runMoveX[n / 2];
                    const int32_t middleY = runMoveY[n / 2];
                    const DrawCall &first = *curRects[start].call;
                    const int32_t side = std::max(first.gameRect.lrx - first.gameRect.ulx, first.gameRect.lry - first.gameRect.uly);
                    const int32_t strayBy = std::max(side * 3 / 8, 8);
                    // Alike, moved within strayBy of the middle move, or alike (movesAlike) with the rect alike nearest
                    // it on the screen, out from the middle's a rect at a time, for one that moved farther than its side.
                    runAlike.assign(n, false);
                    size_t alike = 0;
                    for (size_t i = 0; i < n; i++) {
                        const size_t r = runPaired[i];
                        runAlike[i] = (abs(moveOf(r, false) - middleX) + abs(moveOf(r, true) - middleY)) <= strayBy;
                        alike += runAlike[i] ? 1 : 0;
                    }

                    const size_t middleAlike = alike;
                    bool grew = (alike > 0) && (alike < n);
                    while (grew) {
                        grew = false;
                        for (size_t i = 0; i < n; i++) {
                            if (runAlike[i] || ((abs(moveOf(runPaired[i], false)) < side) && (abs(moveOf(runPaired[i], true)) < side))) {
                                continue;
                            }

                            const DrawCall &a = *curRects[runPaired[i]].call;
                            int32_t nearest = INT32_MAX;
                            size_t closest = i;
                            for (size_t k = 0; k < n; k++) {
                                const DrawCall &c = *curRects[runPaired[k]].call;
                                const int32_t distance = abs(c.gameRect.ulx - a.gameRect.ulx) + abs(c.gameRect.uly - a.gameRect.uly);
                                if (runAlike[k] && (distance < nearest)) {
                                    nearest = distance;
                                    closest = k;
                                }
                            }

                            if ((closest != i) && movesAlike(a, moveOf(runPaired[i], false), moveOf(runPaired[i], true),
                                moveOf(runPaired[closest], false), moveOf(runPaired[closest], true)))
                            {
                                runAlike[i] = true;
                                alike++;
                                grew = true;
                            }
                        }
                    }

                    // A stray stays paired that moved within a quarter of the move of the paired rect of its size and
                    // scale nearest it on the screen (two pixels at least), of the run or not, but no stray of it. A run
                    // here can be three rects drawn one after another far apart on the screen: Mario Party 2's tree room,
                    // turning, draws three apples of its right tree so, moving 16, 27 and 40 pixels a game frame in
                    // perspective, and the one moving 16 right and 4 down is 3 and 1 off the 19 and 5 of the apple nearest
                    // it on the screen. A puff that slid 8 pixels or more along a column of puffs that drift a pixel is
                    // farther off the puff beside it, and stays unpaired.
                    auto nearestAlike = [&](size_t r) {
                        const DrawCall &a = *curRects[r].call;
                        int32_t nearest = INT32_MAX, nearX = 0, nearY = 0;
                        for (size_t c = 0; c < curRects.size(); c++) {
                            const DrawCall &b = *curRects[c].call;
                            if ((c == r) || (curFound[c] >= prevRects.size()) || !sameSize(a, b) || (a.rectDsdx != b.rectDsdx) || (a.rectDtdy != b.rectDtdy)) {
                                continue;
                            }

                            bool stray = false;
                            for (size_t k = 0; (k < n) && !stray; k++) {
                                stray = (runPaired[k] == c) && !runAlike[k];
                            }

                            const int32_t distance = abs(b.gameRect.ulx - a.gameRect.ulx) + abs(b.gameRect.uly - a.gameRect.uly);
                            if (!stray && (distance < nearest)) {
                                nearest = distance;
                                nearX = moveOf(c, false);
                                nearY = moveOf(c, true);
                            }
                        }

                        return (nearest < INT32_MAX) && ((abs(moveOf(r, false) - nearX) + abs(moveOf(r, true) - nearY)) <= std::max(8, (abs(nearX) + abs(nearY)) / 4));
                    };

                    if ((middleAlike * 2) > n) {
                        for (size_t i = 0; i < n; i++) {
                            const size_t r = runPaired[i];
                            if (!runAlike[i] && !curInRow[r] && !nearestAlike(r)) {
                                curFound[r] = prevRects.size();
                            }
                        }
                    }
                }

                start = end;
            }
        }

        // A textured rect that moved, with a look the frame before drew more than once (a glyph of a font page), is
        // left unpaired where its line has at least three times as many rects left unpaired as rects that moved with
        // it, by the same amount within a pixel: a line of text moves whole, and a glyph paired while most of its line
        // has no pair is the same letter of other text the frame before drew near it, not this one moved. Excitebike
        // 64's quit prompt replaces its pause menu in place, and five of the prompt's glyphs paired with the same
        // letters of the menu's words, less than a glyph away: Really Quit's u with Quit's, 9 pixels higher (1 of its
        // line's 11 rects moved so, 10 unpaired), and Just's st with Restart's, 5 lower (2 and 8). The frame between
        // drew those letters halfway from there, the rest of their lines where the game put them. A line here is the
        // rects of this frame at one scale and of alike size, neither's width or height more than twice the other's,
        // each overlapping the next by more than half the shorter's height and less than twice the taller's height
        // apart along the row. Of any size, other rects at the scale of Mario Golf's credits joined their rows into one
        // line of 160 rects, most unpaired, and 29 glyphs scrolling up together lost their pairs and stepped. A line
        // that slides pairs most of its rects with the same move, a rect that moves along a row of rects that stay has
        // no unpaired rect in its line, and a rect that moves with as many unpaired beside it (a strip of the screen's
        // edge moving a pixel, beside one cut to another size) has fewer than three times as many, so each pairs as
        // before; so does one whose look the frame before drew once, a picture of its own that no other text could have
        // drawn. Lines are only found in a frame with both a rect that moved and one left unpaired.
        bool anyMoved = false;
        bool anyUnpaired = false;
        for (size_t r = 0; (r < curRects.size()) && !untextured; r++) {
            if (curFound[r] == prevRects.size()) {
                anyUnpaired = true;
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            const DrawCall &prevCall = *prevRects[curFound[r]].call;
            anyMoved = anyMoved || (prevCall.gameRect.ulx != curCall.gameRect.ulx) || (prevCall.gameRect.uly != curCall.gameRect.uly);
        }

        if (anyMoved && anyUnpaired) {
            thread_local std::vector<size_t> lineRoot;
            lineRoot.resize(curRects.size());
            for (size_t r = 0; r < curRects.size(); r++) {
                lineRoot[r] = r;
            }

            auto rootOf = [](size_t r) {
                while (lineRoot[r] != r) {
                    lineRoot[r] = lineRoot[lineRoot[r]];
                    r = lineRoot[r];
                }

                return r;
            };

            auto inLine = [](const DrawCall &a, const DrawCall &b) {
                if ((a.rectDsdx != b.rectDsdx) || (a.rectDtdy != b.rectDtdy)) {
                    return false;
                }

                const int32_t aWidth = a.gameRect.lrx - a.gameRect.ulx;
                const int32_t bWidth = b.gameRect.lrx - b.gameRect.ulx;
                const int32_t aHeight = a.gameRect.lry - a.gameRect.uly;
                const int32_t bHeight = b.gameRect.lry - b.gameRect.uly;
                if ((aWidth > (bWidth * 2)) || (bWidth > (aWidth * 2)) || (aHeight > (bHeight * 2)) || (bHeight > (aHeight * 2))) {
                    return false;
                }

                const int32_t overlap = std::min(a.gameRect.lry, b.gameRect.lry) - std::max(a.gameRect.uly, b.gameRect.uly);
                const int32_t gap = std::max(a.gameRect.ulx, b.gameRect.ulx) - std::min(a.gameRect.lrx, b.gameRect.lrx);
                return ((overlap * 2) > std::min(aHeight, bHeight)) && (gap < (std::max(aHeight, bHeight) * 2));
            };

            for (size_t a = 0; a < curRects.size(); a++) {
                for (size_t b = a + 1; b < curRects.size(); b++) {
                    if (inLine(*curRects[a].call, *curRects[b].call)) {
                        lineRoot[rootOf(a)] = rootOf(b);
                    }
                }
            }

            auto moveOf = [&](size_t r, int32_t &dx, int32_t &dy) {
                const DrawCall &curCall = *curRects[r].call;
                const DrawCall &prevCall = *prevRects[curFound[r]].call;
                dx = prevCall.gameRect.ulx - curCall.gameRect.ulx;
                dy = prevCall.gameRect.uly - curCall.gameRect.uly;
            };

            thread_local std::vector<size_t> lineUnpaired;
            lineUnpaired.assign(curRects.size(), 0);
            for (size_t r = 0; r < curRects.size(); r++) {
                if (curFound[r] == prevRects.size()) {
                    lineUnpaired[rootOf(r)]++;
                }
            }

            thread_local std::vector<bool> curAlone;
            curAlone.assign(curRects.size(), false);
            for (size_t r = 0; r < curRects.size(); r++) {
                const size_t root = rootOf(r);
                if ((curFound[r] == prevRects.size()) || (lineUnpaired[root] == 0) || curInRow[r]) {
                    continue;
                }

                int32_t dx, dy;
                moveOf(r, dx, dy);
                if ((dx == 0) && (dy == 0)) {
                    continue;
                }

                size_t looks = 0;
                for (size_t k : prevLike(r)) {
                    looks += sameLook(*curRects[r].call, *prevRects[k].call) ? 1 : 0;
                }

                if (looks < 2) {
                    continue;
                }

                size_t withIt = 0;
                for (size_t c = 0; c < curRects.size(); c++) {
                    if ((curFound[c] == prevRects.size()) || (rootOf(c) != root)) {
                        continue;
                    }

                    int32_t cx, cy;
                    moveOf(c, cx, cy);
                    withIt += ((abs(cx - dx) <= 4) && (abs(cy - dy) <= 4)) ? 1 : 0;
                }

                curAlone[r] = ((withIt * 3) <= lineUnpaired[root]);
            }

            for (size_t r = 0; r < curRects.size(); r++) {
                if (curAlone[r]) {
                    prevUsed[curFound[r]] = false;
                    curFound[r] = prevRects.size();
                    curScaled[r] = false;
                }
            }
        }

        // A textured rect left unpaired whose texels changed, of the same size and scale as a rect of the frame before
        // that nothing paired with, its tiles set up the same way (sameTilesIn's anyTexels), less than half the scissor
        // away, where no other rect of either frame has tiles set up so, is the next picture of an animated sprite: it
        // is drawn between where it was and here, with this frame's texels, and nothing of it slides. Less than its
        // longer side away each way, or less than four times that where a paired rect it overlaps moved with it, by
        // the same amount within a pixel (carried): a sprite alone that goes farther than its own size as its picture
        // changes was put in another place. Mario Party 3's Ridiculous Relay hops the picture of the button to press
        // from one side of the player to the other, 66 pixels for its 35, and it was drawn halfway, over the player
        // (n64hub/mario-party-trinity-recomp#334). A sprite the game animates by loading another picture into its
        // texture has no texels in common with the one before, so it was drawn where the game put it while what moved
        // with it was drawn between: Mario Party 2's player icons on its hanging signs change pose every few game
        // frames as the signs swing in, and on each change an icon jumped ahead of its sign for a game frame, onto the
        // icon beside it. Of one set-up alone, as onlyOneFar is of one look: a glyph loaded on its own, a digit of a
        // counter that changed, is one of many set up alike.
        thread_local std::vector<bool> curNextPicture;
        curNextPicture.assign(curRects.size(), false);
        auto carried = [&](const DrawCall &cur, const DrawCall &prev) {
            for (size_t c = 0; c < curRects.size(); c++) {
                if (curFound[c] == prevRects.size()) {
                    continue;
                }

                const FixedRect &by = curRects[c].call->gameRect;
                const FixedRect &from = prevRects[curFound[c]].call->gameRect;
                if ((by.ulx < cur.gameRect.lrx) && (by.lrx > cur.gameRect.ulx) && (by.uly < cur.gameRect.lry) && (by.lry > cur.gameRect.uly) &&
                    (abs((from.ulx - by.ulx) - (prev.gameRect.ulx - cur.gameRect.ulx)) <= 4) &&
                    (abs((from.uly - by.uly) - (prev.gameRect.uly - cur.gameRect.uly)) <= 4))
                {
                    return true;
                }
            }

            return false;
        };

        for (size_t r = 0; (r < curRects.size()) && !untextured; r++) {
            if ((curFound[r] < prevRects.size()) || curInRow[r]) {
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            const int32_t side = std::max(curCall.gameRect.lrx - curCall.gameRect.ulx, curCall.gameRect.lry - curCall.gameRect.uly);
            auto setUpAlike = [&](const DrawCall &a, const DrawData &aData, const DrawCall &b, const DrawData &bData) {
                return sameSize(a, b) && (a.rectDsdx == b.rectDsdx) && (a.rectDtdy == b.rectDtdy) && sameTilesIn(a, aData, b, bData, false, true);
            };

            size_t next = prevRects.size();
            bool alone = true;
            for (size_t j : prevLike(r, false, true)) {
                if (setUpAlike(curCall, curData, *prevRects[j].call, prevData)) {
                    alone = (next == prevRects.size());
                    next = j;
                    if (!alone) {
                        break;
                    }
                }
            }

            if (!alone || (next == prevRects.size()) || prevUsed[next]) {
                continue;
            }

            const DrawCall &prevCall = *prevRects[next].call;
            const int32_t away = std::max(abs(prevCall.gameRect.ulx - curCall.gameRect.ulx), abs(prevCall.gameRect.uly - curCall.gameRect.uly));
            if (sameTiles(curCall, prevCall) || (away >= (side * 4)) || !withinHalfScissor(curCall, prevCall) ||
                ((away >= side) && !carried(curCall, prevCall)))
            {
                continue;
            }

            for (size_t c : curLikePrev(next, false, true)) {
                if ((c != r) && setUpAlike(*curRects[c].call, curData, prevCall, prevData)) {
                    alone = false;
                    break;
                }
            }

            if (!alone) {
                continue;
            }

            if (workloadMap.rectMoves.size() <= curCall.callIndex) {
                workloadMap.rectMoves.resize(curCall.callIndex + 1, hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f));
            }

            workloadMap.rectMoves[curCall.callIndex] = hlslpp::float4(float(prevCall.rect.ulx - curCall.rect.ulx), float(prevCall.rect.uly - curCall.rect.uly),
                float(prevCall.rect.lrx - curCall.rect.lrx), float(prevCall.rect.lry - curCall.rect.lry)) / 4.0f;
            prevUsed[next] = true;
            curNextPicture[r] = true;
        }

        // A textured rect still unpaired that is by its texcoords the same strip of a picture as a rect of the frame
        // before that nothing paired with, the one and only so either way, is that strip, its texture cut a texel or a
        // few wider or narrower: across the strip, the same rows (or columns) and texcoords, along it, the texcoord it
        // begins at within a texel, as many texels within one and a half, less than a quarter of its length away, at
        // the same scale; where one end of it is cut in either frame (its texcoord moved there and not at the other end,
        // the cut one's texels inside the other's), the texcoord and the place of its other end alone, as the game cuts
        // its texture there. It is drawn between where it was and here, each edge from its own, with this frame's
        // texels, as the next picture of a sprite is (above). Mario Party 3's Ridiculous Relay draws its scenery as
        // columns of a looping picture, each its own texture, and the column that begins the picture anew is loaded a
        // texel wider or narrower every game frame as its width rounds, and the column it cuts at the lower screen's
        // left, 20 pixels past the 4:3 picture and well inside the scissor, a few texels narrower as it crosses there:
        // of another look and size than the one before it, each paired with nothing, was drawn where the game put it,
        // and jumped ahead of its layer in the frames between, and the column beside it, whose place the one before it
        // still held unpaired, was taken for a new one and held (n64hub/mario-party-3-recomp#467). Strips of two pair keys
        // are not one (samePairKey): this pass doesn't compare looks, and it alone still moved a few of the strips of
        // Mario Party 2's Grab Bag, whose backdrop the game shakes and the port keys, away from the rest.
        auto stripSpan = [](const DrawData &data, uint32_t rawVertex, float *span) {
            const float *tc = &data.triTcFloats[rawVertex * 2];
            span[0] = span[2] = tc[0];
            span[1] = span[3] = tc[1];
            for (uint32_t v = 1; v < 6; v++) {
                span[0] = std::min(span[0], tc[v * 2 + 0]);
                span[1] = std::min(span[1], tc[v * 2 + 1]);
                span[2] = std::max(span[2], tc[v * 2 + 0]);
                span[3] = std::max(span[3], tc[v * 2 + 1]);
            }
        };

        auto sameStrip = [&](const RectCall &cr, const RectCall &pr) {
            const DrawCall &c = *cr.call;
            const DrawCall &p = *pr.call;
            if ((c.rectDsdx != p.rectDsdx) || (c.rectDtdy != p.rectDtdy) || (c.rectDsdx <= 0) || (c.rectDtdy <= 0)) {
                return false;
            }

            // Neither in one column nor in one row, as most pairs are.
            const FixedRect &cg = c.gameRect;
            const FixedRect &pg = p.gameRect;
            const bool sameRows = (cg.uly == pg.uly) && (cg.lry == pg.lry);
            const bool sameColumns = (cg.ulx == pg.ulx) && (cg.lrx == pg.lrx);
            if (!sameRows && !sameColumns) {
                return false;
            }

            for (size_t t = 0; (t < std::min(c.tileCount, p.tileCount)) && (c.tileIndex + t < curData.callTiles.size()) && (p.tileIndex + t < prevData.callTiles.size()); t++) {
                if (!samePairKey(curData.callTiles[c.tileIndex + t], prevData.callTiles[p.tileIndex + t])) {
                    return false;
                }
            }

            float cs[4], ps[4];
            stripSpan(curData, cr.rawVertex, cs);
            stripSpan(prevData, pr.rawVertex, ps);
            // Along it: the texcoord it begins at and its length, or, where one end's texcoord moved and the other's
            // did not, one end cut in one frame or both: the cut one's texels inside the other's, its other end's
            // texcoord and place.
            auto alongIs = [&](uint32_t a, int32_t cul, int32_t clr, int32_t pul, int32_t plr) {
                const int32_t length = clr - cul;
                const bool loSame = (fabsf(cs[a] - ps[a]) <= 1.0f);
                const bool hiSame = (fabsf(cs[a + 2] - ps[a + 2]) <= 1.0f);
                if (loSame && (fabsf((cs[a + 2] - cs[a]) - (ps[a + 2] - ps[a])) <= 1.5f)) {
                    return (abs(pul - cul) * 4) < length;
                }

                if (loSame == hiSame) {
                    return false;
                }

                const bool curShorter = (cs[a + 2] - cs[a]) < (ps[a + 2] - ps[a]);
                const float *cut = curShorter ? cs : ps;
                const float *whole = curShorter ? ps : cs;
                const bool inside = hiSame ? (cut[a] > whole[a]) : (cut[a + 2] < whole[a + 2]);
                return inside && ((abs(hiSame ? (plr - clr) : (pul - cul)) * 4) < length);
            };

            const FixedRect &cb = c.rect, &pb = p.rect;
            const bool column = sameRows && (fabsf(cs[1] - ps[1]) <= 0.25f) && (fabsf(cs[3] - ps[3]) <= 0.25f) &&
                alongIs(0, cb.ulx, cb.lrx, pb.ulx, pb.lrx);
            const bool row = sameColumns && (fabsf(cs[0] - ps[0]) <= 0.25f) && (fabsf(cs[2] - ps[2]) <= 0.25f) &&
                alongIs(1, cb.uly, cb.lry, pb.uly, pb.lry);
            return column || row;
        };

        for (size_t r = 0; (r < curRects.size()) && !untextured; r++) {
            if ((curFound[r] < prevRects.size()) || curInRow[r] || curNextPicture[r]) {
                continue;
            }

            size_t strip = prevRects.size();
            bool alone = true;
            for (size_t j = 0; (j < prevRects.size()) && alone; j++) {
                if (!prevUsed[j] && sameStrip(curRects[r], prevRects[j])) {
                    alone = (strip == prevRects.size());
                    strip = j;
                }
            }

            for (size_t c = 0; (c < curRects.size()) && alone && (strip < prevRects.size()); c++) {
                alone = (c == r) || (curFound[c] < prevRects.size()) || curNextPicture[c] || !sameStrip(curRects[c], prevRects[strip]);
            }

            if (!alone || (strip == prevRects.size())) {
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            const DrawCall &prevCall = *prevRects[strip].call;
            if (workloadMap.rectMoves.size() <= curCall.callIndex) {
                workloadMap.rectMoves.resize(curCall.callIndex + 1, hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f));
            }

            workloadMap.rectMoves[curCall.callIndex] = hlslpp::float4(float(prevCall.rect.ulx - curCall.rect.ulx), float(prevCall.rect.uly - curCall.rect.uly),
                float(prevCall.rect.lrx - curCall.rect.lrx), float(prevCall.rect.lry - curCall.rect.lry)) / 4.0f;
            prevUsed[strip] = true;
            curNextPicture[r] = true;
        }

        // A tile of a row of tiles that paired with no tile of its look (above) is drawn the row's step from where it
        // is, so it comes in, or changes, sliding with the row; its texels are this frame's.
        for (size_t r = 0; r < curRects.size(); r++) {
            if (!curInRow[r] || (curFound[r] < prevRects.size()) || (curRowMove[r] == 0)) {
                continue;
            }

            const DrawCall &curCall = *curRects[r].call;
            if (workloadMap.rectMoves.size() <= curCall.callIndex) {
                workloadMap.rectMoves.resize(curCall.callIndex + 1, hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f));
            }

            const float move = float(curRowMove[r]) / 4.0f;
            workloadMap.rectMoves[curCall.callIndex] = hlslpp::float4(move, 0.0f, move, 0.0f);
        }

        // By a rect's index, the texcoords its upper left moved by from the frame before when its texture slides by
        // them, for the strip that adjoins it with no pair of its own (below).
        struct RectSlide {
            float ds = 0.0f;
            float dt = 0.0f;
            bool slid = false;
        };

        thread_local std::vector<RectSlide> curSlides;
        curSlides.assign(curRects.size(), RectSlide());
        for (size_t r = 0; r < curRects.size(); r++) {
            const size_t found = curFound[r];
            if (found == prevRects.size()) {
                continue;
            }

            const RectCall &curRect = curRects[r];
            const DrawCall &curCall = *curRect.call;
            const DrawCall &prevCall = *prevRects[found].call;
            const float *curTc = &curData.triTcFloats[curRect.rawVertex * 2];
            const float *prevTc = &prevData.triTcFloats[prevRects[found].rawVertex * 2];
            const float ds = curTc[0] - prevTc[0];
            const float dt = curTc[1] - prevTc[1];
            hlslpp::float4 edgeMoves = hlslpp::float4(float(prevCall.rect.ulx - curCall.rect.ulx), float(prevCall.rect.uly - curCall.rect.uly),
                float(prevCall.rect.lrx - curCall.rect.lrx), float(prevCall.rect.lry - curCall.rect.lry)) / 4.0f;
            auto setRectMoves = [&]() {
                if (workloadMap.rectMoves.size() <= curCall.callIndex) {
                    workloadMap.rectMoves.resize(curCall.callIndex + 1, hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f));
                }

                workloadMap.rectMoves[curCall.callIndex] = edgeMoves;
            };

            // One drawn at another scale with the same texels at its corners is drawn between there and here, its
            // texture stretched across it as the game stretches it.
            if (curScaled[r]) {
                if (curJoined[r]) {
                    const FixedRect &joined = curPrevRect[r];
                    edgeMoves = hlslpp::float4(float(joined.ulx - curCall.rect.ulx), float(joined.uly - curCall.rect.uly),
                        float(joined.lrx - curCall.rect.lrx), float(joined.lry - curCall.rect.lry)) / 4.0f;
                }

                setRectMoves();
                continue;
            }

            // A rect that changed size keeps its texels a pixel, so its texcoords moved by its upper left's. Its
            // texcoords follow the rect drawn, so this is the drawn rect's size. One with no texture has none to keep.
            const bool sameDrawnSize = ((curCall.rect.lrx - curCall.rect.ulx) == (prevCall.rect.lrx - prevCall.rect.ulx)) &&
                ((curCall.rect.lry - curCall.rect.uly) == (prevCall.rect.lry - prevCall.rect.uly));
            bool together = true;
            for (uint32_t v = 1; (v < 6) && together && sameDrawnSize && !untextured; v++) {
                together = (fabsf((curTc[v * 2 + 0] - prevTc[v * 2 + 0]) - ds) < 1.0e-3f) && (fabsf((curTc[v * 2 + 1] - prevTc[v * 2 + 1]) - dt) < 1.0e-3f);
            }

            if (!together) {
                continue;
            }

            // The texels the rect spans in each direction: its size in pixels times its texels a pixel.
            const float spanS = (float(curCall.rect.lrx - curCall.rect.ulx) / 4.0f) * (fabsf(float(curCall.rectDsdx)) / 1024.0f);
            const float spanT = (float(curCall.rect.lry - curCall.rect.uly) / 4.0f) * (fabsf(float(curCall.rectDtdy)) / 1024.0f);
            const bool anchoredS = !cutAt(curRect, prevRects[found], false) && anchoredAt(curRect, prevRects[found], false);
            const bool anchoredT = !cutAt(curRect, prevRects[found], true) && anchoredAt(curRect, prevRects[found], true);
            const bool cutS = anchoredS || cutAt(curRect, prevRects[found], false);
            const bool cutT = anchoredT || cutAt(curRect, prevRects[found], true);
            const int heldS = cutS ? heldEdge(curCall, prevCall, false) : 0;
            const int heldT = cutT ? heldEdge(curCall, prevCall, true) : 0;
            float stepS[8];
            float stepT[8];
            bool scrolled = false;
            bool slides = true;
            for (uint32_t t = 0; (t < curCall.tileCount) && slides; t++) {
                const interop::RDPTile &tile = curData.rdpTiles[curCall.tileIndex + t];
                stepS[t] = insidePeriod(ds * tile.shifts, tile.masks, tile.cms);
                stepT[t] = insidePeriod(dt * tile.shiftt, tile.maskt, tile.cmt);
                slides = (cutS || (stepS[t] == 0.0f) || (fabsf(stepS[t]) < (spanS * tile.shifts / 4.0f))) &&
                    (cutT || (stepT[t] == 0.0f) || (fabsf(stepT[t]) < (spanT * tile.shiftt / 4.0f)));
                scrolled = scrolled || (stepS[t] != 0.0f) || (stepT[t] != 0.0f);
            }

            const bool moved = (prevCall.rect.ulx != curCall.rect.ulx) || (prevCall.rect.uly != curCall.rect.uly) ||
                (prevCall.rect.lrx != curCall.rect.lrx) || (prevCall.rect.lry != curCall.rect.lry);
            if (!moved && (!slides || !scrolled)) {
                continue;
            }

            // A rect whose texture jumped (its texcoords moved a quarter of what it spans or more, not a scroll inside
            // it), where the frame before drew other rects with its look, is another picture of a texture they share,
            // not this one moved, cut or resized: a glyph of a font the game packs into one texture page with the rest
            // and draws by its texcoords (Excitebike 64's, its race's times and score one 64x64 page). As the race's
            // timer counted, a digit paired with the frame before's digit in its place, a glyph of another size, or
            // with one a cell along the line, and the frames between drew it stretched between the two sizes, slid
            // across its neighbours, or cut as a panorama's strip is (cutAt), the page's texels sliding through it and
            // the glyphs beside it in the page showing as columns. A step taken on an axis the rect is cut at the
            // scissor's edge it holds stays a cut: a strip of a texture several rects share, sliding off the screen.
            // So does one whose top edge moved, or of its size that moved along its row less than half of it: a sprite
            // among others that animates by stepping its texcoords across a strip of its frames as it drifts (Mario
            // Golf's sparkles in its credits), where a line of glyphs keeps its row.
            bool jumped = false;
            for (uint32_t t = 0; (t < curCall.tileCount) && !jumped && !untextured; t++) {
                const interop::RDPTile &tile = curData.rdpTiles[curCall.tileIndex + t];
                const float jumpS = fabsf(insidePeriod(ds * tile.shifts, tile.masks, tile.cms));
                const float jumpT = fabsf(insidePeriod(dt * tile.shiftt, tile.maskt, tile.cmt));
                jumped = (!(cutS && heldAtScissor(curCall, prevCall, false)) && (jumpS > 0.0f) && (jumpS >= (spanS * tile.shifts / 4.0f))) ||
                    (!(cutT && heldAtScissor(curCall, prevCall, true)) && (jumpT > 0.0f) && (jumpT >= (spanT * tile.shiftt / 4.0f)));
            }

            const bool movedHalf = (abs(prevCall.gameRect.ulx - curCall.gameRect.ulx) * 2 >= (curCall.gameRect.lrx - curCall.gameRect.ulx));
            const bool another = jumped && (prevCall.gameRect.uly == curCall.gameRect.uly) && (!sameSize(curCall, prevCall) || movedHalf);
            bool shared = false;
            if (another) {
                for (size_t k : prevLike(r)) {
                    if ((k != found) && sameLook(curCall, *prevRects[k].call)) {
                        shared = true;
                        break;
                    }
                }
            }

            if (shared) {
                continue;
            }

            // A textured rect that moved along its row onto most of the place of a rect of that row the frame before
            // drew at its scale that nothing of this frame paired with, while another rect of this frame at that scale
            // took most of the place it left, in its row too, is another picture in each place: a line of glyphs whose
            // values changed, not a glyph moved along it. Excitebike 64 draws its race timer's glyphs page by page, so
            // as it went from 59.01 to 58.98 the tenths' 9 paired with the seconds' 9 as its own, a glyph and the point
            // to its left, and the frames between slid it across them. A line that slides pairs the glyphs in the
            // places its glyphs move onto, all used.
            auto sameScale = [](const DrawCall &a, const DrawCall &b) {
                return (a.rectDsdx == b.rectDsdx) && (a.rectDtdy == b.rectDtdy);
            };

            auto mostOf = [](const DrawCall &a, const DrawCall &b) {
                const int64_t w = std::min(a.gameRect.lrx, b.gameRect.lrx) - std::max(a.gameRect.ulx, b.gameRect.ulx);
                const int64_t h = std::min(a.gameRect.lry, b.gameRect.lry) - std::max(a.gameRect.uly, b.gameRect.uly);
                const int64_t area = int64_t(a.gameRect.lrx - a.gameRect.ulx) * int64_t(a.gameRect.lry - a.gameRect.uly);
                return (w > 0) && (h > 0) && ((w * h * 2) > area);
            };

            bool replaced = false;
            if (moved && !untextured && !curInRow[r] && (prevCall.gameRect.uly == curCall.gameRect.uly)) {
                bool placeTaken = false;
                for (size_t k = 0; (k < prevRects.size()) && !placeTaken; k++) {
                    const DrawCall &placeCall = *prevRects[k].call;
                    placeTaken = (k != found) && !prevUsed[k] && (placeCall.gameRect.uly == curCall.gameRect.uly) && sameScale(curCall, placeCall) &&
                        mostOf(curCall, placeCall);
                }

                for (size_t c = 0; (c < curRects.size()) && placeTaken && !replaced; c++) {
                    const DrawCall &leftCall = *curRects[c].call;
                    replaced = (c != r) && (leftCall.gameRect.uly == prevCall.gameRect.uly) && sameScale(leftCall, prevCall) && mostOf(prevCall, leftCall);
                }
            }

            if (replaced) {
                continue;
            }

            // Whether its texture slides or jumps: a sprite the game moves and animates by stepping its texcoords
            // across a strip of its frames jumps a frame at a time, and moves on every game frame.
            if (moved) {
                if (workloadMap.rectMoves.size() <= curCall.callIndex) {
                    workloadMap.rectMoves.resize(curCall.callIndex + 1, hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f));
                }

                // An edge the game holds where it cuts the rect stays there in the frames between: one that came onto
                // the scissor's left the strip beyond it no rect in this frame, and drawn between where it was and the
                // scissor it showed a row of what lies behind (the clear color's sky, over Mario Golf's hills).
                workloadMap.rectMoves[curCall.callIndex] = hlslpp::float4(
                    (heldS == 1) ? 0.0f : float(prevCall.rect.ulx - curCall.rect.ulx), (heldT == 1) ? 0.0f : float(prevCall.rect.uly - curCall.rect.uly),
                    (heldS == 2) ? 0.0f : float(prevCall.rect.lrx - curCall.rect.lrx), (heldT == 2) ? 0.0f : float(prevCall.rect.lry - curCall.rect.lry)) / 4.0f;
            }

            // A rect cut at an edge it holds that changed size is drawn wider or narrower in the frames between, its
            // texcoords at its corners as this frame has them, which stretches its texture across it: Mario Golf
            // opens Course Select by moving Play Modes' halves out 12 pixels a side each game frame, each cut by the
            // screen's edge, and a half was drawn stretched toward that edge and past where the next game frame puts
            // it. So its texels are kept a pixel and move with the edge that moved, as the game moves them: each tile
            // takes the texels a texcoord its drawn size in the frame before asks for, and its corners are placed so
            // the texel at the moving edge is the one this frame has there, both interpolated like its corners. In
            // pixels, the drawn size W moved by dW, the upper left edge by dU and the moving edge by dM; a texcoord t
            // at the upper left and a scale of a texcoords a pixel give the frame before shifts * (W + dW) / W and its
            // corners 4 * shifts * (t * dW / W + (dM - dU) * a) further on. It takes the place of the step slide on
            // that axis, which it contains. An edge held where it came onto the scissor stays there (above), so the
            // rect's size changes between by its other edge's move, and its texels move with that edge. One cut with its
            // texels where they were (anchoredAt) keeps them there, dM 0.
            auto cutResize = [&](bool vertical, float &scale, float &corner) {
                const bool cut = vertical ? cutT : cutS;
                const bool anchored = vertical ? anchoredT : anchoredS;
                const int held = vertical ? heldT : heldS;
                const int32_t curUl = vertical ? curCall.rect.uly : curCall.rect.ulx;
                const int32_t curLr = vertical ? curCall.rect.lry : curCall.rect.lrx;
                const int32_t prevUl = vertical ? prevCall.rect.uly : prevCall.rect.ulx;
                const int32_t prevLr = vertical ? prevCall.rect.lry : prevCall.rect.lrx;
                const int32_t ulMove = (held == 1) ? 0 : (prevUl - curUl);
                const int32_t lrMove = (held == 2) ? 0 : (prevLr - curLr);
                if (!cut || (curLr <= curUl) || (ulMove == lrMove)) {
                    return false;
                }

                const float width = float(curLr - curUl) / 4.0f;
                const float dU = float(ulMove) / 4.0f;
                const float dW = float(lrMove - ulMove) / 4.0f;
                const float dM = anchored ? 0.0f : ((held == 1) ? (float(lrMove) / 4.0f) : dU);
                const float perPixel = float(vertical ? curCall.rectDtdy : curCall.rectDsdx) / 1024.0f;
                const float texcoord = curTc[vertical ? 1 : 0];
                scale = (width + dW) / width;
                corner = texcoord * dW / width + (dM - dU) * perPixel;
                return true;
            };

            float scaleS = 1.0f, cornerS = 0.0f, scaleT = 1.0f, cornerT = 0.0f;
            const bool resizedS = moved && cutResize(false, scaleS, cornerS);
            const bool resizedT = moved && cutResize(true, scaleT, cornerT);
            const bool stepped = slides && scrolled;
            if (!stepped && !resizedS && !resizedT) {
                continue;
            }

            for (uint32_t t = 0; t < curCall.tileCount; t++) {
                const uint32_t tileIndex = curCall.tileIndex + t;
                const interop::RDPTile &tile = curData.rdpTiles[tileIndex];
                const float moveS = resizedS ? (tile.shifts * cornerS) : (stepped ? stepS[t] : 0.0f);
                const float moveT = resizedT ? (tile.shiftt * cornerT) : (stepped ? stepT[t] : 0.0f);
                askSlide(tileIndex, moveS, moveT, scaleS, scaleT, true);
            }

            if (stepped) {
                curSlides[r] = { resizedS ? 0.0f : ds, resizedT ? 0.0f : dt, true };
            }

            tileInterpolationUsed = true;
        }

        // A textured rect left unpaired that meets a rect of its scale along the whole of an edge, the rects it meets so
        // that have a move (paired, or given one here) having moved each edge they share with it by the same amount,
        // is a part of the same picture that the game redrew in its place, a hash of its own, and
        // moves with the rest: left where the game put it, the frames between drew the rects it meets part of a step
        // from it, and what lies behind showed in the gap. Mario Party's Crazy Cutters shakes its four quadrants a
        // pixel or two each game frame as it reveals the cut, each quadrant ten strips 12 rows high, and the strips the
        // crack had just been drawn into paired with nothing, so at 120 Hz a dark line half a row high showed at their
        // joins. Its edges across the one it shares move as that rect's do, so it widens or narrows with a rect the
        // game scales: Mario Party 3's message boxes open as strips that grow each game frame, a strip a row high
        // joining the bottom on the frame the box grows tall enough for it, and left where the game put it, that strip
        // drew a line under the box the frame between drew halfway. A rect it meets that paired and stayed counts as
        // one that moved by nothing; two that moved an edge of it by amounts that differ, or none that moved, leave it
        // where the game put it. A rect
        // given a move passes it on to an unpaired one it meets. Its edge on the scissor's stays there. Only a rect
        // whose texels go on from its own across the edge they share is met so, one of the same picture: the bottom
        // strips of Crazy Cutters' two lower quadrants, at the same rows when the quadrants shook alike, met side by
        // side, and the left one, given its move first with its bottom edge held on the scissor's, outvoted the strip
        // above the right one, which was left where the game put it while that strip slid: the line again, under the
        // crack, in about one reveal in eight.
        if (anyMoved && anyUnpaired) {
            auto moveOfCall = [&](const DrawCall &call) {
                return (call.callIndex < workloadMap.rectMoves.size()) ? workloadMap.rectMoves[call.callIndex] : hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f);
            };

            thread_local std::vector<bool> curFollows;
            curFollows.assign(curRects.size(), false);

            // By a rect that follows, the edges (bits ulx, uly, lrx, lry) that no rect sharing them moved: they moved as
            // the edge across from them did, a guess that gives way to an edge moved by a rect that shares it.
            thread_local std::vector<uint8_t> curGuessed;
            curGuessed.assign(curRects.size(), 0);
            auto hasMove = [&](size_t q) {
                return (curFound[q] < prevRects.size()) || curFollows[q] || curNextPicture[q] || (curInRow[q] && (curRowMove[q] != 0));
            };

            // The texcoords a rect's corners span: the least s and t, then the most.
            struct TcSpan {
                float s0, t0, s1, t1;
            };

            auto tcSpan = [&](const RectCall &rc) {
                const float *tc = &curData.triTcFloats[rc.rawVertex * 2];
                TcSpan span = { tc[0], tc[1], tc[0], tc[1] };
                for (uint32_t v = 1; v < 6; v++) {
                    span.s0 = std::min(span.s0, tc[v * 2 + 0]);
                    span.t0 = std::min(span.t0, tc[v * 2 + 1]);
                    span.s1 = std::max(span.s1, tc[v * 2 + 0]);
                    span.t1 = std::max(span.t1, tc[v * 2 + 1]);
                }

                return span;
            };

            auto closeTo = [](float a, float b) {
                return fabsf(a - b) <= 0.25f;
            };

            // The texcoord a rect's texels reach at a point along it, in quarter pixels, from the span they cover across
            // its width or height; a rect with none of either reaches its first.
            auto tcAt = [](float tc0, float tc1, int32_t ul, int32_t lr, int32_t at) {
                return (lr > ul) ? (tc0 + (tc1 - tc0) * float(at - ul) / float(lr - ul)) : tc0;
            };

            // Overlapping r by no more than two of its texels, so the filter has the texel past the join.
            auto overlapsByTexels = [](float tc0, float tc1, int32_t ul, int32_t lr, int32_t overlap) {
                return (overlap > 0) && (lr > ul) && (((tc1 - tc0) * float(overlap) / float(lr - ul)) <= 2.25f);
            };

            // How q meets r, its texels going on from r's: 0 not at all, 1 below it, 2 above it, 3 to its right, 4 to
            // its left. Strips the game draws a picture in often overlap by a texel so the filter has the texel past
            // each join, and q meets r so too when it overlaps r by up to two texels and the texcoord it has at r's
            // edge is r's own there: Mario Party 3's Ridiculous Relay draws its scenery as columns 45 or 46 pixels
            // wide at a zoom of 1.125, each over the one before it by 1.25 pixels, and the column the scissor cuts at
            // the screen's right edge, its texture a texel wider or narrower every game frame as its width rounds, paired
            // with nothing and was drawn where the next game frame had it (n64hub/mario-party-3-recomp#467).
            auto meets = [&](const RectCall &rr, const RectCall &qr) {
                const DrawCall &r = *rr.call;
                const DrawCall &q = *qr.call;
                if ((r.rectDsdx != q.rectDsdx) || (r.rectDtdy != q.rectDtdy)) {
                    return 0;
                }

                const FixedRect &rg = r.gameRect;
                const FixedRect &qg = q.gameRect;
                if (((rg.ulx != qg.ulx) || (rg.lrx != qg.lrx)) && ((rg.uly != qg.uly) || (rg.lry != qg.lry))) {
                    return 0;
                }

                const TcSpan rt = tcSpan(rr);
                const TcSpan qt = tcSpan(qr);
                if ((rg.ulx == qg.ulx) && (rg.lrx == qg.lrx) && closeTo(rt.s0, qt.s0) && closeTo(rt.s1, qt.s1)) {
                    if ((abs(qg.uly - rg.lry) <= 4) && closeTo(qt.t0, rt.t1)) {
                        return 1;
                    }

                    if ((abs(qg.lry - rg.uly) <= 4) && closeTo(qt.t1, rt.t0)) {
                        return 2;
                    }

                    if (q.rectDtdy > 0) {
                        if ((qg.uly < rg.lry) && (qg.lry > rg.lry) && overlapsByTexels(qt.t0, qt.t1, qg.uly, qg.lry, rg.lry - qg.uly) &&
                            closeTo(tcAt(qt.t0, qt.t1, qg.uly, qg.lry, rg.lry), rt.t1))
                        {
                            return 1;
                        }

                        if ((qg.lry > rg.uly) && (qg.uly < rg.uly) && overlapsByTexels(qt.t0, qt.t1, qg.uly, qg.lry, qg.lry - rg.uly) &&
                            closeTo(tcAt(qt.t0, qt.t1, qg.uly, qg.lry, rg.uly), rt.t0))
                        {
                            return 2;
                        }
                    }
                }

                if ((rg.uly == qg.uly) && (rg.lry == qg.lry) && closeTo(rt.t0, qt.t0) && closeTo(rt.t1, qt.t1)) {
                    if ((abs(qg.ulx - rg.lrx) <= 4) && closeTo(qt.s0, rt.s1)) {
                        return 3;
                    }

                    if ((abs(qg.lrx - rg.ulx) <= 4) && closeTo(qt.s1, rt.s0)) {
                        return 4;
                    }

                    if (q.rectDsdx > 0) {
                        if ((qg.ulx < rg.lrx) && (qg.lrx > rg.lrx) && overlapsByTexels(qt.s0, qt.s1, qg.ulx, qg.lrx, rg.lrx - qg.ulx) &&
                            closeTo(tcAt(qt.s0, qt.s1, qg.ulx, qg.lrx, rg.lrx), rt.s1))
                        {
                            return 3;
                        }

                        if ((qg.lrx > rg.ulx) && (qg.ulx < rg.ulx) && overlapsByTexels(qt.s0, qt.s1, qg.ulx, qg.lrx, qg.lrx - rg.ulx) &&
                            closeTo(tcAt(qt.s0, qt.s1, qg.ulx, qg.lrx, rg.ulx), rt.s0))
                        {
                            return 4;
                        }
                    }
                }

                return 0;
            };

            bool followed = true;
            while (followed) {
                followed = false;
                for (size_t r = 0; r < curRects.size(); r++) {
                    const DrawCall &curCall = *curRects[r].call;
                    if (hasMove(r) || (curCall.rect.lrx <= curCall.rect.ulx) || (curCall.rect.lry <= curCall.rect.uly)) {
                        continue;
                    }

                    // Each edge (ulx, uly, lrx, lry) takes its move from the rects that share it, and the rects it
                    // meets on two sides need not have moved alike: the edge a rect meets it along moves as that rect's
                    // does there, and its edges across that one are the rect's own (meets() wants the same columns or
                    // rows) and move as that rect's do. A far edge no rect shares moves with the shared edge across
                    // from it, so a rect met on one side moves whole, and that edge, a guess, counts as one where it
                    // meets the next rect only if no rect moved it for certain. Mario Party 3's Ridiculous Relay rounds
                    // each of its scenery columns' edges to a quarter pixel on its own, so the column before a newly
                    // cut one moved its right edge 1.25 pixels and the column after it its left edge 1, and the one
                    // between, held to a move all agreed on, followed neither and jumped ahead in the frames between.
                    bool agree = true;
                    size_t votes = 0;
                    bool had[2][4] = {};
                    bool alike[2][4] = { { true, true, true, true }, { true, true, true, true } };
                    float edgeMove[2][4] = {};
                    auto cast = [&](uint32_t across, uint32_t e, float move, size_t q, uint32_t qe) {
                        across = ((curGuessed[q] >> qe) & 1) ? 1 : across;
                        alike[across][e] = alike[across][e] && (!had[across][e] || (edgeMove[across][e] == move));
                        had[across][e] = true;
                        edgeMove[across][e] = move;
                    };

                    for (size_t q = 0; q < curRects.size(); q++) {
                        const int side = ((q == r) || !hasMove(q)) ? 0 : meets(curRects[r], curRects[q]);
                        if (side == 0) {
                            continue;
                        }

                        const hlslpp::float4 m = moveOfCall(*curRects[q].call);
                        if (side <= 2) {
                            const uint32_t shared = (side == 1) ? 3 : 1;
                            const float y = (side == 1) ? float(m.y) : float(m.w);
                            cast(0, 0, float(m.x), q, 0);
                            cast(0, 2, float(m.z), q, 2);
                            cast(0, shared, y, q, 4 - shared);
                            cast(1, 4 - shared, y, q, 4 - shared);
                        }
                        else {
                            const uint32_t shared = (side == 3) ? 2 : 0;
                            const float x = (side == 3) ? float(m.x) : float(m.z);
                            cast(0, 1, float(m.y), q, 1);
                            cast(0, 3, float(m.w), q, 3);
                            cast(0, shared, x, q, 2 - shared);
                            cast(1, 2 - shared, x, q, 2 - shared);
                        }

                        votes++;
                    }

                    float vote[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                    uint8_t guessed = 0;
                    for (uint32_t e = 0; e < 4; e++) {
                        const uint32_t from = had[0][e] ? 0 : 1;
                        guessed |= uint8_t(from << e);
                        agree = agree && alike[from][e];
                        vote[e] = edgeMove[from][e];
                    }

                    if (!agree || (votes == 0) || ((vote[0] == 0.0f) && (vote[1] == 0.0f) && (vote[2] == 0.0f) && (vote[3] == 0.0f))) {
                        continue;
                    }

                    const FixedRect &rect = curCall.rect;
                    const FixedRect &scissor = curCall.scissorRect;
                    if (workloadMap.rectMoves.size() <= curCall.callIndex) {
                        workloadMap.rectMoves.resize(curCall.callIndex + 1, hlslpp::float4(0.0f, 0.0f, 0.0f, 0.0f));
                    }

                    workloadMap.rectMoves[curCall.callIndex] = hlslpp::float4(
                        (rect.ulx <= (scissor.ulx + 4)) ? 0.0f : vote[0], (rect.uly <= (scissor.uly + 4)) ? 0.0f : vote[1],
                        (rect.lrx >= (scissor.lrx - 4)) ? 0.0f : vote[2], (rect.lry >= (scissor.lry - 4)) ? 0.0f : vote[3]);
                    curFollows[r] = true;
                    curGuessed[r] = guessed;
                    followed = true;
                }
            }
        }

        // A strip of a panorama that the frame before drew nothing of, lying wholly past the screen's edge, has no rect
        // there to pair with: the game cut it to an empty rect, which the RDP drops. It is the one that has just come
        // in, cut at the edge as the panorama moves on to it, and left unslid it showed this frame's texels while the
        // strip it adjoins slid toward them from the frame before's, so in the frames between it stood aside of the
        // strips below by part of a step. One still unpaired that adjoins a rect whose texture slid, within a pixel,
        // across the same columns (or rows) with the same texcoord there, at the same scale and with the same tile
        // layout, is a strip of the same panorama, and its texture slides with that one's along the edge they share:
        // Mario Golf's hills, a column of strips a few rows high, each its own texture, that the game scrolls sideways
        // by their texcoords as the camera turns, a new strip coming in at the top as the camera pitches down.
        auto adjoins = [&](const RectCall &ra, const RectCall &rb, bool vertical) {
            const DrawCall &a = *ra.call;
            const DrawCall &b = *rb.call;
            const uint32_t along = vertical ? 0 : 1;
            const bool sameSpan = vertical ? ((a.gameRect.ulx == b.gameRect.ulx) && (a.gameRect.lrx == b.gameRect.lrx)) :
                ((a.gameRect.uly == b.gameRect.uly) && (a.gameRect.lry == b.gameRect.lry));
            const int32_t aUl = vertical ? a.gameRect.uly : a.gameRect.ulx;
            const int32_t aLr = vertical ? a.gameRect.lry : a.gameRect.lrx;
            const int32_t bUl = vertical ? b.gameRect.uly : b.gameRect.ulx;
            const int32_t bLr = vertical ? b.gameRect.lry : b.gameRect.lrx;
            if (!sameSpan || ((abs(bUl - aLr) > 4) && (abs(aUl - bLr) > 4)) || (a.rectDsdx != b.rectDsdx) || (a.rectDtdy != b.rectDtdy) ||
                (curData.triTcFloats[ra.rawVertex * 2 + along] != curData.triTcFloats[rb.rawVertex * 2 + along]) || (a.tileCount != b.tileCount))
            {
                return false;
            }

            for (uint32_t t = 0; t < a.tileCount; t++) {
                const interop::RDPTile &ta = curData.rdpTiles[a.tileIndex + t];
                const interop::RDPTile &tb = curData.rdpTiles[b.tileIndex + t];
                if ((ta.fmt != tb.fmt) || (ta.siz != tb.siz) || (ta.masks != tb.masks) || (ta.maskt != tb.maskt) || (ta.cms != tb.cms) ||
                    (ta.cmt != tb.cmt) || (ta.shifts != tb.shifts) || (ta.shiftt != tb.shiftt))
                {
                    return false;
                }
            }

            return true;
        };

        // A strip that slides so passes it on to the next unpaired one: at a faster pitch the strip under the new one
        // went from cut to whole, and paired with nothing either.
        bool passedOn = !untextured;
        while (passedOn) {
            passedOn = false;
            for (size_t r = 0; r < curRects.size(); r++) {
                if ((curFound[r] < prevRects.size()) || curSlides[r].slid || curNextPicture[r]) {
                    continue;
                }

                const DrawCall &curCall = *curRects[r].call;
                for (size_t q = 0; q < curRects.size(); q++) {
                    const RectSlide slide = curSlides[q];
                    const bool vertical = slide.slid && (slide.ds != 0.0f) && adjoins(curRects[r], curRects[q], true);
                    if (!vertical && !(slide.slid && (slide.dt != 0.0f) && adjoins(curRects[r], curRects[q], false))) {
                        continue;
                    }

                    for (uint32_t t = 0; t < curCall.tileCount; t++) {
                        const uint32_t tileIndex = curCall.tileIndex + t;
                        const interop::RDPTile &tile = curData.rdpTiles[tileIndex];
                        const float moveS = vertical ? insidePeriod(slide.ds * tile.shifts, tile.masks, tile.cms) : 0.0f;
                        const float moveT = vertical ? 0.0f : insidePeriod(slide.dt * tile.shiftt, tile.maskt, tile.cmt);
                        askSlide(tileIndex, moveS, moveT, 1.0f, 1.0f, false);
                    }

                    curSlides[r] = { vertical ? slide.ds : 0.0f, vertical ? 0.0f : slide.dt, true };
                    passedOn = true;
                    tileInterpolationUsed = true;
                    break;
                }
            }
        }

        for (size_t r = 0; r < curRects.size(); r++) {
            const DrawCall &curCall = *curRects[r].call;
            if (curFound[r] >= prevRects.size()) {
                continue;
            }

            for (uint32_t t = 0; t < curCall.tileCount; t++) {
                if ((curCall.tileIndex + t) < tileUsers.size()) {
                    tileUsers[curCall.tileIndex + t]++;
                }
            }
        }

        // A tile's corners are in quarter texels, and the shader subtracts them from the texcoords it scaled.
        for (uint32_t tileIndex : tilesAsked) {
            if (tileDiffers[tileIndex] || (tileAsks[tileIndex] < tileUsers[tileIndex])) {
                continue;
            }

            const TileSlide &slide = tileSlides[tileIndex];
            const interop::RDPTile &tile = curData.rdpTiles[tileIndex];
            GameFrameMap::TileMap &tileMap = workloadMap.tiles[tileIndex];
            tileMap.curUls = tile.uls;
            tileMap.curUlt = tile.ult;
            tileMap.curLrs = tile.lrs;
            tileMap.curLrt = tile.lrt;
            tileMap.prevUls = tile.uls + slide.moveS * 4.0f;
            tileMap.prevUlt = tile.ult + slide.moveT * 4.0f;
            tileMap.prevLrs = tile.lrs + slide.moveS * 4.0f;
            tileMap.prevLrt = tile.lrt + slide.moveT * 4.0f;
            tileMap.prevShiftsScale = slide.scaleS;
            tileMap.prevShifttScale = slide.scaleT;
            tileMap.mapped = true;
        }
    }
#endif

#if RT64_INTERPOLATE_SCISSORS
    // A view the game slides or opens by its scissor alone (its camera's viewport staying put) has the edge between it and
    // its neighbour step once a game frame, while the world in it moves on every frame: only matrices, tiles and rects had
    // a place between two game frames. Mario Party 1's Bowl Over opens with one view that splits in two as the line between
    // them comes down from the top of the screen, 2 pixels of 240 a tick: at 120 Hz it held for four frames and jumped a
    // hundredth of the screen's height.
    // The scissors a scene draws under are listed in the order it first draws under each, for this frame and the one
    // before. Those in both hold still, and where as many are left of each, they pair in order. One with an edge that moved
    // more than ScissorSlide is left where the game put it: a screen that splits or joins at once, or a cut to another
    // layout, which has nothing between.
    // A view can move whole, its viewport with its scissor: Mario Party 2's Shell Shocked ends with the winner's quarter
    // growing over the other three to the whole screen in a second. Its viewport is then drawn between its two places as
    // the scissor is (viewportMoves), by the same limit, so the picture in the view keeps its place inside the edges.
    // An edge may be placed by its origin (gEXSetScissor), as a game patched for a wide window places a view's inner edge,
    // the origin as far across the window as the edge is: it then moves by its origin, and its move takes that along.
    // Such a patch may also place one edge in two ways, by the shape its view has: from the window's centre in a pass the
    // renderer fits to 4:3 and from its side in one it does not, as Shell Shocked's view beside the winner's changes over
    // early in its slide. Its numbers then leap while it is drawn a step further on, so whether the left and right edges
    // of a scissor placed by its origins, in a viewport placed by one, slid is judged where they are drawn (slideScissor()
    // in rt64_framebuffer_renderer.cpp), not by ScissorSlide and OriginSlide here.
    static void matchSceneScissors(WorkloadQueue &workloadQueue, const GameScene &curScene, const GameScene &prevScene, GameFrameMap &frameMap) {
        const int32_t ScissorSlide = 16 * 4;
        const int32_t OriginSlide = G_EX_ORIGIN_RIGHT / 20; // As far across a screen 320 wide.
        struct SceneScissor {
            const DrawCall *call;
            const DrawData *drawData;
            const FixedRect *pairScissor;
            uint32_t transformsIndex;
            uint32_t workloadIndex;
        };

        auto sameScissor = [](const DrawCall &a, const DrawCall &b) {
            return (a.scissorRect.ulx == b.scissorRect.ulx) && (a.scissorRect.uly == b.scissorRect.uly) && (a.scissorRect.lrx == b.scissorRect.lrx) &&
                (a.scissorRect.lry == b.scissorRect.lry) && (a.scissorLeftOrigin == b.scissorLeftOrigin) && (a.scissorRightOrigin == b.scissorRightOrigin);
        };

        auto collect = [&](const GameScene &scene, std::vector<SceneScissor> &scissors) {
            scissors.clear();
            for (const GameIndices::Projection &indices : scene.projections) {
                const Workload &workload = workloadQueue.workloads[indices.workloadIndex];
                const FramebufferPair &fbPair = workload.fbPairs[indices.fbPairIndex];
                const Projection &proj = fbPair.projections[indices.projectionIndex];
                for (uint32_t c = 0; c < proj.gameCallCount; c++) {
                    const DrawCall &call = proj.gameCalls[c].callDesc;
                    if (call.scissorRect.isEmpty()) {
                        continue;
                    }

                    const bool listed = std::any_of(scissors.begin(), scissors.end(), [&](const SceneScissor &scissor) {
                        return (scissor.workloadIndex == indices.workloadIndex) && sameScissor(*scissor.call, call);
                    });

                    if (!listed) {
                        scissors.emplace_back(SceneScissor{ &call, &workload.drawData, &fbPair.scissorRect, proj.transformsIndex, indices.workloadIndex });
                    }
                }
            }
        };

        thread_local std::vector<SceneScissor> curScissors;
        thread_local std::vector<SceneScissor> prevScissors;
        thread_local std::vector<SceneScissor> curLeft;
        thread_local std::vector<SceneScissor> prevLeft;
        collect(curScene, curScissors);
        collect(prevScene, prevScissors);

        auto addMove = [&](const SceneScissor &scissor, const GameFrameMap::WorkloadMap::ScissorShift &move) {
            GameFrameMap::WorkloadMap &workloadMap = frameMap.workloads[scissor.workloadIndex];
            GameFrameMap::WorkloadMap::ScissorMove scissorMove;
            scissorMove.rect = scissor.call->scissorRect;
            scissorMove.leftOrigin = scissor.call->scissorLeftOrigin;
            scissorMove.rightOrigin = scissor.call->scissorRightOrigin;
            scissorMove.move = move;
            workloadMap.scenesScissors.emplace_back(scissorMove);
        };

        curLeft.clear();
        prevLeft.clear();
        for (const SceneScissor &cur : curScissors) {
            if (std::any_of(prevScissors.begin(), prevScissors.end(), [&](const SceneScissor &prev) { return sameScissor(*prev.call, *cur.call); })) {
                addMove(cur, {});
            }
            else {
                curLeft.emplace_back(cur);
            }
        }

        for (const SceneScissor &prev : prevScissors) {
            if (std::none_of(curScissors.begin(), curScissors.end(), [&](const SceneScissor &cur) { return sameScissor(*prev.call, *cur.call); })) {
                prevLeft.emplace_back(prev);
            }
        }

        // How far an edge's origin moved back to the frame before's, past any limit between an edge with one and one without.
        auto originMove = [](uint16_t prevOrigin, uint16_t curOrigin) {
            const bool placed = (prevOrigin < G_EX_ORIGIN_NONE) && (curOrigin < G_EX_ORIGIN_NONE);
            return (placed || (prevOrigin == curOrigin)) ? (int32_t(prevOrigin) - int32_t(curOrigin)) : int32_t(G_EX_ORIGIN_NONE);
        };

        const bool pairs = (curLeft.size() == prevLeft.size());
        for (size_t i = 0; i < curLeft.size(); i++) {
            GameFrameMap::WorkloadMap::ScissorShift move;
            if (pairs) {
                const SceneScissor &cur = curLeft[i];
                const SceneScissor &prev = prevLeft[i];
                const interop::RSPViewport &curViewport = cur.drawData->rspViewports[cur.transformsIndex];
                const interop::RSPViewport &prevViewport = prev.drawData->rspViewports[prev.transformsIndex];
                const FixedRect v = curViewport.rect(&cur.drawData->viewportClipRatios[cur.transformsIndex * 4]);
                const FixedRect u = prevViewport.rect(&prev.drawData->viewportClipRatios[prev.transformsIndex * 4]);
                const std::array<int32_t, 4> viewEdges = { u.ulx - v.ulx, u.uly - v.uly, u.lrx - v.lrx, u.lry - v.lry };
                const uint16_t viewOrigin = cur.drawData->viewportOrigins[cur.transformsIndex];
                const bool viewSlid = !v.isEmpty() && !u.isEmpty() && (viewOrigin == prev.drawData->viewportOrigins[prev.transformsIndex]) &&
                    std::all_of(viewEdges.begin(), viewEdges.end(), [&](int32_t edge) { return abs(edge) <= ScissorSlide; });
                const int32_t leftOrigin = originMove(prev.call->scissorLeftOrigin, cur.call->scissorLeftOrigin);
                const int32_t rightOrigin = originMove(prev.call->scissorRightOrigin, cur.call->scissorRightOrigin);
                const bool originsSlid = (abs(leftOrigin) <= OriginSlide) && (abs(rightOrigin) <= OriginSlide);
                const FixedRect &c = cur.call->scissorRect;
                const FixedRect &p = prev.call->scissorRect;
                const std::array<int32_t, 4> edges = { p.ulx - c.ulx, p.uly - c.uly, p.lrx - c.lrx, p.lry - c.lry };
                const bool slid = std::all_of(edges.begin(), edges.end(), [&](int32_t edge) { return abs(edge) <= ScissorSlide; });
                const FixedRect &prevPair = *prev.pairScissor;
                const bool placed = (viewOrigin < G_EX_ORIGIN_NONE) && !prevPair.isEmpty() &&
                    (cur.call->scissorLeftOrigin < G_EX_ORIGIN_NONE) && (cur.call->scissorRightOrigin < G_EX_ORIGIN_NONE) &&
                    (prev.call->scissorLeftOrigin < G_EX_ORIGIN_NONE) && (prev.call->scissorRightOrigin < G_EX_ORIGIN_NONE);
                const bool rowsSlid = (abs(edges[1]) <= ScissorSlide) && (abs(edges[3]) <= ScissorSlide);
                if (viewSlid && (placed ? rowsSlid : (originsSlid && slid))) {
                    move = { edges, leftOrigin, rightOrigin };
                    if (placed) {
                        move.prevPairRatio = float(prevPair.width(false, true)) / float(prevPair.height(false, true));
                    }

                    if (viewEdges != std::array<int32_t, 4>{}) {
                        frameMap.workloads[cur.workloadIndex].scenesViewports.emplace_back(GameFrameMap::WorkloadMap::ViewportMove{ curViewport, prevViewport, viewOrigin, true });
                    }
                }
            }

            addMove(curLeft[i], move);
        }
    }

    // Every call under a scissor that slid takes its move, whatever draws it (a HUD's rects in a view, the fill that clears
    // it), but for a scissor that one of the workload's scenes had slide otherwise than another.
    static void matchScissorMoves(const Workload &workload, GameFrameMap::WorkloadMap &workloadMap) {
        const GameFrameMap::WorkloadMap::ScissorShift still;
        if (std::none_of(workloadMap.scenesScissors.begin(), workloadMap.scenesScissors.end(), [&](const auto &scissor) { return scissor.move != still; })) {
            return;
        }

        for (uint32_t f = 0; f < workload.fbPairCount; f++) {
            const FramebufferPair &fbPair = workload.fbPairs[f];
            for (uint32_t p = 0; p < fbPair.projectionCount; p++) {
                const Projection &proj = fbPair.projections[p];
                for (uint32_t c = 0; c < proj.gameCallCount; c++) {
                    const DrawCall &call = proj.gameCalls[c].callDesc;
                    const GameFrameMap::WorkloadMap::ScissorShift *move = nullptr;
                    bool agreed = true;
                    for (const GameFrameMap::WorkloadMap::ScissorMove &scissor : workloadMap.scenesScissors) {
                        if ((scissor.rect.ulx == call.scissorRect.ulx) && (scissor.rect.uly == call.scissorRect.uly) && (scissor.rect.lrx == call.scissorRect.lrx) &&
                            (scissor.rect.lry == call.scissorRect.lry) && (scissor.leftOrigin == call.scissorLeftOrigin) && (scissor.rightOrigin == call.scissorRightOrigin))
                        {
                            agreed = agreed && ((move == nullptr) || (*move == scissor.move));
                            move = &scissor.move;
                        }
                    }

                    if ((move == nullptr) || !agreed || (*move == still)) {
                        continue;
                    }

                    if (workloadMap.scissorMoves.size() <= call.callIndex) {
                        workloadMap.scissorMoves.resize(call.callIndex + 1, still);
                    }

                    workloadMap.scissorMoves[call.callIndex] = *move;
                }
            }
        }
    }

    // Every projection through a viewport that slid takes its move, whichever scene it is in (a view's 3D and what is laid
    // over it), but for a viewport that slid from two places.
    static void matchViewportMoves(const Workload &workload, GameFrameMap::WorkloadMap &workloadMap) {
        if (workloadMap.scenesViewports.empty()) {
            return;
        }

        auto sameViewport = [](const interop::RSPViewport &a, const interop::RSPViewport &b) {
            return (float(a.scale.x) == float(b.scale.x)) && (float(a.scale.y) == float(b.scale.y)) &&
                (float(a.translate.x) == float(b.translate.x)) && (float(a.translate.y) == float(b.translate.y));
        };

        const DrawData &drawData = workload.drawData;
        for (uint32_t f = 0; f < workload.fbPairCount; f++) {
            const FramebufferPair &fbPair = workload.fbPairs[f];
            for (uint32_t p = 0; p < fbPair.projectionCount; p++) {
                const Projection &proj = fbPair.projections[p];
                const uint32_t t = proj.transformsIndex;
                if (!proj.usesViewport()) {
                    continue;
                }

                const GameFrameMap::WorkloadMap::ViewportMove *move = nullptr;
                bool agreed = true;
                for (const GameFrameMap::WorkloadMap::ViewportMove &viewport : workloadMap.scenesViewports) {
                    if ((viewport.origin == drawData.viewportOrigins[t]) && sameViewport(viewport.cur, drawData.rspViewports[t])) {
                        agreed = agreed && ((move == nullptr) || sameViewport(move->prev, viewport.prev));
                        move = &viewport;
                    }
                }

                if ((move == nullptr) || !agreed) {
                    continue;
                }

                if (workloadMap.viewportMoves.size() <= t) {
                    workloadMap.viewportMoves.resize(t + 1);
                }

                workloadMap.viewportMoves[t] = *move;
            }
        }
    }
#endif

    void GameFrame::match(RenderWorker *worker, WorkloadQueue &workloadQueue, const GameFrame &prevFrame, BufferUploader *velocityUploader, bool &velocityUploaderUsed, bool &tileInterpolationUsed, bool &lookAtInterpolationUsed) {
        tileInterpolationUsed = false;
        lookAtInterpolationUsed = false;
        matched = true;

        thread_local std::unordered_map<uint32_t, ModifiedBuffers> workloadsModified;
        workloadsModified.clear();

#if RT64_GAME_FRAME_WORKLOADS
        // The workloads of a frame that draw are paired with the frame before's by their cameras (alignDrawnWorkloads),
        // and one that draws nothing (a task of the game's that isn't a display list) is left out, so it can't shift
        // the rest.
        thread_local std::vector<uint32_t> curDrawn;
        thread_local std::vector<uint32_t> prevDrawn;
        auto drawnWorkloads = [&](const std::vector<uint32_t> &frameWorkloads, std::vector<uint32_t> &drawn) {
            drawn.clear();
            for (uint32_t workloadIndex : frameWorkloads) {
                if (workloadQueue.workloads[workloadIndex].fbPairCount > 0) {
                    drawn.emplace_back(workloadIndex);
                }
            }
        };

        drawnWorkloads(workloads, curDrawn);
        drawnWorkloads(prevFrame.workloads, prevDrawn);
#else
        const std::vector<uint32_t> &curDrawn = workloads;
        const std::vector<uint32_t> &prevDrawn = prevFrame.workloads;
#endif
        thread_local std::vector<std::pair<uint32_t, uint32_t>> drawnPairs;
        drawnPairs.clear();
#if RT64_GAME_FRAME_WORKLOADS
        alignDrawnWorkloads(workloadQueue, curDrawn, prevDrawn, drawnPairs);
#else
        for (uint32_t w = 0; (w < curDrawn.size()) && (w < prevDrawn.size()); w++) {
            drawnPairs.emplace_back(curDrawn[w], prevDrawn[w]);
        }
#endif

        for (const std::pair<uint32_t, uint32_t> &drawnPair : drawnPairs) {
            const uint32_t curWorkloadIndex = drawnPair.first;

            // We assume the workloads will be detected in the same order between frames.
            GameFrameMap::WorkloadMap &workloadMap = frameMap.workloads[curWorkloadIndex];
            workloadMap.prevWorkloadIndex = drawnPair.second;
            workloadMap.mapped = true;
            workloadMap.callsJudged = 0;
            workloadMap.callsCut = 0;
            workloadMap.cameraCut = false;
            workloadMap.scenesScissors.clear();
            workloadMap.scissorMoves.clear();
            workloadMap.scenesViewports.clear();
            workloadMap.viewportMoves.clear();

            Workload &curWorkload = workloadQueue.workloads[curWorkloadIndex];
            const Workload &prevWorkload = workloadQueue.workloads[workloadMap.prevWorkloadIndex];
            workloadMap.viewProjections.clear();
            workloadMap.viewProjections.resize(curWorkload.drawData.viewProjTransforms.size());
            workloadMap.transforms.clear();
            workloadMap.transforms.resize(curWorkload.drawData.worldTransforms.size());
            workloadMap.tiles.clear();
            workloadMap.tiles.resize(curWorkload.drawData.rdpTiles.size());
            workloadMap.lookAt.clear();
            workloadMap.lookAt.resize(curWorkload.drawData.rspLookAt.size());
            workloadMap.prevTransformsMapped.clear();
            workloadMap.prevTransformsMapped.resize(prevWorkload.drawData.worldTransforms.size());
            workloadMap.prevTilesMapped.clear();
            workloadMap.prevTilesMapped.resize(prevWorkload.drawData.rdpTiles.size());
            workloadMap.prevLookAtMapped.clear();
            workloadMap.prevLookAtMapped.resize(prevWorkload.drawData.rspLookAt.size());

            buildTransformIdMap(curWorkload, curWorkload.transformIdMap, curWorkload.transformIgnoredIds);

            // Retrieve the matching maps for the current and previous workload.
            GameFrameMap::WorkloadMap &curWorkloadMap = frameMap.workloads[curWorkloadIndex];
            const GameFrameMap::WorkloadMap *prevWorkloadMap = nullptr;
            if (prevFrame.matched && prevFrame.frameMap.workloads[workloadMap.prevWorkloadIndex].mapped) {
                prevWorkloadMap = &prevFrame.frameMap.workloads[workloadMap.prevWorkloadIndex];
            }

            // Match the transforms linearly in the order they were submitted.
            ModifiedBuffers modifiedBuffers;
            auto curIt = curWorkload.transformIdMap.begin();
            auto prevIt = prevWorkload.transformIdMap.begin();
            bool modifiedVelocityBuffer = false;
            while ((curIt != curWorkload.transformIdMap.end()) && (prevIt != prevWorkload.transformIdMap.end())) {
                if (curIt->first < prevIt->first) {
                    curIt++;
                }
                else if (curIt->first > prevIt->first) {
                    prevIt++;
                }
                else {
                    matchTransform(curWorkload, prevWorkload, curWorkloadMap, prevWorkloadMap, curIt->second, prevIt->second, modifiedBuffers);
                    curIt++;
                    prevIt++;
                }
            }

            if (!modifiedBuffers.empty()) {
                workloadsModified[curWorkloadIndex].merge(modifiedBuffers);
            }

            // Any transforms tagged with the empty ID will be instantly marked as used and skipped.
            for (uint32_t curIt : curWorkload.transformIgnoredIds) {
                GameFrameMap::TransformMap &curTransformMap = curWorkloadMap.transforms[curIt];
                curTransformMap.rigidBody = RigidBody();
                curTransformMap.prevTransformIndex = 0;
                curTransformMap.mapped = false;
            }
        }

        thread_local std::vector<MatchCandidate> matchCandidates;
        thread_local std::vector<bool> curScenesMatched;
        thread_local std::vector<bool> prevScenesMatched;
        auto matchScenes = [&](const std::vector<GameScene> &curScenes, const std::vector<GameScene> &prevScenes) {
            // Find the scenes that are the closest match possible.
            matchCandidates.clear();
            for (uint32_t i = 0; i < curScenes.size(); i++) {
                const GameIndices::Projection curFirstProj = curScenes[i].projections[0];
                const Workload &curWorkload = workloadQueue.workloads[curFirstProj.workloadIndex];
                const FramebufferPair &curFbPair = curWorkload.fbPairs[curFirstProj.fbPairIndex];
                const Projection &curProj = curFbPair.projections[curFirstProj.projectionIndex];
                const hlslpp::float4x4 &curViewTransform = curWorkload.drawData.viewTransforms[curProj.transformsIndex];
                const hlslpp::float4x4 &curProjTransform = curWorkload.drawData.projTransforms[curProj.transformsIndex];
                for (uint32_t j = 0; j < prevScenes.size(); j++) {
                    const GameIndices::Projection prevFirstProj = prevScenes[j].projections[0];
#if RT64_GAME_FRAME_WORKLOADS
                    // Only with a scene of the workload this one's was paired with: matchScene indexes the frame before's
                    // transforms, tiles and look ats through maps sized for that workload.
                    const GameFrameMap::WorkloadMap &curWorkloadMap = frameMap.workloads[curFirstProj.workloadIndex];
                    if (!curWorkloadMap.mapped || (curWorkloadMap.prevWorkloadIndex != prevFirstProj.workloadIndex)) {
                        continue;
                    }
#endif
                    const Workload &prevWorkload = workloadQueue.workloads[prevFirstProj.workloadIndex];
                    const FramebufferPair &prevFbPair = prevWorkload.fbPairs[prevFirstProj.fbPairIndex];
                    const Projection &prevProj = prevFbPair.projections[prevFirstProj.projectionIndex];
                    const hlslpp::float4x4 &prevViewTransform = prevWorkload.drawData.viewTransforms[prevProj.transformsIndex];
                    const hlslpp::float4x4 &prevProjTransform = prevWorkload.drawData.projTransforms[prevProj.transformsIndex];
                    matchCandidates.emplace_back(i, j, matrixDifference(curViewTransform, prevViewTransform) + matrixDifference(curProjTransform, prevProjTransform));
                }
            }

            curScenesMatched.clear();
            prevScenesMatched.clear();
            curScenesMatched.resize(curScenes.size());
            prevScenesMatched.resize(prevScenes.size());

            // A camera that isn't finite (one a game draws a shadow into a texture with can have a projection of NaNs)
            // differs by NaN from every other, and a NaN compares false both ways: it broke the sort below, and the
            // greedy pass paired a scene with that camera's while its own match was there, matching its transforms
            // against the other scene's. A scene with a camera that isn't finite pairs only with another such scene,
            // in order, never with one that is.
            auto isCameraFinite = [&](const GameScene &scene) {
                const GameIndices::Projection &firstProj = scene.projections[0];
                const Workload &workload = workloadQueue.workloads[firstProj.workloadIndex];
                const Projection &proj = workload.fbPairs[firstProj.fbPairIndex].projections[firstProj.projectionIndex];
                const hlslpp::float4x4 &viewTransform = workload.drawData.viewTransforms[proj.transformsIndex];
                const hlslpp::float4x4 &projTransform = workload.drawData.projTransforms[proj.transformsIndex];
                for (int i = 0; i < 4; i++) {
                    for (int j = 0; j < 4; j++) {
                        if (!std::isfinite(float(viewTransform[i][j])) || !std::isfinite(float(projTransform[i][j]))) {
                            return false;
                        }
                    }
                }

                return true;
            };

            auto pairsAcross = [&](const MatchCandidate &candidate) {
                return isCameraFinite(curScenes[candidate.curIndex]) != isCameraFinite(prevScenes[candidate.prevIndex]);
            };

            matchCandidates.erase(std::remove_if(matchCandidates.begin(), matchCandidates.end(), pairsAcross), matchCandidates.end());
#if RT64_PAIR_SCENES_BY_ID
            // A scene pairs only with one whose first projection's matrix group has the same ID, one with no ID of its
            // own (auto or ignored) only with another such. A game that loads a projection of its own for each object
            // (each racer, its camera in its projection) makes a scene of each, and the closest camera of the frame
            // before is often another object's: the frames between drew the object at that one's place, or nothing.
            auto sceneMatrixId = [&](const GameScene &scene) {
                const GameIndices::Projection &firstProj = scene.projections[0];
                const Workload &workload = workloadQueue.workloads[firstProj.workloadIndex];
                const Projection &proj = workload.fbPairs[firstProj.fbPairIndex].projections[firstProj.projectionIndex];
                const uint32_t matrixId = workload.drawData.transformGroups[workload.drawData.viewProjTransformGroups[proj.transformsIndex]].matrixId;
                return (matrixId == G_EX_ID_IGNORE) ? uint32_t(G_EX_ID_AUTO) : matrixId;
            };

            auto pairsOtherIds = [&](const MatchCandidate &candidate) {
                return sceneMatrixId(curScenes[candidate.curIndex]) != sceneMatrixId(prevScenes[candidate.prevIndex]);
            };

            matchCandidates.erase(std::remove_if(matchCandidates.begin(), matchCandidates.end(), pairsOtherIds), matchCandidates.end());
#endif
            for (MatchCandidate &candidate : matchCandidates) {
                if (!std::isfinite(candidate.difference)) {
                    candidate.difference = FLT_MAX;
                }
            }

            std::stable_sort(matchCandidates.begin(), matchCandidates.end());
            for (const MatchCandidate &candidate : matchCandidates) {
                if (curScenesMatched[candidate.curIndex]) {
                    continue;
                }

                if (prevScenesMatched[candidate.prevIndex]) {
                    continue;
                }

                matchScene(workloadQueue, prevFrame, curScenes[candidate.curIndex], prevScenes[candidate.prevIndex], workloadsModified, tileInterpolationUsed, lookAtInterpolationUsed);
                curScenesMatched[candidate.curIndex] = true;
                prevScenesMatched[candidate.prevIndex] = true;
            }
        };

        matchScenes(perspectiveScenes, prevFrame.perspectiveScenes);
        matchScenes(orthographicScenes, prevFrame.orthographicScenes);

#if RT64_SKIP_CAMERA_CUTS
        // A workload cut to another shot where the scenes whose camera cut draw more than half of the calls of those
        // judged: a cut moves the camera the workload's world is seen through, and its scene draws most of what is
        // drawn. A scene's own camera that cut alone pairs nothing of that scene and leaves the rest, its rects among
        // them: Excitebike 64 draws each rider under a projection of its own, and a few times a race one or two of its
        // 7-10 jumped 30-72 near plane distances in a game frame where the others went on at 1-10, so the workload's
        // rects, the Desert's campfire smoke among them, were drawn without the frames between and the smoke jumped a
        // game frame's move in one. Those scenes drew 3-10% of the calls judged, and the scenes of its cuts from one shot
        // to another before the race all of them. Weighed by calls, not cameras, so a camera that holds still on a model
        // of its own beside a world that cut doesn't hold the cut back.
        for (const std::pair<uint32_t, uint32_t> &drawnPair : drawnPairs) {
            GameFrameMap::WorkloadMap &workloadMap = frameMap.workloads[drawnPair.first];
            workloadMap.cameraCut = (workloadMap.callsCut * 2) > workloadMap.callsJudged;
        }
#endif

#if RT64_INTERPOLATE_SCISSORS
        // By the scene of the frame before that a scene's camera was paired with. A scene whose camera cut
        // (RT64_SKIP_CAMERA_CUTS), or that the game asks not to interpolate, was paired with none.
        auto matchScissors = [&](const std::vector<GameScene> &curScenes, const std::vector<GameScene> &prevScenes) {
            auto firstTransformsIndex = [&](const GameScene &scene) {
                const GameIndices::Projection &firstProj = scene.projections[0];
                return workloadQueue.workloads[firstProj.workloadIndex].fbPairs[firstProj.fbPairIndex].projections[firstProj.projectionIndex].transformsIndex;
            };

            for (const GameScene &curScene : curScenes) {
                const GameFrameMap::WorkloadMap &workloadMap = frameMap.workloads[curScene.projections[0].workloadIndex];
                if (!workloadMap.mapped || !workloadMap.viewProjections[firstTransformsIndex(curScene)].mapped) {
                    continue;
                }

                const uint32_t prevTransformIndex = workloadMap.viewProjections[firstTransformsIndex(curScene)].prevTransformIndex;
                for (const GameScene &prevScene : prevScenes) {
                    if ((prevScene.projections[0].workloadIndex == workloadMap.prevWorkloadIndex) && (firstTransformsIndex(prevScene) == prevTransformIndex)) {
                        matchSceneScissors(workloadQueue, curScene, prevScene, frameMap);
                        break;
                    }
                }
            }
        };

        matchScissors(perspectiveScenes, prevFrame.perspectiveScenes);
        matchScissors(orthographicScenes, prevFrame.orthographicScenes);
        for (const std::pair<uint32_t, uint32_t> &drawnPair : drawnPairs) {
            matchScissorMoves(workloadQueue.workloads[drawnPair.first], frameMap.workloads[drawnPair.first]);
            matchViewportMoves(workloadQueue.workloads[drawnPair.first], frameMap.workloads[drawnPair.first]);
        }
#endif

        if (!workloadsModified.empty()) {
            thread_local std::vector<BufferUploader::Upload> uploads;
            uploads.clear();

            for (auto &it : workloadsModified) {
                Workload &workload = workloadQueue.workloads[it.first];
                if (it.second.positionVelocity) {
                    uploads.emplace_back(BufferUploader::Upload{ workload.drawData.velFloats.data(), { 0, workload.drawData.velFloats.size() }, sizeof(float), RenderBufferFlag::FORMATTED, { RenderFormat::R32_FLOAT }, &workload.drawBuffers.velocityBuffer });
                }

                if (it.second.texcoordVelocity) {
                    uploads.emplace_back(BufferUploader::Upload{ workload.drawData.tcVelFloats.data(), { 0, workload.drawData.tcVelFloats.size() }, sizeof(float), RenderBufferFlag::FORMATTED, { RenderFormat::R32_FLOAT }, &workload.drawBuffers.texcoordVelocityBuffer });
                }
            }

            velocityUploader->submit(worker, uploads);
            velocityUploaderUsed = true;
        }
        else {
            velocityUploaderUsed = false;
        }

        // The rects pair last: none of their tiles is one matchScene() maps, and tileInterpolationUsed is read once
        // match() returns. A workload whose camera cut to another shot (RT64_SKIP_CAMERA_CUTS) pairs none: its rects
        // are drawn where the game put them, as its scene is.
#if RT64_INTERPOLATE_RECT_SCROLLS
        for (const std::pair<uint32_t, uint32_t> &drawnPair : drawnPairs) {
            if (frameMap.workloads[drawnPair.first].cameraCut) {
                continue;
            }

            matchRectScrolls(workloadQueue.workloads[drawnPair.first], workloadQueue.workloads[drawnPair.second], frameMap.workloads[drawnPair.first], tileInterpolationUsed, false);
            matchRectScrolls(workloadQueue.workloads[drawnPair.first], workloadQueue.workloads[drawnPair.second], frameMap.workloads[drawnPair.first], tileInterpolationUsed, true);
        }
#endif
    }

    void GameFrame::matchScene(WorkloadQueue &workloadQueue, const GameFrame &prevFrame, const GameScene &curScene, const GameScene &prevScene, std::unordered_map<uint32_t, ModifiedBuffers> &workloadsModified, bool &tileInterpolationUsed, bool &lookAtInterpolationUsed) {
        if (curScene.projections.empty() || prevScene.projections.empty()) {
            return;
        }

        // Sorted vectors rather than multimaps and sets: they are rebuilt for every scene of every frame, and the
        // node allocations were most of this thread's time. Sorted the same way, so they are visited in the same order.
        thread_local std::vector<std::pair<uint64_t, GameCallMap>> curCallHashMap;
        thread_local std::vector<std::pair<uint64_t, GameCallMap>> prevCallHashMap;
        curCallHashMap.clear();
        prevCallHashMap.clear();

        // Pick the first projection for reference of the scene.
        const GameIndices::Projection &firstCurProjIndices = curScene.projections[0];
        const GameIndices::Projection &firstPrevProjIndices = prevScene.projections[0];
        GameFrameMap::WorkloadMap &firstCurWorkloadMap = frameMap.workloads[firstCurProjIndices.workloadIndex];
        Workload &firstCurWorkload = workloadQueue.workloads[firstCurProjIndices.workloadIndex];
        const FramebufferPair &firstCurFbPair = firstCurWorkload.fbPairs[firstCurProjIndices.fbPairIndex];
        const Projection &firstCurProj = firstCurFbPair.projections[firstCurProjIndices.projectionIndex];
        const Workload &firstPrevWorkload = workloadQueue.workloads[firstPrevProjIndices.workloadIndex];
        const FramebufferPair &firstPrevFbPair = firstPrevWorkload.fbPairs[firstPrevProjIndices.fbPairIndex];
        const Projection &firstPrevProj = firstPrevFbPair.projections[firstPrevProjIndices.projectionIndex];
        const GameFrameMap::WorkloadMap *firstPrevWorkloadMap = nullptr;
        if (prevFrame.matched && prevFrame.frameMap.workloads[firstPrevProjIndices.workloadIndex].mapped) {
            firstPrevWorkloadMap = &prevFrame.frameMap.workloads[firstPrevProjIndices.workloadIndex];
        }

#if RT64_SKIP_CAMERA_CUTS
        CameraMove worldStepCamera;
        uint32_t worldStepViewProjIndex = UINT32_MAX;

        // What the scene's camera weighs in the workload's cut: the calls the scene draws.
        uint32_t sceneCalls = 0;
        for (const GameIndices::Projection &curProjIndices : curScene.projections) {
            const Workload &curWorkload = workloadQueue.workloads[curProjIndices.workloadIndex];
            sceneCalls += curWorkload.fbPairs[curProjIndices.fbPairIndex].projections[curProjIndices.projectionIndex].gameCallCount;
        }
#endif

        // Build a multimap with all potential compatibilities between draw calls in the projections.
        uint32_t mappedViewProjIndex = UINT32_MAX;
        for (uint32_t p = 0; p < curScene.projections.size(); p++) {
            const GameIndices::Projection &curProjIndices = curScene.projections[p];
            Workload &curWorkload = workloadQueue.workloads[curProjIndices.workloadIndex];
            const FramebufferPair &curFbPair = curWorkload.fbPairs[curProjIndices.fbPairIndex];
            const Projection &curProj = curFbPair.projections[curProjIndices.projectionIndex];
            buildCallHashMap(p, curWorkload, curProj, curCallHashMap);

            // Projection for the entire scene has been matched already, copy the mapping.
            if (mappedViewProjIndex < UINT32_MAX) {
                firstCurWorkloadMap.viewProjections[curProj.transformsIndex] = firstCurWorkloadMap.viewProjections[mappedViewProjIndex];
            }

            // Can't map to a previous projection.
            if (p >= prevScene.projections.size()) {
                continue;
            }

            if (mappedViewProjIndex == UINT32_MAX) {
                GameFrameMap::ViewProjectionMap &viewProjMap = firstCurWorkloadMap.viewProjections[curProj.transformsIndex];
                if (viewProjMap.mapped) {
                    mappedViewProjIndex = curProj.transformsIndex;
                    continue;
                }

                const GameIndices::Projection &prevProjIndices = prevScene.projections[p];
                const Workload &prevWorkload = workloadQueue.workloads[prevProjIndices.workloadIndex];
                const FramebufferPair &prevFbPair = prevWorkload.fbPairs[prevProjIndices.fbPairIndex];
                const Projection &prevProj = prevFbPair.projections[prevProjIndices.projectionIndex];
                const hlslpp::float4x4 &curView = curWorkload.drawData.viewTransforms[curProj.transformsIndex];
                const hlslpp::float4x4 &prevView = prevWorkload.drawData.viewTransforms[prevProj.transformsIndex];
                const uint32_t curProjGroupIndex = curWorkload.drawData.viewProjTransformGroups[curProj.transformsIndex];
                const uint32_t prevProjGroupIndex = prevWorkload.drawData.viewProjTransformGroups[prevProj.transformsIndex];
                const TransformGroup &curProjGroup = curWorkload.drawData.transformGroups[curProjGroupIndex];
                const TransformGroup &prevProjGroup = prevWorkload.drawData.transformGroups[prevProjGroupIndex];

                // Cameras usually look better with simple interpolation, so default decomposition to off.
                bool projectionDecompose = false;
                uint8_t projectionLinearComponent = G_EX_COMPONENT_INTERPOLATE;
                uint8_t projectionAngularComponent = G_EX_COMPONENT_INTERPOLATE;
                uint8_t projectionScaleComponent = G_EX_COMPONENT_INTERPOLATE;
                uint8_t projectionSkewComponent = G_EX_COMPONENT_INTERPOLATE;
                uint8_t projectionPerspectiveComponent = G_EX_COMPONENT_INTERPOLATE;
                if ((curProjGroup.matrixId != G_EX_ID_IGNORE) && (curProjGroup.matrixId != G_EX_ID_AUTO)) {
                    projectionDecompose = curProjGroup.decompose;
                    projectionLinearComponent = curProjGroup.positionInterpolation;
                    projectionAngularComponent = curProjGroup.rotationInterpolation;
                    projectionScaleComponent = curProjGroup.scaleInterpolation;
                    projectionSkewComponent = curProjGroup.skewInterpolation;
                    projectionPerspectiveComponent = curProjGroup.perspectiveInterpolation;
                    viewProjMap.mapped = (curProjGroup.matrixId == prevProjGroup.matrixId);
                }
                else {
                    viewProjMap.mapped = (curProjGroup.matrixId == G_EX_ID_AUTO);
                }

#if RT64_SKIP_CAMERA_CUTS
                // A camera that cut to another shot pairs with nothing, and neither does anything its scene draws: the
                // frames between draw the new frame as it is, where a cut drawn halfway put the world between two places
                // (isCameraCut()). A camera the game gives a matrix group with an ID of its own is judged only where
                // scenes pair by their groups' IDs (RT64_PAIR_SCENES_BY_ID), so with its own camera of the frame before,
                // never another object's. Excitebike 64 draws each rider under a projection of its own, in a group of its
                // own, and its cuts in a race are judged through the riders' cameras: left unjudged, a race's cuts from
                // one shot to another had no verdict and were drawn partway in the frames between.
#   if RT64_PAIR_SCENES_BY_ID
                const bool cutJudged = viewProjMap.mapped;
#   else
                const bool cutJudged = viewProjMap.mapped && (curProjGroup.matrixId == G_EX_ID_AUTO);
#   endif
                {
                    if (cutJudged && (curProj.type == Projection::Type::Perspective) && (prevProj.type == Projection::Type::Perspective)) {
                        float prevEyeStep = -1.0f;
                        if (firstPrevWorkloadMap != nullptr) {
                            prevEyeStep = firstPrevWorkloadMap->viewProjections[prevProj.transformsIndex].eyeStep;
                        }

                        const hlslpp::float4x4 &curProjection = curWorkload.drawData.projTransforms[curProj.transformsIndex];
                        CameraMove move;
                        viewProjMap.eyeStep = -1.0f;
                        const hlslpp::float4x4 &curViewProj = curWorkload.drawData.viewProjTransforms[curProj.transformsIndex];
                        const hlslpp::float4x4 &prevViewProj = prevWorkload.drawData.viewProjTransforms[prevProj.transformsIndex];
                        if (measureCameraMove(curViewProj, prevViewProj, curView, curProjection, prevView, move)) {
                            viewProjMap.eyeStep = move.step;
                            if (isCameraCut(move.turnCosine, move.step, prevEyeStep)) {
                                viewProjMap.mapped = false;
                                viewProjMap.rigidBody = RigidBody();
                                firstCurWorkloadMap.callsJudged += sceneCalls;
                                firstCurWorkloadMap.callsCut += sceneCalls;
                                return;
                            }

                            if (move.step >= 0.0f) {
                                firstCurWorkloadMap.callsJudged += sceneCalls;
                            }

                            // A camera whose eye the view leaves at the world's origin: its step is read from the
                            // world's transforms once they are paired, and judged then.
                            if (move.step < 0.0f) {
                                worldStepCamera = move;
                                worldStepViewProjIndex = curProj.transformsIndex;
                            }
                        }
                    }
                }
#endif

                if (viewProjMap.mapped) {
                    if (firstPrevWorkloadMap != nullptr) {
                        const GameFrameMap::ViewProjectionMap &prevViewProjMap = firstPrevWorkloadMap->viewProjections[prevProj.transformsIndex];
                        viewProjMap.rigidBody = prevViewProjMap.rigidBody;
                    }

                    viewProjMap.rigidBody.updateLinear(prevView, curView, projectionLinearComponent);
                    viewProjMap.rigidBody.updateAngular(prevView, curView, projectionAngularComponent, projectionScaleComponent, projectionSkewComponent);
                    viewProjMap.rigidBody.updateDecomposition(curView, projectionDecompose);
                    viewProjMap.prevTransformIndex = prevProj.transformsIndex;
                }
                else {
                    viewProjMap.rigidBody = RigidBody();
                }

                if (viewProjMap.mapped) {
                    mappedViewProjIndex = curProj.transformsIndex;
                }
            }
        }

        for (uint32_t p = 0; p < prevScene.projections.size(); p++) {
            const GameIndices::Projection &prevProjIndices = prevScene.projections[p];
            const Workload &prevWorkload = workloadQueue.workloads[prevProjIndices.workloadIndex];
            const FramebufferPair &prevFbPair = prevWorkload.fbPairs[prevProjIndices.fbPairIndex];
            const Projection &prevProj = prevFbPair.projections[prevProjIndices.projectionIndex];
            buildCallHashMap(p, prevWorkload, prevProj, prevCallHashMap);
        }

        // As a multimap orders them: by hash, and calls with the same hash in the order they were added.
        auto byHash = [](const std::pair<uint64_t, GameCallMap> &lhs, const std::pair<uint64_t, GameCallMap> &rhs) {
            return lhs.first < rhs.first;
        };
        std::stable_sort(curCallHashMap.begin(), curCallHashMap.end(), byHash);
        std::stable_sort(prevCallHashMap.begin(), prevCallHashMap.end(), byHash);

        // FIXME: Transform set needs to be done per unique workload detected.
        thread_local std::vector<IndexPair> transformCheckSet;
        thread_local std::vector<IndexPair> tileCheckSet;
        thread_local std::vector<IndexPair> lookAtCheckSet;
        transformCheckSet.clear();
        tileCheckSet.clear();
        lookAtCheckSet.clear();

        // Fill the sets with every combination of transforms, tiles and look ats the calls of a hash could match with the
        // previous frame's calls of the same hash, a hash's calls at a time. A pair of calls adds the pairs of their
        // matrices (from their workloads, at the same place in each call's range), of their tiles and of their look
        // ats, so it adds only what each call's own are: calls with the same range of matrices add the same transform
        // pairs, and those with no tiles to interpolate or no texture generation add none of those. A group of many
        // alike calls cost its square: Banjo-Tooie's levels drew up to 398 calls of one hash, a frame of 1,000 calls
        // made 167,000 pairs of calls for 200-1,800 pairs of transforms, and the matching took 18-23 ms of each game
        // frame on a phone, 13 ms of it making the pairs. So each side's distinct ranges are paired, and only the calls
        // that can add a tile or look at pair are, each call's lookups made once. The sets are sorted and their repeats
        // dropped after, so they hold what pairing every two calls put in them.
        struct CallMatrices {
            uint32_t workloadIndex;
            uint32_t minWorldMatrix;
            uint32_t maxWorldMatrix;

            bool operator<(const CallMatrices &o) const {
                if (workloadIndex != o.workloadIndex) {
                    return workloadIndex < o.workloadIndex;
                }

                return (minWorldMatrix != o.minWorldMatrix) ? (minWorldMatrix < o.minWorldMatrix) : (maxWorldMatrix < o.maxWorldMatrix);
            }

            bool operator==(const CallMatrices &o) const {
                return (workloadIndex == o.workloadIndex) && (minWorldMatrix == o.minWorldMatrix) && (maxWorldMatrix == o.maxWorldMatrix);
            }
        };

        struct CallTiles {
            const Workload *workload;
            uint32_t tileIndex;
            uint32_t tileCount;
            bool doTileMatching;
        };

        using CallHashIterator = std::vector<std::pair<uint64_t, GameCallMap>>::const_iterator;
        thread_local std::vector<CallMatrices> curMatrices;
        thread_local std::vector<CallMatrices> prevMatrices;
        thread_local std::vector<CallTiles> curTiles;
        thread_local std::vector<CallTiles> prevTiles;
        thread_local std::vector<uint32_t> curLookAts;
        thread_local std::vector<uint32_t> prevLookAts;
        auto collectCalls = [&](const GameScene &scene, CallHashIterator begin, CallHashIterator end, std::vector<CallMatrices> &matrices,
            std::vector<CallTiles> &tiles, std::vector<uint32_t> &lookAts)
        {
            matrices.clear();
            tiles.clear();
            lookAts.clear();
            for (CallHashIterator it = begin; it != end; it++) {
                const GameCallMap &callMap = it->second;
                const GameIndices::Projection &projIndices = scene.projections[callMap.sceneProjIndex];
                const Workload &workload = workloadQueue.workloads[projIndices.workloadIndex];
                const FramebufferPair &fbPair = workload.fbPairs[projIndices.fbPairIndex];
                const Projection &proj = fbPair.projections[projIndices.projectionIndex];
                const GameCall &call = proj.gameCalls[callMap.callIndex];
                if (callMap.doTransformMatching) {
                    matrices.push_back({ projIndices.workloadIndex, call.callDesc.minWorldMatrix, call.callDesc.maxWorldMatrix });
                }

                if (callMap.doTileInterpolation && (call.callDesc.tileCount > 0)) {
                    tiles.push_back({ &workload, call.callDesc.tileIndex, call.callDesc.tileCount, bool(callMap.doTileMatching) });
                }

                // FIXME: We assume the same look at is used throughout the entire draw call, so we only check the first vertex.
                const uint32_t textureGenMask = G_LIGHTING | G_TEXTURE_GEN;
                if ((call.callDesc.geometryMode & textureGenMask) == textureGenMask) {
                    const uint32_t vertexIndex = workload.drawData.faceIndices[call.meshDesc.faceIndicesStart];
                    lookAts.push_back(workload.drawData.lookAtIndices[vertexIndex] >> RSP_LOOKAT_INDEX_SHIFT);
                }
            }

            std::sort(matrices.begin(), matrices.end());
            matrices.erase(std::unique(matrices.begin(), matrices.end()), matrices.end());
            std::sort(lookAts.begin(), lookAts.end());
            lookAts.erase(std::unique(lookAts.begin(), lookAts.end()), lookAts.end());
        };

        for (CallHashIterator curBegin = curCallHashMap.cbegin(); curBegin != curCallHashMap.cend();) {
            CallHashIterator curEnd = curBegin;
            while ((curEnd != curCallHashMap.cend()) && (curEnd->first == curBegin->first)) {
                curEnd++;
            }

            auto prevRange = std::equal_range(prevCallHashMap.cbegin(), prevCallHashMap.cend(), *curBegin, byHash);
            if (prevRange.first != prevRange.second) {
                collectCalls(curScene, curBegin, curEnd, curMatrices, curTiles, curLookAts);
                collectCalls(prevScene, prevRange.first, prevRange.second, prevMatrices, prevTiles, prevLookAts);
                for (const CallMatrices &cur : curMatrices) {
                    const Workload &curWorkload = workloadQueue.workloads[cur.workloadIndex];
                    for (const CallMatrices &prev : prevMatrices) {
                        if ((cur.maxWorldMatrix - cur.minWorldMatrix) != (prev.maxWorldMatrix - prev.minWorldMatrix)) {
                            continue;
                        }

                        const Workload &prevWorkload = workloadQueue.workloads[prev.workloadIndex];
                        const uint32_t worldMatrixCount = (cur.maxWorldMatrix - cur.minWorldMatrix) + 1;
                        for (uint32_t w = 0; w < worldMatrixCount; w++) {
                            const uint32_t curWorldMatrix = cur.minWorldMatrix + w;
                            const uint32_t curGroupIndex = curWorkload.drawData.worldTransformGroups[curWorldMatrix];
                            const TransformGroup &curGroup = curWorkload.drawData.transformGroups[curGroupIndex];
                            const uint32_t prevWorldMatrix = prev.minWorldMatrix + w;
                            const uint32_t prevGroupIndex = prevWorkload.drawData.worldTransformGroups[prevWorldMatrix];
                            const TransformGroup &prevGroup = prevWorkload.drawData.transformGroups[prevGroupIndex];
                            if ((curGroup.matrixId == prevGroup.matrixId) && ((curGroup.matrixId == G_EX_ID_AUTO) || ((curGroup.matrixId != G_EX_ID_IGNORE) && (curGroup.ordering == G_EX_ORDER_AUTO)))) {
                                transformCheckSet.emplace_back(curWorldMatrix, prevWorldMatrix);
                            }
                        }
                    }
                }

                for (const CallTiles &cur : curTiles) {
                    for (const CallTiles &prev : prevTiles) {
                        if (cur.tileCount != prev.tileCount) {
                            continue;
                        }

                        const bool doTileMatching = cur.doTileMatching && prev.doTileMatching;
                        for (uint32_t t = 0; t < cur.tileCount; t++) {
                            const DrawCallTile &curCallTile = cur.workload->drawData.callTiles[cur.tileIndex + t];
                            const DrawCallTile &prevCallTile = prev.workload->drawData.callTiles[prev.tileIndex + t];
                            if (doTileMatching && (curCallTile.tmemHashOrID != prevCallTile.tmemHashOrID)) {
                                continue;
                            }

                            tileCheckSet.emplace_back(cur.tileIndex + t, prev.tileIndex + t);
                        }
                    }
                }

                for (uint32_t curLookAt : curLookAts) {
                    for (uint32_t prevLookAt : prevLookAts) {
                        lookAtCheckSet.emplace_back(curLookAt, prevLookAt);
                    }
                }
            }

            curBegin = curEnd;
        }

#if RT64_SKIP_PLACE_SWAPS
        // Then the calls that are the only one of their kind in both frames, alike in all but how many triangles they
        // have: a game that draws a whole map in one call adds and drops its lines as the player turns, so the call's
        // hash changed on a third of Turok's game frames, and nothing in it was paired, on that frame or the next. Each
        // matrix of the call is tried with the one at its place in the other's, and kept if its vertices are the same,
        // as many that moved as one (the map's compass, turned by the CPU) or most of them the same points (the map's
        // lines, turned by their matrix). The last are the same mesh with parts of it come or gone, which the check
        // for another mesh below lets through (keptMeshes). A kind drawn twice in either frame is left alone, as which of
        // the calls is which isn't known, and so is a call that draws a mesh twice: Turok 2 draws a block of its level
        // in one, 80 matrices of a few pieces over and over, and one piece less moves every later one a place on.
        thread_local std::vector<IndexPair> keptMeshes;
        keptMeshes.clear();
        {
            struct LoneCall {
                uint64_t kind;
                uint32_t minWorldMatrix;
                uint32_t maxWorldMatrix;
            };

            thread_local std::vector<LoneCall> curLoneCalls;
            thread_local std::vector<LoneCall> prevLoneCalls;
            auto collectLoneCalls = [&](const GameScene &scene, const std::vector<std::pair<uint64_t, GameCallMap>> &callHashMap, uint32_t firstWorkloadIndex, std::vector<LoneCall> &loneCalls) {
                loneCalls.clear();
                for (const std::pair<uint64_t, GameCallMap> &hashedCall : callHashMap) {
                    const GameIndices::Projection &projIndices = scene.projections[hashedCall.second.sceneProjIndex];
                    if (!hashedCall.second.doTransformMatching || (projIndices.workloadIndex != firstWorkloadIndex)) {
                        continue;
                    }

                    const Workload &workload = workloadQueue.workloads[projIndices.workloadIndex];
                    const Projection &proj = workload.fbPairs[projIndices.fbPairIndex].projections[projIndices.projectionIndex];
                    const DrawCall &callDesc = proj.gameCalls[hashedCall.second.callIndex].callDesc;
                    struct {
                        interop::ColorCombiner colorCombiner;
                        interop::OtherMode otherMode;
                        uint32_t geometryMode;
                        uint32_t matrixCount;
                    } kind = { callDesc.colorCombiner, callDesc.otherMode, callDesc.geometryMode, uint32_t(callDesc.maxWorldMatrix - callDesc.minWorldMatrix) };
                    loneCalls.push_back({ XXH3_64bits(&kind, sizeof(kind)), callDesc.minWorldMatrix, callDesc.maxWorldMatrix });
                }

                std::sort(loneCalls.begin(), loneCalls.end(), [](const LoneCall &lhs, const LoneCall &rhs) {
                    return lhs.kind < rhs.kind;
                });

                size_t loneCount = 0;
                for (size_t i = 0; i < loneCalls.size();) {
                    size_t j = i + 1;
                    while ((j < loneCalls.size()) && (loneCalls[j].kind == loneCalls[i].kind)) {
                        j++;
                    }

                    if (j == (i + 1)) {
                        loneCalls[loneCount++] = loneCalls[i];
                    }

                    i = j;
                }

                loneCalls.resize(loneCount);
            };

            collectLoneCalls(curScene, curCallHashMap, firstCurProjIndices.workloadIndex, curLoneCalls);
            collectLoneCalls(prevScene, prevCallHashMap, firstPrevProjIndices.workloadIndex, prevLoneCalls);
            const DrawData &curDrawData = firstCurWorkload.drawData;
            const DrawData &prevDrawData = firstPrevWorkload.drawData;
            auto isAuto = [](const DrawData &drawData, uint32_t transformIndex) {
                return drawData.transformGroups[drawData.worldTransformGroups[transformIndex]].matrixId == G_EX_ID_AUTO;
            };

            // Whether no two matrices of the call have the same vertices.
            thread_local std::vector<uint64_t> callMeshes;
            auto drawsMeshesOnce = [&](const DrawData &drawData, const LoneCall &call) {
                callMeshes.clear();
                for (uint32_t t = call.minWorldMatrix; t <= call.maxWorldMatrix; t++) {
                    const uint32_t vertexCount = drawData.worldTransformVertexCount(t);
                    if (vertexCount > 0) {
                        callMeshes.emplace_back(XXH3_64bits(&drawData.posFloats[drawData.worldTransformVertexIndices[t] * 3], vertexCount * 3 * sizeof(float)));
                    }
                }

                std::sort(callMeshes.begin(), callMeshes.end());
                return std::adjacent_find(callMeshes.begin(), callMeshes.end()) == callMeshes.end();
            };

            auto prevIt = prevLoneCalls.cbegin();
            for (const LoneCall &cur : curLoneCalls) {
                while ((prevIt != prevLoneCalls.cend()) && (prevIt->kind < cur.kind)) {
                    prevIt++;
                }

                if ((prevIt == prevLoneCalls.cend()) || (prevIt->kind != cur.kind) || !drawsMeshesOnce(curDrawData, cur) || !drawsMeshesOnce(prevDrawData, *prevIt)) {
                    continue;
                }

                for (uint32_t w = 0; w <= (cur.maxWorldMatrix - cur.minWorldMatrix); w++) {
                    const uint32_t curIndex = cur.minWorldMatrix + w;
                    const uint32_t prevIndex = prevIt->minWorldMatrix + w;
                    const uint32_t curCount = curDrawData.worldTransformVertexCount(curIndex);
                    const uint32_t prevCount = prevDrawData.worldTransformVertexCount(prevIndex);
                    if ((curCount == 0) || (prevCount == 0) || !isAuto(curDrawData, curIndex) || !isAuto(prevDrawData, prevIndex)) {
                        continue;
                    }

                    const uint32_t curVertexIndex = curDrawData.worldTransformVertexIndices[curIndex];
                    const uint32_t prevVertexIndex = prevDrawData.worldTransformVertexIndices[prevIndex];
                    uint32_t movedTail = 0;
                    if ((curCount == prevCount) && (memcmp(&curDrawData.posFloats[curVertexIndex * 3], &prevDrawData.posFloats[prevVertexIndex * 3], curCount * 3 * sizeof(float)) == 0)) {
                        transformCheckSet.emplace_back(curIndex, prevIndex);
                    }
                    else if (keepsMostVertices(curDrawData, curIndex, prevDrawData, prevIndex, movedTail)) {
                        transformCheckSet.emplace_back(curIndex, prevIndex);
                        keptMeshes.emplace_back(curIndex, prevIndex);
                    }
                    else if ((curCount == prevCount) && verticesMoveAsOne(curDrawData, curVertexIndex, prevDrawData, prevVertexIndex, curCount)) {
                        transformCheckSet.emplace_back(curIndex, prevIndex);
                    }
                }
            }
        }
#endif

        // Sorted and without repeats, as the sets were.
        for (std::vector<IndexPair> *checkSet : { &transformCheckSet, &tileCheckSet, &lookAtCheckSet }) {
            sortUniqueIndexPairs(*checkSet);
        }

        // Compute all the differences between transforms and insert them into a vector that will be sorted according to the differences.
        thread_local std::vector<MatchCandidate> matchCandidates;
        matchCandidates.clear();

        const RigidBody *prevRigidBody;
        const hlslpp::float4x4 &firstCurViewProj = firstCurWorkload.drawData.viewProjTransforms[firstCurProj.transformsIndex];
        const hlslpp::float4x4 &firstPrevViewProj = firstPrevWorkload.drawData.viewProjTransforms[firstPrevProj.transformsIndex];
        for (const IndexPair &indices : transformCheckSet) {
            const hlslpp::float4x4 &curTransform = firstCurWorkload.drawData.worldTransforms[indices.first];
            const hlslpp::float4x4 &prevTransform = firstPrevWorkload.drawData.worldTransforms[indices.second];
            prevRigidBody = (firstPrevWorkloadMap != nullptr) ? &firstPrevWorkloadMap->transforms[indices.second].rigidBody : nullptr;

            TransformMatchResult matchResult = computeTransformMatch(curTransform, firstCurViewProj, prevTransform, firstPrevViewProj, prevRigidBody);
            if (matchResult.valid) {
                matchCandidates.emplace_back(indices.first, indices.second, matchResult.computeDifference());
            }
        }

#if RT64_SKIP_CAMERA_CUTS
        // A camera whose eye the view leaves at the world's origin, judged by the step its world made (worldEyeStep()).
        // A cut pairs nothing of the scene, as one the view shows does. Its step the frame before is judged as one that
        // isn't known (isCameraCut()), so a jump cuts only past 32 near plane distances and never from rest: what most
        // transforms moved by alike is the world's step only where most of them stand still in the world. In a race,
        // where the camera follows a rider, it is the rider's: Excitebike 64's bike and rider, 53-65 transforms against
        // the track's few that moved alike, went 0.01-1.1 near plane distances a game frame against the camera as the
        // track went by at 10, so the camera read as holding still, and once or twice a race, in a hard turn, the bike
        // lurched 8-9.3 against it in one game frame and was called a cut from rest: the whole picture held still for
        // a game frame and then jumped. Its credits' cut that turns 19 degrees moves the world 49.
        if (worldStepViewProjIndex != UINT32_MAX) {
            GameFrameMap::ViewProjectionMap &viewProjMap = firstCurWorkloadMap.viewProjections[worldStepViewProjIndex];
            viewProjMap.eyeStep = worldEyeStep(matchCandidates, firstCurWorkload.drawData, firstPrevWorkload.drawData, worldStepCamera.rotation, worldStepCamera.nearDistance);
            firstCurWorkloadMap.callsJudged += sceneCalls;
            if ((viewProjMap.eyeStep >= 0.0f) && isCameraCut(worldStepCamera.turnCosine, viewProjMap.eyeStep, -1.0f)) {
                for (const GameIndices::Projection &curProjIndices : curScene.projections) {
                    const Workload &curWorkload = workloadQueue.workloads[curProjIndices.workloadIndex];
                    const Projection &curProj = curWorkload.fbPairs[curProjIndices.fbPairIndex].projections[curProjIndices.projectionIndex];
                    GameFrameMap::ViewProjectionMap &curViewProjMap = firstCurWorkloadMap.viewProjections[curProj.transformsIndex];
                    curViewProjMap.mapped = false;
                    curViewProjMap.rigidBody = RigidBody();
                }

                firstCurWorkloadMap.callsCut += sceneCalls;
                return;
            }
        }
#endif

#if RT64_SKIP_PLACE_SWAPS
        // Nor a transform with one of the frame before that drew at another place, when each frame drew something at
        // both places. Both places then held still, and the pair trades one object for another: a game that draws the
        // same model at many places can draw them in another order or with another call each frame (a level of detail
        // for the distance, the ones in view first), so the same call's transforms are paired across objects, and the
        // frames between drew each halfway to another's place. Mario Golf's flyover of a hole drew the course's trees
        // out on the fairway every other frame, and its trees jumped about as a shot was aimed, a fifth of a frame's
        // trees paired so. Left unpaired, each is drawn at its own place between the frames, as it stood. What moves
        // into the very place another left in the same frame is left unpaired too, and steps for a frame.
        //
        // Nor a transform whose vertices are other than those of the frame before's, unless that one's were changing
        // then (paired with other vertices in the frame before that): a mesh that held still or had just come, and has
        // other vertices now, is another mesh the game drew with the same call, not the same one moving. Turok's
        // levels are made of blocks, each a mesh of its own that never changes, and as one came into view, or took
        // another level of detail and so another call, it was paired with one that left, and drawn partway from its
        // place in the frames between: a slab of cliff over the sky, a hole at the picture's edge where the background
        // showed instead of a wall. Turok puts its camera in the world matrices in places, so each moves as the camera
        // turns, and only the meshes tell one block from another. A mesh that held still or had just come and then changes,
        // and what it is drawn with, steps for a frame.
        //
        // For that one frame, and not for as long as it changes: a transform left unpaired is one that had just come to
        // the next frame, which left it unpaired again, and the lines and the compass of Turok 2's map, vertices its CPU
        // turns, moved only on the game's own frames until the player held still. So a mesh whose vertices moved as one
        // from its candidate's (verticesMoveAsOne), and that candidate's from one of the frame before it, is the same
        // mesh moving, and is paired. Neither may be a mesh the other frame draws too: one that moves has new vertices
        // every frame, while Turok's crates are two models with their corners a few units apart, both in view, and each
        // passes for the other moving whenever the two are tried.
        //
        // Nor is a mesh another one for a part of it that came or went (keptMeshes, above).
        if (!matchCandidates.empty()) {
            thread_local std::vector<TransformPlace> curPlaces;
            thread_local std::vector<TransformPlace> prevPlaces;
            thread_local std::vector<uint64_t> curMeshes;
            thread_local std::vector<uint64_t> prevMeshes;
            collectTransformPlaces(firstCurWorkload, curPlaces);
            collectTransformPlaces(firstPrevWorkload, prevPlaces);
            collectTransformMeshes(firstCurWorkload, curMeshes);
            collectTransformMeshes(firstPrevWorkload, prevMeshes);
            thread_local std::vector<uint64_t> curMeshesSorted;
            thread_local std::vector<uint64_t> prevMeshesSorted;
            curMeshesSorted = curMeshes;
            prevMeshesSorted = prevMeshes;
            std::sort(curMeshesSorted.begin(), curMeshesSorted.end());
            std::sort(prevMeshesSorted.begin(), prevMeshesSorted.end());
            auto meshMoves = [&](const MatchCandidate &candidate) {
                const DrawData &curDrawData = firstCurWorkload.drawData;
                const DrawData &prevDrawData = firstPrevWorkload.drawData;
                const uint32_t vertexCount = curDrawData.worldTransformVertexCount(candidate.curIndex);
                return (vertexCount > 0) && (vertexCount == prevDrawData.worldTransformVertexCount(candidate.prevIndex)) &&
                    !std::binary_search(prevMeshesSorted.begin(), prevMeshesSorted.end(), curMeshes[candidate.curIndex]) &&
                    !std::binary_search(curMeshesSorted.begin(), curMeshesSorted.end(), prevMeshes[candidate.prevIndex]) &&
                    verticesMoveAsOne(curDrawData, curDrawData.worldTransformVertexIndices[candidate.curIndex], prevDrawData, prevDrawData.worldTransformVertexIndices[candidate.prevIndex], vertexCount);
            };

            auto tradesPlaces = [&](const MatchCandidate &candidate) {
                if ((firstPrevWorkloadMap != nullptr) && (candidate.curIndex < curMeshes.size()) && (candidate.prevIndex < prevMeshes.size())) {
                    const GameFrameMap::TransformMap &prevMap = firstPrevWorkloadMap->transforms[candidate.prevIndex];
                    if ((!prevMap.mapped || prevMap.verticesStill) && (curMeshes[candidate.curIndex] != prevMeshes[candidate.prevIndex]) &&
                        (std::find(keptMeshes.begin(), keptMeshes.end(), IndexPair(candidate.curIndex, candidate.prevIndex)) == keptMeshes.end()))
                    {
                        const bool moves = meshMoves(candidate);
                        if (moves) {
                            firstCurWorkloadMap.transforms[candidate.curIndex].verticesMoved = true;
                        }

                        if (!moves || prevMap.mapped || !prevMap.verticesMoved) {
                            return true;
                        }
                    }
                }

                const TransformPlace curPlace = transformPlace(firstCurWorkload.drawData.worldTransforms[candidate.curIndex]);
                const TransformPlace prevPlace = transformPlace(firstPrevWorkload.drawData.worldTransforms[candidate.prevIndex]);
                return !(curPlace == prevPlace) && std::binary_search(prevPlaces.begin(), prevPlaces.end(), curPlace) && std::binary_search(curPlaces.begin(), curPlaces.end(), prevPlace);
            };

            matchCandidates.erase(std::remove_if(matchCandidates.begin(), matchCandidates.end(), tradesPlaces), matchCandidates.end());
        }
#endif

        ModifiedBuffers modifiedBuffers;
        std::stable_sort(matchCandidates.begin(), matchCandidates.end());
        for (const MatchCandidate candidate : matchCandidates) {
            if (firstCurWorkloadMap.transforms[candidate.curIndex].mapped) {
                continue;
            }

            if (firstCurWorkloadMap.prevTransformsMapped[candidate.prevIndex]) {
                continue;
            }

            matchTransform(firstCurWorkload, firstPrevWorkload, firstCurWorkloadMap, firstPrevWorkloadMap, candidate.curIndex, candidate.prevIndex, modifiedBuffers);
        }

#if RT64_MOVE_UNPAIRED_WITH_CAMERA
        // A transform no pair was found for, drawn in the frames between as holding still in the world. A game that puts
        // its camera in each object's matrix moves everything that holds still by the camera's step, so most of the
        // scene's paired transforms agree on one step from their matrix to their pair's, and a transform with no pair
        // is drawn from its matrix moved back by that step. One a game draws with another call than the frame before's
        // as it nears (another render mode past the fog's start, another level of detail), or that comes into view, then
        // moves with its neighbours instead of standing at its own place while they move, with the gaps between them
        // open. Excitebike 64 draws each section of a track with a matrix of its own that holds the camera, fogged under
        // one render mode past a distance and plain under another nearer: a section that crossed that distance, and one
        // that came into view at the picture's side, stood still in the frames between, and the background colour showed
        // between it and the next in a light line across the track and up the canyon walls, for a frame at a time. A game
        // whose camera is in the projection leaves what holds still at the same matrix, so the step is none, and a scene
        // whose paired transforms agree on no step, nor most of its transforms by place (below), is left as it was: a
        // cut, or most of it moving on its own.
        //
        // Nor is anything moved when the step jumped, its eye moving more than 4 times as far as the frame before's step
        // did, or when the frame before's scene agreed on none: a cut too small for the cut check (RT64_SKIP_CAMERA_CUTS)
        // is then drawn as before. Excitebike 64 cuts to a camera on the ground where a rider crashed into a wall, with
        // the world's sections paired across the cut, and the nearest sections of the shot before, which the shot after
        // doesn't draw, left the bottom third of the picture the background colour in the frames between, where the
        // unpaired sections of the shot after had been drawn over it at their own places. Its camera's step otherwise grew
        // more than 4 times from one game frame to the next in 3 of 3095 on Mountain Quarry: twice as it started from
        // near rest, and once at speed.
        {
            const DrawData &curData = firstCurWorkload.drawData;
            const DrawData &prevData = firstPrevWorkload.drawData;
            thread_local std::vector<uint32_t> sceneTransforms;
            thread_local std::vector<uint32_t> pairedTransforms;
            sceneTransforms.clear();
            pairedTransforms.clear();
            for (const std::pair<uint64_t, GameCallMap> &it : curCallHashMap) {
                const GameCallMap &callMap = it.second;
                const GameIndices::Projection &projIndices = curScene.projections[callMap.sceneProjIndex];
                if (!callMap.doTransformMatching || (projIndices.workloadIndex != firstCurProjIndices.workloadIndex)) {
                    continue;
                }

                const GameCall &call = firstCurWorkload.fbPairs[projIndices.fbPairIndex].projections[projIndices.projectionIndex].gameCalls[callMap.callIndex];
                for (uint32_t m = call.callDesc.minWorldMatrix; m <= call.callDesc.maxWorldMatrix; m++) {
                    const TransformGroup &group = curData.transformGroups[curData.worldTransformGroups[m]];
                    if (group.matrixId == G_EX_ID_AUTO) {
                        sceneTransforms.emplace_back(m);
                    }
                }
            }

            std::sort(sceneTransforms.begin(), sceneTransforms.end());
            sceneTransforms.erase(std::unique(sceneTransforms.begin(), sceneTransforms.end()), sceneTransforms.end());
            // Paired transforms whose pair's index is one of this scene's workload of the frame before: another scene's pair
            // may be of another workload, and a step read from one that isn't only fails to agree with the rest.
            const size_t prevTransformCount = prevData.worldTransforms.size();
            for (uint32_t m : sceneTransforms) {
                const GameFrameMap::TransformMap &transformMap = firstCurWorkloadMap.transforms[m];
                if (transformMap.mapped && (transformMap.prevTransformIndex < prevTransformCount)) {
                    pairedTransforms.emplace_back(m);
                }
            }

            // How far a step leaves a paired transform's matrix from its pair's: the largest row's miss, against the
            // largest row, so that it reads the same at any scale.
            auto stepMiss = [&](const hlslpp::float4x4 &step, uint32_t m) {
                const hlslpp::float4x4 cur = curData.worldTransforms[m];
                const hlslpp::float4x4 prev = prevData.worldTransforms[firstCurWorkloadMap.transforms[m].prevTransformIndex];
                const hlslpp::float4x4 moved = hlslpp::mul(cur, step);
                float miss = 0.0f;
                float size = 0.0f;
                for (int r = 0; r < 4; r++) {
                    miss = std::max(miss, float(hlslpp::length(moved[r] - prev[r])));
                    size = std::max(size, float(hlslpp::length(prev[r])));
                }

                return (size > 0.0f) ? (miss / size) : FLT_MAX;
            };

            // The step of up to 16 of the paired transforms, spread over them, each tried on all of them.
            const float StepTolerance = 1e-3f;
            const uint32_t pairedCount = uint32_t(pairedTransforms.size());
            const uint32_t tries = std::min(pairedCount, 16U);
            uint32_t bestCount = 0;
            uint32_t bestIndex = UINT32_MAX;
            hlslpp::float4x4 bestStep;
            for (uint32_t t = 0; t < tries; t++) {
                const uint32_t c = pairedTransforms[(uint64_t(t) * pairedCount) / tries];
                const hlslpp::float4x4 cur = curData.worldTransforms[c];
                if (fabsf(float(hlslpp::determinant(extract3x3(cur)))) < 1e-12f) {
                    continue;
                }

                const hlslpp::float4x4 step = hlslpp::mul(hlslpp::inverse(cur), hlslpp::float4x4(prevData.worldTransforms[firstCurWorkloadMap.transforms[c].prevTransformIndex]));
                uint32_t count = 0;
                for (uint32_t m : pairedTransforms) {
                    count += (stepMiss(step, m) < StepTolerance) ? 1 : 0;
                }

                if (count > bestCount) {
                    bestCount = count;
                    bestIndex = c;
                    bestStep = step;
                }
            }

            const hlslpp::float4x4 Identity(1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
            bool agreed = (bestIndex != UINT32_MAX) && (bestCount >= 3) && ((bestCount * 2) > pairedCount);

            // Where the pairs agree on no step, the step that brings the most of the scene's transforms each onto one of
            // the frame before's scene's matrices, tried from each of up to 8 of them onto each of the frame before's: a
            // game that draws its world in blocks of its own making each frame, numbered as each first comes up and with
            // other vertices under each as the view moves, leaves few of them paired, but each block that stays in view
            // has its matrix of the frame before at the camera's step from its own. Excitebike 64's Desert draws its
            // ground as patches under up to 32 blocks, each a matrix of the block's place less the camera's, and its
            // pairs agreed in a third of the race's frames: the light lines across the dunes stayed in a quarter of the
            // frames that had them. The step is taken only when it brings more than half the scene's transforms, at
            // least 3, onto a matrix of the frame before's, and only in a scene of up to 32 on each side, so its cost
            // stays small. Nor is it looked for where more than 3 pairs agreed on no step: those are enough to judge by,
            // and what they say is that the scene moves on its own, where a step found by place is one between two of
            // a row of like objects. Excitebike 64's riders lined up at the start, as the camera swept past them, took
            // a step of one rider's place to the next, and the start's banner was drawn in pieces in the frames between.
            bool stepByPlace = false;
            if (!agreed && (pairedCount <= 3)) {
                thread_local std::vector<uint32_t> prevSceneTransforms;
                prevSceneTransforms.clear();
                for (const std::pair<uint64_t, GameCallMap> &it : prevCallHashMap) {
                    const GameCallMap &callMap = it.second;
                    const GameIndices::Projection &projIndices = prevScene.projections[callMap.sceneProjIndex];
                    if (!callMap.doTransformMatching || (projIndices.workloadIndex != firstPrevProjIndices.workloadIndex)) {
                        continue;
                    }

                    const GameCall &call = firstPrevWorkload.fbPairs[projIndices.fbPairIndex].projections[projIndices.projectionIndex].gameCalls[callMap.callIndex];
                    for (uint32_t m = call.callDesc.minWorldMatrix; m <= call.callDesc.maxWorldMatrix; m++) {
                        const TransformGroup &group = prevData.transformGroups[prevData.worldTransformGroups[m]];
                        if (group.matrixId == G_EX_ID_AUTO) {
                            prevSceneTransforms.emplace_back(m);
                        }
                    }
                }

                std::sort(prevSceneTransforms.begin(), prevSceneTransforms.end());
                prevSceneTransforms.erase(std::unique(prevSceneTransforms.begin(), prevSceneTransforms.end()), prevSceneTransforms.end());
                const uint32_t MaxPlaceTransforms = 32;
                const uint32_t sceneCount = uint32_t(sceneTransforms.size());
                if ((sceneCount >= 3) && (sceneCount <= MaxPlaceTransforms) && !prevSceneTransforms.empty() && (prevSceneTransforms.size() <= MaxPlaceTransforms)) {
                    // How far a step leaves a transform's matrix from the nearest of the frame before's, as stepMiss reads it.
                    auto placeMiss = [&](const hlslpp::float4x4 &step, uint32_t m) {
                        const hlslpp::float4x4 moved = hlslpp::mul(hlslpp::float4x4(curData.worldTransforms[m]), step);
                        float nearest = FLT_MAX;
                        for (uint32_t q : prevSceneTransforms) {
                            const hlslpp::float4x4 prev = prevData.worldTransforms[q];
                            float miss = 0.0f;
                            float size = 0.0f;
                            for (int r = 0; r < 4; r++) {
                                miss = std::max(miss, float(hlslpp::length(moved[r] - prev[r])));
                                size = std::max(size, float(hlslpp::length(prev[r])));
                            }

                            if (size > 0.0f) {
                                nearest = std::min(nearest, miss / size);
                            }
                        }

                        return nearest;
                    };

                    const uint32_t placeTries = std::min(sceneCount, 8U);
                    uint32_t placeCount = 0;
                    for (uint32_t t = 0; t < placeTries; t++) {
                        const uint32_t c = sceneTransforms[(uint64_t(t) * sceneCount) / placeTries];
                        const hlslpp::float4x4 cur = curData.worldTransforms[c];
                        if (fabsf(float(hlslpp::determinant(extract3x3(cur)))) < 1e-12f) {
                            continue;
                        }

                        const hlslpp::float4x4 inverseCur = hlslpp::inverse(cur);
                        for (uint32_t q : prevSceneTransforms) {
                            const hlslpp::float4x4 step = hlslpp::mul(inverseCur, hlslpp::float4x4(prevData.worldTransforms[q]));
                            uint32_t count = 0;
                            for (uint32_t m : sceneTransforms) {
                                count += (placeMiss(step, m) < StepTolerance) ? 1 : 0;
                            }

                            if (count > placeCount) {
                                placeCount = count;
                                bestStep = step;
                            }
                        }
                    }

                    stepByPlace = (placeCount >= 3) && ((placeCount * 2) > sceneCount);
                    agreed = stepByPlace;
                }
            }

            const float MaxJumpRatio = 4.0f;
            const float stepLength = agreed ? float(hlslpp::length(hlslpp::float3(bestStep[3].xyz))) : -1.0f;
            const float prevStepLength = (firstPrevWorkloadMap != nullptr) ? firstPrevWorkloadMap->viewProjections[firstPrevProj.transformsIndex].cameraStep : -1.0f;
            const bool jumped = (prevStepLength < 0.0f) || (stepLength > (prevStepLength * MaxJumpRatio));
            firstCurWorkloadMap.viewProjections[firstCurProj.transformsIndex].cameraStep = stepLength;
            float stepFromIdentity = 0.0f;
            for (int r = 0; r < 4; r++) {
                stepFromIdentity = std::max(stepFromIdentity, float(hlslpp::length(bestStep[r] - Identity[r])));
            }

            const bool stepMoves = stepByPlace ? (stepFromIdentity >= (StepTolerance * 0.1f)) : (agreed && (stepMiss(Identity, bestIndex) >= (StepTolerance * 0.1f)));
            if (agreed && !jumped && stepMoves) {
                // Drawn as the transform whose step it takes is, from its own pair of matrices; with a step found by place,
                // as a transform paired with its own matrix moved back by the step.
                for (uint32_t m : sceneTransforms) {
                    GameFrameMap::TransformMap &transformMap = firstCurWorkloadMap.transforms[m];
                    if (transformMap.mapped) {
                        continue;
                    }

                    const hlslpp::float4x4 cur = curData.worldTransforms[m];
                    const hlslpp::float4x4 moved = hlslpp::mul(cur, bestStep);
                    const TransformGroup &group = curData.transformGroups[curData.worldTransformGroups[m]];
                    if (stepByPlace) {
                        // Moving at the step already, so the step itself reads as no jump.
                        transformMap.rigidBody = RigidBody();
                        transformMap.rigidBody.linearVelocity = cur[3].xyz - moved[3].xyz;
                        transformMap.rigidBody.updateLinear(moved, cur, group.positionInterpolation);
                        transformMap.rigidBody.updateAngular(moved, cur, group.rotationInterpolation, group.scaleInterpolation, group.skewInterpolation);
                        transformMap.rigidBody.updatePerspective(moved, cur, group.perspectiveInterpolation);
                    }
                    else {
                        transformMap.rigidBody = firstCurWorkloadMap.transforms[bestIndex].rigidBody;
                    }

                    transformMap.rigidBody.linearVelocity = cur[3].xyz - moved[3].xyz;
                    transformMap.rigidBody.updateDecomposition(moved, group.decompose);
                    transformMap.rigidBody.updateDecomposition(cur, group.decompose);
                    transformMap.movedPrev = moved;
                    transformMap.moved = true;
                }
            }
        }
#endif

        if (!modifiedBuffers.empty()) {
            workloadsModified[firstCurProjIndices.workloadIndex].merge(modifiedBuffers);
        }

        // Check for tile matches.
        for (const IndexPair &indices : tileCheckSet) {
            if (firstCurWorkloadMap.tiles[indices.first].mapped) {
                continue;
            }

            if (firstCurWorkloadMap.prevTilesMapped[indices.second]) {
                continue;
            }

            // Check for tile compatibility.
            const interop::RDPTile &curTile = firstCurWorkload.drawData.rdpTiles[indices.first];
            const interop::RDPTile &prevTile = firstPrevWorkload.drawData.rdpTiles[indices.second];
            if ((curTile.fmt != prevTile.fmt) ||
                (curTile.siz != prevTile.siz) ||
                (curTile.stride != prevTile.stride) ||
                (curTile.masks != prevTile.masks) ||
                (curTile.maskt != prevTile.maskt) ||
                (curTile.shifts != prevTile.shifts) ||
                (curTile.shiftt != prevTile.shiftt) ||
                (curTile.cms != prevTile.cms) ||
                (curTile.cmt != prevTile.cmt))
            {
                continue;
            }

            GameFrameMap::TileMap &curTileMap = firstCurWorkloadMap.tiles[indices.first];
            if (firstPrevWorkloadMap != nullptr) {
                const GameFrameMap::TileMap &prevTileMap = firstPrevWorkloadMap->tiles[indices.second];
                curTileMap = prevTileMap;
            }
            
            auto modulo = [](int a, int b) {
                if (b != 0) {
                    int r = a % b;
                    return r < 0 ? r + b : r;
                }
                else {
                    return a;
                }
            };

            const float deltaUls = curTile.uls - prevTile.uls;
            const float deltaUlt = curTile.ult - prevTile.ult;
            const float deltaLrs = curTile.lrs - prevTile.lrs;
            const float deltaLrt = curTile.lrt - prevTile.lrt;
            const bool tileScrolled = (deltaUls != 0.0f) || (deltaUlt != 0.0f) || (deltaLrs != 0.0f) || (deltaLrt != 0.0f);
            const int integerUls = std::lround(curTile.uls);
            const int integerUlt = std::lround(curTile.ult);
            const int integerLrs = std::lround(curTile.lrs);
            const int integerLrt = std::lround(curTile.lrt);
            const int expectedUls = std::lround(prevTile.uls + curTileMap.deltaUls);
            const int expectedUlt = std::lround(prevTile.ult + curTileMap.deltaUlt);
            const int expectedLrs = std::lround(prevTile.lrs + curTileMap.deltaLrs);
            const int expectedLrt = std::lround(prevTile.lrt + curTileMap.deltaLrt);
            const bool wrappedUls = (curTile.cms == G_TX_WRAP) && (modulo(integerUls, curTile.masks * 4) == modulo(expectedUls, curTile.masks * 4));
            const bool wrappedUlt = (curTile.cmt == G_TX_WRAP) && (modulo(integerUlt, curTile.maskt * 4) == modulo(expectedUlt, curTile.maskt * 4));
            const bool wrappedLrs = (curTile.cms == G_TX_WRAP) && (modulo(integerLrs, curTile.masks * 4) == modulo(expectedLrs, curTile.masks * 4));
            const bool wrappedLrt = (curTile.cmt == G_TX_WRAP) && (modulo(integerLrt, curTile.maskt * 4) == modulo(expectedLrt, curTile.maskt * 4));
            const float beforeUls = curTileMap.deltaUls;
            const float beforeUlt = curTileMap.deltaUlt;
            const float beforeLrs = curTileMap.deltaLrs;
            const float beforeLrt = curTileMap.deltaLrt;
            curTileMap.deltaUls = wrappedUls || (abs(deltaUls) >= curTile.masks * 2) ? curTileMap.deltaUls : deltaUls;
            curTileMap.deltaUlt = wrappedUlt || (abs(deltaUlt) >= curTile.maskt * 2) ? curTileMap.deltaUlt : deltaUlt;
            curTileMap.deltaLrs = wrappedLrs || (abs(deltaLrs) >= curTile.masks * 2) ? curTileMap.deltaLrs : deltaLrs;
            curTileMap.deltaLrt = wrappedLrt || (abs(deltaLrt) >= curTile.maskt * 2) ? curTileMap.deltaLrt : deltaLrt;

            // A scroll is placed between frames only while it is steady, each direction by itself, from this frame's
            // own start. Drawn from where the last frame's scroll said the tile was, a texture that jumps once (a
            // picture stepping to its next cell) slid there a frame late, a slow scroll that moves every other frame
            // slid back on the frames it rested, and one that changed speed started each frame in the wrong place.
            // A direction that scrolls the same way as the last frame did, 0.4 to 2.5 times as far, is placed; the
            // last frame's amount stands in for this one's only across a wrap, where this one's can't be read. Any
            // other is drawn where the game put it. S and T are judged apart, so a drift in one doesn't stop the
            // other's flow.
            auto steady = [](float now, float before) {
                if ((before == 0.0f) || (now == 0.0f) || ((now < 0.0f) != (before < 0.0f))) {
                    return false;
                }

                const float ratio = now / before;
                return (ratio >= 0.4f) && (ratio <= 2.5f);
            };

            // A tile's two edges move together in every case seen: an edge that stands while the other flows is
            // allowed, one that does anything else is not.
            auto placed = [&](float nowA, float beforeA, float nowB, float beforeB) {
                const bool a = steady(nowA, beforeA);
                const bool b = steady(nowB, beforeB);
                const bool aStill = (nowA == 0.0f) && (beforeA == 0.0f);
                const bool bStill = (nowB == 0.0f) && (beforeB == 0.0f);
                return (a || b) && (a || aStill) && (b || bStill);
            };

            const bool placeS = placed(curTileMap.deltaUls, beforeUls, curTileMap.deltaLrs, beforeLrs);
            const bool placeT = placed(curTileMap.deltaUlt, beforeUlt, curTileMap.deltaLrt, beforeLrt);
            curTileMap.prevUls = placeS ? (curTile.uls - curTileMap.deltaUls) : curTile.uls;
            curTileMap.prevLrs = placeS ? (curTile.lrs - curTileMap.deltaLrs) : curTile.lrs;
            curTileMap.prevUlt = placeT ? (curTile.ult - curTileMap.deltaUlt) : curTile.ult;
            curTileMap.prevLrt = placeT ? (curTile.lrt - curTileMap.deltaLrt) : curTile.lrt;
            curTileMap.curUls = curTile.uls;
            curTileMap.curUlt = curTile.ult;
            curTileMap.curLrs = curTile.lrs;
            curTileMap.curLrt = curTile.lrt;

            // A slow scroll (a quarter texel every few frames, on two frames of three, or 1, 2 and 4 quarters by
            // turns) isn't steady above, so it was drawn where the game put it, a step at a time, or placed on some
            // frames and not others, which a magnified texture shows as a stutter. An edge that stepped the same way
            // at least twice in its last 16 frames and never more than a texel moves on every frame at the rate it
            // moved at over about its last 32, steered a quarter of the way each frame toward half its largest step
            // behind the game's place, which follows a scroll that speeds up: each frame starting where the last one
            // ended, never ahead of the game's own place, so a scroll that stops comes to rest where the game put
            // it, and never further behind it than two steps and a frame's move. One that steps further, turns back
            // or jumps starts over, drawn as above. A step across a masked tile's wrap is the step it took inside
            // the tile.
            const float curValues[4] = { curTile.uls, curTile.ult, curTile.lrs, curTile.lrt };
            const float rawDeltas[4] = { deltaUls, deltaUlt, deltaLrs, deltaLrt };
            const int wrapPeriods[4] = {
                (curTile.cms == G_TX_WRAP) ? curTile.masks * 4 : 0, (curTile.cmt == G_TX_WRAP) ? curTile.maskt * 4 : 0,
                (curTile.cms == G_TX_WRAP) ? curTile.masks * 4 : 0, (curTile.cmt == G_TX_WRAP) ? curTile.maskt * 4 : 0
            };

            float slowFrom[4];
            float slowTo[4];
            bool slowMoving[4];
            bool slowStanding[4];
            for (uint32_t e = 0; e < 4; e++) {
                float step = rawDeltas[e];
                const int period = wrapPeriods[e];
                if ((period > 0) && (fabsf(step) >= float(period / 2))) {
                    const int inside = modulo(std::lround(step), period);
                    step = float((inside > (period / 2)) ? (inside - period) : inside);
                }

                float &moved = curTileMap.slowMoved[e];
                float &largest = curTileMap.slowLargest[e];
                float &behind = curTileMap.slowBehind[e];
                uint16_t &frames = curTileMap.slowFrames[e];
                uint16_t &steps = curTileMap.slowSteps[e];
                const bool turned = (step != 0.0f) && (moved != 0.0f) && ((step < 0.0f) != (moved < 0.0f));
                const bool leapt = (fabsf(step) > 4.0f);
                if (turned || leapt) {
                    moved = 0.0f;
                    largest = 0.0f;
                    behind = 0.0f;
                    frames = 0;
                    steps = 0;
                }

                if (!leapt) {
                    moved += step;
                    largest = std::max(largest, fabsf(step));
                    steps = uint16_t((steps << 1) | ((step != 0.0f) ? 1 : 0));
                    frames++;
                    if (frames >= 32) {
                        frames /= 2;
                        moved /= 2.0f;
                    }
                }

                const uint32_t window = std::min(uint32_t(frames), 16U);
                const uint32_t windowMask = (1U << window) - 1;
                const uint32_t recent = steps & windowMask;
                uint32_t stepCount = 0;
                for (uint32_t r = recent; r != 0; r &= (r - 1)) {
                    stepCount++;
                }

                slowMoving[e] = (frames >= 4) && (stepCount >= 2) && (moved != 0.0f);
                slowStanding[e] = (moved == 0.0f) && (rawDeltas[e] == 0.0f);
                if (slowMoving[e]) {
                    const float rate = moved / float(frames);
                    const float direction = (rate < 0.0f) ? -1.0f : 1.0f;
                    const float band = (largest * 2.0f) + fabsf(rate);
                    const float behindStart = std::clamp(direction * (behind + step), 0.0f, band);
                    const float move = std::max(fabsf(rate) + (behindStart - (largest * 0.5f)) * 0.25f, 0.0f);
                    const float behindEnd = std::clamp(behindStart - move, 0.0f, band);
                    behind = direction * behindEnd;
                    slowFrom[e] = curValues[e] - direction * behindStart;
                    slowTo[e] = curValues[e] - direction * behindEnd;
                }
                else {
                    behind = 0.0f;
                    slowFrom[e] = curValues[e];
                    slowTo[e] = curValues[e];
                }
            }

            // Both edges of a direction scroll together, or one stands while the other scrolls, as above.
            auto slowDirection = [&](uint32_t a, uint32_t b) {
                return (slowMoving[a] || slowMoving[b]) && (slowMoving[a] || slowStanding[a]) && (slowMoving[b] || slowStanding[b]);
            };

            const bool slowS = slowDirection(0, 2);
            const bool slowT = slowDirection(1, 3);
            if (slowS) {
                curTileMap.prevUls = slowFrom[0];
                curTileMap.curUls = slowTo[0];
                curTileMap.prevLrs = slowFrom[2];
                curTileMap.curLrs = slowTo[2];
            }

            if (slowT) {
                curTileMap.prevUlt = slowFrom[1];
                curTileMap.curUlt = slowTo[1];
                curTileMap.prevLrt = slowFrom[3];
                curTileMap.curLrt = slowTo[3];
            }

            curTileMap.mapped = true;
            firstCurWorkloadMap.prevTilesMapped[indices.second] = true;
            tileInterpolationUsed = tileInterpolationUsed || tileScrolled || slowS || slowT;
        }

        // Check for look at matches.
        for (const IndexPair &indices : lookAtCheckSet) {
            if (firstCurWorkloadMap.lookAt[indices.first].mapped) {
                continue;
            }

            if (firstCurWorkloadMap.prevLookAtMapped[indices.second]) {
                continue;
            }

            GameFrameMap::LookAtMap &curLookAtMap = firstCurWorkloadMap.lookAt[indices.first];
            if (firstPrevWorkloadMap != nullptr) {
                const GameFrameMap::LookAtMap &prevLookAtMap = firstPrevWorkloadMap->lookAt[indices.second];
                curLookAtMap = prevLookAtMap;
            }

            const interop::RSPLookAt &curLookAt = firstCurWorkload.drawData.rspLookAt[indices.first];
            const interop::RSPLookAt &prevLookAt = firstPrevWorkload.drawData.rspLookAt[indices.second];
            bool lookAtMoved = true;
            curLookAtMap.mapped = true;
            curLookAtMap.deltaX = hlslpp::float3(curLookAt.x) - hlslpp::float3(prevLookAt.x);
            curLookAtMap.deltaY = hlslpp::float3(curLookAt.y) - hlslpp::float3(prevLookAt.y);
            firstCurWorkloadMap.prevLookAtMapped[indices.second] = true;
            lookAtInterpolationUsed = lookAtInterpolationUsed || lookAtMoved;
        }
    }

    void GameFrame::matchTransform(Workload &curWorkload, const Workload &prevWorkload, GameFrameMap::WorkloadMap &curWorkloadMap, const GameFrameMap::WorkloadMap *prevWorkloadMap, uint32_t curTransformIndex, uint32_t prevTransformIndex, ModifiedBuffers &modifiedBuffers) {
        GameFrameMap::TransformMap &curTransformMap = curWorkloadMap.transforms[curTransformIndex];
        if (prevWorkloadMap != nullptr) {
            curTransformMap.rigidBody = prevWorkloadMap->transforms[prevTransformIndex].rigidBody;
        }

        const hlslpp::float4x4 &curTransform = curWorkload.drawData.worldTransforms[curTransformIndex];
        const hlslpp::float4x4 &prevTransform = prevWorkload.drawData.worldTransforms[prevTransformIndex];
        const uint32_t curGroupIndex = curWorkload.drawData.worldTransformGroups[curTransformIndex];
        const TransformGroup &curGroup = curWorkload.drawData.transformGroups[curGroupIndex];
        curTransformMap.rigidBody.updateLinear(prevTransform, curTransform, curGroup.positionInterpolation);
        curTransformMap.rigidBody.updateAngular(prevTransform, curTransform, curGroup.rotationInterpolation, curGroup.scaleInterpolation, curGroup.skewInterpolation);
        curTransformMap.rigidBody.updatePerspective(prevTransform, curTransform, curGroup.perspectiveInterpolation);
        curTransformMap.rigidBody.updateDecomposition(curTransform, curGroup.decompose);
        curTransformMap.prevTransformIndex = prevTransformIndex;
        curTransformMap.mapped = true;
        curWorkloadMap.prevTransformsMapped[prevTransformIndex] = true;

#if RT64_SKIP_PLACE_SWAPS
        // Whether its vertices held still, for the pairs of the next frame (above).
        {
            const uint32_t vertexIndex = curWorkload.drawData.worldTransformVertexIndices[curTransformIndex];
            const uint32_t vertexCount = curWorkload.drawData.worldTransformVertexCount(curTransformIndex);
            const uint32_t prevIndex = prevWorkload.drawData.worldTransformVertexIndices[prevTransformIndex];
            const uint32_t prevCount = prevWorkload.drawData.worldTransformVertexCount(prevTransformIndex);
            curTransformMap.verticesStill = (vertexCount == prevCount) && ((vertexCount == 0) ||
                (memcmp(&curWorkload.drawData.posFloats[vertexIndex * 3], &prevWorkload.drawData.posFloats[prevIndex * 3], vertexCount * 3 * sizeof(float)) == 0));
        }
#endif

        uint64_t curVertexHash = 0;
        uint64_t prevVertexHash = 0;
        uint32_t curVertexIndex = curWorkload.drawData.worldTransformVertexIndices[curTransformIndex];
        uint32_t curVertexCount = curWorkload.drawData.worldTransformVertexCount(curTransformIndex);
        uint32_t prevVertexIndex = prevWorkload.drawData.worldTransformVertexIndices[prevTransformIndex];
        uint32_t prevVertexCount = prevWorkload.drawData.worldTransformVertexCount(prevTransformIndex);
        if (((curGroup.vertexInterpolation != G_EX_COMPONENT_SKIP) || (curGroup.texcoordInterpolation == G_EX_COMPONENT_AUTO)) && (curVertexCount == prevVertexCount)) {
            const std::vector<float> &curPosFloats = curWorkload.drawData.posFloats;
            const std::vector<float> &prevPosFloats = prevWorkload.drawData.posFloats;
            std::vector<float> &curVelFloats = curWorkload.drawData.velFloats;
            curVertexHash = XXH3_64bits(&curPosFloats[curVertexIndex * 3], curVertexCount * 3 * sizeof(float));
            prevVertexHash = XXH3_64bits(&prevPosFloats[prevVertexIndex * 3], prevVertexCount * 3 * sizeof(float));

            if ((curGroup.vertexInterpolation != G_EX_COMPONENT_SKIP) && (curVertexHash != prevVertexHash)) {
                const float *curPosFloatsRef = &curPosFloats[curVertexIndex * 3];
                const float *prevPosFloatsRef = &prevPosFloats[prevVertexIndex * 3];
                float *curVelFloatsRef = &curVelFloats[curVertexIndex * 3];
                for (uint32_t i = 0; i < curVertexCount; i++) {
                    for (uint32_t j = 0; j < 3; j++) {
                        curVelFloatsRef[i * 3 + j] = (curPosFloatsRef[i * 3 + j] - prevPosFloatsRef[i * 3 + j]);
                    }
                }

                modifiedBuffers.positionVelocity = true;
            }
        }

        if ((curGroup.texcoordInterpolation != G_EX_COMPONENT_SKIP) && (curVertexCount == prevVertexCount)) {
            const std::vector<float> &curTcFloats = curWorkload.drawData.tcFloats;
            const std::vector<float> &prevTcFloats = prevWorkload.drawData.tcFloats;
            std::vector<float> &curVelFloats = curWorkload.drawData.tcVelFloats;
            const hlslpp::float2 WrappingModulo = curWorkload.extended.texcoordWrapPoint;
            const hlslpp::float2 WrappingModuloHalf = WrappingModulo / 2.0f;
            uint64_t curTcHash = XXH3_64bits(&curTcFloats[curVertexIndex * 2], curVertexCount * 2 * sizeof(float));
            uint64_t prevTcHash = XXH3_64bits(&prevTcFloats[prevVertexIndex * 2], prevVertexCount * 2 * sizeof(float));
            if (((curGroup.texcoordInterpolation != G_EX_COMPONENT_AUTO) || (curVertexHash == prevVertexHash)) && (curTcHash != prevTcHash)) {
                const float *curTcFloatsRef = &curTcFloats[curVertexIndex * 2];
                const float *prevTcFloatsRef = &prevTcFloats[prevVertexIndex * 2];
                float *curVelFloatsRef = &curVelFloats[curVertexIndex * 2];
                for (uint32_t i = 0; i < curVertexCount; i++) {
                    curVelFloatsRef[i * 2 + 0] = (curTcFloatsRef[i * 2 + 0] - prevTcFloatsRef[i * 2 + 0]);
                    curVelFloatsRef[i * 2 + 1] = (curTcFloatsRef[i * 2 + 1] - prevTcFloatsRef[i * 2 + 1]);

                    if (fabsf(curVelFloatsRef[i * 2]) > WrappingModuloHalf[0]) {
                        curVelFloatsRef[i * 2] -= lround(curVelFloatsRef[i * 2] / WrappingModulo[0]) * WrappingModulo[0];
                    }

                    if (fabsf(curVelFloatsRef[i * 2 + 1]) > WrappingModuloHalf[1]) {
                        curVelFloatsRef[i * 2 + 1] -= lround(curVelFloatsRef[i * 2 + 1] / WrappingModulo[1]) * WrappingModulo[1];
                    }
                }
            }

            modifiedBuffers.texcoordVelocity = true;
        }

        // Vertices the game's CPU moves itself under a matrix it keeps (Rayman 2's menu cursor, a butterfly whose eye
        // and body it places anew every frame) moved only on the game's own frames, while what moves by its matrix
        // moved on every frame drawn. A game that says nothing of them (no matrix ID, so no vertex interpolation of its
        // choosing) has them moved between frames too, from where the frame before drew them, when they are the same
        // thing moving (verticesMoveAsOne). In a block of its own after the extended GBI's interpolation and the texture
        // coordinates', whose lines a game fork may change in its own patches.
        const bool autoVertices = (curGroup.matrixId == G_EX_ID_AUTO) && (curGroup.vertexInterpolation == G_EX_COMPONENT_SKIP);
#if RT64_SKIP_PLACE_SWAPS
        bool moveTail = false;
#endif
        if (autoVertices && (curVertexCount > 0) && (curVertexCount == prevVertexCount)) {
            const std::vector<float> &curPosFloats = curWorkload.drawData.posFloats;
            const std::vector<float> &prevPosFloats = prevWorkload.drawData.posFloats;
            std::vector<float> &curVelFloats = curWorkload.drawData.velFloats;
            const float *curPosFloatsRef = &curPosFloats[curVertexIndex * 3];
            const float *prevPosFloatsRef = &prevPosFloats[prevVertexIndex * 3];
            if (verticesMoveAsOne(curWorkload.drawData, curVertexIndex, prevWorkload.drawData, prevVertexIndex, curVertexCount)) {
                float *curVelFloatsRef = &curVelFloats[curVertexIndex * 3];
                for (uint32_t i = 0; i < (curVertexCount * 3); i++) {
                    curVelFloatsRef[i] = curPosFloatsRef[i] - prevPosFloatsRef[i];
                }

                modifiedBuffers.positionVelocity = true;
            }
#if RT64_SKIP_PLACE_SWAPS
            else {
                moveTail = true;
            }
#endif
        }

#if RT64_SKIP_PLACE_SWAPS
        // One whose parts came or went keeps what it shares with the frame before's in place, and what comes after the
        // last vertex they share is moved if it moved as one: the arrow of Turok's map, which the CPU turns against the
        // matrix that turns the lines, would else step on the game's own frames as the lines turn on every one drawn.
        moveTail = moveTail || (autoVertices && (curVertexCount != prevVertexCount));
        uint32_t movedTail = 0;
        if (moveTail && !curTransformMap.verticesStill && keepsMostVertices(curWorkload.drawData, curTransformIndex, prevWorkload.drawData, prevTransformIndex, movedTail) && (movedTail > 0)) {
            const uint32_t curTailIndex = curVertexIndex + curVertexCount - movedTail;
            const uint32_t prevTailIndex = prevVertexIndex + prevVertexCount - movedTail;
            if (verticesMoveAsOne(curWorkload.drawData, curTailIndex, prevWorkload.drawData, prevTailIndex, movedTail)) {
                for (uint32_t i = 0; i < (movedTail * 3); i++) {
                    curWorkload.drawData.velFloats[curTailIndex * 3 + i] = curWorkload.drawData.posFloats[curTailIndex * 3 + i] - prevWorkload.drawData.posFloats[prevTailIndex * 3 + i];
                }

                modifiedBuffers.positionVelocity = true;
            }
        }
#endif
    }
    
    void GameFrame::buildCallHashMap(uint32_t sceneProjIndex, const Workload &workload, const Projection &proj, std::vector<std::pair<uint64_t, GameCallMap>> &hashMap) const {
        for (uint32_t c = 0; c < proj.gameCallCount; c++) {
            const GameCall &call = proj.gameCalls[c];
            uint32_t matrixIdHash = 0;
            bool doTransformMatching = false;
            bool doTileInterpolation = false;
            bool doTileMatching = false;
            for (uint32_t m = call.callDesc.minWorldMatrix; m <= call.callDesc.maxWorldMatrix; m++) {
                const uint32_t groupIndex = workload.drawData.worldTransformGroups[m];
                const TransformGroup &group = workload.drawData.transformGroups[groupIndex];
                matrixIdHash = matrixIdHash * 33 ^ group.matrixId;

                const bool usesIdWithAutoOrdering = (group.matrixId != G_EX_ID_AUTO) && (group.matrixId != G_EX_ID_IGNORE) && (group.ordering == G_EX_ORDER_AUTO);
                doTransformMatching = doTransformMatching || (group.matrixId == G_EX_ID_AUTO) || usesIdWithAutoOrdering;
                doTileInterpolation = doTileInterpolation || (group.tileInterpolation != G_EX_COMPONENT_SKIP);
                doTileMatching = doTileMatching || (group.tileInterpolation == G_EX_COMPONENT_AUTO);
            }

            hashMap.emplace_back(hashFromCall(call, matrixIdHash), GameCallMap{ sceneProjIndex, c, doTransformMatching, doTileInterpolation, doTileMatching });
        }
    }

    void GameFrame::buildTransformIdMap(const Workload &workload, std::multimap<uint32_t, uint32_t> &idMap, std::vector<uint32_t> &ignoredIdVector) const {
        idMap.clear();
        ignoredIdVector.clear();

        uint32_t transformCount = uint32_t(workload.drawData.worldTransformGroups.size());
        for (uint32_t i = 0; i < transformCount; i++) {
            const uint32_t groupIndex = workload.drawData.worldTransformGroups[i];
            const TransformGroup &group = workload.drawData.transformGroups[groupIndex];
            if (group.matrixId == G_EX_ID_AUTO) {
                continue;
            }
            else if (group.matrixId == G_EX_ID_IGNORE) {
                ignoredIdVector.emplace_back(i);
            }
            else if (group.ordering == G_EX_ORDER_LINEAR) {
                idMap.emplace(group.matrixId, i);
            }
        }
    }

    uint64_t GameFrame::hashFromCall(const GameCall &call, uint32_t matrixIdHash) const {
        struct CallMatchKey {
            interop::ColorCombiner colorCombiner;
            interop::OtherMode otherMode;
            uint32_t geometryMode;
            uint32_t triangleCount;
            uint32_t matrixIdHash;
        };

        CallMatchKey key;
        key.colorCombiner = call.callDesc.colorCombiner;
        key.otherMode = call.callDesc.otherMode;
        key.geometryMode = call.callDesc.geometryMode;
        key.triangleCount = call.callDesc.triangleCount;
        key.matrixIdHash = matrixIdHash;
        return XXH3_64bits(&key, sizeof(CallMatchKey));
    }

    bool GameFrame::isDebuggerCameraEnabled(const WorkloadQueue &workloadQueue) {
        for (uint32_t w : workloads) {
            if (workloadQueue.workloads[w].debuggerCamera.enabled) {
                return true;
            }
        }

        return false;
    }

    /*
    void resetTransformMap(GameTransformMap &transformMap, const GameFrame &gameFrame) {
        transformMap.fbPairs.resize(gameFrame.fbPairCount);
        for (uint32_t f = 0; f < gameFrame.fbPairCount; f++) {
            const auto &gameFbPair = gameFrame.fbPairs[f];
            auto &mapFbPair = transformMap.fbPairs[f];
            mapFbPair.projections.resize(gameFbPair.projectionCount, { });
            for (uint32_t p = 0; p < gameFbPair.projectionCount; p++) {
                mapFbPair.projections[p].drawCalls.clear();
                mapFbPair.projections[p].drawCalls.resize(gameFbPair.projections[p].drawCallCount, { });
                mapFbPair.projections[p].transformCallMap.clear();
            }

            mapFbPair.prevFbPairIndex = 0;
            mapFbPair.mapped = false;
        }

        transformMap.transforms.clear();
        transformMap.transforms.resize(gameFrame.drawData.worldTransforms.size(), { });
    }

    void makeTransformCallMap(GameProjection &gameProj, std::multimap<uint32_t, uint32_t> &callMap) {
        for (uint32_t d = 0; d < gameProj.drawCallCount; d++) {
            const auto &curCall = gameProj.drawCalls[d];
            const uint32_t startIndex = std::max(curCall.callDesc.minWorldMatrix, static_cast<uint16_t>(1));
            for (uint32_t t = startIndex; t <= curCall.callDesc.maxWorldMatrix; t++) {
                callMap.emplace(t, d);
            }
        }
    }

    void GameFrame::matchPreviousFrame(GameFrame &prevFrame, RenderWorker *worker, BufferUploader *bufferUploader) {
        assert(worker != nullptr);
        assert(bufferUploader != nullptr);
        transformMap.submissionFrame = prevFrame.submissionFrame;
        resetTransformMap(transformMap, *this);
        transformMap.mapped = true;

        static std::vector<bool> prevTransformMapped;
        static std::vector<TransformMatchCandidate> matchCandidates;
        bool uploadVelBuffer = false;
        const auto &prevDrawData = prevFrame.drawData;
        prevTransformMapped.clear();
        prevTransformMapped.resize(prevDrawData.worldTransforms.size(), false);
        for (uint32_t f = 0; f < fbPairCount; f++) {
            if (f >= prevFrame.fbPairCount) {
                continue;
            }

            // Check if the framebuffer pairs are actually compatible.
            auto &curFbPair = fbPairs[f];
            auto &prevFbPair = prevFrame.fbPairs[f];
            if ((curFbPair.colorImage.width != prevFbPair.colorImage.width) || (curFbPair.colorImage.fmt != prevFbPair.colorImage.fmt) || (curFbPair.colorImage.siz != prevFbPair.colorImage.siz)) {
                continue;
            }

            auto &fbPairMap = transformMap.fbPairs[f];
            fbPairMap.mapped = true;
            fbPairMap.prevFbPairIndex = f;

            for (uint32_t p = 0; p < curFbPair.projectionCount; p++) {
                if (p >= prevFbPair.projectionCount) {
                    continue;
                }

                // Check if the projections are actually compatible.
                auto &curProj = curFbPair.projections[p];
                auto &prevProj = prevFbPair.projections[p];
                if (curProj.type != prevProj.type) {
                    continue;
                }

                // TODO: Support more than just perspective projections.
                if (curProj.type != GameProjection::Type::Perspective) {
                    continue;
                }

                auto &projMap = fbPairMap.projections[p];
                auto &callMap = projMap.transformCallMap;
                projMap.mapped = true;
                projMap.prevProjectionIndex = p;
                makeTransformCallMap(curProj, callMap);

                // Make a map for the previous frame if it's empty.
                auto &prevFbMap = prevFrame.transformMap.fbPairs[fbPairMap.prevFbPairIndex];
                auto &prevCallMap = prevFbMap.projections[projMap.prevProjectionIndex].transformCallMap;
                if (prevCallMap.empty()) {
                    makeTransformCallMap(prevProj, prevCallMap);
                }

                // Find all candidates for all transforms.
                // TODO: This double loop explodes in complexity. Consider building a lookup table based on the
                // compatibility of the calls to reduce the iteration time drastically. These could be combiner
                // and other mode flags.
                matchCandidates.clear();
                const hlslpp::float4x4 &curViewProj = drawData.viewProjTransforms[curProj.transformsIndex];
                const hlslpp::float4x4 &prevViewProj = drawData.viewProjTransforms[prevProj.transformsIndex];
                for (auto curIt = callMap.begin(); curIt != callMap.end();) {
                    const uint32_t curTransform = curIt->first;
                    if (!transformMap.transforms[curTransform].mapped) {
                        const auto &curMatrix = drawData.worldTransforms[curTransform];
                        for (auto prevIt = prevCallMap.begin(); prevIt != prevCallMap.end();) {
                            const uint32_t prevTransform = prevIt->first;
                            if (!prevTransformMapped[prevTransform]) {
                                const auto prevMatrix = prevDrawData.worldTransforms[prevTransform];
                                if (isCallCompatible(curProj.drawCalls[curIt->second], drawData, prevProj.drawCalls[prevIt->second], prevDrawData)) {
                                    const TransformMatchResult matchResult = computeTransformMatch(curMatrix, curViewProj, prevMatrix, prevViewProj, prevFrame.transformMap.transforms[prevTransform].rigidBody);
                                    if (matchResult.valid) {
                                        matchCandidates.push_back({ curTransform, prevTransform, matchResult.computeDifference() });
                                    }
                                }
                            }

                            do { ++prevIt; } while (prevIt != prevCallMap.end() && (prevTransform == prevIt->first));
                        }
                    }

                    do { ++curIt; } while (curIt != callMap.end() && (curTransform == curIt->first));
                }

                // Sort all the candidates and assign them.
                std::stable_sort(matchCandidates.begin(), matchCandidates.end());
                for (const TransformMatchCandidate candidate : matchCandidates) {
                    if (transformMap.transforms[candidate.curTransformIndex].mapped) {
                        continue;
                    }

                    if (prevTransformMapped[candidate.prevTransformIndex]) {
                        continue;
                    }

                    auto &curTransformMap = transformMap.transforms[candidate.curTransformIndex];
                    const hlslpp::float4x4 &prevMatrix = prevDrawData.worldTransforms[candidate.prevTransformIndex];
                    const hlslpp::float4x4 &curMatrix = drawData.worldTransforms[candidate.curTransformIndex];
                    curTransformMap.rigidBody = prevFrame.transformMap.transforms[candidate.prevTransformIndex].rigidBody;
                    curTransformMap.rigidBody.updateLinear(prevMatrix, curMatrix);
                    curTransformMap.rigidBody.updateAngular(prevMatrix, curMatrix);
                    curTransformMap.rigidBody.updateDecomposition(curMatrix);
                    curTransformMap.prevTransformIndex = candidate.prevTransformIndex;
                    curTransformMap.mapped = true;
                    prevTransformMapped[candidate.prevTransformIndex] = true;

                    const auto prevRange = prevCallMap.equal_range(candidate.prevTransformIndex);
                    const auto curRange = callMap.equal_range(candidate.curTransformIndex);
                    auto prevRangeIt = prevRange.first;
                    auto curRangeIt = curRange.first;
                    while ((prevRangeIt != prevRange.second) && (curRangeIt != curRange.second)) {
                        // Check if any material defined a custom match callback for this call.
                        GameDrawCall *curCall = &curProj.drawCalls[curRangeIt->second];
                        GameDrawCall *prevCall = &prevProj.drawCalls[prevRangeIt->second];
                        if (curCall->lerpDesc.matchCallback != nullptr) {
                            curCall->lerpDesc.matchCallback(this, curCall, &prevFrame, prevCall);
                        }

                        // Check if the mesh positions are different and compute the velocity buffer if required.
                        // TODO: Compute the velocity buffer and compute the hash some way.
                        const bool meshHashDifference = false;
                        uploadVelBuffer = uploadVelBuffer || meshHashDifference;

                        // Check if the texture hashes are different to mark it as an animated texture material.
                        bool tmemHashDifference = false;
                        if (curCall->callDesc.tileCount == prevCall->callDesc.tileCount) {
                            const uint32_t curTileBase = curCall->callDesc.tileIndex;
                            const uint32_t prevTileBase = prevCall->callDesc.tileIndex;
                            for (uint32_t t = 0; t < curCall->callDesc.tileCount && !tmemHashDifference; t++) {
                                const auto &curTile = drawData.callTiles[curTileBase + t];
                                const auto &prevTile = prevDrawData.callTiles[prevTileBase + t];
                                tmemHashDifference = (curTile.tmemHashOrID != prevTile.tmemHashOrID);
                            }
                        }

                        // TODO: Reimplement.
                        //curCall->materialDesc.lockMask = tmemHashDifference ? 1.0f : 0.0f;

                        auto &drawCall = projMap.drawCalls[curRangeIt->second];
                        drawCall.prevCallIndex = prevRangeIt->second;
                        drawCall.mapped = true;
                        prevRangeIt++;
                        curRangeIt++;
                    }
                }
            }
        }
    }
    */
};