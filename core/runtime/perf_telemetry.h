#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <windows.h>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

enum class PerfSection : std::size_t {
    StaticsSwitch = 0,
    FactorySwitch,
    MouseSwitch,
    TotalSwitch,
    SecondaryLayerSync,
    HostPoolSync,
    CellSelection,
    PhysicsWorld,
    TickB,
    HostCameraRender,
    SecondaryCameraRender,
    SecondaryPanelRender,
    HostCompositor,
    SecondaryCompositor,
    ActiveEntitiesSync,
    MapLoad,
    DeferredPopulation,
    UiLoad,
    NetGzk,
    EntPop,
    AssetCleanup,
    PreFrame,
    PresentViews,
    Count
};

enum class SwitchOrigin : std::size_t {
    CompositorCycle = 0,
    LocalEvent,
    NetworkEvent,
    NetworkStateMachine,
    UpdateMap,
    CameraRender,
    UiPointer,
    CellSelection,
    Combat,
    EntityPopulation,
    Other,
    Count
};

enum class LayerSyncOrigin : std::size_t {
    ActiveScene = 0,
    MapRoot,
    MapStateMachine,
    ViewInstance,
    SecondaryEntity,
    Timer500ms,
    Count
};

inline std::uint64_t PerfClock() {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart);
}

void InitializePerf();
void ShutdownPerf();
bool IsPerfEnabled() noexcept;
#ifdef SHARED_PROFILE_BUILD
void CountAnimatorBuffer(bool completed) noexcept;
#endif
void BeginPerfFrame(char focusLetter, int windowCount, int visibleCount, int targetFrameRate, int vsync);
void AddPerfSection(PerfSection section, std::uint64_t frameStartTicks);
void RecordSlowPerfOperation(const char* phase, int session, const char* detail,
                            std::uint64_t frameStartTicks, std::uint32_t thresholdMs = 15);
enum class CombatEvent { Placement, UnresolvedPlacement, SpellEffect, FactoryRepair };
void CountCombatEvent(CombatEvent event) noexcept;
void CountSequencerRoute(int resolved, int current) noexcept;
void CountPerfSwitch(SwitchOrigin origin);
void CountPerfLayerSync(LayerSyncOrigin origin);
void RecordD3D12RenderThreadPerf(std::uint64_t totalTicks, std::uint64_t presentTicks);
void RecordD3D12SkipPerf(bool gpuBusy = false);

struct PerfSectionGuard {
    PerfSection section;
    std::uint64_t start;
    bool isActiveFlag;

    explicit PerfSectionGuard(PerfSection s, bool active = true)
        : section(s), start(active ? PerfClock() : 0), isActiveFlag(active) {}
    ~PerfSectionGuard() {
        if (isActiveFlag) AddPerfSection(section, start);
    }
    PerfSectionGuard(const PerfSectionGuard&) = delete;
    PerfSectionGuard& operator=(const PerfSectionGuard&) = delete;
};

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
