#ifdef SHARED_PROFILE_BUILD
#include "world/loop_observer.h"
#endif
#include "world/map_state.h"
#include "world/skin_deferral.h"
#include "host/host_hooks.h"
#include "log_files.h"
#include "perf_telemetry.h"
#include "performance_metrics.h"
#include "frame_diagnostics.h"
#include "retention.h"
#include "stall_sampler.h"
#include "shared_core_build_generated.h"
#include <algorithm>
#include <cstdio>
#include <psapi.h>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

namespace {

constexpr std::size_t NB_SECTIONS = static_cast<std::size_t>(PerfSection::Count);
constexpr std::size_t kSwitchOriginCount = static_cast<std::size_t>(SwitchOrigin::Count);
constexpr std::size_t kLayerSyncOriginCount = static_cast<std::size_t>(LayerSyncOrigin::Count);
constexpr std::uint64_t kSpikeThresholdUs = 28000;
constexpr std::uint64_t kMajorSpikeThresholdUs = 50000;

struct PerfState {
    HANDLE file = INVALID_HANDLE_VALUE;
    std::uint64_t perfFreq = 0;
    std::atomic<bool> active{false};
    bool initializedFlag = false;

    // Only the main thread updates frame state.
    std::uint64_t firstFrameTicks = 0;
    std::uint64_t prevFrameStart = 0;
    std::uint64_t previousThreadCpu = 0;
    FrameIntervals<NB_SECTIONS> sections{};
    std::uint64_t previousReportUs = 0;
    unsigned limitedFrames = 0;
    FrameWaitGap waitGap{};
    std::array<std::uint32_t, NB_SECTIONS> frameCalls{};
    std::uint32_t frameSwitches = 0;

    // Five-second reporting window.
    std::uint64_t windowStartTicks = 0;
    std::uint32_t frameSamples = 0;
    std::array<std::uint32_t, 10> framesByFocus{}; // 0..8 = A..I, 9 = no game window focused
    int lastWindowCount = 1;
    int lastVisibleCount = 1;
    std::uint64_t lastCpu100ns = 0;
    unsigned logicalCoreCount = 1;
    std::int64_t (*gcHeapSize)() = nullptr;
    std::int64_t (*gcUsedSize)() = nullptr;
    bool (*gcIsIncremental)() = nullptr;
    std::int64_t (*gcMaxSliceNs)() = nullptr;
    std::int64_t lastGcUsed = 0;
    std::uint32_t spikes28Count = 0;
    std::uint32_t spikes50Count = 0;
    SpikeBudget spikes{};
    ManagedDrop largestDrop{};
    RetentionSampler retention;
    struct {
        unsigned matched{}, hostFallback{}, unknown{}, changedView{};
        unsigned placement{}, unresolvedPlacement{}, spellEffects{}, factoryRepairs{}, hostFromView{};
    } routes{};
    std::uint32_t totalSwitches = 0;
    std::uint32_t maxSwitchesPerFrame = 0;
    FrameTimes frameTimes;
    std::uint64_t sumDtUs = 0;
    std::uint32_t maxDtUs = 0;

    std::array<std::uint64_t, NB_SECTIONS> windowTicks{};
    std::array<std::uint64_t, NB_SECTIONS> windowMaxFrameTicks{};
    std::array<std::uint32_t, NB_SECTIONS> windowCalls{};
    std::array<std::uint32_t, kSwitchOriginCount> switchesByOrigin{};
    std::array<std::uint32_t, kLayerSyncOriginCount> syncsByOrigin{};

    // The D3D12 render thread updates these counters concurrently.
    std::atomic<std::uint64_t> rtTotalTicks{0};
    std::atomic<std::uint64_t> rtPresentTicks{0};
    std::atomic<std::uint64_t> rtMaxTotalTicks{0};
    std::atomic<std::uint64_t> rtMaxPresentTicks{0};
    std::atomic<std::uint32_t> rtFrames{0};
    std::atomic<std::uint32_t> rtGpuBusySkips{0};
    std::atomic<std::uint32_t> rtSkips{0};
    std::uint32_t slowOpLogs = 0;

    // Main-thread stall sampling requires PERF=1.
    std::atomic<std::uint64_t> samplerFrameStartTicks{0};
    std::atomic<std::uint64_t> samplerFrameSeq{0};
    std::atomic<std::uint64_t> samplerFirstFrameTicks{0};
    std::atomic<bool> samplerStop{false};
    HANDLE samplerStopEvent = nullptr;
    HANDLE samplerMainThread = nullptr;
    HANDLE samplerThread = nullptr;
    StallModuleTable samplerModules{};
};

PerfState perf{};
std::atomic_flag frameThreadClaimed = ATOMIC_FLAG_INIT;
thread_local bool frameThread = false;
#ifdef SHARED_PROFILE_BUILD
std::atomic<unsigned> bufferCompleted{}, bufferFailed{};
std::uint64_t poseReport{};
#endif

const char* PerfPhaseName(std::size_t phase) noexcept {
    if (phase == FrameWaitGap::FrameBoundary) return "frame";
    switch (static_cast<PerfSection>(phase)) {
    case PerfSection::StaticsSwitch: return "sw_stat";
    case PerfSection::FactorySwitch: return "sw_fab";
    case PerfSection::MouseSwitch: return "sw_sou";
    case PerfSection::TotalSwitch: return "sw";
    case PerfSection::SecondaryLayerSync: return "syncB";
    case PerfSection::HostPoolSync: return "poolA";
    case PerfSection::CellSelection: return "selCell";
    case PerfSection::PhysicsWorld: return "physB";
    case PerfSection::TickB: return "tickB";
    case PerfSection::HostCameraRender: return "camA";
    case PerfSection::SecondaryCameraRender: return "camB";
    case PerfSection::SecondaryPanelRender: return "uiB";
    case PerfSection::HostCompositor: return "compA";
    case PerfSection::SecondaryCompositor: return "compB";
    case PerfSection::ActiveEntitiesSync: return "syncEnt";
    case PerfSection::MapLoad: return "map_load";
    case PerfSection::DeferredPopulation: return "def_pop";
    case PerfSection::UiLoad: return "ui_load";
    case PerfSection::NetGzk: return "net_gzk";
    case PerfSection::EntPop: return "ent_pop";
    case PerfSection::AssetCleanup: return "asset_clean";
    case PerfSection::PreFrame: return "pre_frame";
    case PerfSection::PresentViews: return "present";
    case PerfSection::Count: break;
    }
    return "?";
}

void WritePerfLine(const char* lineBuf) {
    WriteLogLine(perf.file, lineBuf, GetHostConfig().timestampLogEvents);
}

std::uint64_t TicksEnUs(std::uint64_t ticks);

#if defined(_WIN64) && !defined(SHARED_PROFILE_BUILD)
constexpr int StallSampling = 1;
std::size_t CaptureMainThreadStack(std::uint64_t expectedSeq, std::uintptr_t* outFrames, std::size_t maxFrames) noexcept {
    if (!perf.samplerMainThread || !outFrames || maxFrames == 0) return 0;
    const DWORD susp = SuspendThread(perf.samplerMainThread);
    if (susp == static_cast<DWORD>(-1)) return 0;
    std::size_t depth = 0;
    __try {
        if (perf.samplerFrameSeq.load(std::memory_order_acquire) == expectedSeq) {
            alignas(16) CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(perf.samplerMainThread, &ctx)) {
                depth = UnwindContextLockFree(perf.samplerModules, ctx, outFrames, maxFrames);
            }
        }
    } __finally {
        ResumeThread(perf.samplerMainThread);
    }
    return depth;
}

DWORD WINAPI ThreadSamplerStall(LPVOID) {
    StallSamplingState state{};
    std::array<std::uintptr_t, 16> frames{};
    char line[768]{};
    for (;;) {
        const DWORD wait = WaitForSingleObject(perf.samplerStopEvent, 15);
        if (wait == WAIT_OBJECT_0 || perf.samplerStop.load(std::memory_order_acquire)
            || !perf.active.load(std::memory_order_acquire)) {
            break;
        }
        const std::uint64_t startTicks = perf.samplerFrameStartTicks.load(std::memory_order_acquire);
        const std::uint64_t seq = perf.samplerFrameSeq.load(std::memory_order_acquire);
        if (!startTicks || !seq) continue;
        const std::uint64_t nowTicks = PerfClock();
        if (nowTicks <= startTicks) continue;
        const std::uint64_t stallMs = TicksEnUs(nowTicks - startTicks) / 1000ULL;
        const std::uint64_t nowMs = GetTickCount64();
        if (!state.ShouldSample(seq, stallMs, nowMs)) continue;

        const std::size_t depth = CaptureMainThreadStack(seq, frames.data(), frames.size());
        if (depth == 0) continue;
        state.RecordSample(seq, nowMs);

        const std::uint64_t firstTicks = perf.samplerFirstFrameTicks.load(std::memory_order_acquire);
        const std::uint64_t elapsedMs = (firstTicks && nowTicks >= firstTicks)
            ? TicksEnUs(nowTicks - firstTicks) / 1000ULL : 0ULL;
        FormatStallStackLine(line, sizeof(line), seq, stallMs, elapsedMs,
                             perf.samplerModules, frames.data(), depth);
        WritePerfLine(line);
    }
    return 0;
}

void StartStallSampler() noexcept {
    if (perf.samplerThread || !perf.active.load(std::memory_order_acquire)) return;
    HANDLE hMain = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                              FALSE, GetCurrentThreadId());
    if (!hMain) return;
    HANDLE hStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hStop) {
        CloseHandle(hMain);
        return;
    }
    perf.samplerModules.Refresh(moduleHandle);
    perf.samplerStop.store(false, std::memory_order_release);
    perf.samplerMainThread = hMain;
    perf.samplerStopEvent = hStop;
    HANDLE hThread = CreateThread(nullptr, 0, &ThreadSamplerStall, nullptr, 0, nullptr);
    if (!hThread) {
        CloseHandle(hStop);
        CloseHandle(hMain);
        perf.samplerStopEvent = nullptr;
        perf.samplerMainThread = nullptr;
        return;
    }
    perf.samplerThread = hThread;
}

void StopStallSampler() noexcept {
    perf.samplerStop.store(true, std::memory_order_release);
    if (perf.samplerStopEvent) SetEvent(perf.samplerStopEvent);
    if (perf.samplerThread) {
        WaitForSingleObject(perf.samplerThread, 1000);
        CloseHandle(perf.samplerThread);
        perf.samplerThread = nullptr;
    }
    if (perf.samplerStopEvent) {
        CloseHandle(perf.samplerStopEvent);
        perf.samplerStopEvent = nullptr;
    }
    if (perf.samplerMainThread) {
        CloseHandle(perf.samplerMainThread);
        perf.samplerMainThread = nullptr;
    }
    perf.samplerFrameStartTicks.store(0, std::memory_order_release);
    perf.samplerFrameSeq.store(0, std::memory_order_release);
}
#else
constexpr int StallSampling = 0;
void StartStallSampler() noexcept {}
void StopStallSampler() noexcept {}
#endif

std::uint64_t TicksEnUs(std::uint64_t ticks) {
    if (!perf.perfFreq) return 0;
    // Split whole seconds before scaling to avoid overflowing the tick count.
    const std::uint64_t sec = ticks / perf.perfFreq;
    const std::uint64_t remainingBytes = ticks % perf.perfFreq;
    return sec * 1000000ULL + (remainingBytes * 1000000ULL) / perf.perfFreq;
}

void UpdateAtomicMax(std::atomic<std::uint64_t>& destTarget, std::uint64_t fieldVal) {
    auto currItem = destTarget.load(std::memory_order_relaxed);
    while (fieldVal > currItem && !destTarget.compare_exchange_weak(currItem, fieldVal, std::memory_order_relaxed)) {}
}

std::uint64_t CpuTime100ns(bool thread) {
    FILETIME creation{}, output{}, kernelTime{}, user{};
    const BOOL ok = thread
        ? GetThreadTimes(GetCurrentThread(), &creation, &output, &kernelTime, &user)
        : GetProcessTimes(GetCurrentProcess(), &creation, &output, &kernelTime, &user);
    if (!ok) return 0;
    ULARGE_INTEGER k{}, u{};
    k.LowPart = kernelTime.dwLowDateTime;
    k.HighPart = kernelTime.dwHighDateTime;
    u.LowPart = user.dwLowDateTime;
    u.HighPart = user.dwHighDateTime;
    return k.QuadPart + u.QuadPart;
}

void EmitWindowReport(std::uint64_t nowTick, int targetFrameRate, int vsync) {
    if (perf.frameSamples == 0) return;
    const double durationSec = static_cast<double>(nowTick - perf.windowStartTicks) / static_cast<double>(perf.perfFreq);
    const double fps = durationSec > 0.01 ? static_cast<double>(perf.frameSamples) / durationSec : 0.0;

    const auto [p50, p95, p99] = perf.frameTimes.Finish();
    const double dtMoyMs = static_cast<double>(perf.sumDtUs) / (1000.0 * static_cast<double>(perf.frameSamples));
    std::size_t bestIdx = 9;
    std::uint32_t bestSlot = 0;
    for (std::size_t i = 0; i < perf.framesByFocus.size(); ++i) {
        if (perf.framesByFocus[i] > bestSlot) {
            bestSlot = perf.framesByFocus[i];
            bestIdx = i;
        }
    }
    const char focusDominant = (bestIdx < 9) ? static_cast<char>('A' + bestIdx) : '-';

    // Process-wide memory and CPU usage across all views.
    double ramWsMb = -1.0, ramPrivMb = -1.0, residentPrivateMb = -1.0;
    // EX2 extends EX on recent Windows versions. Older SDKs lack its declaration.
    struct ExtendedCounters {
        PROCESS_MEMORY_COUNTERS_EX base;
        SIZE_T privateWorkingSet;
        ULONG64 sharedCommit;
    } memory{};
    auto& pmc = memory.base;
    auto query = [&](DWORD size) {
        pmc.cb = size;
        return K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), size);
    };
    const bool extended = query(sizeof(memory));
    if (extended || query(sizeof(pmc))) {
        ramWsMb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        ramPrivMb = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        if (extended && memory.privateWorkingSet && memory.privateWorkingSet <= pmc.WorkingSetSize)
            residentPrivateMb = static_cast<double>(memory.privateWorkingSet) / (1024.0 * 1024.0);
    }
    DWORD handles = 0;
    const bool haveHandles = GetProcessHandleCount(GetCurrentProcess(), &handles) != FALSE;
    const std::uint64_t currentCpu = CpuTime100ns(false);
    const auto [cpuNormPct, cpuTotalPct] = MeasureCpu(perf.lastCpu100ns, currentCpu,
                                                      durationSec, perf.logicalCoreCount);
    perf.lastCpu100ns = currentCpu;

    const std::uint32_t rtFrames = perf.rtFrames.exchange(0, std::memory_order_relaxed);
    const std::uint32_t gpuBusySkips = perf.rtGpuBusySkips.exchange(0, std::memory_order_relaxed);
    const std::uint32_t rtSkips = perf.rtSkips.exchange(0, std::memory_order_relaxed);
    const std::uint64_t rtTotalUs = TicksEnUs(perf.rtTotalTicks.exchange(0, std::memory_order_relaxed));
    const std::uint64_t rtPresentUs = TicksEnUs(perf.rtPresentTicks.exchange(0, std::memory_order_relaxed));
    const std::uint64_t rtMaxUs = TicksEnUs(perf.rtMaxTotalTicks.exchange(0, std::memory_order_relaxed));
    const std::uint64_t rtMaxPresentUs = TicksEnUs(perf.rtMaxPresentTicks.exchange(0, std::memory_order_relaxed));

    auto moyUs = [](PerfSection s) -> double {
        const auto i = static_cast<std::size_t>(s);
        return perf.frameSamples ? static_cast<double>(TicksEnUs(perf.windowTicks[i])) / static_cast<double>(perf.frameSamples) : 0.0;
    };
    auto maxUs = [](PerfSection s) -> std::uint64_t {
        return TicksEnUs(perf.windowMaxFrameTicks[static_cast<std::size_t>(s)]);
    };
    auto callCount = [](PerfSection s) -> std::uint32_t {
        return perf.windowCalls[static_cast<std::size_t>(s)];
    };

    const double gcHeapMb = perf.gcHeapSize ? static_cast<double>(perf.gcHeapSize()) / (1024.0 * 1024.0) : 0.0;
    const double gcUsedMb = perf.gcUsedSize ? static_cast<double>(perf.lastGcUsed) / (1024.0 * 1024.0) : 0.0;

    LogSample sample(perf.file, GetHostConfig().timestampLogEvents);
    char lineBuf[1024]{};
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "PERF_WIN wins=%d vis=%d focus=%c trames=%u fps=%.1f dt_ms(avg=%.2f p50=%.2f p95=%.2f p99=%.2f max=%.2f) "
        "pics(>28ms=%u >50ms=%u) target=%d vsync=%d RAM_MB(ws=%.0f priv=%.0f) GC_MB(heap=%.0f used=%.0f) CPU(proc=%.1f%% cores=%.1f%%) elapsed_ms=%llu "
        "private_ws_mb=%.0f handles=%ld omitted_spikes=%u limited_frames=%u",
        perf.lastWindowCount, perf.lastVisibleCount, focusDominant, perf.frameSamples, fps, dtMoyMs,
        p50 / 1000.0, p95 / 1000.0, p99 / 1000.0, perf.maxDtUs / 1000.0,
        perf.spikes28Count, perf.spikes50Count, targetFrameRate, vsync,
        ramWsMb, ramPrivMb, gcHeapMb, gcUsedMb, cpuNormPct, cpuTotalPct, TicksEnUs(nowTick - perf.firstFrameTicks) / 1000,
        residentPrivateMb, haveHandles ? static_cast<long>(handles) : -1L, perf.spikes.omitted, perf.limitedFrames);
    sample.Append(lineBuf);

    const auto& drop = perf.largestDrop;
    if (drop.bytes) {
        _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
            "  MANAGED_DROP decrease_mb=%.1f remaining_mb=%.1f frame_ms=%.2f thread_cpu_ms=%.2f",
            static_cast<double>(drop.bytes) / 1048576.0, static_cast<double>(drop.remaining) / 1048576.0,
            static_cast<double>(drop.frameUs) / 1000.0, drop.threadMs);
        sample.Append(lineBuf);
    }

    const double switchesPerFrame = static_cast<double>(perf.totalSwitches) / static_cast<double>(perf.frameSamples);
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  CPU_US/trame bascule=%.0f(max=%llu sw=%.1f/f maxSw=%u | stat=%.0f fab=%.0f sou=%.0f) "
        "syncB=%.0f(n=%u max=%llu) poolA=%.0f(n=%u max=%llu) selCell=%.0f(n=%u max=%llu) "
        "syncEnt=%.0f(n=%u max=%llu)",
        moyUs(PerfSection::TotalSwitch), maxUs(PerfSection::TotalSwitch), switchesPerFrame, perf.maxSwitchesPerFrame,
        moyUs(PerfSection::StaticsSwitch), moyUs(PerfSection::FactorySwitch), moyUs(PerfSection::MouseSwitch),
        moyUs(PerfSection::SecondaryLayerSync), callCount(PerfSection::SecondaryLayerSync), maxUs(PerfSection::SecondaryLayerSync),
        moyUs(PerfSection::HostPoolSync), callCount(PerfSection::HostPoolSync), maxUs(PerfSection::HostPoolSync),
        moyUs(PerfSection::CellSelection), callCount(PerfSection::CellSelection), maxUs(PerfSection::CellSelection),
        moyUs(PerfSection::ActiveEntitiesSync), callCount(PerfSection::ActiveEntitiesSync), maxUs(PerfSection::ActiveEntitiesSync));
    sample.Append(lineBuf);

    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  FRAME_US/trame compA=%.0f compB=%.0f camA=%.0f camB=%.0f uiB=%.0f(max=%llu) physB=%.0f tickB=%.0f | "
        "D3D12_RT(n=%u skip=%u avg=%.0fus max=%lluus fence=0/0us pres=%.0fus maxP=%lluus) "
        "gpu_busy=%u map_load=%.0f(max=%llu) deferred_population=%.0f(max=%llu) "
        "ui_load=%.0f(max=%llu) net_gzk=%.0f(max=%llu) ent_pop=%.0f(max=%llu) asset_clean=%.0f(max=%llu)",
        moyUs(PerfSection::HostCompositor), moyUs(PerfSection::SecondaryCompositor),
        moyUs(PerfSection::HostCameraRender), moyUs(PerfSection::SecondaryCameraRender),
        moyUs(PerfSection::SecondaryPanelRender), maxUs(PerfSection::SecondaryPanelRender),
        moyUs(PerfSection::PhysicsWorld), moyUs(PerfSection::TickB),
        rtFrames, rtSkips,
        rtFrames ? static_cast<double>(rtTotalUs) / static_cast<double>(rtFrames) : 0.0,
        rtMaxUs,
        rtFrames ? static_cast<double>(rtPresentUs) / static_cast<double>(rtFrames) : 0.0,
        rtMaxPresentUs, gpuBusySkips,
        moyUs(PerfSection::MapLoad), maxUs(PerfSection::MapLoad),
        moyUs(PerfSection::DeferredPopulation), maxUs(PerfSection::DeferredPopulation),
        moyUs(PerfSection::UiLoad), maxUs(PerfSection::UiLoad),
        moyUs(PerfSection::NetGzk), maxUs(PerfSection::NetGzk),
        moyUs(PerfSection::EntPop), maxUs(PerfSection::EntPop),
        moyUs(PerfSection::AssetCleanup), maxUs(PerfSection::AssetCleanup));
    sample.Append(lineBuf);

    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  BASCULES_ORIG comp=%u loc=%u net=%u gzk=%u map=%u cam=%u ui=%u cell=%u cbt=%u population=%u aut=%u | "
        "SYNC_ORIG sceneAct=%u rac=%u auto=%u vue=%u ent=%u tmr=%u",
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::CompositorCycle)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::LocalEvent)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::NetworkEvent)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::NetworkStateMachine)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::UpdateMap)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::CameraRender)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::UiPointer)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::CellSelection)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::Combat)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::EntityPopulation)],
        perf.switchesByOrigin[static_cast<std::size_t>(SwitchOrigin::Other)],
        perf.syncsByOrigin[static_cast<std::size_t>(LayerSyncOrigin::ActiveScene)],
        perf.syncsByOrigin[static_cast<std::size_t>(LayerSyncOrigin::MapRoot)],
        perf.syncsByOrigin[static_cast<std::size_t>(LayerSyncOrigin::MapStateMachine)],
        perf.syncsByOrigin[static_cast<std::size_t>(LayerSyncOrigin::ViewInstance)],
        perf.syncsByOrigin[static_cast<std::size_t>(LayerSyncOrigin::SecondaryEntity)],
        perf.syncsByOrigin[static_cast<std::size_t>(LayerSyncOrigin::Timer500ms)]);
    sample.Append(lineBuf);

    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  SEQUENCER matched=%u host_fallback=%u unknown=%u changed_view=%u",
        perf.routes.matched, perf.routes.hostFallback, perf.routes.unknown, perf.routes.changedView);
    sample.Append(lineBuf);
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  COMBAT placement=%u unresolved_placement=%u spell_effects=%u factory_repairs=%u host_from_view=%u",
        perf.routes.placement, perf.routes.unresolvedPlacement, perf.routes.spellEffects,
        perf.routes.factoryRepairs, perf.routes.hostFromView);
    sample.Append(lineBuf);
    perf.routes = {};

#ifdef SHARED_PROFILE_BUILD
    const auto loops = playback.counts;
    playback.counts = {};
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  PLAYBACK same=%u changed=%u moving=%u unchanged=%u held=%u",
        loops.same, loops.changed, loops.moving, loops.unchanged, loops.held);
    sample.Append(lineBuf);
    auto emitPoses = [&](const char* label, LoopObserver::PoseCounts& p) {
        _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
            "  %s direct=%u returns=%u single=%u multi=%u unknown=%u still_multi=%u clamps=%u holds=%u",
            label, p.direct, p.returns, p.single, p.multi, p.unknown, p.stillMulti, p.clamps, p.holds);
        sample.Append(lineBuf);
        p = {};
    };
    emitPoses("POSE_FG", playback.foreground);
    emitPoses("POSE_BG", playback.background);
    for (unsigned i = 0; i < playback.eventCount; ++i) {
        const auto& e = playback.events[i];
        _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
            "  POSE_EVENT kind=%s tick=%llu slot=%d track=%u before=%d after=%d same=%u action_ticks=%llu",
            e.kind, e.tick, e.slot, e.track, e.before, e.after, static_cast<unsigned>(e.same), e.actionTicks);
        sample.Append(lineBuf);
    }
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  POSE_TRACE recorded=%u dropped=%u report=%llu", playback.eventCount, playback.dropped, ++poseReport);
    sample.Append(lineBuf);
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  POSE_WORKERS completed=%u failed=%u",
        bufferCompleted.exchange(0, std::memory_order_relaxed),
        bufferFailed.exchange(0, std::memory_order_relaxed));
    sample.Append(lineBuf);
    playback.eventCount = playback.dropped = 0;
#endif
    const auto skins = TakeSkinActivity();
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "  SKINS immediate=%u queued=%u deduplicated=%u superseded=%u applied=%u skipped=%u "
        "suppressed=%u rebuilt=%u failed=%u",
        skins.immediate, skins.queued, skins.deduplicated, skins.superseded,
        skins.applied, skins.skipped, skins.suppressed, skins.rebuilt, skins.failed);
    sample.Append(lineBuf);

    FormatAssetMemoryDiagnostic(lineBuf, sizeof(lineBuf));
    if (lineBuf[0] != '\0') sample.Append(lineBuf);
    const auto seconds = static_cast<std::uint32_t>((nowTick - perf.firstFrameTicks) / perf.perfFreq);
    if (perf.retention.BeginWindow(seconds, drop.bytes != 0)) {
        auto emit = [&](const char* line) { sample.Append(line); };
        auto one = [](const auto&) { return 1u; };
        perf.retention.Report("animation", deferredAnimatedAssets,
            [](const DeferredAnimatedAsset& item) { return (std::max)(0, item.accountSlot); }, emit);
        perf.retention.Report("map", deferredUuMaps, one, emit);
        perf.retention.Report("texture", deferredMapTextures, one, emit);
        char sprites[320]{};
        FormatManagedHeapDiagnostic(lineBuf, sizeof(lineBuf), sprites, sizeof(sprites));
        if (lineBuf[0] != '\0') sample.Append(lineBuf);
        if (sprites[0] != '\0') sample.Append(sprites);
        FormatUiMemoryDiagnostic(lineBuf, sizeof(lineBuf));
        if (lineBuf[0] != '\0') sample.Append(lineBuf);
    }
    sample.Flush();

    perf.windowStartTicks = nowTick;
    perf.frameSamples = 0;
    perf.framesByFocus = {};
    perf.spikes28Count = 0;
    perf.spikes50Count = 0;
    perf.spikes = {};
    perf.largestDrop = {};
    perf.limitedFrames = 0;
    perf.totalSwitches = 0;
    perf.maxSwitchesPerFrame = 0;
    perf.sumDtUs = 0;
    perf.maxDtUs = 0;
    perf.windowTicks = {};
    perf.windowMaxFrameTicks = {};
    perf.windowCalls = {};
    perf.switchesByOrigin = {};
    perf.syncsByOrigin = {};
}

} // namespace

void InitializePerf() {
    if (perf.initializedFlag) return;
    perf.initializedFlag = true;
    const auto& cfg = GetHostConfig();
    wchar_t perfEnvVal[8]{};
    const DWORD perfLen = GetEnvironmentVariableW(cfg.perfTelemetryEnvVarW, perfEnvVal,
                                                  static_cast<DWORD>(std::size(perfEnvVal)));
    if (cfg.perfOptInByDefault ? (perfLen == 0 || perfEnvVal[0] != L'1') : (perfLen > 0 && perfEnvVal[0] == L'0')) {
        perf.active = false;
        return;
    }
    LARGE_INTEGER freq{};
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return;
    perf.perfFreq = static_cast<std::uint64_t>(freq.QuadPart);

    perf.file = OpenProcessLog(moduleHandle, cfg, cfg.perfFilenameFmt);
    if (perf.file == INVALID_HANDLE_VALUE) return;
    perf.active = true;
    perf.logicalCoreCount = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (HMODULE ga = GetModuleHandleW(L"GameAssembly.dll")) {
        Resolve(ga, "il2cpp_gc_get_heap_size", perf.gcHeapSize);
        Resolve(ga, "il2cpp_gc_get_used_size", perf.gcUsedSize);
        Resolve(ga, "il2cpp_gc_is_incremental", perf.gcIsIncremental);
        Resolve(ga, "il2cpp_gc_get_max_time_slice_ns", perf.gcMaxSliceNs);
    }
    if (perf.gcUsedSize) perf.lastGcUsed = perf.gcUsedSize();
    char gcDiv[16]{}, gcEntire[16]{}, gcInit[32]{};
    if (GetEnvironmentVariableA("GC_FREE_SPACE_DIVISOR", gcDiv, static_cast<DWORD>(sizeof(gcDiv))) == 0) {
        strcpy_s(gcDiv, "def");
    }
    if (GetEnvironmentVariableA("GC_USE_ENTIRE_HEAP", gcEntire, static_cast<DWORD>(sizeof(gcEntire))) == 0) {
        strcpy_s(gcEntire, "def");
    }
    if (GetEnvironmentVariableA("GC_INITIAL_HEAP_SIZE", gcInit, static_cast<DWORD>(sizeof(gcInit))) == 0) {
        strcpy_s(gcInit, "def");
    }
    const double gcHeapBootMb = perf.gcHeapSize
        ? static_cast<double>(perf.gcHeapSize()) / (1024.0 * 1024.0) : 0.0;
    char header[320]{};
    _snprintf_s(header, sizeof(header), _TRUNCATE,
        "PERF_INIT version=v39-gc-tune seuil_pic_ms=28 fenetre_s=5 layer_slicing=1 stall_sampler=%d gc_inc=%d gc_slice_ns=%lld "
        "gc_div=%s gc_entire=%s gc_init=%s gc_boot_mb=%.0f",
        StallSampling, perf.gcIsIncremental ? (perf.gcIsIncremental() ? 1 : 0) : -1,
        perf.gcMaxSliceNs ? static_cast<long long>(perf.gcMaxSliceNs()) : -1LL,
        gcDiv, gcEntire, gcInit, gcHeapBootMb);
    WritePerfLine(header);
    WritePerfLine(CoreBuildLogLine);
    Log("perf=enabled");
}

void ShutdownPerf() {
    perf.active.store(false, std::memory_order_release);
    EnableSkinActivity(false);
    StopStallSampler();
    if (perf.file != INVALID_HANDLE_VALUE) {
        CloseHandle(perf.file);
        perf.file = INVALID_HANDLE_VALUE;
    }
}

bool IsPerfEnabled() noexcept {
    return perf.active.load(std::memory_order_relaxed);
}

void BeginPerfFrame(char focusLetter, int windowCount, int visibleCount, int targetFrameRate, int vsync) {
    if (!perf.active) return;
    if (!frameThread) {
        if (frameThreadClaimed.test_and_set(std::memory_order_relaxed)) return;
        frameThread = true;
    }
    const int previousVisible = perf.lastVisibleCount;
    perf.lastWindowCount = windowCount > 0 ? windowCount : 1;
    perf.lastVisibleCount = (std::max)(visibleCount, 0);
    const std::uint64_t nowTick = PerfClock();
    perf.samplerFrameStartTicks.store(nowTick, std::memory_order_release);
    perf.samplerFrameSeq.fetch_add(1, std::memory_order_release);
    const auto threadCpu = CpuTime100ns(true);
    if (!perf.prevFrameStart) {
        perf.previousThreadCpu = threadCpu;
        perf.firstFrameTicks = nowTick;
        perf.samplerFirstFrameTicks.store(nowTick, std::memory_order_release);
        perf.prevFrameStart = nowTick;
        perf.windowStartTicks = nowTick;
        perf.waitGap.BeginFrame(nowTick);
        perf.lastCpu100ns = CpuTime100ns(false);
        if (perf.gcUsedSize) perf.lastGcUsed = perf.gcUsedSize();
        EnableSkinActivity(true);
        StartStallSampler();
        return;
    }
    perf.waitGap.EndFrame(nowTick);
    const auto lastCpu = perf.previousThreadCpu;
    const double cpuMs = lastCpu && threadCpu >= lastCpu
        ? static_cast<double>(threadCpu - lastCpu) / 10000.0 : -1.0;
    perf.previousThreadCpu = threadCpu;
    const std::uint64_t dtUs64 = TicksEnUs(nowTick - perf.prevFrameStart);
    perf.prevFrameStart = nowTick;
    const auto dtUs = static_cast<std::uint32_t>((std::min)(dtUs64, static_cast<std::uint64_t>(UINT32_MAX)));

    ++perf.frameSamples;
    const std::size_t idxFocus = (focusLetter >= 'A' && focusLetter <= 'I')
        ? static_cast<std::size_t>(focusLetter - 'A') : 9u;
    ++perf.framesByFocus[idxFocus];
    const std::int64_t currGcUsed = perf.gcUsedSize ? perf.gcUsedSize() : 0;
    const std::int64_t gcDeltaUsed = perf.gcUsedSize ? (currGcUsed - perf.lastGcUsed) : 0;
    perf.largestDrop.Observe(perf.lastGcUsed, currGcUsed, dtUs64, cpuMs);
    perf.lastGcUsed = currGcUsed;
    perf.sumDtUs += dtUs;
    if (dtUs > perf.maxDtUs) perf.maxDtUs = dtUs;
    perf.frameTimes.Add(dtUs);

    perf.totalSwitches += perf.frameSwitches;
    if (perf.frameSwitches > perf.maxSwitchesPerFrame) perf.maxSwitchesPerFrame = perf.frameSwitches;

    const bool limited = perf.sections.Limited();
    for (std::size_t i = 0; i < NB_SECTIONS; ++i) {
        const auto ticks = perf.sections.Total(i);
        perf.windowTicks[i] += ticks;
        perf.windowCalls[i] += perf.frameCalls[i];
        if (ticks > perf.windowMaxFrameTicks[i]) {
            perf.windowMaxFrameTicks[i] = ticks;
        }
    }

    if (limited) ++perf.limitedFrames;
    if (dtUs >= kSpikeThresholdUs) {
        ++perf.spikes28Count;
        if (dtUs >= kMajorSpikeThresholdUs) ++perf.spikes50Count;
        if (perf.spikes.Admit(dtUs64, gcDeltaUsed)) {
            auto tUs = [](PerfSection s) { return TicksEnUs(perf.sections.Total(static_cast<std::size_t>(s))); };
            char spikeFlag[1024]{};
            const double gcHeapMb = perf.gcHeapSize ? static_cast<double>(perf.gcHeapSize()) / (1024.0 * 1024.0) : 0.0;
            const double gcDeltaMb = static_cast<double>(gcDeltaUsed) / (1024.0 * 1024.0);
            _snprintf_s(spikeFlag, sizeof(spikeFlag), _TRUNCATE,
                "PERF_SPIKE wins=%d focus=%c dt=%.2fms sw=%u(tot=%lluus stat=%lluus) syncB=%lluus(n=%u) "
                "poolA=%lluus(n=%u) selCell=%lluus(n=%u) compA=%lluus compB=%lluus camA=%lluus camB=%lluus uiB=%lluus physB=%lluus tickB=%lluus syncEnt=%lluus "
                "map_load=%lluus deferred_population=%lluus ui_load=%lluus net_gzk=%lluus ent_pop=%lluus asset_clean=%lluus "
                "pre_frame=%lluus present=%lluus wait_ms=%.2f(%s->%s) "
                "gc_heap=%.0fMB gc_dused=%+.1fMB elapsed_ms=%llu thread_cpu_ms=%.2f gc_used_mb=%.1f limited=%d "
                "vis_before=%d vis_after=%d report_us=%llu",
                perf.lastWindowCount, focusLetter, static_cast<double>(dtUs64) / 1000.0, perf.frameSwitches,
                tUs(PerfSection::TotalSwitch), tUs(PerfSection::StaticsSwitch),
                tUs(PerfSection::SecondaryLayerSync), perf.frameCalls[static_cast<std::size_t>(PerfSection::SecondaryLayerSync)],
                tUs(PerfSection::HostPoolSync), perf.frameCalls[static_cast<std::size_t>(PerfSection::HostPoolSync)],
                tUs(PerfSection::CellSelection), perf.frameCalls[static_cast<std::size_t>(PerfSection::CellSelection)],
                tUs(PerfSection::HostCompositor), tUs(PerfSection::SecondaryCompositor),
                tUs(PerfSection::HostCameraRender), tUs(PerfSection::SecondaryCameraRender),
                tUs(PerfSection::SecondaryPanelRender), tUs(PerfSection::PhysicsWorld), tUs(PerfSection::TickB),
                tUs(PerfSection::ActiveEntitiesSync), tUs(PerfSection::MapLoad),
                tUs(PerfSection::DeferredPopulation), tUs(PerfSection::UiLoad),
                tUs(PerfSection::NetGzk), tUs(PerfSection::EntPop), tUs(PerfSection::AssetCleanup),
                tUs(PerfSection::PreFrame), tUs(PerfSection::PresentViews),
                static_cast<double>(TicksEnUs(perf.waitGap.maxGapTicks)) / 1000.0,
                PerfPhaseName(perf.waitGap.gapAfter), PerfPhaseName(perf.waitGap.gapBefore),
                gcHeapMb, gcDeltaMb, TicksEnUs(nowTick - perf.firstFrameTicks) / 1000,
                cpuMs, perf.gcUsedSize ? static_cast<double>(currGcUsed) / 1048576.0 : -1.0, limited ? 1 : 0,
                previousVisible, perf.lastVisibleCount, perf.previousReportUs);
            WritePerfLine(spikeFlag);
        }
    }

    perf.sections.Reset();
    perf.frameCalls = {};
    perf.frameSwitches = 0;
    perf.waitGap.BeginFrame(nowTick);

    perf.previousReportUs = 0;
    if (TicksEnUs(nowTick - perf.windowStartTicks) >= FrameTimes::WindowUs) {
        const auto reportStart = PerfClock();
        EmitWindowReport(nowTick, targetFrameRate, vsync);
        perf.previousReportUs = TicksEnUs(PerfClock() - reportStart);
    }
}

void AddPerfSection(PerfSection section, std::uint64_t frameStartTicks) {
    if (!perf.active || !frameThread || !frameStartTicks) return;
    const auto idx = static_cast<std::size_t>(section);
    const auto start = (std::max)(frameStartTicks, perf.prevFrameStart);
    const auto end = PerfClock();
    perf.sections.Add(idx, start, end);
    if (section != PerfSection::StaticsSwitch
        && section != PerfSection::FactorySwitch
        && section != PerfSection::MouseSwitch) {
        perf.waitGap.Observe(idx, start, end);
    }
    ++perf.frameCalls[idx];
}

void RecordSlowPerfOperation(const char* phase, int session, const char* detail,
                            std::uint64_t frameStartTicks, std::uint32_t thresholdMs) {
    if (!perf.active.load(std::memory_order_relaxed) || !frameThread || !frameStartTicks) return;
    const std::uint64_t endPos = PerfClock();
    if (endPos <= frameStartTicks) return;
    const std::uint64_t elapsedUs = TicksEnUs(endPos - frameStartTicks);
    if (elapsedUs < static_cast<std::uint64_t>(thresholdMs) * 1000ULL) return;
    constexpr std::uint32_t kMaxSlowOpLogs = 250;
    if (perf.slowOpLogs >= kMaxSlowOpLogs) return;
    ++perf.slowOpLogs;
    const char sessChar = (session >= 0 && session < 9) ? static_cast<char>('A' + session) : '-';
    const std::uint64_t sinceBootMs = perf.firstFrameTicks && endPos >= perf.firstFrameTicks
        ? TicksEnUs(endPos - perf.firstFrameTicks) / 1000ULL : 0ULL;
    char lineBuf[256]{};
    _snprintf_s(lineBuf, sizeof(lineBuf), _TRUNCATE,
        "PERF_SLOW_OP phase=%s session=%c ms=%.2f elapsed_ms=%llu detail=%s",
        phase ? phase : "?", sessChar, static_cast<double>(elapsedUs) / 1000.0,
        sinceBootMs, (detail && detail[0]) ? detail : "?");
    WritePerfLine(lineBuf);
}

#ifdef SHARED_PROFILE_BUILD
void CountAnimatorBuffer(bool completed) noexcept {
    if (IsPerfEnabled())
        (completed ? bufferCompleted : bufferFailed).fetch_add(1, std::memory_order_relaxed);
}
#endif

void CountCombatEvent(CombatEvent event) noexcept {
    if (!frameThread || !perf.active.load(std::memory_order_relaxed)) return;
    switch (event) {
    case CombatEvent::Placement: ++perf.routes.placement; break;
    case CombatEvent::UnresolvedPlacement: ++perf.routes.unresolvedPlacement; break;
    case CombatEvent::SpellEffect: ++perf.routes.spellEffects; break;
    case CombatEvent::FactoryRepair: ++perf.routes.factoryRepairs; break;
    }
}

void CountSequencerRoute(int resolved, int current) noexcept {
    if (!frameThread || !perf.active.load(std::memory_order_relaxed)) return;
    if (IsSecondarySession(resolved)) {
        ++perf.routes.matched;
        if (IsSecondarySession(current) && current != resolved) ++perf.routes.changedView;
    } else if (resolved == 0) {
        ++perf.routes.hostFallback;
        if (IsSecondarySession(current)) ++perf.routes.hostFromView;
    } else {
        ++perf.routes.unknown;
    }
}

void CountPerfSwitch(SwitchOrigin origin) {
    if (!perf.active || !frameThread) return;
    ++perf.frameSwitches;
    ++perf.switchesByOrigin[static_cast<std::size_t>(origin)];
}

void CountPerfLayerSync(LayerSyncOrigin origin) {
    if (!perf.active || !frameThread) return;
    ++perf.syncsByOrigin[static_cast<std::size_t>(origin)];
}

void RecordD3D12RenderThreadPerf(std::uint64_t totalTicks, std::uint64_t presentTicks) {
    if (!perf.active) return;
    perf.rtTotalTicks.fetch_add(totalTicks, std::memory_order_relaxed);
    perf.rtPresentTicks.fetch_add(presentTicks, std::memory_order_relaxed);
    UpdateAtomicMax(perf.rtMaxTotalTicks, totalTicks);
    UpdateAtomicMax(perf.rtMaxPresentTicks, presentTicks);
    perf.rtFrames.fetch_add(1, std::memory_order_relaxed);
}

void RecordD3D12SkipPerf(bool gpuBusy) {
    if (!perf.active) return;
    perf.rtSkips.fetch_add(1, std::memory_order_relaxed);
    if (gpuBusy) perf.rtGpuBusySkips.fetch_add(1, std::memory_order_relaxed);
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
