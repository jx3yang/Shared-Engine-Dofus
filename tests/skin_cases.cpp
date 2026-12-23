#include "world/skin_deferral.h"
#include "presentation/view_api.h"
#include "presentation/view_state.h"
#include "sessions/layer_state.h"
#include "sessions/session_state.h"
#include "world/world_state.h"
#include "test_check.h"
#include <cstddef>
#include <set>

namespace shared_engine {

void CheckSkinDeferral() {
    struct FakeAnimated {
        void* unused;
        void* animator;
        void* look;
    };
    static int nativeMarker{}, animatorA{}, animatorB{}, animatorC{}, lookObj{};
    static FakeAnimated objA{nullptr, &animatorA, &lookObj};
    static FakeAnimated objB{nullptr, &animatorB, &lookObj};
    static FakeAnimated objC{nullptr, &animatorC, &lookObj};
    static std::set<void*> liveHandles{};
    static int calls{}, releases{}, invalidReleases{};
    static int mode = 0; // 0 = normal, 1 = close during callback, 2 = close + reopen + enqueue during callback

    struct Callback {
        static void Apply(void*, const void*) {
            ++calls;
            if (mode == 1) {
                mode = 0;
                ReleaseDeferredSkins(1);
            } else if (mode == 2) {
                mode = 0;
                ReleaseDeferredSkins(1);
                // Reopen and enqueue a fresh item in the new generation while the old flush is unwinding.
                currentVisibleMask = 0;
                currentForegroundSession = 2;
                HandleApplyAnimatedSkins(&objC, reinterpret_cast<const void*>(&Callback::Apply), nullptr);
            }
        }
    };

    liveHandles.clear();
    calls = releases = invalidReleases = 0;
    mode = 0;
    visualSession = 1;
    viewApiReady = worldApiReady = true;
    worldApi.nativePtrField = &nativeMarker;
    api.fieldGetValue = [](void* obj, void*, void* out) { *static_cast<void**>(out) = obj; };
    worldApi.componentGameObject = [](void* obj, const void*) { return obj; };
    worldApi.getObjectLayer = [](void*, const void*) { return SessionLayer(1); };
    viewApi.keepWeak = [](void* obj, bool) -> void* {
        CHECK(liveHandles.insert(obj).second);
        return obj;
    };
    viewApi.target = [](void* h) -> void* {
        return liveHandles.count(h) ? h : nullptr;
    };
    viewApi.release = [](void* h) {
        if (liveHandles.erase(h) != 1) ++invalidReleases;
        ++releases;
    };
    apiSkins = {};
    apiSkins.animator2DClass = &animatorA;
    apiSkins.animatedResolved = true;
    apiSkins.deferralReady = true;
    apiSkins.offAnimatedAnimator = offsetof(FakeAnimated, animator);
    apiSkins.offAnimatedLook = offsetof(FakeAnimated, look);
    views[1].hasFrame = true;

    const auto enqueue = [](FakeAnimated& obj) {
        HandleApplyAnimatedSkins(&obj, reinterpret_cast<const void*>(&Callback::Apply), nullptr);
    };

    // 1. Deduplicate hidden updates: two calls on the same hidden object produce one flush and one release.
    EnableSkinActivity(true);
    FlushDeferredSkins(0, 2);
    enqueue(objA);
    enqueue(objA);
    CHECK(calls == 0 && liveHandles.size() == 1 && releases == 0);
    FlushDeferredSkins(2, 1);
    CHECK(calls == 1 && releases == 1 && invalidReleases == 0 && liveHandles.empty());
    const auto first = TakeSkinActivity();
    CHECK(first.queued == 1 && first.deduplicated == 1 && first.applied == 1);
    CHECK(first.immediate == 0 && first.skipped == 0);
    CHECK(TakeSkinActivity().applied == 0);

    // 2. Reentrant LibereSkinsDifferes(1) with multiple queued items: zero double-release and remaining items freed once.
    FlushDeferredSkins(0, 2);
    enqueue(objA);
    enqueue(objB);
    CHECK(liveHandles.size() == 2);
    mode = 1;
    FlushDeferredSkins(2, 1);
    CHECK(calls == 2 && releases == 3 && invalidReleases == 0 && liveHandles.empty());

    // 3. Reentrant close + reopen + re-enqueue during callback: old flush aborts without consuming the new generation.
    FlushDeferredSkins(0, 2);
    enqueue(objA);
    enqueue(objB);
    CHECK(liveHandles.size() == 2);
    mode = 2;
    FlushDeferredSkins(2, 1);
    CHECK(calls == 3 && releases == 5 && invalidReleases == 0);
    CHECK(liveHandles.size() == 1 && liveHandles.count(&objC) == 1);

    // Flushing the new generation delivers objC cleanly.
    FlushDeferredSkins(2, 1);
    CHECK(calls == 4 && releases == 6 && invalidReleases == 0 && liveHandles.empty());
    ReleaseDeferredSkins(1);

    // Priority service and round-robin must not drain two generations in one frame.
    FlushDeferredSkins(0, 2);
    enqueue(objA);
    bgWaitFrames[1] = 1;
    mode = 2;
    FlushDeferredSkins(2, 2);
    CHECK(calls == 5 && releases == 7 && liveHandles.count(&objC) == 1);
    FlushDeferredSkins(2, 2);
    CHECK(calls == 6 && releases == 8 && invalidReleases == 0 && liveHandles.empty());

    // A synchronous update on reveal supersedes the old hidden request.
    TakeSkinActivity();
    FlushDeferredSkins(0, 2);
    enqueue(objA);
    currentVisibleMask = 2;
    enqueue(objA);
    CHECK(calls == 7);
    FlushDeferredSkins(2, 1);
    CHECK(calls == 7 && releases == 9 && invalidReleases == 0 && liveHandles.empty());
    const auto reveal = TakeSkinActivity();
    CHECK(reveal.queued == 1 && reveal.immediate == 1 && reveal.superseded == 1);
    CHECK(reveal.applied == 0 && reveal.skipped == 0);

    // 4. O(1) deduplication and GC address reuse: distinct enqueues do not scan the queue.
    static std::size_t targetLookups{};
    static std::size_t nextHandleId = 1;
    static std::unordered_map<void*, void*> handleToObj{};
    static std::uint64_t spinPerLookupUs = 0;
    targetLookups = 0;
    nextHandleId = 1;
    handleToObj.clear();
    spinPerLookupUs = 0;
    viewApi.keepWeak = [](void* obj, bool) -> void* {
        void* h = reinterpret_cast<void*>(static_cast<std::uintptr_t>(nextHandleId++ * 16));
        CHECK(handleToObj.emplace(h, obj).second);
        return h;
    };
    viewApi.target = [](void* h) -> void* {
        ++targetLookups;
        if (spinPerLookupUs > 0) {
            const std::uint64_t start = ClockTicks();
            while (ElapsedUs(start) < spinPerLookupUs) {}
        }
        auto it = handleToObj.find(h);
        return (it != handleToObj.end()) ? it->second : nullptr;
    };
    viewApi.release = [](void* h) {
        if (handleToObj.erase(h) != 1) ++invalidReleases;
        ++releases;
    };

    std::array<FakeAnimated, 64> batch{};
    for (auto& item : batch) {
        item = {nullptr, &animatorA, &lookObj};
    }
    FlushDeferredSkins(0, 2);
    for (auto& item : batch) {
        enqueue(item);
    }
    CHECK(targetLookups == 0 && pendingSkins[1].size() == batch.size());
    enqueue(batch[0]);
    CHECK(targetLookups == 1 && pendingSkins[1].size() == batch.size());
    // Simulate GC expiring batch[0]'s first weak handle and reusing the same address.
    const void* expiredHandle = pendingSkins[1].front().handle;
    handleToObj[const_cast<void*>(expiredHandle)] = nullptr;
    enqueue(batch[0]);
    CHECK(targetLookups == 2 && pendingSkins[1].size() == batch.size() + 1);
    ReleaseDeferredSkins(1);
    CHECK(invalidReleases == 0 && handleToObj.empty());

    // A second hide can enqueue the same object before its superseded
    // handle is collected. Compaction must preserve only the current one.
    FlushDeferredSkins(0, 2);
    enqueue(objA);
    currentVisibleMask = 2;
    enqueue(objA);
    currentVisibleMask = 0;
    enqueue(objA);
    CHECK(handleToObj.size() == 2);
    CompactDeadSkins(1);
    CHECK(handleToObj.size() == 1 && pendingSkins[1].size() == 1);
    CHECK(pendingSkinIndex[1].at(&objA) == pendingSkins[1].front().handle);
    FlushDeferredSkins(2, 1);
    CHECK(calls == 9 && invalidReleases == 0 && handleToObj.empty());

    // 5. Expired weak handles count toward the frame budget so draining stops near 4 ms.
    TakeSkinActivity();
    FlushDeferredSkins(0, 2);
    for (int i = 0; i < 12; ++i) {
        enqueue(batch[static_cast<std::size_t>(i)]);
    }
    for (auto& kv : handleToObj) {
        kv.second = nullptr;
    }
    spinPerLookupUs = 700;
    const std::uint64_t startExpired = ClockTicks();
    FlushDeferredSkins(2, 1);
    const std::uint64_t elapsedExpiredUs = ElapsedUs(startExpired);
    spinPerLookupUs = 0;
    CHECK(!pendingSkins[1].empty() && pendingSkins[1].size() < 12);
    CHECK(TakeSkinActivity().skipped == 12 - pendingSkins[1].size());
    CHECK(elapsedExpiredUs < 6500ULL);
    ReleaseDeferredSkins(1);
    CHECK(invalidReleases == 0 && handleToObj.empty());

    // 6. Sustained foreground load must not starve a visible background session.
    static int fgCalls{}, bgCalls{};
    static std::array<FakeAnimated, 8> fgItems{};
    static FakeAnimated bgItem{nullptr, &animatorB, &lookObj};
    fgCalls = bgCalls = 0;
    for (auto& item : fgItems) item = {nullptr, &animatorA, &lookObj};
    views[1].hasFrame = true;
    views[2].hasFrame = true;
    worldApi.getObjectLayer = [](void* go, const void*) {
        return (go == &animatorB) ? SessionLayer(2) : SessionLayer(1);
    };
    struct FairnessCb {
        static void Apply(void* obj, const void*) {
            const std::uint64_t start = ClockTicks();
            while (ElapsedUs(start) < 1200ULL) {}
            if (obj == &bgItem) ++bgCalls;
            else ++fgCalls;
        }
    };
    fnAnimatedBipz = nullptr;
    FlushDeferredSkins(0, 3);
    for (auto& item : fgItems) {
        HandleApplyAnimatedSkins(&item, reinterpret_cast<const void*>(&FairnessCb::Apply), nullptr);
    }
    HandleApplyAnimatedSkins(&bgItem, reinterpret_cast<const void*>(&FairnessCb::Apply), nullptr);
    CHECK(pendingSkins[1].size() == fgItems.size() && pendingSkins[2].size() == 1);
    // Both slot 1 (foreground) and slot 2 (background) are visible; slot 2 must progress immediately.
    const std::uint32_t bothVisible = (1u << 1) | (1u << 2);
    FlushDeferredSkins(bothVisible, 1);
    CHECK(fgCalls > 0 && bgCalls == 1);
    ReleaseDeferredSkins(1);
    ReleaseDeferredSkins(2);
    CHECK(invalidReleases == 0 && handleToObj.empty());

    // Two suppressed updates on one customisable animator produce a single
    // rebuild. Losing its renderer before the final flush counts as a failure.
    struct FakeAnimator {
        void* renderer;
        void* empty;
        std::int32_t method;
        bool modified;
    };
    static int renderer{}, rebuilds{};
    FakeAnimator actor{&renderer, nullptr, RENDERING_METHOD_CUSTOMISABLE, false};
    api.objectGetClass = [](void* obj) { return obj; };
    apiSkins.coalesceReady = true;
    apiSkins.customisableRendererClass = &renderer;
    apiSkins.offRenderer = offsetof(FakeAnimator, renderer);
    apiSkins.offRenderingMethod = offsetof(FakeAnimator, method);
    apiSkins.offCustomisationSlots = apiSkins.offIntendedEmpty = apiSkins.offRuleEmpty = offsetof(FakeAnimator, empty);
    apiSkins.offHasModifiedSkinIds = offsetof(FakeAnimator, modified);
    apiSkins.fnSetCustomisation = [](void* target, void*, void*, void*, void*, const void*) {
        CHECK(target == &renderer);
        ++rebuilds;
    };
    const auto add = +[](void* obj, void*, const void*) {
        CHECK(static_cast<FakeAnimator*>(obj)->renderer == nullptr);
    };
    TakeSkinActivity();
    coalesceState.Enter();
    for (int i = 0; i < 2; ++i) {
        HandleAddAnimator2DSkin(&actor, nullptr, reinterpret_cast<const void*>(add), nullptr);
        CHECK(actor.renderer == &renderer);
    }
    FlushCoalescedSetCustomisation(coalesceState.Exit());
    const auto batchStats = TakeSkinActivity();
    CHECK(batchStats.suppressed == 2 && batchStats.rebuilt == 1 && batchStats.failed == 0 && rebuilds == 1);
    actor.renderer = nullptr;
    FlushCoalescedSetCustomisation(&actor);
    CHECK(TakeSkinActivity().failed == 1);

    // A nested ApplySkinList can run during either AddSkin(A) or the
    // SetCustomisation(A) that precedes AddSkin(B). Both must leave C's
    // native rebuild intact and defer each outer rebuild until after its add.
    static int firstRenderer{}, secondRenderer{}, nestedRenderer{}, replacement{};
    static FakeAnimator firstActor{&firstRenderer, nullptr, RENDERING_METHOD_CUSTOMISABLE, false};
    static FakeAnimator secondActor{&secondRenderer, nullptr, RENDERING_METHOD_CUSTOMISABLE, false};
    static FakeAnimator nestedActor{&nestedRenderer, nullptr, RENDERING_METHOD_CUSTOMISABLE, false};
    static int nestedCalls{}, outerAdds{}, outerRebuilds{}, nativeAdds{};
    static bool replaceDuringFlush{};
    api.objectGetClass = [](void*) -> void* { return &renderer; };
    struct NestedList {
        static void Add(void* obj, void*, const void*) {
            auto* target = static_cast<FakeAnimator*>(obj);
            if (target == &nestedActor) {
                CHECK(target->renderer == &nestedRenderer);
                ++nestedCalls;
                return;
            }
            if (target == &secondActor && replaceDuringFlush) {
                CHECK(target->renderer == &replacement);
                ++nativeAdds;
                return;
            }
            CHECK(target->renderer == nullptr);
            ++outerAdds;
            if (target == &firstActor) Run(&nestedActor);
        }
        static void MoveNext(void* obj, const void*) {
            HandleAddAnimator2DSkin(obj, nullptr, reinterpret_cast<const void*>(&Add), nullptr);
            if (obj == &firstActor) {
                HandleAddAnimator2DSkin(&secondActor, nullptr, reinterpret_cast<const void*>(&Add), nullptr);
            }
        }
        static void Run(void* obj) {
            HandleApplySkinListStateMachine(obj, reinterpret_cast<const void*>(&MoveNext), nullptr);
        }
    };
    apiSkins.fnSetCustomisation = [](void* target, void*, void*, void*, void*, const void*) {
        CHECK(++outerRebuilds == outerAdds);
        CHECK(target == (outerRebuilds == 1 ? &firstRenderer : &secondRenderer));
        if (target == &firstRenderer) {
            NestedList::Run(&nestedActor);
            if (replaceDuringFlush) secondActor.renderer = &replacement;
        }
    };
    for (bool replace : {false, true}) {
        replaceDuringFlush = replace;
        nestedCalls = outerAdds = outerRebuilds = nativeAdds = 0;
        NestedList::Run(&firstActor);
        CHECK(nestedCalls == 2 && outerRebuilds == (replace ? 1 : 2));
        CHECK(nativeAdds + outerAdds == 2);
        CHECK(firstActor.renderer == &firstRenderer);
        CHECK(secondActor.renderer == (replace ? &replacement : &secondRenderer));
        CHECK(!coalesceState.depth && !coalesceState.pendingAnimator && !skinAddInProgress);
        const auto stats = TakeSkinActivity();
        CHECK(stats.failed == 0 && stats.rebuilt == stats.suppressed);
    }
    const auto swapRenderer = +[](void* obj, void*, const void*) {
        auto* target = static_cast<FakeAnimator*>(obj);
        CHECK(!target->renderer);
        target->renderer = &replacement;
    };
    apiSkins.fnSetCustomisation = [](void* target, void*, void*, void*, void*, const void*) {
        CHECK(target == &replacement);
    };
    coalesceState.Enter();
    HandleAddAnimator2DSkin(&firstActor, nullptr, reinterpret_cast<const void*>(swapRenderer), nullptr);
    CHECK(firstActor.renderer == &replacement);
    FlushCoalescedSetCustomisation(coalesceState.Exit());
    CHECK(TakeSkinActivity().rebuilt == 1);
    EnableSkinActivity(false);
    FlushCoalescedSetCustomisation(&actor);
    CHECK(TakeSkinActivity().failed == 0);
}

} // namespace shared_engine
