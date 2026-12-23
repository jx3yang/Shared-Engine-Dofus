#include "world_state.h"
#include "map_state.h"
#include "presentation/view_state.h"
#include "presentation/frame_presentation.h"
#include "presentation/window_visibility.h"
#include "presentation/renderers/gdi_presenter.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "sessions/options_state.h"
#include "audio/audio_fmod.h"
#include "scene_sweep_schedule.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <chrono>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

static void* layerComponentList = nullptr;
static bool layerComponentListInUse = false;

static bool ClearLayerList(void* handle, const void* clear) {
    void* listPtr = handle && clear ? viewApi.target(handle) : nullptr;
    if (!listPtr) return true;
    void* exception = nullptr;
    pointerApi.invoke(clear, listPtr, nullptr, &exception);
    return exception == nullptr;
}

static void ClearLayerComponents() {
    if (!layerComponentListInUse && !ClearLayerList(layerComponentList, worldApi.clearComponentList)) {
        viewApi.release(layerComponentList);
        layerComponentList = nullptr;
    }
}

static void* UnityListGuard(void* clsPtr, const void* ctorMethod) {
    void* listPtr = pointerApi.allocObject(clsPtr);
    void* exception = nullptr;
    if (listPtr) pointerApi.invoke(ctorMethod, listPtr, nullptr, &exception);
    return (listPtr && !exception) ? viewApi.keep(listPtr, false) : nullptr;
}


void MaintainSecondaryCameraActive(int s) {
    if (!IsSecondarySession(s)) return;
    auto& bootstrap = bootstraps[s];
    if (bootstrap.secondaryCameraObject && bootstrapApiReady && viewApi.isAlive(bootstrap.secondaryCameraObject, nullptr)
        && !bootstrapApi.isObjectActive(bootstrap.secondaryCameraObject, nullptr)) {
        bootstrapApi.setObjectActive(bootstrap.secondaryCameraObject, true, nullptr);
    }
}


bool IsSceneAvailable(UnityScene scene) {
    return worldApi.isSceneValid(&scene, nullptr) && worldApi.isSceneLoaded(&scene, nullptr);
}


bool MaintainCameraScene(SessionRender& render, void* camera) {
    if (!IsSceneAvailable(render.scene)) return false;
    if (worldApi.getCameraScene(camera, nullptr) == render.scene) return true;
    worldApi.setCameraScene(camera, render.scene, nullptr);
    if (worldApi.getCameraScene(camera, nullptr) != render.scene) return false;
    render.sceneAssigned = true;
    render.cameraSceneApplied = render.scene;
    return true;
}


void ReleaseSceneCamera(SessionRender& render, int s) {
    if (!render.camera) return;
    void* camera = viewApi.target(render.camera);
    if (IsInstanceAlive(camera, viewApi.cameraClass)) {
        if (render.sceneAssigned && worldApi.getCameraScene(camera, nullptr) == render.cameraSceneApplied) {
            worldApi.setCameraScene(camera, render.initialCameraScene, nullptr);
        }
        if (render.initialMaskKnown && s == 0) {
            worldApi.setCameraCullingMask(camera, render.initialCameraMask, nullptr);
        }
    }
    viewApi.release(render.camera);
    render.camera = nullptr;
    render.sceneAssigned = false;
    render.initialMaskKnown = false;
}


void* UnityNativePointer(void* objPtr) {
    if (!objPtr || !worldApi.nativePtrField) return nullptr;
    void* nativePtr = nullptr;
    api.fieldGetValue(objPtr, worldApi.nativePtrField, &nativePtr);
    return nativePtr;
}


bool ExtractSceneCullingOffsets(std::uint32_t& cameraSceneOffset, std::uint32_t& sceneHandleOffset,
                                std::uint32_t& sceneMaskOffset) {
    // Unity's standalone player initializes new scenes with mask 0xe000000000000000.
    // Validate all three native offsets against the internal calls under SEH.
    const auto* getScene = static_cast<const std::uint8_t*>(worldApi.cameraSceneIcall);
    const auto* getMask = reinterpret_cast<const std::uint8_t*>(worldApi.getObjectSceneMask);
    if (!getScene || !getMask) return false;
    __try {
        if (getScene[0] != 0x48 || getScene[1] != 0x8b || getScene[2] != 0x81
            || getScene[7] != 0x48 || getScene[8] != 0x85 || getScene[9] != 0xc0
            || getScene[10] != 0x74 || getScene[11] != 0x06
            || getScene[12] != 0x8b || getScene[13] != 0x40
            || getScene[15] != 0x89 || getScene[16] != 0x02 || getScene[17] != 0xc3) {
            return false;
        }
        std::memcpy(&cameraSceneOffset, getScene + 3, sizeof(cameraSceneOffset));
        sceneHandleOffset = getScene[14];
        if (cameraSceneOffset < 0x100 || cameraSceneOffset > 0x2000 || sceneHandleOffset > 0x40) return false;

        const std::uint8_t* bodyMask = getMask;
        if (bodyMask[0] == 0xe9) {
            std::int32_t moveEvent = 0;
            std::memcpy(&moveEvent, bodyMask + 1, sizeof(moveEvent));
            bodyMask = bodyMask + 5 + moveEvent;
        }
        for (size_t i = 0; i + 15 <= 128; ++i) {
            if (bodyMask[i] == 0x48 && bodyMask[i + 1] == 0x8b && bodyMask[i + 2] == 0x81
                && bodyMask[i + 7] == 0x48 && bodyMask[i + 8] == 0x8b && bodyMask[i + 9] == 0x80
                && bodyMask[i + 14] == 0xc3) {
                std::memcpy(&sceneMaskOffset, bodyMask + i + 10, sizeof(sceneMaskOffset));
                return sceneMaskOffset >= 0x20 && sceneMaskOffset <= 0x400;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}


bool IsolateSecondarySceneMask(int s, void* hostCamera, void* secondaryCamera, UnityScene hostScene, UnityScene secondaryScene) {
    if (!IsSecondarySession(s)) return false;
    std::uint32_t cameraSceneOffset = 0, sceneHandleOffset = 0, sceneMaskOffset = 0;
    if (!ExtractSceneCullingOffsets(cameraSceneOffset, sceneHandleOffset, sceneMaskOffset)) return false;
    auto* nativePtrA = static_cast<std::uint8_t*>(UnityNativePointer(hostCamera));
    auto* nativePtrB = static_cast<std::uint8_t*>(UnityNativePointer(secondaryCamera));
    if (!nativePtrA || !nativePtrB || nativePtrA == nativePtrB) return false;
    std::uint8_t* unitySceneA = nullptr;
    std::uint8_t* unitySceneB = nullptr;
    std::memcpy(&unitySceneA, nativePtrA + cameraSceneOffset, sizeof(unitySceneA));
    std::memcpy(&unitySceneB, nativePtrB + cameraSceneOffset, sizeof(unitySceneB));
    if (!unitySceneA || !unitySceneB || unitySceneA == unitySceneB) return false;
    UnityScene handleA = 0, handleB = 0;
    std::memcpy(&handleA, unitySceneA + sceneHandleOffset, sizeof(handleA));
    std::memcpy(&handleB, unitySceneB + sceneHandleOffset, sizeof(handleB));
    if (handleA != hostScene || handleB != secondaryScene) return false;
    std::uint64_t hostMask = 0, secondaryMask = 0;
    std::memcpy(&hostMask, unitySceneA + sceneMaskOffset, sizeof(hostMask));
    std::memcpy(&secondaryMask, unitySceneB + sceneMaskOffset, sizeof(secondaryMask));
    const std::uint64_t targetMask = SceneCullingMask(s);
    if (!hostMask || !secondaryMask || !targetMask || (hostMask & targetMask) != 0) return false;
    std::memcpy(unitySceneB + sceneMaskOffset, &targetMask, sizeof(targetMask));
    if (!hostSceneCullingMask) hostSceneCullingMask = hostMask;
    return true;
}


bool VerifyDisjointObjectMasks(int s, void* hostCamera, void* secondarySceneObject) {
    if (!IsSecondarySession(s) || !worldApi.getObjectSceneMask || !hostSceneCullingMask) return false;
    void* hostCameraObj = worldApi.componentGameObject(hostCamera, nullptr);
    void* nativePtrA = UnityNativePointer(hostCameraObj);
    void* nativePtrB = UnityNativePointer(secondarySceneObject);
    if (!nativePtrA || !nativePtrB) return false;
    const std::uint64_t hostMask = worldApi.getObjectSceneMask(nativePtrA);
    const std::uint64_t secondaryMask = worldApi.getObjectSceneMask(nativePtrB);
    return hostMask == hostSceneCullingMask && secondaryMask == SceneCullingMask(s) && (hostMask & secondaryMask) == 0;
}


bool OpenSecondaryWorld(int s, void* hostCamera) {
    if (!IsSecondarySession(s) || !worldApiReady) return false;
    if (!BindBackgroundRenderApi() || (!worldApi.createScene
        && (!BindUnityCall("UnityEngine.SceneManagement.SceneManager::CreateScene_Injected", worldApi.createScene)
            || !BindUnityCall("UnityEngine.PhysicsSceneExtensions::GetPhysicsScene_Internal_Injected", worldApi.getPhysicsScene)
            || !BindUnityCall("UnityEngine.PhysicsScene::IsValid_Internal_Injected", worldApi.isPhysicsSceneValid)
            || !BindUnityCall("UnityEngine.Physics::Simulate_Internal_Injected", worldApi.simulatePhysics)
            || !BindUnityCall("UnityEngine.Time::get_frameCount", worldApi.frameCount)
            || !BindUnityCall("UnityEngine.Time::get_fixedTimeAsDouble", worldApi.physicsAccumulator)
            || !BindUnityCall("UnityEngine.Time::get_fixedDeltaTime", worldApi.physicsStep)
            || !BindUnityCall("UnityEngine.Camera::get_scene_Injected", worldApi.cameraSceneIcall)
            || !BindUnityCall("UnityEngine.GameObject::get_sceneCullingMask_Injected", worldApi.getObjectSceneMask)))) {
        Log("world=unity_icalls_unavailable");
        return false;
    }
    InitializeUnityCursor();
    auto& rendererA = sessionRenders[0];
    auto& rendererS = sessionRenders[s];
    auto& m = worlds[s];
    auto& bootstrap = bootstraps[s];
    if (!rendererA.camera) {
        rendererA.initialCameraScene = worldApi.getCameraScene(hostCamera, nullptr);
        rendererA.scene = IsSceneAvailable(rendererA.initialCameraScene) ? rendererA.initialCameraScene : worldApi.activeScene(nullptr);
        if (!IsSceneAvailable(rendererA.scene)) return false;
        rendererA.camera = viewApi.keepWeak(hostCamera, false);
        rendererA.initialCameraMask = worldApi.getCameraCullingMask(hostCamera, nullptr);
        rendererA.initialMaskKnown = true;
    }
    if (!IsSceneAvailable(rendererA.scene)) return false;
    wchar_t title[32]{};
    const int titleLen = _snwprintf_s(title, std::size(title), _TRUNCATE, L"Carte Dofus %c", static_cast<wchar_t>(SessionLetter(s)));
    if (titleLen <= 0) return false;
    const UnitySceneName nameStr{title, static_cast<std::int32_t>(titleLen)};
    constexpr int physics2DAnd3D = 3; // LocalPhysicsMode.Physics2D | LocalPhysicsMode.Physics3D
    worldApi.createScene(&nameStr, &physics2DAnd3D, &rendererS.scene);
    m.created = worldApi.isSceneValid(&rendererS.scene, nullptr) && rendererS.scene != rendererA.scene;
    if (!m.created) {
        Log("world=scene_create_rejected");
        return false;
    }
    worldApi.getPhysicsScene(&rendererS.scene, &m.physicsScene);
    const PhysicsScene mainObj = worldApi.defaultPhysicsScene(nullptr);
    if (!worldApi.isPhysicsSceneValid(&m.physicsScene)
        || (mainObj.index == m.physicsScene.index && mainObj.version == m.physicsScene.version)) {
        Log("world=physics_not_isolated");
        return false;
    }
    rendererS.camera = viewApi.keepWeak(bootstrap.secondaryCamera, false);
    rendererS.initialCameraScene = worldApi.getCameraScene(bootstrap.secondaryCamera, nullptr);
    if (!sharedRendererType) sharedRendererType = UnityType(worldApi.rendererClass);
    if (!sharedSceneRootsList) {
        sharedSceneRootsList = UnityListGuard(worldApi.objectListClass, worldApi.objectListCtor);
    }
    if (!layerComponentList && worldApi.getRenderersInChildrenList) {
        layerComponentList = UnityListGuard(worldApi.componentListClass, worldApi.componentListCtor);
        if (layerComponentList) LogVerbose("world=component_list_reused");
    }
    if (!rendererA.camera || !rendererS.camera || !sharedRendererType || !sharedSceneRootsList
        || !MaintainCameraScene(rendererS, bootstrap.secondaryCamera) || !MaintainCameraScene(rendererA, hostCamera)) {
        Log("world=camera_assignment_rejected");
        return false;
    }
    MaintainCameraMask(hostCamera, 0);
    MaintainCameraMask(bootstrap.secondaryCamera, s);
    if (!IsolateSecondarySceneMask(s, hostCamera, bootstrap.secondaryCamera, rendererA.scene, rendererS.scene)) {
        Log("world=culling_mask_unavailable");
        return false;
    }
    LogVerbose("world=cameras_bound_to_distinct_scenes");
    if (!sharedRestoreRunInBackground && !worldApi.background()) {
        sharedRestoreRunInBackground = true;
        worldApi.setRunInBackground(true);
    }
    m.physicsAccumulator = worldApi.physicsAccumulator();
    LogVerbose("world=physics_scene_isolated");
    return true;
}


void ReleaseSecondaryFrustum(int s) {
    if (!IsSecondarySession(s)) return;
    for (void** handle : {&secondaryFbeServices[s], &hoveredFrustumElements[s], &pressedFrustumElements[s]}) {
        if (*handle) {
            viewApi.release(*handle);
            *handle = nullptr;
        }
    }
    prevFrustumLeftButton[s] = false;
}


void CloseSecondaryWorld(int s) {
    if (!IsSecondarySession(s)) return;
    ReleaseSecondaryFrustum(s);
    auto& m = worlds[s];
    for (void* handle : m.rootsList) {
        if (handle) {
            void* objPtr = viewApi.target(handle);
            if (viewApi.isAlive(objPtr, nullptr)) bootstrapApi.setObjectActive(objPtr, false, nullptr);
            viewApi.release(handle);
        }
    }
    ReleaseSceneCamera(sessionRenders[s], s);
    if (sessionRenders[s].mapOwner) {
        viewApi.release(sessionRenders[s].mapOwner);
        sessionRenders[s].mapOwner = nullptr;
    }
    if (tuGlobalsSnapshot[s]) {
        viewApi.release(tuGlobalsSnapshot[s]);
        tuGlobalsSnapshot[s] = nullptr;
    }
    tuRefractionFlag[s] = 0;
    ReleaseSessionAudioService(s);
    if (m.created && IsSceneAvailable(sessionRenders[s].scene)) {
        worldApi.unloadScene(sessionRenders[s].scene, 0, nullptr);
    }
    m = {};
    sessionRenders[s] = {};
    ClearLayerComponents();
    ClearLayerList(sharedSceneRootsList, worldApi.clearRootList);

    if (!IsSecondaryWorldActive()) {
        ReleaseDeferredAssetCaches(true);
        if (tuGlobalsSnapshot[0]) {
            viewApi.release(tuGlobalsSnapshot[0]);
            tuGlobalsSnapshot[0] = nullptr;
        }
        tuRefractionFlag[0] = 0;
        ReleaseStaticMapState();
        ReleaseSceneCamera(sessionRenders[0], 0);
        if (sessionRenders[0].mapOwner) {
            viewApi.release(sessionRenders[0].mapOwner);
            sessionRenders[0].mapOwner = nullptr;
        }
        for (void** handle : {&sharedSceneRootsList, &layerComponentList}) {
            if (*handle) {
                viewApi.release(*handle);
                *handle = nullptr;
            }
        }
        if (sharedRestoreRunInBackground) {
            worldApi.setRunInBackground(false);
            sharedRestoreRunInBackground = false;
        }
        sessionRenders[0] = {};
        hostSceneCullingMask = 0;
    } else {
        PurgeAssetsAfterSessionClose();
    }
}


static void** ReadUnityListItems(void* listPtr, void* itemsFieldPtr, void* sizeFieldPtr, std::uint32_t& itemCount) {
    int byteSize = 0;
    void* arrObj = nullptr;
    api.fieldGetValue(listPtr, sizeFieldPtr, &byteSize);
    api.fieldGetValue(listPtr, itemsFieldPtr, &arrObj);
    itemCount = 0;
    if (byteSize <= 0 || !arrObj) return nullptr;
    itemCount = (std::min)(static_cast<std::uint32_t>(byteSize), worldApi.arrayLength(arrObj));
    return reinterpret_cast<void**>(static_cast<char*>(arrObj) + worldApi.arrayHeaderBytes());
}


// The standalone player culls renderers by camera.cullingMask. Isolate renderers
// and canvases on unused layers while preserving cell collider layers. Reapply
// the mask before each RenderCameraStack.
static void ApplyComponentsLayer(void* rootNode, void* compType, int layer,
                                     unsigned* counterVal, unsigned* fixedCount, bool includeInactive,
                                     bool repairPrimary = false) {
    if (!compType) return;
    // The full scene passes also include inactive renderers. Reuse the list to avoid
    // allocating two managed arrays per root during map changes and periodic repairs.
    void* listPtr = GetCurrentThreadId() == mainThread && !layerComponentListInUse && layerComponentList
        ? viewApi.target(layerComponentList) : nullptr;
    if (listPtr) layerComponentListInUse = true;
    __try {
        std::uint32_t itemCount = 0;
        void** compArray = nullptr;
        if (listPtr) {
            worldApi.getRenderersInChildrenList(rootNode, compType, false, true, includeInactive, false, listPtr, nullptr);
            compArray = ReadUnityListItems(listPtr, worldApi.componentListItemsField,
                                              worldApi.componentListSizeField, itemCount);
        } else if (void* arrObj = worldApi.getRenderersInChildren(rootNode, compType, includeInactive, nullptr)) {
            itemCount = worldApi.arrayLength(arrObj);
            compArray = reinterpret_cast<void**>(static_cast<char*>(arrObj) + worldApi.arrayHeaderBytes());
        }
        for (std::uint32_t i = 0; i < itemCount; ++i) {
            void* compPtr = compArray[i];
            if (!viewApi.isAlive(compPtr, nullptr)) continue;
            void* objPtr = worldApi.componentGameObject(compPtr, nullptr);
            if (!viewApi.isAlive(objPtr, nullptr)) continue;
            if (counterVal) ++(*counterVal);
            const int currentLayer = worldApi.getObjectLayer(objPtr, nullptr);
            if (repairPrimary ? IsSecondaryLayer(currentLayer) : currentLayer != layer) {
                worldApi.setObjectLayer(objPtr, layer, nullptr);
                if (fixedCount) ++(*fixedCount);
            }
        }
    } __finally {
        if (listPtr) layerComponentListInUse = false;
    }
}


void ApplyLayerToHierarchy(void* rootNode, int layer,
                         unsigned* rendererCount, unsigned* fixedCount, bool includeInactive) {
    if (!viewApi.isAlive(rootNode, nullptr)) return;
    if (!includeInactive && mapApi.isObjectActiveInHierarchy && !mapApi.isObjectActiveInHierarchy(rootNode, nullptr)) return;
    if (worldApi.getObjectLayer(rootNode, nullptr) != layer) {
        worldApi.setObjectLayer(rootNode, layer, nullptr);
        if (fixedCount) ++(*fixedCount);
    }
    ApplyComponentsLayer(rootNode, sharedRendererType, layer, rendererCount, fixedCount, includeInactive);
    ApplyComponentsLayer(rootNode, sharedCanvasType, layer, nullptr, fixedCount, includeInactive);
}


bool ReadSceneRoots(UnityScene scene, void**& objList, std::uint32_t& itemCount) {
    objList = nullptr;
    itemCount = 0;
    if (!sharedSceneRootsList || !IsSceneAvailable(scene)) return false;
    void* listPtr = viewApi.target(sharedSceneRootsList);
    if (!listPtr) return false;
    worldApi.getSceneRoots(&scene, listPtr, nullptr);
    objList = ReadUnityListItems(listPtr, worldApi.listItemsField, worldApi.listSizeField, itemCount);
    return true;
}


unsigned RepairHostHierarchyLayers(void* rootNode) {
    if (!viewApi.isAlive(rootNode, nullptr)) return 0;
    unsigned repairedCount = 0;
    if (IsSecondaryLayer(worldApi.getObjectLayer(rootNode, nullptr))) {
        worldApi.setObjectLayer(rootNode, 0, nullptr);
        ++repairedCount;
    }
    ApplyComponentsLayer(rootNode, sharedRendererType, 0, nullptr, &repairedCount, true, true);
    ApplyComponentsLayer(rootNode, sharedCanvasType, 0, nullptr, &repairedCount, true, true);
    return repairedCount;
}


static void RepairHostTileParentLayers() {
    // The host tile parent can live in DontDestroyOnLoad. Recycled tiles outside the
    // host scene must also shed their secondary layer to stay visible.
    void* hostTilesParent = nullptr;
    if (sessionTileParents && activeStaticMapSession != 0) {
        if (void* arrObj = viewApi.target(sessionTileParents)) {
            hostTilesParent = FactoryReferenceSlots(arrObj)[0];
        }
    } else if (mapApiReady && mapApi.staticTilesParentField) {
        pointerApi.readStatic(mapApi.staticTilesParentField, &hostTilesParent);
    }
    if (viewApi.isAlive(hostTilesParent, nullptr)
        && !IsSecondarySession(SessionFromScene(worldApi.objectScene(hostTilesParent, nullptr)))) {
        const unsigned repairedCount = RepairHostHierarchyLayers(hostTilesParent);
        static bool primarySelectionFixed = false;
        if (hostCombatTilesToSync && repairedCount > 0 && !primarySelectionFixed) {
            primarySelectionFixed = true;
            LogVerbose("combat=primary_cell_selection_layer_repaired");
        }
        hostCombatTilesToSync = false;
    }
}


// Check active entities and effects before rendering. New Animator2D children
// can appear on layer 0 between full sweeps. Static tiles need no per-frame scan.
// Secondary cameras cull strictly to their own layer, so only the rendering session
// needs a pre-render repair; the primary camera sees layer 0 and syncs all sessions.
void SyncSecondaryEntityLayers(int targetSession) {
    if (!IsSecondaryWorldActive() || !worldApiReady || !entityFactoryApiReady) return;
    static std::array<int, MAX_SESSIONS> lastSyncFrame = [] {
        std::array<int, MAX_SESSIONS> init;
        init.fill(-1);
        return init;
    }();
    const int frameCount = worldApi.frameCount();
    const int start = IsSecondarySession(targetSession) ? targetSession : FIRST_SECONDARY_SESSION;
    const int endPos = IsSecondarySession(targetSession) ? (targetSession + 1) : MAX_SESSIONS;

    bool toProcess = false;
    for (int s = start; s < endPos; ++s) {
        if (lastSyncFrame[s] != frameCount && worlds[s].created && entityFactories[s].references) {
            toProcess = true;
            break;
        }
    }
    if (!toProcess) return;
    PerfSectionGuard elapsed(PerfSection::ActiveEntitiesSync);

    static std::array<bool, MAX_SESSIONS> loggedFix{};
    for (int s = start; s < endPos; ++s) {
        if (lastSyncFrame[s] == frameCount) continue;
        lastSyncFrame[s] = frameCount;
        if (!worlds[s].created || !entityFactories[s].references) continue;
        void* arrObj = viewApi.target(entityFactories[s].references);
        if (!arrObj) continue;
        void** rootsList = FactoryReferenceSlots(arrObj);
        const int layer = SessionLayer(s);
        unsigned repairedCount = 0;
        for (void* objPtr : {rootsList[3], rootsList[4]}) {
            ApplyLayerToHierarchy(objPtr, layer, nullptr, &repairedCount, false);
        }
        if (repairedCount > 0 && !loggedFix[s]) {
            loggedFix[s] = true;
            char msg[128]{};
            _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                         "world=entity_layer_repaired_before_render session=%c repaired=%u",
                         SessionLetter(s), repairedCount);
            LogVerbose(msg);
        }
    }
    ClearLayerComponents();
}


static void ScanSceneLayers(int s, bool fullScan, ULONGLONG now) {
    const bool primary = s == 0;
    auto& scene = sessionRenders[s];
    if (fullScan || scene.layerSweepScene != scene.scene) {
        scene.layerSweepScene = scene.scene;
        scene.nextLayerRoot = 0;
    }

    const auto scanStart = PerfClock();
    using Clock = std::chrono::steady_clock;
    const auto deadline = fullScan ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds(1);
    unsigned roots = 0;
    unsigned renderers = 0;
    void** objects = nullptr;
    std::uint32_t count = 0;
    __try {
        if (ReadSceneRoots(scene.scene, objects, count)) {
            // Read a fresh root list for every slice. Unity objects can move or be destroyed
            // between frames, and a background sweep must not retain those objects.
            while (scene.nextLayerRoot < count) {
                void* root = objects[scene.nextLayerRoot++];
                if (primary) {
                    RepairHostHierarchyLayers(root);
                } else if (viewApi.isAlive(root, nullptr)) {
                    ++roots;
                    ApplyLayerToHierarchy(root, SessionLayer(s), fullScan ? &renderers : nullptr);
                }
                if (!fullScan && Clock::now() >= deadline) break;
            }
        }
        if (scene.nextLayerRoot >= count) {
            scene.nextLayerRoot = 0;
            scene.nextLayerSweep = now + (primary ? 2000 : 500);
            if (primary) RepairHostTileParentLayers();
        }
        if (fullScan && !primary) {
            worlds[s].lastSecondaryRoots = roots;
            worlds[s].lastSecondaryRenderers = renderers;
        }
    } __finally {
        ClearLayerComponents();
        ClearLayerList(sharedSceneRootsList, worldApi.clearRootList);
        AddPerfSection(primary ? PerfSection::HostPoolSync : PerfSection::SecondaryLayerSync, scanStart);
    }
}


void SyncSceneLayers(int firstReadyScene) {
    if (!IsSecondaryWorldActive()) return;
    const ULONGLONG nowTick = GetTickCount64();
    const bool firstReadyPass = IsSecondarySession(firstReadyScene);
    static SceneSweepSchedule<MAX_SESSIONS> schedule;
    std::array<bool, MAX_SESSIONS> due{};
    if (!firstReadyPass && !HasLayerSweepWork(worlds, sessionRenders, nowTick, IsSceneAvailable)) {
        // Preserve the once-per-frame gate even if another camera enters later.
        schedule.Select(worldApi.frameCount(), due);
        return;
    }
    bool fullScanRan = false;
    int knownCameraCount = 1;
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        auto& m = worlds[s];
        const auto& scene = sessionRenders[s];
        if (!m.created || !IsSceneAvailable(scene.scene)) continue;
        ++knownCameraCount;
        if (firstReadyPass ? s == firstReadyScene : (m.layersToSync && !fullScanRan)) {
            m.layersToSync = false;
            ScanSceneLayers(s, true, nowTick);
            fullScanRan = true;
        } else if (!firstReadyPass) {
            due[s] = scene.layerSweepScene != scene.scene || nowTick >= scene.nextLayerSweep;
        }
    }

    if (fullScanRan) {
        due.fill(false);
    } else if (!firstReadyPass) {
        const auto& primary = sessionRenders[0];
        due[0] = (primary.layerSweepScene != primary.scene || nowTick >= primary.nextLayerSweep)
            && IsSceneAvailable(primary.scene);
    }
    const int periodicScene = schedule.Select(worldApi.frameCount(), due);
    if (IsValidSession(periodicScene)) {
        if (periodicScene > 0 && sessionRenders[periodicScene].nextLayerRoot == 0) {
            CountPerfLayerSync(LayerSyncOrigin::Timer500ms);
        }
        ScanSceneLayers(periodicScene, false, nowTick);
    }
    if (!fullScanRan && (!IsValidSession(periodicScene) || sessionRenders[periodicScene].nextLayerRoot != 0)) return;

    if (worldApi.cameraCount(nullptr) > knownCameraCount) {
        if (void* cameras = worldApi.getAllCameras(nullptr)) {
            const auto camCount = worldApi.arrayLength(cameras);
            auto* arrObj = reinterpret_cast<void**>(static_cast<char*>(cameras) + worldApi.arrayHeaderBytes());
            for (std::uint32_t i = 0; i < camCount; ++i) {
                void* cam = arrObj[i];
                if (!IsInstanceAlive(cam, viewApi.cameraClass)) continue;
                bool isSecondaryCam = false;
                for (int s = 1; s < MAX_SESSIONS; ++s) {
                    if (cam == bootstraps[s].secondaryCamera) {
                        isSecondaryCam = true;
                        break;
                    }
                }
                if (isSecondaryCam) continue;
                const int maskVal = worldApi.getCameraCullingMask(cam, nullptr);
                if ((maskVal & ALL_SECONDARY_LAYERS_MASK) != 0) {
                    worldApi.setCameraCullingMask(cam, maskVal & ~ALL_SECONDARY_LAYERS_MASK, nullptr);
                }
            }
        }
    }
}


void MaintainCameraMask(void* camera, int s) {
    const int maskVal = worldApi.getCameraCullingMask(camera, nullptr);
    if (IsSecondarySession(s)) {
        const int destTarget = SessionLayerMask(s);
        if (maskVal != 0 && maskVal != destTarget) {
            worldApi.setCameraCullingMask(camera, destTarget, nullptr);
        }
        return;
    }
    if ((maskVal & ALL_SECONDARY_LAYERS_MASK) != 0) {
        worldApi.setCameraCullingMask(camera, maskVal & ~ALL_SECONDARY_LAYERS_MASK, nullptr);
    }
}


void HandleCameraRender(void* context, void* camera, bool last, const void* original, const void* methodInfo) {
    const auto rend = reinterpret_cast<void (*)(void*, void*, bool, const void*)>(original);
    const bool renderThread = GetCurrentThreadId() == mainThread;
    if (!IsSecondaryWorldActive() || !renderThread || !camera) {
        rend(context, camera, last, methodInfo);
        if (renderThread && camera && IsNeutralEngineValidation()) {
            static bool observe = false;
            static unsigned frameTotal = 0;
            static ULONGLONG nextSampleMs = GetTickCount64() + 5000;
            if (!observe) {
                observe = true;
                LogVerbose("neutral_host=camera_render_observed");
            }
            ++frameTotal;
            const ULONGLONG nowTick = GetTickCount64();
            if (nowTick >= nextSampleMs) {
                char message[80]{};
                _snprintf_s(message, sizeof(message), _TRUNCATE, "neutral_host=camera_frames count=%u", frameTotal);
                LogVerbose(message);
                nextSampleMs = nowTick + 5000;
                frameTotal = 0;
            }
        }
        return;
    }
    int s = 0;
    for (int k = 1; k < MAX_SESSIONS; ++k) {
        if (worlds[k].created && camera == bootstraps[k].secondaryCamera) {
            s = k;
            break;
        }
    }
    // Throttle the hidden host separately from covered account windows, which still
    // need live taskbar and Alt-Tab previews. Check before per-frame layer repairs
    // so skipped host frames do not walk secondary entity trees.
    static std::uint64_t lastNeutralHostRenderMs = 0;
    if (s == 0 && IsNeutralUnityHost() && !IsNeutralEngineValidation()) {
        if ((renderedFrameCount % 60ULL) != 0ULL
            || !AllowThrottledRender(GetTickCount64(), lastNeutralHostRenderMs, NeutralHostMinIntervalMs)) {
            return;
        }
    }
    static std::uint64_t lastCoveredPrimaryRenderMs = 0;
    if (s == 0 && IsViewCovered(0) && BringSecondaryWindowToFront()) {
        if ((renderedFrameCount % CoveredPreviewFrameInterval) != 0ULL
            || !AllowThrottledRender(GetTickCount64(), lastCoveredPrimaryRenderMs, CoveredPreviewMinIntervalMs)) {
            return;
        }
    }
    static int lastLayerCheck = -1;
    const int frame = worldApi.frameCount();
    if (lastLayerCheck != frame) {
        lastLayerCheck = frame;
        SyncSceneLayers();
    } else if (IsSecondarySession(s) && worlds[s].layersToSync) {
        // Limit mid-frame repairs to the rendering camera's scene during concurrent logins.
        SyncSceneLayers(s);
    }
    SyncSecondaryEntityLayers(s);
    MaintainCameraMask(camera, s);
    auto& render = sessionRenders[s];
    if (s == 0 && (!render.camera || camera != viewApi.target(render.camera))) {
        if (camera != bootstrapApi.mainCamera(nullptr)) {
            rend(context, camera, last, methodInfo);
            return;
        }
        ReleaseSceneCamera(render, 0);
        render.camera = viewApi.keepWeak(camera, false);
        render.initialCameraScene = worldApi.getCameraScene(camera, nullptr);
        render.initialCameraMask = worldApi.getCameraCullingMask(camera, nullptr);
        render.initialMaskKnown = true;
        MaintainCameraMask(camera, 0);
        IsolateHostCameraVolume(camera);
        if (IsSceneAvailable(render.initialCameraScene) && SessionFromScene(render.initialCameraScene) == 0) {
            render.scene = render.initialCameraScene;
        }
    }
    if (s == 0 && !IsSceneAvailable(render.scene)) render.scene = worldApi.activeScene(nullptr);
    const bool invalidScene = !render.camera || (s == 0 && SessionFromScene(render.scene) != 0) || !MaintainCameraScene(render, camera);
    if (invalidScene) {
        if (IsSecondarySession(s)) {
            if (bootstraps[s].stateObj != BootstrapState::Stopping) Log("world=camera_scene_lost");
            bootstraps[s].stateObj = BootstrapState::Stopping;
            return;
        }
    }
    if (IsSecondarySession(s) && bootstraps[s].stateObj == BootstrapState::Stopping) return;

    const auto prevVal = EnterVisualContext(s, SwitchOrigin::CameraRender);
    const std::uint64_t tCam = PerfClock();
    __try {
        if (s == 0 && hostCombatTilesToSync) RepairHostTileParentLayers();
        ReplaySessionShaderGlobals(camera, s);
        rend(context, camera, last, methodInfo);
        AddPerfSection(IsSecondarySession(s) ? PerfSection::SecondaryCameraRender : PerfSection::HostCameraRender, tCam);
        if (IsSecondarySession(s)) FinishViewRender(s);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void TrackMapRender(void* loaderObj, int s) {
    if (!IsValidSession(s)) return;
    auto& currVal = sessionRenders[s];
    void* render = nullptr;
    api.fieldGetValue(loaderObj, worldApi.renderField, &render);
    if (render) {
        for (int k = 0; k < MAX_SESSIONS; ++k) {
            if (k == s) continue;
            if (sessionRenders[k].mapOwner && render == viewApi.target(sessionRenders[k].mapOwner)) {
                Log("world=loaders_sharing_renderer");
                if (IsSecondarySession(s)) bootstraps[s].stateObj = BootstrapState::Stopping;
                return;
            }
        }
        if (api.objectGetClass(render) == worldApi.renderClass) {
            if (currVal.mapOwner && render == viewApi.target(currVal.mapOwner)) return;
            if (void* reference = viewApi.keepWeak(render, false)) {
                if (currVal.mapOwner) viewApi.release(currVal.mapOwner);
                currVal.mapOwner = reference;
                return;
            }
        }
    }
    if (IsSecondarySession(s)) {
        Log("world=renderer_without_owner");
        bootstraps[s].stateObj = BootstrapState::Stopping;
    }
}


bool IsolateMapRoot(int s, void* objPtr) {
    if (!IsSecondarySession(s)) return false;
    auto& m = worlds[s];
    const auto scene = sessionRenders[s].scene;
    if (!m.created || !IsSceneAvailable(scene)
        || !IsInstanceAlive(objPtr, bootstrapApi.objectClass)) {
        return false;
    }
    void** availSlot = nullptr;
    for (void*& handle : m.rootsList) {
        void* rootNode = handle ? viewApi.target(handle) : nullptr;
        if (rootNode == objPtr) {
            availSlot = &handle;
            break;
        }
        if (!availSlot && !viewApi.isAlive(rootNode, nullptr)) availSlot = &handle;
    }
    if (!availSlot) return false;
    if (!*availSlot || viewApi.target(*availSlot) != objPtr) {
        if (*availSlot) viewApi.release(*availSlot);
        *availSlot = viewApi.keepWeak(objPtr, false);
        if (!*availSlot) return false;
    }
    if (worldApi.objectScene(objPtr, nullptr) != scene) worldApi.moveObjectToScene(objPtr, scene, nullptr);
    ApplyLayerToHierarchy(objPtr, SessionLayer(s));
    m.layersToSync = true;
    CountPerfLayerSync(LayerSyncOrigin::MapRoot);
    m.nextCheckMs = 0;
    return worldApi.objectScene(objPtr, nullptr) == scene;
}


void AttachMapRoot(int s, void* objPtr) {
    if (!IsSecondarySession(s)) return;
    __try {
        if (IsolateMapRoot(s, objPtr)) return;
        if (viewApi.isAlive(objPtr, nullptr)) bootstrapApi.setObjectActive(objPtr, false, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("world=root_isolation_exception");
    }
    Log("world=root_not_isolated");
    bootstraps[s].stateObj = BootstrapState::Stopping;
}


bool HasSecondaryMapRender(int s) {
    if (!IsSecondarySession(s)) return false;
    bool hasRenderer = false;
    for (void* handle : worlds[s].rootsList) {
        void* rootNode = handle ? viewApi.target(handle) : nullptr;
        if (!viewApi.isAlive(rootNode, nullptr)) continue;
        if (worldApi.objectScene(rootNode, nullptr) != sessionRenders[s].scene) {
            Log("world=root_left_scene");
            bootstraps[s].stateObj = BootstrapState::Stopping;
            return false;
        }
        if (!hasRenderer) hasRenderer = worldApi.getFirstChildComponent(rootNode, sharedRendererType, false, nullptr) != nullptr;
    }
    return hasRenderer;
}


void UpdateSecondaryWorld(int s) {
    if (!IsSecondarySession(s)) return;
    auto& m = worlds[s];
    auto& bootstrap = bootstraps[s];
    if (!m.created || !sessionRenders[s].mapOwner || !bootstrap.secondaryCamera || !bootstrap.secondaryPanel
        || bootstrap.stateObj == BootstrapState::Stopping || !IsSceneAvailable(sessionRenders[s].scene)
        || !worldApi.isPhysicsSceneValid(&m.physicsScene)) {
        return;
    }
    PerfSectionGuard physicsGuard(PerfSection::PhysicsWorld);
    const double timeSec = worldApi.physicsAccumulator();
    const float stepVal = worldApi.physicsStep();
    if (std::isfinite(timeSec) && std::isfinite(stepVal) && stepVal > 0 && timeSec > m.physicsAccumulator) {
        constexpr int allSteps = 7;
        constexpr int allOptions = 3;
        const int iterations = static_cast<int>(std::fmin(8, std::round((timeSec - m.physicsAccumulator) / stepVal)));
        for (int i = 0; i < iterations; ++i) {
            worldApi.simulatePhysics(&m.physicsScene, stepVal, allSteps, allOptions);
        }
        m.physicsAccumulator = timeSec;
    }
    const ULONGLONG nowTick = GetTickCount64();
    if (nowTick < m.nextCheckMs) return;
    m.nextCheckMs = nowTick + (m.show ? 500 : 100);
    m.show = HasSecondaryMapRender(s);
    if (m.show && !m.log) {
        m.log = true;
        char msg[80]{};
        _snprintf_s(msg, sizeof(msg), _TRUNCATE, "session=map_visible session=%c", SessionLetter(s));
        Log(msg);
    }
    if (m.show && !m.loggedLayerIsolation) {
        SyncSceneLayers(s);
        m.loggedLayerIsolation = true;
        void* hostCamera = sessionRenders[0].camera ? viewApi.target(sessionRenders[0].camera) : nullptr;
        const unsigned maskA = IsInstanceAlive(hostCamera, viewApi.cameraClass)
            ? static_cast<unsigned>(worldApi.getCameraCullingMask(hostCamera, nullptr)) : 0u;
        const unsigned maskS = IsInstanceAlive(bootstrap.secondaryCamera, viewApi.cameraClass)
            ? static_cast<unsigned>(worldApi.getCameraCullingMask(bootstrap.secondaryCamera, nullptr)) : 0u;
        char message[176]{};
        _snprintf_s(message, sizeof(message), _TRUNCATE,
                     "world=layer_isolation_active session=%c roots=%u renderers=%u mask_a=0x%08x mask_s=0x%08x",
                     SessionLetter(s), m.lastSecondaryRoots, m.lastSecondaryRenderers, maskA, maskS);
        LogVerbose(message);
    }
}


std::uintptr_t HandleWorldCall(void* argument, std::uintptr_t next, void* owner, SessionCall call,
                         const void* original, const void* methodInfo, void* third) {
    const bool onThread = mapApiReady && mainThread == GetCurrentThreadId();
    auto cameraDeSession = [](int s) -> void* {
        if (!IsSecondarySession(s)) return nullptr;
        const auto* sess = publishedSessions[s].load(std::memory_order_acquire);
        if (!sess || sess->compObj != bootstraps[s].compObj) return nullptr;
        return IsInstanceAlive(bootstraps[s].secondaryCamera, viewApi.cameraClass) ? bootstraps[s].secondaryCamera : nullptr;
    };
    switch (call) {
    case SessionCall::MapServiceCamera:
        if (onThread) {
            const int s = SessionFromMapService(mapApi.camera, owner);
            if (IsSecondarySession(s)) {
                return reinterpret_cast<std::uintptr_t>(cameraDeSession(s));
            }
        }
        return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
    case SessionCall::MapLoadingCamera:
        if (onThread) {
            const int s = SessionFromMapService(mapApi.loading, owner);
            if (IsSecondarySession(s)) {
                void* camera = cameraDeSession(s);
                if (!camera) {
                    bootstraps[s].stateObj = BootstrapState::Stopping;
                    bootstrapApi.throwException(viewApi.target(bootstraps[s].errorHandle));
                    return 0;
                }
                third = camera;
            }
        }
        return reinterpret_cast<std::uintptr_t (*)(void*, std::uintptr_t, void*, const void*)>(original)(
            argument, next, third, methodInfo);
    case SessionCall::MapPress:
    case SessionCall::MapRightPress:
    case SessionCall::KeepMap:
    case SessionCall::MapRelease:
    case SessionCall::MapRightRelease:
        if (onThread) {
            int s = SessionFromMapService(mapApi.cells, owner);
            if (!IsSecondarySession(s)) s = SessionFromMapService(mapApi.iterCursor, owner);
            if (IsSecondarySession(s)) {
                if (!worlds[s].show || !SessionMapFocus(s)) return false;
                auto& mouseBtn = worlds[s].buttons[(call == SessionCall::MapRightPress
                                                  || call == SessionCall::MapRightRelease) ? 1 : 0];
                const int frameCount = worldApi.frameCount();
                if (call == SessionCall::KeepMap) return mouseBtn.Held(frameCount);
                if (call == SessionCall::MapRelease || call == SessionCall::MapRightRelease) {
                    return mouseBtn.ReadRelease(frameCount);
                }
                const bool receivedObj = mouseBtn.pressed.Read(frameCount);
                if (receivedObj && !secondaryMapPressObserved) {
                    secondaryMapPressObserved = true;
                    LogVerbose("input=map_press_forwarded");
                }
                return receivedObj;
            }
        }
        if (onThread && BringSecondaryWindowToFront()) return false;
        {
            const bool receivedObj = reinterpret_cast<bool (*)(void*, const void*)>(original)(argument, methodInfo);
            if (receivedObj && onThread && IsSecondaryWorldActive() && !hostMapPressObserved && call == SessionCall::MapPress) {
                hostMapPressObserved = true;
                LogVerbose("input=primary_map_press_received");
            }
            return receivedObj;
        }
    case SessionCall::MapRaycast:
        if (onThread) {
            int s = SessionFromMapService(mapApi.interaction, owner);
            if (!IsSecondarySession(s)) s = SessionFromMapService(mapApi.cells, owner);
            if (!IsSecondarySession(s)) s = SessionFromMapService(mapApi.iterCursor, owner);
            if (IsSecondarySession(s)) {
                void* camera = cameraDeSession(s);
                Vec3 position{};
                if (camera && SessionMapPosition(s, position)) {
                    return reinterpret_cast<std::uintptr_t (*)(void*, void*, const Vec3*, const void*)>(original)(
                        argument, camera, &position, methodInfo);
                }
                *static_cast<UnityMapRaycast*>(argument) = {};
                return reinterpret_cast<std::uintptr_t>(argument);
            }
        }
        return reinterpret_cast<std::uintptr_t (*)(void*, std::uintptr_t, void*, const void*)>(original)(
            argument, next, third, methodInfo);
    case SessionCall::MapRenderOwner:
        if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && owner
            && api.objectGetClass(owner) == mapApi.loading.clsPtr) {
            void* bus = nullptr;
            api.fieldGetValue(owner, mapApi.loading.busField, &bus);
            const int s = SessionFromVisualBus(bus);
            if (IsValidSession(s)) TrackMapRender(owner, s);
        }
        return reinterpret_cast<std::uintptr_t (*)(void*, std::uintptr_t, void*)>(original)(
            argument, next, third);
    case SessionCall::CreateMapRoot:
        reinterpret_cast<void (*)(void*, std::uintptr_t, const void*)>(original)(argument, next, methodInfo);
        if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && owner) {
            for (int s = 1; s < MAX_SESSIONS; ++s) {
                if (sessionRenders[s].mapOwner && owner == viewApi.target(sessionRenders[s].mapOwner)) {
                    AttachMapRoot(s, argument);
                    return 0;
                }
            }
            auto& rendererA = sessionRenders[0];
            if (rendererA.mapOwner && owner == viewApi.target(rendererA.mapOwner)
                && !IsSceneAvailable(rendererA.initialCameraScene)) {
                const auto scene = worldApi.objectScene(argument, nullptr);
                if (SessionFromScene(scene) == 0 && IsSceneAvailable(scene)) rendererA.scene = scene;
            }
        }
        return 0;
    default:
        return 0;
    }
}


void PrepareInteractionWithParent(void* stateMachine, const void* original, const void* methodInfo) {
    void* prevItem = parentDuringActivation;
    void* service = nullptr;
    if (stateMachine && viewInstancesApiReady) {
        std::memcpy(&service, static_cast<const char*>(stateMachine) + 0x10, sizeof(service));
    }
    const int s = OwningSecondarySession(service, mapApi.interaction.busField);
    auto* opt = SessionOptionsFor(s);
    parentDuringActivation = opt ? InterlockedCompareExchangePointer(&opt->viewsParent, nullptr, nullptr) : nullptr;
    __try {
        reinterpret_cast<void (*)(void*, const void*)>(original)(stateMachine, methodInfo);
    } __finally {
        parentDuringActivation = prevItem;
    }
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
