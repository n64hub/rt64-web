//
// RT64
//

#include "rt64_present_queue.h"

#include "common/rt64_thread.h"
#include "rhi/rt64_render_hooks.h"

#if defined(__EMSCRIPTEN__)
#   include <emscripten.h>
#endif

#include "rt64_display_refresh.h"
#include "rt64_workload_queue.h"

#if defined(_WIN32)
#   ifndef NOMINMAX
#       define NOMINMAX
#   endif
#   include <windows.h>
#   include <dwmapi.h>
#   pragma comment(lib, "dwmapi.lib")
#endif

namespace RT64 {
    // PresentQueue

    PresentQueue::PresentQueue() {
        reset();
    }

    PresentQueue::~PresentQueue() {
        presentThreadRunning = false;
        cursorCondition.notify_all();

        if (presentThread != nullptr) {
            presentThread->join();
            delete presentThread;
        }

        presentIdCondition.notify_all();
    }

    void PresentQueue::reset() {
        threadCursor = 0;
        writeCursor = 0;
        barrierCursor = 0;
        presentId = 0;
    }

    void PresentQueue::advanceToNextPresent() {
        // For present-stats, when the present was queued: before the stall below, which waits only while the present
        // thread is the whole queue behind.
        if (presentStats) {
            presentQueued[writeCursor] = Timer::current();
        }

        queuedAt[writeCursor] = Timer::current();

        int nextWriteCursor = (writeCursor + 1) % presents.size();

        // Stall the thread until the barrier is lifted if we're trying to write on a present being used by the GPU.
        bool waitForBarrier;
        do {
            const std::scoped_lock lock(cursorMutex);
            waitForBarrier = (nextWriteCursor == barrierCursor);
        } while (waitForBarrier);

        // Modify the cursor and notify anything waiting on the queue.
        {
            const std::scoped_lock lock(cursorMutex);
            writeCursor = nextWriteCursor;
        }

        cursorCondition.notify_all();
    }

    void PresentQueue::repeatLastPresent() {
        {
            const std::scoped_lock lock(cursorMutex);
            threadCursor = previousWriteCursor();
        }

        cursorCondition.notify_all();
    }

    uint32_t PresentQueue::previousWriteCursor() const {
        if (writeCursor > 0) {
            return writeCursor - 1;
        }
        else {
            return uint32_t(presents.size()) - 1;
        }
    }

#if !defined(__EMSCRIPTEN__)
    static bool compositorRefresh(uint32_t swapChainRate, Timestamp &vblank, std::chrono::nanoseconds &period);
#endif

    void PresentQueue::waitForIdle() {
        std::unique_lock<std::mutex> threadLock(threadMutex);
    }

    void PresentQueue::waitForPresentId(uint64_t waitId) {
        std::unique_lock<std::mutex> presentLock(presentIdMutex);
        presentIdCondition.wait(presentLock, [&]() {
            return (waitId <= presentId) || !presentThreadRunning;
        });
    }

    void PresentQueue::setup(const External &ext) {
        this->ext = ext;

        viRenderer = std::make_unique<VIRenderer>();

#   if defined(__EMSCRIPTEN__)
        // A page opened with ?uncapped measures how many presents a second it can make: plume reports the display's rate
        // as the query's (360), the frames are interpolated to it, and none are paced (pace()), so that what the GPU
        // and the browser can take is what is presented. The interpolated frames take turns in 8 color targets of the
        // game's framebuffer at the output's scale (WorkloadQueue's InterpolatedTargetSlots), 0.25-0.55 GB at 3840x2000.
        uncapped = MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).has('uncapped') ? 1 : 0; }) != 0;
        presentStats = MAIN_THREAD_EM_ASM_INT({ return new URLSearchParams(location.search).has('present-stats') ? 1 : 0; }) != 0;
#   else
        presentLog = (getenv("RT64_FRAME_LOG") != nullptr);
#   endif

        presentThreadRunning = true;
        presentThread = new std::thread(&PresentQueue::threadLoop, this);
    }

    void PresentQueue::threadPresent(const Present &present, bool &swapChainValid) {
        FramebufferManager &fbManager = ext.sharedResources->framebufferManager;
        RenderTargetManager &targetManager = ext.sharedResources->renderTargetManager;
        const bool usingMSAA = (targetManager.multisampling.sampleCount > 1);
        hlslpp::float2 resolutionScale;
        EnhancementConfiguration::Presentation::Mode presentationMode;
        bool removeBlackBorders;
        bool newestFrameFirst;
        UserConfiguration::RefreshRate refreshRate;
        UserConfiguration::Filtering filtering;
        uint32_t viOriginalRate;
        uint32_t targetRate;
        uint32_t swapChainRate;
        {
            std::scoped_lock<std::mutex> configurationLock(ext.sharedResources->configurationMutex);
            resolutionScale = ext.sharedResources->resolutionScale;
            presentationMode = ext.sharedResources->enhancementConfig.presentation.mode;
            removeBlackBorders = ext.sharedResources->enhancementConfig.presentation.removeBlackBorders;
            newestFrameFirst = ext.sharedResources->enhancementConfig.presentation.newestFrameFirst;
            refreshRate = ext.sharedResources->userConfig.refreshRate;
            filtering = ext.sharedResources->userConfig.filtering;
            viOriginalRate = ext.sharedResources->viOriginalRate;
            targetRate = ext.sharedResources->targetRate;
            swapChainRate = ext.sharedResources->swapChainRate;
        }

        // Presents are paced to a lower rate while the GPU can't keep up (pace()).
        const uint32_t pacedRate = ext.sharedResources->pacedRate;
        if ((pacedRate > 0) && (pacedRate < targetRate)) {
            targetRate = pacedRate;
        }

        // The rows of the shown framebuffer before the VI's origin, which the VI renderer draws as the origin's row.
        uint32_t rowsBeforeOrigin = 0;

        // The target presented again while the game draws no frame, if this present does that (below).
        RenderTarget *repeatedTarget = nullptr;

        RenderTarget *colorTarget = nullptr;
        int32_t framesToPresent = 1;
        bool shownAgain = false;
        bool lockedWorkloadMutex = false;
#   if RT64_GAME_FRAME_WORKLOADS
        // The counters are taken under the lock the workload thread switches them under, and held until this present ends
        // (InterpolatedFrameCounters::inUse).
        ext.sharedResources->interpolatedMutex.lock();
#   endif
        InterpolatedFrameCounters &frameCounters = ext.sharedResources->interpolatedFrames[ext.sharedResources->interpolatedFramesIndex];
#   if RT64_GAME_FRAME_WORKLOADS
        frameCounters.inUse = true;
        ext.sharedResources->interpolatedMutex.unlock();
#   endif

        // TODO: There's a possible race condition interactions that can happen while the workload
        // queue is rendering extra frames and the present event is processed while it's generating
        // interpolated frames. When the framebuffer manager or the render target manager maps are
        // modified while the present queue is retrieving the framebuffer or the target. These can
        // likely be solved by locking the access to the managers during modification.
        
        // Perform any external write operations indicated by the event.
        if (!present.fbOperations.empty()) {
            const std::scoped_lock lock(screenFbChangePoolMutex);
            {
                RenderWorkerExecution workerExecution(ext.presentGraphicsWorker);
                fbManager.performOperations(ext.presentGraphicsWorker, &screenFbChangePool, nullptr, ext.shaderLibrary, nullptr,
                    present.fbOperations, targetManager, resolutionScale, 0, 0, nullptr);
            }
        }

        // Present the VI specified by the event.
        // Attempt to find the matching framebuffer for the VI based on the origin address.
        // If that fails, we look at the shared storage.
        if (present.screenVI.visible()) {
            Framebuffer *viFb = nullptr;
            if (!viewRDRAM) {
                viFb = fbManager.find(present.screenVI.fbAddress());

                // Where the estimate a row before the origin finds none, the framebuffer at the origin is the one shown
                // (FramebufferManager::shownAddress()). Taken on a line of its own, off the one Jet Force Gemini's page
                // patches around.
                viFb = (viFb != nullptr) ? viFb : fbManager.find(fbManager.shownAddress(present.screenVI));
            }

            Framebuffer *presentFb = viFb;
            
            // Show the framebuffer the debugger has requested instead.
            if (present.debuggerFramebuffer.view) {
                Framebuffer *candidateFb = fbManager.find(present.debuggerFramebuffer.address);
                if (candidateFb != nullptr) {
                    presentFb = candidateFb;
                }
            }
            
            if ((presentFb != nullptr) && (viFb != nullptr)) {
                for (uint32_t colorAddress : ext.sharedResources->colorImageAddressVector) {
                    Framebuffer *colorFb = fbManager.find(colorAddress);
                    if (colorFb == nullptr) {
                        continue;
                    }

                    // Always default to interpolation being disabled for all modified framebuffers.
                    colorFb->interpolationEnabled = false;
                    
                    // When the skip buffering option is on, we check the video history to find if any of the framebuffers that
                    // were drawn in this frame have been previously used for presentation. This is ignored when the debugger
                    // has forced viewing a particular framebuffer.
                    if (!present.debuggerFramebuffer.view && (presentationMode == EnhancementConfiguration::Presentation::Mode::SkipBuffering)) {
                        for (size_t h = 0; h < viHistory.history.size(); h++) {
                            const VIHistory::Present &entry = viHistory.history[h];
                            if ((colorFb->addressStart == fbManager.shownAddress(entry.vi)) &&(colorFb->width == entry.fbWidth) && (colorFb->siz == entry.vi.fbSiz()) && entry.vi.compatibleWith(present.screenVI)) {
                                presentFb = colorFb;
                                break;
                            }
                        }

                        // The framebuffer the frame shows (colorImageShownAddress) is shown where the last three VIs miss it,
                        // not an earlier color image of the frame's that they hold: Mario Golf's course alone, drawn into the
                        // framebuffer it showed two frames before as it turned a putt's aim from two framebuffers to a third.
                        if ((ext.sharedResources->colorImageShownAddress != 0) && (colorFb != presentFb) &&
                            (colorFb->addressStart == ext.sharedResources->colorImageShownAddress)) {
                            presentFb = colorFb;
                        }
                    }

                    // Present early (or games that behave like it) will make it so that the presented image is a color image
                    // that the workload modified. We run a basic check to see if that holds true to indicate it was presented
                    // so interpolation is possible.
                    if (colorFb == presentFb) {
                        presentFb->interpolationEnabled = true;
                        break;
                    }
                }

                if (presentFb->interpolationEnabled) {
                    // A frame whose frames a present has shown is shown again by none (InterpolatedFrameCounters::shown).
                    {
                        std::scoped_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
                        shownAgain = (frameCounters.count > 1) && frameCounters.shown;
                    }

                    // The workload thread resizes the manager's targets as it draws (RenderTarget::resize() frees their
                    // textures), so where this frame's own target is the first one drawn (without MSAA, or with nothing
                    // interpolated) it is held as for a frame with none interpolated, and let go once that frame is drawn,
                    // before an interpolated frame is waited for, which that thread draws holding it. Unheld, a resize as
                    // Turok's page let its game go after the boot shaders freed the textures the present had just taken,
                    // and Firefox stopped on a call through the freed texture's wrapper.
                    if (!shownAgain && ((frameCounters.count == 1) || (!usingMSAA && (frameCounters.count > 1)))) {
                        lockedWorkloadMutex = true;
                        ext.sharedResources->lockWorkloadsForPresent();
                    }

                    framesToPresent = shownAgain ? 0 : frameCounters.count;

#               if RT64_GAME_FRAME_WORKLOADS
                    // Once the game has drawn no frame for RepeatAfter, the last one shown is presented again, once, for
                    // each present: the draw hook runs only in one, so with none a menu drawn over a game that waits (for
                    // another player of a netplay match, say) never came on, and took no input. The same picture goes
                    // out, not the set's first frame (InterpolatedFrameCounters::shown): the set's last target. Both sets
                    // are held until this present ends (InterpolatedFrameCounters::inUse), and the workload thread draws on
                    // no target before it has the set it needs, so only a set it hasn't started over is presented again.
                    constexpr std::chrono::milliseconds RepeatAfter(100);
                    if (!shownAgain) {
                        frameShownAt = Timer::current();
                    }
                    else if ((frameShownAt != Timestamp()) && ((Timer::current() - frameShownAt) >= RepeatAfter)) {
                        std::scoped_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
                        const auto &interpolatedTargets = ext.sharedResources->interpolatedColorTargets;
                        const bool newestSet = (&frameCounters == &ext.sharedResources->interpolatedFrames[ext.sharedResources->interpolatedFramesIndex]);
                        if (newestSet && frameCounters.shown && (frameCounters.available > 0) && !interpolatedTargets.empty()) {
                            ext.sharedResources->interpolatedFrames[0].inUse = true;
                            ext.sharedResources->interpolatedFrames[1].inUse = true;
                            repeatedTarget = interpolatedTargets[(frameCounters.available - 1) % interpolatedTargets.size()].get();
                            shownAgain = false;
                            framesToPresent = 1;
                        }
                    }
#               endif
                }
                else {
                    lockedWorkloadMutex = true;
                    ext.sharedResources->lockWorkloadsForPresent();
                }

                RenderTargetKey colorTargetKey(presentFb->addressStart, presentFb->width, presentFb->siz, Framebuffer::Type::Color);
                colorTarget = &targetManager.get(colorTargetKey, true);
                if (!colorTarget->isEmpty()) {
                    // If a depth framebuffer is about to be shown, convert it to color.
                    if (presentFb->isLastWriteDifferent(Framebuffer::Type::Color)) {
                        RenderTargetKey otherColorTargetKey(presentFb->addressStart, presentFb->width, presentFb->siz, presentFb->lastWriteType);
                        RenderTarget &otherColorTarget = targetManager.get(otherColorTargetKey, true);
                        if (!otherColorTarget.isEmpty()) {
                            const FixedRect &r = presentFb->lastWriteRect;
                            RenderWorkerExecution workerExecution(ext.presentGraphicsWorker);
                            colorTarget->copyFromTarget(ext.presentGraphicsWorker, &otherColorTarget, r.left(false), r.top(false), r.width(false, true), r.height(false, true), ext.shaderLibrary);
                        }
                    }
                }
                else {
                    colorTarget = nullptr;
                }

                if (!present.paused && (viHistory.top().vi != present.screenVI)) {
                    viHistory.pushVI(present.screenVI, viFb->width);
                }

                if (repeatedTarget != nullptr) {
                    colorTarget = repeatedTarget;
                }

                // A framebuffer the game drew is laid out as the one at the VI, a framebuffer the debugger shows is shown whole.
                rowsBeforeOrigin = present.debuggerFramebuffer.view ? 0 : present.screenVI.rowsBeforeOrigin(viFb->addressStart);
            }
            else {
                uint32_t fbAddress = present.screenVI.fbAddress();

                // Use a scratch framebuffer to upload the RAM to the render target.
                hlslpp::uint2 fbSize = present.screenVI.fbSize();
                scratchFb.addressStart = fbAddress;
                scratchFb.width = fbSize.x;
                scratchFb.height = fbSize.y;
                scratchFb.siz = present.screenVI.fbSiz();

                lockedWorkloadMutex = true;
                ext.sharedResources->lockWorkloadsForPresent();

                RenderTargetKey colorTargetKey(fbAddress, scratchFb.width, scratchFb.siz, Framebuffer::Type::Color);
                colorTarget = &targetManager.get(colorTargetKey, true);
                colorTarget->resize(ext.presentGraphicsWorker, scratchFb.width, scratchFb.height);
                colorTarget->resolutionScale = { 1.0f, 1.0f };
                colorTarget->downsampleMultiplier = 1;

                scratchFb.nativeTarget.resetBufferHistory();
                rowsBeforeOrigin = present.screenVI.rowsBeforeOrigin(fbAddress);

                {
                    RenderWorkerExecution workerExecution(ext.presentGraphicsWorker);
                    colorTarget->clearColorTarget(ext.presentGraphicsWorker);
                    FramebufferChange *colorFbChange = scratchFb.readChangeFromBytes(ext.presentGraphicsWorker, scratchFbChangePool, Framebuffer::Type::Color,
                        G_IM_FMT_RGBA, present.storage.data(), 0, scratchFb.height, ext.shaderLibrary);

                    if (colorFbChange != nullptr) {
                        colorTarget->copyFromChanges(ext.presentGraphicsWorker, *colorFbChange, scratchFb.width, scratchFb.height, 0, ext.shaderLibrary);
                    }
                }

                scratchFbChangePool.reset();

                if (!present.paused && (viHistory.top().vi != present.screenVI)) {
                    viHistory.pushVI(present.screenVI, fbSize.x);
                }
            }
        }

#   if !defined(__EMSCRIPTEN__)
        // With newestFrameFirst, a present after the game frame's first is drawn after its wait, so it goes out its draw
        // later than the refresh it waited for. The next refresh is a period after that one, not after the present, or
        // every period would be the draw longer: at 120 Hz 8.5 ms with a draw of 0.2 ms, and 12.5 with one of 4. A present
        // a whole period past its refresh starts the refreshes from itself, and so does a game frame's first, which keeps
        // them in step with the game's swaps.
        Timestamp refreshWaited;
        const auto countFromRefresh = [&]() {
            if ((refreshWaited != Timestamp()) && (presentTimestamp >= refreshWaited) &&
                ((presentTimestamp - refreshWaited) < std::chrono::nanoseconds(1'000'000'000 / targetRate))) {
                presentTimestamp = refreshWaited;
            }
        };

        // Counted that way alone, each game frame's presents kept in step with when it was drawn, which on the desktop is
        // when the game swapped it in (Mario Party's Input Lag Reduced: set_present_at_swap), a few ms earlier or later
        // each frame as its work differs. Its presents went out 6-12 ms apart at 120 Hz where each shows a quarter of a
        // frame's motion, and on a display at that rate two came for one refresh and none for the next: the boards'
        // panning jittered. So with newestFrameFirst a game frame's presents are planned on refreshes a steady period
        // apart, at the game's own frame rate measured from when its frames were queued: its first at the refresh after
        // the last frame's last one, or when it is drawn if that is later, which starts the refreshes again from there.
        // Each frame's first is planned a tenth of a millisecond earlier than that, so the refreshes come ahead of the
        // game's swaps and wait for them, rather than drifting behind and adding lag; one drawn after its refresh moves
        // them on to itself. A frame's presents give way to a newer frame only once it is due.
        //
        // On the display's own refreshes a plan moves by whole ones, so a frame drawn just after its refresh moves it a
        // whole one on: the frame before stays up for two, and the frames after it wait up to a refresh more. That is
        // kept, since a plan moved straight back is late again at the next frame that takes a little longer. It moves
        // back a refresh, by a frame's last present left out, once each frame of AheadSeconds was drawn a refresh and a
        // quarter early (so the next slow one isn't late there), or at once when one is drawn a whole game frame early
        // (after a stall, or where the display is slower than the game). Either is settled as soon as it is known, not at the
        // refresh left out: settled there, the next frame was planned on a refresh already come and its interpolated one,
        // drawn only once this frame is done, had a refresh less, so it could go out a refresh later, as early as before,
        // and the next frame left its last present out again (n64hub/mario-party-trinity-recomp#988).
        // RT64's own way back, a frame interpolated less in the next game frame whenever one waits for a present
        // (frameReduction in WorkloadQueue), isn't used with newestFrameFirst: a refresh of spare set it off at once, and
        // a 30 fps game's frame at 60 Hz then had one present, for two refreshes, planned on none. The plan started again
        // at the edge it had left, was late there again, and so on: Mario Party 3's hub at 60 Hz left 80 of 45 s' 2700
        // refreshes without a new frame in one play and none in another, as the game's start fell in the refresh.
        // A display less than twice as fast as the game has one present for some game frames and two for others (a game
        // fast-forwarded to 90 a second at 120 Hz: 1, 1, 2), and the ones of one present are planned too, or each would
        // end the plan.
        const bool planned = (repeatedTarget == nullptr) && newestFrameFirst && (targetRate > 0) && (viOriginalRate > 0) && (targetRate > viOriginalRate) &&
            ((framesToPresent > 1) || ((framesToPresent == 1) && (targetRate < (viOriginalRate * 2))));
        const int32_t plannedCount = framesToPresent;
        constexpr uint32_t AheadSeconds = 10;
        std::chrono::nanoseconds plannedPeriod{};
        bool plannedOnRefreshes = false;
        if (planned) {
            const std::chrono::nanoseconds nominal(1'000'000'000 / viOriginalRate);
            const Timestamp queued = queuedAt[size_t(&present - presents.data()) % presents.size()];
            const auto measured = [&]() {
                return (frameAnchorCount >= 8) ?
                    std::chrono::duration_cast<std::chrono::nanoseconds>(frameLastQueued - frameAnchor) / frameAnchorCount : nominal;
            };

            // A frame queued other than about a frame after the last (after a pause, a load, or a frame of more VIs)
            // starts the measure again.
            const std::chrono::nanoseconds expected = measured();
            const auto gap = std::chrono::duration_cast<std::chrono::nanoseconds>(queued - frameLastQueued);
            if ((frameLastQueued != Timestamp()) && (gap > expected * 3 / 4) && (gap < expected * 5 / 4)) {
                frameAnchorCount++;
            }
            else {
                frameAnchor = queued;
                frameAnchorCount = 0;
            }

            frameLastQueued = queued;
            const std::chrono::nanoseconds framePeriod = std::min(std::max(measured(), nominal * 49 / 50), nominal * 51 / 50);
            plannedPeriod = std::chrono::nanoseconds(1'000'000'000 / targetRate) * framePeriod.count() / nominal.count();

            const Timestamp now = Timer::current();
            Timestamp slot = now;
            if (frameRefresh != Timestamp()) {
                const Timestamp due = frameRefresh + plannedPeriod * frameRefreshCount - std::chrono::microseconds(100);
                if ((due > now) && ((due - now) < plannedPeriod * frameRefreshCount)) {
                    slot = due;
                }
            }

            if ((presentRefresh != Timestamp()) && (slot < (presentRefresh + plannedPeriod)) &&
                ((presentRefresh + plannedPeriod) - slot) < plannedPeriod) {
                slot = presentRefresh + plannedPeriod;
            }

            // Where the compositor says when the display refreshes and its rate is the one presented at, the refreshes
            // are its own: each present planned in the middle of one, so that the 1-2 ms its wake and its draw take
            // after the plan (as measured at 120 Hz) still make that refresh and not the next, and a period apart.
            // Off them, a steady plan still went out 7-9 ms apart and a refresh now and then got two or none. A frame
            // drawn up to an eighth of a refresh after the middle still makes it too, so it doesn't move the plan on.
            Timestamp vblank;
            std::chrono::nanoseconds refresh(0);
            const std::chrono::nanoseconds targetPeriod(1'000'000'000 / targetRate);
            if (refreshTiming(swapChainRate, vblank, refresh) && (refresh > (targetPeriod * 49 / 50)) &&
                (refresh < (targetPeriod * 51 / 50))) {
                const int64_t r = refresh.count();
                const int64_t phase = ((std::chrono::duration_cast<std::chrono::nanoseconds>(slot - vblank).count() % r) + r) % r;
                const int64_t shift = (r / 2) - phase;
                slot += std::chrono::duration_cast<Timestamp::duration>(std::chrono::nanoseconds(shift));
                while (((slot + refresh / 8) < now) || ((presentRefresh != Timestamp()) && (slot < (presentRefresh + refresh / 2)))) {
                    slot += std::chrono::duration_cast<Timestamp::duration>(refresh);
                }

                plannedPeriod = refresh;
                plannedOnRefreshes = true;
            }

            frameRefresh = slot;
            frameRefreshCount = uint32_t(plannedCount);
        }
        else {
            frameRefresh = Timestamp();
            frameAnchorCount = 0;
            frameLastQueued = Timestamp();
            framesAhead = 0;
        }

        // Whether a present of a newer game frame than this one is queued, and drawn.
        enum NewerFrame { NoNewer, NewerQueued, NewerDrawn };
        const auto newerFrame = [&]() {
            const std::scoped_lock cursorLock(cursorMutex);
            for (int c = threadCursor; c != writeCursor; c = (c + 1) % int(presents.size())) {
                if (presents[c].drawnWorkloadId > present.drawnWorkloadId) {
                    return ext.workloadQueue->isWorkloadDone(presents[c].drawnWorkloadId) ? NewerDrawn : NewerQueued;
                }
            }

            return NoNewer;
        };

        // The refresh this present of the game frame waited for, if it was planned.
        Timestamp plannedRefresh;

        // Whether this game frame's last planned present is left out, the plan a refresh back.
        bool lastLeftOut = false;
        const auto leaveLastOut = [&]() {
            framesAhead = 0;
            frameRefreshCount = uint32_t(plannedCount - 1);
            lastLeftOut = true;
        };

        // Nothing more of this game frame is shown: the frames after it can draw into its targets.
        const auto endFrame = [&]() {
            {
                std::scoped_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
                frameCounters.presented = frameCounters.count;
                frameCounters.shown = true;
            }

            ext.sharedResources->interpolatedCondition.notify_all();
        };
#   endif

        // Create the framebuffers if necessary.
        if (swapChainFramebuffers.empty()) {
            uint32_t textureCount = ext.swapChain->getTextureCount();
            swapChainFramebuffers.resize(textureCount);
            for (uint32_t i = 0; i < textureCount; i++) {
                const RenderTexture *swapChainTexture = ext.swapChain->getTexture(i);
                swapChainFramebuffers[i] = ext.device->createFramebuffer(RenderFramebufferDesc(&swapChainTexture, 1));
            }
        }
        
        for (int32_t i = 0; i < framesToPresent; i++) {
#       if !defined(__EMSCRIPTEN__)
            if (lastLeftOut && (i == (plannedCount - 1))) {
                endFrame();
                break;
            }
#       endif

            uint32_t frameCountersNextPresented = 0;
            if ((framesToPresent > 1) && (usingMSAA || (i > 0))) {
                // Stall until the interpolated color target is available.
                const uint32_t targetIndex = usingMSAA ? i : (i - 1);
                PhaseTimer phaseTimer(this, PhaseInterpolated);
                std::unique_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
                ext.sharedResources->interpolatedCondition.wait(interpolatedLock, [&]() {
                    return (frameCounters.available > targetIndex) || ((frameCounters.available == targetIndex) && frameCounters.skipped);
                });

                // Do not present any more frames after this one after reaching the last available frame if the workload was skipped.
                if ((frameCounters.available == targetIndex) && frameCounters.skipped) {
                    framesToPresent = std::min(int(frameCounters.available), i + 1);
                    frameCountersNextPresented = frameCounters.count;
#               if !defined(__EMSCRIPTEN__)
                    plannedRefresh = Timestamp();
#               endif
                }
                else {
#               if !defined(__EMSCRIPTEN__)
                    // With newestFrameFirst, each present after this game frame's first waits for its refresh before it is
                    // drawn, not after, and gives way to a newer game frame drawn by then: the rest of this frame's presents
                    // are skipped. A newer frame queued but still being drawn is waited for, up to 4 ms (about a quarter of
                    // a 60 Hz display's period, so one drawn later goes a period on): the refreshes run a period apart from
                    // the present that started them, which the game's swap woke, so each came just as the next swap did, a
                    // little before that frame was drawn, and without the wait every frame would wait a period more. The
                    // presents queued after this one are this frame's again (a VI that shows it once more) until one of a
                    // newer workload.
                    if (newestFrameFirst && (i > 0)) {
                        interpolatedLock.unlock();
                        bool newerDue = true;
                        if (planned) {
                            // Its refresh, unless the frame's presents have fallen a whole period behind (a stall): then
                            // they go on from now, and so does the next frame's due refresh.
                            PhaseTimer sleepTimer(this, PhaseSleep);
                            plannedRefresh = frameRefresh + plannedPeriod * i;
                            const Timestamp now = Timer::current();
                            if ((now > plannedRefresh) && ((now - plannedRefresh) >= plannedPeriod)) {
                                // On the display's refreshes, by whole ones, to the next refresh's middle.
                                const auto behind = std::chrono::duration_cast<std::chrono::nanoseconds>(now - plannedRefresh);
                                const auto moved = plannedOnRefreshes ? (plannedPeriod * (behind / plannedPeriod + 1)) : behind;
                                frameRefresh += std::chrono::duration_cast<Timestamp::duration>(moved);
                                plannedRefresh += std::chrono::duration_cast<Timestamp::duration>(moved);
                            }

                            const bool lastPlanned = (i == (plannedCount - 1));
                            if (lastPlanned) {
                                Timer::preciseSleepUntil(plannedRefresh - plannedPeriod / 4);
                                framesAhead = (newerFrame() == NewerDrawn) ? (framesAhead + 1) : 0;
                                if (framesAhead > (viOriginalRate * AheadSeconds)) {
                                    leaveLastOut();
                                    endFrame();
                                    break;
                                }
                            }

                            Timer::preciseSleepUntil(plannedRefresh);
                            const Timestamp nextDue = frameRefresh + plannedPeriod * plannedCount - std::chrono::microseconds(100);
                            newerDue = (Timer::current() + plannedPeriod / 2) >= nextDue;
                        }
                        else if ((presentTimestamp != Timestamp()) && (targetRate > 0) && (targetRate > viOriginalRate)) {
                            PhaseTimer sleepTimer(this, PhaseSleep);
                            countFromRefresh();
                            refreshWaited = presentTimestamp + std::chrono::nanoseconds(1'000'000'000 / targetRate);
                            Timer::preciseSleepUntil(refreshWaited);
                        }

                        NewerFrame newer = newerDue ? newerFrame() : NoNewer;
                        if (newer == NewerQueued) {
                            PhaseTimer workloadTimer(this, PhaseWorkload);
                            const Timestamp drawnBy = Timer::current() + std::chrono::microseconds(4000);
                            while ((newer == NewerQueued) && (Timer::current() < drawnBy)) {
                                Timer::preciseSleepUntil(Timer::current() + std::chrono::microseconds(100));
                                newer = newerFrame();
                            }
                        }

                        if (newer == NewerDrawn) {
                            endFrame();
                            break;
                        }

                        interpolatedLock.lock();
                    }
#               endif
                    frameCountersNextPresented = frameCounters.presented + 1;
                }

                if (i < framesToPresent) {
                    uint32_t targetIndex = usingMSAA ? i : (i - 1);
                    const auto &interpolatedTargets = ext.sharedResources->interpolatedColorTargets;
                    colorTarget = interpolatedTargets[targetIndex % interpolatedTargets.size()].get();
                }
                else {
                    colorTarget = nullptr;
                }
            }
            else if (framesToPresent == 1) {
                frameCountersNextPresented = frameCounters.count;
            }
#       if !defined(__EMSCRIPTEN__)
            // The refresh a planned frame's first present waits for, once it is drawn (below).
            if (i == 0) {
                plannedRefresh = planned ? frameRefresh : Timestamp();
            }
#       endif

            uint32_t swapChainIndex = 0;
            const bool presentFrame = (i < framesToPresent) && swapChainValid;
            std::optional<PhaseTimer> drawTimer;
            if (presentFrame) {
                drawTimer.emplace(this, PhaseDraw);
                swapChainValid = ext.swapChain->acquireTexture(acquiredSemaphore.get(), &swapChainIndex);
            }

            if (presentFrame && swapChainValid) {
                // Draw the framebuffer with the VI renderer.
                RenderTexture *swapChainTexture = ext.swapChain->getTexture(swapChainIndex);
                RenderFramebuffer *swapChainFramebuffer = swapChainFramebuffers[swapChainIndex].get();
                RenderCommandList *commandList = ext.presentGraphicsWorker->commandList.get();
                commandList->begin();
                commandList->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(swapChainTexture, RenderTextureLayout::COLOR_WRITE));
                
                VIRenderer::RenderParams renderParams;
                if (colorTarget != nullptr) {
                    renderParams.rowsBeforeOrigin = rowsBeforeOrigin;
                    renderParams.device = ext.device;
                    renderParams.commandList = commandList;
                    renderParams.swapChain = ext.swapChain;
                    renderParams.shaderLibrary = ext.shaderLibrary;
                    renderParams.textureFormat = colorTarget->format;
                    renderParams.resolutionScale = colorTarget->resolutionScale;
                    renderParams.downsamplingScale = 1;
                    renderParams.filtering = filtering;
                    renderParams.vi = &present.screenVI;
                    renderParams.removeBlackBorders = removeBlackBorders;

                    const bool useDownsampling = (colorTarget->downsampleMultiplier > 1);
                    if (useDownsampling) {
                        colorTarget->downsampleTarget(ext.presentGraphicsWorker, ext.shaderLibrary);
                        renderParams.texture = colorTarget->downsampledTexture.get();
                        renderParams.textureWidth = colorTarget->width / colorTarget->downsampleMultiplier;
                        renderParams.textureHeight = colorTarget->height / colorTarget->downsampleMultiplier;
                        renderParams.downsamplingScale = colorTarget->downsampleMultiplier;
                    }
                    else {
                        colorTarget->resolveTarget(ext.presentGraphicsWorker, ext.shaderLibrary);
                        renderParams.texture = colorTarget->getResolvedTexture();
                        renderParams.textureWidth = colorTarget->width;
                        renderParams.textureHeight = colorTarget->height;
                    }
                }
                
                commandList->setFramebuffer(swapChainFramebuffer);
                commandList->clearColor();

                if (renderParams.texture != nullptr) {
                    commandList->barriers(RenderBarrierStage::GRAPHICS, RenderTextureBarrier(renderParams.texture, RenderTextureLayout::SHADER_READ));
                    viRenderer->render(renderParams);
                }

                RenderHookDraw *drawHook = GetRenderHookDraw();
                if (drawHook != nullptr) {
                    drawHook(commandList, swapChainFramebuffer);
                }

                // RT64_FRAME_DUMP: the frame shown, read back for a test (rt64_frame_dump.h).
                if (FrameDump *frameDump = FrameDump::get()) {
                    // The color image's address of the framebuffer colorTarget holds: the one its key named for the game's
                    // own frame (the framebuffer the present took, or the VI's origin where RDRAM is shown), and the
                    // interpolation target's for a frame between, whose kept targets are named by the first they held.
                    const bool between = (framesToPresent > 1) && (usingMSAA || (i > 0));
                    const uint32_t shownAddress = (colorTarget == nullptr) ? 0 :
                        (between ? frameCounters.interpolationAddress : colorTarget->addressForName);
                    frameDump->readback(renderParams, present.presentId, uint32_t(i), uint32_t(framesToPresent), frameCounters.workloadId,
                        shownAddress);
                }

                {
                    const std::scoped_lock lock(inspectorMutex);
                    if (inspector != nullptr) {
                        inspector->draw(commandList);
                    }
                    
                    commandList->barriers(RenderBarrierStage::NONE, RenderTextureBarrier(swapChainTexture, RenderTextureLayout::PRESENT));
                    commandList->end();
                    const RenderCommandList *commandList = ext.presentGraphicsWorker->commandList.get();
                    RenderCommandSemaphore *waitSemaphore = acquiredSemaphore.get();
                    RenderCommandSemaphore *signalSemaphore = drawSemaphores[swapChainIndex].get();
                    ext.presentGraphicsWorker->commandQueue->executeCommandLists(&commandList, 1, &waitSemaphore, 1, &signalSemaphore, 1, ext.presentGraphicsWorker->commandFence.get());
                    ext.presentGraphicsWorker->wait();
                }
            }

            drawTimer.reset();
            if (lockedWorkloadMutex) {
                ext.sharedResources->workloadMutex.unlock();
                lockedWorkloadMutex = false;
            }
            
            if (frameCountersNextPresented > 0) {
                {
                    std::unique_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
                    frameCounters.presented = frameCountersNextPresented;
                    frameCounters.shown = frameCounters.shown || (frameCountersNextPresented >= frameCounters.count);
                }

                ext.sharedResources->interpolatedCondition.notify_all();
            }

            // As soon as we're done with the first render target, we notify the workload queue it can proceed.
            if (i == 0) {
                notifyPresentId(present);
            }

#       if !defined(__EMSCRIPTEN__)
            // A planned frame's first present is drawn at once and waits for its refresh here, with workloadMutex let go and
            // the workload queue told: waited for before it was drawn, up to a refresh and more went by with the mutex held.
            // The workload thread, which draws this frame's interpolated ones and the next frame holding it, counted that
            // wait as time its frames took to draw, and skipped interpolated ones a slower GPU had the time for.
            if ((i == 0) && planned) {
                PhaseTimer sleepTimer(this, PhaseSleep);
                Timer::preciseSleepUntil(plannedRefresh);

                // The next frame is drawn already, a whole game frame early: this one's last present is left out.
                if (newerFrame() == NewerDrawn) {
                    if (plannedCount > 1) {
                        leaveLastOut();
                    }
                    else {
                        framesAhead = viOriginalRate * AheadSeconds;
                    }
                }
            }
#       endif

            if (presentFrame && swapChainValid) {
                // Wait until the approximate time the next present should be at the current intended rate.
                if ((presentTimestamp != Timestamp()) && (targetRate > 0) && (targetRate > viOriginalRate)) {
#               if defined(__EMSCRIPTEN__)
                    // On a fixed timeline: each present's slot is one period after the last one's, not after the moment
                    // it went out, so the time spent past a slot (the sleep waking on the browser's timer, wait()'s trip
                    // to the page's thread) isn't added to every period. In Chrome the pages of games below the
                    // display's rate presented every 18 ms, 55.6 a second, where those at its rate, which never sleep
                    // here, presented 60. A present a whole period past its slot or more starts the slots from itself.
                    // Where the swap chain learns of the display's frames as they come (WebGPU), it sleeps: until a
                    // frame where timed waits end late, else until the slot, woken by the frames and spun from the last
                    // (plume-web e16e003: this thread's 100 us sleeps in Chrome now and then took a tick).
                    const auto presentPeriod = std::chrono::nanoseconds(1'000'000'000 / targetRate);
                    if ((presentSlot == Timestamp()) || ((presentTimestamp - presentSlot) >= presentPeriod)) {
                        presentSlot = presentTimestamp;
                    }

                    presentSlot += presentPeriod;
                    const bool slotAhead = presentStats && (presentSlot > Timer::current());
                    {
                        PhaseTimer phaseTimer(this, PhaseSleep);
                        if (!ext.swapChain->sleepUntil(std::chrono::steady_clock::now() + (presentSlot - Timer::current()))) {
                            Timer::preciseSleepUntil(presentSlot);
                        }
                    }

                    // Only a sleep that had a slot to wait for woke past it: one already past (after a stall) didn't sleep.
                    if (slotAhead) {
                        busyLateMicro += std::max(Timer::deltaMicroseconds(presentSlot, Timer::current()), int64_t(0));
                    }
#               else
                    // A planned present has waited for its refresh already.
                    if (plannedRefresh == Timestamp()) {
                        Timer::preciseSleepUntil(presentTimestamp + std::chrono::nanoseconds(1'000'000'000 / targetRate));
                    }
#               endif
                }
#           if defined(__EMSCRIPTEN__)
                else {
                    presentSlot = Timestamp();
                }
#           else
                // At the game's own rate, on a display at least half again as fast. The rate is unknown (0) while the last
                // three frames took different numbers of VIs, so for the few after every late frame: those keep the
                // slots of the rate before it. No more than a few: a game that goes on alternating between frame lengths
                // has no such rate, and slots a wrong rate apart would hold its frames back.
                constexpr uint32_t UnknownRateFrames = 8;
                if (viOriginalRate > 0) {
                    originalSlotRate = viOriginalRate;
                    originalSlotUnknown = 0;
                }
                else if (originalSlotUnknown < UnknownRateFrames) {
                    originalSlotUnknown++;
                }
                else {
                    originalSlotRate = 0;
                }

                if ((targetRate == 0) && (originalSlotRate > 0) && ((swapChainRate * 2) >= (originalSlotRate * 3))) {
                    PhaseTimer phaseTimer(this, PhaseSleep);
                    waitForOriginalSlot(originalSlotRate, swapChainRate);
                }
                else {
                    presentSlot = Timestamp();
                }
#           endif

                if (presentWaitEnabled) {
                    PhaseTimer phaseTimer(this, PhaseWait);
                    ext.swapChain->wait();
                }

                RenderCommandSemaphore *waitSemaphore = drawSemaphores[swapChainIndex].get();
#           if defined(__EMSCRIPTEN__)
                pacingShown++;
#           else
                presentRefresh = plannedRefresh;
                if (presentLog) {
                    const auto sinceEpoch = std::chrono::system_clock::now().time_since_epoch();
                    fprintf(stderr, "PR t=%lld wl=%llu i=%d n=%d late=%lld vb=%d\n",
                        (long long)(std::chrono::duration_cast<std::chrono::microseconds>(sinceEpoch).count()),
                        (unsigned long long)(present.drawnWorkloadId), int(i), int(framesToPresent),
                        (long long)((plannedRefresh == Timestamp()) ? -1 : Timer::deltaMicroseconds(plannedRefresh, Timer::current())),
                        int(plannedOnRefreshes));
                }
#           endif
                presentTimestamp = Timer::current();
                PhaseTimer phaseTimer(this, PhasePresent);
                swapChainValid = ext.swapChain->present(swapChainIndex, &waitSemaphore, 1);
                presentProfiler.logAndRestart();
            }
        }

#   if !defined(__EMSCRIPTEN__)
        countFromRefresh();
#   endif

        if (shownAgain) {
            notifyPresentId(present);
        }

#   if RT64_GAME_FRAME_WORKLOADS
        {
            std::scoped_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
            ext.sharedResources->interpolatedFrames[0].inUse = false;
            ext.sharedResources->interpolatedFrames[1].inUse = false;
        }

        ext.sharedResources->interpolatedCondition.notify_all();
#   endif
    }

#if !defined(__EMSCRIPTEN__)
    // The display's refreshes as the compositor times them (DWM, as the swap chain is windowed): when one is, and their
    // period. False where it can't tell, or where its period isn't the swap chain's rate (another display's).
    static bool compositorRefresh(uint32_t swapChainRate, Timestamp &vblank, std::chrono::nanoseconds &period) {
#   if defined(_WIN32)
        if (swapChainRate == 0) {
            return false;
        }

        DWM_TIMING_INFO info = {};
        info.cbSize = sizeof(info);
        LARGE_INTEGER frequency, counter;
        if (FAILED(DwmGetCompositionTimingInfo(nullptr, &info)) || (info.qpcRefreshPeriod == 0) || !QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&counter)) {
            return false;
        }

        const Timestamp now = Timer::current();
        const int64_t f = frequency.QuadPart;
        auto toNanoseconds = [f](int64_t ticks) {
            return std::chrono::nanoseconds((ticks / f) * 1'000'000'000LL + ((ticks % f) * 1'000'000'000LL) / f);
        };

        period = toNanoseconds(int64_t(info.qpcRefreshPeriod));
        const std::chrono::nanoseconds expected(1'000'000'000LL / swapChainRate);
        if ((period < (expected * 49 / 50)) || (period > (expected * 51 / 50))) {
            return false;
        }

        vblank = now + std::chrono::duration_cast<Timestamp::duration>(toNanoseconds(int64_t(info.qpcVBlank) - counter.QuadPart));
        return true;
#   else
        (void)(swapChainRate);
        (void)(vblank);
        (void)(period);
        return false;
#   endif
    }

    // The refreshes of the display the window is on, for the presents planned above and the slots below. The compositor
    // times one display's for every window, so with more than one display they can be another's, at another rate or
    // with its blanks at other moments: there the window's own display is timed instead (DisplayRefresh), and the
    // compositor's are taken only where that can't be. Without its display's refreshes a slot keeps the game's period
    // but drifts through the refresh as the two clocks differ, and while the slots are near its edge each present makes
    // it or misses it by chance: at 30 on a 60 Hz display beside a 120 Hz one, three 45 s plays of Mario Party 3's hub
    // showed 96, 32 and 0 of their 1350 frames for 1 or 3 refreshes, in bunches, and with the window's own display
    // timed 12 (frames that were late), 0 and 0.
    bool PresentQueue::refreshTiming(uint32_t swapChainRate, Timestamp &vblank, std::chrono::nanoseconds &period) {
#   if defined(_WIN32)
        if ((swapChainRate > 0) && (ext.appWindow != nullptr) && (GetSystemMetrics(SM_CMONITORS) > 1)) {
            if (displayRefresh == nullptr) {
                displayRefresh = std::make_unique<DisplayRefresh>();
            }

            if (displayRefresh->timing(ext.appWindow->windowHandle, swapChainRate, vblank, period)) {
                return true;
            }
        }
#   endif

        return compositorRefresh(swapChainRate, vblank, period);
    }

    // At the game's own rate (Framerate Original) nothing else spaces the presents: each went out as soon as its frame
    // was drawn, and the display showed it from its next refresh, so a frame drawn a few ms sooner or later than the one
    // before could reach a refresh sooner or later too. Excitebike 64, 30 frames a second at 120 Hz and 4K, showed 27-155
    // frames of a race's first 25 s for 5 refreshes, each beside one shown for 3, where each should get 4.
    // So each present waits for its slot, a game frame after the last one's. The slots run behind the frames by a margin,
    // and a frame drawn after its slot moves them to the margin after itself. Where the compositor says when the display
    // refreshes, each slot is then moved to the middle of a refresh, never before its frame is drawn: a present half a
    // refresh from either edge makes the same refresh whatever the few ms its wake and the present itself take, and a
    // slot moved after a late frame stays a whole number of refreshes from the ones before.
    // Drawing a frame takes longer now and then (in Excitebike's race at 4K, about one frame in a hundred was drawn
    // 10-15 ms after the others' pace, now and then 35), so the slots stay where a late frame moved them, and the frames
    // after it wait that much longer: moved back at the next frame, as they were, each late frame was a refresh too long
    // beside one a refresh too short, and the next one late again. Only a frame more than LongSpare before its slot
    // moves them back at once (the game's rate isn't the one it reports). LongSpare is more than a game frame, since at
    // 60 Hz the refresh a late frame moves them by is half of one, and the frames already waited some. Once every frame
    // of the last OriginalSlotWindow (2 s at 30) has waited longer than MaxSpare (on the refreshes, a refresh more), they
    // move earlier (on the refreshes, by whole ones), so a slow stretch's delay isn't kept.
    void PresentQueue::waitForOriginalSlot(uint32_t originalRate, uint32_t swapChainRate) {
        using namespace std::chrono_literals;
        constexpr std::chrono::nanoseconds Margin = 2ms;
        constexpr std::chrono::nanoseconds MaxSpare = 4ms;
        constexpr uint32_t OriginalSlotWindow = 60;
        const std::chrono::nanoseconds period(1'000'000'000 / originalRate);
        const std::chrono::nanoseconds LongSpare = period * 5 / 4;
        const Timestamp drawn = Timer::current();
        const std::chrono::nanoseconds spare = std::chrono::duration_cast<std::chrono::nanoseconds>((presentSlot + period) - drawn);
        if ((presentSlot == Timestamp()) || (spare <= 0ns) || (spare > LongSpare)) {
            presentSlot = drawn + Margin;
            originalSlotCount = 0;
        }
        else {
            presentSlot += period;
            originalSlotSpare = (originalSlotCount == 0) ? spare : std::min(originalSlotSpare, spare);
            originalSlotCount++;
        }

        Timestamp vblank;
        std::chrono::nanoseconds refresh(0);
        const bool onRefreshes = refreshTiming(swapChainRate, vblank, refresh);
        if (onRefreshes) {
            const int64_t r = refresh.count();
            const int64_t phase = ((std::chrono::duration_cast<std::chrono::nanoseconds>(presentSlot - vblank).count() % r) + r) % r;
            int64_t shift = (r / 2) - phase;
            if ((presentSlot + std::chrono::nanoseconds(shift)) < drawn) {
                shift += r;
            }

            presentSlot += std::chrono::duration_cast<Timestamp::duration>(std::chrono::nanoseconds(shift));
        }

        Timer::preciseSleepUntil(presentSlot);

        if (originalSlotCount >= OriginalSlotWindow) {
            if (onRefreshes) {
                const std::chrono::nanoseconds gain = originalSlotSpare - Margin;
                if ((originalSlotSpare > (MaxSpare + refresh)) && (gain >= refresh)) {
                    presentSlot -= std::chrono::duration_cast<Timestamp::duration>(refresh * (gain / refresh));
                }
            }
            else if (originalSlotSpare > MaxSpare) {
                presentSlot -= std::chrono::duration_cast<Timestamp::duration>(originalSlotSpare - Margin);
            }

            originalSlotCount = 0;
        }
    }
#endif

    void PresentQueue::skipInterpolation() {
        {
            std::unique_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
            InterpolatedFrameCounters &frameCounters = ext.sharedResources->interpolatedFrames[ext.sharedResources->interpolatedFramesIndex];
            frameCounters.presented = frameCounters.count;
        }

        ext.sharedResources->interpolatedCondition.notify_all();
    }

    // Frames interpolated to the display's rate are drawn for evenly spaced moments, so motion looks even only if each
    // is presented. When the GPU can't keep up, a game frame whose present is still waiting behind the next one is
    // dropped whole, and the rest get one, two or three presents: some frames shown three times, some never. That
    // happens in Chrome and Firefox alike on a laptop's integrated graphics. So while frames are being dropped (one
    // present in ten or more over 2 s, 4 at least), each game frame gets fewer presents, a number that divides the
    // display's rate evenly (a 30 fps game on a 60 Hz display: 1, at 30 a second), and a while later it tries the
    // number above again: after 10 s, twice as long each time it falls straight back (2 min at most). The number is
    // kept, not the rate, since a game's own rate moves (Banjo-Kazooie's between 20 and 30). A present dropped now and
    // then is not the GPU falling behind: a pipeline built behind the game (Chrome) drops one every second or two, and
    // counting those (2 in a second) held GoldenEye's cast credits, 8-12 game frames a second, at one present a frame
    // for 10-30 s. Nor is a burst of a few: presents stop while the game waits for prebuilt shaders, come through at once
    // after, and the GPU is busy for a moment with what it was given, so drops are counted over a whole 2 s of presents,
    // never fewer: judged on the first few dozen after a wait, or after a try of the number above (which starts the count
    // again), 4 dropped were enough, and Donkey Kong 64 in Firefox went to 30 presents a second right after its boot's
    // wait and stayed there for 70 s, each try falling straight back. And the count starts again a second after any such
    // wait ends: a wait shorter than 2 s left presents from before it in the count beside the burst after it, and
    // Banjo-Kazooie in Chrome went to 30 a second 0.4 s after its 1.5 s wait, for 10 s. A game at about the display's
    // rate (a launcher's 60 on a 59-61 Hz display) has nothing to be paced to, and its drops while a page loads aren't
    // counted either. Nor is a page opened with ?uncapped paced, which drops presents by design. Nor are presents counted
    // while the page is hidden, when none is presented (below), or for a second after, as after a wait: a hidden page's
    // presents dropped while the browser held its present callbacks (plume's isHidden()), and Mario Kart 64's page on a
    // 240 Hz display went from 114 presents a second to 60 while hidden, each try of the number above falling straight
    // back and doubling the time to the next, so it stayed at 60 for 80 s after the tab came back. Nor are presents
    // dropped while the presents before them went out on their slots: the GPU kept up, and presents were only queued
    // sooner than the slots their game frames were given, which fewer presents a frame shows no more evenly. So drops
    // count only while fewer than 95% of the presents the window's rate makes went out in it. Dinosaur Planet's page,
    // in the CloudRunner flight, queued 45 presents a second for 30 game frames, with the GPU 2% busy, and stayed at
    // one present a game frame (45 a second, 240 at the display's rate) for the last 65 s of a play: at each try of
    // the number above it dropped a present in ten or more while the present thread slept until every slot.
    // A page opened with ?present-stats prints where the present thread's time went before each present it drops
    // (reportDroppedPresent()).
    void PresentQueue::pace(bool presentDropped) {
        const uint32_t targetRate = ext.sharedResources->targetRate;
        const uint32_t originalRate = ext.sharedResources->viOriginalRate;
        auto setPacedRate = [&](uint32_t pacedRate) {
            if ((pacedRate == 0) != (ext.sharedResources->pacedRate == 0)) {
                const char *what = (pacedRate > 0) ? "paced to the game's frames while the GPU falls behind" : "back at the display's rate";
                printf("RT64: presents %s (the game at %u frames a second)\n", what, originalRate);
            }

            ext.sharedResources->pacedRate = pacedRate;
        };

        // Whether a number of presents a game frame is fewer than the display's rate gives it (by more than 5%), and
        // whether it is spaced evenly on the display: the display's rate a whole multiple of the presents' (within 5%,
        // for a 59 Hz display), or one a frame.
        auto isFewer = [&](uint32_t multiple) {
            return (multiple * originalRate * 20) < (targetRate * 19);
        };

        if (uncapped || (targetRate == 0) || (originalRate == 0) || !isFewer(1)) {
            pacingMultiple = 0;
            pacingPresents.clear();
            pacingDropped = 0;
            setPacedRate(0);
            return;
        }

        auto isEven = [&](uint32_t multiple) {
            const uint32_t rate = multiple * originalRate;
            const uint32_t whole = (targetRate + rate / 2) / rate;
            return (multiple == 1) || ((whole > 0) && (uint32_t(std::abs(int(targetRate) - int(whole * rate))) * 20 <= targetRate));
        };

        // The most presents a game frame can get that are fewer and even, at most a number, or one.
        auto pacedMultipleAtMost = [&](uint32_t multiple) {
            while ((multiple > 1) && (!isFewer(multiple) || !isEven(multiple))) {
                multiple--;
            }

            return std::max(multiple, 1U);
        };

        const Timestamp now = Timer::current();
        const int64_t minRetryMicro = 10'000'000;
        const int64_t maxRetryMicro = 120'000'000;
        const int64_t fallBackMicro = 3'000'000;
        if (pacingRetryMicro == 0) {
            pacingRetryMicro = minRetryMicro;
            pacingChanged = now;
        }

        const uint32_t prebuildWaits = ext.sharedResources->prebuildWaits;
        if (prebuildWaits != pacingPrebuildWaits) {
            pacingPrebuildWaits = prebuildWaits;
            pacingWaited = now;
        }

        if (ext.swapChain->isHidden()) {
            pacingWaited = now;
        }

        if ((pacingWaited != Timestamp()) && (Timer::deltaMicroseconds(pacingWaited, now) < 1'000'000)) {
            pacingPresents.clear();
            pacingDropped = 0;
            return;
        }

        pacingPresents.push_back({ now, presentDropped, pacingShown });
        pacingDropped += presentDropped ? 1 : 0;
        while (Timer::deltaMicroseconds(pacingPresents.front().time, now) > 2'000'000) {
            pacingDropped -= pacingPresents.front().dropped ? 1 : 0;
            pacingPresents.pop_front();
        }

        // The rate presents are meant to go out at (present()'s), and whether fewer went out in the window.
        const int64_t windowMicro = Timer::deltaMicroseconds(pacingPresents.front().time, now);
        const uint32_t presentRate = (pacingMultiple > 0) ? std::min(pacedMultipleAtMost(pacingMultiple) * originalRate, targetRate) : targetRate;
        const uint64_t shown = pacingShown - pacingPresents.front().shown;
        const bool shownBehind = (shown * 1'000'000 * 20) < (uint64_t(presentRate) * uint64_t(windowMicro) * 19);
        const bool wholeWindow = windowMicro >= 1'900'000;
        const bool fallingBehind = wholeWindow && shownBehind && (pacingDropped >= 4) && ((pacingDropped * 10) >= pacingPresents.size());
        const int64_t sinceChange = Timer::deltaMicroseconds(pacingChanged, now);
        if (fallingBehind && (pacingMultiple != 1)) {
            pacingMultiple = pacedMultipleAtMost((pacingMultiple > 0) ? (pacingMultiple - 1) : (targetRate / originalRate));

            if ((pacingRaised != Timestamp()) && (Timer::deltaMicroseconds(pacingRaised, now) < fallBackMicro)) {
                pacingRetryMicro = std::min(pacingRetryMicro * 2, maxRetryMicro);
            }

            pacingPresents.clear();
            pacingDropped = 0;
            pacingChanged = now;
        }
        else if ((pacingMultiple > 0) && (sinceChange >= pacingRetryMicro)) {
            do {
                pacingMultiple++;
            } while (isFewer(pacingMultiple) && !isEven(pacingMultiple));

            if (!isFewer(pacingMultiple)) {
                pacingMultiple = 0;
            }

            pacingPresents.clear();
            pacingDropped = 0;
            pacingChanged = now;
            pacingRaised = now;
        }
        else if ((pacingMultiple == 0) && (sinceChange >= maxRetryMicro)) {
            pacingRetryMicro = minRetryMicro;
        }

        // The game's rate may have moved since the number was picked, so it is the even number at most that large.
        setPacedRate((pacingMultiple > 0) ? (pacedMultipleAtMost(pacingMultiple) * originalRate) : 0);
    }

    PresentQueue::PhaseTimer::PhaseTimer(PresentQueue *queue, PresentPhase phase) : queue(queue), phase(phase) {
        if (queue->presentStats) {
            start = Timer::current();
        }
    }

    PresentQueue::PhaseTimer::~PhaseTimer() {
        if (queue->presentStats) {
            queue->busyPhaseMicro[phase] += Timer::deltaMicroseconds(start, Timer::current());
        }
    }

    void PresentQueue::resetBusyFrames() {
        busyPhaseMicro.fill(0);
        busyLateMicro = 0;
        busyFrames = 0;
        busyStart = Timer::current();
    }

    // With present-stats, a line for each present dropped because the next was already queued behind it (what pace()
    // counts): how long it waited, and where the present thread's time went in the game frames since it last waited for
    // a present or dropped one, as each frame's share: waiting for its workload, for the next interpolated frame, drawing
    // and submitting each present, sleeping until each one's slot (and how far past the slots it woke), wait() (for
    // fewer presents in flight, and the trips to the device thread it makes to ask), the present() calls, and the rest.
    // The thread fell a game frame behind in those frames, so what grew in them is what dropped the present.
    void PresentQueue::reportDroppedPresent(int droppedCursor, int nextCursor) {
        const Timestamp now = Timer::current();
        const double waitedMs = Timer::deltaMicroseconds(presentQueued[droppedCursor], now) / 1000.0;
        const double nextMs = Timer::deltaMicroseconds(presentQueued[droppedCursor], presentQueued[nextCursor]) / 1000.0;
        if (busyFrames == 0) {
            printf("RT64: present dropped (it waited %.1f ms, the next came %.1f ms after it)\n", waitedMs, nextMs);
        }
        else {
            const double frameMs = Timer::deltaMicroseconds(busyStart, now) / 1000.0 / busyFrames;
            auto phaseMs = [&](PresentPhase phase) {
                return busyPhaseMicro[phase] / 1000.0 / busyFrames;
            };

            double restMs = frameMs;
            for (uint32_t p = 0; p < PhaseCount; p++) {
                restMs -= phaseMs(PresentPhase(p));
            }

            printf("RT64: present dropped (it waited %.1f ms, the next came %.1f ms after it); the %u game frames before it "
                "since the present thread last waited took %.1f ms each: workload %.1f, interpolated %.1f, draw %.1f, "
                "sleep %.1f (%.1f past the slots), wait() %.1f, present() %.1f, the rest %.1f\n",
                waitedMs, nextMs, busyFrames, frameMs, phaseMs(PhaseWorkload), phaseMs(PhaseInterpolated), phaseMs(PhaseDraw),
                phaseMs(PhaseSleep), busyLateMicro / 1000.0 / busyFrames, phaseMs(PhaseWait), phaseMs(PhasePresent), restMs);
        }

        resetBusyFrames();
    }

    void PresentQueue::notifyPresentId(const Present &present) {
        {
            std::scoped_lock<std::mutex> cursorLock(presentIdMutex);
            presentId = present.presentId;
        }

        presentIdCondition.notify_all();
    }
    
    void PresentQueue::threadAdvanceBarrier() {
        std::scoped_lock<std::mutex> cursorLock(cursorMutex);
        barrierCursor = (barrierCursor + 1) % presents.size();
    }

    void PresentQueue::threadLoop() {
        Thread::setCurrentThreadName("RT64 Present");

        // Create the semaphore the acquire method will use.
        acquiredSemaphore = ext.device->createCommandSemaphore();

        // Create as many semaphores to signal as textures there are.
        while (drawSemaphores.size() < ext.swapChain->getTextureCount()) {
            drawSemaphores.emplace_back(ext.device->createCommandSemaphore());
        }

        // Since the swap chain might not need a resize right away, detect present wait.
        presentWaitEnabled = ext.device->getCapabilities().presentWait;

        int processCursor = -1;
        bool skipPresent = false;
        bool newerQueued = false;
        uint32_t displayTimingRate = UINT32_MAX;
        const bool displayTiming = ext.device->getCapabilities().displayTiming;
        bool swapChainValid = !ext.swapChain->needsResize();
        while (presentThreadRunning) {
            bool waited = false;
            {
                std::unique_lock<std::mutex> cursorLock(cursorMutex);
                waited = (writeCursor == threadCursor);
                cursorCondition.wait(cursorLock, [&]() {
                    return (writeCursor != threadCursor) || !presentThreadRunning;
                });

                if (presentThreadRunning) {
                    processCursor = threadCursor;
                    threadCursor = (threadCursor + 1) % presents.size();
#               if RT64_DROP_FOR_DRAWN_PRESENTS
                    // Decided once this present's workload is done (below).
                    newerQueued = false;
#               else
                    newerQueued = (writeCursor != threadCursor);
#               endif
                }
            }

            // present-stats: a game frame ended at each present the thread came to without waiting for it, unless the one
            // before was dropped (a second of a burst, reported without the frames).
            if (presentStats && (processCursor >= 0)) {
                if (waited) {
                    resetBusyFrames();
                }
                else if (!lastPresentDropped) {
                    busyFrames++;
                }
            }

            if (processCursor >= 0) {
                std::unique_lock<std::mutex> threadLock(threadMutex);
                const bool needsResize = ext.swapChain->needsResize() || !swapChainValid;
                if (needsResize) {
                    ext.presentGraphicsWorker->commandList->begin();
                    ext.presentGraphicsWorker->commandList->end();
                    ext.presentGraphicsWorker->execute();
                    ext.presentGraphicsWorker->wait();
                    swapChainValid = ext.swapChain->resize();
                    swapChainFramebuffers.clear();

                    if (swapChainValid) {
                        ext.sharedResources->setSwapChainSize(ext.swapChain->getWidth(), ext.swapChain->getHeight());
                        
                        // Texture count could've changed after resize, so new semaphores are needed.
                        while (drawSemaphores.size() < ext.swapChain->getTextureCount()) {
                            drawSemaphores.emplace_back(ext.device->createCommandSemaphore());
                        }
                    }
                }

                if (needsResize || ext.appWindow->detectWindowMoved()) {
                    ext.appWindow->detectRefreshRate();
                    ext.sharedResources->setSwapChainRate(std::min(ext.appWindow->getRefreshRate(), displayTimingRate));
                }

                if (displayTiming) {
                    uint32_t newDisplayTimingRate = ext.swapChain->getRefreshRate();
                    if (newDisplayTimingRate == 0) {
                        newDisplayTimingRate = UINT32_MAX;
                    }

                    if (newDisplayTimingRate != displayTimingRate) {
                        ext.sharedResources->setSwapChainRate(std::min(ext.appWindow->getRefreshRate(), newDisplayTimingRate));
                        displayTimingRate = newDisplayTimingRate;
                    }
                }

                skipPresent = newerQueued || ext.swapChain->isEmpty();

#           if defined(__EMSCRIPTEN__)
                // A hidden page shows nothing, and in Chrome a present's wait could hold this thread for seconds there
                // (plume's isHidden()), and the game behind it, whose sound broke up. So it presents nothing until shown.
                skipPresent = skipPresent || ext.swapChain->isHidden();
#           endif

                Present &present = presents[processCursor];
                {
                    PhaseTimer phaseTimer(this, PhaseWorkload);
                    ext.workloadQueue->waitForWorkloadId(present.drawnWorkloadId);
                }

                if (!presentThreadRunning) {
                    continue;
                }

                {
                    PhaseTimer phaseTimer(this, PhaseWorkload);
                    // SkipBuffering shows the newest frame drawn into a framebuffer the VI has shown, as soon as its first
                    // display frame is drawn: often the one after the VI's, a present early. So the present for the
                    // VI's own frame can find that frame's display frames all shown, and shows nothing (shownAgain in
                    // threadPresent()), while the next frame is still being drawn: its display frames are then shown a
                    // present late, or never, if the frame after it starts first. With interpolation, whose display
                    // frames fill the time to the next present, the screen held its last one for a game frame: Excitebike
                    // 64 at 30 game frames a second, 120 Hz and a 4K target, whose frames' first display frames were drawn
                    // 7-14 ms after they began, near when the next present came, held 40-50 ms several times a race. Such
                    // a present waits, for at most a game frame, for the first display frame of the frame being drawn.
                    uint32_t viOriginalRate = 0;
                    bool skipBuffering = false;
                    {
                        std::scoped_lock<std::mutex> configurationLock(ext.sharedResources->configurationMutex);
                        viOriginalRate = ext.sharedResources->viOriginalRate;
                        skipBuffering = (ext.sharedResources->enhancementConfig.presentation.mode == EnhancementConfiguration::Presentation::Mode::SkipBuffering);
                    }

                    if (skipBuffering && (viOriginalRate > 0) && !present.debuggerFramebuffer.view) {
                        uint64_t shownWorkloadId = 0;
                        bool allShown = false;
                        {
                            std::scoped_lock<std::mutex> interpolatedLock(ext.sharedResources->interpolatedMutex);
                            const InterpolatedFrameCounters &frameCounters = ext.sharedResources->interpolatedFrames[ext.sharedResources->interpolatedFramesIndex];
                            shownWorkloadId = frameCounters.workloadId;
                            allShown = (frameCounters.count > 1) && frameCounters.shown;
                        }

                        if (allShown) {
                            ext.workloadQueue->waitForDrawingFrame(shownWorkloadId, std::chrono::microseconds(1000000 / viOriginalRate));
                        }
                    }
                }

#           if RT64_DROP_FOR_DRAWN_PRESENTS
                // A present is dropped for a newer one only if the newer one's workload is done too, so it can be shown in
                // its place now. Decided when this one was taken from the queue, before its workload, a page whose workloads
                // end later than the game's next present comes (a phone's CPU, slowed by its heat, at a level's start) found
                // a newer one queued each time and dropped every present: Banjo-Tooie on a Galaxy S21 went on at 15-20 game
                // frames a second showing none, for good. On the desktop, Mario Party 2's Coffin Congestion on Direct3D 12 at
                // 120 Hz, its workloads two game frames behind the game, showed nothing for 18 s, then one picture for 27 s,
                // while it ran on. Workloads end in order, so the next one is the one to look at.
                {
                    const std::scoped_lock cursorLock(cursorMutex);
                    newerQueued = (writeCursor != threadCursor) && ext.workloadQueue->isWorkloadDone(presents[threadCursor].drawnWorkloadId);
                }

                skipPresent = skipPresent || newerQueued;
#           endif

                if (presentStats) {
                    lastPresentDropped = newerQueued;
                    if (newerQueued) {
                        reportDroppedPresent(processCursor, threadCursor);
                    }
                }

#           if defined(__EMSCRIPTEN__)
                pace(skipPresent && !ext.swapChain->isEmpty());
#           endif

                if (skipPresent) {
                    skipInterpolation();
                    notifyPresentId(present);
                }
                else {
                    threadPresent(present, swapChainValid);
                }

                if (!present.paused) {
                    if (!present.fbOperations.empty()) {
                        const std::scoped_lock lock(screenFbChangePoolMutex);
                        screenFbChangePool.release(present.fbOperations.front().writeChanges.id);
                        present.fbOperations.clear();
                    }

                    threadAdvanceBarrier();
                }

                processCursor = -1;
            }
        }

        // Transition the active swap chain render target out of the present state to avoid live references to the resource.
        uint32_t swapChainIndex = 0;
        if (!ext.swapChain->isEmpty() && ext.swapChain->acquireTexture(acquiredSemaphore.get(), &swapChainIndex)) {
            RenderTexture *swapChainTexture = ext.swapChain->getTexture(swapChainIndex);
            ext.presentGraphicsWorker->commandList->begin();
            ext.presentGraphicsWorker->commandList->barriers(RenderBarrierStage::NONE, RenderTextureBarrier(swapChainTexture, RenderTextureLayout::COLOR_WRITE));
            ext.presentGraphicsWorker->commandList->end();

            const RenderCommandList *commandList = ext.presentGraphicsWorker->commandList.get();
            RenderCommandSemaphore *waitSemaphore = acquiredSemaphore.get();
            ext.presentGraphicsWorker->commandQueue->executeCommandLists(&commandList, 1, &waitSemaphore, 1, nullptr, 0, ext.presentGraphicsWorker->commandFence.get());
            ext.presentGraphicsWorker->wait();
        }
    }
};
