#include "sampler.hpp"

#include <cxxabi.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <ucontext.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace vitro::sampler {
    namespace {
        constexpr int MAX_SAMPLES = 24, DEPTH = 28;

        struct SSample {
            void* pcs[DEPTH];
            int   n = 0;
            double atMs = 0;
        };

        SSample                 g_samples[MAX_SAMPLES];
        std::atomic<int>        g_count{0};
        std::atomic<bool>       g_inHandler{false}, g_run{false};
        pthread_t               g_main;
        std::thread             g_thread;

        long long nowNs() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        char* g_stackLo = nullptr;
        char* g_stackHi = nullptr;

        // Walks the frame-pointer chain (Arch builds with frame pointers) inside the signal handler: libgcc's unwinder
        // may take locks or trust broken CFI in the middle of a driver call, a bounds-checked chain cannot.
        int walk(void* ucv, void** out, int max) {
            const auto* uc = (const ucontext_t*)ucv;
            int         n  = 0;
            char*       fp = nullptr;
#if defined(__aarch64__)
            out[n++] = (void*)uc->uc_mcontext.pc;
            fp       = (char*)uc->uc_mcontext.regs[29];
#elif defined(__x86_64__)
            out[n++] = (void*)uc->uc_mcontext.gregs[REG_RIP];
            fp       = (char*)uc->uc_mcontext.gregs[REG_RBP];
#endif
            while (n < max && fp && fp >= g_stackLo && fp + 16 <= g_stackHi && ((unsigned long)fp & 7) == 0) {
                void* ret  = *(void**)(fp + 8);
                char* next = *(char**)fp;
                if (!ret)
                    break;
                out[n++] = ret;
                if (next <= fp)
                    break;
                fp = next;
            }
            return n;
        }

        void handler(int, siginfo_t*, void* ucv) {
            const int i = g_count.load();
            if (i < MAX_SAMPLES) {
                g_samples[i].n    = walk(ucv, g_samples[i].pcs, DEPTH);
                const long long s = g_frameStartNs.load();
                g_samples[i].atMs = s ? (nowNs() - s) / 1e6 : -1;
                g_count.store(i + 1);
            }
            g_inHandler.store(false);
        }

        std::string name(void* pc) {
            Dl_info info{};
            if (!dladdr(pc, &info))
                return "?";
            std::string lib = info.dli_fname ? info.dli_fname : "?";
            if (const auto p = lib.rfind('/'); p != std::string::npos)
                lib = lib.substr(p + 1);
            std::string sym = info.dli_sname ? info.dli_sname : "";
            if (!sym.empty()) {
                int   st = 0;
                char* d  = abi::__cxa_demangle(sym.c_str(), nullptr, nullptr, &st);
                if (d) {
                    sym = d;
                    free(d);
                }
                if (sym.size() > 70)
                    sym = sym.substr(0, 70);
            } else {
                char b[32];
                snprintf(b, sizeof b, "+0x%lx", (unsigned long)((char*)pc - (char*)info.dli_fbase));
                sym = b;
            }
            return lib + ":" + sym;
        }
    }

    bool enabled() {
        static const bool b = getenv("VITRO_SAMPLE") != nullptr;
        return b;
    }

    void start() {
        if (!enabled() || g_run.load())
            return;
        g_main = pthread_self();
        pthread_attr_t at;
        if (pthread_getattr_np(pthread_self(), &at) == 0) {
            void*  lo = nullptr;
            size_t sz = 0;
            pthread_attr_getstack(&at, &lo, &sz);
            g_stackLo = (char*)lo;
            g_stackHi = (char*)lo + sz;
            pthread_attr_destroy(&at);
        }
        struct sigaction sa {};
        sa.sa_sigaction = handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART | SA_SIGINFO;
        sigaction(SIGUSR2, &sa, nullptr);
        g_run.store(true);
        g_thread = std::thread([] {
            long long lastShot = 0;
            while (g_run.load()) {
                std::this_thread::sleep_for(std::chrono::microseconds(1500));
                const long long s = g_frameStartNs.load();
                if (!s)
                    continue;
                const long long now = nowNs();
                if (now - s < 5'000'000 || now - lastShot < 1'500'000 || g_inHandler.load())
                    continue;
                lastShot = now;
                g_inHandler.store(true);
                pthread_kill(g_main, SIGUSR2);
            }
        });
    }

    void stop() {
        if (!g_run.exchange(false))
            return;
        if (g_thread.joinable())
            g_thread.join();
        signal(SIGUSR2, SIG_DFL);
    }

    void frameEnd(double cpuMs) {
        const int n = g_count.exchange(0);
        if (!n || cpuMs < 12.0)
            return;
        fprintf(stderr, "[vitro-prof] sample: slow frame %.1f ms, %d stack(s)\n", cpuMs, n);
        for (int i = 0; i < n && i < MAX_SAMPLES; ++i) {
            fprintf(stderr, "[vitro-prof]   @%.1fms:", g_samples[i].atMs);
            for (int k = 0; k < g_samples[i].n && k < 16; ++k)
                fprintf(stderr, " < %s", name(g_samples[i].pcs[k]).c_str());
            fprintf(stderr, "\n");
        }
    }
}
