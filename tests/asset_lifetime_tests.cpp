#include "host/host_hooks.h"
#include "presentation/view_state.h"
#include "runtime/perf_telemetry.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "world/map_state.h"
#include "world/skin_deferral.h"
#include "world/deferred_cleanup.h"
#include "world/world_state.h"
#include "test_check.h"
#include <array>
#include <string>
#include <string_view>
#include <thread>

namespace {
using namespace shared_engine;

constexpr wchar_t TestVariable[] = L"SHARED_ENGINE_TEST_PERF_LOG";
HANDLE file = INVALID_HANDLE_VALUE;
int opens = 0;
int notices = 0;
bool acceptMhyLogs = false;
int mhyProtectedLogs = 0;
int mhyPurgeLogs = 0;
bool acceptUuLogs = false;
int uuPreloadLogs = 0;
int uuDeferredLogs = 0;
int uuSelectiveLogs = 0;
int uuUnloadLogs = 0;
int uuPeriodicUnloadLogs = 0;
int uuTrimLogs = 0;

HANDLE OpenFixture(HMODULE, const wchar_t*) noexcept {
    ++opens;
    HANDLE copy{};
    CHECK(DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
    return copy;
}

void VerifyTopManagedCollections() {
    TopManagedCollections<3> top;
    top.Observe("empty", 0, 0);
    top.Observe("ignored", -1, -1);
    top.Observe("beta", 500, 120);
    top.Observe("alpha", 500, 200);
    top.Observe("gamma", 900, 300);
    top.Observe("delta", 500, 200);
    top.Observe("tiny", 10, 10);
    CHECK(top.Tracked() == 6 && top.SumAll() == 2410 && top.Count() == 3);
    CHECK(std::string_view(top.At(0).name) == "gamma" && top.At(0).total == 900);
    CHECK(std::string_view(top.At(1).name) == "alpha" && top.At(1).maxSingle == 200);
    CHECK(std::string_view(top.At(2).name) == "delta" && top.At(2).maxSingle == 200);
    char buf[128]{};
    top.FormatTop(buf, sizeof(buf));
    CHECK(std::string_view(buf) == "gamma:900/300,alpha:500/200,delta:500/200");
    char shortBuf[16]{};
    top.FormatTop(shortBuf, sizeof(shortBuf));
    CHECK(std::string_view(shortBuf) == "gamma:900/300");

    ManagedTypeHistogram<3, 3> hist;
    for (int i = 0; i < 4; ++i) hist.Add("Sprite");
    for (int i = 0; i < 2; ++i) hist.Add("Texture2D");
    hist.Add("Material");
    hist.Add("AudioClip");
    hist.Add("TextAsset");
    char histBuf[128]{};
    hist.FormatTop(histBuf, sizeof(histBuf));
    CHECK(std::string_view(histBuf) == "Sprite:4,Texture2D:2,other:2");
    char histShort[12]{};
    hist.FormatTop(histShort, sizeof(histShort));
    CHECK(std::string_view(histShort) == "Sprite:4");
}

void VerifyRetention() {
    RetentionSampler sampler;
    std::vector<DeferredAnimatedAsset> queue{{nullptr, nullptr, nullptr, 3}};
    std::string report;
    auto sample = [&] {
        sampler.Report("animation", queue, [](const DeferredAnimatedAsset& item) { return item.accountSlot; },
                       [&](const char* line) { report = line; });
        CHECK(report.size() < 768 && report.find("0x") == report.npos);
    };
    CHECK(sampler.BeginWindow(5, true));
    sample();
    CHECK(report.find("ids=1:0:0:3") != report.npos);
    CHECK(!sampler.BeginWindow(64, false));
    CHECK(sampler.BeginWindow(65, false));
    queue.push_back({nullptr, nullptr, nullptr, 1});
    sample();
    CHECK(report.find("age60=1 age300=0 omitted=0 ids=1:60:0:3,2:0:0:1") != report.npos);
    std::vector<DeferredAnimatedAsset> batch;
    batch.swap(queue);
    CHECK(DrainDeferred(batch, queue, [](const auto&) { return true; }, [](const auto&) {},
                        [] { return true; }) == 1);
    CHECK(sampler.BeginWindow(70, true));
    sample();
    CHECK(report.find("ids=1:65:1:2,2:5:1:1") != report.npos);
    // Replacing an entry at the same address must result in a new observation.
    queue[0] = {nullptr, nullptr, nullptr, 7};
    CHECK(sampler.BeginWindow(365, true));
    sample();
    CHECK(report.find("age60=1 age300=1 omitted=0 ids=2:300:2:1,3:0:0:7") != report.npos);
    for (int i = 0; i < 2048; ++i) queue.push_back({nullptr, nullptr, nullptr, 1});
    queue.back().accountSlot = 20;
    std::reverse(queue.begin(), queue.end());
    CHECK(sampler.BeginWindow(425, false));
    sample();
    CHECK(report.find("entries=2050 units=2075") != report.npos);
    CHECK(report.find("age60=2 age300=1 omitted=2042 ids=2:360:2:1,3:60:0:7,4:0:0:20") != report.npos);
    queue.clear();
    sample();
    CHECK(report.find("entries=0 units=0") != report.npos);
    CHECK(report.find("age60=0 age300=0 omitted=0 ids=") != report.npos);
}

void VerifyDeferredQueue() {
    struct Entry { int id; int accountSlot; };
    std::vector<Entry> pending, batch;
    for (int i = 0; i < 8192; ++i) pending.push_back({i, 1});
    const auto capacity = pending.capacity();
    int probes = 0;
    CompactDeferred(pending, [&](const Entry& entry) {
        ++probes;
        return (entry.id % 2) == 0;
    });
    CHECK(probes == 8192 && pending.size() == 4096 && pending.capacity() == capacity);
    TrimIdleQueue(pending);
    CHECK(pending.capacity() == capacity);
    for (int i = 0; i < 4096; ++i) CHECK(pending[i].id == 2 * i + 1);
    pending.clear();
    TrimIdleQueue(pending);
    CHECK(pending.capacity() == 0);
    pending.reserve(32);
    TrimIdleQueue(pending);
    CHECK(pending.capacity() >= 32);
    batch = {{0, 7}, {1, 3}, {2, 1}};
    std::array<int, 4> released{}, finished{};
    auto one = [&](const Entry& e) {
        if (e.id == 1) return false; // Disappeared after collection.
        ++released[e.id];
        if (e.id == 0 && released[0] == 1) pending.push_back({3, 1});
        return true;
    };
    auto finish = [&](const Entry& e) { CHECK(++finished[e.id] == 1); };
    CHECK(DrainDeferred(batch, pending, one, finish, [&] { return released[0] == 3; }) == 3);
    CHECK(batch.empty() && pending.size() == 4 && pending[0].id == 3);
    CHECK(!finished[0] && pending[1].id == 0 && pending[1].accountSlot == 4);
    batch.swap(pending);
    CHECK(DrainDeferred(batch, pending, one, finish, [] { return true; }) == 1);
    CHECK(finished[3] && pending.size() == 3 && pending.front().accountSlot == 4);
    batch.swap(pending);
    CHECK(DrainDeferred(batch, pending, one, finish, [] { return false; }) == 5);
    CHECK(batch.empty() && pending.empty());
    CHECK(released[0] == 7 && !released[1] && released[2] == 1 && released[3] == 1);
    for (int n : finished) CHECK(n == 1);
}

void VerifyAnimationReferenceBalance() {
    constexpr std::size_t AssetCount = 32;
    struct FakeAsset {
        int refCount = 0;
        int liveViewers = 0;
        bool inCache = false;
        int totalAcquires = 0;
        int totalReleases = 0;
        int maxRefCount = 0;
    };
    struct FakeHandle {
        FakeAsset* asset = nullptr;
        bool released = false;
    };
    struct Sim {
        std::array<FakeAsset, AssetCount> assets{};
        std::vector<FakeHandle*> handles;
        std::vector<std::size_t> evictBatch;
        const void* releaseOriginal = nullptr;
        int liveHandles = 0;
        int frame = 100;
        int methodToken = 0;
    };
    static Sim* sim = nullptr;
    Sim state{};
    sim = &state;

    mainThread = GetCurrentThreadId();
    const auto savedViewApi = viewApi;
    const auto savedWorldApi = worldApi;
    const auto savedMapApi = mapApi;
    const bool savedMapReady = mapApiReady;
    const bool savedWorldReady = worldApiReady;
    const bool savedWorld1 = worlds[1].created;

    viewApi.keep = [](void* obj, bool) -> void* {
        auto* h = new FakeHandle{static_cast<FakeAsset*>(obj), false};
        sim->handles.push_back(h);
        ++sim->liveHandles;
        return h;
    };
    viewApi.keepWeak = [](void* obj, bool pinned) -> void* {
        return sim->frame == 101 ? nullptr : viewApi.keep(obj, pinned);
    };
    viewApi.target = [](void* handle) -> void* {
        if (!handle) return nullptr;
        const auto* h = static_cast<const FakeHandle*>(handle);
        CHECK(!h->released);
        return h->asset && h->asset->refCount > 0 ? static_cast<void*>(h->asset) : nullptr;
    };
    viewApi.release = [](void* handle) {
        CHECK(handle);
        auto* h = static_cast<FakeHandle*>(handle);
        CHECK(!h->released);
        h->released = true;
        --sim->liveHandles;
    };
    viewApi.isAlive = [](void* obj, const void*) -> bool {
        if (!obj) return false;
        return static_cast<const FakeAsset*>(obj)->refCount > 0;
    };
    worldApi.frameCount = []() -> int { return sim->frame; };
    mapApi.animator2DType = &state.methodToken;
    mapApiReady = true;
    worldApiReady = true;
    worlds[1].created = true;
    acceptMhyLogs = true;
    mhyProtectedLogs = 0;
    mhyPurgeLogs = 0;
    totalDeferredMhyReleased = 0;
    totalExcessMhyReleased = 0;
    protectedAnimatedAssetObserved = false;
    deferredMhyPurgeObserved = false;

    const auto fakeAddressablesRelease = +[](void* obj, const void* method) {
        CHECK(obj && method == &sim->methodToken);
        auto* asset = static_cast<FakeAsset*>(obj);
        CHECK(asset->refCount > 0);
        --asset->refCount;
        ++asset->totalReleases;
        // Never unload a live animation displayed by any session.
        if (asset->refCount == 0) CHECK(asset->liveViewers == 0);
    };
    state.releaseOriginal = reinterpret_cast<const void*>(fakeAddressablesRelease);
    const auto fakeMnxEvict = +[](const void* method) -> std::uintptr_t {
        CHECK(method == &sim->methodToken);
        for (const std::size_t idx : sim->evictBatch) {
            auto& a = sim->assets[idx];
            CHECK(a.inCache);
            HandleMhyReleaseLiveAsset(&a, sim->releaseOriginal, &sim->methodToken);
            a.inCache = false;
        }
        return 0;
    };

    auto acquireIntoCache = [&](std::size_t idx) {
        auto& a = state.assets[idx];
        if (a.inCache) return;
        a.inCache = true;
        ++a.refCount;
        ++a.totalAcquires;
        if (a.refCount > a.maxRefCount) a.maxRefCount = a.refCount;
    };
    auto rebuildLive = [&] {
        liveAnimatedAssets.clear();
        for (auto& a : state.assets) {
            if (a.liveViewers > 0) liveAnimatedAssets.push_back(&a);
        }
        std::sort(liveAnimatedAssets.begin(), liveAnimatedAssets.end());
        animatedAssetsCacheFrame = state.frame;
    };

    // Assets 0 through 3 stay visible across all map changes.
    for (std::size_t i = 0; i < 4; ++i) state.assets[i].liveViewers = 2;

    // Repeated eviction and reacquisition must keep the reference count bounded.
    for (int cycle = 0; cycle < 4000; ++cycle) {
        ++state.frame;
        const std::size_t transient = 4 + static_cast<std::size_t>(cycle % (AssetCount - 4));
        const std::size_t removedFlag = 4 + static_cast<std::size_t>((cycle + 16) % (AssetCount - 4));
        state.assets[transient].liveViewers = 1;
        state.assets[removedFlag].liveViewers = 0;

        state.evictBatch.clear();
        for (std::size_t i = 0; i < 4; ++i) {
            acquireIntoCache(i);
            state.evictBatch.push_back(i);
        }
        acquireIntoCache(transient);
        state.evictBatch.push_back(transient);
        if (state.assets[removedFlag].inCache) state.evictBatch.push_back(removedFlag);

        rebuildLive();
        HandleMhyCleanup(true, reinterpret_cast<const void*>(fakeMnxEvict), &state.methodToken);

        for (std::size_t i = 0; i < 4; ++i) {
            CHECK(state.assets[i].refCount == 1);
            CHECK(state.assets[i].maxRefCount <= 2);
        }
        for (const auto& entry : deferredAnimatedAssets) CHECK(entry.accountSlot == 1);
    }

    CHECK(totalExcessMhyReleased >= 4 * 3999);
    CHECK(mhyProtectedLogs == 1 && mhyPurgeLogs == 1);

    // Closing the last view must release every deferred reference and handle.
    ++state.frame;
    for (auto& a : state.assets) a.liveViewers = 0;
    state.evictBatch.clear();
    rebuildLive();
    HandleMhyCleanup(true, reinterpret_cast<const void*>(fakeMnxEvict), &state.methodToken);

    CHECK(deferredAnimatedAssets.empty());
    CHECK(state.liveHandles == 0);
    for (const auto& a : state.assets) {
        CHECK(a.refCount == 0);
        CHECK(!a.inCache);
        CHECK(a.totalAcquires == a.totalReleases);
        CHECK(a.maxRefCount <= 2);
    }

    for (auto* h : state.handles) delete h;
    liveAnimatedAssets.clear();
    animatedAssetsCacheFrame = -1;
    animatedAssetsPurgeFrame = -1;
    totalDeferredMhyReleased = 0;
    totalExcessMhyReleased = 0;
    protectedAnimatedAssetObserved = false;
    deferredMhyPurgeObserved = false;
    acceptMhyLogs = false;
    viewApi = savedViewApi;
    worldApi = savedWorldApi;
    mapApi = savedMapApi;
    mapApiReady = savedMapReady;
    worldApiReady = savedWorldReady;
    worlds[1].created = savedWorld1;
    sim = nullptr;
}

void VerifyPreloadMapCacheRelease() {
    struct FakeString {
        std::wstring text;
    };
    struct FakeTt {
        std::int64_t mapId = 0;
    };
    struct FakeTu {
        std::int64_t mapId = 0;
        FakeTt staging{};
    };
    struct FakeUe {
        FakeTu tu{};
        FakeTt tt{};
    };
    struct FakeHandle {
        void* target = nullptr;
        bool released = false;
    };
    struct FakeOuterEntry {
        std::int32_t hashCode = 1;
        std::int32_t key = 0;
        void* value = nullptr;
    };
    struct FakeMapEntry {
        std::int32_t hashCode = 1;
        void* key = nullptr;
    };
    struct FakeOuterDict {
        std::vector<FakeOuterEntry> entries;
    };
    struct FakeMapDict {
        std::vector<FakeMapEntry> entries;
    };
    struct FieldTokens {
        int tuField = 1, ttField = 2, stagingField = 3, mapIdTuField = 4, mapIdTtField = 5;
        int dglbStaticField = 6, outerEntriesField = 7, outerCountField = 8;
        int mapEntriesField = 9, mapCountField = 10;
    };
    struct Sim {
        FieldTokens tokens{};
        std::array<FakeUe, 4> ues{};
        FakeOuterDict outerDict{};
        FakeMapDict d0Dict{};
        FakeMapDict d1Dict{};
        std::vector<FakeHandle*> handles;
        std::vector<std::pair<int, std::int64_t>> releasedCalls;
        int liveHandles = 0;
        int gcCollectCalls = 0;
        int unloadUnusedCalls = 0;
        int gcCallsBeforeFirstUnload = -1;
        int displayedMapReads = 0;
    };
    static Sim* sim = nullptr;
    Sim state{};
    sim = &state;

    mainThread = GetCurrentThreadId();
    const auto savedApi = api;
    const auto savedViewApi = viewApi;
    const auto savedPointerApi = pointerApi;
    const auto savedWorldApi = worldApi;
    const auto savedMapApi = mapApi;
    const auto savedIl2cppChars = il2cppStringChars;
    const bool savedMapReady = mapApiReady;
    const bool savedWorldReady = worldApiReady;
    const bool savedWorld1 = worlds[1].created;
    const int savedPreload = uePreloadingSession;
    std::array<void*, 4> savedOwners{};
    for (int s = 0; s < 4; ++s) savedOwners[s] = sessionRenders[s].mapOwner;

    auto makeHandle = [&](void* target) -> void* {
        auto* h = new FakeHandle{target, false};
        state.handles.push_back(h);
        ++state.liveHandles;
        return h;
    };

    viewApi.keep = [](void* obj, bool) -> void* {
        auto* h = new FakeHandle{obj, false};
        sim->handles.push_back(h);
        ++sim->liveHandles;
        return h;
    };
    viewApi.target = [](void* handle) -> void* {
        if (!handle) return nullptr;
        const auto* h = static_cast<const FakeHandle*>(handle);
        CHECK(!h->released);
        return h->target;
    };
    viewApi.release = [](void* handle) {
        CHECK(handle);
        auto* h = static_cast<FakeHandle*>(handle);
        CHECK(!h->released);
        h->released = true;
        --sim->liveHandles;
    };
    pointerApi.readStatic = [](void* field, void* out) {
        if (field == &sim->tokens.dglbStaticField) {
            *static_cast<void**>(out) = &sim->outerDict;
        }
    };
    api.fieldGetValue = [](void* obj, void* field, void* out) {
        const auto& t = sim->tokens;
        if (field == &t.tuField) *static_cast<void**>(out) = &static_cast<FakeUe*>(obj)->tu;
        else if (field == &t.ttField) {
            ++sim->displayedMapReads;
            *static_cast<void**>(out) = &static_cast<FakeUe*>(obj)->tt;
        } else if (field == &t.stagingField) *static_cast<void**>(out) = &static_cast<FakeTu*>(obj)->staging;
        else if (field == &t.mapIdTuField) *static_cast<std::int64_t*>(out) = static_cast<FakeTu*>(obj)->mapId;
        else if (field == &t.mapIdTtField) *static_cast<std::int64_t*>(out) = static_cast<FakeTt*>(obj)->mapId;
        else if (field == &t.outerEntriesField) {
            auto* d = static_cast<FakeOuterDict*>(obj);
            *static_cast<void**>(out) = d->entries.empty() ? nullptr : d->entries.data();
        } else if (field == &t.outerCountField) {
            *static_cast<int*>(out) = static_cast<int>(static_cast<FakeOuterDict*>(obj)->entries.size());
        } else if (field == &t.mapEntriesField) {
            auto* d = static_cast<FakeMapDict*>(obj);
            *static_cast<void**>(out) = d->entries.empty() ? nullptr : d->entries.data();
        } else if (field == &t.mapCountField) {
            *static_cast<int*>(out) = static_cast<int>(static_cast<FakeMapDict*>(obj)->entries.size());
        }
    };
    worldApi.getStringLength = [](void* s) -> int {
        return static_cast<int>(static_cast<FakeString*>(s)->text.size());
    };
    il2cppStringChars = [](void* s) -> const wchar_t* {
        return static_cast<FakeString*>(s)->text.c_str();
    };
    worldApi.arrayHeaderBytes = []() -> std::uint32_t { return 0; };
    worldApi.arrayLength = [](void* arr) -> std::uint32_t {
        if (!sim->outerDict.entries.empty() && arr == sim->outerDict.entries.data())
            return static_cast<std::uint32_t>(sim->outerDict.entries.size());
        if (!sim->d0Dict.entries.empty() && arr == sim->d0Dict.entries.data())
            return static_cast<std::uint32_t>(sim->d0Dict.entries.size());
        if (!sim->d1Dict.entries.empty() && arr == sim->d1Dict.entries.data())
            return static_cast<std::uint32_t>(sim->d1Dict.entries.size());
        return 0;
    };
    mapApi.ueRenderedTuField = &state.tokens.tuField;
    mapApi.ueRenderedTtField = &state.tokens.ttField;
    mapApi.tuStagingTtField = &state.tokens.stagingField;
    mapApi.tuMapIdField = &state.tokens.mapIdTuField;
    mapApi.ttMapIdField = &state.tokens.mapIdTtField;
    mapApi.uuDglbField = &state.tokens.dglbStaticField;
    mapApi.dglbEntriesField = &state.tokens.outerEntriesField;
    mapApi.dglbCountField = &state.tokens.outerCountField;
    mapApi.uuMapEntriesField = &state.tokens.mapEntriesField;
    mapApi.uuMapCountField = &state.tokens.mapCountField;
    mapApi.dglbEntryStride = static_cast<std::int32_t>(sizeof(FakeOuterEntry));
    mapApi.dglbHashOffset = offsetof(FakeOuterEntry, hashCode);
    mapApi.dglbKeyOffset = offsetof(FakeOuterEntry, key);
    mapApi.dglbValueOffset = offsetof(FakeOuterEntry, value);
    mapApi.uuMapEntryStride = static_cast<std::int32_t>(sizeof(FakeMapEntry));
    mapApi.uuMapHashOffset = offsetof(FakeMapEntry, hashCode);
    mapApi.uuMapKeyOffset = offsetof(FakeMapEntry, key);
    const auto rawUuReleaseMap = +[](int set, void* keyStr, const void*) {
        const auto* str = static_cast<const FakeString*>(keyStr);
        const std::int64_t mapId = std::stoll(str->text);
        sim->releasedCalls.emplace_back(set, mapId);
        auto& dict = (set == 0) ? sim->d0Dict : sim->d1Dict;
        for (auto& e : dict.entries) {
            if (e.hashCode >= 0 && e.key == keyStr) e.hashCode = -1;
        }
    };
    // Route cleanup through the production callback to catch repeated deferral on re-entry.
    static const void* rawReleaseOriginal = nullptr;
    rawReleaseOriginal = reinterpret_cast<const void*>(rawUuReleaseMap);
    mapApi.uuReleaseMap = [](int set, void* keyStr, const void* method) {
        HandleUuReleaseMap(set, keyStr, rawReleaseOriginal, method);
    };
    worldApi.gcCollect = [](int maxGen) {
        CHECK(maxGen == 0);
        ++sim->gcCollectCalls;
    };
    worldApi.unloadUnusedAssets = [](const void*) -> void* {
        if (sim->gcCallsBeforeFirstUnload < 0) sim->gcCallsBeforeFirstUnload = sim->gcCollectCalls;
        ++sim->unloadUnusedCalls;
        return nullptr;
    };
    mapApiReady = true;
    worldApiReady = true;
    worlds[1].created = true;
    acceptUuLogs = true;
    uuPreloadLogs = uuDeferredLogs = uuSelectiveLogs = uuUnloadLogs = uuPeriodicUnloadLogs = uuTrimLogs = 0;
    totalDeferredUuReleased = 0;
    totalPreloadD0UuReleased = 0;
    preloadUuPurgeObserved = false;
    deferredUuPurgeObserved = false;
    selectiveUuPurgeObserved = false;

    for (int s = 0; s < 4; ++s) sessionRenders[s].mapOwner = makeHandle(&state.ues[s]);
    state.outerDict.entries = {{1, 0, &state.d0Dict}, {1, 1, &state.d1Dict}};

    FakeString s1001{L"1001"}, s1002{L"1002"}, s1003{L"1003"}, s1004{L"1004"}, s1005{L"1005"};
    FakeString s2000{L"2000"}, sShared{L"shared_wind"};

    // Session 0 finishes preloading map 1004 while three maps remain visible.
    state.ues[0] = {{1004, {1004}}, {1001}};
    state.ues[1] = {{1002, {0}}, {1002}};
    state.ues[2] = {{1003, {0}}, {1003}};
    state.d0Dict.entries = {{1, &s1001}, {1, &s1002}, {1, &s1003}, {1, &s1004}, {1, &sShared}};
    state.d1Dict.entries = {{1, &s1001}, {1, &s1002}, {1, &s1003}, {1, &s1004}};
    char diag[512]{};
    const auto sampleMemory = [&diag] {
        const bool previous = pointerApiReady;
        pointerApiReady = true;
        FormatAssetMemoryDiagnostic(diag, sizeof(diag));
        pointerApiReady = previous;
    };
    sampleMemory();
    CHECK(std::string_view(diag).find("d0=5/4 d1=4/4") != std::string_view::npos);

    uePreloadingSession = 0;
    HandleUuReleaseBundle(0, nullptr, nullptr);
    uePreloadingSession = UNKNOWN_SESSION;
    // Only numeric d0 keys are eligible. Preserve unrelated keys and the d1 cache.
    CHECK(state.releasedCalls.size() == 4);
    CHECK(totalPreloadD0UuReleased == 4);
    sampleMemory();
    CHECK(std::string_view(diag).find("d0=1/0 d1=4/4") != std::string_view::npos);
    CHECK(std::string_view(diag).find("d0freed=4)") != std::string_view::npos);
    CHECK(uuPreloadLogs == 1);
    CHECK(state.d0Dict.entries[4].hashCode >= 0);
    CHECK(deferredUuMaps.empty());
    for (const auto& e : state.d1Dict.entries) CHECK(e.hashCode >= 0);

    // Session 1 is still preloading a different map.
    state.releasedCalls.clear();
    state.ues[0] = {{1004, {1004}}, {1001}};
    state.ues[1] = {{1005, {1005}}, {1002}};
    state.d0Dict.entries = {{1, &s1004}, {1, &s1005}};

    uePreloadingSession = 0;
    HandleUuReleaseBundle(0, nullptr, nullptr);
    uePreloadingSession = UNKNOWN_SESSION;
    CHECK(state.releasedCalls.size() == 1 && state.releasedCalls[0] == std::make_pair(0, std::int64_t{1004}));
    CHECK(state.d0Dict.entries[1].hashCode >= 0); // Session 1 still needs map 1005.
    CHECK(deferredUuMaps.size() == 1 && deferredUuMaps[0].bundle == 0 && deferredUuMaps[0].mapId == 1005);

    // The last preload releases map 1005 exactly once.
    state.ues[0].tu.staging.mapId = 0;
    state.ues[0].tt.mapId = 1004;
    state.releasedCalls.clear();
    uePreloadingSession = 1;
    HandleUuReleaseBundle(0, nullptr, nullptr);
    uePreloadingSession = UNKNOWN_SESSION;
    CHECK(state.releasedCalls.size() == 1 && state.releasedCalls[0] == std::make_pair(0, std::int64_t{1005}));
    CHECK(deferredUuMaps.empty());

    // Both sessions preload the same map.
    state.releasedCalls.clear();
    state.ues[0] = {{2000, {2000}}, {1004}};
    state.ues[1] = {{2000, {2000}}, {1005}};
    state.d0Dict.entries = {{1, &s2000}};

    uePreloadingSession = 0;
    HandleUuReleaseBundle(0, nullptr, nullptr);
    uePreloadingSession = 1;
    HandleUuReleaseBundle(0, nullptr, nullptr);
    uePreloadingSession = UNKNOWN_SESSION;
    // Neither session can release the other's staging data.
    CHECK(state.releasedCalls.empty());
    CHECK(deferredUuMaps.size() == 1 && deferredUuMaps[0].mapId == 2000);

    state.ues[0].tu.staging.mapId = 0;
    PurgePendingDeferredUuMaps();
    CHECK(state.releasedCalls.empty() && deferredUuMaps.size() == 1);

    // The final load drains the deferred release.
    state.ues[1].tu.staging.mapId = 0;
    PurgePendingDeferredUuMaps();
    CHECK(state.releasedCalls.size() == 1 && state.releasedCalls[0] == std::make_pair(0, std::int64_t{2000}));
    CHECK(deferredUuMaps.empty());
    CHECK(totalDeferredUuReleased == 1 && uuDeferredLogs == 1);

    // The texture can outlive the raw map entry. No subsequent bundle
    // eviction is guaranteed after the last view changes maps.
    static int destroyed = 0;
    const auto destroy = +[](void* texture, bool allowAssets, const void*) {
        CHECK(texture == &destroyed && allowAssets);
        ++destroyed;
    };
    viewApi.isAlive = [](void* obj, const void*) { return obj != nullptr; };
    deferredMapTextures.push_back({makeHandle(&destroyed), reinterpret_cast<const void*>(destroy), nullptr, true, 1005});
    PurgePendingDeferredUuMaps();
    CHECK(!destroyed && deferredMapTextures.size() == 1);
    state.ues[1].tt.mapId = 2000;
    state.ues[2].tu.staging.mapId = 1005;
    PurgePendingDeferredUuMaps();
    CHECK(!destroyed && deferredMapTextures.size() == 1);
    state.ues[2].tu.staging.mapId = 0;
    PurgePendingDeferredUuMaps();
    PurgePendingDeferredUuMaps();
    CHECK(destroyed == 1 && deferredMapTextures.empty());
    totalDeferredTexReleased = 0;
    deferredTexPurgeObserved = false;

    // The d1 cache still protects displayed maps.
    state.releasedCalls.clear();
    state.ues[0] = {{2000, {0}}, {2000}};
    state.ues[1] = {{2000, {0}}, {2000}};
    state.ues[2] = {{1003, {0}}, {1003}};
    state.d1Dict.entries = {{1, &s1001}, {1, &s1003}, {1, &s2000}};
    HandleUuReleaseBundle(1, nullptr, nullptr);
    CHECK(state.releasedCalls.size() == 1 && state.releasedCalls[0] == std::make_pair(1, std::int64_t{1001}));

    // Closing three views preserves the last view's map and schedules a single native unload.
    state.releasedCalls.clear();
    void* closedHandle0 = sessionRenders[0].mapOwner;
    void* closedHandle2 = sessionRenders[2].mapOwner;
    void* closedHandle3 = sessionRenders[3].mapOwner;
    sessionRenders[0].mapOwner = nullptr;
    sessionRenders[2].mapOwner = nullptr;
    sessionRenders[3].mapOwner = nullptr;
    state.ues[1] = {{1002, {0}}, {1002}};
    state.d1Dict.entries = {{1, &s1001}, {1, &s1002}, {1, &s1003}, {1, &s1004}};
    state.d0Dict.entries = {{1, &s1005}};
    // Any scene walk fails in this fixture. Empty sweeps must not need one,
    // even with animation metadata available and a large prior inventory.
    CHECK(deferredAnimatedAssets.empty());
    mapApi.animator2DType = &state.tokens;
    liveAnimatedAssets.assign(8192, &state.tokens);
    animatedAssetsCacheFrame = 123;
    nextCloseAssetCleanupMs = 0;
    PurgeAssetsAfterSessionClose();
    CHECK(animatedAssetsCacheFrame == -1 && liveAnimatedAssets.empty() && !liveAnimatedAssets.capacity());
    CHECK(state.releasedCalls.size() == 4);
    CHECK(state.d1Dict.entries[1].hashCode >= 0); // Session 1 still displays map 1002.
    CHECK(state.d1Dict.entries[0].hashCode < 0 && state.d1Dict.entries[2].hashCode < 0 && state.d1Dict.entries[3].hashCode < 0);
    CHECK(state.d0Dict.entries[0].hashCode < 0);
    CHECK(nextCloseAssetCleanupMs != 0 && state.unloadUnusedCalls == 0);
    CHECK(deferredUuMaps.empty() && deferredMapTextures.empty());
    CHECK(state.displayedMapReads > 0);
    state.displayedMapReads = 0;
    const ULONGLONG deadline = nextCloseAssetCleanupMs;
    CHECK(!PurgeUnusedAssetsIfDue(deadline - 1) && state.unloadUnusedCalls == 0);
    CHECK(PurgeUnusedAssetsIfDue(deadline) && state.unloadUnusedCalls == 1 && uuUnloadLogs == 1);
    CHECK(state.gcCallsBeforeFirstUnload == 1 && state.gcCollectCalls == 1);
    CHECK(nextCloseAssetCleanupMs == 0);
    CHECK(nextCloseMemoryTrimMs == deadline + 2500ULL);
    CHECK(!TrimMemoryAfterCloseIfDue(deadline + 2499ULL) && uuTrimLogs == 0);
    CHECK(TrimMemoryAfterCloseIfDue(deadline + 2500ULL) && uuTrimLogs == 1 && state.gcCollectCalls == 2);
    CHECK(nextCloseMemoryTrimMs == 0);
    CHECK(!TrimMemoryAfterCloseIfDue(deadline + 5000ULL) && uuTrimLogs == 1);
    CHECK(!PurgeUnusedAssetsIfDue(deadline + 10000) && state.unloadUnusedCalls == 1);
    // Closing a view postpones periodic cleanup by ten minutes.
    CHECK(!PurgeUnusedAssetsPeriodicallyIfDue(deadline + 599'999) && state.unloadUnusedCalls == 1);
    state.ues[1].tu.staging.mapId = 3001;
    CHECK(!PurgeUnusedAssetsPeriodicallyIfDue(deadline + 600'000) && state.unloadUnusedCalls == 1);
    state.ues[1].tu.staging.mapId = 0;
    bootstraps[2].stateObj = BootstrapState::Composing;
    CHECK(!PurgeUnusedAssetsPeriodicallyIfDue(deadline + 615'000) && state.unloadUnusedCalls == 1);
    bootstraps[2].stateObj = BootstrapState::Available;
    CHECK(PurgeUnusedAssetsPeriodicallyIfDue(deadline + 630'000)
          && state.unloadUnusedCalls == 2 && uuPeriodicUnloadLogs == 1);
    CHECK(!PurgeUnusedAssetsPeriodicallyIfDue(deadline + 630'000 + 599'999)
          && state.unloadUnusedCalls == 2);
    CHECK(state.displayedMapReads == 0);
    nextPeriodicAssetCleanupMs = 0;
    sessionRenders[0].mapOwner = closedHandle0;
    sessionRenders[2].mapOwner = closedHandle2;
    sessionRenders[3].mapOwner = closedHandle3;

    // Without staging metadata, protect both current and previous maps.
    state.releasedCalls.clear();
    state.ues[0] = {{2000, {0}}, {2000}};
    state.ues[1] = {{2000, {0}}, {2000}};
    mapApi.tuStagingTtField = nullptr;
    state.d0Dict.entries = {{1, &s1001}, {1, &s2000}};
    HandleUuReleaseBundle(0, nullptr, nullptr);
    CHECK(state.releasedCalls.size() == 1 && state.releasedCalls[0] == std::make_pair(0, std::int64_t{1001}));

    for (int s = 0; s < 4; ++s) {
        viewApi.release(sessionRenders[s].mapOwner);
        sessionRenders[s].mapOwner = savedOwners[s];
    }
    CHECK(state.liveHandles == 0);
    for (auto* h : state.handles) delete h;
    deferredUuMaps.clear();
    totalDeferredUuReleased = 0;
    totalPreloadD0UuReleased = 0;
    preloadUuPurgeObserved = false;
    deferredUuPurgeObserved = false;
    selectiveUuPurgeObserved = false;
    acceptUuLogs = false;
    uePreloadingSession = savedPreload;
    api = savedApi;
    viewApi = savedViewApi;
    pointerApi = savedPointerApi;
    worldApi = savedWorldApi;
    mapApi = savedMapApi;
    il2cppStringChars = savedIl2cppChars;
    mapApiReady = savedMapReady;
    worldApiReady = savedWorldReady;
    worlds[1].created = savedWorld1;
    sim = nullptr;
}

void VerifyCleanup() {
    mainThread = GetCurrentThreadId();
    viewApi.release = [](void* item) {
        CHECK(item);
        auto& releases = *static_cast<int*>(item);
        CHECK(++releases == 1);
    };
    // The renderer has been torn down. Cleanup must not call any scene API.
    CHECK(!mapApiReady && !worldApiReady);
    for (int cycle = 0; cycle < 128; ++cycle) {
        std::array<int, 3> released{};
        deferredAnimatedAssets = {{&released[0], nullptr, nullptr, 1}, {}};
        deferredUuMaps = {{1, 42, &released[1], 0}, {}};
        deferredMapTextures = {{&released[2], nullptr, nullptr, false, 42}, {}};
        liveAnimatedAssets = {&released[0]};
        animatedAssetsCacheFrame = animatedAssetsPurgeFrame = 10;
        std::thread background([] { ReleaseDeferredAssetCaches(true); });
        background.join();
        ReleaseDeferredAssetCaches(false);
        for (int count : released) CHECK(count == 0);
        CHECK(deferredAnimatedAssets.size() == 2 && deferredUuMaps.size() == 2 && deferredMapTextures.size() == 2);
        ReleaseDeferredAssetCaches(true);
        ReleaseDeferredAssetCaches(true);
        for (int count : released) CHECK(count == 1);
        CHECK(deferredAnimatedAssets.empty() && deferredUuMaps.empty() && deferredMapTextures.empty());
        CHECK(liveAnimatedAssets.empty() && animatedAssetsCacheFrame == -1 && animatedAssetsPurgeFrame == -1);
        CHECK(!deferredAnimatedAssets.capacity() && !deferredUuMaps.capacity());
        CHECK(!deferredMapTextures.capacity() && !liveAnimatedAssets.capacity());
    }
}

void VerifyReport(bool enabled) {
    CHECK(SetEnvironmentVariableW(TestVariable, enabled ? L"1" : L"0"));
    if (enabled) {
        const auto name = L"performance-test-" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        file = CreateFileW(name.c_str(), GENERIC_WRITE | GENERIC_READ, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        CHECK(file != INVALID_HANDLE_VALUE);
    }
    InitializePerf();
    InitializePerf();
    CHECK(opens == (enabled ? 1 : 0) && notices == opens);
    BeginPerfFrame('B', 5, 2, 120, 1);
    if (!enabled) {
        ShutdownPerf();
        CHECK(!opens && !notices);
        return;
    }
    worlds[1].created = worlds[3].created = true;
    worlds[1].lastSecondaryRoots = 11;
    worlds[2].lastSecondaryRoots = 99;
    worlds[3].lastSecondaryRoots = 6;
    deferredMapTextures.resize(3);
    totalDeferredTexReleased = 4;
    CHECK(skinActivityEnabled);
    skinActivity.immediate = 12;
    CountCombatEvent(CombatEvent::Placement);
    CountCombatEvent(CombatEvent::SpellEffect);
    CountCombatEvent(CombatEvent::SpellEffect);
    CountCombatEvent(CombatEvent::FactoryRepair);
    CountSequencerRoute(1, 1);
    CountSequencerRoute(2, 1);
    CountSequencerRoute(0, 2);
    CountSequencerRoute(UNKNOWN_SESSION, 0);
    RecordD3D12RenderThreadPerf(100, 25);
    RecordD3D12SkipPerf(true);
    RecordD3D12SkipPerf(false);
    const auto outer = PerfClock();
    const auto inner = PerfClock();
    std::thread worker([outer] {
        CountCombatEvent(CombatEvent::UnresolvedPlacement);
        CountSequencerRoute(1, 2);
        AddPerfSection(PerfSection::UiLoad, outer);
        BeginPerfFrame('C', 9, 9, 60, 0);
    });
    worker.join();
    // Exercise the real five-second timer without asserting machine-specific CPU or FPS values.
    Sleep(5100);
    AddPerfSection(PerfSection::EntPop, inner);
    AddPerfSection(PerfSection::EntPop, outer);
    BeginPerfFrame('B', 5, 2, 120, 1);
    CHECK(TakeSkinActivity().immediate == 0);
    ShutdownPerf();
    CHECK(!skinActivityEnabled);
    ShutdownPerf();
    BeginPerfFrame('C', 9, 9, 60, 0);
    CHECK(SetFilePointerEx(file, {}, nullptr, FILE_BEGIN));
    std::array<char, 8192> bytes{};
    DWORD read{};
    CHECK(ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr));
    CHECK(read > 0 && read < bytes.size());
    CHECK(CloseHandle(file));
    const std::string_view text(bytes.data(), read);
    for (const char* marker : {"PERF_INIT ", "fixture_revision", "PERF_SPIKE wins=5 focus=B ",
                               "PERF_WIN wins=5 vis=2 focus=B trames=1 ", "target=120 vsync=1 RAM_MB(",
                               "D3D12_RT(n=1 skip=2 ", "gpu_busy=1 ", "SKINS immediate=12 queued=0 ",
                               "SEQUENCER matched=2 host_fallback=1 unknown=1 changed_view=1",
                               "COMBAT placement=1 unresolved_placement=0 spell_effects=2 factory_repairs=1 host_from_view=1",
                               "MEM_DIAG ", "d0freed=0)", "excess=0)",
                               "tex=(def=3 freed=4) roots=17",
                               "MEM_HEAP addr=(res2h=-1 opCache=-1 instOps=-1 scenes=-1 defCb=-1) ent_wait=0 static=(n=0 sum=0 top=) resTypes="}) {
        const auto first = text.find(marker);
        CHECK(first != text.npos && first == text.rfind(marker));
    }
    CHECK(text.find("focus=C") == text.npos);
    const auto spike = text.substr(text.find("PERF_SPIKE "));
    const auto durationMs = std::stod(std::string(spike.substr(spike.find(" dt=") + 4)));
    const auto populationUs = std::stod(std::string(spike.substr(spike.find("ent_pop=") + 8)));
    CHECK(durationMs > 5000 && populationUs > 5000000 && populationUs <= durationMs * 1000 + 10);
    CHECK(spike.find("ui_load=0us") != spike.npos);
    CHECK(spike.find("pre_frame=0us present=0us wait_ms=") != spike.npos);
    CHECK(spike.find("thread_cpu_ms=") != spike.npos && spike.find("gc_used_mb=-1.0 limited=0") != spike.npos);
    CHECK(spike.find("vis_before=2 vis_after=2 report_us=0") != spike.npos);
    CHECK(text.find("private_ws_mb=") != text.npos && text.find("handles=") != text.npos);
    CHECK(text.find("omitted_spikes=0 limited_frames=0") != text.npos);
    for (auto owner : {"animation", "map", "texture"}) {
        const auto token = std::string("RETENTION owner=") + owner + " t_s=";
        CHECK(text.find(token) != text.npos && text.find(token) == text.rfind(token));
    }
    CHECK(text.find("entries=3 units=3") != text.npos);
    CHECK(text.find("ids=1:0:0:1,2:0:0:1,3:0:0:1") != text.npos);
    for (std::size_t start = 0; start < text.size();) {
        const auto end = text.find("\r\n", start);
        CHECK(end != text.npos && text.substr(start, end - start).find(" utc=") != text.npos);
        start = end + 2;
    }
}
} // namespace

namespace shared_engine {
const HostConfig& GetHostConfig() {
    static const HostConfig config = [] {
        HostConfig result{};
        result.perfTelemetryEnvVarW = TestVariable;
        result.perfOptInByDefault = true;
        result.openProcessLog = OpenFixture;
        result.timestampLogEvents = true;
        return result;
    }();
    return config;
}
void Log(const char* line) {
    const std::string_view text(line);
    if (acceptMhyLogs && text == "world=live_anim_asset_protected") {
        ++mhyProtectedLogs;
        return;
    }
    if (acceptMhyLogs && text == "world=deferred_anim_purge_active") {
        ++mhyPurgeLogs;
        return;
    }
    if (acceptUuLogs && text == "world=preload_map_purge_active") {
        ++uuPreloadLogs;
        return;
    }
    if (acceptUuLogs && text == "world=deferred_map_purge_active") {
        ++uuDeferredLogs;
        return;
    }
    if (acceptUuLogs && text == "world=deferred_map_texture_purge_active") return;
    if (acceptUuLogs && text == "world=selective_map_purge_active") {
        ++uuSelectiveLogs;
        return;
    }
    if (acceptUuLogs && text == "session=unload_unused_assets") {
        ++uuUnloadLogs;
        return;
    }
    if (acceptUuLogs && text == "world=periodic_unload_unused_assets") {
        ++uuPeriodicUnloadLogs;
        return;
    }
    if (acceptUuLogs && text == "session=memory_trimmed") {
        ++uuTrimLogs;
        return;
    }
    CHECK(text == "perf=enabled");
    ++notices;
}
// No scene or UI services exist after teardown. Any access is a test failure.
[[noreturn]] void UnexpectedSceneAccess() {
    std::cerr << "Unexpected scene access during offline cleanup or reporting\n";
    std::exit(EXIT_FAILURE);
}
bool IsSceneAvailable(UnityScene) { UnexpectedSceneAccess(); }
bool ReadSceneRoots(UnityScene, void**&, std::uint32_t&) { UnexpectedSceneAccess(); }
void AttachMapRoot(int, void*) { UnexpectedSceneAccess(); }
int SessionFromVisualBus(void*) { UnexpectedSceneAccess(); }
PreviousVisualContext EnterVisualContext(int, SwitchOrigin) { UnexpectedSceneAccess(); }
void LeaveVisualContext(const PreviousVisualContext&) { UnexpectedSceneAccess(); }
int SessionFromPanel(void*) { UnexpectedSceneAccess(); }
int SessionFromScene(UnityScene) { UnexpectedSceneAccess(); }
void ApplyLayerToHierarchy(void*, int, unsigned*, unsigned*, bool) { UnexpectedSceneAccess(); }
} // namespace shared_engine

int main(int argc, char** argv) {
    shared_engine::verboseLogging.store(true);
    if (argc == 1) {
        VerifyTopManagedCollections();
        VerifyRetention();
        VerifyDeferredQueue();
        VerifyAnimationReferenceBalance();
        VerifyPreloadMapCacheRelease();
        VerifyCleanup();
    }
    else {
        CHECK(argc == 2);
        const std::string_view mode = argv[1];
        CHECK(mode == "--report" || mode == "--disabled");
        VerifyReport(mode == "--report");
    }
}
