#pragma once

// Lab-only stack sampler (VITRO_SAMPLE=1): when the compositor's main thread has been inside one frame for longer than
// a few milliseconds, a helper thread interrupts it a few times with a signal and the handler records the call stack.
// After a slow frame the stacks are printed (library, nearest exported symbol) so a hitch can be pinned on the driver call
// or the Hyprland function it waits in. Never enabled outside the lab.

#include <atomic>

namespace vitro::sampler {
    inline std::atomic<long long> g_frameStartNs{0}; // steady-clock ns of the frame in flight, 0 outside a frame

    bool enabled();
    void start();                 // from the main thread: remembers it, starts the helper
    void stop();                  // joins the helper
    void frameEnd(double cpuMs);  // from the main thread after a frame: prints the stacks taken during a slow one, clears them
}
