#ifdef SHARED_PROFILE_BUILD
#include "world/loop_observer.h"
#endif
#include "ui_state.h"
#include "detached_ui.h"
#include "session_state.h"
#include "session_cleanup_policy.h"
#include "options_state.h"
#include "presentation/view_state.h"
#include "presentation/renderers/gdi_presenter.h"
#include "world/map_state.h"
#include "world/world_state.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include "view_bindings.h"

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

void HandleCompositorAppFocus(void* compObj, bool hasFocus, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() == mainThread && !hasFocus) {
        const int focusS = ForegroundWindowSession();
        if (IsSecondarySession(focusS)) {
            static bool log = false;
            if (!log) {
                log = true;
                LogVerbose("view=unity_focus_loss_ignored");
            }
            if (compObj && compObj == bootstraps[focusS].compObj) {
                reinterpret_cast<void (*)(void*, bool, const void*)>(original)(compObj, true, methodInfo);
            }
            return;
        }
    }
    reinterpret_cast<void (*)(void*, bool, const void*)>(original)(compObj, hasFocus, methodInfo);
}


void HandleQuantityPopupStateMachine(void* stateMachine, bool positioning, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !viewInstancesApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    // QuantityPopup stores <>4__this at +0x18 in UpdateUiPosition and +0x10 in TryFocusInputQuantityField.
    void* popup = nullptr;
    std::memcpy(&popup, static_cast<const char*>(stateMachine) + (positioning ? 0x18 : 0x10), sizeof(popup));
    const int sPopup = popup ? SessionFromViewParent(popup) : 0;
    if (!IsSecondarySession(sPopup)) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    const auto prevVal = EnterVisualContext(sPopup);
    UnityMouseState prevMouseState{};
    bool tempPosition = false;
    if (positioning) {
        Vec3 pos{};
        if (SessionWindowPosition(sPopup, pos)) {
            tempPosition = ApplyTemporaryMousePosition(sPopup, {pos.x, pos.y}, prevMouseState);
        }
    }
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        if (!secondaryQuantityPopupObserved) {
            secondaryQuantityPopupObserved = true;
            LogVerbose("ui=quantity_popup_positioned");
        }
    } __finally {
        if (tempPosition) RestoreMouseState(sPopup, prevMouseState);
        LeaveVisualContext(prevVal);
    }
}


std::uintptr_t HandleDragAndDropRoot(void* manipulator, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() == mainThread && mapApiReady && worldApiReady && manipulator
        && api.objectGetClass(manipulator) == mapApi.dragAndDropClass) {
        void* bus = nullptr;
        api.fieldGetValue(manipulator, mapApi.dragAndDropBusField, &bus);
        const int s = SessionFromVisualBus(bus);
        if (IsSecondarySession(s)) {
            if (const auto* session = publishedSessions[s].load(std::memory_order_acquire);
                session && IsInstanceAlive(session->secondaryDocument, sessionApi.documentClass)) {
                if (void* rootNode = worldApi.documentRootElement(session->secondaryDocument, nullptr)) {
                    if (!secondaryDragObjectObserved) {
                        secondaryDragObjectObserved = true;
                        LogVerbose("ui=drag_root_isolated");
                    }
                    return reinterpret_cast<std::uintptr_t>(rootNode);
                }
            }
        }
    }
    return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
}


std::uintptr_t HandleContextMenuRoot(void* service, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() == mainThread && mapApiReady && worldApiReady && service
        && api.objectGetClass(service) == mapApi.contextMenuClass) {
        void* cells = nullptr;
        api.fieldGetValue(service, mapApi.contextMenuCellsField, &cells);
        const int s = cells ? SessionFromMapService(mapApi.cells, cells) : 0;
        if (IsSecondarySession(s)) {
            if (const auto* session = publishedSessions[s].load(std::memory_order_acquire);
                session && IsInstanceAlive(session->secondaryDocument, sessionApi.documentClass)) {
                if (void* rootNode = worldApi.documentRootElement(session->secondaryDocument, nullptr)) {
                    if (!secondaryContextMenuObserved) {
                        secondaryContextMenuObserved = true;
                        LogVerbose("ui=context_menu_root_isolated");
                    }
                    return reinterpret_cast<std::uintptr_t>(rootNode);
                }
            }
        }
    }
    return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
}


void HandleUiMapDragStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !uiApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    // Unboxed fhw.<OnMouseDrag>d__192 stores <>4__this at +0x10.
    void* uiMap = nullptr;
    std::memcpy(&uiMap, static_cast<const char*>(stateMachine) + 0x10, sizeof(uiMap));
    int mapSlot = 0;
    // Both the map and minimap derive from fhw. An exact class check would route
    // the next drag update to the host's mouse.
    bool isUiMap = false;
    for (void* type = uiMap ? api.objectGetClass(uiMap) : nullptr; type; type = api.classGetParent(type)) {
        if (type == mapApi.fhwUiMapClass) {
            isUiMap = true;
            break;
        }
    }
    if (isUiMap) {
        void* element = nullptr;
        if (mapApi.fhwUiMapDragElementField) {
            api.fieldGetValue(uiMap, mapApi.fhwUiMapDragElementField, &element);
        }
        if (!element) api.fieldGetValue(uiMap, mapApi.fhwUiMapElementField, &element);
        void* panelObj = element && uiApi.visualElementPanel ? uiApi.visualElementPanel(element, nullptr) : nullptr;
        if (panelObj) mapSlot = SessionFromPanel(panelObj);
    }
    if (!IsSecondarySession(mapSlot)) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    const auto prevVal = EnterVisualContext(mapSlot);
    UnityMouseState prevMouseState{};
    bool tempMouse = false;
    Vec3 pos{};
    if (SessionWindowPosition(mapSlot, pos)) {
        tempMouse = ApplyTemporaryMouseState(
            mapSlot, {pos.x, pos.y}, static_cast<std::uint16_t>(views[mapSlot].win32Buttons), prevMouseState);
    } else if (views[mapSlot].window) {
        tempMouse = ApplyTemporaryMouseState(
            mapSlot, {views[mapSlot].lastWin32Position.x, ViewHeight(mapSlot) - 1.0f - views[mapSlot].lastWin32Position.y},
            static_cast<std::uint16_t>(views[mapSlot].win32Buttons), prevMouseState);
    }
    __try {
        if (!secondaryUiMapDragObserved) {
            secondaryUiMapDragObserved = true;
            LogVerbose("ui=map_drag_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        if (tempMouse) RestoreMouseState(mapSlot, prevMouseState);
        LeaveVisualContext(prevVal);
    }
}


void HandleColorPickerStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !uiApiReady || !worldApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    // Unboxed ColorPicker.<UpdateMousePosition>d__19 stores <>4__this at +0x10.
    // The loop awaits UniTask.NextFrame() outside any session context, then polls
    // Mouse.current.leftButton.isPressed, Mouse.current.position, and Screen.width/height.
    void* colorPicker = nullptr;
    std::memcpy(&colorPicker, static_cast<const char*>(stateMachine) + 0x10, sizeof(colorPicker));
    void* panelObj = (colorPicker && IsVisualElement(colorPicker) && uiApi.visualElementPanel)
        ? uiApi.visualElementPanel(colorPicker, nullptr) : nullptr;
    const int s = panelObj ? SessionFromPanel(panelObj) : 0;
    if (!IsSecondarySession(s)) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    const auto prevVal = EnterVisualContext(s);
    UnityMouseState prevMouseState{};
    bool tempMouse = false;
    Vec3 pos{};
    if (SessionWindowPosition(s, pos)) {
        tempMouse = ApplyTemporaryMouseState(
            s, {pos.x, pos.y}, static_cast<std::uint16_t>(views[s].win32Buttons), prevMouseState);
    } else if (views[s].window) {
        tempMouse = ApplyTemporaryMouseState(
            s, {views[s].lastWin32Position.x, ViewHeight(s) - 1.0f - views[s].lastWin32Position.y},
            static_cast<std::uint16_t>(views[s].win32Buttons), prevMouseState);
    }
    __try {
        static bool colorPickerBObserve = false;
        if (!colorPickerBObserve) {
            colorPickerBObserve = true;
            LogVerbose("ui=color_picker_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        if (tempMouse) RestoreMouseState(s, prevMouseState);
        LeaveVisualContext(prevVal);
    }
}


void HandleContextMenuFocusStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !uiApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    // DofusContextualMenuRoot.<ConsoleBackInteractive>d__60 stores <>4__this at +0x10.
    void* menuRoot = nullptr;
    std::memcpy(&menuRoot, static_cast<const char*>(stateMachine) + 0x10, sizeof(menuRoot));
    void* panelObj = menuRoot && uiApi.visualElementPanel ? uiApi.visualElementPanel(menuRoot, nullptr) : nullptr;
    const int session = panelObj ? SessionFromPanel(panelObj) : UNKNOWN_SESSION;
    const auto prevVal = EnterVisualContext(session);
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleViewStateMachine(void* stateMachine, SessionCall call, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !viewInstancesApiReady || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }
    // In 3.7.14.18, RefreshDisplayLater, ShopUi and four OptionTabUi tasks store
    // the view at +0x10. OptionTabUi.<OnSelectCategory>d__60 uses +0x18.
    const size_t offset = call == SessionCall::OptionsTabStateMachine18 ? 0x18 : 0x10;
    void* viewObj = nullptr;
    std::memcpy(&viewObj, static_cast<const char*>(stateMachine) + offset, sizeof(viewObj));
    if (call == SessionCall::TooltipLoopStateMachine && viewObj) {
        // MarketPrice+f stores the chart view in <>4__this at +0x10.
        std::memcpy(&viewObj, static_cast<const char*>(viewObj) + 0x10, sizeof(viewObj));
    }
    const int session = viewObj ? SessionFromViewParent(viewObj) : UNKNOWN_SESSION;
    const auto prevVal = EnterVisualContext(session);
    __try {
        if (call == SessionCall::CharacterHealthStateMachine && IsSecondarySession(session) && !secondaryCharacterHealthObserved) {
            secondaryCharacterHealthObserved = true;
            LogVerbose("ui=hp_refresh_isolated");
        }
        if (call == SessionCall::ShopPageStateMachine && IsSecondarySession(session) && !secondaryShopPageObserved) {
            secondaryShopPageObserved = true;
            LogVerbose("ui=shop_page_isolated");
        }
        if ((call == SessionCall::OptionsTabStateMachine10 || call == SessionCall::OptionsTabStateMachine18)
            && IsSecondarySession(session) && !secondaryOptionsTabObserved) {
            secondaryOptionsTabObserved = true;
            LogVerbose("options=tab_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandlePanelBlur(void* panelObj, const void* original, const void* methodInfo) {
    // The shared EventSystem and other panels can call Blur on this panel.
    // Only its own window should trigger FocusOut and close its context menus.
    if (panelObj && GetCurrentThreadId() == mainThread && pointerApiReady) {
        const int s = SessionFromPanel(panelObj);
        if (IsSecondarySession(s) && views[s].window && visualSession != s) {
            if (!secondaryPanelBlurIgnoredObserved) {
                secondaryPanelBlurIgnoredObserved = true;
                LogVerbose("ui=out_of_context_panel_blur_ignored");
            }
            return;
        }
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(panelObj, methodInfo);
}


std::uintptr_t HandleSessionWindowHwnd(const void* original, const void* methodInfo) {
    // EnumThreadWindows returns every view on the Unity thread in Z order.
    // Resolve the owner explicitly so titles, icons and notifications reach the right window.
    if (GetCurrentThreadId() == mainThread) {
        if (IsSecondarySession(visualSession) && views[visualSession].window) {
            if (!secondaryWindowHwndObserved) {
                secondaryWindowHwndObserved = true;
                LogVerbose("view=window_hwnd_isolated");
            }
            return reinterpret_cast<std::uintptr_t>(views[visualSession].window);
        }
        if (unityPrimaryWindow && ActiveWindowCount() > 1) {
            return reinterpret_cast<std::uintptr_t>(unityPrimaryWindow);
        }
    }
    return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
}


void HandleWindowTitleEyb(void* service, void* title, const void* original, const void* methodInfo) {
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && mapApiReady && uiApiReady && service
        && api.objectGetClass(service) == mapApi.eybTitleClass) {
        void* bus = nullptr;
        api.fieldGetValue(service, mapApi.eybTitleBusField, &bus);
        session = SessionFromVisualBus(bus);
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(service, title, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleWindowIconStateMachineEyb(void* stateMachine, const void* original, const void* methodInfo) {
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && mapApiReady && uiApiReady && stateMachine) {
        // Unboxed ReApplyIconLatter stores <>4__this at +0x10.
        void* service = nullptr;
        std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x10, sizeof(service));
        if (service && api.objectGetClass(service) == mapApi.eybTitleClass) {
            void* bus = nullptr;
            api.fieldGetValue(service, mapApi.eybTitleBusField, &bus);
            session = SessionFromVisualBus(bus);
        }
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleInitExuTextService(void* stateMachine, const void* original, const void* methodInfo) {
    // Floating text initialization creates its container in the active scene.
    // The receiver is at +0x18 unboxed and +0x28 boxed.
    reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !worldApiReady || !stateMachine) {
        return;
    }
    void* service = nullptr;
    std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x18, sizeof(service));
    if (!service) return;
    int foundSlot = 0;
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        if (secondaryExuServices[s] && service == viewApi.target(secondaryExuServices[s])) {
            foundSlot = s;
            break;
        }
    }
    if (!IsSecondarySession(foundSlot)) return;
    void* parentTf = nullptr;
    api.fieldGetValue(service, mapApi.exuTextsParentField, &parentTf);
    if (!viewApi.isAlive(parentTf, nullptr)) return;
    void* obj = worldApi.componentGameObject(parentTf, nullptr);
    if (viewApi.isAlive(obj, nullptr) && worldApi.objectScene(obj, nullptr) != sessionRenders[foundSlot].scene) {
        AttachMapRoot(foundSlot, obj);
        if (!secondaryFloatingTextsObserved) {
            secondaryFloatingTextsObserved = true;
            LogVerbose("world=floating_texts_isolated");
        }
    }
}


void HandlePostProcessUpdate(void* parameters, const void* original, const void* methodInfo) {
    // Replaying shader globals before RenderCameraStack must leave VolumeProfile effects intact.
    if (replayingShaderGlobals) {
        return;
    }
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && mapApiReady
        && IsValidSession(visualSession)) {
        // Capture the refraction flag at +0x19 before the effects controller resets it.
        void* ue = sessionRenders[visualSession].mapOwner
            ? viewApi.target(sessionRenders[visualSession].mapOwner) : nullptr;
        void* tu = nullptr;
        if (ue && mapApi.ueRenderedTuField) api.fieldGetValue(ue, mapApi.ueRenderedTuField, &tu);
        if (tu && mapApi.tuRefractionField) {
            std::uint8_t flag = 0;
            api.fieldGetValue(tu, mapApi.tuRefractionField, &flag);
            tuRefractionFlag[visualSession] = flag;
        }
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(parameters, methodInfo);
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive()) {
        lastShaderGlobalsSession = -1;
    }
}


void HandleGuardTuGlobalTextures(void* dict, void* tu, const void* original, const void* methodInfo) {
    // The map loader reuses its wind and wave dictionaries. Keep the populated ones
    // in the session snapshot and give the loader empty replacements to avoid duplicate keys.
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && dict && tu && mapApiReady && pointerApiReady) {
        int idx = -1;
        for (int i = 0; i < MAX_SESSIONS; ++i) {
            void* ue = sessionRenders[i].mapOwner
                ? viewApi.target(sessionRenders[i].mapOwner) : nullptr;
            void* tuSession = nullptr;
            if (ue) api.fieldGetValue(ue, mapApi.ueRenderedTuField, &tuSession);
            if (tuSession == tu) {
                idx = i;
                break;
            }
        }
        if (idx < 0 && IsValidSession(visualSession)) {
            idx = visualSession;
        }
        void* windDict = nullptr;
        void* wavesDict = nullptr;
        api.fieldGetValue(tu, mapApi.tuWindDictField, &windDict);
        api.fieldGetValue(tu, mapApi.tuWavesDictField, &wavesDict);
        void* dictField = dict == windDict ? mapApi.tuWindDictField
            : (dict == wavesDict ? mapApi.tuWavesDictField : nullptr);
        if (idx >= 0 && dictField) {
            void* newDict = pointerApi.allocObject(mapApi.tuTexDictClass);
            void* exc = nullptr;
            if (newDict) {
                pointerApi.invoke(mapApi.tuTexDictCtor, newDict, nullptr, &exc);
            }
            if (newDict && !exc) {
                void* snap = tuGlobalsSnapshot[idx] ? viewApi.target(tuGlobalsSnapshot[idx]) : nullptr;
                if (!snap) {
                    snap = pointerApi.allocObject(mapApi.tuClass);
                    if (snap) {
                        if (tuGlobalsSnapshot[idx]) viewApi.release(tuGlobalsSnapshot[idx]);
                        tuGlobalsSnapshot[idx] = viewApi.keep(snap, false);
                    }
                }
                if (snap) {
                    // Copy only value fields for wind, waves, noise and flags using IL2CPP metadata.
                    for (const auto& cv : mapApi.tuValueFields) {
                        std::memcpy(static_cast<char*>(snap) + cv.offset,
                                    static_cast<const char*>(tu) + cv.offset, cv.byteSize);
                    }
                    if (mapApi.tuRefractionField && bootstrapApiReady) {
                        std::uint8_t flag = tuRefractionFlag[idx];
                        bootstrapApi.writeField(snap, mapApi.tuRefractionField, &flag);
                    }
                    void* noiseTex = nullptr;
                    void* postProc = nullptr;
                    api.fieldGetValue(tu, mapApi.tuNoiseTexField, &noiseTex);
                    api.fieldGetValue(tu, mapApi.tuPostProcessField, &postProc);
                    bootstrapApi.writeRefField(snap, mapApi.tuNoiseTexField, noiseTex);
                    bootstrapApi.writeRefField(snap, mapApi.tuPostProcessField, postProc);
                    bootstrapApi.writeRefField(snap, dictField, dict);
                    bootstrapApi.writeRefField(tu, dictField, newDict);
                    lastShaderGlobalsSession = -1;
                    return;
                }
            }
        }
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(dict, methodInfo);
}


std::uintptr_t HandleAcquireExuFloatingText(void* service, const void* original, const void* methodInfo) {
    if (service) SweepFloatingItems(0, service);
    // Both new and pooled text elements need the owning session's layer and parent scene.
    void* element = reinterpret_cast<void* (*)(void*, const void*)>(original)(service, methodInfo);
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && mapApiReady && worldApiReady && service) {
        int foundSlot = 0;
        for (int s = 1; s < MAX_SESSIONS; ++s) {
            if (secondaryExuServices[s] && service == viewApi.target(secondaryExuServices[s])) {
                foundSlot = s;
                break;
            }
        }
        if (IsSecondarySession(foundSlot)) {
            void* parentTf = nullptr;
            api.fieldGetValue(service, mapApi.exuTextsParentField, &parentTf);
            if (viewApi.isAlive(parentTf, nullptr)) {
                void* objParent = worldApi.componentGameObject(parentTf, nullptr);
                if (viewApi.isAlive(objParent, nullptr)
                    && worldApi.objectScene(objParent, nullptr) != sessionRenders[foundSlot].scene) {
                    AttachMapRoot(foundSlot, objParent);
                }
            }
            if (viewApi.isAlive(element, nullptr)) {
                void* obj = worldApi.componentGameObject(element, nullptr);
                if (viewApi.isAlive(obj, nullptr)) {
                    if (worldApi.objectScene(obj, nullptr) != sessionRenders[foundSlot].scene) {
                        AttachMapRoot(foundSlot, obj);
                    } else {
                        ApplyLayerToHierarchy(obj, SessionLayer(foundSlot));
                    }
                    if (!secondaryFloatingTextsObserved) {
                        secondaryFloatingTextsObserved = true;
                        LogVerbose("world=floating_texts_isolated");
                    }
                }
            }
        }
    }
    return reinterpret_cast<std::uintptr_t>(element);
}


void HandleAddStyledTextComponent(void* element, const void* original, const void* methodInfo) {
    // AddTextComponent creates child SpriteRenderers that also need the session layer.
    reinterpret_cast<void (*)(void*, const void*)>(original)(element, methodInfo);
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && worldApiReady && viewApi.isAlive(element, nullptr)) {
        void* obj = worldApi.componentGameObject(element, nullptr);
        if (viewApi.isAlive(obj, nullptr)) {
            const int s = SessionFromScene(worldApi.objectScene(obj, nullptr));
            if (IsSecondarySession(s)) {
                ApplyLayerToHierarchy(obj, SessionLayer(s));
            }
        }
    }
}


void HandleResetEobDebugConsole(void* service, const void* original, const void* methodInfo) {
    // Only the host owns QuantumConsole (+0x48). Resetting a missing console during
    // a server switch would abort the remaining service resets.
    if (!service) return;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive()) {
        void* bus = nullptr;
        void* console = nullptr;
        std::memcpy(&bus, static_cast<const char*>(service) + 0x10, sizeof(bus));
        std::memcpy(&console, static_cast<const char*>(service) + 0x48, sizeof(console));
        const int s = bus ? SessionFromVisualBus(bus) : UNKNOWN_SESSION;
        if (!console || IsSecondarySession(s)) {
            static bool loggedResetIgnore = false;
            if (!loggedResetIgnore) {
                loggedResetIgnore = true;
                LogVerbose("session=debug_console_reset_skipped");
            }
            return;
        }
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(service, methodInfo);
}


namespace {

void ClearEwmIconsBeforeReset(void* service) {
    if (!service || !viewBindings.initialized || !worldApiReady
        || !viewBindings.ewmDraiField || !viewBindings.draiEntriesField || !viewBindings.draiCountField
        || viewBindings.draiEntryStride <= 0 || !viewBindings.removeIconEntityEwm) {
        return;
    }
    void* dict = nullptr;
    api.fieldGetValue(service, viewBindings.ewmDraiField, &dict);
    if (!dict) return;
    void* entries = nullptr;
    std::int32_t count = 0;
    api.fieldGetValue(dict, viewBindings.draiEntriesField, &entries);
    api.fieldGetValue(dict, viewBindings.draiCountField, &count);
    if (!entries || count <= 0) return;
    const std::uint32_t cap = worldApi.arrayLength(entries);
    const std::uint32_t limitVal = (static_cast<std::uint32_t>(count) < cap)
        ? static_cast<std::uint32_t>(count) : cap;
    if (limitVal == 0) return;
    std::vector<std::int64_t> ids;
    ids.reserve(static_cast<size_t>(limitVal));
    const char* base = static_cast<const char*>(entries) + worldApi.arrayHeaderBytes();
    for (std::uint32_t i = 0; i < limitVal; ++i) {
        const char* e = base + static_cast<size_t>(i) * static_cast<size_t>(viewBindings.draiEntryStride);
        std::int32_t hash = -1;
        std::memcpy(&hash, e + viewBindings.draiHashOffset, sizeof(hash));
        if (hash < 0) continue;
        std::int64_t id = 0;
        std::memcpy(&id, e + viewBindings.draiKeyOffset, sizeof(id));
        ids.push_back(id);
    }
    for (const std::int64_t id : ids) {
        viewBindings.removeIconEntityEwm(service, id, nullptr);
    }
    if (!ids.empty() && !ewmIconsResetObserved) {
        ewmIconsResetObserved = true;
        LogVerbose("world=entity_icons_reset_active");
    }
}

} // namespace


void HandleResetEwmIcons(void* service, const void* original, const void* methodInfo) {
    // Detach child icons before pooling containers so old aggression markers cannot reappear.
    int s = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && mapApiReady && service) {
        const int sec = OwningSecondarySession(service, mapApi.ewmIconsBusField);
        s = IsSecondarySession(sec) ? sec : 0;
    }
    const auto prevVal = EnterVisualContext(s);
    __try {
        if (GetCurrentThreadId() == mainThread) {
            ClearEwmIconsBeforeReset(service);
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(service, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


std::uintptr_t HandleCreateEntityIconContainer(void* parent, const void* original, const void* methodInfo) {
    void* container = reinterpret_cast<void* (*)(void*, const void*)>(original)(parent, methodInfo);
    if (container && parent && GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && worldApiReady) {
        void* objParent = worldApi.componentGameObject(parent, nullptr);
        if (viewApi.isAlive(objParent, nullptr)) {
            const int s = SessionFromScene(worldApi.objectScene(objParent, nullptr));
            if (IsSecondarySession(s)) {
                void* containerObj = worldApi.componentGameObject(container, nullptr);
                if (viewApi.isAlive(containerObj, nullptr)) {
                    ApplyLayerToHierarchy(containerObj, SessionLayer(s));
                }
            }
        }
    }
    return reinterpret_cast<std::uintptr_t>(container);
}


void HandleServiceBusStateMachine(void* stateMachine, SessionCall call, const void* original, const void* methodInfo) {
    int session = UNKNOWN_SESSION;
    const bool allowWithoutWorld = call == SessionCall::SpellListUpdateStateMachine
        || call == SessionCall::EntityStateUpdateStateMachine;
    if (GetCurrentThreadId() == mainThread && (IsSecondaryWorldActive() || allowWithoutWorld)
        && viewBindings.initialized && stateMachine) {
        size_t offset = 0x10;
        void* busField = nullptr;
        void** cachedBusField = nullptr;
        switch (call) {
        case SessionCall::CreatureModeStateMachineExt:
            offset = 0x10;
            busField = viewBindings.extBusField;
            break;
        case SessionCall::CreatureModeStateMachineExt18:
            offset = 0x18;
            busField = viewBindings.extBusField;
            break;
        case SessionCall::CreatureZoomStateMachineExq:
            offset = 0x10;
            busField = viewBindings.extBusField;
            break;
        case SessionCall::CombatCacheStateMachineFxw10:
            offset = 0x10;
            busField = viewBindings.fxwBusField;
            break;
        case SessionCall::CombatCacheStateMachineFxw18:
            offset = 0x18;
            busField = viewBindings.fxwBusField;
            break;
        case SessionCall::CombatTooltipStateMachineFyu:
            offset = 0x10;
            busField = viewBindings.fyuBusField;
            break;
        case SessionCall::SpellListUpdateStateMachine:
            offset = 0x10;
            busField = viewBindings.spellListBusField;
            cachedBusField = &viewBindings.spellListBusField;
            break;
        case SessionCall::EntityStateUpdateStateMachine:
            offset = 0x18;
            busField = viewBindings.entityStateBusField;
            cachedBusField = &viewBindings.entityStateBusField;
            break;
        case SessionCall::CombatMoveZoneStateMachine:
            offset = 0x10;
            busField = viewBindings.moveZoneBusField;
            cachedBusField = &viewBindings.moveZoneBusField;
            break;
        default:
            break;
        }
        void* service = nullptr;
        std::memcpy(&service, static_cast<const char*>(stateMachine) + offset, sizeof(service));
        if (call == SessionCall::CreatureZoomStateMachineExq) {
            // exq.<RefreshAfterZoom>d__13 stores exq at +0x10, and exq stores the creature mode service at +0x10.
            void* serviceCreature = nullptr;
            if (service) {
                std::memcpy(&serviceCreature, static_cast<const char*>(service) + 0x10, sizeof(serviceCreature));
            }
            service = (serviceCreature && viewBindings.extClass
                       && api.objectGetClass(serviceCreature) == viewBindings.extClass)
                ? serviceCreature : nullptr;
        }
        if (!busField && cachedBusField && service && viewBindings.busClass && optionsStateApiReady) {
            for (void* c = api.objectGetClass(service); c && !busField; c = api.classGetParent(c)) {
                void* iter = nullptr;
                while (void* f = optionsStateApi.nextField(c, &iter)) {
                    if ((optionsStateApi.fieldFlags(f) & 0x10) != 0) continue;
                    const void* t = optionsStateApi.getFieldType(f);
                    if (t && viewApi.classFromType(t) == viewBindings.busClass) {
                        busField = f;
                        *cachedBusField = f;
                        break;
                    }
                }
            }
        }
        if (busField && service) {
            const int s = OwningSecondarySession(service, busField);
            session = IsSecondarySession(s) ? s : 0;
            if (call == SessionCall::SpellListUpdateStateMachine && IsSecondarySession(s)) {
                static bool spellListBObserve = false;
                if (!spellListBObserve) {
                    spellListBObserve = true;
                    LogVerbose("spells=update_next_frame_isolated");
                }
            }
            if (call == SessionCall::EntityStateUpdateStateMachine && IsSecondarySession(s)) {
#ifdef SHARED_PROFILE_BUILD
                if (IsPerfEnabled()) playback.Mark(LoopObserver::Marker::Refresh, s, renderedFrameCount);
#endif
                static bool secondaryEntityStateObserved = false;
                if (!secondaryEntityStateObserved) {
                    secondaryEntityStateObserved = true;
                    LogVerbose("combat=entity_state_refresh_isolated");
                }
            }
            if (call == SessionCall::CombatMoveZoneStateMachine && IsSecondarySession(s)) {
                static bool secondaryMoveZoneObserved = false;
                if (!secondaryMoveZoneObserved) {
                    secondaryMoveZoneObserved = true;
                    LogVerbose("combat=movement_area_refresh_isolated");
                }
            }
        }
    }
    // An entity refresh can resume inside an entity callback that temporarily
    // borrowed a different factory without changing the visual session.
    const auto origin = call == SessionCall::EntityStateUpdateStateMachine
        ? SwitchOrigin::Combat : SwitchOrigin::Other;
    const auto prevVal = EnterVisualContext(session, origin);
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleCombatCarryStepStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    // Carry/Throw combat steps await UniTask.WaitUntil then resume outside session context.
    // Both state machines store their display class at +0x18 with carrier/carried AnimatedEntity at +0x10/+0x18.
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive()
        && worldApiReady && entityFactoryApiReady && stateMachine) {
        void* context = nullptr;
        std::memcpy(&context, static_cast<const char*>(stateMachine) + 0x18, sizeof(context));
        if (context) {
            for (const size_t entityOffset : {static_cast<size_t>(0x10), static_cast<size_t>(0x18)}) {
                void* entity = nullptr;
                std::memcpy(&entity, static_cast<const char*>(context) + entityOffset, sizeof(entity));
                void* objPtr = EntityGameObject(entity);
                if (viewApi.isAlive(objPtr, nullptr)) {
                    const int s = SessionFromScene(worldApi.objectScene(objPtr, nullptr));
                    if (IsValidSession(s)) {
                        session = s;
                        break;
                    }
                }
            }
        }
    }
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::Combat);
    __try {
        if (IsSecondarySession(session)) {
            static bool secondaryCarryObserved = false;
            if (!secondaryCarryObserved) {
                secondaryCarryObserved = true;
                LogVerbose("combat=carry_step_isolated");
            }
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandlePrepareTooltipManipulator(void* manipulator, const void* original, const void* methodInfo) {
    // The UI Toolkit timer runs outside the view context. Restore it before reading
    // UIActionBar.s_items or attaching the tooltip.
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && uiApiReady && manipulator) {
        void* destTarget = nullptr;
        if (viewBindings.initialized && viewBindings.manipulatorTarget) {
            destTarget = viewBindings.manipulatorTarget(manipulator, nullptr);
        } else {
            std::memcpy(&destTarget, static_cast<const char*>(manipulator) + 0x10, sizeof(destTarget));
        }
        if (destTarget) {
            void* panelObj = uiApi.visualElementPanel(destTarget, nullptr);
            if (panelObj) {
                const int s = SessionFromPanel(panelObj);
                if (IsValidSession(s)) session = s;
            }
        }
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        if (IsSecondarySession(session) && !secondaryManipulatorTooltipObserved) {
            secondaryManipulatorTooltipObserved = true;
            LogVerbose("ui=manipulator_tooltip_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(manipulator, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleBannerTooltipTimer(void* builder, const void* original, const void* methodInfo) {
    // Delayed banner tooltips need the originating view's UI root when the timer fires.
    int session = UNKNOWN_SESSION;
    if (GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && builder) {
        void* cacheField = nullptr;
        void* tooltipField = nullptr;
        for (void* cls = api.objectGetClass(builder); cls; cls = api.classGetParent(cls)) {
            if (!cacheField) cacheField = api.classGetFieldFromName(cls, "m_cachedDataService");
            if (!tooltipField) tooltipField = api.classGetFieldFromName(cls, "m_tooltip");
            if (cacheField && tooltipField) break;
        }
        if (cacheField && optionsStateApiReady && uiApiReady) {
            void* cache = nullptr;
            api.fieldGetValue(builder, cacheField, &cache);
            if (cache && api.objectGetClass(cache) == optionsStateApi.cache) {
                void* bus = nullptr;
                api.fieldGetValue(cache, optionsStateApi.bus, &bus);
                const int s = SessionFromVisualBus(bus);
                if (IsValidSession(s)) session = s;
            }
        }
        if (!IsValidSession(session) && tooltipField && uiApiReady) {
            void* tooltip = nullptr;
            api.fieldGetValue(builder, tooltipField, &tooltip);
            if (tooltip && IsVisualElement(tooltip)) {
                void* panelObj = uiApi.visualElementPanel(tooltip, nullptr);
                if (panelObj) {
                    const int s = SessionFromPanel(panelObj);
                    if (IsValidSession(s)) session = s;
                }
            }
        }
    }
    const auto prevVal = EnterVisualContext(session);
    __try {
        if (IsSecondarySession(session) && !secondaryBannerTooltipObserved) {
            secondaryBannerTooltipObserved = true;
            LogVerbose("ui=banner_tooltip_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(builder, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleDofusCursorGuard(std::uintptr_t arg0, std::uintptr_t arg1, SessionCall call,
                            const void* original, const void* methodInfo) {
    // DofusCursor controls the process-wide cursor. Background map and UI updates
    // must leave the foreground cursor intact.
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && IsValidSession(visualSession)) {
        const int focus = ForegroundWindowSession();
        if (IsValidSession(focus) && visualSession != focus) {
            static bool log = false;
            if (!log) {
                log = true;
                LogVerbose("cursor=background_flicker_blocked");
            }
            return;
        }
    }
    switch (call) {
    case SessionCall::GuardDofusCursor0:
        reinterpret_cast<void (*)(const void*)>(original)(methodInfo);
        break;
    case SessionCall::GuardDofusCursor1:
        reinterpret_cast<void (*)(std::uintptr_t, const void*)>(original)(arg0, methodInfo);
        break;
    case SessionCall::GuardDofusCursor2:
        reinterpret_cast<void (*)(std::uintptr_t, std::uintptr_t, const void*)>(original)(arg0, arg1, methodInfo);
        break;
    default:
        break;
    }
}


void HandleMapLoadingFpsErf(int rate, const void* original, const void* methodInfo) {
    // A map loader can restore a stale frame rate from +0x108. MaintientCadencePremierPlan
    // owns the shared frame rate across concurrent loads.
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread) {
        static bool log = false;
        if (!log) {
            log = true;
            LogVerbose("world=map_load_fps_override_ignored");
        }
        return;
    }
    reinterpret_cast<void (*)(int, const void*)>(original)(rate, methodInfo);
}


static thread_local int reloginTokenWaitDepth = 0;

void HandleReloginTokenWaitStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    // WaitForReloginToken resumes outside the view context. Apply the owning session's
    // timeout guard before advancing the continuation.
    if (GetCurrentThreadId() != mainThread || !stateMachine) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        return;
    }

    int session = UNKNOWN_SESSION;
    if (viewBindings.initialized && viewBindings.authPzBusField && uiApiReady) {
        void* authService = nullptr;
        std::memcpy(&authService, static_cast<const char*>(stateMachine) + 0x18, sizeof(authService));
        if (authService) {
            void* bus = nullptr;
            api.fieldGetValue(authService, viewBindings.authPzBusField, &bus);
            if (bus) {
                session = SessionFromVisualBus(bus);
            }
        }
    }
    if (!IsValidSession(session)) {
        if (IsValidSession(visualSession)) {
            session = visualSession;
        } else if (!IsSecondaryWorldActive()) {
            session = 0;
        }
    }

    static std::array<ReloginTokenWaitGuard, MAX_SESSIONS> reloginWaitGuards{};
    if (IsValidSession(session)) {
        std::int32_t state = 0;
        float elapsed = 0.0f;
        std::memcpy(&state, stateMachine, sizeof(state));
        std::memcpy(&elapsed, static_cast<const char*>(stateMachine) + 0x20, sizeof(elapsed));
        const float adjusted = reloginWaitGuards[session].PrepareMoveNext(
            stateMachine, state, elapsed, GetTickCount64());
        if (state == 0 && adjusted != elapsed) {
            std::memcpy(static_cast<char*>(stateMachine) + 0x20, &adjusted, sizeof(adjusted));
        }
    }

    ++reloginTokenWaitDepth;
    if (IsSecondaryWorldActive() && IsValidSession(session)) {
        const auto prevVal = EnterVisualContext(session);
        __try {
            if (IsSecondarySession(session)) {
                static bool log = false;
                if (!log) {
                    log = true;
                    LogVerbose("auth=relogin_token_wait_isolated");
                }
            }
            reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        } __finally {
            --reloginTokenWaitDepth;
            LeaveVisualContext(prevVal);
        }
    } else {
        __try {
            reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
        } __finally {
            --reloginTokenWaitDepth;
        }
    }

    if (IsValidSession(session)) {
        std::int32_t stateAfter = 0;
        std::memcpy(&stateAfter, stateMachine, sizeof(stateAfter));
        reloginWaitGuards[session].FinishMoveNext(stateMachine, stateAfter);
    }
}


void HandleAuthScreenCtorBdc(void* evt, bool autoConnect, bool showLoginUi,
                                   const void* original, const void* methodInfo) {
    // Only the relogin fallback needs a visible form. Startup auto-connect uses the same flags.
    const bool fromReloginWaitFlag = GetCurrentThreadId() == mainThread && reloginTokenWaitDepth > 0;
    const auto flags = NormalizeAuthScreenFlags(autoConnect, showLoginUi, fromReloginWaitFlag);
    if (flags.promoted) {
        static std::uint32_t promotions = 0;
        if (promotions < 16) {
            ++promotions;
            Log("auth=empty_screen_promoted_to_login");
        }
    }
    reinterpret_cast<void (*)(void*, bool, bool, const void*)>(original)(
        evt, flags.autoConnect, flags.showLoginUi, methodInfo);
}


void HandleAddUiMapElement(void* parent, void* child, const void* original, const void* methodInfo) {
    if (parent && child && worldApiReady && worldApi.visualElementParent) {
        void* currParent = worldApi.visualElementParent(child, nullptr);
        if (currParent == parent) {
            void* childPanelObj = (uiApiReady && uiApi.visualElementPanel)
                ? uiApi.visualElementPanel(child, nullptr) : nullptr;
            void* parentPanelObj = (uiApiReady && uiApi.visualElementPanel)
                ? uiApi.visualElementPanel(parent, nullptr) : nullptr;
            if (ShouldSkipRedundantVisualAdd(currParent, parent, childPanelObj, parentPanelObj)) {
                static bool log = false;
                if (!log) {
                    log = true;
                    LogVerbose("map_ui=redundant_add_skipped");
                }
                return;
            }
        }
    }
    reinterpret_cast<void (*)(void*, void*, const void*)>(original)(parent, child, methodInfo);
}


static MapRefreshCoalescer<32> uiMapRefreshQueue{};
static thread_local bool drainingUiMapRefresh = false;

static int SessionFromUiMap(void* uiMap) noexcept {
    if (!uiMap || !mapApiReady || !uiApiReady || !uiApi.visualElementPanel) {
        return IsValidSession(visualSession) ? visualSession : 0;
    }
    void* element = nullptr;
    if (mapApi.fhwUiMapDragElementField) {
        api.fieldGetValue(uiMap, mapApi.fhwUiMapDragElementField, &element);
    }
    if (!element && mapApi.fhwUiMapElementField) {
        api.fieldGetValue(uiMap, mapApi.fhwUiMapElementField, &element);
    }
    void* panelObj = element ? uiApi.visualElementPanel(element, nullptr) : nullptr;
    if (panelObj) {
        const int s = SessionFromPanel(panelObj);
        if (IsValidSession(s)) return s;
    }
    return IsValidSession(visualSession) ? visualSession : 0;
}

static void ExecuteOneUiMapRefresh(const PendingMapRefresh& entryItem) {
    if (!entryItem.weakHandle) return;
    void* uiMap = viewApi.target(entryItem.weakHandle);
    viewApi.release(entryItem.weakHandle);
    if (!uiMap || !entryItem.original) return;
    const int s = IsValidSession(entryItem.session) ? entryItem.session : SessionFromUiMap(uiMap);
    if (IsSecondarySession(s) && !views[s].window) return;
    const auto fn = reinterpret_cast<void (*)(void*, bool, const void*)>(entryItem.original);
    if (IsSecondaryWorldActive() && IsValidSession(s)) {
        const auto prevVal = EnterVisualContext(s);
        __try {
            fn(uiMap, false, entryItem.method);
        } __finally {
            LeaveVisualContext(prevVal);
        }
    } else {
        fn(uiMap, false, entryItem.method);
    }
}

void HandleRefreshUiMapMarkers(void* uiMap, bool rebuildTiles, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !viewApiReady || !uiMap || rebuildTiles
        || drainingUiMapRefresh) {
        reinterpret_cast<void (*)(void*, bool, const void*)>(original)(uiMap, rebuildTiles, methodInfo);
        return;
    }
    const int s = SessionFromUiMap(uiMap);
    const auto status = uiMapRefreshQueue.Enqueue(
        uiMap, original, methodInfo, s,
        [](void* h) { return h ? viewApi.target(h) : nullptr; },
        [](void* obj) { return viewApi.keepWeak(obj, false); });
    if (status == MapRefreshEnqueueStatus::Full) {
        reinterpret_cast<void (*)(void*, bool, const void*)>(original)(uiMap, rebuildTiles, methodInfo);
        return;
    }
    if (status == MapRefreshEnqueueStatus::Coalesced) {
        static bool log = false;
        if (!log) {
            log = true;
            LogVerbose("map_ui=marker_refreshes_coalesced");
        }
    }
}

void DrainUiMapRefreshes() {
    if (GetCurrentThreadId() != mainThread || !viewApiReady || drainingUiMapRefresh
        || uiMapRefreshQueue.PendingCount() == 0) {
        return;
    }
    drainingUiMapRefresh = true;
    __try {
        uiMapRefreshQueue.Drain([](const PendingMapRefresh& entryItem) {
            ExecuteOneUiMapRefresh(entryItem);
        });
    } __finally {
        drainingUiMapRefresh = false;
    }
}


static MinimapDisplayStaggerQueue<16> uiMapMinimapQueue{};
static thread_local bool drainingUiMapMinimap = false;
static constexpr std::uint64_t kMinimapDisplayFrameGap = 2;

static void ExecuteOneUiMapMinimapDisplay(const PendingMinimapDisplay& entryItem) {
    if (!entryItem.weakHandle) return;
    void* uiMap = viewApi.target(entryItem.weakHandle);
    viewApi.release(entryItem.weakHandle);
    if (!uiMap || !entryItem.original) return;
    const int s = IsValidSession(entryItem.session) ? entryItem.session : SessionFromUiMap(uiMap);
    if (IsSecondarySession(s) && !views[s].window) return;
    const auto invokeFn = [&]() {
        if (entryItem.isBannerDisplay) {
            reinterpret_cast<void (*)(void*, void*, const void*)>(entryItem.original)(uiMap, nullptr, entryItem.method);
        } else {
            reinterpret_cast<void (*)(void*, bool, const void*)>(entryItem.original)(uiMap, entryItem.flag, entryItem.method);
        }
    };
    if (IsSecondaryWorldActive() && IsValidSession(s)) {
        const auto prevVal = EnterVisualContext(s);
        __try {
            invokeFn();
        } __finally {
            LeaveVisualContext(prevVal);
        }
    } else {
        invokeFn();
    }
}

void HandleShowUiMapMinimap(void* uiMap, bool flag, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !viewApiReady || !uiMap || !IsSecondaryWorldActive()
        || drainingUiMapMinimap) {
        reinterpret_cast<void (*)(void*, bool, const void*)>(original)(uiMap, flag, methodInfo);
        return;
    }
    const int s = SessionFromUiMap(uiMap);
    const int focus = ForegroundWindowSession();
    const bool isForegroundFlag = !IsValidSession(s) || (focus >= 0 && s == focus);
    if (!uiMapMinimapQueue.ShouldDefer(isForegroundFlag, renderedFrameCount, kMinimapDisplayFrameGap)) {
        uiMapMinimapQueue.RecordImmediateDispatch(renderedFrameCount);
        reinterpret_cast<void (*)(void*, bool, const void*)>(original)(uiMap, flag, methodInfo);
        return;
    }
    const auto status = uiMapMinimapQueue.Enqueue(
        uiMap, flag, original, methodInfo, s,
        [](void* h) { return h ? viewApi.target(h) : nullptr; },
        [](void* obj) { return viewApi.keepWeak(obj, false); },
        false);
    if (status == MapRefreshEnqueueStatus::Full) {
        uiMapMinimapQueue.RecordImmediateDispatch(renderedFrameCount);
        reinterpret_cast<void (*)(void*, bool, const void*)>(original)(uiMap, flag, methodInfo);
        return;
    }
    static bool log = false;
    if (!log) {
        log = true;
        LogVerbose("map_ui=minimap_displays_staggered");
    }
}

void HandleShowMinimapBanner(void* uiMap, void* callback, const void* original, const void* methodInfo) {
    if (GetCurrentThreadId() != mainThread || !viewApiReady || !uiMap || callback || !IsSecondaryWorldActive()
        || drainingUiMapMinimap) {
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(uiMap, callback, methodInfo);
        return;
    }
    void* clsPtr = api.objectGetClass(uiMap);
    const char* clsName = clsPtr ? api.classGetName(clsPtr) : nullptr;
    if (!clsName || std::strcmp(clsName, "CartographyBannerView") != 0) {
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(uiMap, callback, methodInfo);
        return;
    }
    const int s = SessionFromUiMap(uiMap);
    const int focus = ForegroundWindowSession();
    const bool isForegroundFlag = !IsValidSession(s) || (focus >= 0 && s == focus);
    if (!uiMapMinimapQueue.ShouldDefer(isForegroundFlag, renderedFrameCount, kMinimapDisplayFrameGap)) {
        uiMapMinimapQueue.RecordImmediateDispatch(renderedFrameCount);
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(uiMap, callback, methodInfo);
        return;
    }
    const auto status = uiMapMinimapQueue.Enqueue(
        uiMap, false, original, methodInfo, s,
        [](void* h) { return h ? viewApi.target(h) : nullptr; },
        [](void* obj) { return viewApi.keepWeak(obj, false); },
        true);
    if (status == MapRefreshEnqueueStatus::Full) {
        uiMapMinimapQueue.RecordImmediateDispatch(renderedFrameCount);
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(uiMap, callback, methodInfo);
        return;
    }
    static bool log = false;
    if (!log) {
        log = true;
        LogVerbose("map_ui=minimap_displays_staggered");
    }
}

void DrainUiMapMinimapDisplays() {
    if (GetCurrentThreadId() != mainThread || !viewApiReady || drainingUiMapMinimap
        || uiMapMinimapQueue.PendingCount() == 0) {
        return;
    }
    drainingUiMapMinimap = true;
    __try {
        const int focus = ForegroundWindowSession();
        uiMapMinimapQueue.DrainFocusedOrNextIfReady(
            focus, renderedFrameCount, kMinimapDisplayFrameGap,
            [](const PendingMinimapDisplay& entryItem) {
                ExecuteOneUiMapMinimapDisplay(entryItem);
            });
    } __finally {
        drainingUiMapMinimap = false;
    }
}


void HandleDofusCursorRemoveHandler(void* element, const void* original, const void* methodInfo) {
    reinterpret_cast<void (*)(void*, const void*)>(original)(element, methodInfo);
    if (!element || GetCurrentThreadId() != mainThread) return;
    // DofusCursor.RemoveCursorHandler unregisters both callbacks on the element but omits
    // removing the key from s_mouseEnterCursorMap and s_mouseLeaveCursorMap, permanently
    // rooting every disabled or destroyed button/slot in static dictionaries.
    __try {
        const auto removed = PurgeDofusCursorHandlerMaps(element);
        uiCleanupTotals.cursorKeys += removed;
        if (removed > 0) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                LogVerbose("ui_cache=dofus_cursor_map_cleanup_active");
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}


namespace {

struct BuffSlotsDictLayout {
    bool valid = false;
    void* slotsField = nullptr;
    void* entriesField = nullptr;
    void* countField = nullptr;
    std::int32_t entryStride = 0;
    std::size_t hashOffset = 0;
    std::size_t valueOffset = 0;
};

BuffSlotsDictLayout ResolveBuffSlotsLayout(void* cls) {
    BuffSlotsDictLayout out{};
    if (!cls || !optionsStateApiReady || !viewApiReady || !worldApiReady) return out;
    void* slotsField = api.classGetFieldFromName(cls, "m_slots");
    if (!slotsField) return out;
    void* dictCls = viewApi.classFromType(optionsStateApi.getFieldType(slotsField));
    if (!dictCls) return out;
    void* entriesField = api.classGetFieldFromName(dictCls, "_entries");
    void* countField = api.classGetFieldFromName(dictCls, "_count");
    if (!entriesField || !countField) return out;
    HMODULE ga = GetModuleHandleW(L"GameAssembly.dll");
    void* (*getElemClass)(void*) = nullptr;
    std::int32_t (*arrayElemSize)(const void*) = nullptr;
    size_t (*fieldOffset)(void*) = nullptr;
    if (!ga
        || !Resolve(ga, "il2cpp_class_get_element_class", getElemClass)
        || !Resolve(ga, "il2cpp_class_array_element_size", arrayElemSize)
        || !Resolve(ga, "il2cpp_field_get_offset", fieldOffset)) {
        return out;
    }
    void* tabCls = viewApi.classFromType(optionsStateApi.getFieldType(entriesField));
    void* entCls = tabCls ? getElemClass(tabCls) : nullptr;
    void* hashField = entCls ? api.classGetFieldFromName(entCls, "hashCode") : nullptr;
    void* valField = entCls ? api.classGetFieldFromName(entCls, "value") : nullptr;
    if (!entCls || !hashField || !valField) return out;
    const size_t offH = fieldOffset(hashField);
    const size_t offV = fieldOffset(valField);
    const std::int32_t stride = arrayElemSize(entCls);
    if (offH < 16 || offV < 16 || stride <= 0
        || offH - 16 + sizeof(std::int32_t) > static_cast<std::size_t>(stride)
        || offV - 16 + sizeof(void*) > static_cast<std::size_t>(stride)) {
        return out;
    }
    out.valid = true;
    out.slotsField = slotsField;
    out.entriesField = entriesField;
    out.countField = countField;
    out.entryStride = stride;
    out.hashOffset = offH - 16;
    out.valueOffset = offV - 16;
    return out;
}

void CaptureBuffSlots(void* owner, CombatUiSnapshot& snapshot) {
    static std::array<std::pair<void*, BuffSlotsDictLayout>, 4> layouts{};
    void* cls = api.objectGetClass(owner);
    if (!cls) return;
    BuffSlotsDictLayout layout{};
    for (auto& cached : layouts) {
        if (cached.first == cls) {
            layout = cached.second;
            break;
        }
        if (!cached.first) {
            layout = ResolveBuffSlotsLayout(cls);
            // Metadata can be incomplete on first use. Never cache a failed lookup.
            if (layout.valid) cached = {cls, layout};
            break;
        }
    }
    if (!layout.valid) return;
    void* dict = nullptr;
    api.fieldGetValue(owner, layout.slotsField, &dict);
    if (!dict) return;
    void* entries = nullptr;
    int count = 0;
    api.fieldGetValue(dict, layout.entriesField, &entries);
    api.fieldGetValue(dict, layout.countField, &count);
    if (!entries || count <= 0) return;
    const auto n = (std::min)(static_cast<std::uint32_t>(count), worldApi.arrayLength(entries));
    const char* base = static_cast<const char*>(entries) + worldApi.arrayHeaderBytes();
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto* entry = base + static_cast<std::size_t>(i) * layout.entryStride;
        std::int32_t hash = -1;
        std::memcpy(&hash, entry + layout.hashOffset, sizeof(hash));
        if (hash < 0) continue;
        void* container = nullptr;
        std::memcpy(&container, entry + layout.valueOffset, sizeof(container));
        if (container && IsVisualElement(container)) CaptureBuffChildren(container, snapshot);
    }
}

void ResetCombatUi(void* owner, const void* original, const void* methodInfo, bool buffs) {
    auto reset = reinterpret_cast<void (*)(void*, const void*)>(original);
    if (!owner || GetCurrentThreadId() != mainThread || !genericStaticsApiReady
        || !worldApiReady || !viewApiReady || !optionsStateApiReady || !pointerApiReady
        || !uiApiReady || !uiApi.visualElementPanel) {
        reset(owner, methodInfo);
        return;
    }

    CombatUiSnapshot snapshot;
    decltype(snapshot.nodes) handles;
    std::size_t kept = 0;
    __try {
        __try {
            if (buffs) CaptureBuffSlots(owner, snapshot);
            CaptureCombatBinding(owner, snapshot, buffs);
            if (snapshot.truncated) ++uiCleanupTotals.truncatedSnapshots;
            for (std::size_t i = 0; i < snapshot.count; ++i) {
                void* handle = viewApi.keepWeak(snapshot.nodes[i], false);
                if (handle) handles[kept++] = handle;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log(buffs ? "ui_cache=buff_capture_failed" : "ui_cache=timeline_capture_failed");
        }

        // Reset can split the tree or run a collection. Only revisit surviving
        // identities and never retain the binding across frames.
        reset(owner, methodInfo);
        __try {
            snapshot.count = 0;
            for (std::size_t i = 0; i < kept; ++i) {
                if (void* node = viewApi.target(handles[i])) snapshot.nodes[snapshot.count++] = node;
            }
            if (kept || !buffs) {
                const auto removed = PurgeDiscardedCombatElements(snapshot);
                (buffs ? uiCleanupTotals.buffKeys : uiCleanupTotals.fighterKeys) += removed;
                char line[128];
                std::snprintf(line, sizeof(line), "ui_cache=%s kept=%zu live=%zu removed=%u",
                    buffs ? "buff_clear" : "timeline_reset", kept, snapshot.count, removed);
                if (buffs) LogVerbose(line);
                else Log(line);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Log(buffs ? "ui_cache=buff_cleanup_failed" : "ui_cache=timeline_cleanup_failed");
        }
    } __finally {
        for (std::size_t i = 0; i < kept; ++i) viewApi.release(handles[i]);
    }
}

} // namespace

void HandleTimelineFighterReset(void* fighterUi, const void* original, const void* methodInfo) {
    ResetCombatUi(fighterUi, original, methodInfo, false);
}

void HandleBuffSpellsClear(void* buffUi, const void* original, const void* methodInfo) {
    ResetCombatUi(buffUi, original, methodInfo, true);
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
