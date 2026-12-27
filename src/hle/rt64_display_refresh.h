//
// RT64
//

#pragma once

#if defined(_WIN32)
#   ifndef NOMINMAX
#       define NOMINMAX
#   endif
#   include <windows.h>
#   include <dxgi.h>
#   pragma comment(lib, "dxgi.lib")
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "common/rt64_thread.h"
#include "common/rt64_timer.h"

namespace RT64 {
#if defined(_WIN32)
    // When the display a window is on refreshes, timed by waiting for its vertical blanks on a thread of its own, for
    // where the compositor's timing can be another display's (PresentQueue::refreshTiming()). The thread waits only
    // while the timing is asked for.
    struct DisplayRefresh {
        // A wait that ends late (the thread was woken late) reads as a later blank, never an earlier one, so the
        // earliest of the last Samples, each moved on by whole periods, is the one taken.
        static constexpr uint32_t Samples = 32;
        static constexpr std::chrono::milliseconds AskedFor = std::chrono::milliseconds(1000);

        std::mutex mutex;
        std::condition_variable condition;
        std::thread thread;
        bool running = false;
        HMONITOR monitor = nullptr;
        uint32_t rate = 0;
        Timestamp asked;
        std::array<Timestamp, Samples> times;
        uint64_t count = 0;

        ~DisplayRefresh() {
            {
                const std::scoped_lock lock(mutex);
                running = false;
            }

            condition.notify_all();
            if (thread.joinable()) {
                thread.join();
            }
        }

        // The last blank timed and the period between them. False until enough are timed (Samples refreshes after the
        // first call, or after the window moves to another display), and where the display's blanks can't be waited
        // for or don't come at its rate.
        bool timing(HWND window, uint32_t displayRate, Timestamp &vblank, std::chrono::nanoseconds &period) {
            const HMONITOR windowMonitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
            const Timestamp now = Timer::current();
            const std::scoped_lock lock(mutex);
            if ((windowMonitor != monitor) || (displayRate != rate) || ((now - asked) > AskedFor)) {
                monitor = windowMonitor;
                rate = displayRate;
                count = 0;
            }

            asked = now;
            if (!running) {
                running = true;
                thread = std::thread(&DisplayRefresh::threadLoop, this);
            }

            condition.notify_all();
            if (count < Samples) {
                return false;
            }

            const std::chrono::nanoseconds nominal(1'000'000'000LL / rate);
            const Timestamp first = times[count % Samples];
            const Timestamp last = times[(count - 1) % Samples];
            const auto refreshesTo = [&](Timestamp time) {
                return ((time - first) + nominal / 2) / nominal;
            };

            const int64_t refreshes = refreshesTo(last);
            if ((refreshes < int64_t(Samples - 1)) || (refreshes > int64_t(Samples * 3 / 2))) {
                return false;
            }

            period = std::chrono::duration_cast<std::chrono::nanoseconds>(last - first) / refreshes;
            if ((period < (nominal * 49 / 50)) || (period > (nominal * 51 / 50))) {
                return false;
            }

            vblank = last;
            for (const Timestamp &time : times) {
                vblank = std::min(vblank, time + std::chrono::duration_cast<Timestamp::duration>(period * (refreshes - refreshesTo(time))));
            }

            return true;
        }

        static IDXGIOutput *findOutput(HMONITOR monitor) {
            IDXGIFactory1 *factory = nullptr;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                return nullptr;
            }

            IDXGIOutput *found = nullptr;
            IDXGIAdapter1 *adapter = nullptr;
            for (UINT i = 0; (found == nullptr) && SUCCEEDED(factory->EnumAdapters1(i, &adapter)); i++) {
                IDXGIOutput *output = nullptr;
                for (UINT j = 0; (found == nullptr) && SUCCEEDED(adapter->EnumOutputs(j, &output)); j++) {
                    DXGI_OUTPUT_DESC desc = {};
                    if (SUCCEEDED(output->GetDesc(&desc)) && (desc.Monitor == monitor)) {
                        found = output;
                    }
                    else {
                        output->Release();
                    }
                }

                adapter->Release();
            }

            factory->Release();
            return found;
        }

        void threadLoop() {
            Thread::setCurrentThreadName("RT64 Display Refresh");
            Thread::setCurrentThreadPriority(Thread::Priority::Highest);

            IDXGIOutput *output = nullptr;
            HMONITOR outputMonitor = nullptr;
            std::unique_lock<std::mutex> lock(mutex);
            while (running) {
                if ((Timer::current() - asked) > AskedFor) {
                    condition.wait(lock);
                    continue;
                }

                const HMONITOR waitMonitor = monitor;
                const std::chrono::nanoseconds nominal(1'000'000'000LL / rate);
                lock.unlock();

                if ((output != nullptr) && (outputMonitor != waitMonitor)) {
                    output->Release();
                    output = nullptr;
                }

                if (output == nullptr) {
                    output = findOutput(waitMonitor);
                    outputMonitor = waitMonitor;
                }

                const Timestamp before = Timer::current();
                const bool waited = (output != nullptr) && SUCCEEDED(output->WaitForVBlank());
                const Timestamp after = Timer::current();
                if (!waited && (output != nullptr)) {
                    output->Release();
                    output = nullptr;
                }

                lock.lock();
                if (waited && (waitMonitor == monitor)) {
                    // A display that is off or going to sleep can return at once, again and again.
                    if ((count == 0) || ((after - times[(count - 1) % Samples]) > (nominal / 2))) {
                        times[count % Samples] = after;
                        count++;
                    }
                    else if ((after - before) < (nominal / 8)) {
                        condition.wait_for(lock, std::chrono::milliseconds(1));
                    }
                }
                else if (!waited) {
                    count = 0;
                    condition.wait_for(lock, std::chrono::milliseconds(250), [&]() { return !running; });
                }
            }

            if (output != nullptr) {
                output->Release();
            }
        }
    };
#endif
};
