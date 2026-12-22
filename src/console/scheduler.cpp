#include "debug/switches.h"
#include "host/osd.h"
#include "host/platform.h"
#include "host/precise_sleep.h"
#include "gamepad/gamepad.h"
#include "console/scheduler.h"
#include "console/console.h"
#include "console/guest_trace.h"
#include "console/idle.h"
#include "console/latte/latte.h"
#include "console/memory.h"
#include "console/latte/starbuck.h"
#include "cpu/arm926/jit.h"
#include "cpu/powerpc/cpu.h"
#include "cpu/powerpc/jit.h"
#include "host/profiler.h"
#include "host/radio/usb_air_bridge.h"
#include "host/statedump.h"
#include "host/controller_tables.h"
#include <fstream>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>

namespace console {

namespace {
// Accounting for the hitch report (where host time went when the machine fell behind).
uint64_t g_hitchInsns[3];          // per guest core, per 100 ms report: instructions run outside the idle thread
uint64_t g_loadInsns[3];           // the same per [LOAD] interval
uint64_t g_rounds[7];              // per [LOAD] interval: all, skipped ahead, Starbuck busy, then by number of busy Espresso cores
std::atomic<uint64_t> g_hitchArmNs{0};
uint64_t g_syncTicks = 0, g_syncInstr = 0, g_syncPhases = 0; // rounds in which every Espresso core waited for Starbuck
uint64_t g_waitArmTicks = 0, g_waitPpcTicks = 0;             // waiting for Starbuck's thread / the core threads (host ticks)
uint64_t g_hitchPresentNs = 0, g_hitchSleepNs = 0;

// Espresso cores 0 and 2 on their own host threads, for rounds in which more than one core has
// work. A round is still a round: all three slices start together and the main loop goes on when
// all are done, so the hardware model and the scheduling above see the cores between slices only.
struct PpcWorkers {
    struct W {
        std::atomic<uint32_t> go{0}, done{0};
        std::atomic<bool> sleeping{false};
        std::mutex m; std::condition_variable cv;
        void (*fn)(void*, uint32_t) = nullptr;
        void* ctx = nullptr;
        std::thread th;
    } w[2];
    std::atomic<bool> stop{false};
    uint32_t seq[2] = {0, 0};
    void Loop(int k) {
        host::SetThreadInteractive();
        W& me = w[k];
        uint32_t seen = 0, spins = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const uint32_t g = me.go.load(std::memory_order_acquire);
            if (g == seen) {
                if (++spins < 20000u) { host::CpuRelax(); continue; }
                std::unique_lock<std::mutex> lk(me.m);
                me.sleeping.store(true);
                me.cv.wait(lk, [&] { return stop.load() || me.go.load() != seen; });
                me.sleeping.store(false);
                spins = 0;
                continue;
            }
            spins = 0;
            seen = g;
            me.fn(me.ctx, k == 0 ? 0u : 2u);
            me.done.store(g, std::memory_order_release);
        }
    }
    void Start(int k, void (*fn)(void*, uint32_t), void* ctx) {
        W& me = w[k];
        if (!me.th.joinable()) me.th = std::thread([this, k] { Loop(k); });
        me.fn = fn; me.ctx = ctx;
        // seq_cst, not release: this store and the load of `sleeping` after it pair with the worker's
        // store of `sleeping` and its load of `go` (a Dekker handshake). With a release store x86 lets
        // the load pass it, both sides read the old values, and the worker sleeps through the start.
        me.go.store(++seq[k], std::memory_order_seq_cst);
        if (me.sleeping.load()) { std::lock_guard<std::mutex> lk(me.m); me.cv.notify_one(); }
    }
    void Wait() {
        for (int k = 0; k < 2; k++) while (w[k].done.load(std::memory_order_acquire) != seq[k]) host::CpuRelax();
    }
    void Stop() {
        stop.store(true);
        for (auto& x : w) { { std::lock_guard<std::mutex> lk(x.m); x.cv.notify_one(); } if (x.th.joinable()) x.th.join(); }
    }
};

// Starbuck on its own host thread. The console has two processors side by side; one host thread
// taking turns between them made every burst of system-software work (a title loading) come out
// of the Espresso cores' time. The main loop still owns guest time: each round it grants Starbuck
// the instructions that round is worth (243 MHz against 1.24 GHz), and waits when Starbuck is
// more than kArmMaxBacklog behind. Starbuck is only on its thread while Latte time follows the
// Espresso timebase; before that the main loop runs it itself.
struct ArmThread {
    console::Starbuck& cpu; console::Latte& hw;
    std::atomic<int64_t> granted{0}, consumed{0};
    std::atomic<uint64_t> active{0};      // instructions run, idle skips left out
    std::atomic<bool> hold{true};         // the main loop has Starbuck
    std::atomic<bool> running{false};     // inside RunQuantum
    std::atomic<bool> atIdle{false};      // parked in the system software's idle loop after its last slice
    std::atomic<bool> sleeping{false}, stop{false};
    std::mutex m; std::condition_variable cv;
    std::thread th;
    bool timeIt = false;
    ArmThread(console::Starbuck& c, console::Latte& h) : cpu(c), hw(h) {}
    bool HaveWork() const {
        return stop.load() || (!hold.load() && !hw.DeferredPending() && granted.load() > consumed.load());
    }
    void Loop() {
        host::SetThreadInteractive();
        uint32_t spins = 0;
        while (!stop.load()) {
            if (hold.load() || hw.DeferredPending() || granted.load() <= consumed.load()) {
                // Nothing to run. Spin briefly (grants come every few microseconds while the
                // Espresso cores are busy), then sleep until the main loop has something.
                if (++spins < 4000u) { host::CpuRelax(); continue; }
                std::unique_lock<std::mutex> lk(m);
                sleeping.store(true);
                cv.wait(lk, [&] { return HaveWork(); });
                sleeping.store(false);
                spins = 0;
                continue;
            }
            spins = 0;
            running.store(true);
            if (hold.load()) { running.store(false); continue; }
            const int64_t avail = granted.load() - consumed.load();
            const auto t0 = timeIt ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
            const uint64_t skipped = cpu.idleSkipped;
            uint32_t n = cpu.RunQuantum(uint32_t(std::min<int64_t>(avail, 1024)));
            if (timeIt) g_hitchArmNs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
            if (n == 0) n = uint32_t(avail); // halted
            active.fetch_add(n - uint32_t(cpu.idleSkipped - skipped), std::memory_order_relaxed);
            atIdle.store(idle::StarbuckWaits(cpu));
            consumed.fetch_add(n);
            running.store(false);
        }
    }
    void Kick() { if (sleeping.load()) { std::lock_guard<std::mutex> lk(m); cv.notify_one(); } }
    void Grant(uint32_t n) { granted.fetch_add(n); Kick(); }
    int64_t Backlog() const { return granted.load() - consumed.load(); }
    // The main loop takes Starbuck back: no slice is running or will start until Release().
    void Take() {
        if (hold.load()) return;
        hold.store(true);
        while (running.load()) host::CpuRelax();
        granted.store(consumed.load());
    }
    void Release() {
        if (!hold.load()) return;
        atIdle.store(idle::StarbuckWaits(cpu));
        if (!th.joinable()) th = std::thread([this] { Loop(); });
        hold.store(false);
        Kick();
    }
    void Stop() {
        Take();
        stop.store(true);
        { std::lock_guard<std::mutex> lk(m); cv.notify_one(); }
        if (th.joinable()) th.join();
    }
};
constexpr int64_t kArmMaxBacklog = 2048; // Starbuck instructions: 8 microseconds of console time

}

std::chrono::steady_clock::time_point RunProcessors(Console& board, Host& host) {
    Bus& bus = board.bus;
    Starbuck& cpu = board.starbuck;
    espresso::EspressoCore* const* ppcCores = board.espresso;
    espresso::EspressoCore& ppc0 = *ppcCores[0];
    espresso::EspressoCore& ppc1 = *ppcCores[1];
    espresso::EspressoCore& ppc2 = *ppcCores[2];
    auto elapsedTb = [&] { return board.ElapsedTb(); };
    auto elapsedSteps = [&] { return board.ElapsedSteps(); };
    auto tStart = std::chrono::steady_clock::now();
    uint64_t lastPad = gamepad::ScreenGeneration();
    uint64_t lastRefresh = 0;
    auto tLastPerf = tStart;
    // Console time continues through a reboot, but the measurement window
    // starts again with the new host timestamp.
    const uint64_t initialSteps = elapsedSteps();
    uint64_t perfTb = elapsedTb(), perfPpc = initialSteps, perfFlips = 0;
    auto osdAt = tStart;
    uint64_t osdTb = perfTb, osdFlips = 0;
    double perfSecs = 0.0;
    uint32_t pollTick = 0;
    bool haveRef = false;
    uint64_t refTb = 0;
    auto refWall = tStart;
    bool haveTsfRef = false;
    double refTsfUs = 0.0;
    uint64_t refDrhUs = 0;
    uint32_t refDrhGen = 0;
    uint64_t lastTb = elapsedTb();   // the console's time up to which the Latte's clock has been moved
    espresso::jit::SetWarmRuns(2);
    std::unique_ptr<PpcWorkers> ppcWorkers;
    if (espresso::jit::Enabled() && espresso::jit::SetParallel(true)) ppcWorkers = std::make_unique<PpcWorkers>();
    ArmThread armThread(cpu, bus.HW());
    armThread.timeIt = debug::Value("hitch") != nullptr;
    if (const char* pf = debug::Value("prof")) prof::Start(pf);
    // What the host asks for, a pause. True: stop.
    auto frontEnd = [&]() -> bool {
        if (host.TakeSyncPress()) board.PressSync();
        if (host.TakeEjectPress()) { std::printf("[POWER] the EJECT button is pressed\n"); board.PressEject(); }
        if (host.TakePowerPress()) { std::printf("[POWER] the POWER button is pressed\n"); board.PressPower(); }
        bool quit = host.Service(elapsedTb());
        // Host-side controller setup at the same safe point as a memory dump.
        // Never write to the guest or ship its tables with the application.
        if (board.prepareControllers) {
            board.prepareControllers = false;
            if (!bus.HW().ControllersReady()) {
                armThread.Take();
                if (auto* bytes = bus.GetPhysPtr(Bus::MEM2_BASE, Bus::MEM2_SIZE)) {
                    auto data = ::host::ControllerTables({bytes, Bus::MEM2_SIZE});
                    if (!data.empty()) {
                        const auto path = board.config.root + "/system/console/extension_cipher.bin";
                        std::ofstream file(path, std::ios::binary);
                        file.write(reinterpret_cast<const char*>(data.data()), data.size());
                        file.close();
                        if (file) bus.HW().LoadControllerTables(path);
                    }
                }
            }
        }
        while (host.Paused() && !quit && !host.StopAsked()) {
            armThread.Take();   // released again at the next round
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            quit = host.Service(elapsedTb());
            if (host.HasScreens()) host.ShowScreens();
            haveRef = false;
            haveTsfRef = false;
        }
        return quit || host.StopAsked();
    };
    while (!cpu.halted && !host.StopAsked() && !bus.HW().PowerOffAsked()) {
        // A reset or release of the Espresso cores that Starbuck asked for from its thread.
        if (__builtin_expect(bus.HW().DeferredPending(), 0)) { armThread.Take(); bus.HW().RunDeferred(); }
        if (!ppc1.halted) {
            const bool armThreaded = bus.HW().TimeSlavedActive();
            if (armThreaded) { bus.HW().SetThreaded(true); armThread.Release(); }
            else { armThread.Take(); bus.HW().SetThreaded(ppcWorkers != nullptr); }
            {   // guest-time sync: Latte/LT time follows the PPC timebase (see Latte::TickFromPpcTb)
                uint64_t tbNow = elapsedTb();
                if (bus.HW().TimeSlavedActive() && tbNow > lastTb) bus.HW().TickFromPpcTb(tbNow - lastTb);
                lastTb = tbNow;
            }
            // Safe All-4-CPUs-Idle Time-Warp & Dynamic ARM-Burst:
            // 1) When Starbuck ARM + ALL 3 Espresso cores are idle (user or kernel time-wait)
            //    with no pending IRQs/DECs, fast-forward timebase/DEC/LT_TIMER toward next event.
            // 2) When ARM is actively working while ALL 3 PPC cores are idling/waiting,
            //    give ARM a 4096-step burst so IOS-FS / IOS-NSEC run at full 80+ MIPS!
            // On its thread, Starbuck counts as idle once it has run everything it was granted and
            // stopped in the idle loop with no interrupt waiting; it is granted nothing until one is.
            bool armIdle = armThreaded ? (armThread.atIdle.load() && armThread.Backlog() <= 0 && !bus.HW().HasPendingIRQ())
                                       : (idle::StarbuckWaits(cpu) && !bus.HW().HasPendingIRQ());
            const idle::Round waiting = idle::Survey(ppcCores, bus.HW(), armIdle);
            const bool allPpcUserIdle = waiting.allUserIdle, allPpcAnyIdle = waiting.allAnyIdle;
            const bool allPpcWaitingForArm = waiting.allWaitingForStarbuck;
            const uint32_t minDec = waiting.minDec, busyCores = waiting.busyCores;
            auto advanceWaitingCores = [&](uint32_t jump) {
                idle::AdvanceWaitingCores(ppcCores, jump);
                uint64_t maxTb = board.sharedTb.load(std::memory_order_relaxed);
                for (uint32_t c = 0; c < 3; c++)
                    if (!ppcCores[c]->halted && ppcCores[c]->tb > maxTb) maxTb = ppcCores[c]->tb;
                board.sharedTb.store(maxTb, std::memory_order_release);
            };
            // One round runs each Espresso core for kPpcQuantum instructions and Starbuck for a fifth of
            // that: 1.24 GHz against 243 MHz.
            constexpr uint32_t kPpcQuantum = 640;
            // The slice length sets how finely the cores interleave, which matters when two of them
            // contend (one spinning on a lock the other holds). With at most one core doing work there
            // is nothing to interleave, and a longer slice only spares the host the switching.
            constexpr uint32_t kSoloFactor = 4;
            // (With the cores on their own host threads they interleave for real, whatever the slice.)
            const uint32_t roundQuantum = (busyCores <= 1u || ppcWorkers) ? kPpcQuantum * kSoloFactor : kPpcQuantum;
            g_rounds[0]++;
            if (allPpcAnyIdle) g_rounds[1]++;
            else {
                if (!armIdle) g_rounds[2]++;
                g_rounds[3 + std::min(busyCores, 3u)]++;
            }
            const uint32_t armQuantum = roundQuantum / 5u;
            if (allPpcAnyIdle) {
                uint32_t jump = (minDec < 128u) ? 128u : minDec;
                advanceWaitingCores(jump);
                if (!bus.HW().TimeSlavedActive()) {
                    uint32_t hwTicks = jump >> 5;
                    bus.HW().Tick(hwTicks ? hwTicks : 1u);
                }
            } else if (armThreaded) {
                // Every Espresso core waits for Starbuck (a title loading: the file system and its crypto): a long
                // slice, so that Starbuck is not stopped every few microseconds for a round of this loop. It reaches
                // at most the cores' next decrementer (62.15625 MHz timebase, 243 MHz Starbuck: 864 / 221), and the
                // wait for it ends as soon as Starbuck raises an interrupt for a core (its reply), which the core then
                // takes at once; the rest of the slice runs on beside the cores, as any backlog does.
                const uint32_t untilDec = uint32_t(std::min<uint64_t>(uint64_t(minDec) * 864u / 221u, 65536u));
                const uint32_t armBudget = allPpcWaitingForArm ? std::max({4096u, armQuantum, untilDec}) : armQuantum;
                if (allPpcWaitingForArm) {
                    // Hand it the slice and wait for it, then credit the waiting cores the time it took (as below).
                    const uint64_t a0 = armThread.active.load();
                    armThread.Grant(armBudget);
                    const uint64_t w0 = host::Ticks();
                    auto replied = [&] {
                        for (uint32_t c = 0; c < 3; c++)
                            if (!ppcCores[c]->halted && bus.HW().HasPpcPendingIRQ(c)) return true;
                        return false;
                    };
                    for (uint32_t spin = 0; armThread.Backlog() > 0 && !bus.HW().DeferredPending() && !cpu.halted; spin++) {
                        if ((spin & 63u) == 63u && replied()) break;
                        host::CpuRelax();
                    }
                    g_waitArmTicks += host::Ticks() - w0;
                    g_syncTicks += host::Ticks() - w0; g_syncInstr += armThread.active.load() - a0; g_syncPhases++;
                    if (bus.HW().TimeSlavedActive()) {
                        const uint32_t active = uint32_t(armThread.active.load() - a0);
                        if (active > armQuantum) {
                            const uint32_t ticks = (active - armQuantum) * 221u / 864u;
                            advanceWaitingCores(std::min(ticks, minDec));
                        }
                    }
                } else if (!armIdle) {
                    armThread.Grant(armBudget);
                    if (armThread.Backlog() > kArmMaxBacklog) {
                        const uint64_t w0 = host::Ticks();
                        while (armThread.Backlog() > kArmMaxBacklog && !bus.HW().DeferredPending() && !cpu.halted) host::CpuRelax();
                        g_waitArmTicks += host::Ticks() - w0;
                    }
                }
            } else {
                // Dynamic burst: give ARM 4096 steps when all 3 PPC cores are idling/waiting for ARM
                uint32_t armBudget = allPpcWaitingForArm ? std::max(4096u, armQuantum) : armQuantum;
                static const bool s_hitchArm = debug::Value("hitch") != nullptr;
                auto armT0 = s_hitchArm ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
                const uint64_t skipped = cpu.idleSkipped;
                const uint32_t armDone = cpu.RunQuantum(armBudget);
                if (s_hitchArm) g_hitchArmNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - armT0).count());
                // A long Starbuck burst overlaps the waiting Espresso cores. The
                // regular PPC slice below already covers the first 128 ARM cycles.
                // Credit only additional executed cycles, up to the next DEC.
                // 62.15625 MHz TB / 243 MHz Starbuck = 221 / 864.
                if (allPpcWaitingForArm && bus.HW().TimeSlavedActive()) {
                    const uint32_t active = armDone - uint32_t(cpu.idleSkipped - skipped);
                    if (active > armQuantum) {
                        const uint32_t ticks = (active - armQuantum) * 221u / 864u;
                        advanceWaitingCores(std::min(ticks, minDec));
                    }
                }
            }
            bool allPpcIdle = allPpcUserIdle;
            if (__builtin_expect((++pollTick & 0x1Fu) == 0, 0)) {
                auto now = std::chrono::steady_clock::now();
                {
                    static const bool s_hitch = debug::Value("hitch") != nullptr;
                    // Every 100 ms of host time: if the guest got less than 85% of it, say where the time went.
                    static auto s_prev = now;
                    static uint64_t s_prevSync[3] = {}; static uint64_t s_prevWaitArm = 0, s_prevWaitPpc = 0, s_prevArmActive = 0;
                    static uint64_t s_prevTb = 0, s_prevArm = 0, s_prevJit = 0, s_prevJitN = 0, s_prevGpu = 0, s_prevPresent = 0, s_prevSleep = 0;
                    double ms = s_hitch ? std::chrono::duration<double, std::milli>(now - s_prev).count() : 0.0;
                    static auto s_lastPoll = now;
                    static double s_maxGap = 0.0;
                    if (s_hitch) {
                        double gap = std::chrono::duration<double, std::milli>(now - s_lastPoll).count();
                        if (gap > s_maxGap) s_maxGap = gap;
                        s_lastPoll = now;
                    }
                    if (s_hitch) {   // once a second: how loaded each host thread was
                        static auto s_loadT = now;
                        static uint64_t s_loadTb = 0, s_loadGpu = 0, s_loadFlips = 0, s_loadSleep = 0, s_loadArm = 0, s_loadWait = 0;
                        const double lms = std::chrono::duration<double, std::milli>(now - s_loadT).count();
                        if (lms >= 1000.0) {
                            const uint64_t gpuBusy = bus.HW().Gpu().WorkerBusyNanos(), flips = bus.HW().Gpu().tvFlips_ + bus.HW().WiiDisplayCopies();
                            const uint64_t waitNs = bus.HW().Gpu().CpuWaitNanos();
                            double coreBusy[3];
                            for (int k = 0; k < 3; k++) {
                                // One timebase tick per 20 instructions: a core that never idles runs 20 per tick.
                                coreBusy[k] = 100.0 * double(g_loadInsns[k]) / (20.0 * double(elapsedTb() - s_loadTb) + 1.0);
                                g_loadInsns[k] = 0;
                            }
                            std::printf("[LOAD] at %.1fs: guest %.0f%% | CPU thread busy %.0f%% (ARM %.0f%%, GPU lock wait %.0f%%) | GPU thread busy %.0f%% | %llu TV frames | guest cores busy %.0f/%.0f/%.0f%%\n",
                                        std::chrono::duration<double>(now - tStart).count(),
                                        100.0 * double(elapsedTb() - s_loadTb) / 62156.25 / lms,
                                        100.0 - 100.0 * double(g_hitchSleepNs - s_loadSleep) / 1e6 / lms,
                                        100.0 * double(g_hitchArmNs - s_loadArm) / 1e6 / lms, 100.0 * double(waitNs - s_loadWait) / 1e6 / lms,
                                        100.0 * double(gpuBusy - s_loadGpu) / 1e6 / lms, (unsigned long long)(flips - s_loadFlips),
                                        coreBusy[0], coreBusy[1], coreBusy[2]);
                            std::printf("[ROUNDS] %llu scheduling rounds: %llu skipped ahead (everything idle), %llu with Starbuck busy; Espresso cores busy 0/1/2/3: %llu/%llu/%llu/%llu\n",
                                        (unsigned long long)g_rounds[0], (unsigned long long)g_rounds[1], (unsigned long long)g_rounds[2],
                                        (unsigned long long)g_rounds[3], (unsigned long long)g_rounds[4], (unsigned long long)g_rounds[5], (unsigned long long)g_rounds[6]);
                            for (auto& r : g_rounds) r = 0;
                            s_loadT = now; s_loadTb = elapsedTb(); s_loadGpu = gpuBusy; s_loadFlips = flips; s_loadSleep = g_hitchSleepNs;
                            s_loadArm = g_hitchArmNs; s_loadWait = waitNs;
                        }
                    }
                    if (s_hitch && ms >= 100.0) {
                        double guestMs = double(elapsedTb() - s_prevTb) / 62156.25;
                        uint64_t jitNs = espresso::jit::CompileNanos(), jitN = espresso::jit::CompileCount();
                        uint64_t gpuNs = bus.HW().Gpu().CpuWaitNanos();
                        if (guestMs < ms * 0.85 && bus.HW().TimeSlavedActive()) {
                            double arm = double(g_hitchArmNs - s_prevArm) / 1e6, jit = double(jitNs - s_prevJit) / 1e6;
                            double gpuW = double(gpuNs - s_prevGpu) / 1e6, pres = double(g_hitchPresentNs - s_prevPresent) / 1e6;
                            double slp = double(g_hitchSleepNs - s_prevSleep) / 1e6;
                            std::printf("[HITCH] at %.1fs: %.0f ms host for %.0f ms guest | ARM core %.0f ms, JIT compile %.0f ms (%llu blocks), "
                                        "waiting for GPU thread %.0f ms, present %.0f ms, limiter sleep %.0f ms, PPC code + rest %.0f ms, longest single pass %.1f ms, "
                                        "guest cores busy %.0f/%.0f/%.0f%%, waited for Starbuck %.0f ms (it ran %.1f M instructions), for the core threads %.0f ms; every core waiting: %llu rounds, %.1f ms host for %.1f ms of Starbuck's time\n",
                                        std::chrono::duration<double>(now - tStart).count(), ms, guestMs, arm, jit,
                                        (unsigned long long)(jitN - s_prevJitN), gpuW, pres, slp, ms - (armThreaded ? 0.0 : arm) - jit - gpuW - pres - slp, s_maxGap,
                                        100.0 * double(g_hitchInsns[0]) / (1243125.0 * guestMs + 1.0), 100.0 * double(g_hitchInsns[1]) / (1243125.0 * guestMs + 1.0),
                                        100.0 * double(g_hitchInsns[2]) / (1243125.0 * guestMs + 1.0),
                                        double(g_waitArmTicks - s_prevWaitArm) * host::NanosPerTick() / 1e6, double(armThread.active.load() - s_prevArmActive) / 1e6,
                                        double(g_waitPpcTicks - s_prevWaitPpc) * host::NanosPerTick() / 1e6,
                                        (unsigned long long)(g_syncPhases - s_prevSync[2]), double(g_syncTicks - s_prevSync[0]) * host::NanosPerTick() / 1e6,
                                        double(g_syncInstr - s_prevSync[1]) / 243000.0);
                        }
                        // Count at SD1, without collecting endpoints or payloads.
                        // ARM JIT compilation is included in ARM execution time.
                        static console::BcmSdio::Traffic prevTraffic;
                        static uint64_t prevArmCompile = 0;
                        auto traffic = bus.HW().WifiFrameBytes();
                        const uint64_t armCompile = console::armjit::CompileNanos();
                        if (guestMs < ms * 0.85 || traffic.sent != prevTraffic.sent ||
                            traffic.received != prevTraffic.received) {
                            std::printf("[IOSU] at %.1fs: SD1 tx=%llu rx=%llu bytes, ARM compile %.2f ms\n",
                                        std::chrono::duration<double>(now - tStart).count(),
                                        (unsigned long long)(traffic.sent - prevTraffic.sent),
                                        (unsigned long long)(traffic.received - prevTraffic.received),
                                        double(armCompile - prevArmCompile) / 1e6);
                        }
                        prevTraffic = traffic;
                        prevArmCompile = armCompile;
                        g_hitchInsns[0] = g_hitchInsns[1] = g_hitchInsns[2] = 0;
                        s_prevSync[0] = g_syncTicks; s_prevSync[1] = g_syncInstr; s_prevSync[2] = g_syncPhases;
                        s_prevWaitArm = g_waitArmTicks; s_prevWaitPpc = g_waitPpcTicks; s_prevArmActive = armThread.active.load();
                        s_prev = now; s_prevTb = elapsedTb(); s_prevArm = g_hitchArmNs; s_prevJit = jitNs; s_prevJitN = jitN;
                        s_prevGpu = gpuNs; s_prevPresent = g_hitchPresentNs; s_prevSleep = g_hitchSleepNs;
                        s_maxGap = 0.0;
                    }
                }
                {   // Pace the same timebase that drives Latte and audio DMA. JIT block
                    // boundaries can leave the three cores with different tick counts.
                    if (bus.HW().TimeSlavedActive()) {
                        auto& usbAir = host::radio::UsbAirBridge::Instance();
                        const uint64_t liveTsfUs = usbAir.Active() ? usbAir.EstimatedTsfUs() : 0ull;
                        if (liveTsfUs != 0ull) {
                            uint64_t drhUs = 0; uint32_t drhGen = 0;
                            bus.HW().DrhClock(drhUs, drhGen);
                            if (!haveTsfRef || drhGen != refDrhGen) {
                                haveTsfRef = true;
                                haveRef = false;
                                refTb = elapsedTb();
                                refTsfUs = double(liveTsfUs);
                                refDrhUs = drhUs;
                                refDrhGen = drhGen;
                                usbAir.SetGuestTsfOffsetUs(int64_t(liveTsfUs) - int64_t(drhUs));
                            }
                            const double guestUs = double(elapsedTb() - refTb) * (1e6 / 62156250.0);
                            const double realTsfUs = double(liveTsfUs) - refTsfUs;
                            // Keep a +2.5 ms pacing lead so DrhVideo::Publish (T + 2.5 ms) hits the air right at
                            // frameTime + 0..3 ms, absorbing busy 3D scene GPU spikes well inside the 16.683 ms budget.
                            constexpr double kLeadUs = 2500.0;
                            if (guestUs > realTsfUs + kLeadUs + 500.0) {
                                auto slT0 = now;
                                const double sleepSec = std::min((guestUs - (realTsfUs + kLeadUs) - 200.0) * 1e-6, 0.01);
                                host::PreciseSleep(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(sleepSec)));
                                now = std::chrono::steady_clock::now();
                                g_hitchSleepNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now - slT0).count());
                            } else if (realTsfUs > guestUs + 50000.0) {
                                // Long host hitch (> 50 ms): slip forward by an EXACT integer number of 59.94 Hz
                                // frames (16,683.333 us) so frameTime % 16683 shifts by 0 us and never triggers
                                // the real GamePad's [VOUT] timesync mismatch / LCD +0xC8 vertical wraparound!
                                constexpr double kFrameUs = 1001000.0 / 60.0;
                                const double excessUs = realTsfUs - guestUs - 50000.0;
                                const int64_t skipFrames = int64_t(std::ceil(excessUs / kFrameUs));
                                refTsfUs += double(skipFrames) * kFrameUs;
                                usbAir.SetGuestTsfOffsetUs(int64_t(std::llround(refTsfUs)) - int64_t(refDrhUs));
                            }
                        } else {
                            if (haveTsfRef) { haveTsfRef = false; usbAir.ClearGuestTsfOffset(); }
                            if (!haveRef) { haveRef = true; refTb = elapsedTb(); refWall = now; }
                            double guest = double(elapsedTb() - refTb) / 62156250.0;
                            double wall = std::chrono::duration<double>(now - refWall).count();
                            if (guest > wall + 0.001) {
                                auto slT0 = now;
                                std::this_thread::sleep_for(std::chrono::duration<double>(std::min(guest - wall, 0.02)));
                                now = std::chrono::steady_clock::now();
                                g_hitchSleepNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now - slT0).count());
                            } else if (wall > guest + 0.1) {
                                // Fell behind by more than 100 ms: forget the excess, keep 100 ms to make up.
                                // A short burst (a title loading) is then recovered from the idle time
                                // that follows it, where forgetting everything lost a tenth of a second
                                // each time; a long overload still never turns into a long fast-forward.
                                refWall += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(wall - guest - 0.1));
                            }
                        }
                    } else {
                        if (haveTsfRef) { haveTsfRef = false; host::radio::UsbAirBridge::Instance().ClearGuestTsfOffset(); }
                        haveRef = false;
                    }
                }
                {
                    static auto s_lastCtl = now;
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_lastCtl).count() >= 8) {
                        s_lastCtl = now;
                        if (frontEnd()) break;
                    }
                }
                // Sample scanout on Latte's vertical refresh, independent of the host's frame rate.
                const auto refresh = bus.CompatWindow() ? bus.HW().WiiRefreshes() : bus.HW().Gpu().DisplayRefreshes();
                if (refresh != lastRefresh) {
                    lastRefresh = refresh;
                    const auto t0 = std::chrono::steady_clock::now();
                    if (host.HasScreens()) {
                        lastPad = gamepad::ScreenGeneration();
                        host.ShowScreens();
                    }
                    g_hitchPresentNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
                } else if (host.HasScreens()) {
                    // Present GamePad screen updates immediately when decoded rather than waiting for the next console vsync.
                    const auto padGen = gamepad::ScreenGeneration();
                    if (padGen != lastPad) {
                        static auto s_lastPadPresent = now;
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_lastPadPresent).count() >= 4) {
                            s_lastPadPresent = now;
                            lastPad = padGen;
                            host.ShowScreens();
                        }
                    }
                }
                if (__builtin_expect(host.TakeDumpRequest(), 0)) {
                    armThread.Take(); // released again at the next round
                    ::host::WriteStateDump(board.config.root + "/statedump", bus, cpu, ppcCores, std::chrono::duration<double>(now - tStart).count());
                }
                // The on-screen display's figures, once a second (the same sums as the [PERF] line's).
                if (now - osdAt >= std::chrono::seconds(1)) {
                    const double dt = std::chrono::duration<double>(now - osdAt).count();
                    const uint64_t tb = elapsedTb(), flips = bus.HW().Gpu().tvFlips_ + bus.HW().WiiDisplayCopies();
                    ::host::osd::speedPercent.store(uint32_t(std::lround(100.0 * double(tb - osdTb) / 62156250.0 / dt)), std::memory_order_relaxed);
                    ::host::osd::fpsTenths.store(uint32_t(std::lround(10.0 * double(flips - osdFlips) / dt)), std::memory_order_relaxed);
                    ::host::osd::perfSerial.fetch_add(1, std::memory_order_relaxed);
                    osdAt = now; osdTb = tb; osdFlips = flips;
                }
                if (std::chrono::duration_cast<std::chrono::seconds>(now - tLastPerf).count() >= 5) {
                    tLastPerf = now;
                    double secs = std::chrono::duration<double>(now - tStart).count();
                    uint64_t totalPpc = elapsedSteps();
                    uint64_t totalArm = cpu.instrCount - cpu.idleSkipped;
                    // Guest speed: Espresso timebase ticks (62.156 MHz on hardware) per host second.
                    double dt = secs - perfSecs;
                    double speedPct = dt > 0 ? 100.0 * double(elapsedTb() - perfTb) / 62156250.0 / dt : 0.0;
                    double mipsNow = dt > 0 ? double(totalPpc - perfPpc) / 1e6 / dt : 0.0;
                    perfTb = elapsedTb(); perfPpc = totalPpc; perfSecs = secs;
                    const uint64_t flipsNow = bus.HW().Gpu().tvFlips_ + bus.HW().WiiDisplayCopies();
                    const double fps = dt > 0 ? double(flipsNow - perfFlips) / dt : 0.0; // frames handed to the TV per host second
                    perfFlips = flipsNow;
                    std::printf("[PERF %.1fs] speed %.0f%% of real Wii U time | %.1f fps | PPC %.1f MIPS now (%.1f avg) | ARM %.1f MIPS | PCs: A=%08x P0=%08x P1=%08x P2=%08x\n",
                                secs, speedPct, fps, mipsNow, double(totalPpc - initialSteps) / 1e6 / secs, double(totalArm) / 1e6 / secs,
                                cpu.r[15], ppc0.pc, ppc1.pc, ppc2.pc);
                    std::fflush(stdout);   // Windows buffers a redirected stdout fully: the log keeps up every 5 s
                    static const bool s_jitStats = debug::Value("jit.stats") != nullptr;
                    if (s_jitStats) { espresso::jit::PrintStats(); console::armjit::PrintStats(); }
                    std::fflush(stdout);
                }
            }
            if (allPpcIdle) continue;
            // PPC:ARM work ratio per round. Real hardware: Espresso 1.24 GHz per core vs Starbuck ~243 MHz (~5:1).
            uint32_t ppcBudget = roundQuantum;
            auto runSlice = [&](uint32_t c) {
                auto* core = ppcCores[c];
                if (__builtin_expect(core->halted, 0)) return;
                if (__builtin_expect((core->msr & espresso::MSR_EE) != 0, 1)) {
                    core->CheckInterrupts(bus.HW().HasPpcPendingIRQ(c));
                }
                // Per-core idle throttle: a core sitting in the Cafe OS idle thread only gets a short slice
                // (enough to keep polling and take interrupts), but is credited the full slice of guest time.
                bool coreIdle = idle::CoreWaits(core, bus.HW(), c);
                uint32_t budget = coreIdle ? 16u : ppcBudget;
                const uint32_t sliceBudget = budget;

                while (budget > 0 && !core->halted) {
                    uint32_t ppcPc = core->pc;
                    if (__builtin_expect(espresso::EspressoCore::IsHookPc(ppcPc), 0)) {
                        GuestTrace(core, c);
                        if (!core->Step()) break;
                        budget--;
                    } else {
                        uint32_t n = core->RunQuantum(budget);
                        if (n == 0) break;
                        budget = (n < budget) ? (budget - n) : 0;
                        if ((core->msr & espresso::MSR_EE) != 0 &&
                            (core->decPending || core->iciPending || bus.HW().HasPpcPendingIRQ(c))) {
                            core->CheckInterrupts(bus.HW().HasPpcPendingIRQ(c));
                        }
                    }
                }
                if (!coreIdle) { g_loadInsns[c] += sliceBudget - budget; g_hitchInsns[c] += sliceBudget - budget; }
                if (coreIdle) {
                    uint32_t ran = sliceBudget - budget;
                    if (ran < ppcBudget) core->AdvanceTime(ppcBudget - ran);
                }
            };
            if (ppcWorkers && busyCores >= 2u) {
                // Two or more cores have work: cores 0 and 2 run their slices on their own host threads
                // while this thread runs core 1's, and the round ends when all three are done.
                const auto call = [](void* p, uint32_t c) { (*static_cast<decltype(runSlice)*>(p))(c); };
                ppcWorkers->Start(0, call, &runSlice);
                ppcWorkers->Start(1, call, &runSlice);
                runSlice(1);
                const uint64_t w0 = host::Ticks();
                ppcWorkers->Wait();
                g_waitPpcTicks += host::Ticks() - w0;
            } else {
                for (uint32_t c = 0; c < 3; c++) runSlice(c);
            }
            // Real Espresso hardware clocks all three cores' timebase registers from one shared
            // 62.15625 MHz TBCLK. Keep their timebases lockstep-synchronized across rounds so
            // cross-core timestamps never drift apart or invert from per-core JIT block overshoot.
            {
                bool anyWritten = false;
                uint64_t maxTb = board.sharedTb.load(std::memory_order_relaxed);
                uint64_t minTb = ~0ull;
                for (uint32_t c = 0; c < 3; c++) {
                    if (ppcCores[c]->halted) continue;
                    if (ppcCores[c]->tbWritten) { anyWritten = true; ppcCores[c]->tbWritten = false; }
                    if (ppcCores[c]->tb > maxTb) maxTb = ppcCores[c]->tb;
                    if (ppcCores[c]->tb < minTb) minTb = ppcCores[c]->tb;
                }
                if (anyWritten) {
                    if (minTb != ~0ull) board.sharedTb.store(minTb, std::memory_order_release);
                } else {
                    for (uint32_t c = 0; c < 3; c++) {
                        auto* core = ppcCores[c];
                        if (!core->halted && core->tb < maxTb) core->AdvanceTicks(maxTb - core->tb);
                    }
                    board.sharedTb.store(maxTb, std::memory_order_release);
                }
            }
            // Translator work that had to wait until no core is running.
            if (__builtin_expect(espresso::jit::BarrierPending(), 0)) espresso::jit::Barrier();
            continue;
        }
        // The main processor is still in reset: Starbuck alone.
        // While Espresso is held in reset (e.g. Wii U -> vWii transition), FastForwardToAlarm
        // advances LT_TIMER and DRH without advancing Espresso's timebase. Drop the timebase/TSF
        // pacing anchor so live USB Wi-Fi TSF stays exact during reset and re-anchors cleanly
        // when Espresso wakes up.
        if (haveTsfRef) { haveTsfRef = false; host::radio::UsbAirBridge::Instance().ClearGuestTsfOffset(); }
        haveRef = false;
        armThread.Take();
        cpu.RunQuantum(2048u);
        if (__builtin_expect((++pollTick & 0x3FFu) == 0, 0)) {
            if (frontEnd()) break;
            const auto now = std::chrono::steady_clock::now();
            // Latte is not scanning yet. The GamePad can already be drawing.
            const auto generation = gamepad::ScreenGeneration();
            if (host.HasScreens() && generation != lastPad) { lastPad = generation; host.ShowScreens(); }
            if (__builtin_expect(host.TakeDumpRequest(), 0)) {
                ::host::WriteStateDump(board.config.root + "/statedump", bus, cpu, ppcCores, std::chrono::duration<double>(now - tStart).count());
            }
        }
    }
    armThread.Stop();
    if (ppcWorkers) ppcWorkers->Stop();
    return tStart;
}

void FinishRun(Console& board, std::chrono::steady_clock::time_point tStart, uint64_t initialSteps) {
    Starbuck& cpu = board.starbuck;
    auto elapsedSteps = [&] { return board.ElapsedSteps(); };
    prof::Finish();
    {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
        std::printf("[PERF] %.2fs | PPC: %.1f MIPS | ARM: %.1f MIPS\n", secs, secs > 0.0 ? double(elapsedSteps() - initialSteps) / 1e6 / secs : 0.0,
                    secs > 0.0 ? double(cpu.instrCount - cpu.idleSkipped) / 1e6 / secs : 0.0);
    }
}

}
