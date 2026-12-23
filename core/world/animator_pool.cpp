#include "world/animator_pool.h"
#ifdef SHARED_PROFILE_BUILD
#include "runtime/perf_telemetry.h"
#include "world/loop_observer.h"
#endif
#include "runtime/runtime_state.h"
#include "presentation/view_state.h"
#include "sessions/layer_state.h"
#include "world/world_state.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

namespace {

constexpr int IL2CPP_FIELD_ATTR_STATIC = 0x10;
constexpr int IL2CPP_FIELD_ATTR_LITERAL = 0x40;

struct BufferRequestIl2Cpp {
    void* target;
    void* animation;
    std::int32_t id;
    std::int32_t pad;
};
static_assert(sizeof(BufferRequestIl2Cpp) == 24);

struct ApiPoolAnimator2D {
    const char* (*imageGetName)(const void*);
    size_t (*imageGetClassCount)(const void*);
    void* (*imageGetClass)(const void*, size_t);
    void* (*classGetFields)(void*, void**);
    int (*fieldGetFlags)(const void*);
    const void* (*fieldGetType)(const void*);
    size_t (*fieldGetOffset)(void*);
    void (*fieldStaticGetValue)(void*, void*);
    void (*fieldSetValue)(void*, void*, void*);
    void* (*classGetStaticFieldData)(void*);
    bool (*classIsValueType)(const void*);
    std::int32_t (*classValueSize)(void*, std::uint32_t*);
    std::uint32_t (*arrayLength)(void*);
    std::uint32_t (*arrayHeaderSize)();
    void* (*threadAttach)(void*);
    void (*threadDetach)(void*);

    void* managerClass;
    void* threadField;
    void* ctsField;
    void* queueField;
    void* spinLockField;
    size_t offsetSpinLock;

    void* queueArrayField;
    void* queueHeadField;
    void* queueSizeField;
    void* queueVersionField;
    std::uint32_t arrayHeaderBytes;

    bool (*threadAlive)(void*, const void*);
    bool (*ctsCancelled)(void*, const void*);
    void (*spinLockEnter)(void*, bool*, const void*);
    void (*spinLockExit)(void*, bool, const void*);
    void (*computeBuffer)(void*, std::int32_t, void*, const void*);
};

struct Animator2DPacingApi {
    const char* (*fieldGetName)(const void*);
    bool (*classIsSubclassOf)(void*, void*, bool);
    float (*timeGetTime)(const void*);

    void* animator2DClass;
    void* animator2DRendererClass;
    void* animatorsListField;

    size_t offListItems;
    size_t offListSize;

    size_t offDefFrameRate;
    size_t offAnimInstance;
    size_t offInstanceFrameCount;

    size_t offRendererBufferState;
    size_t offRendererStoredFrame;

    size_t offAnimDefinition;
    size_t offAnimRenderer;
    size_t offAnimInitialized;
    size_t offAnimForceRefresh;
    size_t offAnimPaused;
    size_t offAnimCurrentFrame;
    size_t offAnimCurrent;
    size_t offAnimLastFrameTime;
    size_t offAnimPending;
    size_t offAnimLoop;
    size_t offAnimFreezeAtZero;
    size_t offAnimActive;
    size_t offAnimSuspended;
};

struct ElasticAnimatorWorker {
    unsigned index;
    int sleepThreshold;
    HANDLE thread;
    HANDLE eventWake;
    HANDLE stopEvent;
    void* ctsInitial;
    std::atomic<bool> isActiveFlag{false};
};

ApiPoolAnimator2D apiPoolAnimator{};
Animator2DPacingApi apiPacingAnimator{};
bool animatorPoolApiReady = false;
bool animatorPacingApiReady = false;
bool loggedPacing = false;
#ifdef SHARED_PROFILE_BUILD
bool observeOnly = false;
#endif
void* lastAnimatorCts = nullptr;
std::uint64_t lastStartCheckMs = 0;
unsigned elasticWorkerCount = 0;
bool stoppingWorkers = false;
bool loggedDelayedWorkerStop = false;
HANDLE workersStopEvent = nullptr;
std::array<ElasticAnimatorWorker, MaxOverrideAnimatorWorkers> elasticWorkers{};

bool IsAnimatorPacingDisabledByEnv() {
    char buf[16]{};
    const DWORD n = GetEnvironmentVariableA("SHARED_ANIMATOR2D_PACING", buf, sizeof(buf));
    return n == 1 && buf[0] == '0';
}

template <typename T>
T ReadFieldRaw(const void* obj, size_t offset) noexcept {
    T value{};
    std::memcpy(&value, static_cast<const std::uint8_t*>(obj) + offset, sizeof(T));
    return value;
}

template <typename T>
void WriteFieldRaw(void* obj, size_t offset, T value) noexcept {
    std::memcpy(static_cast<std::uint8_t*>(obj) + offset, &value, sizeof(T));
}

bool IsGenericListClass(void* klass) {
    if (!klass) return false;
    const char* name = api.classGetName(klass);
    return name && std::strncmp(name, "List`1", 6) == 0;
}

bool IsBackingField(const char* name) {
    return name && std::strstr(name, "k__BackingField") != nullptr;
}

std::optional<unsigned> ReadAnimatorWorkerOverride() {
    char buf[32]{};
    const DWORD n = GetEnvironmentVariableA("SHARED_ANIMATOR2D_WORKERS", buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return std::nullopt;
    char* end = nullptr;
    const unsigned long val = std::strtoul(buf, &end, 10);
    if (!end || end == buf || *end != '\0') return std::nullopt;
    return static_cast<unsigned>(val);
}

unsigned LogicalCoreCount() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors > 0 ? static_cast<unsigned>(info.dwNumberOfProcessors) : 1u;
}

bool IsGenericQueueClass(void* klass) {
    if (!klass) return false;
    const char* name = api.classGetName(klass);
    return name && std::strncmp(name, "Queue`1", 7) == 0;
}

void NameCurrentThread(unsigned indexUnBase) {
    using FnSetThreadDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32) return;
    FnSetThreadDescription setDesc = nullptr;
    if (!Resolve(k32, "SetThreadDescription", setDesc) || !setDesc) return;
    wchar_t nameStr[48]{};
    _snwprintf_s(nameStr, sizeof(nameStr) / sizeof(nameStr[0]), _TRUNCATE, L"SharedAnimator2D Worker %u", indexUnBase);
    setDesc(GetCurrentThread(), nameStr);
}

std::int32_t ReadBufferQueueSize(void* queue) {
    if (!queue || !apiPoolAnimator.queueSizeField) return 0;
    std::int32_t size = 0;
    api.fieldGetValue(queue, apiPoolAnimator.queueSizeField, &size);
    return size;
}

bool PopBufferUnderSpinLock(void* queue, void* spinLockPtr, int sleepThreshold, BufferRequestIl2Cpp& outReq) {
    outReq = {};
    bool lockTaken = false;
    bool hasItem = false;
    __try {
        apiPoolAnimator.spinLockEnter(spinLockPtr, &lockTaken, nullptr);
        std::int32_t size = 0;
        api.fieldGetValue(queue, apiPoolAnimator.queueSizeField, &size);
        if (size > sleepThreshold) {
            void* arr = nullptr;
            api.fieldGetValue(queue, apiPoolAnimator.queueArrayField, &arr);
            std::int32_t head = 0;
            api.fieldGetValue(queue, apiPoolAnimator.queueHeadField, &head);
            const std::uint32_t cap = arr ? apiPoolAnimator.arrayLength(arr) : 0;
            if (arr && cap > 0 && head >= 0 && static_cast<std::uint32_t>(head) < cap) {
                auto* elem = reinterpret_cast<BufferRequestIl2Cpp*>(
                    static_cast<std::uint8_t*>(arr) + apiPoolAnimator.arrayHeaderBytes
                    + static_cast<std::size_t>(head) * sizeof(BufferRequestIl2Cpp));
                outReq = *elem;
                *elem = {};
                std::int32_t nextHead = head + 1;
                if (static_cast<std::uint32_t>(nextHead) >= cap) nextHead = 0;
                --size;
                std::int32_t version = 0;
                api.fieldGetValue(queue, apiPoolAnimator.queueVersionField, &version);
                ++version;
                apiPoolAnimator.fieldSetValue(queue, apiPoolAnimator.queueHeadField, &nextHead);
                apiPoolAnimator.fieldSetValue(queue, apiPoolAnimator.queueSizeField, &size);
                apiPoolAnimator.fieldSetValue(queue, apiPoolAnimator.queueVersionField, &version);
                hasItem = true;
            }
        }
    } __finally {
        if (lockTaken) {
            apiPoolAnimator.spinLockExit(spinLockPtr, false, nullptr);
        }
    }
    return hasItem;
}

void ExecuteBufferSafe(const BufferRequestIl2Cpp& req) {
    if (!req.target) return;
    __try {
        apiPoolAnimator.computeBuffer(req.target, req.id, req.animation, nullptr);
#ifdef SHARED_PROFILE_BUILD
        CountAnimatorBuffer(true);
#endif
    } __except (EXCEPTION_EXECUTE_HANDLER) {
#ifdef SHARED_PROFILE_BUILD
        CountAnimatorBuffer(false);
#endif
    }
}

bool IsCtsActive(void* expectedCts) {
    if (!expectedCts || !apiPoolAnimator.ctsField) return false;
    void* currentCts = nullptr;
    apiPoolAnimator.fieldStaticGetValue(apiPoolAnimator.ctsField, &currentCts);
    if (!currentCts || currentCts != expectedCts) return false;
    return !apiPoolAnimator.ctsCancelled(currentCts, nullptr);
}

DWORD WINAPI ElasticAnimatorWorkerLoop(LPVOID param) {
    auto* worker = static_cast<ElasticAnimatorWorker*>(param);
    NameCurrentThread(worker->index + 1u);
    void* domain = api.domainGet();
    if (!domain) return 0;
    void* il2cppThread = apiPoolAnimator.threadAttach(domain);
    if (!il2cppThread) return 0;

    void* const ctsInitial = worker->ctsInitial;
    HANDLE const stopEvent = worker->stopEvent;
    HANDLE waits[2]{stopEvent, worker->eventWake};
    for (;;) {
        const DWORD r = WaitForMultipleObjects(2, waits, FALSE, 2000);
        if (r == WAIT_OBJECT_0 || r == WAIT_FAILED) break;
        if (!IsCtsActive(ctsInitial)) break;
        if (r == WAIT_TIMEOUT) continue;

        worker->isActiveFlag.store(true, std::memory_order_release);
        for (;;) {
            if (WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) break;
            if (!IsCtsActive(ctsInitial)) break;
            void* queue = nullptr;
            apiPoolAnimator.fieldStaticGetValue(apiPoolAnimator.queueField, &queue);
            if (!queue) break;
            if (ReadBufferQueueSize(queue) <= worker->sleepThreshold) break;
            auto* staticData = static_cast<std::uint8_t*>(
                apiPoolAnimator.classGetStaticFieldData(apiPoolAnimator.managerClass));
            if (!staticData) break;
            void* spinLockPtr = staticData + apiPoolAnimator.offsetSpinLock;

            BufferRequestIl2Cpp req{};
            if (!PopBufferUnderSpinLock(queue, spinLockPtr, worker->sleepThreshold, req)) break;
            ExecuteBufferSafe(req);
            req = {};
        }
        worker->isActiveFlag.store(false, std::memory_order_release);
    }

    worker->isActiveFlag.store(false, std::memory_order_release);
    apiPoolAnimator.threadDetach(il2cppThread);
    return 0;
}

bool StopElasticWorkers(DWORD timeoutTotalMs = 2000) {
    if (elasticWorkerCount == 0 && !workersStopEvent) {
        stoppingWorkers = false;
        loggedDelayedWorkerStop = false;
        return true;
    }
    stoppingWorkers = true;
    if (workersStopEvent) SetEvent(workersStopEvent);

    const ULONGLONG startMs = timeoutTotalMs > 0 ? GetTickCount64() : 0;
    unsigned liveCount = 0;
    for (unsigned i = 0; i < elasticWorkerCount; ++i) {
        auto& w = elasticWorkers[i];
        if (w.thread) {
            DWORD waitMs = 0;
            if (timeoutTotalMs > 0) {
                const ULONGLONG elapsedUs = GetTickCount64() - startMs;
                waitMs = elapsedUs < timeoutTotalMs ? static_cast<DWORD>(timeoutTotalMs - elapsedUs) : 0;
            }
            if (WaitForSingleObject(w.thread, waitMs) != WAIT_OBJECT_0) {
                // Keep thread, wake event and stop event alive until this worker exits.
                ++liveCount;
                continue;
            }
            CloseHandle(w.thread);
            w.thread = nullptr;
        }
        if (w.eventWake) {
            CloseHandle(w.eventWake);
            w.eventWake = nullptr;
        }
        w.stopEvent = nullptr;
        w.ctsInitial = nullptr;
        w.isActiveFlag.store(false, std::memory_order_release);
    }
    if (liveCount > 0) {
        if (!loggedDelayedWorkerStop) {
            loggedDelayedWorkerStop = true;
            Log("animator2d_pool=shutdown_pending");
        }
        return false;
    }
    if (workersStopEvent) {
        CloseHandle(workersStopEvent);
        workersStopEvent = nullptr;
    }
    elasticWorkerCount = 0;
    stoppingWorkers = false;
    loggedDelayedWorkerStop = false;
    return true;
}

bool StartElasticWorkers(void* cts, unsigned maxExtra, unsigned coreCount, DWORD stopTimeoutMs = 2000) {
    if (!StopElasticWorkers(stopTimeoutMs)) {
        return false;
    }
    lastAnimatorCts = cts;
    if (maxExtra == 0) return true;

    workersStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!workersStopEvent) return false;

    unsigned startedCount = 0;
    for (unsigned i = 0; i < maxExtra; ++i) {
        auto& w = elasticWorkers[i];
        w.index = i;
        w.sleepThreshold = AnimatorWorkerSleepThreshold(i);
        w.stopEvent = workersStopEvent;
        w.ctsInitial = cts;
        w.isActiveFlag.store(false, std::memory_order_release);
        w.eventWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!w.eventWake) {
            w.stopEvent = nullptr;
            w.ctsInitial = nullptr;
            break;
        }
        w.thread = CreateThread(nullptr, 0, &ElasticAnimatorWorkerLoop, &w, 0, nullptr);
        if (!w.thread) {
            CloseHandle(w.eventWake);
            w.eventWake = nullptr;
            w.stopEvent = nullptr;
            w.ctsInitial = nullptr;
            break;
        }
        ++startedCount;
    }
    elasticWorkerCount = startedCount;
    if (startedCount == 0) {
        StopElasticWorkers(0);
        return false;
    }
    char msg[128]{};
    _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                "animator2d_pool=active max_extra=%u total_max=%u cores=%u",
                startedCount, startedCount + 1u, coreCount);
    Log(msg);
    return true;
}

const void* FindComputeBufferMethod(void* animatorClass, void* int32Class, void* animDataClass) {
    if (!animatorClass || !int32Class || !animDataClass) return nullptr;
    const void* foundObj = nullptr;
    void* iter = nullptr;
    while (const void* m = viewApi.methods(animatorClass, &iter)) {
        if (viewApi.paramCount(m) != 2) continue;
        if (viewApi.classFromType(viewApi.parameter(m, 0)) == int32Class
            && viewApi.classFromType(viewApi.parameter(m, 1)) == animDataClass) {
            if (foundObj) return nullptr; // Reject ambiguous structural matches.
            foundObj = m;
        }
    }
    return foundObj;
}

bool BindAnimator2DPacing(HMODULE gameModule, void* managerClass, void* animatorClass, void* int32Class) {
    apiPacingAnimator = {};
    animatorPacingApiReady = false;
    loggedPacing = false;

#ifdef SHARED_PROFILE_BUILD
    // Keep the same measurements for a control run with pacing writes disabled.
    observeOnly = IsAnimatorPacingDisabledByEnv();
#else
    if (IsAnimatorPacingDisabledByEnv()) {
        Log("animator2d_pacing=disabled");
        return false;
    }
#endif

    if (!Resolve(gameModule, "il2cpp_field_get_name", apiPacingAnimator.fieldGetName)
        || !Resolve(gameModule, "il2cpp_class_is_subclass_of", apiPacingAnimator.classIsSubclassOf)) {
        return false;
    }

    void* timeClass = FindClass("UnityEngine", "Time");
    void* defClass = FindClass("Ankama.Animations", "AnimatedObjectDefinition");
    void* animationClass = FindClass("Ankama.Animations", "Animation");
    void* rendererClass = FindClass("Ankama.Animations.Rendering", "Animator2DRenderer");
    void* iRendererClass = FindClass("Ankama.Animations.Rendering", "IAnimator2DRenderer");
    void* booleanClass = FindClass("System", "Boolean");
    void* singleClass = FindClass("System", "Single");
    void* uint16Class = FindClass("System", "UInt16");
    if (!timeClass || !defClass || !animationClass || !rendererClass || !iRendererClass
        || !booleanClass || !singleClass || !uint16Class) {
        return false;
    }
    if (!BindMethod(timeClass, "get_time", 0, apiPacingAnimator.timeGetTime)) {
        return false;
    }

    // Bind non-obfuscated fields on AnimatedObjectDefinition, Animation, Animator2DRenderer.
    void* fDefFrameRate = api.classGetFieldFromName(defClass, "defaultFrameRate");
    void* fAnimInstance = api.classGetFieldFromName(animationClass, "instance");
    void* fAnimDef = api.classGetFieldFromName(animatorClass, "definition");
    void* fBufState = api.classGetFieldFromName(rendererClass, "m_bufferState");
    void* fStoredFrame = api.classGetFieldFromName(rendererClass, "m_storedFrameIndex");
    if (!fDefFrameRate || !fAnimInstance || !fAnimDef || !fBufState || !fStoredFrame) {
        return false;
    }

    // First UInt16 instance field on Animation.instance holds the animation frame count.
    void* instanceClass = viewApi.classFromType(apiPoolAnimator.fieldGetType(fAnimInstance));
    if (!instanceClass) return false;
    bool hasFrameCount = false;
    size_t offFrameCount = 0;
    {
        void* iter = nullptr;
        while (void* field = apiPoolAnimator.classGetFields(instanceClass, &iter)) {
            const int flags = apiPoolAnimator.fieldGetFlags(field);
            if ((flags & IL2CPP_FIELD_ATTR_STATIC) != 0) continue;
            void* fclass = viewApi.classFromType(apiPoolAnimator.fieldGetType(field));
            if (fclass != uint16Class) continue;
            const size_t off = apiPoolAnimator.fieldGetOffset(field);
            if (!hasFrameCount || off < offFrameCount) {
                offFrameCount = off;
                hasFrameCount = true;
            }
        }
    }
    if (!hasFrameCount) return false;

    // Locate the master active-animator List<Animator2D> on the manager (the lower-offset of the two static lists).
    void* masterListField = nullptr;
    void* masterListClass = nullptr;
    size_t masterListOffset = 0;
    unsigned listCount = 0;
    {
        void* iter = nullptr;
        while (void* field = apiPoolAnimator.classGetFields(managerClass, &iter)) {
            const int flags = apiPoolAnimator.fieldGetFlags(field);
            if ((flags & IL2CPP_FIELD_ATTR_STATIC) == 0 || (flags & IL2CPP_FIELD_ATTR_LITERAL) != 0) continue;
            void* fclass = viewApi.classFromType(apiPoolAnimator.fieldGetType(field));
            if (!IsGenericListClass(fclass)) continue;
            const size_t off = apiPoolAnimator.fieldGetOffset(field);
            ++listCount;
            if (!masterListField || off < masterListOffset) {
                masterListField = field;
                masterListClass = fclass;
                masterListOffset = off;
            }
        }
    }
    if (listCount != 2 || !masterListField || !masterListClass) return false;
    void* fListItems = api.classGetFieldFromName(masterListClass, "_items");
    void* fListSize = api.classGetFieldFromName(masterListClass, "_size");
    if (!fListItems || !fListSize) return false;

    // Structurally identify the Animator2D runtime state fields (reject ambiguous matches).
    struct FieldInfo {
        size_t offset;
        const char* name;
        void* klass;
    };
    std::vector<FieldInfo> fields;
    {
        void* iter = nullptr;
        while (void* field = apiPoolAnimator.classGetFields(animatorClass, &iter)) {
            const int flags = apiPoolAnimator.fieldGetFlags(field);
            if ((flags & IL2CPP_FIELD_ATTR_STATIC) != 0) continue;
            const void* ftype = apiPoolAnimator.fieldGetType(field);
            void* fclass = ftype ? viewApi.classFromType(ftype) : nullptr;
            const char* fname = apiPacingAnimator.fieldGetName(field);
            fields.push_back({apiPoolAnimator.fieldGetOffset(field), fname ? fname : "", fclass});
        }
    }
    std::sort(fields.begin(), fields.end(),
              [](const FieldInfo& a, const FieldInfo& b) { return a.offset < b.offset; });

    size_t offRenderer = 0;
    unsigned nRenderer = 0;
    for (const auto& f : fields) {
        if (f.klass == iRendererClass) {
            offRenderer = f.offset;
            ++nRenderer;
        }
    }
    if (nRenderer != 1) return false;

    size_t offBool5 = 0;
    unsigned nBool5 = 0;
    for (size_t i = 0; i + 5 <= fields.size(); ++i) {
        bool ok = true;
        for (size_t k = 0; k < 5; ++k) {
            if (fields[i + k].klass != booleanClass || fields[i + k].offset != fields[i].offset + k) {
                ok = false;
                break;
            }
        }
        if (ok) {
            offBool5 = fields[i].offset;
            ++nBool5;
        }
    }
    if (nBool5 != 1) return false;

    size_t offCurrentFrame = 0;
    size_t offCurrentAnim = 0;
    size_t offLastFrameTime = 0;
    size_t offPendingAnim = 0;
    unsigned nAnimPair = 0;
    for (size_t i = 2; i + 2 < fields.size(); ++i) {
        if (fields[i].klass == animationClass
            && fields[i + 1].klass == singleClass
            && fields[i + 2].klass == animationClass
            && fields[i - 2].klass == int32Class) {
            offCurrentFrame = fields[i - 2].offset;
            offCurrentAnim = fields[i].offset;
            offLastFrameTime = fields[i + 1].offset;
            offPendingAnim = fields[i + 2].offset;
            ++nAnimPair;
        }
    }
    if (nAnimPair != 1) return false;

    size_t offBool4 = 0;
    unsigned nBool4 = 0;
    for (size_t i = 0; i + 5 < fields.size(); ++i) {
        bool ok = true;
        for (size_t k = 0; k < 4; ++k) {
            if (fields[i + k].klass != booleanClass
                || fields[i + k].offset != fields[i].offset + k
                || !IsBackingField(fields[i + k].name)) {
                ok = false;
                break;
            }
        }
        if (ok && fields[i + 4].klass == singleClass
            && fields[i + 5].klass == singleClass
            && std::strcmp(fields[i + 5].name, "filtersQuality") == 0) {
            offBool4 = fields[i].offset;
            ++nBool4;
        }
    }
    if (nBool4 != 1) return false;

    apiPacingAnimator.animator2DClass = animatorClass;
    apiPacingAnimator.animator2DRendererClass = rendererClass;
    apiPacingAnimator.animatorsListField = masterListField;
    apiPacingAnimator.offListItems = apiPoolAnimator.fieldGetOffset(fListItems);
    apiPacingAnimator.offListSize = apiPoolAnimator.fieldGetOffset(fListSize);
    apiPacingAnimator.offDefFrameRate = apiPoolAnimator.fieldGetOffset(fDefFrameRate);
    apiPacingAnimator.offAnimInstance = apiPoolAnimator.fieldGetOffset(fAnimInstance);
    apiPacingAnimator.offInstanceFrameCount = offFrameCount;
    apiPacingAnimator.offRendererBufferState = apiPoolAnimator.fieldGetOffset(fBufState);
    apiPacingAnimator.offRendererStoredFrame = apiPoolAnimator.fieldGetOffset(fStoredFrame);
    apiPacingAnimator.offAnimDefinition = apiPoolAnimator.fieldGetOffset(fAnimDef);
    apiPacingAnimator.offAnimRenderer = offRenderer;
    apiPacingAnimator.offAnimInitialized = offBool5 + 1;
    apiPacingAnimator.offAnimForceRefresh = offBool5 + 2;
    apiPacingAnimator.offAnimPaused = offBool5 + 3;
    apiPacingAnimator.offAnimCurrentFrame = offCurrentFrame;
    apiPacingAnimator.offAnimCurrent = offCurrentAnim;
    apiPacingAnimator.offAnimLastFrameTime = offLastFrameTime;
    apiPacingAnimator.offAnimPending = offPendingAnim;
    apiPacingAnimator.offAnimLoop = offBool4;
    apiPacingAnimator.offAnimFreezeAtZero = offBool4 + 1;
    apiPacingAnimator.offAnimActive = offBool4 + 2;
    apiPacingAnimator.offAnimSuspended = offBool4 + 3;
    animatorPacingApiReady = true;
    return true;
}

} // namespace

bool BindAnimator2DPoolApi(void* rawGame) {
    auto gameModule = static_cast<HMODULE>(rawGame);
    apiPoolAnimator = {};
    apiPacingAnimator = {};
    animatorPoolApiReady = false;
    animatorPacingApiReady = false;
    loggedPacing = false;
    lastAnimatorCts = nullptr;
    lastStartCheckMs = 0;

    if (!gameModule || !viewApi.classFromType || !viewApi.methods || !viewApi.methodName
        || !viewApi.paramCount || !viewApi.parameter) {
        return false;
    }
    if (!Resolve(gameModule, "il2cpp_image_get_name", apiPoolAnimator.imageGetName)
        || !Resolve(gameModule, "il2cpp_image_get_class_count", apiPoolAnimator.imageGetClassCount)
        || !Resolve(gameModule, "il2cpp_image_get_class", apiPoolAnimator.imageGetClass)
        || !Resolve(gameModule, "il2cpp_class_get_fields", apiPoolAnimator.classGetFields)
        || !Resolve(gameModule, "il2cpp_field_get_flags", apiPoolAnimator.fieldGetFlags)
        || !Resolve(gameModule, "il2cpp_field_get_type", apiPoolAnimator.fieldGetType)
        || !Resolve(gameModule, "il2cpp_field_get_offset", apiPoolAnimator.fieldGetOffset)
        || !Resolve(gameModule, "il2cpp_field_static_get_value", apiPoolAnimator.fieldStaticGetValue)
        || !Resolve(gameModule, "il2cpp_field_set_value", apiPoolAnimator.fieldSetValue)
        || !Resolve(gameModule, "il2cpp_class_get_static_field_data", apiPoolAnimator.classGetStaticFieldData)
        || !Resolve(gameModule, "il2cpp_class_is_valuetype", apiPoolAnimator.classIsValueType)
        || !Resolve(gameModule, "il2cpp_class_value_size", apiPoolAnimator.classValueSize)
        || !Resolve(gameModule, "il2cpp_array_length", apiPoolAnimator.arrayLength)
        || !Resolve(gameModule, "il2cpp_array_object_header_size", apiPoolAnimator.arrayHeaderSize)
        || !Resolve(gameModule, "il2cpp_thread_attach", apiPoolAnimator.threadAttach)
        || !Resolve(gameModule, "il2cpp_thread_detach", apiPoolAnimator.threadDetach)) {
        return false;
    }
    apiPoolAnimator.arrayHeaderBytes = apiPoolAnimator.arrayHeaderSize();
    if (apiPoolAnimator.arrayHeaderBytes < 16u) return false;

    void* threadClass = FindClass("System.Threading", "Thread");
    void* ctsClass = FindClass("System.Threading", "CancellationTokenSource");
    void* spinLockClass = FindClass("System.Threading", "SpinLock");
    void* autoResetEventClass = FindClass("System.Threading", "AutoResetEvent");
    void* bufferRequestClass = FindClass("Ankama.Animations.Rendering", "BufferRequest");
    void* animatorClass = FindClass("Ankama.Animations", "Animator2D");
    void* int32Class = FindClass("System", "Int32");
    if (!threadClass || !ctsClass || !spinLockClass || !autoResetEventClass
        || !bufferRequestClass || !animatorClass || !int32Class) {
        return false;
    }

    // Verify the 24-byte BufferRequest layout (target, animation, id).
    std::uint32_t align = 0;
    if (!apiPoolAnimator.classIsValueType(bufferRequestClass)
        || apiPoolAnimator.classValueSize(bufferRequestClass, &align) != sizeof(BufferRequestIl2Cpp)) {
        return false;
    }
    void* fTarget = api.classGetFieldFromName(bufferRequestClass, "target");
    void* fAnim = api.classGetFieldFromName(bufferRequestClass, "animation");
    void* fId = api.classGetFieldFromName(bufferRequestClass, "id");
    if (!fTarget || !fAnim || !fId
        || apiPoolAnimator.fieldGetOffset(fTarget) != 0x10
        || apiPoolAnimator.fieldGetOffset(fAnim) != 0x18
        || apiPoolAnimator.fieldGetOffset(fId) != 0x20) {
        return false;
    }
    void* animDataClass = viewApi.classFromType(apiPoolAnimator.fieldGetType(fAnim));
    const void* computeMethod = FindComputeBufferMethod(animatorClass, int32Class, animDataClass);
    if (!computeMethod || !BindMethod(computeMethod, apiPoolAnimator.computeBuffer)) {
        return false;
    }

    if (!BindMethod(threadClass, "get_IsAlive", 0, apiPoolAnimator.threadAlive)
        || !BindMethod(ctsClass, "get_IsCancellationRequested", 0, apiPoolAnimator.ctsCancelled)
        || !BindMethod(spinLockClass, "Enter", 1, apiPoolAnimator.spinLockEnter)
        || !BindMethod(spinLockClass, "Exit", 1, apiPoolAnimator.spinLockExit)) {
        return false;
    }

    // Identify the Animator2D manager by its thread, cancellation source, spin lock,
    // reset event and BufferRequest queue.
    void* domain = api.domainGet();
    if (!domain) return false;
    size_t assemblyCount = 0;
    const void** assemblies = api.domainGetAssemblies(domain, &assemblyCount);
    const void* imageAnimator = nullptr;
    for (size_t i = 0; assemblies && i < assemblyCount; ++i) {
        const void* img = api.assemblyGetImage(assemblies[i]);
        const char* nameStr = img ? apiPoolAnimator.imageGetName(img) : nullptr;
        if (nameStr && std::strcmp(nameStr, "Ankama.Animator2D.dll") == 0) {
            imageAnimator = img;
            break;
        }
    }
    if (!imageAnimator) return false;

    const size_t classCount = apiPoolAnimator.imageGetClassCount(imageAnimator);
    for (size_t c = 0; c < classCount; ++c) {
        void* kl = apiPoolAnimator.imageGetClass(imageAnimator, c);
        if (!kl) continue;
        void* fThread = nullptr;
        void* fCts = nullptr;
        void* fSpinLock = nullptr;
        void* fQueue = nullptr;
        void* queueClass = nullptr;
        bool hasAutoReset = false;
        void* iter = nullptr;
        while (void* field = apiPoolAnimator.classGetFields(kl, &iter)) {
            const int flags = apiPoolAnimator.fieldGetFlags(field);
            if ((flags & IL2CPP_FIELD_ATTR_STATIC) == 0 || (flags & IL2CPP_FIELD_ATTR_LITERAL) != 0) {
                continue;
            }
            const void* ftype = apiPoolAnimator.fieldGetType(field);
            void* fclass = ftype ? viewApi.classFromType(ftype) : nullptr;
            if (!fclass) continue;
            if (fclass == threadClass) fThread = field;
            else if (fclass == ctsClass) fCts = field;
            else if (fclass == spinLockClass) fSpinLock = field;
            else if (fclass == autoResetEventClass) hasAutoReset = true;
            else if (IsGenericQueueClass(fclass)) {
                fQueue = field;
                queueClass = fclass;
            }
        }
        if (fThread && fCts && fSpinLock && fQueue && queueClass && hasAutoReset) {
            void* fArr = api.classGetFieldFromName(queueClass, "_array");
            void* fHead = api.classGetFieldFromName(queueClass, "_head");
            void* fSize = api.classGetFieldFromName(queueClass, "_size");
            void* fVer = api.classGetFieldFromName(queueClass, "_version");
            if (!fArr || !fHead || !fSize || !fVer) return false;

            apiPoolAnimator.managerClass = kl;
            apiPoolAnimator.threadField = fThread;
            apiPoolAnimator.ctsField = fCts;
            apiPoolAnimator.queueField = fQueue;
            apiPoolAnimator.spinLockField = fSpinLock;
            apiPoolAnimator.offsetSpinLock = apiPoolAnimator.fieldGetOffset(fSpinLock);
            apiPoolAnimator.queueArrayField = fArr;
            apiPoolAnimator.queueHeadField = fHead;
            apiPoolAnimator.queueSizeField = fSize;
            apiPoolAnimator.queueVersionField = fVer;
            animatorPoolApiReady = true;
            BindAnimator2DPacing(gameModule, kl, animatorClass, int32Class);
            return true;
        }
    }
    return false;
}

void PaceAnimators2D(std::uint32_t renderedSessionsMask,
                     [[maybe_unused]] std::uint32_t visibleMask, [[maybe_unused]] int focusedSlot) {
    if (!animatorPoolApiReady || !animatorPacingApiReady || !apiPacingAnimator.animatorsListField) {
        return;
    }

#ifdef SHARED_PROFILE_BUILD
    if (observeOnly && !IsPerfEnabled()) return;
#endif
    void* listPtr = nullptr;
    apiPoolAnimator.fieldStaticGetValue(apiPacingAnimator.animatorsListField, &listPtr);
    if (!listPtr) return;

    const std::int32_t byteSize = ReadFieldRaw<std::int32_t>(listPtr, apiPacingAnimator.offListSize);
    if (byteSize <= 0) return;
    void* items = ReadFieldRaw<void*>(listPtr, apiPacingAnimator.offListItems);
    if (!items) return;

    const std::uint32_t capCount = apiPoolAnimator.arrayLength(items);
    const std::uint32_t accountSlot = (std::min)(static_cast<std::uint32_t>(byteSize), capCount);
    if (accountSlot == 0) return;

    const float now = apiPacingAnimator.timeGetTime(nullptr);
    if (!std::isfinite(now) || now <= 0.0f) return;

    if (!loggedPacing) {
        loggedPacing = true;
#ifdef SHARED_PROFILE_BUILD
        Log(observeOnly ? "animator2d_pacing=observe_only" : "animator2d_pacing=active");
#else
        Log("animator2d_pacing=active");
#endif
    }

    auto* const elements = reinterpret_cast<void* const*>(
        static_cast<const std::uint8_t*>(items) + apiPoolAnimator.arrayHeaderBytes);
    const bool canReadLayer = worldApiReady && worldApi.componentGameObject && worldApi.getObjectLayer;

#ifdef SHARED_PROFILE_BUILD
    static void* const customClass = FindClass("Ankama.Animations.Rendering", "Animator2DCustomisableRenderer");
    const bool observe = customClass && canReadLayer && IsPerfEnabled();
#endif
    for (std::uint32_t i = 0; i < accountSlot; ++i) {
        void* anim = elements[i];
        if (!anim) continue;

        const bool initialized = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimInitialized) != 0;
        const bool active = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimActive) != 0;
        const bool suspended = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimSuspended) != 0;
        const bool paused = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimPaused) != 0;
        const bool looping = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimLoop) != 0;
        const bool freezeAtZero = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimFreezeAtZero) != 0;
        const bool forceRefresh = ReadFieldRaw<std::uint8_t>(anim, apiPacingAnimator.offAnimForceRefresh) != 0;
#ifdef SHARED_PROFILE_BUILD
        LoopObserver::PoseCounts* observed = nullptr;
        if (observe && initialized && active) {
            void* renderer = ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimRenderer);
            if (renderer && api.objectGetClass(renderer) == customClass && UnityNativePointer(anim)) {
                void* go = worldApi.componentGameObject(anim, nullptr);
                if (go && UnityNativePointer(go)) {
                    const int slot = SessionFromLayer(worldApi.getObjectLayer(go, nullptr));
                    // Sample visible background actors between scheduled renders
                    // too, so intentional frame skips do not erase the transition.
                    if (IsSecondarySession(slot) && (visibleMask & (1u << slot))) {
                        const bool focused = slot == focusedSlot;
                        observed = focused ? &playback.foreground : &playback.background;
                        const bool pending = forceRefresh || ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimPending);
                        void* clip = ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimCurrent);
                        void* instance = clip && looping && !pending
                            ? ReadFieldRaw<void*>(clip, apiPacingAnimator.offAnimInstance) : nullptr;
                        const int frames = instance
                            ? ReadFieldRaw<std::uint16_t>(instance, apiPacingAnimator.offInstanceFrameCount) : 0;
                        playback.Observe(reinterpret_cast<std::uintptr_t>(anim), slot, renderedFrameCount, now,
                            reinterpret_cast<std::uintptr_t>(clip),
                            ReadFieldRaw<std::int32_t>(anim, apiPacingAnimator.offAnimCurrentFrame),
                            looping, pending, suspended || paused || freezeAtZero, focused, frames,
                            reinterpret_cast<std::uintptr_t>(instance));
                    }
                }
            }
        }
        if (observeOnly) continue;
#endif
        if (!initialized || !active || suspended || paused || !looping || freezeAtZero || forceRefresh) {
            continue;
        }

        if (ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimPending) != nullptr) continue;

        void* def = ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimDefinition);
        if (!def) continue;
        const std::int32_t frameRate = ReadFieldRaw<std::int32_t>(def, apiPacingAnimator.offDefFrameRate);
        if (frameRate <= 0) continue;

        const float lastFrameTime = ReadFieldRaw<float>(anim, apiPacingAnimator.offAnimLastFrameTime);
        const float frameDuration = 1.0f / static_cast<float>(frameRate);
        const float elapsed = now - lastFrameTime;
        if (!(elapsed >= frameDuration) || !std::isfinite(elapsed)) continue;

        void* currentAnim = ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimCurrent);
        if (!currentAnim) continue;
        void* animInstance = ReadFieldRaw<void*>(currentAnim, apiPacingAnimator.offAnimInstance);
        if (!animInstance) continue;
        const std::int32_t frameCount = static_cast<std::int32_t>(
            ReadFieldRaw<std::uint16_t>(animInstance, apiPacingAnimator.offInstanceFrameCount));
        if (frameCount <= 1) continue;

        bool sessionRendered = true;
        if (canReadLayer && UnityNativePointer(anim)) {
            void* go = worldApi.componentGameObject(anim, nullptr);
            if (go && UnityNativePointer(go)) {
                const int layer = worldApi.getObjectLayer(go, nullptr);
                const int slot = SessionFromLayer(layer);
                if (IsSecondarySession(slot)) {
                    sessionRendered = (renderedSessionsMask & (1u << slot)) != 0;
                }
            }
        }

        Animator2DPacingInput input{};
        input.now = now;
        input.lastFrameTime = lastFrameTime;
        input.frameRate = frameRate;
        input.frameCount = frameCount;
        input.sessionRendered = sessionRendered;
        input.looping = looping;
        input.initialized = initialized;
        input.active = active;
        input.suspended = suspended;
        input.paused = paused;
        input.freezeAtZero = freezeAtZero;
        input.forceRefresh = forceRefresh;
        input.hasPendingAnimation = false;

        if (sessionRendered) {
            if (static_cast<int>(elapsed / frameDuration) < 2) continue;
            void* renderer = ReadFieldRaw<void*>(anim, apiPacingAnimator.offAnimRenderer);
            if (!renderer) continue;
            void* rendClass = api.objectGetClass(renderer);
            if (!rendClass
                || (rendClass != apiPacingAnimator.animator2DRendererClass
                    && !apiPacingAnimator.classIsSubclassOf(
                        rendClass, apiPacingAnimator.animator2DRendererClass, false))) {
                continue;
            }
            input.currentFrame = ReadFieldRaw<std::int32_t>(anim, apiPacingAnimator.offAnimCurrentFrame);
            input.bufferState = static_cast<Animator2DBufferState>(
                ReadFieldRaw<std::int32_t>(renderer, apiPacingAnimator.offRendererBufferState));
            input.storedFrameIndex = ReadFieldRaw<std::int32_t>(
                renderer, apiPacingAnimator.offRendererStoredFrame);
        }

        const auto decision = ComputeAnimator2DPacing(input);
        if (decision.action != Animator2DPacingAction::None) {
            WriteFieldRaw<float>(anim, apiPacingAnimator.offAnimLastFrameTime, decision.adjustedLastFrameTime);
#ifdef SHARED_PROFILE_BUILD
            if (observed) {
                if (decision.action == Animator2DPacingAction::HoldUnrendered) ++observed->holds;
                else ++observed->clamps;
            }
#endif
        }
    }
}

void MaintainAnimator2DPool(std::uint64_t nowMs) {
    if (!animatorPoolApiReady || !apiPoolAnimator.threadField || !apiPoolAnimator.ctsField
        || !apiPoolAnimator.queueField) {
        return;
    }

    if (stoppingWorkers) {
        // Non-blocking poll on the Unity thread: keep handles alive until every worker exits.
        if (!StopElasticWorkers(0)) return;
    }

    // Once active, the pool samples only the queue size to decide which workers to wake.
    if (lastAnimatorCts && elasticWorkerCount > 0) {
        void* queue = nullptr;
        apiPoolAnimator.fieldStaticGetValue(apiPoolAnimator.queueField, &queue);
        if (queue) {
            const std::int32_t byteSize = ReadBufferQueueSize(queue);
            const unsigned requiredVal = ComputeActiveExtraAnimatorWorkers(byteSize, elasticWorkerCount);
            for (unsigned i = 0; i < requiredVal; ++i) {
                auto& w = elasticWorkers[i];
                if (w.eventWake && !w.isActiveFlag.load(std::memory_order_acquire)) {
                    SetEvent(w.eventWake);
                }
            }
        }
        if (nowMs == 0) nowMs = GetTickCount64();
        if (lastStartCheckMs != 0 && (nowMs - lastStartCheckMs) < 2000ULL) {
            return;
        }
    } else {
        if (nowMs == 0) nowMs = GetTickCount64();
        if (lastStartCheckMs != 0 && (nowMs - lastStartCheckMs) < 250ULL) {
            return;
        }
    }
    lastStartCheckMs = nowMs;

    void* mainThreadObj = nullptr;
    void* cts = nullptr;
    apiPoolAnimator.fieldStaticGetValue(apiPoolAnimator.threadField, &mainThreadObj);
    apiPoolAnimator.fieldStaticGetValue(apiPoolAnimator.ctsField, &cts);
    if (!mainThreadObj || !cts) return;
    if (cts == lastAnimatorCts && elasticWorkerCount > 0) return;
    if (!apiPoolAnimator.threadAlive(mainThreadObj, nullptr)) return;
    if (apiPoolAnimator.ctsCancelled(cts, nullptr)) return;

    const unsigned coreCount = LogicalCoreCount();
    const unsigned maxExtra = ComputeExtraAnimatorWorkers(coreCount, ReadAnimatorWorkerOverride());
    StartElasticWorkers(cts, maxExtra, coreCount, 0);
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
