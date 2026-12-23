#ifdef SHARED_PROFILE_BUILD
#include "world/loop_observer.h"
#endif
#include "options_state.h"
#include "session_state.h"
#include "ui_state.h"
#include "view_bindings.h"
#include "input/input_state.h"
#include "presentation/frame_rate_policy.h"
#include "presentation/view_state.h"
#include "presentation/win32_view.h"
#include "world/map_state.h"
#include "world/scene_layers.h"
#include "world/world_state.h"
#include <client_symbols_generated.h>
#include <cstdio>
#include <cstring>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

int SessionFromCompositor(void* compObj) {
    if (!uiApiReady || !compObj || GetCurrentThreadId() != mainThread) {
        return UNKNOWN_SESSION;
    }
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        if (compObj == bootstraps[s].compObj && bootstraps[s].stateObj != BootstrapState::Stopped) {
            return s;
        }
        if (const auto* sess = publishedSessions[s].load(std::memory_order_acquire);
            sess && sess->compObj == compObj) {
            return s;
        }
    }
    return primaryHandle && viewApi.target(primaryHandle) == compObj ? 0 : UNKNOWN_SESSION;
}


int SessionFromVisualBus(void* bus) {
    if (!uiApiReady || !bus || GetCurrentThreadId() != mainThread) {
        return UNKNOWN_SESSION;
    }
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        auto* opt = SessionOptionsFor(s);
        if (!opt) continue;
        void* busS = InterlockedCompareExchangePointer(&opt->bus, nullptr, nullptr);
        if (bus == busS && bootstraps[s].stateObj != BootstrapState::Stopped) {
            return s;
        }
    }
    if (primaryHandle) {
        void* compObj = viewApi.target(primaryHandle);
        void* busA = nullptr;
        if (compObj) api.fieldGetValue(compObj, sessionApi.compositorBusField, &busA);
        if (bus == busA) return 0;
    }
    return UNKNOWN_SESSION;
}


PreviousVisualContext EnterVisualContext(int requested, SwitchOrigin origin) {
    // Only the Unity thread owns layers, factories and option mirrors. A worker
    // callback can carry a thread-local owner but must never snapshot these globals.
    if (GetCurrentThreadId() != mainThread) {
        const PreviousVisualContext previous{visualSession, UNKNOWN_SESSION};
        if (IsValidSession(requested)) visualSession = requested;
        return previous;
    }
    PreviousVisualContext prevVal{visualSession, ActiveLayerSlot(), false, false, false, false, false,
                                  activeEntityFactorySession, activeActorConvertersSession, activeStaticMapSession,
                                  activeGenericStaticsSession, {}, outOfContextDevices};
    if (!IsValidSession(requested)) return prevVal;
    if (requested == visualSession) {
        // HandleWithEntityFactory can temporarily borrow another view's factory
        // without switching visualSession. A nested combat or population task has resolved
        // its own owner. Restore the borrowed factory on exit via prevVal.
        if ((origin == SwitchOrigin::Combat || origin == SwitchOrigin::EntityPopulation)
            && IsSecondarySession(requested)
            && activeEntityFactorySession != requested && factoryInitialized[requested]
            && entityFactories[0].references && entityFactories[requested].references
            && IsValidSession(activeEntityFactorySession) && entityFactories[activeEntityFactorySession].references) {
            SwitchEntityFactory(requested);
            prevVal.switchedFactory = true;
            CountCombatEvent(CombatEvent::FactoryRepair);
#ifdef SHARED_PROFILE_BUILD
            if (IsPerfEnabled()) {
                const auto marker = origin == SwitchOrigin::EntityPopulation
                    ? LoopObserver::Marker::PopulationRepair : LoopObserver::Marker::CombatRepair;
                playback.Mark(marker, requested, renderedFrameCount);
            }
#endif
        }
        // The options bridges update chargees directly. Mirror changes in CachedDataService's static flags.
        if (IsSecondarySession(requested)) SyncOptionMirrors(requested);
        return prevVal;
    }
    const int currVal = IsSecondarySession(visualSession) ? visualSession : 0;
    const int destTarget = IsSecondarySession(requested) ? requested : 0;
    if (destTarget != currVal) {
        const bool profile = IsPerfEnabled();
        if (profile) CountPerfSwitch(origin);
        const std::uint64_t tTot = profile ? PerfClock() : 0;
        const std::uint64_t tFab = tTot;
        SwitchVisualLayers(destTarget);
        SyncOptionMirrors(destTarget);

        if (IsSecondarySession(destTarget) && !actorConverters[destTarget] && entityFactoryApiReady
            && bootstraps[destTarget].stateObj != BootstrapState::Stopped) {
            PrepareActorConverters(destTarget);
        }
        if (actorConverters[0]) {
            const int targetConverters = actorConverters[destTarget] ? destTarget : 0;
            if (targetConverters != activeActorConvertersSession) {
                prevVal.previousConverters = activeActorConvertersSession;
                prevVal.switchedConverters = true;
                SwitchActorConverters(targetConverters);
            }
        }

        if (IsSecondarySession(destTarget) && !sessionTileParents && worlds[destTarget].created
            && bootstraps[destTarget].stateObj != BootstrapState::Stopped) {
            PrepareStaticMapState(destTarget);
        }
        if (sessionTileParents && activeStaticMapSession != destTarget) {
            prevVal.previousStaticMap = activeStaticMapSession;
            prevVal.switchedStaticMap = true;
            SwitchStaticMapState(destTarget);
        }
        if (profile) AddPerfSection(PerfSection::FactorySwitch, tFab);

        if (IsSecondarySession(destTarget) && !genericStaticsRefs[destTarget] && genericStaticsApiReady
            && bootstraps[destTarget].stateObj != BootstrapState::Stopped) {
            PrepareGenericStatics(destTarget);
        }
        if (genericStaticsRefs[0]) {
            const int targetStatics = genericStaticsRefs[destTarget] ? destTarget : 0;
            if (targetStatics != activeGenericStaticsSession) {
                const std::uint64_t tStat = profile ? PerfClock() : 0;
                prevVal.previousGenericStatics = activeGenericStaticsSession;
                prevVal.switchedGenericStatics = true;
                SwitchGenericStatics(targetStatics);
                if (profile) AddPerfSection(PerfSection::StaticsSwitch, tStat);
            }
        }

        if (entityFactories[0].references) {
            const int targetFactory = (destTarget == 0 || (factoryInitialized[destTarget] && entityFactories[destTarget].references)) ? destTarget : 0;
            if (targetFactory != activeEntityFactorySession) {
                const std::uint64_t tFab2 = profile ? PerfClock() : 0;
                prevVal.previousFactory = activeEntityFactorySession;
                prevVal.switchedFactory = true;
                SwitchEntityFactory(targetFactory);
                if (profile) AddPerfSection(PerfSection::FactorySwitch, tFab2);
            }
        }

        if (mouseApiReady) {
            void* mouseS = (IsSecondarySession(destTarget) && secondaryKeyboards[destTarget].mouse)
                ? viewApi.target(secondaryKeyboards[destTarget].mouse) : nullptr;
            if (mouseS) {
                const std::uint64_t tSou = profile ? PerfClock() : 0;
                prevVal.previousDevices = ReadCurrentDevices();
                prevVal.switchedMouse = true;
                if (currVal == 0) {
                    outOfContextDevices = prevVal.previousDevices;
                }
                SetCurrentDevices({mouseS, mouseS});
                if (profile) AddPerfSection(PerfSection::MouseSwitch, tSou);
            } else if (IsSecondarySession(currVal)
                       && (outOfContextDevices.mouse || outOfContextDevices.pointer)) {
                const std::uint64_t tSou = profile ? PerfClock() : 0;
                prevVal.previousDevices = ReadCurrentDevices();
                prevVal.switchedMouse = true;
                SetCurrentDevices(outOfContextDevices);
                if (profile) AddPerfSection(PerfSection::MouseSwitch, tSou);
            }
        }
        if (profile) AddPerfSection(PerfSection::TotalSwitch, tTot);
    }
    visualSession = requested;
    return prevVal;
}


void LeaveVisualContext(const PreviousVisualContext& prevVal) {
    if (prevVal.sessionLayers == UNKNOWN_SESSION) {
        visualSession = prevVal.session;
        return;
    }
    const bool switchedLayers = ActiveLayerSlot() != prevVal.sessionLayers;
    const bool actualSwitch = prevVal.switchedFactory || prevVal.switchedGenericStatics
        || prevVal.switchedStaticMap || prevVal.switchedConverters || switchedLayers || prevVal.switchedMouse;
    const bool profile = actualSwitch && IsPerfEnabled();
    const std::uint64_t tTot = profile ? PerfClock() : 0;
    if (prevVal.switchedFactory && entityFactories[0].references && IsValidSession(prevVal.previousFactory)
        && entityFactories[prevVal.previousFactory].references) {
        const std::uint64_t t0 = profile ? PerfClock() : 0;
        SwitchEntityFactory(prevVal.previousFactory);
        if (profile) AddPerfSection(PerfSection::FactorySwitch, t0);
    }
    if (prevVal.switchedGenericStatics && genericStaticsRefs[0] && IsValidSession(prevVal.previousGenericStatics)
        && genericStaticsRefs[prevVal.previousGenericStatics]) {
        const std::uint64_t t0 = profile ? PerfClock() : 0;
        SwitchGenericStatics(prevVal.previousGenericStatics);
        if (profile) AddPerfSection(PerfSection::StaticsSwitch, t0);
    }
    if (prevVal.switchedStaticMap && sessionTileParents) {
        const std::uint64_t t0 = profile ? PerfClock() : 0;
        SwitchStaticMapState(prevVal.previousStaticMap);
        if (profile) AddPerfSection(PerfSection::FactorySwitch, t0);
    }
    if (prevVal.switchedConverters && actorConverters[0] && IsValidSession(prevVal.previousConverters)
        && actorConverters[prevVal.previousConverters]) {
        const std::uint64_t t0 = profile ? PerfClock() : 0;
        SwitchActorConverters(prevVal.previousConverters);
        if (profile) AddPerfSection(PerfSection::FactorySwitch, t0);
    }
    if (switchedLayers) {
        const std::uint64_t t0 = profile ? PerfClock() : 0;
        SwitchVisualLayers(prevVal.sessionLayers);
        if (profile) AddPerfSection(PerfSection::FactorySwitch, t0);
    }
    const int targetOptions = IsSecondarySession(prevVal.session) ? prevVal.session : 0;
    if (optionMirrorsSynced && activeOptionMirrors != targetOptions) {
        SyncOptionMirrors(targetOptions);
    }
    if (prevVal.switchedMouse) {
        const std::uint64_t t0 = profile ? PerfClock() : 0;
        SetCurrentDevices(prevVal.previousDevices);
        outOfContextDevices = prevVal.physicalDevices;
        if (profile) AddPerfSection(PerfSection::MouseSwitch, t0);
    }
    if (tTot) AddPerfSection(PerfSection::TotalSwitch, tTot);
    visualSession = prevVal.session;
}


void InvokeVisualCycle(void* argument, void* compObj, SessionCall call, const void* original,
                        const void* methodInfo) {
    const int session = SessionFromCompositor(compObj);
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::CompositorCycle);
    const std::uint64_t tComp = (call == SessionCall::CompositorCycle && IsValidSession(session)) ? PerfClock() : 0;
    __try {
        if (call == SessionCall::CompositorCycle) {
            Tick(compObj);
            static bool loggedSecondary = false;
            if (IsSecondarySession(session) && !loggedSecondary) {
                loggedSecondary = true;
                LogVerbose("session=compositor_tick_active");
            }
        } else if (IsSecondarySession(session)) {
            static bool loggedInit = false;
            if (!loggedInit) {
                loggedInit = true;
                LogVerbose("session=services_init_isolated");
            }
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
    } __finally {
        if (tComp) {
            AddPerfSection(IsSecondarySession(session) ? PerfSection::SecondaryCompositor : PerfSection::HostCompositor, tComp);
        }
        LeaveVisualContext(prevVal);
    }
}


void HandleVisualEvent(void* bus, std::uintptr_t next, void* message, SessionCall call,
                         const void* original, const void* methodInfo) {
    int session = SessionFromVisualBus(bus);
    if (session != UNKNOWN_SESSION && api.objectGetClass(bus) != uiApi.busClass) {
        session = UNKNOWN_SESSION;
    }
    const std::uint64_t tLoc = (GetCurrentThreadId() == mainThread && IsPerfEnabled()) ? PerfClock() : 0;
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::LocalEvent);
    __try {
        static bool loggedSecondary = false;
        if (IsSecondarySession(session) && !loggedSecondary) {
            loggedSecondary = true;
            LogVerbose("session=local_event_isolated");
        }
        if (call == SessionCall::TypedLocalEvent) {
            reinterpret_cast<void (*)(void*, std::uintptr_t, void*, const void*)>(original)(bus, next, message, methodInfo);
        } else {
            reinterpret_cast<void (*)(void*, std::uintptr_t, const void*)>(original)(bus, next, methodInfo);
        }
    } __finally {
        LeaveVisualContext(prevVal);
        if (tLoc) {
            void* evtObj = call == SessionCall::TypedLocalEvent ? message : reinterpret_cast<void*>(next);
            const char* evtName = evtObj ? api.classGetName(api.objectGetClass(evtObj)) : "?";
            RecordSlowPerfOperation("local_evt", session, evtName, tLoc, 15);
        }
    }
}


void HandleMapUpdate(void* controller, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !worldApiReady || !controller) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(controller, methodInfo);
        return;
    }
    void* objPtr = worldApi.componentGameObject(controller, nullptr);
    if (!viewApi.isAlive(objPtr, nullptr)) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(controller, methodInfo);
        return;
    }
    const int sScene = SessionFromScene(worldApi.objectScene(objPtr, nullptr));
    const auto prevVal = EnterVisualContext(IsSecondarySession(sScene) ? sScene : 0, SwitchOrigin::UpdateMap);
    __try {
        static bool loggedSecondary = false;
        if (IsSecondarySession(sScene) && !loggedSecondary) {
            loggedSecondary = true;
            LogVerbose("entities=map_update_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(controller, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleMapBackgroundMode(void* receiver, const void* original, const void* methodInfo) {
    // PreLoadMap waits for fadeComplete (+0x10). Complete the fade locally and preserve
    // the frame rate at +0x108. The original callbacks disable a process-wide renderer
    // feature and throttle every view.
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && receiver) {
        *reinterpret_cast<std::uint8_t*>(static_cast<char*>(receiver) + 0x10) = 1;
        void* loaderObj = nullptr;
        std::memcpy(&loaderObj, static_cast<const char*>(receiver) + 0x18, sizeof(loaderObj));
        if (loaderObj && mapApiReady && api.objectGetClass(loaderObj) == mapApi.loading.clsPtr) {
            const int currValue = viewApi.targetFrameRate(nullptr);
            const int focus = ForegroundWindowSession();
            if (IsSecondarySession(focus) && focus == lastFrameRateFocus
                && !IsUnfocusedFrameRateCapActive() && FrameRatePolicy::CanLearn(currValue)) {
                views[focus].activeFrameRate = currValue;
                views[focus].activeFrameRateKnown = true;
                unityActiveFrameRate = currValue;
                unityActiveFrameRateKnown = true;
            }
            const bool hasViewFrameRate = IsSecondarySession(focus) && views[focus].activeFrameRateKnown;
            int rate = hasViewFrameRate
                ? views[focus].activeFrameRate
                : (unityActiveFrameRateKnown ? unityActiveFrameRate : currValue);
            if ((!hasViewFrameRate && !FrameRatePolicy::CanLearn(rate)) || rate == 0) rate = -1;
            std::memcpy(static_cast<char*>(loaderObj) + 0x108, &rate, sizeof(rate));
        }
        static bool log = false;
        if (!log) {
            log = true;
            LogVerbose("world=map_transition_non_blocking");
        }
        return;
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(receiver, methodInfo);
}


void HandleMapStateMachine(void* stateMachine, SessionCall call, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !worldApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    size_t offset = 0x18;
    if (call == SessionCall::MapStateMachineEpf10) offset = 0x10;
    else if (call == SessionCall::MapStateMachineUe28) offset = 0x28;
    void* owner = nullptr;
    std::memcpy(&owner, static_cast<const char*>(stateMachine) + offset, sizeof(owner));
    int session = UNKNOWN_SESSION;
    if (owner) {
        if (call == SessionCall::MapStateMachineEpf18 || call == SessionCall::MapStateMachineEpf10) {
            if (api.objectGetClass(owner) == mapApi.loading.clsPtr) {
                void* bus = nullptr;
                api.fieldGetValue(owner, mapApi.loading.busField, &bus);
                session = SessionFromVisualBus(bus);
            }
        } else {
            for (int s = 0; s < MAX_SESSIONS; ++s) {
                if (sessionRenders[s].mapOwner
                    && owner == viewApi.target(sessionRenders[s].mapOwner)) {
                    session = s;
                    break;
                }
            }
        }
    }
    const auto prevVal = EnterVisualContext(session);
    const int prevPreloadUe = uePreloadingSession;
    if (call == SessionCall::MapStateMachineUe28 && IsValidSession(session)) {
        uePreloadingSession = session;
    }
    // The map loader calls the map engine internally. Count only the outer MapLoad.
    static thread_local int mapLoadDepth = 0;
    const bool mapLoadSlot = IsSecondarySession(session) && mapLoadDepth == 0;
    const auto mapLoadStart = mapLoadSlot ? PerfClock() : 0;
    if (IsSecondarySession(session)) ++mapLoadDepth;
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        if (IsValidSession(session) && owner
            && call == SessionCall::MapStateMachineEpf18
            && api.objectGetClass(owner) == mapApi.loading.clsPtr
            && sessionRenders[session].mapOwner) {
            void* render = nullptr;
            api.fieldGetValue(owner, worldApi.renderField, &render);
            if (!render) {
                viewApi.release(sessionRenders[session].mapOwner);
                sessionRenders[session].mapOwner = nullptr;
                if (IsSecondarySession(session)) {
                    worlds[session].show = false;
                }
            }
        }
        if (IsSecondarySession(session)) {
            static bool loggedSecondary = false;
            if (!loggedSecondary) {
                loggedSecondary = true;
                LogVerbose("world=map_loader_isolated");
            }
            if (call == SessionCall::MapStateMachineEpf18 || call == SessionCall::MapStateMachineUe18) {
                worlds[session].layersToSync = true;
                CountPerfLayerSync(LayerSyncOrigin::MapStateMachine);
                worlds[session].nextCheckMs = 0;
            }
        }
        if (call == SessionCall::MapStateMachineUe18 && (!deferredUuMaps.empty() || !deferredMapTextures.empty())) {
            PurgePendingDeferredUuMaps();
        }
    } __finally {
        uePreloadingSession = prevPreloadUe;
        if (IsSecondarySession(session) && mapLoadDepth > 0) --mapLoadDepth;
        if (mapLoadSlot) AddPerfSection(PerfSection::MapLoad, mapLoadStart);
        LeaveVisualContext(prevVal);
    }
}


void HandleMouseDispatch(void* evt, void* panelObj, int pointerId, std::uintptr_t position,
                             SessionCall call, const void* original, const void* methodInfo) {
    const int panelSlot = (GetCurrentThreadId() == mainThread && panelObj) ? SessionFromPanel(panelObj) : 0;
    const bool isSec = IsSecondarySession(panelSlot) && views[panelSlot].window != nullptr;
    if (isSec && views[panelSlot].pointerId > 0 && pointerId == 0) {
        const bool mouseCapture = call == SessionCall::CaptureMouseDispatch
            && worldApiReady && worldApi.pointerCaptured(panelObj, 0, nullptr) != nullptr;
        if (!mouseCapture) {
            pointerId = views[panelSlot].pointerId;
            static bool log = false;
            if (!log) {
                log = true;
                LogVerbose("input=panel_pointer_routed");
            }
        }
    }
    const auto prevVal = isSec
        ? EnterVisualContext(panelSlot, SwitchOrigin::UiPointer)
        : PreviousVisualContext{};
    __try {
        reinterpret_cast<void (*)(void*, void*, int, std::uintptr_t, const void*)>(original)(
            evt, panelObj, pointerId, position, methodInfo);
    } __finally {
        if (isSec) LeaveVisualContext(prevVal);
    }
}


void HandleGroundElementActivation(void* element, const void* original, const void* methodInfo) {
    reinterpret_cast<void (*)(void*, const void*)>(original)(element, methodInfo);
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !worldApiReady || !element) return;
    ApplyGroundLayer(worldApi.componentGameObject(element, nullptr));
}


void HandleBorderArrowStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    void* frustum = nullptr;
    // Unboxed fbe.<LoadArrow>d__25 stores <>4__this at +0x10.
    std::memcpy(&frustum, static_cast<const char*>(stateMachine) + 0x10, sizeof(frustum));
    int session = UNKNOWN_SESSION;
    if (frustum && api.objectGetClass(frustum) == mapApi.frustum.clsPtr) {
        void* bus = nullptr;
        api.fieldGetValue(frustum, mapApi.frustum.busField, &bus);
        session = SessionFromVisualBus(bus);
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        if (IsSecondarySession(session) && frustum && mapApi.frustumArrowField) {
            void* arrowObj = nullptr;
            api.fieldGetValue(frustum, mapApi.frustumArrowField, &arrowObj);
            if (viewApi.isAlive(arrowObj, nullptr)) {
                PlaceSceneVisual(session, worldApi.componentGameObject(arrowObj, nullptr));
            }
            worlds[session].layersToSync = true;
        }
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


int SessionFromCellSelection(void* selection) {
    if (!selection || !mapApiReady || !uiApiReady) return UNKNOWN_SESSION;
    bool isSelection = false;
    for (void* typeSel = api.objectGetClass(selection); typeSel; typeSel = api.classGetParent(typeSel)) {
        if (typeSel == mapApi.cellSelectionClass) {
            isSelection = true;
            break;
        }
    }
    if (!isSelection) return UNKNOWN_SESSION;
    void* render = nullptr;
    api.fieldGetValue(selection, mapApi.selectionRenderField, &render);
    if (!render) return UNKNOWN_SESSION;
    void* clsPtr = api.objectGetClass(render);
    void* mapField = nullptr;
    for (int depthVal = 0; clsPtr && !mapField && depthVal < 3; ++depthVal) {
        for (const auto& entryItem : mapApi.zoneRenders) {
            if (clsPtr == entryItem.clsPtr) {
                mapField = entryItem.mapField;
                break;
            }
        }
        if (!mapField) clsPtr = api.classGetParent(clsPtr);
    }
    if (!mapField) return UNKNOWN_SESSION;
    void* mapObj = nullptr;
    api.fieldGetValue(render, mapField, &mapObj);
    if (!mapObj || api.objectGetClass(mapObj) != mapApi.loading.clsPtr) return UNKNOWN_SESSION;
    void* bus = nullptr;
    api.fieldGetValue(mapObj, mapApi.loading.busField, &bus);
    return SessionFromVisualBus(bus);
}


void HandleCombatStateMachine(void* stateMachine, SessionCall call, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    int session = UNKNOWN_SESSION;
    void* bus = nullptr;
    if (call == SessionCall::CombatPlacementStateMachine) {
        // fxp.<DelayPlacementDisplay>d__9 stores fxp at +0x10, then dwdp leads to fxq and dwdt to fmz.
        void* receiverObj = nullptr;
        std::memcpy(&receiverObj, static_cast<const char*>(stateMachine) + 0x10, sizeof(receiverObj));
        if (receiverObj && api.objectGetClass(receiverObj) == mapApi.networkPlacementClass) {
            void* service = nullptr;
            api.fieldGetValue(receiverObj, mapApi.placementServiceField, &service);
            if (service && api.objectGetClass(service) == mapApi.placementServiceClass) {
                api.fieldGetValue(service, mapApi.placementBusField, &bus);
                session = SessionFromVisualBus(bus);
            }
        }
    } else if (call == SessionCall::CombatPathStateMachine) {
        // fwp.<RefreshPathNextFrame>d__111 stores fwp at +0x10. Its dvxa field points to fmz.
        void* service = nullptr;
        std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x10, sizeof(service));
        if (service && api.objectGetClass(service) == mapApi.combatTurnClass) {
            api.fieldGetValue(service, mapApi.combatTurnBusField, &bus);
            session = SessionFromVisualBus(bus);
        }
    } else if (call == SessionCall::CombatDelayStateMachine) {
        // fwu.fwt.<SetTimeout>b__0 stores its receiver at +0x18 and the dvyz action at +0x20.
        void* timerObj = nullptr;
        std::memcpy(&timerObj, static_cast<const char*>(stateMachine) + 0x18, sizeof(timerObj));
        void* action = nullptr;
        if (timerObj) std::memcpy(&action, static_cast<const char*>(timerObj) + 0x20, sizeof(action));
        void* destTarget = nullptr;
        if (action) api.fieldGetValue(action, mapApi.delegateTargetField, &destTarget);
        if (destTarget) {
            void* targetClass = api.objectGetClass(destTarget);
            if (targetClass == mapApi.combatTurnClass) {
                api.fieldGetValue(destTarget, mapApi.combatTurnBusField, &bus);
            } else if (targetClass == mapApi.combatPreviewClass) {
                api.fieldGetValue(destTarget, mapApi.combatPreviewBusField, &bus);
            } else if (targetClass == mapApi.placementServiceClass) {
                api.fieldGetValue(destTarget, mapApi.placementBusField, &bus);
            } else if (targetClass == mapApi.combatResumeClass) {
                api.fieldGetValue(destTarget, mapApi.combatResumeBusField, &bus);
            }
            if (bus) session = SessionFromVisualBus(bus);
        }
    } else if (call == SessionCall::CombatResumeStateMachine) {
        // fxy.<>c.<<HandleFightResume>b__49_0>d stores fxy in Item1 of the tuple at +0x18.
        void* service = nullptr;
        std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x18, sizeof(service));
        if (service && api.objectGetClass(service) == mapApi.combatResumeClass) {
            api.fieldGetValue(service, mapApi.combatResumeBusField, &bus);
            session = SessionFromVisualBus(bus);
        }
    } else {
        // The fzq listener and delayed stats update store the receiver at +0x10.
        // The OnEnable and OnDisable closures use +0x18.
        const size_t offset = call == SessionCall::CombatPreviewStateMachine18 ? 0x18 : 0x10;
        void* service = nullptr;
        std::memcpy(&service, static_cast<const char*>(stateMachine) + offset, sizeof(service));
        if (service && api.objectGetClass(service) == mapApi.combatPreviewClass) {
            api.fieldGetValue(service, mapApi.combatPreviewBusField, &bus);
            session = SessionFromVisualBus(bus);
        }
    }
    if (call == SessionCall::CombatPlacementStateMachine) {
        CountCombatEvent(IsValidSession(session) ? CombatEvent::Placement : CombatEvent::UnresolvedPlacement);
    }
#ifdef SHARED_PROFILE_BUILD
    if (IsPerfEnabled()) {
        if (call == SessionCall::CombatPlacementStateMachine)
            playback.Mark(LoopObserver::Marker::Placement, session, renderedFrameCount);
        else if (call == SessionCall::CombatPathStateMachine)
            playback.Mark(LoopObserver::Marker::Path, session, renderedFrameCount);
    }
#endif
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::Combat);
    __try {
        if (IsSecondarySession(session)) {
            if (call == SessionCall::CombatPlacementStateMachine && !secondaryCombatPlacementObserved) {
                secondaryCombatPlacementObserved = true;
                LogVerbose("combat=placement_isolated");
            } else if (call == SessionCall::CombatPathStateMachine && !secondaryCombatPathObserved) {
                secondaryCombatPathObserved = true;
                LogVerbose("combat=path_isolated");
            } else if (call == SessionCall::CombatDelayStateMachine && !secondaryCombatDelayObserved) {
                secondaryCombatDelayObserved = true;
                LogVerbose("combat=delay_isolated");
            } else if ((call == SessionCall::CombatPreviewStateMachine || call == SessionCall::CombatPreviewStateMachine18)
                       && !secondaryCombatPreviewObserved) {
                secondaryCombatPreviewObserved = true;
                LogVerbose("combat=spell_preview_isolated");
            }
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleGphSequencerStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    // Unboxed gph.<Run>d__5 stores <>4__this at +0x10.
    void* sequencerObj = nullptr;
    std::memcpy(&sequencerObj, static_cast<const char*>(stateMachine) + 0x10, sizeof(sequencerObj));
    int session = UNKNOWN_SESSION;
    if (sequencerObj) {
        bool hasAny = false;
        for (int s = 1; s < MAX_SESSIONS; ++s) {
            if (!secondaryGphServices[s]) continue;
            void* targetSlot = viewApi.target(secondaryGphServices[s]);
            if (!targetSlot) continue;
            hasAny = true;
            if (sequencerObj == targetSlot) {
                session = s;
                break;
            }
        }
        if (session == UNKNOWN_SESSION && hasAny) {
            session = 0;
        }
    }
    CountSequencerRoute(session, visualSession);
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::Combat);
    __try {
        if (IsSecondarySession(session) && !secondaryGphSequencerObserved) {
            secondaryGphSequencerObserved = true;
            LogVerbose("combat=sequencer_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleCellSelection(void* selection, void* cells, SessionCall call,
                            const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !worldApiReady || !selection) {
        if (call == SessionCall::ClearCellSelection) {
            reinterpret_cast<void (*)(void*, void*, const void*)>(original)(selection, cells, methodInfo);
        } else {
            reinterpret_cast<void (*)(void*, const void*)>(original)(selection, methodInfo);
        }
        return;
    }
    const std::uint64_t tSel = PerfClock();
    const auto prevVal = EnterVisualContext(SessionFromCellSelection(selection), SwitchOrigin::CellSelection);
    // Area rendering inherits the callback's view context and defaults to the host outside it.
    const int session = IsValidSession(visualSession) ? visualSession : 0;
    __try {
        if (call == SessionCall::ClearCellSelection) {
            reinterpret_cast<void (*)(void*, void*, const void*)>(original)(selection, cells, methodInfo);
        } else {
            reinterpret_cast<void (*)(void*, const void*)>(original)(selection, methodInfo);
            if (session == 0) {
                // Batch placement and range changes until the host renders.
                hostCombatTilesToSync = true;
            } else if (activeStaticMapSession == session) {
                if (!secondaryCellSelectionObserved) {
                    secondaryCellSelectionObserved = true;
                    LogVerbose("combat=cell_selection_isolated");
                }
                void* tilesParent = nullptr;
                pointerApi.readStatic(mapApi.staticTilesParentField, &tilesParent);
                if (viewApi.isAlive(tilesParent, nullptr)
                    && worldApi.objectScene(tilesParent, nullptr) != sessionRenders[session].scene) {
                    // ActivationElementSol already assigns each tile's layer. Only the root needs reparenting.
                    AttachMapRoot(session, tilesParent);
                }
            }
        }
    } __finally {
        LeaveVisualContext(prevVal);
        AddPerfSection(PerfSection::CellSelection, tSel);
    }
}


void HandleUpdateCombatInput(void* controller, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !worldApiReady || !controller) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(controller, methodInfo);
        return;
    }
    void* objPtr = worldApi.componentGameObject(controller, nullptr);
    if (!viewApi.isAlive(objPtr, nullptr)) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(controller, methodInfo);
        return;
    }
    const int sScene = SessionFromScene(worldApi.objectScene(objPtr, nullptr));
    const auto prevVal = EnterVisualContext(IsSecondarySession(sScene) ? sScene : 0);
    __try {
        static bool loggedSecondary = false;
        if (IsSecondarySession(sScene) && !loggedSecondary) {
            loggedSecondary = true;
            LogVerbose("combat=input_checker_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(controller, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleStartHealthRegenHh(void* service, std::uint32_t sampleRate, const void* original, const void* methodInfo) {
    // Record the owner of hh before DoHpRegen starts so each continuation can restore its context.
    if (GetCurrentThreadId() == mainThread && service && IsSecondarySession(visualSession)) {
        const int s = visualSession;
        if (!hhHealthRegenSessions[s] || viewApi.target(hhHealthRegenSessions[s]) != service) {
            if (hhHealthRegenSessions[s]) viewApi.release(hhHealthRegenSessions[s]);
            hhHealthRegenSessions[s] = viewApi.keepWeak(service, false);
        }
    }
    reinterpret_cast<void (*)(void*, std::uint32_t, const void*)>(original)(service, sampleRate, methodInfo);
}


void HandleHealthRegenStateMachineHh(void* stateMachine, const void* original, const void* methodInfo) {
    // DoHpRegen resumes outside the view context after UniTask.Delay. The unboxed
    // receiver at +0x18 identifies the session for the static health callback hh.dcpg.
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && stateMachine) {
        void* service = nullptr;
        std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x18, sizeof(service));
        if (service) {
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (hhHealthRegenSessions[s] && viewApi.target(hhHealthRegenSessions[s]) == service) {
                    session = s;
                    break;
                }
            }
        }
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        if (IsSecondarySession(session) && !secondaryHealthRegenObserved) {
            secondaryHealthRegenObserved = true;
            LogVerbose("ui=hp_regen_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleEntityStateMachine(void* stateMachine, SessionCall call, const void* original, const void* methodInfo) {
    // Map and actor tasks resume on PlayerLoopRunner outside the view context.
    // Restore the owner before reading CachedDataService or creating entities in the active scene.
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && entityFactoryApiReady && stateMachine) {
        size_t offset = 0x20;
        if (call == SessionCall::EntityStateMachineEuz10 || call == SessionCall::EntityStateMachineEvh10) {
            offset = 0x10;
        } else if (call == SessionCall::EntityStateMachineEvh28) {
            offset = 0x28;
        }
        const bool isEvh = call == SessionCall::EntityStateMachineEvh20
            || call == SessionCall::EntityStateMachineEvh10
            || call == SessionCall::EntityStateMachineEvh28;
        void* owner = nullptr;
        std::memcpy(&owner, static_cast<const char*>(stateMachine) + offset, sizeof(owner));
        if (owner) {
            void* service = owner;
            if (!isEvh) {
                service = nullptr;
                api.fieldGetValue(owner, entityFactoryApi.populationServiceField, &service);
            }
            if (service) {
                const int s = OwningSecondarySession(service, entityFactoryApi.populationBusField);
                session = IsSecondarySession(s) ? s : 0;
            }
        }
    }
    static thread_local int entPopDepth = 0;
    const bool entitySlot = GetCurrentThreadId() == mainThread && entPopDepth == 0;
    const std::uint64_t tEnt = entitySlot ? PerfClock() : 0;
    if (GetCurrentThreadId() == mainThread) ++entPopDepth;
#ifdef SHARED_PROFILE_BUILD
    if (IsSecondarySession(session) && IsPerfEnabled())
        playback.Mark(LoopObserver::Marker::Population, session, renderedFrameCount);
#endif
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::EntityPopulation);
    __try {
        if (IsSecondarySession(session) && !secondaryEntitiesMachineObserved) {
            secondaryEntitiesMachineObserved = true;
            LogVerbose("entities=population_task_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
        if (GetCurrentThreadId() == mainThread && entPopDepth > 0) --entPopDepth;
        if (entitySlot) AddPerfSection(PerfSection::EntPop, tEnt);
    }
}


void HandleEpaMapTransition(void* service, std::uintptr_t arg, SessionCall call,
                             const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !worldApiReady || !service) {
        if (call == SessionCall::MapTransitionEpa1) {
            reinterpret_cast<void (*)(void*, const void*)>(original)(service, methodInfo);
        } else {
            reinterpret_cast<void (*)(void*, std::uintptr_t, const void*)>(original)(service, arg, methodInfo);
        }
        return;
    }
    int session = UNKNOWN_SESSION;
    if (api.objectGetClass(service) == mapApi.epaTransitionClass) {
        void* cameraService = nullptr;
        api.fieldGetValue(service, mapApi.epaTransitionCameraField, &cameraService);
        if (cameraService) {
            bool hasAny = false;
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (!secondaryEowServices[s]) continue;
                void* eowS = viewApi.target(secondaryEowServices[s]);
                if (!eowS) continue;
                hasAny = true;
                if (cameraService == eowS) {
                    session = s;
                    break;
                }
            }
            if (session == UNKNOWN_SESSION && hasAny) {
                session = 0;
            }
        }
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        if (call == SessionCall::MapTransitionEpa1) {
            reinterpret_cast<void (*)(void*, const void*)>(original)(service, methodInfo);
        } else {
            reinterpret_cast<void (*)(void*, std::uintptr_t, const void*)>(original)(service, arg, methodInfo);
        }
        if (IsSecondarySession(session) && api.objectGetClass(service) == mapApi.epaTransitionClass) {
            void* transition = nullptr;
            api.fieldGetValue(service, mapApi.epaTransitionObjectField, &transition);
            if (viewApi.isAlive(transition, nullptr)) {
                void* obj = worldApi.componentGameObject(transition, nullptr);
                if (PlaceSceneVisual(session, obj) && !secondaryEpaTransitionObserved) {
                    secondaryEpaTransitionObserved = true;
                    LogVerbose("world=map_transition_visual_isolated");
                }
            }
        }
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleResetEvhEntities(void* service, const void* original, const void* methodInfo) {
    // evh.Reset leaves aggression tasks alive across map changes. Cancel dqus (+0x238)
    // and dquu (+0x248) and clear the tracked monsters in dqut (+0x240).
    int s = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && entityFactoryApiReady && service) {
        const int sec = OwningSecondarySession(service, entityFactoryApi.populationBusField);
        s = IsSecondarySession(sec) ? sec : 0;
    }
    const auto prevVal = EnterVisualContext(s);
    __try {
        if (GetCurrentThreadId() == mainThread && service && viewBindings.initialized && worldApiReady) {
            if (viewBindings.evhDqusField && viewBindings.dqusEntriesField && viewBindings.dqusCountField
                && viewBindings.dqusEntryStride > 0 && viewBindings.cancelCts) {
                void* dict = nullptr;
                api.fieldGetValue(service, viewBindings.evhDqusField, &dict);
                if (dict) {
                    void* entries = nullptr;
                    std::int32_t count = 0;
                    api.fieldGetValue(dict, viewBindings.dqusEntriesField, &entries);
                    api.fieldGetValue(dict, viewBindings.dqusCountField, &count);
                    if (entries && count > 0) {
                        const std::uint32_t cap = worldApi.arrayLength(entries);
                        const std::uint32_t limitVal = (static_cast<std::uint32_t>(count) < cap)
                            ? static_cast<std::uint32_t>(count) : cap;
                        const char* base = static_cast<const char*>(entries) + worldApi.arrayHeaderBytes();
                        for (std::uint32_t i = 0; i < limitVal; ++i) {
                            const char* e = base + static_cast<size_t>(i) * static_cast<size_t>(viewBindings.dqusEntryStride);
                            std::int32_t hash = -1;
                            std::memcpy(&hash, e + viewBindings.dqusHashOffset, sizeof(hash));
                            if (hash < 0) continue;
                            void* cts = nullptr;
                            std::memcpy(&cts, e + viewBindings.dqusValueOffset, sizeof(cts));
                            if (cts) viewBindings.cancelCts(cts, nullptr);
                        }
                    }
                    if (viewBindings.dqusClearMethod && pointerApiReady) {
                        void* exc = nullptr;
                        pointerApi.invoke(viewBindings.dqusClearMethod, dict, nullptr, &exc);
                    }
                }
            }
            if (viewBindings.evhDquuField && viewBindings.cancelCts) {
                void* cts = nullptr;
                api.fieldGetValue(service, viewBindings.evhDquuField, &cts);
                if (cts) {
                    viewBindings.cancelCts(cts, nullptr);
                    bootstrapApi.writeRefField(service, viewBindings.evhDquuField, nullptr);
                }
            }
            if (viewBindings.evhDqutField && viewBindings.dqutClearMethod && pointerApiReady) {
                void* col = nullptr;
                api.fieldGetValue(service, viewBindings.evhDqutField, &col);
                if (col) {
                    void* exc = nullptr;
                    pointerApi.invoke(viewBindings.dqutClearMethod, col, nullptr, &exc);
                }
            }
            if (!evhAggroResetObserved) {
                evhAggroResetObserved = true;
                LogVerbose("entities=aggro_reset_active");
            }
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(service, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandlePlayerSpawnStateMachineFdn(void* stateMachine, const void* original, const void* methodInfo) {
    // UniTask.WaitUntil resumes outside the view context. The initial spawn effect
    // (look 3440) would otherwise appear in the host scene.
    int session = UNKNOWN_SESSION;
    void* service = nullptr;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && uiApiReady && stateMachine) {
        std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x10, sizeof(service));
        if (service) {
            void* bus = ReferenceField(service, api.objectGetClass(service), symbols::World_MapVfxBusField);
            if (bus) session = SessionFromVisualBus(bus);
        }
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        if (IsSecondarySession(session) && worlds[session].created) {
            AttachSessionEntityRoots(session);
            if (service) {
                void* vfx = ReferenceField(service, api.objectGetClass(service), symbols::World_MapVfxObjectField);
                PlaceSceneVisual(session, vfx ? EntityGameObject(vfx) : nullptr);
            }
            worlds[session].layersToSync = true;
            worlds[session].nextCheckMs = 0;
            static bool loggedFdn = false;
            if (!loggedFdn) {
                loggedFdn = true;
                LogVerbose("entities=initial_spawn_vfx_isolated");
            }
        }
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


std::uintptr_t HandleSpellEffectEal(void* parameters, void* context, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() == mainThread) CountCombatEvent(CombatEvent::SpellEffect);
    // Return the factory's SerialSequencer. It owns the animation and cleanup steps
    // that remove the effect from its cell.
    void* result = reinterpret_cast<void* (*)(void*, void*, const void*)>(original)(parameters, context, methodInfo);
    if (GetCurrentThreadId() == mainThread && IsSecondarySession(visualSession) && worlds[visualSession].created) {
        const int s = visualSession;
        AttachSessionEntityRoots(s);
        worlds[s].layersToSync = true;
        worlds[s].nextCheckMs = 0;
        SyncSceneLayers(s);
    }
    return reinterpret_cast<std::uintptr_t>(result);
}


#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
