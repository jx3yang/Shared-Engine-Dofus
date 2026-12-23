#include "world/skin_deferral.h"
#include "presentation/view_api.h"
#include "presentation/view_state.h"
#include "presentation/window_visibility.h"
#include "runtime/runtime_state.h"
#include "sessions/layer_state.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "world/world_state.h"
#include <array>
#include <cstring>
#include <deque>
#include <unordered_map>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

namespace {

constexpr int IL2CPP_FIELD_ATTR_STATIC = 0x10;
constexpr int IL2CPP_FIELD_ATTR_LITERAL = 0x40;
constexpr std::int32_t RENDERING_METHOD_CUSTOMISABLE = 1;
constexpr std::size_t MAX_PENDING_SKINS_PER_SESSION = 2048;

using FnAnimatedBipz = void (*)(void*, const void*);
using FnApplySkinListMoveNext = void (*)(void*, const void*);
using FnAnimator2DAddSkin = void (*)(void*, void*, const void*);
using FnSetCustomisation = void (*)(void*, void*, void*, void*, void*, const void*);

struct SkinDeferralApi {
    void* (*classGetFields)(void*, void**);
    int (*fieldGetFlags)(void*);
    const void* (*fieldGetType)(void*);
    size_t (*fieldGetOffset)(void*);
    const char* (*fieldGetName)(void*);
    void* (*classFromType)(const void*);

    void* animator2DClass;
    void* iAnimator2DRendererClass;
    void* customisableRendererClass;
    const void* methodSetCustomisation;
    FnSetCustomisation fnSetCustomisation;

    size_t offCustomisationSlots;
    size_t offRenderingMethod;
    size_t offRenderer;
    size_t offIntendedEmpty;
    size_t offRuleEmpty;
    size_t offHasModifiedSkinIds;
    size_t offModifiedSkinIds;

    size_t offAnimatedAnimator;
    size_t offAnimatedLook;
    bool animatedResolved;
    bool coalesceReady;
    bool deferralReady;
};

SkinDeferralApi apiSkins{};
FnAnimatedBipz fnAnimatedBipz = nullptr;
const void* animatedBipzMethod = nullptr;

struct PendingSkin {
    void* handle;
    void* keyVal;
};

// Start with all sessions treated as visible until PrepareViewFrame publishes
// the real visibility mask, so startup frames never defer skins.
std::uint32_t currentVisibleMask = ~0u;
int currentForegroundSession = UNKNOWN_SESSION;
std::array<std::deque<PendingSkin>, MAX_SESSIONS> pendingSkins{};
std::array<std::unordered_map<void*, void*>, MAX_SESSIONS> pendingSkinIndex{};
std::array<std::uint32_t, MAX_SESSIONS> skinGenerations{};
std::array<unsigned, MAX_SESSIONS> bgWaitFrames{};
int skinRotationCursor = FIRST_SECONDARY_SESSION;
SkinCoalesceState coalesceState{};
bool skinAddInProgress = false;
bool loggedDeferral = false;
bool loggedCoalescing = false;
std::uint64_t clockFrequency = 0;

template <typename T>
T ReadFieldRaw(const void* objPtr, size_t offset) {
    T fieldVal{};
    std::memcpy(&fieldVal, static_cast<const std::uint8_t*>(objPtr) + offset, sizeof(T));
    return fieldVal;
}

template <typename T>
void WriteFieldRaw(void* objPtr, size_t offset, T fieldVal) {
    std::memcpy(static_cast<std::uint8_t*>(objPtr) + offset, &fieldVal, sizeof(T));
}

std::uint64_t ClockTicks() noexcept {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart);
}

std::uint64_t ElapsedUs(std::uint64_t frameStartTicks) noexcept {
    if (clockFrequency == 0) {
        LARGE_INTEGER f{};
        if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
            clockFrequency = static_cast<std::uint64_t>(f.QuadPart);
        } else {
            return 0;
        }
    }
    const std::uint64_t delta = ClockTicks() - frameStartTicks;
    return (delta * 1000000ULL) / clockFrequency;
}

bool IsTypeName(void* klass, const char* expectedVal) {
    if (!klass || !api.classGetName) return false;
    const char* nameStr = api.classGetName(klass);
    return nameStr && std::strcmp(nameStr, expectedVal) == 0;
}

bool IsTypeNamePrefix(void* klass, const char* prefixStr) {
    if (!klass || !api.classGetName) return false;
    const char* nameStr = api.classGetName(klass);
    return nameStr && std::strncmp(nameStr, prefixStr, std::strlen(prefixStr)) == 0;
}

void ResolveAnimatedFields(void* animated) {
    if (apiSkins.animatedResolved || !animated || !apiSkins.classGetFields
        || !apiSkins.fieldGetType || !apiSkins.classFromType) {
        return;
    }
    apiSkins.animatedResolved = true;
    void* klass = api.objectGetClass(animated);
    size_t offAnim = 0;
    size_t offLook = 0;
    while (klass && (!offAnim || !offLook)) {
        void* iter = nullptr;
        while (void* field = apiSkins.classGetFields(klass, &iter)) {
            const int flags = apiSkins.fieldGetFlags(field);
            if ((flags & (IL2CPP_FIELD_ATTR_STATIC | IL2CPP_FIELD_ATTR_LITERAL)) != 0) continue;
            const void* type = apiSkins.fieldGetType(field);
            void* fieldClass = type ? apiSkins.classFromType(type) : nullptr;
            if (!fieldClass) continue;
            if (!offAnim && fieldClass == apiSkins.animator2DClass) {
                offAnim = apiSkins.fieldGetOffset(field);
            } else if (!offLook && IsTypeName(fieldClass, "EntityLook")) {
                offLook = apiSkins.fieldGetOffset(field);
            }
        }
        klass = api.classGetParent ? api.classGetParent(klass) : nullptr;
    }
    if (offAnim && offLook) {
        apiSkins.offAnimatedAnimator = offAnim;
        apiSkins.offAnimatedLook = offLook;
        apiSkins.deferralReady = true;
    }
}

void CountSkinActivity(unsigned& count) noexcept {
    if (skinActivityEnabled) ++count;
}

bool TrySetCustomisation(void* animator) noexcept {
    if (!animator || !apiSkins.coalesceReady || !UnityNativePointer(animator)) return false;
    __try {
        void* renderer = ReadFieldRaw<void*>(animator, apiSkins.offRenderer);
        if (!renderer || api.objectGetClass(renderer) != apiSkins.customisableRendererClass) return false;
        void* slots = ReadFieldRaw<void*>(animator, apiSkins.offCustomisationSlots);
        void* intendedEmpty = ReadFieldRaw<void*>(animator, apiSkins.offIntendedEmpty);
        void* ruleEmpty = ReadFieldRaw<void*>(animator, apiSkins.offRuleEmpty);
        const bool hasModified = ReadFieldRaw<std::uint8_t>(animator, apiSkins.offHasModifiedSkinIds) != 0;
        void* modifiedIds = hasModified ? ReadFieldRaw<void*>(animator, apiSkins.offModifiedSkinIds) : nullptr;
        apiSkins.fnSetCustomisation(renderer, slots, intendedEmpty, ruleEmpty, modifiedIds,
                                    apiSkins.methodSetCustomisation);
        if (!loggedCoalescing) {
            loggedCoalescing = true;
            Log("skin_coalesce=active");
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void FlushCoalescedSetCustomisation(void* animator) noexcept {
    if (TrySetCustomisation(animator)) CountSkinActivity(skinActivity.rebuilt);
    else CountSkinActivity(skinActivity.failed);
}

int SessionFromAnimated(void* animated) noexcept {
    if (!animated || !apiSkins.deferralReady || !worldApiReady || !worldApi.componentGameObject || !worldApi.getObjectLayer) {
        return UNKNOWN_SESSION;
    }
    __try {
        void* anim = ReadFieldRaw<void*>(animated, apiSkins.offAnimatedAnimator);
        if (!anim || !UnityNativePointer(anim)) return UNKNOWN_SESSION;
        void* go = worldApi.componentGameObject(anim, nullptr);
        if (!go || !UnityNativePointer(go)) return UNKNOWN_SESSION;
        const int byLayer = SessionFromLayer(worldApi.getObjectLayer(go, nullptr));
        if (IsSecondarySession(byLayer)) return byLayer;
        if (worldApi.objectScene) {
            const int byScene = SessionFromScene(worldApi.objectScene(go, nullptr));
            if (IsSecondarySession(byScene)) return byScene;
        }
        return byLayer;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return UNKNOWN_SESSION;
    }
}

void CompactDeadSkins(int slot) {
    auto& file = pendingSkins[slot];
    auto& index = pendingSkinIndex[slot];
    std::deque<PendingSkin> liveCount;
    for (const PendingSkin& entryItem : file) {
        auto it = index.find(entryItem.keyVal);
        const bool current = it != index.end() && it->second == entryItem.handle;
        if (!current || !viewApi.target(entryItem.handle)) {
            if (current) index.erase(it);
            viewApi.release(entryItem.handle);
            continue;
        }
        liveCount.push_back(entryItem);
    }
    file.swap(liveCount);
}

bool EnqueueDeferredSkin(int slot, void* animated) {
    if (!IsSecondarySession(slot) || !animated || !viewApiReady || !viewApi.keepWeak || !viewApi.target || !viewApi.release) {
        return false;
    }
    auto& file = pendingSkins[slot];
    auto& index = pendingSkinIndex[slot];
    if (auto it = index.find(animated); it != index.end()) {
        void* destTarget = it->second ? viewApi.target(it->second) : nullptr;
        if (destTarget == animated) {
            CountSkinActivity(skinActivity.deduplicated);
            return true;
        }
        // Previous object at this address was collected; drop stale index entry.
        // Its handle stays owned by the deque until compacted or popped.
        index.erase(it);
    }
    if (file.size() >= MAX_PENDING_SKINS_PER_SESSION) {
        CompactDeadSkins(slot);
        if (file.size() >= MAX_PENDING_SKINS_PER_SESSION) return false;
    }
    void* handle = viewApi.keepWeak(animated, false);
    if (!handle) return false;
    index[animated] = handle;
    file.push_back({handle, animated});
    CountSkinActivity(skinActivity.queued);
    if (!loggedDeferral) {
        loggedDeferral = true;
        Log("skin_deferral=active");
    }
    return true;
}

bool ExecuteDeferredSkin(int slot, void* animated) noexcept {
    if (!animated || !fnAnimatedBipz || !apiSkins.deferralReady || !viewApiReady || !viewApi.isAlive) return false;
    __try {
        void* anim = ReadFieldRaw<void*>(animated, apiSkins.offAnimatedAnimator);
        void* look = ReadFieldRaw<void*>(animated, apiSkins.offAnimatedLook);
        if (!anim || !look || !UnityNativePointer(anim) || !viewApi.isAlive(anim, nullptr)) return false;
        if (!worldApiReady || !worldApi.componentGameObject || !worldApi.getObjectLayer) return false;
        void* go = worldApi.componentGameObject(anim, nullptr);
        if (!go || !UnityNativePointer(go)) return false;
        const int byLayer = SessionFromLayer(worldApi.getObjectLayer(go, nullptr));
        const bool sameSession = (byLayer == slot)
            || (!IsSecondarySession(byLayer) && worldApi.objectScene
                && SessionFromScene(worldApi.objectScene(go, nullptr)) == slot);
        if (!sameSession) return false;
        const auto context = EnterVisualContext(slot);
        __try {
            fnAnimatedBipz(animated, animatedBipzMethod);
        } __finally {
            LeaveVisualContext(context);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::size_t DrainSessionSkins(int slot, std::uint64_t frameStart, std::uint64_t frameBudgetUs,
                               std::uint64_t budgetSessionUs, std::size_t& frameProcessed) {
    if (!IsSecondarySession(slot) || !fnAnimatedBipz || !viewApiReady) return 0;
    if (pendingSkins[slot].empty()) return 0;

    const std::uint32_t generation = skinGenerations[slot];
    const std::uint64_t sessionStart = ClockTicks();
    std::size_t sessionProcessed = 0;
    while (!pendingSkins[slot].empty()
           && CanContinueSkinFlush(frameProcessed, ElapsedUs(frameStart), frameBudgetUs)
           && CanContinueSkinFlush(sessionProcessed, ElapsedUs(sessionStart), budgetSessionUs)) {
        // Pop and take sole ownership of the GCHandle before releasing or invoking managed code,
        // so a reentrant LibereSkinsDifferes(slot) or EnfileSkinDiffere(slot) cannot double-free
        // or invalidate the iteration state.
        const PendingSkin entryItem = pendingSkins[slot].front();
        pendingSkins[slot].pop_front();
        auto& index = pendingSkinIndex[slot];
        auto it = index.find(entryItem.keyVal);
        const bool current = it != index.end() && it->second == entryItem.handle;
        if (current) index.erase(it);
        void* animated = current ? viewApi.target(entryItem.handle) : nullptr;
        if (entryItem.handle) viewApi.release(entryItem.handle);
        // Account for every popped entry (including expired weak handles) so budget checks stay bounded.
        ++sessionProcessed;
        ++frameProcessed;
        if (!animated) {
            if (current) CountSkinActivity(skinActivity.skipped);
            continue;
        }
        if (ExecuteDeferredSkin(slot, animated)) CountSkinActivity(skinActivity.applied);
        else CountSkinActivity(skinActivity.skipped);
        if (skinGenerations[slot] != generation) {
            return sessionProcessed;
        }
    }
    return sessionProcessed;
}

void CallBhyvWithoutCivi(void* animator, void* skinAsset, FnAnimator2DAddSkin fn, const void* methodInfo,
                       void* savedRenderer) noexcept {
    WriteFieldRaw<void*>(animator, apiSkins.offRenderer, nullptr);
    __try {
        fn(animator, skinAsset, methodInfo);
    } __finally {
        // A callback may have installed a replacement renderer.
        if (!ReadFieldRaw<void*>(animator, apiSkins.offRenderer)) {
            WriteFieldRaw<void*>(animator, apiSkins.offRenderer, savedRenderer);
        }
    }
}

} // namespace

bool BindSkinDeferralApi(void* rawGame) {
    apiSkins = {};
    fnAnimatedBipz = nullptr;
    animatedBipzMethod = nullptr;
    currentVisibleMask = ~0u;
    currentForegroundSession = UNKNOWN_SESSION;
    coalesceState = {};

    auto gameModule = static_cast<HMODULE>(rawGame);
    if (!gameModule || !viewApiReady || !api.objectGetClass || !api.classGetName) return false;
    if (!Resolve(gameModule, "il2cpp_class_get_fields", apiSkins.classGetFields)
        || !Resolve(gameModule, "il2cpp_field_get_flags", apiSkins.fieldGetFlags)
        || !Resolve(gameModule, "il2cpp_field_get_type", apiSkins.fieldGetType)
        || !Resolve(gameModule, "il2cpp_field_get_offset", apiSkins.fieldGetOffset)
        || !Resolve(gameModule, "il2cpp_field_get_name", apiSkins.fieldGetName)
        || !Resolve(gameModule, "il2cpp_class_from_type", apiSkins.classFromType)) {
        return false;
    }

    apiSkins.animator2DClass = FindClass("Ankama.Animations", "Animator2D");
    apiSkins.iAnimator2DRendererClass = FindClass("Ankama.Animations.Rendering", "IAnimator2DRenderer");
    apiSkins.customisableRendererClass = FindClass("Ankama.Animations.Rendering", "Animator2DCustomisableRenderer");
    if (!apiSkins.animator2DClass || !apiSkins.iAnimator2DRendererClass || !apiSkins.customisableRendererClass) {
        return false;
    }

    apiSkins.methodSetCustomisation = viewApi.method(apiSkins.customisableRendererClass, "SetCustomisation", 4);
    if (!BindMethod(apiSkins.methodSetCustomisation, apiSkins.fnSetCustomisation)) {
        return false;
    }

    // Resolve Animator2D fields dynamically so weekly obfuscation renames never break coalescing.
    size_t prevHashSetOff = 0;
    bool prevWasHashSet = false;
    size_t candIntended = 0;
    size_t candRule = 0;
    size_t candHasMod = 0;
    bool seenPairHashSet = false;
    bool seenBoolAfterPair = false;
    void* iter = nullptr;
    while (void* field = apiSkins.classGetFields(apiSkins.animator2DClass, &iter)) {
        const int flags = apiSkins.fieldGetFlags(field);
        if ((flags & (IL2CPP_FIELD_ATTR_STATIC | IL2CPP_FIELD_ATTR_LITERAL)) != 0) continue;
        const char* name = apiSkins.fieldGetName(field);
        const size_t offset = apiSkins.fieldGetOffset(field);
        const void* type = apiSkins.fieldGetType(field);
        void* fieldClass = type ? apiSkins.classFromType(type) : nullptr;

        if (name && std::strcmp(name, "customisationSlots") == 0) {
            apiSkins.offCustomisationSlots = offset;
        } else if (name && std::strcmp(name, "renderingMethod") == 0) {
            apiSkins.offRenderingMethod = offset;
        } else if (!apiSkins.offRenderer && fieldClass == apiSkins.iAnimator2DRendererClass) {
            apiSkins.offRenderer = offset;
        }

        if (fieldClass && IsTypeNamePrefix(fieldClass, "HashSet`1")) {
            if (prevWasHashSet && offset == prevHashSetOff + sizeof(void*)) {
                candIntended = prevHashSetOff;
                candRule = offset;
                seenPairHashSet = true;
                seenBoolAfterPair = false;
            }
            prevWasHashSet = true;
            prevHashSetOff = offset;
            continue;
        }
        prevWasHashSet = false;

        if (seenPairHashSet && !seenBoolAfterPair && fieldClass && IsTypeName(fieldClass, "Boolean")
            && offset == candRule + sizeof(void*)) {
            candHasMod = offset;
            seenBoolAfterPair = true;
            continue;
        }
        if (seenBoolAfterPair && !apiSkins.offModifiedSkinIds && fieldClass && IsTypeNamePrefix(fieldClass, "List`1")
            && offset > candHasMod && offset <= candHasMod + sizeof(void*)) {
            apiSkins.offIntendedEmpty = candIntended;
            apiSkins.offRuleEmpty = candRule;
            apiSkins.offHasModifiedSkinIds = candHasMod;
            apiSkins.offModifiedSkinIds = offset;
        }
        seenPairHashSet = false;
        seenBoolAfterPair = false;
    }

    apiSkins.coalesceReady = apiSkins.offCustomisationSlots != 0
        && apiSkins.offRenderingMethod != 0
        && apiSkins.offRenderer != 0
        && apiSkins.offIntendedEmpty != 0
        && apiSkins.offRuleEmpty != 0
        && apiSkins.offHasModifiedSkinIds != 0
        && apiSkins.offModifiedSkinIds != 0;
    return apiSkins.coalesceReady;
}

void HandleApplyAnimatedSkins(void* animated, const void* original, const void* methodInfo) {
    const auto fn = reinterpret_cast<FnAnimatedBipz>(original);
    if (!fn) return;
    if (!animated || GetCurrentThreadId() != mainThread || !apiSkins.animator2DClass) {
        fn(animated, methodInfo);
        return;
    }
    if (!fnAnimatedBipz) {
        fnAnimatedBipz = fn;
        animatedBipzMethod = methodInfo;
    }
    if (!apiSkins.animatedResolved) {
        ResolveAnimatedFields(animated);
    }
    if (apiSkins.deferralReady) {
        const int slot = SessionFromAnimated(animated);
        if (IsSecondarySession(slot)) {
            // Only hidden views need a live focus check between visibility snapshots.
            if (ShouldDeferSkinApplication(slot, views[slot].hasFrame, currentVisibleMask, UNKNOWN_SESSION)) {
                const int focus = ForegroundWindowSession();
                const int effectiveFocus = IsSecondarySession(focus) ? focus : currentForegroundSession;
                if (slot != effectiveFocus && EnqueueDeferredSkin(slot, animated)) return;
            }
            // This immediate rebuild supersedes any queued one. The deque still
            // owns the weak handle until it is popped, compacted or released.
            if (!pendingSkinIndex[slot].empty() && pendingSkinIndex[slot].erase(animated)) {
                CountSkinActivity(skinActivity.superseded);
            }
        }
    }
    CountSkinActivity(skinActivity.immediate);
    fn(animated, methodInfo);
}

void HandleApplySkinListStateMachine(void* stateMachine, const void* original, const void* methodInfo) {
    const auto fn = reinterpret_cast<FnApplySkinListMoveNext>(original);
    if (!fn) return;
    if (GetCurrentThreadId() != mainThread || !apiSkins.coalesceReady) {
        fn(stateMachine, methodInfo);
        return;
    }
    coalesceState.Enter();
    __try {
        fn(stateMachine, methodInfo);
    } __finally {
        if (void* animator = coalesceState.Exit()) {
            FlushCoalescedSetCustomisation(animator);
        }
    }
}

void HandleAddAnimator2DSkin(void* animator, void* skinAsset, const void* original, const void* methodInfo) {
    const auto fn = reinterpret_cast<FnAnimator2DAddSkin>(original);
    if (!fn) return;
    if (GetCurrentThreadId() != mainThread || !apiSkins.coalesceReady || coalesceState.depth == 0
        || skinAddInProgress || !animator) {
        fn(animator, skinAsset, methodInfo);
        return;
    }
    const std::int32_t renderingMethod = ReadFieldRaw<std::int32_t>(animator, apiSkins.offRenderingMethod);
    void* renderer = ReadFieldRaw<void*>(animator, apiSkins.offRenderer);
    if (renderingMethod != RENDERING_METHOD_CUSTOMISABLE || !renderer
        || api.objectGetClass(renderer) != apiSkins.customisableRendererClass) {
        fn(animator, skinAsset, methodInfo);
        return;
    }
    // Either managed call can synchronously start another skin list. Nested
    // additions must not flush this animator before its renderer is restored.
    skinAddInProgress = true;
    __try {
        if (void* previous = coalesceState.RecordSuppressed(animator)) {
            FlushCoalescedSetCustomisation(previous);
            if (ReadFieldRaw<void*>(animator, apiSkins.offRenderer) != renderer
                || ReadFieldRaw<std::int32_t>(animator, apiSkins.offRenderingMethod) != renderingMethod) {
                coalesceState.pendingAnimator = nullptr;
                fn(animator, skinAsset, methodInfo);
                return;
            }
        }
        CountSkinActivity(skinActivity.suppressed);
        CallBhyvWithoutCivi(animator, skinAsset, fn, methodInfo, renderer);
    } __finally {
        skinAddInProgress = false;
    }
}

void FlushDeferredSkins(std::uint32_t visibleSessionsMask, int foregroundSession) {
    currentVisibleMask = visibleSessionsMask;
    currentForegroundSession = foregroundSession;
    if (!apiSkins.deferralReady || !fnAnimatedBipz) return;

    const std::uint64_t frameStart = ClockTicks();
    const std::uint64_t frameBudgetUs = SkinFlushFrameBudgetUs();
    std::size_t frameProcessed = 0;

    const bool fgEligible = IsSecondarySession(foregroundSession)
        && ((visibleSessionsMask & (1u << foregroundSession)) != 0
            || (views[foregroundSession].window && !IsIconic(views[foregroundSession].window)));

    int priorityBgSlot = UNKNOWN_SESSION;
    unsigned maxBgWaitFrames = 0;
    bool hasBackgroundWork = false;
    for (int s = FIRST_SECONDARY_SESSION; s < MAX_SESSIONS; ++s) {
        if (s == foregroundSession) {
            bgWaitFrames[s] = 0;
            continue;
        }
        const bool visibleWithWork = ((visibleSessionsMask & (1u << s)) != 0) && !pendingSkins[s].empty();
        if (!visibleWithWork) {
            bgWaitFrames[s] = 0;
            continue;
        }
        hasBackgroundWork = true;
        if (bgWaitFrames[s] > maxBgWaitFrames) {
            maxBgWaitFrames = bgWaitFrames[s];
            priorityBgSlot = s;
        }
    }

    // If a visible background view was starved on a previous frame (e.g. a single foreground
    // item exceeded the frame budget), serve it first so background views never stall indefinitely.
    if (IsSecondarySession(priorityBgSlot) && maxBgWaitFrames > 0) {
        if (DrainSessionSkins(priorityBgSlot, frameStart, frameBudgetUs,
                               SkinFlushBudgetUs(priorityBgSlot, foregroundSession), frameProcessed) > 0) {
            bgWaitFrames[priorityBgSlot] = 0;
        }
    }

    const std::uint32_t prevForegroundGen = fgEligible ? skinGenerations[foregroundSession] : 0u;
    if (fgEligible && CanContinueSkinFlush(frameProcessed, ElapsedUs(frameStart), frameBudgetUs)) {
        // Reserve part of the frame budget for visible background views whenever they have pending work.
        DrainSessionSkins(foregroundSession, frameStart, frameBudgetUs,
                           SkinFlushForegroundBudgetUs(hasBackgroundWork), frameProcessed);
    }

    const int secondaryCount = MAX_SESSIONS - FIRST_SECONDARY_SESSION;
    const int startPtr = (skinRotationCursor >= FIRST_SECONDARY_SESSION && skinRotationCursor < MAX_SESSIONS)
        ? skinRotationCursor
        : FIRST_SECONDARY_SESSION;
    int nextStartIdx = startPtr;
    for (int offset = 0; offset < secondaryCount; ++offset) {
        const int s = FIRST_SECONDARY_SESSION + ((startPtr - FIRST_SECONDARY_SESSION + offset) % secondaryCount);
        // A priority drain already spent this slot's slice and may have
        // closed and reopened it while executing a callback.
        if (s == foregroundSession || s == priorityBgSlot) continue;
        if ((visibleSessionsMask & (1u << s)) == 0) continue;
        if (pendingSkins[s].empty()) continue;
        if (!CanContinueSkinFlush(frameProcessed, ElapsedUs(frameStart), frameBudgetUs)) {
            ++bgWaitFrames[s];
            continue;
        }
        if (DrainSessionSkins(s, frameStart, frameBudgetUs,
                               SkinFlushBudgetUs(s, foregroundSession), frameProcessed) > 0) {
            bgWaitFrames[s] = 0;
            nextStartIdx = FIRST_SECONDARY_SESSION + ((s - FIRST_SECONDARY_SESSION + 1) % secondaryCount);
        }
    }
    skinRotationCursor = nextStartIdx;

    // Top up the foreground view only when its initial slice was capped for background work,
    // its queue generation was not reset mid-frame, and frame budget remains.
    if (hasBackgroundWork && fgEligible
        && skinGenerations[foregroundSession] == prevForegroundGen
        && !pendingSkins[foregroundSession].empty()
        && CanContinueSkinFlush(frameProcessed, ElapsedUs(frameStart), frameBudgetUs)) {
        DrainSessionSkins(foregroundSession, frameStart, frameBudgetUs, frameBudgetUs, frameProcessed);
    }
}

void ReleaseDeferredSkins(int slot) {
    if (!IsSecondarySession(slot)) return;
    ++skinGenerations[slot];
    bgWaitFrames[slot] = 0;
    pendingSkinIndex[slot].clear();
    std::deque<PendingSkin> toRelease;
    toRelease.swap(pendingSkins[slot]);
    if (viewApiReady && viewApi.release) {
        for (const PendingSkin& entryItem : toRelease) {
            if (entryItem.handle) viewApi.release(entryItem.handle);
        }
    }
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
