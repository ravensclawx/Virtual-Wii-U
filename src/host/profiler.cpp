#include "host/profiler.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <string>
#include <sys/ucontext.h>
#include <thread>
#include <vector>

namespace prof {
constexpr int kDepth = 14;
struct Sample { uint32_t ms; uint32_t n; uint64_t pc[kDepth]; };
static Sample* g_buf = nullptr;
static std::atomic<uint32_t> g_count{0};
static constexpr uint32_t kMax = 600000;
static uintptr_t g_stackLo = 0, g_stackHi = 0;
static uint64_t g_t0 = 0;
static double g_tickMs = 0;
static std::atomic<bool> g_run{false};
static std::atomic<uint32_t> g_kills{0};
static std::atomic<int> g_killErr{0};
static std::string g_path;
static void OnSample(int, siginfo_t*, void* ctx) {
    const uint32_t i = g_count.load(std::memory_order_relaxed);
    if (!g_buf || i >= kMax) return;
    auto* uc = static_cast<ucontext_t*>(ctx);
    Sample& sm = g_buf[i];
    sm.ms = uint32_t(double(mach_absolute_time() - g_t0) * g_tickMs);
    uint32_t n = 0;
    sm.pc[n++] = uint64_t(__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss));
    sm.pc[n++] = uint64_t(__darwin_arm_thread_state64_get_lr(uc->uc_mcontext->__ss));
    uintptr_t fp = uintptr_t(__darwin_arm_thread_state64_get_fp(uc->uc_mcontext->__ss));
    while (n < kDepth && fp >= g_stackLo && fp + 16 <= g_stackHi && (fp & 7u) == 0) {
        const uintptr_t* f = reinterpret_cast<const uintptr_t*>(fp);
        const uintptr_t next = f[0];
        sm.pc[n++] = uint64_t(f[1]) & 0x0000FFFFFFFFFFFFull;
        if (next <= fp) break;
        fp = next;
    }
    sm.n = n;
    g_count.store(i + 1, std::memory_order_relaxed);
}
void Start(const char* path) {
    g_path = path;
    g_buf = static_cast<Sample*>(std::calloc(kMax, sizeof(Sample)));
    const pthread_t self = pthread_self();
    g_stackHi = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self));
    g_stackLo = g_stackHi - pthread_get_stacksize_np(self);
    mach_timebase_info_data_t tbi; mach_timebase_info(&tbi);
    g_tickMs = double(tbi.numer) / double(tbi.denom) / 1e6;
    g_t0 = mach_absolute_time();
    struct sigaction sa{};
    sa.sa_sigaction = OnSample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, nullptr);
    g_run.store(true);
    std::thread([self] {
        sigset_t block; sigemptyset(&block); sigaddset(&block, SIGPROF);
        pthread_sigmask(SIG_BLOCK, &block, nullptr);
        while (g_run.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::microseconds(1000));
            if (int e = pthread_kill(self, SIGPROF)) g_killErr.store(e);
            g_kills.fetch_add(1, std::memory_order_relaxed);
        }
    }).detach();
}
void Finish() {
    if (!g_buf) return;
    g_run.store(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (FILE* f = std::fopen(g_path.c_str(), "w")) {
        std::fprintf(f, "base %llx\n", (unsigned long long)(0x100000000ull + uint64_t(_dyld_get_image_vmaddr_slide(0))));
        const uint32_t n = g_count.load();
        for (uint32_t i = 0; i < n; i++) {
            std::fprintf(f, "%u", g_buf[i].ms);
            for (uint32_t k = 0; k < g_buf[i].n; k++) std::fprintf(f, " %llx", (unsigned long long)g_buf[i].pc[k]);
            std::fputc('\n', f);
        }
        // Names for addresses in system libraries (the executable's own are looked up from its symbol table).
        std::vector<uint64_t> seen;
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t k = 0; k < g_buf[i].n; k++) seen.push_back(g_buf[i].pc[k]);
        std::sort(seen.begin(), seen.end());
        seen.erase(std::unique(seen.begin(), seen.end()), seen.end());
        for (uint64_t a : seen) {
            Dl_info info{};
            if (a && dladdr(reinterpret_cast<void*>(a), &info) && info.dli_sname && info.dli_fbase != static_cast<const void*>(_dyld_get_image_header(0)))
                std::fprintf(f, "sym %llx %s\n", (unsigned long long)a, info.dli_sname);
        }
        std::fclose(f);
        std::printf("[PROF] %u samples written (%u signals sent, last error %d)\n", n, g_kills.load(), g_killErr.load());
    }
}
} // namespace prof
