//
// RT64
//

#pragma once

#include <array>
#include <chrono>

#include "common/rt64_enhancement_configuration.h"
#include "common/rt64_profiling_timer.h"
#include "common/rt64_user_configuration.h"
#include "render/rt64_framebuffer_renderer.h"
#include "render/rt64_projection_processor.h"
#include "render/rt64_raster_shader_cache.h"
#include "render/rt64_tile_processor.h"
#include "render/rt64_look_at_processor.h"
#include "render/rt64_transform_processor.h"

#include "rt64_shared_queue_resources.h"
#include "rt64_workload.h"

#if RT_ENABLED
#   include "render/rt64_raytracing_shader_cache.h"
#endif

#if RT64_GAME_FRAME_WORKLOADS
// A game frame of several workloads is drawn once it has ended, and the one before it stays out of the writer's reach
// until then (WorkloadQueue::renderThreadLoop): the queue holds the frame before, the frame and the game's next one.
// A game can draw a frame in several, as Jet Force Gemini draws each of its frames in two (its shadows, then the
// frame) and Mario Party in up to 17 (an RSP task for each microcode it draws with, and empty ones: a 4-player
// minigame's field in boxes). A frame that doesn't fit ends where the queue is full and is drawn in parts, the frames
// between the game's showing the first part alone: with 16, Mario Party's board flickered without its characters, HUD
// and text now and then, and with 32 a minigame of 16 workloads a frame, which fit beside the frame before only 15 of
// them, lost its last now and then, and with it the PAUSE window. With too few for the next one too the game waits for
// every interpolated frame to be presented: its frames take longer, its rate falls and the interpolated frames grow,
// down to a rate of one or two a second and a color target for each of hundreds of display frames. Each workload keeps
// the buffers its biggest draws took, so a game of one workload a frame holds that many frames' vertices: a game whose
// frames need fewer sets WORKLOAD_QUEUE_SIZE itself, PUBLIC on the rt64 target so that everything including this
// header agrees.
#   ifndef WORKLOAD_QUEUE_SIZE
#       define WORKLOAD_QUEUE_SIZE 64
#   endif
#elif !defined(WORKLOAD_QUEUE_SIZE)
#   define WORKLOAD_QUEUE_SIZE 4
#endif

namespace RT64 {
    struct PresentQueue;

#if RT64_GAME_FRAME_WORKLOADS
    // How long a game frame with fewer workloads that draw than the one before is held back from ending at a wait
    // (WorkloadQueue::endedGameFrame()), at most. A held frame ends at its own present or the next frame's start, so
    // this bounds only one with neither, the last before a game stops drawing: the rest of a frame comes when the
    // game's threads get to it, and on a busy host Mario Party's came up to 260 ms after a present began to wait.
    constexpr std::chrono::milliseconds HeldFrameLimit(300);

    // How many game frames in a row a game must have ended with a workload that draws nothing, right after its last that
    // draws the framebuffer the VI shows, before such a workload ends its frames that end once drawn
    // (WorkloadQueue::endedGameFrame(), emptyEndedFrames).
    constexpr uint32_t EmptyEndedFrames = 8;

    // How many times a game known to end its frames so may do otherwise, with no EmptyEndedFrames in a row between, before
    // it no longer counts as one (endsFramesEmpty): it does once or twice at a change of scene.
    constexpr uint32_t EmptyEndedMisses = 3;

    // Why a game frame ended (WorkloadQueue::endedGameFrame()), as RT64_FRAME_LOG prints it.
    enum class GameFrameEnd {
        Present,
        NextFrame,
        Wait,
        HeldLimit,
        QueueFull,
        Paused,
        Drawn,
        Ended
    };
#endif

#if defined(__EMSCRIPTEN__)
    // How many color targets a page's interpolated frames take turns in (WorkloadQueue::renderThreadLoop): 8 hold every
    // interpolated frame of a 7.5 fps game at 60 Hz, and ?uncapped's 360 Hz presents as many with any number.
    constexpr uint32_t InterpolatedTargetSlots = 8;

    // How long an interpolated frame waits at most for a list of the game's in its full sync (SharedQueueResources::
    // listInFullSync), after which its interpolated frames go on meanwhile. A sync's own readbacks take what the list's
    // draws cost the GPU: Mario Tennis' lists, which sync to RAM, took 20-40 ms a list at a 3840x2000 canvas and 100-150
    // in its heaviest scenes, capped at 60 Hz too. With 50 ms its match uncapped there played at 19-20 game frames a
    // second on average, since a frame started past the limit held the sync's later readbacks again, against 24 with
    // 200 and 25-26 capped (and 9 without the wait).
    constexpr uint32_t InterpolatedListWaitMs = 200;
#endif

    struct WorkloadQueue {
        struct External {
            RenderDevice *device = nullptr;
            RenderWorker *workloadGraphicsWorker = nullptr;
            BufferUploader *workloadExtrasUploader = nullptr;
            BufferUploader *workloadVelocityUploader = nullptr;
            BufferUploader *workloadTilesUploader = nullptr;
            PresentQueue *presentQueue = nullptr;
            SharedQueueResources *sharedResources = nullptr;
            RasterShaderCache *rasterShaderCache = nullptr;
            TextureCache *textureCache = nullptr;
            const ShaderLibrary *shaderLibrary = nullptr;
            UserConfiguration::GraphicsAPI createdGraphicsAPI = UserConfiguration::GraphicsAPI::OptionCount;
#       if RT_ENABLED
            const RenderTexture *blueNoiseTexture = nullptr;
            RaytracingShaderCache *rtShaderCache = nullptr;
#       endif
        };

        struct WorkloadConfiguration {
            hlslpp::float2 resolutionScale = 1.0f;
            uint32_t downsampleMultiplier = 1;
            bool raytracingEnabled = false;
            float aspectRatioSource = 1.0f;
            float aspectRatioTarget = 1.0f;
            float aspectRatioScale = 1.0f;
            float extAspectRatioTarget = 1.0f;
            uint32_t targetRate = 0;
            bool postBlendNoise = false;
            bool postBlendNoiseNegative = false;
            bool presentsPlanned = false;
        };

        External ext;
        std::array<Workload, WORKLOAD_QUEUE_SIZE> workloads;
        int threadCursor;
        int writeCursor;
        int barrierCursor;
        std::mutex cursorMutex;
        std::condition_variable cursorCondition;
        uint64_t workloadId;
        // The last workload of the frame the workload thread is drawing, from when it starts it. Atomic, not under
        // workloadIdMutex: a present reads it there, and waits on workloadId alone.
        std::atomic<uint64_t> drawingWorkloadId = 0;
        uint64_t lastPresentId;
#   if RT64_GAME_FRAME_WORKLOADS
        // The last presents the game queued, the workload before each and the framebuffer it shows, and the newest
        // workload something waits for (waitForWorkloadId()): where a game frame ends (endedGameFrame()).
        struct QueuedPresent {
            uint64_t workloadId = 0;
            uint32_t fbAddress = 0;
        };

        std::array<QueuedPresent, 8> queuedPresents;
        uint32_t queuedPresentCursor = 0;
        uint64_t waitedWorkloadId = 0;

        // The thread that queues the workloads (advanceToNextWorkload()), and the newest workload it waits for itself: it
        // queues nothing while it waits, so a frame that wait is in can't be held for the rest (endedGameFrame()).
        std::thread::id writerThread;
        uint64_t writerWaitedWorkloadId = 0;

        // How many workloads that draw the last game frame had, and since when a frame with fewer has been held back from
        // ending where a wait came (endedGameFrame()). A frame cut short (lastFrameCut: at a wait, its hold's limit or
        // the full queue) and the frame after it are one game frame drawn in two, and count as one, where both draw to
        // the framebuffer the VI shows that the game frame before didn't (WorkloadQueue::renderThreadLoop).
        uint32_t lastFrameDrawnCount = 0;
        uint32_t lastFrameShownFbAddress = 0;
        uint32_t frameBeforeShownFbAddress = 0;
        bool lastFrameCut = false;

        // Whether the last game frame ended only at the next one's first workload, or as soon as it was drawn
        // (GameFrameEnd::Drawn): a game whose present of a frame comes after its next frame begins, so a frame ends
        // once it has drawn the framebuffer it shows in as many workloads as the frame before (endedGameFrame()).
        bool lastFrameEndedNext = false;
        mutable uint64_t heldWorkloadId = 0;

        // How many game frames in a row, up to EmptyEndedFrames, the game has ended with a workload that draws nothing
        // right after its last that draws the framebuffer the VI shows, before the next frame draws another
        // (WorkloadQueue::renderThreadLoop): such a game's frames that end once drawn end there (endedGameFrame()), once
        // there were EmptyEndedFrames and until it missed EmptyEndedMisses times (endsFramesEmpty, emptyEndedMisses).
        // The framebuffer the VI shows that the last workload that draws it drew, and whether one that draws nothing
        // came after it.
        uint32_t emptyEndedFrames = 0;
        uint32_t emptyEndedMisses = 0;
        bool endsFramesEmpty = false;
        uint32_t lastShownDrawn = 0;
        bool emptyAfterShown = false;
        mutable std::chrono::steady_clock::time_point heldSince;

        // Whether the game is in PresentQueue::advanceToNextPresent() (State::updateScreen()), where it waits while the
        // present queue is full (presentWaiting()).
        std::atomic<bool> presentAdvancing = false;

        // With the environment variable RT64_FRAME_LOG set (a page: opened with ?frame-log), each game frame is printed to
        // stderr as it ends (logGameFrame()), and each present the game queues and each wait for a workload as they come:
        // to tell a frame drawn in parts from a frame matched wrongly against the one before.
        bool frameLog = false;
#   endif
        std::mutex workloadIdMutex;
        std::condition_variable workloadIdCondition;
        std::thread *renderThread = nullptr;
        std::thread *idleThread = nullptr;
        bool idleActive = false;
        std::mutex idleMutex;
        std::condition_variable idleCondition;

        // How many threads are in waitForIdle(). One may be the only thread that queues workloads and presents, so nothing
        // in the workload it waits for may itself wait for another to be queued or presented (renderThreadLoop()).
        std::atomic<uint32_t> idleWaiters = 0;

        std::mutex workerMutex;
        std::mutex threadMutex;
        std::atomic<bool> threadsRunning = false;
        std::atomic<bool> rtEnabled = false;
        std::atomic<bool> ubershadersOnly = false;
        std::atomic<bool> ubershadersVisible = false;
        std::unique_ptr<FramebufferRenderer> framebufferRenderer;
        std::unique_ptr<RenderFramebufferManager> renderFramebufferManager;
        TileProcessor tileProcessor;
        LookAtProcessor lookAtProcessor;
        TransformProcessor transformProcessor;
        ProjectionProcessor projectionProcessor;
        std::unique_ptr<RSPProcessor> rspProcessor;
        std::unique_ptr<VertexProcessor> vertexProcessor;
        std::unique_ptr<RenderTarget> dummyDepthTarget;
#   if RT64_WGSL
        DummyDepthTargets dummyDepthTargets;
#   endif
#   if defined(__EMSCRIPTEN__)
        // present-stats: the game frames since statsStart, and the frames drawn for them (renderThreadLoop()).
        uint32_t statsGameFrames = 0;
        uint32_t statsFramesDrawn = 0;
        Timestamp statsStart;
#   endif
        std::unique_ptr<RenderQueryPool> queryPool;
        FramebufferChangePool scratchFbChangePool;
        ProfilingTimer rendererCPUProfiler = ProfilingTimer(120);
        ProfilingTimer rendererGPUProfiler = ProfilingTimer(120);
        ProfilingTimer matchingProfiler = ProfilingTimer(120);
        ProfilingTimer workloadProfiler = ProfilingTimer(120);
        std::array<GameFrame, 2> gameFrames;
        uint32_t prevFrameIndex = uint32_t(gameFrames.size()) - 1;
        uint32_t curFrameIndex = 0;

        WorkloadQueue();
        ~WorkloadQueue();
        void reset();
        void advanceToNextWorkload();
#   if RT64_GAME_FRAME_WORKLOADS
        void presentQueued(uint64_t presentWorkloadId, uint32_t fbAddress);
        bool presentWaiting() const;
        void endGameFrame();
        uint32_t endedGameFrame(int startCursor, GameFrameEnd &end) const;
        void logGameFrame(int startCursor, uint32_t count, GameFrameEnd end) const;
        static long long logTime();
#   endif
        void repeatLastWorkload();
        uint32_t previousWriteCursor() const;
        void waitForIdle();
        void waitForWorkloadId(uint64_t waitId);
        void setup(const External &ext);
        void updateMultisampling();
        void threadConfigurationUpdate(hlslpp::uint2 viFbSize, float viPixelAspect, WorkloadConfiguration &workloadConfig);
        void threadConfigurationValidate();
        void threadRenderFrame(GameFrame &curFrame, const GameFrame &prevFrame, const WorkloadConfiguration &workloadConfig,
            const DebuggerRenderer &debuggerRenderer, const DebuggerCamera &debuggerCamera, float curFrameWeight, float prevFrameWeight,
            float deltaTimeMs, RenderTargetKey overrideTargetKey, uint32_t overrideTargetWorkload, int32_t overrideTargetFbPairIndex, RenderTarget *overrideTarget,
            uint32_t overrideTargetModifier, bool uploadVelocity, bool uploadExtras, bool interpolateTiles, bool interpolateLookAts);

        void threadAdvanceBarrier();
        void threadAdvanceWorkloadId(uint64_t newWorkloadId);
        void renderThreadLoop();
        void idleThreadLoop();
        bool isWorkloadDone(uint64_t id);
        bool waitForDrawingFrame(uint64_t shownWorkloadId, std::chrono::microseconds timeout);
    };
};