#include "map_state.h"
#include "deferred_cleanup.h"
#include "host/host_hooks.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "presentation/view_state.h"
#include "world_state.h"
#include <algorithm>
#include <cstdio>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

namespace {

// Reuse the staging allocation between sweeps. No retained handles between calls.
std::vector<DeferredAnimatedAsset> animationBatch;

// The cache drops its key even when the last release must wait for another
// view. Keep the release request actionable if weak handle creation fails.
void* KeepDeferredResource(void* resource) {
    if (void* handle = viewApi.keepWeak(resource, false)) return handle;
    return viewApi.keep(resource, false);
}

bool ReadMapIdFromUe(void* ue, std::int64_t& currMap, std::int64_t& displayedMap) {
    currMap = 0;
    displayedMap = 0;
    if (!ue || !mapApiReady) return false;
    void* tu = nullptr;
    void* tt = nullptr;
    api.fieldGetValue(ue, mapApi.ueRenderedTuField, &tu);
    api.fieldGetValue(ue, mapApi.ueRenderedTtField, &tt);
    if (tu) api.fieldGetValue(tu, mapApi.tuMapIdField, &currMap);
    if (tt) api.fieldGetValue(tt, mapApi.ttMapIdField, &displayedMap);
    return tu != nullptr || tt != nullptr;
}

bool ReadPreloadMapIdFromUe(void* ue, std::int64_t& mapPreload) {
    mapPreload = 0;
    if (!ue || !mapApiReady || !mapApi.tuStagingTtField) return false;
    void* tu = nullptr;
    api.fieldGetValue(ue, mapApi.ueRenderedTuField, &tu);
    if (!tu) return false;
    void* stagingTt = nullptr;
    api.fieldGetValue(tu, mapApi.tuStagingTtField, &stagingTt);
    if (!stagingTt) return false;
    api.fieldGetValue(stagingTt, mapApi.ttMapIdField, &mapPreload);
    return true;
}

void CollectSceneAnimatedAssets(UnityScene scene) {
    if (!IsSceneAvailable(scene)) return;
    void** rootsList = nullptr;
    std::uint32_t rootCount = 0;
    if (!ReadSceneRoots(scene, rootsList, rootCount)) return;
    for (std::uint32_t i = 0; i < rootCount; ++i) {
        void* rootNode = rootsList[i];
        if (!viewApi.isAlive(rootNode, nullptr)) continue;
        void* listPtr = worldApi.getRenderersInChildren(rootNode, mapApi.animator2DType, true, nullptr);
        if (!listPtr) continue;
        const auto animCount = worldApi.arrayLength(listPtr);
        auto* anims = reinterpret_cast<void**>(static_cast<char*>(listPtr) + worldApi.arrayHeaderBytes());
        for (std::uint32_t j = 0; j < animCount; ++j) {
            void* anim = anims[j];
            if (!viewApi.isAlive(anim, nullptr)) continue;
            void* def = nullptr;
            void* skin = nullptr;
            void* skinsList = nullptr;
            api.fieldGetValue(anim, mapApi.animDefinitionField, &def);
            api.fieldGetValue(anim, mapApi.animSkinField, &skin);
            api.fieldGetValue(anim, mapApi.animSkinsListField, &skinsList);
            if (def) liveAnimatedAssets.push_back(def);
            if (skin) liveAnimatedAssets.push_back(skin);
            if (skinsList) {
                int byteSize = 0;
                void* items = nullptr;
                api.fieldGetValue(skinsList, mapApi.skinsListSizeField, &byteSize);
                api.fieldGetValue(skinsList, mapApi.skinsListItemsField, &items);
                if (byteSize > 0 && items) {
                    const auto cap = worldApi.arrayLength(items);
                    const auto n = static_cast<std::uint32_t>(byteSize) <= cap ? static_cast<std::uint32_t>(byteSize) : cap;
                    auto* elems = reinterpret_cast<void**>(static_cast<char*>(items) + worldApi.arrayHeaderBytes());
                    for (std::uint32_t k = 0; k < n; ++k) {
                        if (elems[k]) liveAnimatedAssets.push_back(elems[k]);
                    }
                }
            }
        }
    }
}

void PrepareLiveAnimatedAssets() {
    if (!IsSecondaryWorldActive() || !mapApiReady || !worldApiReady || !mapApi.animator2DType) {
        liveAnimatedAssets.clear();
        animatedAssetsCacheFrame = -1;
        return;
    }
    // Definitions and skins share the same live Animator2D inventory for this frame.
    const int frameCount = worldApi.frameCount ? worldApi.frameCount() : -1;
    if (frameCount >= 0 && frameCount == animatedAssetsCacheFrame) return;
    liveAnimatedAssets.clear();
    for (int s = 0; s < MAX_SESSIONS; ++s) {
        if (s == 0 || worlds[s].created) {
            CollectSceneAnimatedAssets(sessionRenders[s].scene);
        }
    }
    std::sort(liveAnimatedAssets.begin(), liveAnimatedAssets.end());
    liveAnimatedAssets.erase(std::unique(liveAnimatedAssets.begin(), liveAnimatedAssets.end()),
                              liveAnimatedAssets.end());
    animatedAssetsCacheFrame = frameCount;
}

bool IsTextureUsedByUe(void* ue, void* texture) {
    if (!ue || !texture || !mapApiReady) return false;
    void* tt = nullptr;
    api.fieldGetValue(ue, mapApi.ueRenderedTtField, &tt);
    if (tt) {
        void* texList = nullptr;
        api.fieldGetValue(tt, mapApi.ttTexturesField, &texList);
        if (texList) {
            int byteSize = 0;
            void* items = nullptr;
            api.fieldGetValue(texList, mapApi.texListSizeField, &byteSize);
            api.fieldGetValue(texList, mapApi.texListItemsField, &items);
            if (byteSize > 0 && items) {
                const auto cap = worldApi.arrayLength(items);
                const auto n = static_cast<std::uint32_t>(byteSize) <= cap ? static_cast<std::uint32_t>(byteSize) : cap;
                auto* elems = reinterpret_cast<void**>(static_cast<char*>(items) + worldApi.arrayHeaderBytes());
                for (std::uint32_t i = 0; i < n; ++i) {
                    if (elems[i] == texture) return true;
                }
            }
        }
    }
    void* tu = nullptr;
    api.fieldGetValue(ue, mapApi.ueRenderedTuField, &tu);
    if (tu) {
        for (void* fieldPtr : mapApi.tuTextureFields) {
            void* tex = nullptr;
            api.fieldGetValue(tu, fieldPtr, &tex);
            if (tex == texture) return true;
        }
    }
    return false;
}

thread_local int assetCleanDepth = 0;
thread_local bool bypassUuMapGuard = false;

void CollectProtectedMaps(std::vector<std::int64_t>& out) {
    out.clear();
    out.reserve(MAX_SESSIONS * 2);
    for (int idx = 0; idx < MAX_SESSIONS; ++idx) {
        void* ue = sessionRenders[idx].mapOwner
            ? viewApi.target(sessionRenders[idx].mapOwner) : nullptr;
        std::int64_t cur = 0, prev = 0;
        if (!ReadMapIdFromUe(ue, cur, prev)) continue;
        if (cur != 0) out.push_back(cur);
        if (prev != 0) out.push_back(prev);
    }
}

// A nonzero staging mapId marks an unfinished load. Once ElementAtlas textures
// are built, the map no longer needs its raw d0 sprites.
void CollectProtectedPreloadMaps(std::vector<std::int64_t>& out, int excludedSession) {
    out.clear();
    if (!mapApiReady || !mapApi.tuStagingTtField) {
        CollectProtectedMaps(out);
        return;
    }
    out.reserve(MAX_SESSIONS);
    for (int idx = 0; idx < MAX_SESSIONS; ++idx) {
        if (idx == excludedSession) continue;
        void* ue = sessionRenders[idx].mapOwner
            ? viewApi.target(sessionRenders[idx].mapOwner) : nullptr;
        std::int64_t stagingMapId = 0;
        if (!ReadPreloadMapIdFromUe(ue, stagingMapId)) continue;
        if (stagingMapId != 0) out.push_back(stagingMapId);
    }
}

void DeferUuMap(int bundle, std::int64_t mapId, void* keyString) {
    const ULONGLONG nowTick = GetTickCount64();
    for (auto& e : deferredUuMaps) {
        if (e.bundle == bundle && e.mapId == mapId) {
            e.deferredSinceMs = nowTick;
            return;
        }
    }
    if (keyString) {
        if (void* h = viewApi.keep(keyString, false)) {
            deferredUuMaps.push_back({bundle, mapId, h, nowTick});
        }
    }
}

void PurgeDeferredUuMaps(const std::vector<std::int64_t>& protectedMaps,
                            const std::vector<std::int64_t>* protectedPreloadMaps = nullptr,
                            bool ignoreDelay = false) {
    static bool inProgressFlag = false;
    if (inProgressFlag || deferredUuMaps.empty() || !mapApiReady || !mapApi.uuReleaseMap) return;
    ScopedBoolFlag activeGuard(inProgressFlag);
    std::vector<std::int64_t> preloadLocal;
    const auto* preloadFilter = protectedPreloadMaps;
    const bool preloadFilterActive = mapApi.tuStagingTtField != nullptr;
    if (preloadFilterActive && !preloadFilter) {
        for (const auto& item : deferredUuMaps) {
            if (item.bundle == 0) {
                CollectProtectedPreloadMaps(preloadLocal, UNKNOWN_SESSION);
                preloadFilter = &preloadLocal;
                break;
            }
        }
    }
    const ULONGLONG nowTick = GetTickCount64();
    std::vector<DeferredUuMap> toRelease;
    CompactDeferred(deferredUuMaps, [&](const DeferredUuMap& item) {
        void* keyVal = item.keyHandle ? viewApi.target(item.keyHandle) : nullptr;
        if (!keyVal) {
            if (item.keyHandle) viewApi.release(item.keyHandle);
            return true;
        }
        const bool isPreloadD0 = (item.bundle == 0 && preloadFilterActive && preloadFilter != nullptr);
        const auto& listPtr = isPreloadD0 ? *preloadFilter : protectedMaps;
        const bool isProtected = std::find(listPtr.begin(), listPtr.end(), item.mapId) != listPtr.end();
        if (isProtected || (!isPreloadD0 && !ignoreDelay && nowTick - item.deferredSinceMs < 2000ULL)) return false;
        toRelease.push_back(item);
        return true;
    });
    TrimIdleQueue(deferredUuMaps);
    {
        ScopedBoolFlag bypassGuard(bypassUuMapGuard);
        for (const auto& e : toRelease) {
            if (void* keyVal = e.keyHandle ? viewApi.target(e.keyHandle) : nullptr) {
                mapApi.uuReleaseMap(e.bundle, keyVal, nullptr);
                ++totalDeferredUuReleased;
                if (e.bundle == 0) ++totalPreloadD0UuReleased;
            }
            if (e.keyHandle) viewApi.release(e.keyHandle);
        }
    }
    if (!toRelease.empty() && !deferredUuPurgeObserved) {
        deferredUuPurgeObserved = true;
        LogVerbose("world=deferred_map_purge_active");
    }
}

void PurgeDeferredMapTextures(const std::vector<std::int64_t>& protectedMaps) {
    static bool inProgressFlag = false;
    if (inProgressFlag || deferredMapTextures.empty() || !mapApiReady || !worldApiReady) return;
    ScopedBoolFlag activeGuard(inProgressFlag);
    std::vector<DeferredMapTexture> toDestroy;
    CompactDeferred(deferredMapTextures, [&](const DeferredMapTexture& item) {
        void* tex = item.handle ? viewApi.target(item.handle) : nullptr;
        if (!tex || !viewApi.isAlive(tex, nullptr)) {
            if (item.handle) viewApi.release(item.handle);
            return true;
        }
        bool isUsed = (item.mapId != 0
            && std::find(protectedMaps.begin(), protectedMaps.end(), item.mapId) != protectedMaps.end());
        if (!isUsed) {
            for (int i = 0; i < MAX_SESSIONS; ++i) {
                void* ue = sessionRenders[i].mapOwner
                    ? viewApi.target(sessionRenders[i].mapOwner) : nullptr;
                std::int64_t staging = 0;
                if ((item.mapId && ReadPreloadMapIdFromUe(ue, staging) && item.mapId == staging)
                    || IsTextureUsedByUe(ue, tex)) {
                    isUsed = true;
                    break;
                }
            }
        }
        if (!isUsed) toDestroy.push_back(item);
        return !isUsed;
    });
    TrimIdleQueue(deferredMapTextures);
    for (const auto& e : toDestroy) {
        void* tex = e.handle ? viewApi.target(e.handle) : nullptr;
        if (tex && viewApi.isAlive(tex, nullptr)) {
            reinterpret_cast<void (*)(void*, bool, const void*)>(e.original)(tex, e.allowAssets, e.methodInfo);
            ++totalDeferredTexReleased;
        }
        if (e.handle) viewApi.release(e.handle);
    }
    if (!toDestroy.empty() && !deferredTexPurgeObserved) {
        deferredTexPurgeObserved = true;
        LogVerbose("world=deferred_map_texture_purge_active");
    }
}

void PurgeDeferredAnimatedAssets(bool unbudgeted = false) {
    static bool inProgressFlag = false;
    if (inProgressFlag || deferredAnimatedAssets.empty()) return;
    ScopedBoolFlag activeGuard(inProgressFlag);
    const auto start = PerfClock();
    CompactDeferred(deferredAnimatedAssets, [](const DeferredAnimatedAsset& item) {
        void* ptr = item.handle ? viewApi.target(item.handle) : nullptr;
        if (!ptr || !viewApi.isAlive(ptr, nullptr)) {
            if (item.handle) viewApi.release(item.handle);
            return true;
        }
        if (std::binary_search(liveAnimatedAssets.begin(), liveAnimatedAssets.end(), ptr)) return false;
        animationBatch.push_back(item);
        return true;
    });
    if (animationBatch.empty()) {
        TrimIdleQueue(deferredAnimatedAssets);
    } else {
        static const std::uint64_t budgetTicks = []() -> std::uint64_t {
            LARGE_INTEGER freq{};
            if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0;
            return static_cast<std::uint64_t>(freq.QuadPart) * 3ULL / 1000ULL;
        }();
        void* ptr = nullptr;
        const auto releasedThisPass = DrainDeferred(animationBatch, deferredAnimatedAssets,
            [&ptr](const DeferredAnimatedAsset& e) {
                if (!ptr) ptr = viewApi.target(e.handle);
                if (!ptr || !viewApi.isAlive(ptr, nullptr)) return false;
                reinterpret_cast<void (*)(void*, const void*)>(e.original)(ptr, e.methodInfo);
                ++totalDeferredMhyReleased;
                return true;
            },
            [&ptr](const DeferredAnimatedAsset& e) {
                ptr = nullptr;
                viewApi.release(e.handle);
            },
            [=] { return !unbudgeted && budgetTicks && PerfClock() - start >= budgetTicks; });
        if (releasedThisPass > 0 && !deferredMhyPurgeObserved) {
            deferredMhyPurgeObserved = true;
            LogVerbose("world=deferred_anim_purge_active");
        }
    }
}

// Close, delayed unload and periodic sweeps can run with no deferred work.
// Avoid enumerating every scene and allocating map inventories in that case.
void PurgeDeferredAssetsNow() {
    if (!deferredAnimatedAssets.empty()) {
        animatedAssetsCacheFrame = -1;
        PrepareLiveAnimatedAssets();
        PurgeDeferredAnimatedAssets(true);
    } else if (!mhyReleaseGuardActive) {
        // A nested cleanup must preserve the enclosing eviction's live set.
        animatedAssetsCacheFrame = -1;
        liveAnimatedAssets.clear();
        TrimIdleQueue(liveAnimatedAssets);
    }
    if (deferredUuMaps.empty() && deferredMapTextures.empty()) return;
    std::vector<std::int64_t> protectedMaps;
    CollectProtectedMaps(protectedMaps);
    PurgeDeferredUuMaps(protectedMaps, nullptr, true);
    PurgeDeferredMapTextures(protectedMaps);
}

} // namespace


bool ParseIl2CppMapId(void* str, std::int64_t& outMapId) {
    if (!str || !worldApiReady || !il2cppStringChars) return false;
    const int len = worldApi.getStringLength(str);
    if (len <= 0 || len > 31) return false;
    const wchar_t* chars = il2cppStringChars(str);
    if (!chars) return false;
    wchar_t scratchBuf[32]{};
    std::wmemcpy(scratchBuf, chars, static_cast<size_t>(len));
    scratchBuf[len] = L'\0';
    wchar_t* endPos = nullptr;
    const long long fieldVal = std::wcstoll(scratchBuf, &endPos, 10);
    if (!endPos || endPos == scratchBuf || *endPos != L'\0') return false;
    outMapId = static_cast<std::int64_t>(fieldVal);
    return outMapId != 0;
}


void ReleaseDeferredAssetCaches(bool fullShutdown) {
    if (GetCurrentThreadId() != mainThread) return;
    if (fullShutdown) {
        if (mapApiReady && worldApiReady) {
            PurgeDeferredAssetsNow();
        }
        for (const auto& e : deferredAnimatedAssets) {
            if (e.handle) viewApi.release(e.handle);
        }
        // A closed engine may stay loaded. Return peak storage to the allocator.
        std::vector<DeferredAnimatedAsset>().swap(deferredAnimatedAssets);
        std::vector<DeferredAnimatedAsset>().swap(animationBatch);
        for (const auto& e : deferredUuMaps) {
            if (e.keyHandle) viewApi.release(e.keyHandle);
        }
        std::vector<DeferredUuMap>().swap(deferredUuMaps);
        for (const auto& e : deferredMapTextures) {
            if (e.handle) viewApi.release(e.handle);
        }
        std::vector<DeferredMapTexture>().swap(deferredMapTextures);
        std::vector<void*>().swap(liveAnimatedAssets);
        animatedAssetsCacheFrame = -1;
        animatedAssetsPurgeFrame = -1;
        nextCloseAssetCleanupMs = 0;
        nextPeriodicAssetCleanupMs = 0;
        nextCloseMemoryTrimMs = 0;
    }
}

void ScheduleCloseAssetCleanup(ULONGLONG delayMs) {
    if (GetCurrentThreadId() != mainThread) return;
    nextCloseAssetCleanupMs = GetTickCount64() + delayMs;
}

namespace {

constexpr ULONGLONG kPeriodicUnloadIntervalMs = 600'000ULL;
constexpr ULONGLONG kPeriodicUnloadDeferMs = 15'000ULL;

bool IsSessionBootstrappingOrPreloading() {
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        const auto stateObj = bootstraps[s].stateObj.load(std::memory_order_acquire);
        if (stateObj == BootstrapState::Linking || stateObj == BootstrapState::WaitingForUi
            || stateObj == BootstrapState::Composing) {
            return true;
        }
    }
    if (mapApiReady && mapApi.tuStagingTtField) {
        std::vector<std::int64_t> activePreloads;
        CollectProtectedPreloadMaps(activePreloads, UNKNOWN_SESSION);
        if (!activePreloads.empty()) return true;
    }
    return false;
}

} // namespace

bool PurgeUnusedAssetsIfDue(ULONGLONG nowMs) {
    if (nextCloseAssetCleanupMs == 0 || GetCurrentThreadId() != mainThread) return false;
    const ULONGLONG nowTick = nowMs ? nowMs : GetTickCount64();
    if (nowTick < nextCloseAssetCleanupMs) return false;
    nextCloseAssetCleanupMs = 0;
    if (mapApiReady && worldApiReady && IsSecondaryWorldActive()) {
        PurgeDeferredAssetsNow();
    }
    if (worldApiReady && worldApi.unloadUnusedAssets) {
        // Collect managed wrappers before Unity checks whether native textures and meshes are still in use.
        if (worldApi.gcCollect) {
            worldApi.gcCollect(0);
        }
        worldApi.unloadUnusedAssets(nullptr);
        nextPeriodicAssetCleanupMs = nowTick + kPeriodicUnloadIntervalMs;
        nextCloseMemoryTrimMs = nowTick + 2500ULL;
        LogVerbose("session=unload_unused_assets");
        return true;
    }
    return false;
}

bool TrimMemoryAfterCloseIfDue(ULONGLONG nowMs) {
    if (nextCloseMemoryTrimMs == 0 || GetCurrentThreadId() != mainThread) return false;
    const ULONGLONG nowTick = nowMs ? nowMs : GetTickCount64();
    if (nowTick < nextCloseMemoryTrimMs) return false;
    nextCloseMemoryTrimMs = 0;
    if (worldApiReady && worldApi.gcCollect) {
        worldApi.gcCollect(0);
    }
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    LogVerbose("session=memory_trimmed");
    return true;
}

bool PurgeUnusedAssetsPeriodicallyIfDue(ULONGLONG nowMs) {
    if (GetCurrentThreadId() != mainThread || !worldApiReady || !worldApi.unloadUnusedAssets) {
        return false;
    }
    const ULONGLONG nowTick = nowMs ? nowMs : GetTickCount64();
    if (nextPeriodicAssetCleanupMs == 0) {
        nextPeriodicAssetCleanupMs = nowTick + kPeriodicUnloadIntervalMs;
        return false;
    }
    if (nowTick < nextPeriodicAssetCleanupMs) return false;
    if (nextCloseAssetCleanupMs != 0) return false;
    if (IsSessionBootstrappingOrPreloading()) {
        nextPeriodicAssetCleanupMs = nowTick + kPeriodicUnloadDeferMs;
        return false;
    }
    nextPeriodicAssetCleanupMs = nowTick + kPeriodicUnloadIntervalMs;
    if (mapApiReady && IsSecondaryWorldActive()) {
        PurgeDeferredAssetsNow();
    }
    worldApi.unloadUnusedAssets(nullptr);
    LogVerbose("world=periodic_unload_unused_assets");
    return true;
}

void PurgeAssetsAfterSessionClose() {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive()
        || !mapApiReady || !worldApiReady) {
        return;
    }
    // Release orphaned map entries now. Batch native asset cleanup until scene unloading completes.
    HandleUuReleaseBundle(1, nullptr, nullptr);
    HandleUuReleaseBundle(0, nullptr, nullptr);
    PurgeDeferredAssetsNow();
    ScheduleCloseAssetCleanup();
}


void PurgePendingDeferredUuMaps() {
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive()
        || !mapApiReady || !worldApiReady || (deferredUuMaps.empty() && deferredMapTextures.empty())) {
        return;
    }
    const bool cleanCount = assetCleanDepth == 0;
    const std::uint64_t tClean = cleanCount ? PerfClock() : 0;
    {
        ScopedCounter cleanGuard(assetCleanDepth);
        std::vector<std::int64_t> protectedMaps;
        CollectProtectedMaps(protectedMaps);
        PurgeDeferredUuMaps(protectedMaps);
        PurgeDeferredMapTextures(protectedMaps);
    }
    if (tClean) AddPerfSection(PerfSection::AssetCleanup, tClean);
}


void HandleUuReleaseBundle(int bundle, const void* original, const void* methodInfo) {
    // Protect d0 during preload, d1 while a map is displayed and d2 across all sessions.
    // An active map can release d0 once its atlas is complete.
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread) {
        if (mapApiReady && worldApiReady && mapApi.uuDglbField && mapApi.uuReleaseMap
            && mapApi.dglbEntriesField && mapApi.dglbCountField
            && mapApi.uuMapEntriesField && mapApi.uuMapCountField
            && mapApi.dglbEntryStride > 0 && mapApi.uuMapEntryStride > 0) {
            void* dglb = nullptr;
            pointerApi.readStatic(mapApi.uuDglbField, &dglb);
            void* bundleDict = nullptr;
            if (dglb) {
                void* entries = nullptr;
                int count = 0;
                api.fieldGetValue(dglb, mapApi.dglbEntriesField, &entries);
                api.fieldGetValue(dglb, mapApi.dglbCountField, &count);
                if (entries && count > 0) {
                    const auto cap = worldApi.arrayLength(entries);
                    const auto n = static_cast<std::uint32_t>(count) <= cap ? static_cast<std::uint32_t>(count) : cap;
                    const char* base = static_cast<const char*>(entries) + worldApi.arrayHeaderBytes();
                    const auto stride = static_cast<std::size_t>(mapApi.dglbEntryStride);
                    for (std::uint32_t i = 0; i < n; ++i) {
                        const char* elem = base + i * stride;
                        std::int32_t hashCode = -1;
                        std::int32_t key = -1;
                        std::memcpy(&hashCode, elem + mapApi.dglbHashOffset, sizeof(hashCode));
                        if (hashCode < 0) continue;
                        std::memcpy(&key, elem + mapApi.dglbKeyOffset, sizeof(key));
                        if (key == bundle) {
                            std::memcpy(&bundleDict, elem + mapApi.dglbValueOffset, sizeof(bundleDict));
                            break;
                        }
                    }
                }
            }
            if (bundleDict) {
                const bool isPreloadBundle = (bundle == 0 && mapApi.tuStagingTtField != nullptr);
                std::vector<std::int64_t> protectedMaps;
                CollectProtectedMaps(protectedMaps);
                std::vector<std::int64_t> protectedPreloadMaps;
                if (isPreloadBundle) {
                    CollectProtectedPreloadMaps(protectedPreloadMaps, uePreloadingSession);
                }
                const auto& guardFilter = isPreloadBundle ? protectedPreloadMaps : protectedMaps;
                void* mapEntries = nullptr;
                int mapCount = 0;
                api.fieldGetValue(bundleDict, mapApi.uuMapEntriesField, &mapEntries);
                api.fieldGetValue(bundleDict, mapApi.uuMapCountField, &mapCount);
                std::vector<std::pair<std::int64_t, void*>> keysToRelease;
                if (mapEntries && mapCount > 0) {
                    const auto cap = worldApi.arrayLength(mapEntries);
                    const auto n = static_cast<std::uint32_t>(mapCount) <= cap ? static_cast<std::uint32_t>(mapCount) : cap;
                    const char* base = static_cast<const char*>(mapEntries) + worldApi.arrayHeaderBytes();
                    const auto stride = static_cast<std::size_t>(mapApi.uuMapEntryStride);
                    for (std::uint32_t i = 0; i < n; ++i) {
                        const char* elem = base + i * stride;
                        std::int32_t hashCode = -1;
                        std::memcpy(&hashCode, elem + mapApi.uuMapHashOffset, sizeof(hashCode));
                        if (hashCode < 0) continue;
                        void* keyString = nullptr;
                        std::memcpy(&keyString, elem + mapApi.uuMapKeyOffset, sizeof(keyString));
                        std::int64_t mapId = 0;
                        if (!ParseIl2CppMapId(keyString, mapId)) continue;
                        if (std::find(guardFilter.begin(), guardFilter.end(), mapId) != guardFilter.end()) {
                            if (isPreloadBundle) {
                                DeferUuMap(bundle, mapId, keyString);
                            }
                            continue;
                        }
                        keysToRelease.emplace_back(mapId, keyString);
                    }
                }
                if (!keysToRelease.empty() && !deferredUuMaps.empty()) {
                    CompactDeferred(deferredUuMaps, [&](const DeferredUuMap& item) {
                        if (item.bundle != bundle) return false;
                        const bool releasedNow = std::any_of(keysToRelease.begin(), keysToRelease.end(),
                            [&](const auto& pair) { return pair.first == item.mapId; });
                        if (releasedNow && item.keyHandle) viewApi.release(item.keyHandle);
                        return releasedNow;
                    });
                    TrimIdleQueue(deferredUuMaps);
                }
                const bool cleanCount = assetCleanDepth == 0;
                const std::uint64_t tClean = cleanCount ? PerfClock() : 0;
                {
                    ScopedCounter cleanGuard(assetCleanDepth);
                    {
                        ScopedBoolFlag bypassGuard(bypassUuMapGuard);
                        for (const auto& [mapId, keyVal] : keysToRelease) {
                            (void)mapId;
                            mapApi.uuReleaseMap(bundle, keyVal, nullptr);
                            if (isPreloadBundle) ++totalPreloadD0UuReleased;
                        }
                    }
                    PurgeDeferredUuMaps(protectedMaps, isPreloadBundle ? &protectedPreloadMaps : nullptr);
                    PurgeDeferredMapTextures(protectedMaps);
                }
                if (tClean) AddPerfSection(PerfSection::AssetCleanup, tClean);
                if (!keysToRelease.empty()) {
                    if (isPreloadBundle && !preloadUuPurgeObserved) {
                        preloadUuPurgeObserved = true;
                        LogVerbose("world=preload_map_purge_active");
                    } else if (!isPreloadBundle && !selectiveUuPurgeObserved) {
                        selectiveUuPurgeObserved = true;
                        LogVerbose("world=selective_map_purge_active");
                    }
                }
            }
            return;
        }
        if (!deferredUuBundlePurgeObserved) {
            deferredUuBundlePurgeObserved = true;
            LogVerbose("world=map_set_purge_deferred");
        }
        return;
    }
    reinterpret_cast<void (*)(int, const void*)>(original)(bundle, methodInfo);
}


void HandleUuReleaseMap(int bundle, void* mapIdString, const void* original, const void* methodInfo) {
    // Releasing a shared map destroys textures still visible in other windows.
    // Internal cleanup re-enters this callback after checking ownership, so it must
    // reach the original release without deferring the same map again.
    if (bypassUuMapGuard) {
        reinterpret_cast<void (*)(int, void*, const void*)>(original)(bundle, mapIdString, methodInfo);
        return;
    }
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && mapApiReady) {
        std::int64_t targetMap = 0;
        if (ParseIl2CppMapId(mapIdString, targetMap)) {
            bool isProtected = false;
            if (bundle == 0 && mapApi.tuStagingTtField != nullptr) {
                std::vector<std::int64_t> protectedPreloads;
                CollectProtectedPreloadMaps(protectedPreloads, uePreloadingSession);
                isProtected = std::find(protectedPreloads.begin(), protectedPreloads.end(), targetMap) != protectedPreloads.end();
            } else {
                for (int idx = 0; idx < MAX_SESSIONS; ++idx) {
                    void* ue = sessionRenders[idx].mapOwner
                        ? viewApi.target(sessionRenders[idx].mapOwner) : nullptr;
                    std::int64_t cur = 0, prev = 0;
                    if (!ReadMapIdFromUe(ue, cur, prev)) continue;
                    const bool isCurrentSession = idx == visualSession;
                    if (targetMap == cur || (!isCurrentSession && targetMap == prev)) {
                        isProtected = true;
                        break;
                    }
                }
            }
            if (isProtected) {
                // The loader will not retry when the last window leaves this map.
                DeferUuMap(bundle, targetMap, mapIdString);
                if (!protectedUuMapPurgeObserved) {
                    protectedUuMapPurgeObserved = true;
                    LogVerbose("world=shared_map_protected");
                }
                return;
            }
        }
    }
    const bool onMain = GetCurrentThreadId() == mainThread;
    const bool cleanCount = onMain && (assetCleanDepth == 0);
    const std::uint64_t tClean = cleanCount ? PerfClock() : 0;
    if (onMain) {
        ScopedCounter cleanGuard(assetCleanDepth);
        reinterpret_cast<void (*)(int, void*, const void*)>(original)(bundle, mapIdString, methodInfo);
        if (IsSecondaryWorldActive() && (!deferredUuMaps.empty() || !deferredMapTextures.empty())) {
            std::vector<std::int64_t> protectedMaps;
            CollectProtectedMaps(protectedMaps);
            PurgeDeferredUuMaps(protectedMaps);
            PurgeDeferredMapTextures(protectedMaps);
        }
    } else {
        reinterpret_cast<void (*)(int, void*, const void*)>(original)(bundle, mapIdString, methodInfo);
    }
    if (tClean) AddPerfSection(PerfSection::AssetCleanup, tClean);
}


std::uintptr_t HandleMhyCleanup(bool definitions, const void* original, const void* methodInfo) {
    // The animation cache ages globally on each map change. One window can expire
    // an animation still displayed in another.
    const bool onUnityThread = IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && mapApiReady && worldApiReady;
    const bool prevGuard = mhyReleaseGuardActive;
    const bool cleanCount = onUnityThread && !prevGuard && assetCleanDepth == 0;
    const std::uint64_t tClean = cleanCount ? PerfClock() : 0;
    if (onUnityThread && !prevGuard) {
        ++assetCleanDepth;
        PrepareLiveAnimatedAssets();
        mhyReleaseGuardActive = true;
    }
    std::uintptr_t result = 0;
    __try {
        if (definitions) {
            result = reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
        } else {
            reinterpret_cast<void (*)(const void*)>(original)(methodInfo);
        }
    } __finally {
        mhyReleaseGuardActive = prevGuard;
    }
    if (onUnityThread && !prevGuard) {
        // Eviction removes the key even when release is deferred. Retry once no Animator2D uses the asset.
        const int frameCount = worldApi.frameCount ? worldApi.frameCount() : -1;
        if (!deferredAnimatedAssets.empty() && (frameCount < 0 || frameCount != animatedAssetsPurgeFrame)) {
            animatedAssetsPurgeFrame = frameCount;
            PurgeDeferredAnimatedAssets();
        }
        if (assetCleanDepth > 0) --assetCleanDepth;
        if (tClean) AddPerfSection(PerfSection::AssetCleanup, tClean);
    }
    return result;
}


void HandleMhyReleaseLiveAsset(void* asset, const void* original, const void* methodInfo) {
    if (mhyReleaseGuardActive && asset && !liveAnimatedAssets.empty()
        && std::binary_search(liveAnimatedAssets.begin(), liveAnimatedAssets.end(), asset)) {
        // Each cache insertion acquires one Addressables reference. Defer one release
        // per live asset and release subsequent references immediately to keep repeated
        // evictions from accumulating ownership.
        const bool alreadyProtected = HasDeferredGuard(deferredAnimatedAssets, [&](const DeferredAnimatedAsset& e) {
            return e.methodInfo == methodInfo && e.handle && viewApi.target(e.handle) == asset;
        });
        if (alreadyProtected) {
            reinterpret_cast<void (*)(void*, const void*)>(original)(asset, methodInfo);
            ++totalExcessMhyReleased;
            return;
        }
        if (void* h = KeepDeferredResource(asset)) {
            deferredAnimatedAssets.push_back({h, original, methodInfo, 1});
        }
        if (!protectedAnimatedAssetObserved) {
            protectedAnimatedAssetObserved = true;
            LogVerbose("world=live_anim_asset_protected");
        }
        return;
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(asset, methodInfo);
}


void HandleRefreshUiSlot(void* slot, const void* original, const void* methodInfo) {
    // ApplyRefresh resumes on the next frame outside the view context. Restore it
    // before checking spell availability against the session's casting service.
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !uiApiReady || !slot) {
        reinterpret_cast<void (*)(void*, const void*)>(original)(slot, methodInfo);
        return;
    }
    void* panelObj = uiApi.visualElementPanel ? uiApi.visualElementPanel(slot, nullptr) : nullptr;
    const int session = panelObj ? SessionFromPanel(panelObj) : UNKNOWN_SESSION;
    const auto prevVal = EnterVisualContext(session, SwitchOrigin::Other);
    __try {
        if (IsSecondarySession(session) && !secondarySlotRefreshObserved) {
            secondarySlotRefreshObserved = true;
            LogVerbose("ui=slot_refresh_isolated");
        }
        reinterpret_cast<void (*)(void*, const void*)>(original)(slot, methodInfo);
    } __finally {
        LeaveVisualContext(prevVal);
    }
}


void HandleStartEntityIcons(void* service, const void* original, const void* methodInfo) {
    // The icon root and initial pool start in the host scene. The secondary camera
    // can see them only after the scene and layer match its session.
    reinterpret_cast<void (*)(void*, const void*)>(original)(service, methodInfo);
    if (GetCurrentThreadId() != mainThread || !IsSecondaryWorldActive() || !mapApiReady || !worldApiReady || !service
        || api.objectGetClass(service) != mapApi.ewmEntityIconsClass) {
        return;
    }
    void* bus = nullptr;
    api.fieldGetValue(service, mapApi.ewmIconsBusField, &bus);
    const int s = SessionFromVisualBus(bus);
    if (!IsSecondarySession(s)) return;

    void* rootNode = nullptr;
    api.fieldGetValue(service, mapApi.ewmIconsObjectField, &rootNode);
    if (viewApi.isAlive(rootNode, nullptr)) {
        AttachMapRoot(s, rootNode);
    }
    void* pool = nullptr;
    api.fieldGetValue(service, mapApi.ewmIconsPoolField, &pool);
    if (pool) {
        void* objPool = nullptr;
        api.fieldGetValue(pool, mapApi.ewkPoolObjectField, &objPool);
        if (viewApi.isAlive(objPool, nullptr)) {
            AttachMapRoot(s, objPool);
        }
    }
    if (!secondaryEntityIconsObserved) {
        secondaryEntityIconsObserved = true;
        LogVerbose("world=entity_icons_isolated");
    }
}


std::uintptr_t HandleCreateEntityIcon(void* parent, void* fsm, void* fnx,
                                    const void* original, const void* methodInfo) {
    // Icons created after pool exhaustion also need their parent's session layer.
    void* iconObj = reinterpret_cast<void* (*)(void*, void*, void*, const void*)>(original)(parent, fsm, fnx, methodInfo);
    if (iconObj && parent && GetCurrentThreadId() == mainThread && IsSecondaryWorldActive() && worldApiReady) {
        void* objParent = worldApi.componentGameObject(parent, nullptr);
        if (viewApi.isAlive(objParent, nullptr)) {
            const int s = SessionFromScene(worldApi.objectScene(objParent, nullptr));
            if (IsSecondarySession(s)) {
                void* iconGameObj = worldApi.componentGameObject(iconObj, nullptr);
                if (viewApi.isAlive(iconGameObj, nullptr)) {
                    ApplyLayerToHierarchy(iconGameObj, SessionLayer(s));
                }
            }
        }
    }
    return reinterpret_cast<std::uintptr_t>(iconObj);
}


void HandleDestroyUeMapTexture(void* objPtr, bool allowAssets,
                                const void* original, const void* methodInfo) {
    // Map unloading calls DestroyImmediate with allowDestroyingAssets enabled.
    // A shared texture must survive until the last view releases it.
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && objPtr && mapApiReady && worldApiReady) {
        const int currentIdx = IsValidSession(visualSession) ? visualSession : -1;
        bool isProtected = false;
        std::int64_t deferredMap = 0;
        if (currentIdx >= 0) {
            void* currentUe = sessionRenders[currentIdx].mapOwner
                ? viewApi.target(sessionRenders[currentIdx].mapOwner) : nullptr;
            std::int64_t curC = 0, prevC = 0;
            ReadMapIdFromUe(currentUe, curC, prevC);
            deferredMap = prevC;
            for (int j = 0; j < MAX_SESSIONS; ++j) {
                if (j == currentIdx) continue;
                void* otherUe = sessionRenders[j].mapOwner
                    ? viewApi.target(sessionRenders[j].mapOwner) : nullptr;
                if (!otherUe) continue;
                std::int64_t curA = 0, prevA = 0;
                ReadMapIdFromUe(otherUe, curA, prevA);
                if ((prevC != 0 && (prevC == curA || prevC == prevA))
                    || IsTextureUsedByUe(otherUe, objPtr)) {
                    isProtected = true;
                    break;
                }
            }
        } else {
            for (int i = 0; i < MAX_SESSIONS; ++i) {
                void* ue = sessionRenders[i].mapOwner
                    ? viewApi.target(sessionRenders[i].mapOwner) : nullptr;
                if (IsTextureUsedByUe(ue, objPtr)) {
                    isProtected = true;
                    break;
                }
            }
        }
        if (isProtected) {
            bool alreadyPresent = false;
            for (const auto& e : deferredMapTextures) {
                if (e.handle && viewApi.target(e.handle) == objPtr) {
                    alreadyPresent = true;
                    break;
                }
            }
            if (!alreadyPresent) {
                if (void* h = KeepDeferredResource(objPtr)) {
                    deferredMapTextures.push_back({h, original, methodInfo, allowAssets, deferredMap});
                }
            }
            if (!protectedMapTexObserved) {
                protectedMapTexObserved = true;
                LogVerbose("world=shared_map_texture_protected");
            }
            return;
        }
    }
    reinterpret_cast<void (*)(void*, bool, const void*)>(original)(objPtr, allowAssets, methodInfo);
    if (IsSecondaryWorldActive() && GetCurrentThreadId() == mainThread && !deferredMapTextures.empty()) {
        std::vector<std::int64_t> protectedMaps;
        CollectProtectedMaps(protectedMaps);
        PurgeDeferredMapTextures(protectedMaps);
    }
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
