#include "runtime/runtime_state.h"
#include "runtime/native_exception.h"
#include "runtime/file_check.h"
#include "runtime/sentry_neutralizer.h"
#include "audio/audio_bindings.h"
#include "audio/audio_fmod.h"
#include "presentation/view_state.h"
#include "presentation/renderers/d3d11_presenter.h"
#include "presentation/render_target.h"
#include "presentation/win32_view.h"
#include "sessions/session_state.h"
#include "sessions/session_cleanup_policy.h"
#include "sessions/ui_state.h"
#include "sessions/detached_ui.h"
#include "sessions/sequence_cleanup.h"
#include "sessions/options_state.h"
#include "world/map_state.h"
#include "world/world_state.h"
#include "world/animator_pool.h"
#include "world/skin_deferral.h"
#include <client_symbols_generated.h>
#include <cstdio>
#include <cstring>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

std::uintptr_t OriginalCall(SessionCall call, void* argument, std::uintptr_t next,
                             const void* original, const void* methodInfo) {
    switch (call) {
    case SessionCall::Exists:
    case SessionCall::IsOpen:
        return reinterpret_cast<bool (*)(const void*)>(original)(methodInfo);
    case SessionCall::Disconnect:
    case SessionCall::CompositionFailed:
    case SessionCall::InitializeLocalization:
        reinterpret_cast<void (*)(const void*)>(original)(methodInfo);
        return 0;
    case SessionCall::StartDefinitionsLoad:
        reinterpret_cast<void (*)(int, const void*)>(original)(static_cast<int>(reinterpret_cast<std::uintptr_t>(argument)), methodInfo);
        return 0;
    case SessionCall::BuildChat:
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        return 0;
    case SessionCall::LoadingScreen:
        return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
    case SessionCall::Token:
    case SessionCall::ChatToken:
        return reinterpret_cast<std::uintptr_t (*)(void*, int, const void*)>(original)(argument, static_cast<int>(next), methodInfo);
    case SessionCall::Setting:
    case SessionCall::ChangeLanguage:
        return reinterpret_cast<std::uintptr_t (*)(void*, std::uintptr_t, const void*)>(original)(argument, next, methodInfo);
    default:
        return reinterpret_cast<std::uintptr_t (*)(void*, const void*)>(original)(argument, methodInfo);
    }
}


std::uintptr_t ScopedCallFn(void* argument, std::uintptr_t next, void* owner, SessionCall call,
                                const void* original, const void* methodInfo, void* progress) {
    switch (call) {
    case SessionCall::FileCheckFileExists:
        return FileCheckFileExists(argument, original, methodInfo);
    case SessionCall::CompositorCycle:
    case SessionCall::InitializeVisualSession:
        InvokeVisualCycle(argument, call == SessionCall::CompositorCycle ? argument : owner, call, original, methodInfo);
        return 0;
    case SessionCall::LocalEvent:
    case SessionCall::TypedLocalEvent:
        HandleVisualEvent(argument, next, progress, call, original, methodInfo);
        return 0;
    case SessionCall::NetworkEvent:
        HandleNetworkEvent(argument, reinterpret_cast<void*>(next), progress,
                             owner, const_cast<void*>(methodInfo), original);
        return 0;
    case SessionCall::UpdateMap:
        HandleMapUpdate(argument, original, methodInfo);
        return 0;
    case SessionCall::InitializeActorConverters:
    case SessionCall::CreateTypedActorInfo:
    case SessionCall::ConvertMapActor:
    case SessionCall::RegisterConverterRegistry:
        return HandleActorConverters(argument, next, progress, call, original, methodInfo);
    case SessionCall::CompositorAppFocus:
        HandleCompositorAppFocus(argument, static_cast<std::uint8_t>(next) != 0, original, methodInfo);
        return 0;
    case SessionCall::MapBackgroundMode:
        HandleMapBackgroundMode(argument, original, methodInfo);
        return 0;
    case SessionCall::CaptureMouseDispatch:
    case SessionCall::PanelMouseDispatch:
        HandleMouseDispatch(argument, reinterpret_cast<void*>(next),
                                static_cast<int>(reinterpret_cast<std::uintptr_t>(progress)),
                                reinterpret_cast<std::uintptr_t>(owner), call, original, methodInfo);
        return 0;
    case SessionCall::StaticUiDocument:
        if (IsSecondarySession(visualSession)) {
            if (const auto* currentSession = publishedSessions[visualSession].load(std::memory_order_acquire);
                currentSession && IsInstanceAlive(currentSession->secondaryDocument, sessionApi.documentClass)) {
                return reinterpret_cast<std::uintptr_t>(currentSession->secondaryDocument);
            }
        }
        return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
    case SessionCall::StaticUiRoot:
        if (IsSecondarySession(visualSession) && worldApiReady) {
            if (const auto* currentSession = publishedSessions[visualSession].load(std::memory_order_acquire);
                currentSession && IsInstanceAlive(currentSession->secondaryDocument, sessionApi.documentClass)) {
                if (void* rootNode = worldApi.documentRootElement(currentSession->secondaryDocument, nullptr)) {
                    static bool log = false;
                    if (!log) {
                        log = true;
                        LogVerbose("ui=static_root_isolated");
                    }
                    return reinterpret_cast<std::uintptr_t>(rootNode);
                }
            }
        }
        {
            static bool outOfContextPq = false;
            ReportOutOfContextCall("sprite_cache", outOfContextPq);
        }
        return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
    case SessionCall::MapStateMachineEpf18:
    case SessionCall::MapStateMachineEpf10:
    case SessionCall::MapStateMachineUe18:
    case SessionCall::MapStateMachineUe28:
        HandleMapStateMachine(argument, call, original, methodInfo);
        return 0;
    case SessionCall::UpdateCombatInput:
        HandleUpdateCombatInput(argument, original, methodInfo);
        return 0;
    case SessionCall::AudioAppFocus:
        HandleAudioAppFocus(argument, static_cast<std::uint8_t>(next) != 0, original, methodInfo);
        return 0;
    case SessionCall::DontDestroyPoolContainer:
        if (IsSecondarySession(visualSession) && worlds[visualSession].created
            && GetCurrentThreadId() == mainThread
            && argument && IsInstanceAlive(argument, bootstrapApi.objectClass)) {
            AttachMapRoot(visualSession, argument);
            static bool loggedPool = false;
            if (!loggedPool) {
                loggedPool = true;
                LogVerbose("world=pool_container_isolated");
            }
            return 0;
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        return 0;
    case SessionCall::UnityExceptionProbe:
        HandleUnityExceptionProbe(argument, reinterpret_cast<void*>(next), progress, original, methodInfo);
        return 0;
    case SessionCall::LegacyMousePosition:
        if (IsSecondarySession(visualSession) && argument && GetCurrentThreadId() == mainThread) {
            Vec3 pos{};
            if (SessionWindowPosition(visualSession, pos)) {
                *static_cast<Vec3*>(argument) = pos;
            } else {
                *static_cast<Vec3*>(argument) = {-1.0f, -1.0f, 0.0f};
            }
            return reinterpret_cast<std::uintptr_t>(argument);
        }
        return reinterpret_cast<std::uintptr_t (*)(void*, const void*)>(original)(argument, methodInfo);
    case SessionCall::ActivateGroundElement:
        HandleGroundElementActivation(argument, original, methodInfo);
        return 0;
    case SessionCall::BorderArrowStateMachine:
        HandleBorderArrowStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::QuantityPopupPositionStateMachine:
    case SessionCall::QuantityPopupFocusStateMachine:
        HandleQuantityPopupStateMachine(argument, call == SessionCall::QuantityPopupPositionStateMachine, original, methodInfo);
        return 0;
    case SessionCall::CombatPreviewStateMachine:
    case SessionCall::CombatPreviewStateMachine18:
    case SessionCall::CombatPlacementStateMachine:
    case SessionCall::CombatPathStateMachine:
    case SessionCall::CombatDelayStateMachine:
    case SessionCall::CombatResumeStateMachine:
        HandleCombatStateMachine(argument, call, original, methodInfo);
        return 0;
    case SessionCall::CreateGphSequencer: {
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        if (argument && GetCurrentThreadId() == mainThread) {
            const int s = IsSecondarySession(visualSession) ? visualSession
                : (owner ? AccountFromServiceRegistry(owner) : 0);
            if (IsSecondarySession(s)) {
                ResetSequenceSweep(s);
                if (secondaryGphServices[s]) viewApi.release(secondaryGphServices[s]);
                secondaryGphServices[s] = viewApi.keepWeak(argument, false);
                LogVerbose("combat=sequencer_registered");
            }
        }
        return 0;
    }
    case SessionCall::GphSequencerStateMachine:
        HandleGphSequencerStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::UpdateCellSelection:
    case SessionCall::ClearCellSelection:
        HandleCellSelection(argument, reinterpret_cast<void*>(next), call, original, methodInfo);
        return 0;
    case SessionCall::DragAndDropRoot:
        return HandleDragAndDropRoot(owner, original, methodInfo);
    case SessionCall::ContextMenuRoot:
        return HandleContextMenuRoot(owner, original, methodInfo);
    case SessionCall::StorageFooterCursor: {
        auto position = reinterpret_cast<std::uintptr_t>(argument);
        if (GetCurrentThreadId() == mainThread && IsSecondarySession(visualSession)
            && views[visualSession].hasFrame) {
            // Moving onto the transfer arrow leaves the item grid. Its MouseLeave handler
            // needs the window cursor even though map input parks Mouse.current offscreen.
            Vec3 cursor{};
            const Vec2 screenPosition = SessionWindowPosition(visualSession, cursor)
                ? Vec2{cursor.x, cursor.y} : Vec2{-1.0f, -1.0f};
            static_assert(sizeof(position) == sizeof(screenPosition));
            std::memcpy(&position, &screenPosition, sizeof(position));
        }
        return reinterpret_cast<std::uintptr_t (*)(std::uintptr_t, std::uintptr_t, const void*)>(original)(
            position, next, methodInfo);
    }
    case SessionCall::UiMapDragStateMachine:
        HandleUiMapDragStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::ColorPickerStateMachine:
        HandleColorPickerStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::ContextMenuFocusStateMachine:
        HandleContextMenuFocusStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::CharacterHealthStateMachine:
    case SessionCall::TooltipLoopStateMachine:
    case SessionCall::ShopPageStateMachine:
    case SessionCall::OptionsTabStateMachine10:
    case SessionCall::OptionsTabStateMachine18:
        HandleViewStateMachine(argument, call, original, methodInfo);
        return 0;
    case SessionCall::SaveOptionContainers:
        HandleSaveOptionContainers(argument, (next & 0xFF) != 0, original, methodInfo);
        return 0;
    case SessionCall::SaveOptionContainerJson:
        HandleSaveOptionContainerJson(argument, original, methodInfo);
        return 0;
    case SessionCall::GuardDofusCursor0:
    case SessionCall::GuardDofusCursor1:
    case SessionCall::GuardDofusCursor2:
        HandleDofusCursorGuard(reinterpret_cast<std::uintptr_t>(argument), next, call, original, methodInfo);
        return 0;
    case SessionCall::MapLoadingFpsErf:
        HandleMapLoadingFpsErf(static_cast<int>(reinterpret_cast<std::uintptr_t>(argument)), original, methodInfo);
        return 0;
    case SessionCall::ReloginTokenWaitStateMachine:
        HandleReloginTokenWaitStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::AuthScreenCtorBdc:
        HandleAuthScreenCtorBdc(
            argument,
            (next & 0xFF) != 0,
            (reinterpret_cast<std::uintptr_t>(progress) & 0xFF) != 0,
            original,
            methodInfo);
        return 0;
    case SessionCall::AddUiMapElement:
        HandleAddUiMapElement(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::RefreshUiMapMarkers:
        HandleRefreshUiMapMarkers(argument, (next & 0xFF) != 0, original, methodInfo);
        return 0;
    case SessionCall::IgnoreLruCacheReorder: {
        // Core.Localization.Utils.LRUCache declares m_recentAccesses as LinkedList<LinkedListNode<CacheItem>>,
        // so TryGetValue calls Remove(T) (O(N) LinkedList.Find) + AddLast(T) (heap allocation) on every lookup.
        // Skipping the reorder keeps m_recentAccesses and m_cache in 1-to-1 bijection (FIFO eviction) in O(1).
        static std::atomic<bool> log{false};
        if (!log.exchange(true, std::memory_order_relaxed)) {
            LogVerbose("lru_cache=o1_reorder_active");
        }
        return 0;
    }
    case SessionCall::NotifyInputDeviceChange:
        HandleInputDeviceChangeNotification(argument, static_cast<int>(next), original, methodInfo);
        return 0;
    case SessionCall::ShowUiMapMinimap:
        HandleShowUiMapMinimap(argument, (next & 0xFF) != 0, original, methodInfo);
        return 0;
    case SessionCall::ShowMinimapBanner:
        HandleShowMinimapBanner(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::StartHealthRegenHh:
        HandleStartHealthRegenHh(argument, static_cast<std::uint32_t>(next), original, methodInfo);
        return 0;
    case SessionCall::HealthRegenStateMachineHh:
        HandleHealthRegenStateMachineHh(argument, original, methodInfo);
        return 0;
    case SessionCall::EntityStateMachineEuz10:
    case SessionCall::EntityStateMachineEuz20:
    case SessionCall::EntityStateMachineEvh20:
    case SessionCall::EntityStateMachineEvh10:
    case SessionCall::EntityStateMachineEvh28:
        HandleEntityStateMachine(argument, call, original, methodInfo);
        return 0;
    case SessionCall::InitAudioManager:
        return HandleInitAudioManager(argument, reinterpret_cast<void*>(next), original, methodInfo);
    case SessionCall::AudioInitStateMachineEzn:
        HandleAudioInitStateMachineEzn(argument, original, methodInfo);
        return 0;
    case SessionCall::AudioMenuStateMachineEzn:
        HandleAudioMenuStateMachineEzn(argument, original, methodInfo);
        return 0;
    case SessionCall::ApplyAudioVolumesEzn:
        HandleApplyAudioVolumesEzn(argument, original, methodInfo);
        return 0;
    case SessionCall::PlayAudioMusicEzn:
        HandlePlayAudioMusicEzn(argument, reinterpret_cast<void*>(next), false, original, methodInfo);
        return 0;
    case SessionCall::PlayAudioAmbienceEzn:
        HandlePlayAudioMusicEzn(argument, reinterpret_cast<void*>(next), true, original, methodInfo);
        return 0;
    case SessionCall::PlayMusicInnerEzn:
        HandlePlayAudioTrackEzn(argument, reinterpret_cast<void*>(next), false, original, methodInfo);
        return 0;
    case SessionCall::PlayAmbInnerEzn:
        HandlePlayAudioTrackEzn(argument, reinterpret_cast<void*>(next), true, original, methodInfo);
        return 0;
    case SessionCall::ReleaseMusicInstanceAudio:
        return HandleReleaseAudioMusic(reinterpret_cast<std::uintptr_t>(argument), original, methodInfo);
    case SessionCall::AudioMapSoundsEzn:
        HandleAudioMapSoundsEzn(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::AudioPositionalSoundsEzn:
        HandleAudioPositionalSoundsEzn(argument, reinterpret_cast<void*>(next), progress, original, methodInfo);
        return 0;
    case SessionCall::SoundEventStateMachineEzn:
        HandleSoundEventStateMachineEzn(argument, original, methodInfo);
        return 0;
    case SessionCall::PlaySoundEventBbsz:
        return HandlePlaySoundEventBbsz(argument, reinterpret_cast<void*>(next), progress, owner,
                                     original, methodInfo);
    case SessionCall::ResetEvhEntities:
        HandleResetEvhEntities(argument, original, methodInfo);
        return 0;
    case SessionCall::ResetEwmIcons:
        HandleResetEwmIcons(argument, original, methodInfo);
        return 0;
    case SessionCall::CreateEntityIconContainer:
        return HandleCreateEntityIconContainer(argument, original, methodInfo);
    case SessionCall::CreatureModeStateMachineExt:
    case SessionCall::CreatureModeStateMachineExt18:
    case SessionCall::CreatureZoomStateMachineExq:
    case SessionCall::CombatCacheStateMachineFxw10:
    case SessionCall::CombatCacheStateMachineFxw18:
    case SessionCall::CombatTooltipStateMachineFyu:
    case SessionCall::SpellListUpdateStateMachine:
    case SessionCall::EntityStateUpdateStateMachine:
    case SessionCall::CombatMoveZoneStateMachine:
        HandleServiceBusStateMachine(argument, call, original, methodInfo);
        return 0;
    case SessionCall::CombatCarryStepStateMachine:
        HandleCombatCarryStepStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::ApplyAnimatedSkins:
        HandleApplyAnimatedSkins(argument, original, methodInfo);
        return 0;
    case SessionCall::ApplySkinListStateMachine:
        HandleApplySkinListStateMachine(argument, original, methodInfo);
        return 0;
    case SessionCall::AddAnimator2DSkin:
        HandleAddAnimator2DSkin(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::CleanupDofusCursorHandler:
        HandleDofusCursorRemoveHandler(argument, original, methodInfo);
        return 0;
    case SessionCall::CleanupTimelineFighterReset:
        HandleTimelineFighterReset(argument, original, methodInfo);
        return 0;
    case SessionCall::CleanupBuffSpellsClear:
        HandleBuffSpellsClear(argument, original, methodInfo);
        return 0;
    case SessionCall::PrepareTooltipManipulator:
        HandlePrepareTooltipManipulator(argument, original, methodInfo);
        return 0;
    case SessionCall::WriteJsonOption:
        HandleWriteJsonOption(argument, next, original, methodInfo);
        return 0;
    case SessionCall::BannerTooltipTimer:
        HandleBannerTooltipTimer(argument, original, methodInfo);
        return 0;
    case SessionCall::AudioInitStateMachineEzn10:
        HandleAudioInitStateMachineEzn10(argument, original, methodInfo);
        return 0;
    case SessionCall::AudioAppPause:
        HandleAudioAppPause(argument, (next & 0xFF) != 0, original, methodInfo);
        return 0;
    case SessionCall::AudioAutoMuteInactive:
        HandleAudioAutoMuteInactive((reinterpret_cast<std::uintptr_t>(argument) & 0xFF) != 0, original, methodInfo);
        return 0;
    case SessionCall::AudioGlobalVolumeEzn:
        HandleAudioGlobalVolumeEzn(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::AudioMasterEyo:
        HandleAudioMasterEyo(argument, original, methodInfo);
        return 0;
    case SessionCall::AnimatedSoundStateMachineEzn:
        HandleAnimatedSoundStateMachineEzn(argument, original, methodInfo);
        return 0;
    case SessionCall::PlayerSpawnStateMachineFdn:
        HandlePlayerSpawnStateMachineFdn(argument, original, methodInfo);
        return 0;
    case SessionCall::SharedVideoUrl:
        HandleSharedVideoUrl(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::OptionsGameShutdown:
        HandleOptionsGameShutdown(argument, original, methodInfo);
        return 0;
    case SessionCall::InitOptionsTab:
        HandleInitOptionsTab(argument, (next & 0xFF) != 0,
                               (reinterpret_cast<std::uintptr_t>(progress) & 0xFF) != 0,
                               static_cast<int>(reinterpret_cast<std::uintptr_t>(owner)),
                               original, methodInfo);
        return 0;
    case SessionCall::SpellEffectEal:
        return HandleSpellEffectEal(argument, reinterpret_cast<void*>(next), original, methodInfo);
    case SessionCall::BuildEubHandler:
    case SessionCall::BuildHttpHandler:
    case SessionCall::BuildEouAccountApi:
        return HandleAccountHttpCall(argument, next, owner, call, original, methodInfo, progress);
    case SessionCall::SharedWebRequest:
        return HandleSharedWebRequest(argument, original, methodInfo);
    case SessionCall::MapTransitionEpa1:
    case SessionCall::MapTransitionEpa2:
        HandleEpaMapTransition(argument, next, call, original, methodInfo);
        return 0;
    case SessionCall::PanelBlur:
        HandlePanelBlur(argument, original, methodInfo);
        return 0;
    case SessionCall::SessionWindowHwnd:
        return HandleSessionWindowHwnd(original, methodInfo);
    case SessionCall::WindowTitleEyb:
        HandleWindowTitleEyb(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::WindowIconStateMachineEyb:
        HandleWindowIconStateMachineEyb(argument, original, methodInfo);
        return 0;
    case SessionCall::UuReleaseBundle:
        HandleUuReleaseBundle(static_cast<int>(reinterpret_cast<std::uintptr_t>(argument)), original, methodInfo);
        return 0;
    case SessionCall::UuReleaseMap:
        HandleUuReleaseMap(static_cast<int>(reinterpret_cast<std::uintptr_t>(argument)),
                            reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::MhyCleanDefinitions:
        return HandleMhyCleanup(true, original, methodInfo);
    case SessionCall::MhyCleanSkins:
        return HandleMhyCleanup(false, original, methodInfo);
    case SessionCall::MhyReleaseLiveAsset:
        HandleMhyReleaseLiveAsset(argument, original, methodInfo);
        return 0;
    case SessionCall::RefreshUiSlot:
        HandleRefreshUiSlot(argument, original, methodInfo);
        return 0;
    case SessionCall::StartEntityIcons:
        HandleStartEntityIcons(argument, original, methodInfo);
        return 0;
    case SessionCall::CreateEntityIcon:
        return HandleCreateEntityIcon(argument, reinterpret_cast<void*>(next), progress, original, methodInfo);
    case SessionCall::DestroyUeMapTexture:
        HandleDestroyUeMapTexture(argument, (next & 0xFF) != 0, original, methodInfo);
        return 0;
    case SessionCall::CreateExuTextService: {
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        if (mapApiReady && argument && GetCurrentThreadId() == mainThread) {
            const int s = IsSecondarySession(visualSession) ? visualSession
                : (owner ? AccountFromServiceRegistry(owner) : 0);
            if (IsSecondarySession(s)) {
                if (secondaryExuServices[s]) viewApi.release(secondaryExuServices[s]);
                secondaryExuServices[s] = viewApi.keepWeak(argument, false);
                LogVerbose("world=floating_text_service_registered");
            }
        }
        return 0;
    }
    case SessionCall::InitializeExuTextService:
        HandleInitExuTextService(argument, original, methodInfo);
        return 0;
    case SessionCall::UpdatePostProcess:
        HandlePostProcessUpdate(argument, original, methodInfo);
        return 0;
    case SessionCall::GuardTuGlobalTextures:
        HandleGuardTuGlobalTextures(argument, owner, original, methodInfo);
        return 0;
    case SessionCall::AcquireExuFloatingText:
        return HandleAcquireExuFloatingText(argument, original, methodInfo);
    case SessionCall::AddStyledTextComponent:
        HandleAddStyledTextComponent(argument, original, methodInfo);
        return 0;
    case SessionCall::ResetEobDebugConsole:
        HandleResetEobDebugConsole(argument, original, methodInfo);
        return 0;
    case SessionCall::NetworkStateMachineGzk10:
    case SessionCall::NetworkStateMachineGzk18:
    case SessionCall::ProcessGzkNetworkQueue:
        HandleGzkNetworkStateMachine(argument, call, original, methodInfo);
        return 0;
    case SessionCall::CombatPreviewMainThread:
        if (IsSecondarySession(visualSession) && worlds[visualSession].created
            && GetCurrentThreadId() == mainThread) {
            if (!secondaryMainThreadPreviewObserved) {
                secondaryMainThreadPreviewObserved = true;
                LogVerbose("combat=preview_scoped");
            }
            return 1;
        }
        return reinterpret_cast<bool (*)(void*, const void*)>(original)(argument, methodInfo);
    case SessionCall::EntityVisibility:
    case SessionCall::EntityMove:
        return HandleWithEntityFactory(argument, next, call, original, methodInfo);
    case SessionCall::SessionCamera:
        if (IsSecondarySession(visualSession)) {
            return reinterpret_cast<std::uintptr_t>(bootstraps[visualSession].secondaryCamera);
        }
        {
            static bool outOfContextCamera = false;
            ReportOutOfContextCall("camera_main", outOfContextCamera);
        }
        return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
    case SessionCall::SessionUiObject:
        if (IsSecondarySession(visualSession) && bootstraps[visualSession].uiObject && argument
            && bootstrapApi.stringsEqual(argument, bootstrapApi.primaryUiTag(nullptr), nullptr)) {
            return reinterpret_cast<std::uintptr_t>(bootstraps[visualSession].uiObject);
        }
        return reinterpret_cast<std::uintptr_t (*)(void*, const void*)>(original)(argument, methodInfo);
    case SessionCall::SessionFocus:
        if (IsSecondarySession(visualSession) && views[visualSession].window) {
            return GetForegroundWindow() == views[visualSession].window;
        }
        return reinterpret_cast<bool (*)(const void*)>(original)(methodInfo);
    case SessionCall::SessionScreenRect:
    case SessionCall::SessionScreenWidth:
    case SessionCall::SessionScreenHeight: {
        if (IsSecondarySession(visualSession)) {
            const auto zone = SessionRenderZone(visualSession);
            if (zone.widthPx > 0.0f && zone.heightPx > 0.0f) {
                if (call == SessionCall::SessionScreenRect) {
                    *static_cast<UnityRect*>(argument) = zone;
                    return reinterpret_cast<std::uintptr_t>(argument);
                }
                return static_cast<std::uintptr_t>(call == SessionCall::SessionScreenWidth ? zone.widthPx : zone.heightPx);
            }
        }
        if (call == SessionCall::SessionScreenRect) {
            return reinterpret_cast<std::uintptr_t (*)(void*, const void*)>(original)(argument, methodInfo);
        }
        return static_cast<std::uintptr_t>(reinterpret_cast<int (*)(const void*)>(original)(methodInfo));
    }
    case SessionCall::ReadGridMouse:
    case SessionCall::ReadCursorMouse:
        HandleMapMouse(argument, next, call, original, methodInfo);
        return 0;
    case SessionCall::InitializeEntityRendering:
    case SessionCall::PopulateMap:
        HandleEntityRendering(argument, reinterpret_cast<void*>(next), call, original, methodInfo);
        return 0;
    case SessionCall::PrepareMapInteraction:
        PrepareInteractionWithParent(argument, original, methodInfo);
        return 0;
    case SessionCall::AddMapEntity:
        if (reinterpret_cast<bool (*)(void*, void*, const void*)>(original)(argument, reinterpret_cast<void*>(next), methodInfo)) {
            void* entity = reinterpret_cast<void*>(next);
            AttachEntityToSession(entity, owner);
            if (IsSecondaryWorldActive() && entityFactoryApiReady && GetCurrentThreadId() == mainThread && owner
                && OwningSecondarySession(owner, entityFactoryApi.populationBusField) == 0) {
                if (void* objPtr = EntityGameObject(entity); viewApi.isAlive(objPtr, nullptr)) {
                    const bool inSecondary = IsSecondarySession(SessionFromScene(worldApi.objectScene(objPtr, nullptr)));
                    bool& log = inSecondary ? hostActorInSecondaryObserved : hostActorCreationObserved;
                    if (!log) {
                        log = true;
                        LogVerbose(inSecondary ? "entities=actor_registered_secondary"
                                           : "entities=actor_registered_primary");
                    }
                }
            }
            return true;
        }
        return false;
    case SessionCall::ExistingMapEntity:
        return reinterpret_cast<std::uintptr_t>(GuardSessionEntity(argument, owner));
    case SessionCall::EntityPopulationException:
        if (IsSecondaryWorldActive() && owner && GetCurrentThreadId() == mainThread) {
            // At this point exx has neither created nor registered an entity.
            if (next == symbols::Entities_PopulationNoEntitySite && entityPopulationInProgress && entityPopulationInProgress->service == owner) {
                entityPopulationInProgress->lookMissing = true;
            }
            const int s = OwningSecondarySession(owner, entityFactoryApi.populationBusField);
            const bool forSecondary = IsSecondarySession(s);
            const int idx = IsValidSession(s) ? s : 0;
            if (!populationExceptionObserved[idx]) {
                populationExceptionObserved[idx] = true;
                Log(forSecondary ? "entities=population_interrupted scope=secondary" : "entities=population_interrupted scope=primary");
                char message[100]{};
                _snprintf_s(message, sizeof(message), _TRUNCATE, "entities=missing_dependency scope=%s site=0x%08x",
                            forSecondary ? "secondary" : "primary", static_cast<unsigned>(next));
                Log(message);
            }
        }
        reinterpret_cast<void (*)()>(original)();
        return 0;
    case SessionCall::ResolveEntityLook:
        return reinterpret_cast<std::uintptr_t>(ResolveLookWithCache(argument, reinterpret_cast<void*>(next), original, methodInfo));
    case SessionCall::BuildEntity:
    case SessionCall::BuildEntityLook:
        return reinterpret_cast<std::uintptr_t>(BuildWithFactory(argument, next, owner, progress, call, original, methodInfo));
    case SessionCall::LoadView:
        LoadViewWithLayer(argument, reinterpret_cast<void*>(next), original, methodInfo);
        return 0;
    case SessionCall::PlayerInputRoot: {
        const int s = owner ? OwningSecondarySession(owner, keyboardApi.busField) : 0;
        if (IsSecondarySession(s) && worlds[s].created) {
            worldApi.moveObjectToScene(argument, sessionRenders[s].scene, nullptr);
            LogVerbose("input=root_attached_to_scene");
        } else {
            reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        }
        return 0;
    }
    case SessionCall::PlayerShortcuts: {
        const DWORD threadUnity = mainThread.load(std::memory_order_acquire);
        const bool onUnityThread = keyboardApiReady && owner && (!threadUnity || GetCurrentThreadId() == threadUnity);
        const int s = onUnityThread ? OwningSecondarySession(owner, keyboardApi.busField) : 0;
        const bool forSecondary = IsSecondarySession(s);
        if (forSecondary) {
            ReleaseKeyboard(s, true);
            keyboardApi.autoSwitch(argument, true, nullptr);
        }
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(argument, reinterpret_cast<void*>(next), methodInfo);
        if (onUnityThread && IsInstanceAlive(argument, keyboardApi.readerClass)) {
            void*& handle = forSecondary ? secondaryKeyboards[s].secondaryReader : hostInputReader;
            if (!handle || viewApi.target(handle) != argument) {
                if (handle) viewApi.release(handle);
                handle = viewApi.keepWeak(argument, false);
            }
            if (forSecondary && (!secondaryKeyboards[s].secondaryService || viewApi.target(secondaryKeyboards[s].secondaryService) != owner)) {
                if (secondaryKeyboards[s].secondaryService) viewApi.release(secondaryKeyboards[s].secondaryService);
                secondaryKeyboards[s].secondaryService = viewApi.keepWeak(owner, false);
            }
        }
        return 0;
    }
    case SessionCall::ValidateInventory: {
        const bool isValid = reinterpret_cast<bool (*)(void*, bool, bool, const void*)>(original)(argument,
            static_cast<std::uint8_t>(next) != 0,
            static_cast<std::uint8_t>(reinterpret_cast<std::uintptr_t>(progress)) != 0, methodInfo);
        if (isValid && IsSecondarySession(processSessionKey) && owner
            && secondaryKeyboards[processSessionKey].secondaryService) {
            auto& clv = secondaryKeyboards[processSessionKey];
            void* service = ReferenceField(owner, api.objectGetClass(owner), "m_inputEventsService");
            void* serviceS = viewApi.target(clv.secondaryService);
            const bool inSession = serviceS && service == serviceS;
            if (!clv.loggedInventory) {
                clv.loggedInventory = true;
                LogVerbose(inSession ? "input=inventory_shortcut_accepted"
                                 : "input=inventory_shortcut_filtered");
            }
            return inSession;
        }
        return isValid;
    }
    case SessionCall::RecycleEntity:
        RecycleEntityWithFactory(argument, original, methodInfo);
        return 0;
    case SessionCall::NativePanelRaycast:
        if (!SkipNativePanelRaycast(argument)) {
            reinterpret_cast<void (*)(void*, void*, void*, const void*)>(original)(
                argument, reinterpret_cast<void*>(next), progress, methodInfo);
        }
        return 0;
    case SessionCall::LoadOptionContainers:
        return HandleLoadOptionContainers(argument, static_cast<int>(next), original, methodInfo);
    case SessionCall::CheckOptionLoaded:
        if (const int s = SessionFromOption(argument); IsSecondarySession(s)) {
            unsigned scope = 0;
            std::memcpy(&scope, static_cast<const char*>(argument) + OPTION_SCOPE_OFFSET, sizeof(scope));
            if (!secondaryOptionObserved) {
                secondaryOptionObserved = true;
                LogVerbose("options=per_instance_read");
            }
            auto* opt = SessionOptionsFor(s);
            return opt && scope < std::size(opt->loaded) && opt->loaded[scope] != 0;
        }
        return reinterpret_cast<bool (*)(void*, const void*)>(original)(argument, methodInfo);
    case SessionCall::ActivateView:
        ActivateViewWithParent(argument, original, methodInfo);
        return 0;
    case SessionCall::DrawOffscreenPanel:
        // Each secondary camera draws its panel after the world pass.
        if (GetCurrentThreadId() != mainThread || !IsSecondarySession(SessionFromPanel(argument))) {
            reinterpret_cast<void (*)(void*, bool, const void*)>(original)(argument, next != 0, methodInfo);
        }
        return 0;
    case SessionCall::RenderCameraStack:
        HandleCameraRender(argument, reinterpret_cast<void*>(next), reinterpret_cast<std::uintptr_t>(progress) != 0,
                       original, methodInfo);
        return 0;
    case SessionCall::SessionActiveScene:
        if (IsSecondarySession(visualSession) && worlds[visualSession].created
            && IsSceneAvailable(sessionRenders[visualSession].scene)) {
            worlds[visualSession].layersToSync = true;
            CountPerfLayerSync(LayerSyncOrigin::ActiveScene);
            return static_cast<std::uintptr_t>(static_cast<std::uint32_t>(sessionRenders[visualSession].scene));
        }
        return static_cast<std::uintptr_t>(static_cast<std::uint32_t>(
            reinterpret_cast<UnityScene (*)(const void*)>(original)(methodInfo)));
    case SessionCall::MapTilesParent:
        reinterpret_cast<void (*)(void*, std::uintptr_t, const void*)>(original)(argument, next, methodInfo);
        if (IsSecondaryWorldActive() && mapApiReady && GetCurrentThreadId() == mainThread && owner) {
            const int s = SessionFromMapService(mapApi.loading, owner);
            if (IsSecondarySession(s) && worlds[s].created) {
                AttachMapRoot(s, argument);
                if (!secondaryTilesParentObserved) {
                    secondaryTilesParentObserved = true;
                    LogVerbose("world=tile_parent_isolated");
                }
            }
        }
        return 0;
    case SessionCall::SessionWorldMask:
    case SessionCall::SessionMapFrustum: {
        void* objPtr = nullptr;
        if (argument && worldApiReady && GetCurrentThreadId() == mainThread) {
            objPtr = api.objectGetClass(argument) == bootstrapApi.objectClass
                ? argument : worldApi.componentGameObject(argument, nullptr);
        }
        const auto& service = call == SessionCall::SessionWorldMask ? mapApi.worldMask : mapApi.frustum;
        const int s = (IsSecondaryWorldActive() && mapApiReady && objPtr) ? SessionFromMapService(service, owner) : 0;
        if (IsSecondarySession(s) && worlds[s].created) {
            AttachMapRoot(s, objPtr);
            if (call == SessionCall::SessionMapFrustum) {
                if (secondaryFbeServices[s]) viewApi.release(secondaryFbeServices[s]);
                secondaryFbeServices[s] = viewApi.keepWeak(owner, false);
            }
            if (!secondaryMapContainersObserved) {
                secondaryMapContainersObserved = true;
                LogVerbose("world=map_containers_isolated");
            }
            return 0;
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        return 0;
    }
    case SessionCall::CreateEowCameraService: {
        reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
        if (mapApiReady && argument && GetCurrentThreadId() == mainThread) {
            const int s = IsSecondarySession(visualSession) ? visualSession
                : (owner ? AccountFromServiceRegistry(owner) : 0);
            if (IsSecondarySession(s)) {
                if (secondaryEowServices[s]) viewApi.release(secondaryEowServices[s]);
                secondaryEowServices[s] = viewApi.keepWeak(argument, false);
                LogVerbose("map=camera_service_registered");
            }
        }
        return 0;
    }
    case SessionCall::EowPrefabCamera: {
        const int maskVal = reinterpret_cast<int (*)(void*, const void*)>(original)(argument, methodInfo);
        if (mapApiReady && worldApiReady && GetCurrentThreadId() == mainThread && owner) {
            int foundSlot = 0;
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (secondaryEowServices[s] && owner == viewApi.target(secondaryEowServices[s])) {
                    foundSlot = s;
                    break;
                }
            }
            if (IsSecondarySession(foundSlot)
                && IsInstanceAlive(bootstraps[foundSlot].secondaryCamera, viewApi.cameraClass)
                && IsInstanceAlive(argument, viewApi.cameraClass) && argument != bootstraps[foundSlot].secondaryCamera) {
                void* cameraS = bootstraps[foundSlot].secondaryCamera;
                // Point the camera service at the rendered camera after copying the prefab settings.
                // Zoom, movement and ScreenToWorldPoint must all use the same transform.
                CopyCameraPose(argument, cameraS);
                const int sessionMask = SessionLayerMask(foundSlot);
                ConfigureViewCamera(foundSlot, argument, cameraS, bootstraps[foundSlot].texture);
                MaintainCameraScene(sessionRenders[foundSlot], cameraS);
                worldApi.setCameraCullingMask(cameraS, sessionMask, nullptr);
                bootstrapApi.writeRefField(owner, mapApi.eowCameraField, cameraS);
                // CopyFrom can replace the viewport even when the target size is unchanged.
                views[foundSlot].viewportPending = true;
                if (void* objPrefab = worldApi.componentGameObject(argument, nullptr); viewApi.isAlive(objPrefab, nullptr)) {
                    bootstrapApi.setObjectActive(objPrefab, false, nullptr);
                    viewApi.destroyObject(objPrefab, nullptr);
                }
                if (!unifiedEowCamera[foundSlot]) {
                    unifiedEowCamera[foundSlot] = true;
                    LogVerbose("map=camera_service_unified");
                }
                return static_cast<std::uintptr_t>(static_cast<std::uint32_t>(sessionMask));
            }
        }
        return static_cast<std::uintptr_t>(static_cast<std::uint32_t>(maskVal));
    }
    case SessionCall::PrefabParameters:
        reinterpret_cast<void (*)(void*, void*, bool, const void*)>(original)(
            argument, PrefabParent(reinterpret_cast<void*>(next)),
            reinterpret_cast<std::uintptr_t>(progress) != 0, methodInfo);
        return 0;
    case SessionCall::CreatePrefabInstance:
        return CreateViewPrefab(static_cast<InstanceParameters*>(argument), reinterpret_cast<void*>(next), original, methodInfo);
    case SessionCall::PrefabPositionParameters:
        reinterpret_cast<void (*)(void*, void*, void*, void*, const void*)>(original)(
            argument, reinterpret_cast<void*>(next), progress, PrefabParent(owner), methodInfo);
        return 0;
    default:
        break;
    }
    if (call >= SessionCall::LayersRoot && call <= SessionCall::ViewRootLayer) {
        return HandleUiCall(call, argument, owner, original, methodInfo);
    }
    if (call == SessionCall::OpenLinkFromSource || call == SessionCall::ValidateLinkParameters) {
        return HandleLinkParameters(argument, owner, call, original, methodInfo);
    }
    if (call >= SessionCall::CreatePublicConfig && call <= SessionCall::ReadPublicConfig) {
        return HandleConfigurationCall(argument, owner, call, original, methodInfo);
    }
    if (call >= SessionCall::AccountId && call <= SessionCall::AccountChatId) {
        return HandleAccountCall(argument, next, owner, call, original, methodInfo, progress);
    }
    if ((call >= SessionCall::MapServiceCamera && call <= SessionCall::MapRightPress)
        || call == SessionCall::KeepMap || call == SessionCall::MapRelease
        || call == SessionCall::MapRightRelease) {
        return HandleWorldCall(argument, next, owner, call, original, methodInfo, progress);
    }
    if (call == SessionCall::CompositorInitFailed) {
        reinterpret_cast<void (*)(void*, int, void*, const void*)>(original)(
            argument, static_cast<int>(next), progress, methodInfo);
        if (owner && GetCurrentThreadId() == mainThread) {
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (owner == bootstraps[s].compObj && bootstraps[s].stateObj == BootstrapState::Composing) {
                    bootstraps[s].stateObj = BootstrapState::Stopping;
                    Log("session=services_init_failed");
                    break;
                }
            }
        }
        return 0;
    }
    if (call == SessionCall::CreateLoadingScreen || call == SessionCall::CompositionFailed) {
        int sComp = 0;
        if (owner && GetCurrentThreadId() == mainThread) {
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (owner == bootstraps[s].compObj) {
                    sComp = s;
                    break;
                }
            }
        }
        const bool secondaryObj = IsSecondarySession(sComp);
        if (call == SessionCall::CreateLoadingScreen) {
            if (secondaryObj) {
                bool connected = false;
                __try {
                    connected = ConnectSecondaryCompositor(sComp, owner, progress);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    Log("session=attach_exception");
                }
                if (!connected) {
                    bootstraps[sComp].stateObj = BootstrapState::Stopping;
                    // Stop composition before the launcher service falls back to the first account's connection.
                    bootstrapApi.throwException(viewApi.target(bootstraps[sComp].errorHandle));
                    return 0;
                }
            }
            reinterpret_cast<void (*)(void*, std::uintptr_t, void*, const void*)>(original)(
                argument, next, progress, methodInfo);
            return 0;
        }
        if (secondaryObj) {
            // Compose retains its failure result until the next tick stops the session.
            bootstraps[sComp].stateObj = BootstrapState::Stopping;
            Log("session=composition_failed");
            return 0;
        }
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    if (call == SessionCall::LoadingRoot && currentLoadingRoot) {
        return reinterpret_cast<std::uintptr_t>(currentLoadingRoot);
    }
    if ((call == SessionCall::BuildChat || call == SessionCall::ChatProvider) && sessionApiReady && owner) {
        void* bus = nullptr;
        if (api.objectGetClass(owner) == sessionApi.chatServiceClass) {
            api.fieldGetValue(owner, sessionApi.chatBusField, &bus);
        }
        const int accountSlot = AccountFromBus(bus);
        const int prevItem = buildingChatAccount;
        buildingChatAccount = accountSlot;
        std::uintptr_t result = 0;
        __try {
            result = OriginalCall(call, argument, next, original, methodInfo);
        } __finally {
            buildingChatAccount = prevItem;
        }
        if (call == SessionCall::BuildChat && requestedAccountContexts) {
            AttachChatNetwork(argument, accountSlot);
        }
        if (IsSecondarySession(accountSlot)) {
            if (const auto* sess = publishedSessions[accountSlot].load(std::memory_order_acquire);
                sess && bus == sess->bus) {
                void* provider = reinterpret_cast<void*>(result);
                if (call == SessionCall::BuildChat) api.fieldGetValue(argument, sessionApi.chatProviderField, &provider);
                BindChatProvider(provider, accountSlot);
            }
        }
        return result;
    }
    if (!owner) {
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    if (call == SessionCall::LoadDefinitions
        || call == SessionCall::InitializeLocalization
        || call == SessionCall::StartDefinitionsLoad) {
        for (int s = 1; s < MAX_SESSIONS; ++s) {
            const auto* sess = publishedSessions[s].load(std::memory_order_acquire);
            if (sess && owner == sess->compObj) {
                // The host has already loaded the shared DataCenter and localization dictionaries.
                if (call == SessionCall::LoadDefinitions) {
                    *static_cast<ZaapTaskState*>(argument) = {};
                    return reinterpret_cast<std::uintptr_t>(argument);
                }
                return 0;
            }
        }
        if (call == SessionCall::StartDefinitionsLoad && original) {
            static const void* fnPreloadDataCenter = nullptr;
            static const void* preloadDataCenterMethod = nullptr;
            if (!fnPreloadDataCenter) {
                fnPreloadDataCenter = original;
                preloadDataCenterMethod = methodInfo;
                // Tick can preload FromCharacterSelectionToGame during character selection.
                extern const void* gFnPreloadDataCenterPhase;
                extern const void* gPreloadDataCenterPhaseMethod;
                gFnPreloadDataCenterPhase = fnPreloadDataCenter;
                gPreloadDataCenterPhaseMethod = preloadDataCenterMethod;
            }
        }
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    if (call == SessionCall::ChatToken) {
        if (unownedChatCount.load(std::memory_order_acquire)) {
            // Completed UniTask<ApiToken> with a null result (3.7.14.18).
            std::memset(argument, 0, 24);
            return reinterpret_cast<std::uintptr_t>(argument);
        }
        const int sChat = SessionFromChatProvider(owner);
        if (IsSecondarySession(sChat)) {
            if (const auto* sess = publishedSessions[sChat].load(std::memory_order_acquire)) {
                return reinterpret_cast<std::uintptr_t>(sessionApi.token(argument, sess->link, static_cast<int>(next), nullptr));
            }
        }
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    if (call == SessionCall::LoadingScreen) {
        for (int s = 1; s < MAX_SESSIONS; ++s) {
            const auto* sess = publishedSessions[s].load(std::memory_order_acquire);
            if (sess && sess->bus == owner) {
                const auto func = reinterpret_cast<void* (*)(const void*)>(original);
                return reinterpret_cast<std::uintptr_t>(ScreenWithRoot(func, methodInfo, sess->rootNode));
            }
        }
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    if (!sessionApiReady || api.objectGetClass(owner) != sessionApi.secondaryConnectionClass) {
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    void* bus = nullptr;
    api.fieldGetValue(owner, sessionApi.connectionBusField, &bus);
    int sMatch = 0;
    const SecondarySession* session = nullptr;
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        const auto* candidate = publishedSessions[s].load(std::memory_order_acquire);
        if (candidate && candidate->bus == bus) {
            sMatch = s;
            session = candidate;
            break;
        }
    }
    if (!session) {
        return OriginalCall(call, argument, next, original, methodInfo);
    }
    void* link = session->link;
    // IL2CPP returns UniTask through a caller-owned buffer on Windows x64.
    // Preserve its size and use the result from this connection.
    switch (call) {
    case SessionCall::Exists:
        return true;
    case SessionCall::IsOpen:
        return sessionApi.isLinkOpen(link, nullptr);
    case SessionCall::Connect:
        if (void* error = closedSessionErrors[sMatch].load(std::memory_order_acquire)) {
            bootstrapApi.throwException(error);
            return 0;
        }
        if (sessionApi.isLinkOpen(link, nullptr)) {
            // UniTask.CompletedTask has neither a source object nor a pending token.
            std::memset(argument, 0, 16);
            return reinterpret_cast<std::uintptr_t>(argument);
        }
        return reinterpret_cast<std::uintptr_t>(sessionApi.openLink(argument, link, nullptr));
    case SessionCall::Disconnect:
        sessionApi.closeLink(link, nullptr);
        return 0;
    case SessionCall::Token:
        return reinterpret_cast<std::uintptr_t>(sessionApi.token(argument, link, static_cast<int>(next), nullptr));
    case SessionCall::Setting:
        return reinterpret_cast<std::uintptr_t>(sessionApi.setting(argument, link, reinterpret_cast<void*>(next), nullptr));
    case SessionCall::ChangeLanguage:
        return reinterpret_cast<std::uintptr_t>(sessionApi.changeLanguage(argument, link, reinterpret_cast<void*>(next), nullptr));
    case SessionCall::Identity:
        return reinterpret_cast<std::uintptr_t>(sessionApi.identityObj(argument, link, nullptr));
    case SessionCall::Language:
        return reinterpret_cast<std::uintptr_t>(sessionApi.language(argument, link, nullptr));
    case SessionCall::Update:
        return reinterpret_cast<std::uintptr_t>(sessionApi.update(argument, link, nullptr));
    default:
        return OriginalCall(call, argument, next, original, methodInfo);
    }
}

#endif // DOFUS_SHARED_ENGINE

void Start(HMODULE game, SecondaryOptions* options) {
    if (ready) {
        return;
    }
    OpenJournal();
    ConfigureBoehmMaxHeapExpansion(game);
    if (!vehHandle) vehHandle = AddVectoredExceptionHandler(0, VehCrashDiagnostic);
    if (!BindApi(game)) {
        Log("runtime=il2cpp_api_incomplete");
        return;
    }
    void* domain = api.domainGet();
    if (!domain) {
        Log("runtime=domain_unavailable");
        return;
    }
    size_t count = 0;
    const void** assemblies = api.domainGetAssemblies(domain, &count);
    const bool compositorFound = assemblies && FindClass("Core.Engine.Compositor", "Compositor");
    char message[192]{};
    _snprintf_s(message, sizeof(message), _TRUNCATE,
                 "runtime=initialized assemblies=%zu compositor=%s", count,
                 compositorFound ? "found" : "missing");
    Log(message);
#ifdef DOFUS_SHARED_ENGINE
    secondaryOptions = options;
    if (IsNeutralUnityHost()) PrepareUnityHostSurface();
    viewApiReady = BindViewApi(game);
    pointerApiReady = viewApiReady && BindPointerApi(game);
    sessionApiReady = pointerApiReady && BindSessionApi();
    bootstrapApiReady = sessionApiReady && BindBootstrapApi(game);
    uiApiReady = bootstrapApiReady && secondaryOptions && BindUiApi(game);
    mapApiReady = bootstrapApiReady && BindMapApi(game);
    worldApiReady = mapApiReady && BindWorldApi(game);
    viewInstancesApiReady = worldApiReady && secondaryOptions && BindViewInstancesApi(game);
    optionsStateApiReady = uiApiReady && BindOptionsStateApi(game);
    viewCompositionApiReady = viewInstancesApiReady && BindViewCompositionApi(game);
    entityFactoryApiReady = viewCompositionApiReady && optionsStateApiReady && BindEntityFactoryApi(game);
    genericStaticsApiReady = entityFactoryApiReady && BindGenericStaticsApi(game);
    populationResumeReady = entityFactoryApiReady && BindPopulationResume();
    keyboardApiReady = worldApiReady && BindKeyboardApi(game);
    mouseApiReady = keyboardApiReady && BindMouseApi(game);
    audioApiReady = entityFactoryApiReady && BindAudioApi(game);
    const bool animatorPoolReady = BindAnimator2DPoolApi(game);
    const bool deferredSkinsReady = BindSkinDeferralApi(game);
    const bool contextsLoaded = bootstrapApiReady && LoadAccountContexts();
    accountsApiReady = worldApiReady && BindAccountsApi(game) && contextsLoaded;
    {
        struct ApiCheck { const char* name; bool ok; };
        const ApiCheck checks[]{
            {"view", viewApiReady}, {"pointer", pointerApiReady}, {"session", sessionApiReady},
            {"bootstrap", bootstrapApiReady}, {"ui", uiApiReady}, {"map", mapApiReady},
            {"world", worldApiReady}, {"view_instances", viewInstancesApiReady}, {"options", optionsStateApiReady},
            {"view_composition", viewCompositionApiReady}, {"entities", entityFactoryApiReady},
            {"statics", genericStaticsApiReady}, {"deferred_pop", populationResumeReady},
            {"keyboard", keyboardApiReady}, {"mouse", mouseApiReady}, {"audio", audioApiReady},
            {"animator2d", animatorPoolReady}, {"skin_deferral", deferredSkinsReady}, {"accounts", accountsApiReady},
        };
        char missing[256]{};
        std::size_t pos = 0;
        unsigned resolved = 0;
        for (const auto& c : checks) {
            if (c.ok) {
                ++resolved;
            } else {
                const int n = _snprintf_s(missing + pos, sizeof(missing) - pos, _TRUNCATE,
                                          "%s%s", pos ? "," : "", c.name);
                if (n > 0) pos += static_cast<std::size_t>(n);
            }
        }
        char apiMsg[320]{};
        if (pos == 0) {
            _snprintf_s(apiMsg, sizeof(apiMsg), _TRUNCATE, "apis=ready resolved=%u/%zu", resolved, std::size(checks));
        } else {
            _snprintf_s(apiMsg, sizeof(apiMsg), _TRUNCATE, "apis=partial resolved=%u/%zu missing=%s",
                        resolved, std::size(checks), missing);
        }
        Log(apiMsg);
    }
    if (bootstrapApiReady) StartHotAttachServer();
    InitializePerf();
    NeutralizeManagedSentry(game);
#else
    (void)options;
#endif
    ready.store(true, std::memory_order_release);
}

const void* gFnPreloadDataCenterPhase = nullptr;
const void* gPreloadDataCenterPhaseMethod = nullptr;

static void* FindClassByName(HMODULE gameModule, const char* clsName) {
    if (!gameModule || !clsName) return nullptr;
    size_t (*imageGetClassCount)(const void*) = nullptr;
    void* (*imageGetClass)(const void*, size_t) = nullptr;
    if (!Resolve(gameModule, "il2cpp_image_get_class_count", imageGetClassCount)
        || !Resolve(gameModule, "il2cpp_image_get_class", imageGetClass)) {
        return nullptr;
    }
    void* domain = api.domainGet ? api.domainGet() : nullptr;
    if (!domain) return nullptr;
    size_t count = 0;
    const void** assemblies = api.domainGetAssemblies(domain, &count);
    for (size_t i = 0; assemblies && i < count; ++i) {
        const void* image = api.assemblyGetImage(assemblies[i]);
        if (!image) continue;
        const size_t classCount = imageGetClassCount(image);
        for (size_t j = 0; j < classCount; ++j) {
            void* klass = imageGetClass(image, j);
            if (!klass) continue;
            const char* name = api.classGetName(klass);
            if (name && std::strcmp(name, clsName) == 0) {
                return klass;
            }
        }
    }
    return nullptr;
}

static void PreloadDataCenterPhase2IfReady() {
    static bool launched = false;
    if (launched || !gFnPreloadDataCenterPhase || renderedFrameCount < 1) return;
    launched = true;
    __try {
        constexpr int kSelectToGamePhase = 2; // LoadPhase.FromCharacterSelectionToGame
        reinterpret_cast<void (*)(int, const void*)>(gFnPreloadDataCenterPhase)(
            kSelectToGamePhase, gPreloadDataCenterPhaseMethod);
        LogVerbose("datacenter=preload_phase2_started");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        LogVerbose("datacenter=preload_phase2_skipped");
    }
}

struct AsyncOperationHandleUnity {
    void* internalOp;
    std::int32_t version;
    std::int32_t pad;
    void* locationName;
};
static_assert(sizeof(AsyncOperationHandleUnity) == 24);

static void PreloadMissingDataCenterRootsIfReady() {
    static bool attempted = false;
    if (attempted || !gFnPreloadDataCenterPhase || !viewApiReady || !pointerApiReady
        || !pointerApi.invoke || !bootstrapApiReady || !bootstrapApi.str
        || renderedFrameCount < 1) {
        return;
    }
    attempted = true;
    __try {
        HMODULE gameModule = GetModuleHandleW(L"GameAssembly.dll");
        void (*fieldStaticGet)(void*, void*) = nullptr;
        void* (*objectUnbox)(void*) = nullptr;
        if (!Resolve(gameModule, "il2cpp_field_static_get_value", fieldStaticGet)
            || !Resolve(gameModule, "il2cpp_object_unbox", objectUnbox)) {
            return;
        }
        void* dataCenterClass = FindClass("Core.DataCenter", "DataCenterModule");
        if (!dataCenterClass) dataCenterClass = FindClassByName(gameModule, "DataCenterModule");
        if (!dataCenterClass) return;

        void* modulesField = api.classGetFieldFromName(dataCenterClass, "s_modules");
        void* inFlightField = api.classGetFieldFromName(dataCenterClass, "s_inFlightLoads");
        if (!modulesField || !inFlightField) return;
        void* modules = nullptr;
        void* inFlightLoads = nullptr;
        fieldStaticGet(modulesField, &modules);
        fieldStaticGet(inFlightField, &inFlightLoads);
        if (!modules || !inFlightLoads) return;

        void* addrClass = FindClass("UnityEngine.AddressableAssets", "Addressables");
        if (!addrClass) return;
        const void* getInstanceMethod = viewApi.method(addrClass, "get_Instance", 0);
        const void* getResMgrMethod = viewApi.method(addrClass, "get_ResourceManager", 0);
        if (!getInstanceMethod || !getResMgrMethod) return;
        void* exc = nullptr;
        void* addrImpl = pointerApi.invoke(getInstanceMethod, nullptr, nullptr, &exc);
        if (exc || !addrImpl) return;
        exc = nullptr;
        void* resMgr = pointerApi.invoke(getResMgrMethod, nullptr, nullptr, &exc);
        if (exc || !resMgr) return;

        const void* getLocsMethod = viewApi.method(api.objectGetClass(addrImpl), "GetResourceLocations", 3);
        const void* provideMethod = viewApi.method(api.objectGetClass(resMgr), "ProvideResource", 3);
        bool (*fnGetLocs)(void*, void*, void*, void**, const void*) = nullptr;
        if (!provideMethod || !BindMethod(getLocsMethod, fnGetLocs)) return;

        const void* modulesContainsMethod = viewApi.method(api.objectGetClass(modules), "ContainsKey", 1);
        const void* inFlightContainsMethod = viewApi.method(api.objectGetClass(inFlightLoads), "ContainsKey", 1);
        const void* inFlightAddMethod = viewApi.method(api.objectGetClass(inFlightLoads), "Add", 2);
        if (!modulesContainsMethod || !inFlightContainsMethod || !inFlightAddMethod) return;

        constexpr const char* kMissingRoots[] = {
            "ItemSetsDataRoot",
            "AlterationsDataRoot",
            "HintCategoriesDataRoot",
        };
        int preloadedCount = 0;
        for (const char* rootName : kMissingRoots) {
            void* rootClass = FindClassByName(gameModule, rootName);
            void* rootType = rootClass ? UnityType(rootClass) : nullptr;
            if (!rootType) continue;

            void* keyArg[1] = {rootType};
            exc = nullptr;
            void* alreadyLoaded = pointerApi.invoke(modulesContainsMethod, modules, keyArg, &exc);
            if (exc || (alreadyLoaded && *static_cast<const std::uint8_t*>(objectUnbox(alreadyLoaded)) != 0)) continue;

            exc = nullptr;
            void* alreadyRunning = pointerApi.invoke(inFlightContainsMethod, inFlightLoads, keyArg, &exc);
            if (exc || (alreadyRunning && *static_cast<const std::uint8_t*>(objectUnbox(alreadyRunning)) != 0)) continue;

            char keyVal[96]{};
            _snprintf_s(keyVal, sizeof(keyVal), _TRUNCATE, "%s.asset", rootName);
            void* unityKey = bootstrapApi.str(keyVal);
            if (!unityKey) continue;

            void* locations = nullptr;
            if (!fnGetLocs(addrImpl, unityKey, rootType, &locations, getLocsMethod) || !locations) continue;
            void* locsClass = api.objectGetClass(locations);
            const void* countMethod = viewApi.method(locsClass, "get_Count", 0);
            const void* itemMethod = viewApi.method(locsClass, "get_Item", 1);
            if (!countMethod || !itemMethod) continue;

            exc = nullptr;
            void* boxedCount = pointerApi.invoke(countMethod, locations, nullptr, &exc);
            if (exc || !boxedCount || *static_cast<const std::int32_t*>(objectUnbox(boxedCount)) <= 0) continue;

            std::int32_t zero = 0;
            void* idxArg[1] = {&zero};
            exc = nullptr;
            void* loc0 = pointerApi.invoke(itemMethod, locations, idxArg, &exc);
            if (exc || !loc0) continue;

            std::uint8_t releaseOnFail = 1;
            void* provideArgs[3] = {loc0, rootType, &releaseOnFail};
            exc = nullptr;
            void* boxedHandle = pointerApi.invoke(provideMethod, resMgr, provideArgs, &exc);
            if (exc || !boxedHandle) continue;

            void* unboxedHandle = objectUnbox(boxedHandle);
            if (!unboxedHandle || !static_cast<const AsyncOperationHandleUnity*>(unboxedHandle)->internalOp) continue;

            void* addArgs[2] = {rootType, unboxedHandle};
            exc = nullptr;
            pointerApi.invoke(inFlightAddMethod, inFlightLoads, addArgs, &exc);
            if (!exc) ++preloadedCount;
        }
        char msg[96]{};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    "datacenter=preload_missing_roots count=%d", preloadedCount);
        LogVerbose(msg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        LogVerbose("datacenter=preload_missing_roots_skipped");
    }
}

static void PreloadUiSettingsPopupQueueIfReady() {
    static bool attempted = false;
    if (attempted || !viewApiReady || !pointerApiReady || !pointerApi.invoke || renderedFrameCount < 1) return;
    attempted = true;
    __try {
        HMODULE gameModule = GetModuleHandleW(L"GameAssembly.dll");
        void* settingsClass = FindClass("Core.UILogic", "DofusUISettings");
        if (!settingsClass) settingsClass = FindClass("Core.UILogic.Settings", "DofusUISettings");
        if (!settingsClass) settingsClass = FindClassByName(gameModule, "DofusUISettings");
        if (!settingsClass) return;

        const void* getSettingsMethod = viewApi.method(settingsClass, "GetSettings", 0);
        if (!getSettingsMethod) return;
        void* exc = nullptr;
        void* settings = pointerApi.invoke(getSettingsMethod, nullptr, nullptr, &exc);
        if (exc || !settings) return;

        constexpr const char* kUiRefFields[] = {
            "popUpQueueRef",
            "mapGroupElementRef",
        };
        int preloadedCount = 0;
        for (const char* getFieldName : kUiRefFields) {
            void* refField = api.classGetFieldFromName(settingsClass, getFieldName);
            if (!refField) continue;
            void* assetRef = nullptr;
            api.fieldGetValue(settings, refField, &assetRef);
            if (!assetRef) continue;

            const void* runtimeKeyValidMethod = nullptr;
            const void* isValidMethod = nullptr;
            const void* loadAsyncMethod = nullptr;
            for (void* c = api.objectGetClass(assetRef); c; c = api.classGetParent(c)) {
                const char* nameStr = api.classGetName(c);
                if (!loadAsyncMethod && (!nameStr || std::strcmp(nameStr, "AssetReference") != 0)) {
                    loadAsyncMethod = viewApi.method(c, "LoadAssetAsync", 0);
                }
                if (!isValidMethod) isValidMethod = viewApi.method(c, "IsValid", 0);
                if (!runtimeKeyValidMethod) runtimeKeyValidMethod = viewApi.method(c, "RuntimeKeyIsValid", 0);
            }
            bool (*fnRuntimeKeyValid)(void*, const void*) = nullptr;
            bool (*fnIsValid)(void*, const void*) = nullptr;
            if (!loadAsyncMethod
                || !BindMethod(runtimeKeyValidMethod, fnRuntimeKeyValid)
                || !BindMethod(isValidMethod, fnIsValid)) {
                continue;
            }
            const bool keyValid = fnRuntimeKeyValid(assetRef, runtimeKeyValidMethod);
            const bool opValid = fnIsValid(assetRef, isValidMethod);
            if (!ShouldPreloadAsyncUiAssetRef(keyValid, opValid)) continue;

            exc = nullptr;
            pointerApi.invoke(loadAsyncMethod, assetRef, nullptr, &exc);
            if (!exc) ++preloadedCount;
        }
        char msg[96]{};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                    "ui=preload_settings_started count=%d", preloadedCount);
        LogVerbose(msg);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        LogVerbose("ui=preload_settings_skipped");
    }
}

void Tick(void* compositor) {
    if (!ready.load(std::memory_order_acquire) || !compositor) {
        return;
    }
    const DWORD thread = GetCurrentThreadId();
    DWORD unset = 0;
    // The first MonoBehaviour.Update identifies the Unity thread. Runtime loading can run elsewhere.
    mainThread.compare_exchange_strong(unset, thread);
    if (thread != mainThread) {
        return;
    }
#ifdef DOFUS_SHARED_ENGINE
    if (IsNeutralUnityHost() && !PrepareUnityHostSurface()) return;
    ObserveNeutralEngineStartup();
    if (viewApiReady) {
        const bool isPrimary = primaryHandle && compositor == viewApi.target(primaryHandle);
        int sComp = 0;
        for (int s = 1; s < MAX_SESSIONS; ++s) {
            if (views[s].compositorHandle && compositor == viewApi.target(views[s].compositorHandle)) {
                sComp = s;
                break;
            }
        }
        if (isPrimary) {
            const std::uint64_t tPreFrame = PerfClock();
            ++renderedFrameCount;
            PreloadDataCenterPhase2IfReady();
            PreloadMissingDataCenterRootsIfReady();
            PreloadUiSettingsPopupQueueIfReady();
            DrainUiMapMinimapDisplays();
            DrainUiMapRefreshes();
            ReleaseCompletedD3D11Presenters();
            const auto viewFrame = PrepareViewFrame(renderedFrameCount);
            if (viewFrame.hasViews) {
                MaintainForegroundFrameRate(
                    viewFrame.focusedSession, viewFrame.hasFirstFrame, viewFrame.presentation.visibleCount > 0);
                std::uint32_t animatedSessionsMask = 0;
                std::uint32_t visibleSessionsMask = 0;
                for (int s = FIRST_SECONDARY_SESSION; s < MAX_SESSIONS; ++s) {
                    const std::size_t idx = static_cast<std::size_t>(s - FIRST_SECONDARY_SESSION);
                    if (viewFrame.presentation.visible.test(idx)) {
                        visibleSessionsMask |= (1u << s);
                    }
                    // Covered taskbar previews do not need Animator2D loops to advance or flood workers.
                    if (viewFrame.presentation.render.test(idx) && viewFrame.presentation.visible.test(idx)) {
                        animatedSessionsMask |= (1u << s);
                    }
                }
                __try {
                    MaintainAnimator2DPool();
                    PaceAnimators2D(animatedSessionsMask, visibleSessionsMask, viewFrame.focusedSession);
                    FlushDeferredSkins(visibleSessionsMask, viewFrame.focusedSession);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
                DrainDeferredNetworkQueues();
                if (keyboardApiReady) {
                    __try {
                        SyncSharedKeyboardFocus();
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                    }
                }
            }
            AddPerfSection(PerfSection::PreFrame, tPreFrame);
            PresentViewFrame(viewFrame);
            if (nextCloseAssetCleanupMs != 0 && GetTickCount64() >= nextCloseAssetCleanupMs) {
                PurgePvSpriteCacheIfDue(0, true);
            }
            PurgeUnusedAssetsIfDue();
            TrimMemoryAfterCloseIfDue();
            PurgeUnusedAssetsPeriodicallyIfDue();
            SweepAbandonedSequences(GetTickCount64());
            SweepFloatingItems(GetTickCount64());
            SweepDetachedUi(GetTickCount64());
            PurgePvSpriteCacheIfDue();
        }
        if (IsSecondarySession(sComp) && views[sComp].textureHandle) {
            const std::uint64_t tTickB = PerfClock();
            __try {
                UpdateSecondaryWorld(sComp);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                StopViewOnException(sComp);
            }
            __try {
                UpdateUiKeyboardInput(sComp);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                views[sComp].uiKeyEventCount = 0;
                views[sComp].textFieldActive = false;
                Log("ui=keyboard_input_interrupted");
            }
            {
                DWORD inputExceptionCode = 0;
                __try {
                    UpdateWindowInput(sComp);
                    if (keyboardApiReady) UpdateMouse(sComp);
                } __except (inputExceptionCode = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
                    char inputErrMsg[96]{};
                    _snprintf_s(inputErrMsg, sizeof(inputErrMsg), _TRUNCATE,
                                "input=window_input_dispatch_interrupted code=0x%08lx session=%c",
                                static_cast<unsigned long>(inputExceptionCode), SessionLetter(sComp));
                    Log(inputErrMsg);
                    if (keyboardApiReady) ReleaseKeyboard(sComp, true);
                }
            }
            __try {
                UpdateFrustum(sComp);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ReleaseSecondaryFrustum(sComp);
                Log("map=frustum_dispatch_interrupted");
            }
            AddPerfSection(PerfSection::TickB, tTickB);
        }
    }
    if (primaryHandle) {
        if (populationResumeReady && compositor == viewApi.target(primaryHandle)) {
            __try {
                FlushPendingPopulation();
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                populationResumeReady = false;
                for (const auto& entryItem : pendingEntities) ReleasePendingEntity(entryItem);
                pendingEntities.clear();
                Log("entities=deferred_population_interrupted");
            }
        }
        __try {
            const bool enginePass = compositor == viewApi.target(primaryHandle);
            if (enginePass) StartFromLauncher();
            AdvanceBootstrap(compositor);
            if (enginePass && IsNeutralUnityHost()) TickNeutralUnityHost();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            int faultSession = 0;
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (bootstraps[s].compObj == compositor && bootstraps[s].stateObj != BootstrapState::Stopped) {
                    faultSession = s;
                    break;
                }
            }
            if (!IsSecondarySession(faultSession)) {
                for (int s = 1; s < MAX_SESSIONS; ++s) {
                    const auto e = bootstraps[s].stateObj.load(std::memory_order_acquire);
                    if (e != BootstrapState::Available && e != BootstrapState::Running && e != BootstrapState::Stopped) {
                        faultSession = s;
                        break;
                    }
                }
            }
            const char* step = "startup";
            if (IsSecondarySession(faultSession)) {
                bootstraps[faultSession].stateObj = BootstrapState::Stopping;
                if (bootstraps[faultSession].step) step = bootstraps[faultSession].step;
            }
            char message[192]{};
            _snprintf_s(message, sizeof(message), _TRUNCATE,
                         "session=startup_exception session=%c stage=%s code=0x%08lX",
                         IsSecondarySession(faultSession) ? SessionLetter(faultSession) : '?',
                         step, GetExceptionCode());
            Log(message);
        }
        return;
    }
#endif
    const auto identity = reinterpret_cast<std::uintptr_t>(compositor);
    if (lastCompositor != identity) {
        lastCompositor = identity;
        reportedRunning = false;
        LogVerbose("compositor=update_observed");
    }
    if (reportedRunning) {
        return;
    }
    void* klass = api.objectGetClass(compositor);
    void* base = klass;
    void* runningField = nullptr;
    while (base && !runningField) {
        runningField = api.classGetFieldFromName(base, "isRunning");
        if (!runningField) {
            base = api.classGetParent(base);
        }
    }
    if (!runningField) {
        Log("compositor=is_running_field_missing");
        reportedRunning = true;
        return;
    }
    bool running = false;
    api.fieldGetValue(compositor, runningField, &running);
    if (!running) {
        return;
    }
    char message[192]{};
    _snprintf_s(message, sizeof(message), _TRUNCATE,
                 "compositor=ready class=%s", api.classGetName(klass));
    Log(message);
    // The observed instance owns this registry. Treat it as read-only.
    void* registry = ReferenceField(compositor, base, symbols::Compositor_RegistryField);
    if (!registry) Log("compositor=service_registry_missing");
#ifdef DOFUS_SHARED_ENGINE
    if (viewApiReady && !primaryHandle && registry
        && std::strcmp(api.classGetName(klass), "GameCompositor") == 0
        && ReferenceField(compositor, klass, symbols::Compositor_BusField)) {
        primaryHandle = viewApi.keepWeak(compositor, false);
        if (requestedAccountContexts && AccountFromBus(ReferenceField(compositor, klass, symbols::Compositor_BusField)) != 0) {
            accountsApiReady = false;
            Log("accounts=primary_bus_mismatch");
        }
    }
#endif
    reportedRunning = true;
}


void SafeStart(HMODULE game, SecondaryOptions* options) {
    __try {
        Start(game, options);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ready = false;
        Log("engine=init_exception");
    }
}

void SafeTick(void* compositor) {
    __try {
        Tick(compositor);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ready = false;
        Log("engine=tick_exception");
    }
}

#ifdef DOFUS_SHARED_ENGINE
std::uintptr_t SafeScopedCall(
    void* argument, std::uintptr_t next, void* owner, unsigned call,
    const void* original, const void* methodInfo, void* progress) {
    return ScopedCallFn(argument, next, owner, static_cast<SessionCall>(call), original, methodInfo, progress);
}
#endif

} // namespace shared_engine
