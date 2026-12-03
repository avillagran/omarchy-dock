#pragma once

// Frame profiling, two modes that share the counters.
//
// * Light (the `profile` option, no environment): per second, while the glass overview is up or moving, one summary
//   line is appended to $XDG_RUNTIME_DIR/vitro-prof.log: fps, frame interval, CPU time of the frame, how many windows
//   were drawn (and how many of them live on other workspaces), CPU time inside the transformer, and a GPU backlog
//   sample (one frame in eight is followed by a glFinish, which measures how long the GPU still worked after the CPU
//   finished submitting). The file is capped. Nothing else stalls the pipeline.
//   Each line also separates the idle gaps (nothing asked for a frame: fine) from the stalls (the previous frame left an
//   animation, a swipe or a pending snapshot running and the next frame came more than 1.5 refresh intervals later),
//   names the monitor's refresh rate, and breaks the slowest frame of the second down by stage (see EStage).
// * Deep (VITRO_PROF=1 in the environment, lab only): every transformer call and every frame is bracketed with glFinish
//   so GPU time is attributed to the window render, the mesh draw and everything else. debug_prof("label") prints the
//   totals to stderr and resets them. It slows the compositor down, so never use it for fps numbers.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <string>
#include <vector>

#include <GLES3/gl32.h>

#include "sampler.hpp"

namespace vitro::prof {
    using PClock = std::chrono::steady_clock;

    inline double msSince(PClock::time_point t) {
        return std::chrono::duration<double, std::milli>(PClock::now() - t).count();
    }

    // VITRO_BASELINE=1 (lab): the view as it was at c010515 (no output-buffer pool or size steps, no parked snapshots, no
    // label pre-rendering, no prediction or release velocity, animation clocks start at once), for before/after numbers.
    inline bool baseline() {
        static const bool b = getenv("VITRO_BASELINE") != nullptr;
        return b;
    }

    inline bool deep() {
        static const bool b = getenv("VITRO_PROF") != nullptr;
        return b;
    }

    inline bool g_light = false; // the `profile` option, synced once per frame

    inline bool on() {
        return g_light || deep();
    }

    // Overview state of the frame being drawn: 0 none, 1 following a swipe, 2 animating, 3 at rest.
    inline int g_ovState = 0;

    struct SCounters {
        PClock::time_point start = PClock::now();
        PClock::time_point frameT0;
        bool               inFrame = false;
        long               ticks = 0, ticksBusy = 0, frames = 0, transforms = 0, meshVerts = 0, forcedTransforms = 0;
        double             priorMs = 0, vertMs = 0, bufMs = 0, frameMs = 0, frameMax = 0, transformMs = 0, transformMax = 0;
        // deep mode: GPU time by cause (see transform())
        double             gpuFrameMs = 0, gpuFrameMax = 0, priorFirstMs = 0, priorSrcMs = 0, priorMatteMs = 0, meshGpuMs = 0;
        long               nSrc = 0, nMatte = 0;
    };

    inline SCounters g;

    // CPU time of the plugin's own work in the frame, by stage. Nested stages are inside their parent (mips inside snap,
    // snap and buf inside xform, text and snapdraw inside overlay), so the stages are not additive.
    enum EStage { ST_BEGIN, ST_XFORM, ST_SNAP, ST_MIPS, ST_BUF, ST_SNAPDRAW, ST_OVERLAY, ST_TEXT, ST_WINR, ST_N };
    inline const char* STAGE_NAME[ST_N] = {"begin", "xform", "snap", "mips", "buf", "snapdraw", "overlay", "text", "winrender"};
    inline double      g_st[ST_N]       = {};
    inline PClock::time_point g_evt; // the end of the last transformer call (or the start of the pass): what follows is Hyprland rendering the next window
    // Hyprland's own phases of the frame, by the render stage that ends each: pre->begin, begin->prewin (damage, wallpaper,
    // layers), prewin->postwin (the window passes are queued), postwin->last (top layers queued), last->post (the pass runs).
    inline constexpr int PH_N = 5;
    inline const char*   PH_NAME[PH_N] = {"setup", "layers", "windows", "top", "pass"};
    inline double        g_ph[PH_N]    = {};
    inline PClock::time_point g_phT;
    inline double        g_tickMs = 0, g_tickMsFrame = 0; // our tick() since the last frame, and in the frame about to be built

    struct SStageScope {
        PClock::time_point t0;
        EStage             st;
        bool               live;
        explicit SStageScope(EStage s) : st(s), live((g_light || deep()) && g.inFrame) {
            if (live) {
                t0 = PClock::now();
                if (st == ST_XFORM)
                    g_st[ST_WINR] += std::chrono::duration<double, std::milli>(t0 - g_evt).count();
            }
        }
        ~SStageScope() {
            if (live) {
                const auto now = PClock::now();
                g_st[st] += std::chrono::duration<double, std::milli>(now - t0).count();
                if (st == ST_XFORM || st == ST_OVERLAY)
                    g_evt = now;
            }
        }
    };

    // Called from the render-stage listener for the stages that bound a phase (index into PH_NAME).
    inline void phaseEnd(int ph) {
        if (!g.inFrame || ph < 0 || ph >= PH_N)
            return;
        const auto now = PClock::now();
        g_ph[ph] += std::chrono::duration<double, std::milli>(now - g_phT).count();
        g_phT = g_evt = now;
    }

    // What the plugin wants after the frame, set before frameEnd: another frame is owed (a swipe, an animation, a snapshot).
    inline bool g_busy = false;
    inline float g_hz = 60.F;

    struct SSlow {
        double ms = 0, st[ST_N] = {}, ph[PH_N] = {}, tick = 0;
        int    state = 0;
        long   no = 0;
    };

    // The one-second window behind the log line (light and deep).
    struct SSecond {
        PClock::time_point start = PClock::now(), first, last;
        long               frames = 0, tails = 0, transforms = 0, forced = 0, winSum = 0, winMax = 0, ovFrames[6] = {};
        double             cpuMs = 0, cpuMax = 0, intervalMax = 0, tailMs = 0, tailMax = 0, transformMs = 0;
        // gaps between two frames of the same state: idle (nothing was owed) or stall (a frame was owed and came late)
        long               stalls = 0, late = 0, over16 = 0;
        double             stallMax = 0, stallSum = 0, idleMax = 0, hz = 0, tickMax = 0;
        SSlow              slow;
    };
    inline SSecond s1;

    // Per-frame scratch: distinct windows drawn this frame, per-frame transform count and damaged monitor fraction.
    inline std::vector<const void*> g_seen;
    inline long                     g_frameNo = 0;
    inline long                     g_frameXforms = 0;
    inline double                   g_dmgFrac = 0.0;
    inline bool                     g_prevBusy = false; // the previous frame left a frame owed
    inline int                      g_prevState = 0;

    inline FILE* g_file = nullptr;
    inline long  g_fileBytes = 0;

    inline void closeFile() {
        if (g_file)
            fclose(g_file);
        g_file = nullptr;
    }

    inline void writeLine(const char* line) {
        if (deep()) {
            fputs(line, stderr);
            return;
        }
        static const long CAP = getenv("VITRO_TRACE") != nullptr ? 8L * 1024 * 1024 : 512L * 1024;
        if (!g_file || g_fileBytes > CAP) {
            closeFile();
            const char* rt = getenv("XDG_RUNTIME_DIR");
            if (!rt)
                return;
            const std::string path = std::string(rt) + "/vitro-prof.log";
            g_file = fopen(path.c_str(), g_fileBytes > CAP ? "w" : "a"); // past the cap the file starts over
            if (!g_file)
                return;
            g_fileBytes = 0;
        }
        const int n = fputs(line, g_file);
        fflush(g_file);
        if (n >= 0)
            g_fileBytes += (long)std::char_traits<char>::length(line);
    }

    inline void flushSecond() {
        // fps over the stretch the frames actually came in (a burst of 0.4 s is not averaged over a second of nothing)
        const double span = s1.frames > 1 ? std::chrono::duration<double>(s1.last - s1.first).count() : 0.0;
        const double secs = std::max(span, 1e-3);
        const long   f    = std::max(1L, s1.frames);
        const char*  st[] = {"closed", "swipe", "animating", "rest", "sw-anim", "sw-rest"};
        int          dom  = 0;
        for (int i = 1; i < 6; ++i)
            if (s1.ovFrames[i] > s1.ovFrames[dom])
                dom = i;
        if (s1.frames > 0 && dom != 0 && !deep()) {
            char line[1400];
            const double t = (double)std::chrono::duration_cast<std::chrono::milliseconds>(PClock::now().time_since_epoch()).count() / 1000.0;
            int n = snprintf(line, sizeof line,
                     "[vitro-prof] t=%.1f ov=%s hz=%.0f fps=%.1f frames=%ld span=%.2fs interval_ms max=%.1f idle_gap_ms max=%.1f stalls=%ld stall_ms max=%.1f sum=%.1f cpu_ms avg=%.2f max=%.2f over16=%ld tick_ms max=%.2f gpu_tail_ms avg=%.2f max=%.2f (n=%ld) windows avg=%.1f max=%ld other_ws_draws/frame=%.1f transform_cpu_ms/frame=%.2f\n",
                     t, st[dom], s1.hz, s1.frames > 1 ? (s1.frames - 1) / secs : 0.0, s1.frames, span, s1.intervalMax, s1.idleMax, s1.stalls, s1.stallMax, s1.stallSum, s1.cpuMs / f, s1.cpuMax,
                     s1.over16, s1.tickMax, s1.tails ? s1.tailMs / s1.tails : 0.0, s1.tailMax, s1.tails, (double)s1.winSum / f, s1.winMax, (double)s1.forced / f, s1.transformMs / f);
            writeLine(line);
            if (s1.slow.ms > 0) {
                const auto& sl = s1.slow;
                n = snprintf(line, sizeof line, "[vitro-prof]   slowest frame #%ld (%s) cpu=%.2f ms, tick before it %.2f | hyprland phases:", sl.no, st[std::clamp(sl.state, 0, 5)], sl.ms, sl.tick);
                for (int i = 0; i < PH_N; ++i)
                    n += snprintf(line + n, sizeof line - n, " %s=%.2f", PH_NAME[i], sl.ph[i]);
                n += snprintf(line + n, sizeof line - n, " | plugin stages (nested):");
                for (int i = 0; i < ST_N; ++i)
                    n += snprintf(line + n, sizeof line - n, " %s=%.2f", STAGE_NAME[i], sl.st[i]);
                snprintf(line + n, sizeof line - n, "\n");
                writeLine(line);
            }
        }
        s1 = SSecond{};
    }

    inline PClock::time_point g_lastPre = PClock::now(), g_prevT0 = PClock::now();

    inline void frameBegin(float hz) {
        if (deep())
            glFinish(); // what came before the frame is not the frame's
        const auto now = PClock::now();
        if (msSince(s1.start) >= 1000.0)
            flushSecond();
        const double gap = std::chrono::duration<double, std::milli>(now - g_lastPre).count();
        g_lastPre        = now;
        g_hz             = hz;
        // a gap is only judged between two frames of the view: the first frame of a swipe follows the desktop
        if (g_ovState != 0 && g_prevState != 0) {
            s1.intervalMax = std::max(s1.intervalMax, gap);
            const double period = 1000.0 / std::max(24.F, hz);
            if (g_prevBusy && gap > 1.5 * period) {
                ++s1.stalls;
                s1.stallMax = std::max(s1.stallMax, gap);
                s1.stallSum += gap;
            } else if (!g_prevBusy)
                s1.idleMax = std::max(s1.idleMax, gap);
        }
        s1.hz = hz;
        for (double& d : g_st)
            d = 0;
        for (double& d : g_ph)
            d = 0;
        g_phT          = now;
        g_tickMsFrame  = g_tickMs;
        g_tickMs       = 0;
        g.frameT0 = now;
        g.inFrame = true;
        sampler::g_frameStartNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
        g_seen.clear();
        g_frameXforms = 0;
        g_dmgFrac     = 0.0;
        ++g_frameNo;
    }

    inline void frameEnd() {
        if (!g.inFrame)
            return;
        g.inFrame = false;
        sampler::g_frameStartNs.store(0);
        g_prevBusy  = g_busy;
        g_prevState = g_ovState;
        // CPU time of the frame: until the compositor has submitted everything
        const double ms = msSince(g.frameT0);
        if (sampler::enabled())
            sampler::frameEnd(g_ovState != 0 ? ms : 0.0); // only the view's frames are of interest
        ++g.frames;
        g.frameMs += ms;
        g.frameMax = std::max(g.frameMax, ms);
        if (g_ovState == 0 && !deep())
            return; // the log is about the view; a desktop frame is only the neighbour of one
        if (s1.frames == 0)
            s1.first = g.frameT0;
        s1.last = g.frameT0;
        if (static const bool TRACE = getenv("VITRO_TRACE") != nullptr; TRACE && !deep()) { // lab: one line per frame
            char line[480];
            snprintf(line, sizeof line,
                     "[vitro-trace] #%ld st=%d hz=%.0f busy=%d gap=%.1f cpu=%.2f setup=%.2f pass=%.2f dmg=%.2f xf=%ld | xform=%.2f snap=%.2f mips=%.2f buf=%.2f winr=%.2f overlay=%.2f snapdraw=%.2f text=%.2f\n",
                     g_frameNo, g_ovState, g_hz, (int)g_busy, std::chrono::duration<double, std::milli>(g.frameT0 - g_prevT0).count(), ms, g_ph[0], g_ph[4], g_dmgFrac, g_frameXforms, g_st[ST_XFORM], g_st[ST_SNAP],
                     g_st[ST_MIPS], g_st[ST_BUF], g_st[ST_WINR], g_st[ST_OVERLAY], g_st[ST_SNAPDRAW], g_st[ST_TEXT]);
            writeLine(line);
        }
        g_prevT0 = g.frameT0;
        ++s1.frames;
        s1.cpuMs += ms;
        s1.cpuMax = std::max(s1.cpuMax, ms);
        s1.over16 += ms > 16.0;
        s1.tickMax = std::max(s1.tickMax, g_tickMsFrame);
        if (ms > s1.slow.ms) {
            s1.slow.ms    = ms;
            s1.slow.state = g_ovState;
            s1.slow.no    = g_frameNo;
            s1.slow.tick  = g_tickMsFrame;
            for (int i = 0; i < ST_N; ++i)
                s1.slow.st[i] = g_st[i];
            for (int i = 0; i < PH_N; ++i)
                s1.slow.ph[i] = g_ph[i];
        }
        ++s1.ovFrames[std::clamp(g_ovState, 0, 5)];
        s1.winSum += (long)g_seen.size();
        s1.winMax = std::max(s1.winMax, (long)g_seen.size());
        static const bool NOTAIL = getenv("VITRO_NOTAIL") != nullptr;
        if (deep() || (!NOTAIL && g_ovState != 0 && g_frameNo % 8 == 0)) { // how long the GPU still works after the CPU is done
            const auto t = PClock::now();
            glFinish();
            const double tail = msSince(t);
            if (deep()) {
                const double all = msSince(g.frameT0);
                g.gpuFrameMs += all;
                g.gpuFrameMax = std::max(g.gpuFrameMax, all);
            }
            ++s1.tails;
            s1.tailMs += tail;
            s1.tailMax = std::max(s1.tailMax, tail);
        }
    }

    // `win` is the window drawn; `other` whether it lives on a workspace that is not showing (force-rendered).
    inline void addTransform(double ms, long verts, double vertMs = 0, double bufMs = 0, bool other = false) {
        g.vertMs += vertMs;
        g.bufMs += bufMs;
        ++g.transforms;
        ++g_frameXforms;
        g.forcedTransforms += other;
        g.meshVerts += verts;
        g.transformMs += ms;
        g.transformMax = std::max(g.transformMax, ms);
        ++s1.transforms;
        s1.forced += other;
        s1.transformMs += ms;
    }

    inline bool firstSeen(const void* w) {
        if (std::find(g_seen.begin(), g_seen.end(), w) != g_seen.end())
            return false;
        g_seen.push_back(w);
        return true;
    }

    inline void report(const char* label) {
        if (!deep() && g_light) { // light mode: a marker in the file so a run can be cut into phases
            flushSecond();
            char line[200];
            snprintf(line, sizeof line, "# mark %s\n", label);
            writeLine(line);
            return;
        }
        const double secs = std::max(std::chrono::duration<double>(PClock::now() - g.start).count(), 1e-3);
        const double f    = std::max(1L, g.frames);
        fprintf(stderr,
                "[vitro-prof] %s: %.2fs ticks=%ld busy=%ld frames=%ld fps=%.1f frame_ms avg=%.2f max=%.2f transforms/frame=%.1f (other-ws %.1f) transform_ms avg=%.3f max=%.3f transform_ms/frame=%.2f verts/frame=%.0f build_ms/call=%.3f buf_ms/call=%.3f prior_ms/call=%.3f\n",
                label, secs, g.ticks, g.ticksBusy, g.frames, g.frames / secs, g.frameMs / f, g.frameMax, g.transforms / f, g.forcedTransforms / f, g.transforms ? g.transformMs / g.transforms : 0.0,
                g.transformMax, g.transformMs / f, g.meshVerts / f, g.transforms ? g.vertMs / g.transforms : 0.0, g.transforms ? g.bufMs / g.transforms : 0.0,
                g.transforms ? g.priorMs / g.transforms : 0.0);
        if (deep() && g.frames)
            fprintf(stderr,
                    "[vitro-prof]   gpu: frame_ms avg=%.2f max=%.2f | per frame: first_prior=%.2f src_prior=%.2f (n=%.1f) matte_prior=%.2f (n=%.1f) mesh=%.2f rest(composite+blur+everything else)=%.2f\n",
                    g.gpuFrameMs / f, g.gpuFrameMax, g.priorFirstMs / f, g.priorSrcMs / f, g.nSrc / f, g.priorMatteMs / f, g.nMatte / f, g.meshGpuMs / f,
                    (g.gpuFrameMs - g.priorFirstMs - g.priorSrcMs - g.priorMatteMs - g.meshGpuMs) / f);
        g = SCounters{};
    }

    struct SScope {
        PClock::time_point t0 = PClock::now();
        long               verts = 0;
        double             vertMs = 0, bufMs = 0;
        bool               other = false;
        ~SScope();
    };
}
