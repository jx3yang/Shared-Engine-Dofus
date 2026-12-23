// Host services for the standalone background renderer.
#include "engine_state.h"
#include "audio/audio_fmod.h"
#include "background_host.h"
#include "host_idle_timer.h"
#include "presentation/renderers/d3d12_diagnostics.h"
#include "standalone/diagnostics/crash_report.h"
#include "standalone/diagnostics/sentry_guard.h"
#include "standalone/diagnostics/session_diagnostics.h"
#include <dwmapi.h>

namespace shared_engine {

namespace {

HWND hostSurface = nullptr;
constexpr wchar_t PROP_ENGINE_SURFACE[] = L"Dofus.SharedEngine.EngineOnly";
constexpr wchar_t kStartupHiddenProp[] = L"Dofus.SharedEngine.StartupCloak";
constexpr wchar_t kStartupRegionProp[] = L"Dofus.SharedEngine.StartupRegion";
constexpr wchar_t kStartupNoTaskbarProp[] = L"Dofus.SharedEngine.StartupNoTaskbar";
constexpr LONG_PTR kTaskbarStyleFlags = WS_EX_APPWINDOW | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;

HWND FindInternalUnityWindow() {
    HWND candObj = nullptr;
    while ((candObj = FindWindowExW(nullptr, candObj, L"UnityWndClass", nullptr)) != nullptr) {
        DWORD procHandle = 0;
        GetWindowThreadProcessId(candObj, &procHandle);
        RECT frameRect{};
        if (procHandle == GetCurrentProcessId() && GetWindowTextLengthW(candObj) > 0
            && GetClientRect(candObj, &frameRect) && frameRect.right >= 100 && frameRect.bottom >= 100) {
            return candObj;
        }
    }
    return nullptr;
}

bool ExcludeSurfaceFromTaskbar(HWND wnd) {
    const LONG_PTR currItem = GetWindowLongPtrW(wnd, GWL_EXSTYLE);
    if ((currItem & kTaskbarStyleFlags) == WS_EX_NOACTIVATE) return true;

    const LONG_PTR desired = (currItem | WS_EX_TOOLWINDOW) & ~static_cast<LONG_PTR>(WS_EX_APPWINDOW);
    if (currItem == desired) return true;

    ShowWindow(wnd, SW_HIDE);
    SetLastError(ERROR_SUCCESS);
    if (!SetWindowLongPtrW(wnd, GWL_EXSTYLE, desired) && GetLastError() != ERROR_SUCCESS) return false;
    return SetWindowPos(wnd, nullptr, 0, 0, 0, 0,
                        SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
}

// Checked with verrouHotAttach held to include requests received between Unity frames.
std::bitset<MAX_SESSIONS> CollectActiveOrQueuedAccounts() {
    std::bitset<MAX_SESSIONS> accounts;
    for (int s = FIRST_SECONDARY_SESSION; s < MAX_SESSIONS; ++s) {
        const auto state = bootstraps[s].stateObj.load(std::memory_order_acquire);
        if (sessionLauncherParams[s].isReady || (state != BootstrapState::Available && state != BootstrapState::Stopped)) {
            accounts.set(s);
        }
    }
    return accounts;
}

} // namespace

static void CALLBACK OnBgHostWindowCreated(
    HWINEVENTHOOK, DWORD evt, HWND wnd, LONG objPtr, LONG child, DWORD, DWORD) {
    if (evt != EVENT_OBJECT_CREATE || !wnd || objPtr != OBJID_WINDOW || child != CHILDID_SELF
        || !IsNeutralUnityHost() || GetAncestor(wnd, GA_ROOT) != wnd) {
        return;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(wnd, &pid);
    wchar_t clsPtr[48]{};
    if (pid != GetCurrentProcessId() || !GetClassNameW(wnd, clsPtr, static_cast<int>(std::size(clsPtr)))
        || std::wcscmp(clsPtr, L"UnityWndClass") != 0) {
        return;
    }

    // Hide the host before its first show to keep it out of the taskbar.
    const LONG_PTR exstyle = GetWindowLongPtrW(wnd, GWL_EXSTYLE);
    const LONG_PTR desired = (exstyle | WS_EX_NOACTIVATE) & ~static_cast<LONG_PTR>(WS_EX_APPWINDOW);
    if (exstyle != desired) SetWindowLongPtrW(wnd, GWL_EXSTYLE, desired);
    if (!IsWindowVisible(wnd) && (GetWindowLongPtrW(wnd, GWL_EXSTYLE) & kTaskbarStyleFlags) == WS_EX_NOACTIVATE) {
        SetPropW(wnd, kStartupNoTaskbarProp, reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(1)));
    }

    const BOOL maskVal = TRUE;
    if (SUCCEEDED(DwmSetWindowAttribute(wnd, DWMWA_CLOAK, &maskVal, sizeof(maskVal)))) {
        SetPropW(wnd, kStartupHiddenProp, reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(1)));
    } else if (const HRGN emptyVal = CreateRectRgn(0, 0, 0, 0)) {
        if (SetWindowRgn(wnd, emptyVal, FALSE)) {
            SetPropW(wnd, kStartupRegionProp, reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(1)));
        } else {
            DeleteObject(emptyVal);
        }
    }
}

HWINEVENTHOOK background_host::ObserveWindowCreation() {
    return SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE, moduleHandle, OnBgHostWindowCreated,
                           GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
}

namespace {

constexpr wchar_t BaseHotAttachPipeName[] = L"\\\\.\\pipe\\DofusSharedEngineHotAttach";
constexpr wchar_t BaseHotAttachMutexName[] = L"Local\\DofusSharedEngineHotAttachInit";
wchar_t activeHotAttachPipeName[128] = L"\\\\.\\pipe\\DofusSharedEngineHotAttach";
wchar_t activeHotAttachMutexName[128] = L"Local\\DofusSharedEngineHotAttachInit";

} // namespace

void background_host::SelectActiveHostIndex(std::size_t hostIndex) noexcept {
    gpu_trace::hostIndex.store(static_cast<unsigned>(hostIndex + 1));
    if (hostIndex == 0) {
        _snwprintf_s(activeHotAttachPipeName, std::size(activeHotAttachPipeName), _TRUNCATE,
                     L"%s", BaseHotAttachPipeName);
        _snwprintf_s(activeHotAttachMutexName, std::size(activeHotAttachMutexName), _TRUNCATE,
                     L"%s", BaseHotAttachMutexName);
    } else {
        _snwprintf_s(activeHotAttachPipeName, std::size(activeHotAttachPipeName), _TRUNCATE,
                     L"%s-%zu", BaseHotAttachPipeName, hostIndex + 1);
        _snwprintf_s(activeHotAttachMutexName, std::size(activeHotAttachMutexName), _TRUNCATE,
                     L"%s-%zu", BaseHotAttachMutexName, hostIndex + 1);
    }
}

const HostConfig& GetHostConfig() {
    static const HostConfig kConfig{
        activeHotAttachPipeName,
        activeHotAttachMutexName,
        "DOFUS_SHARED_HOT_ATTACH",
        background_host::HotAttachEnvironment,
        L"DOFUS_SHARED_PERF",
#ifdef SHARED_PROFILE_BUILD
        false, // Default on for this build only. DOFUS_SHARED_PERF=0 still opts out.
#else
        true,
#endif
        L"Dofus.SharedEngine.View",
        "DofusSharedMouse",
        R"({"name":"DofusSharedMouse","extend":"Mouse","runInBackground":"enabled"})",
        "DofusSharedKeyboard",
        R"({"name":"DofusSharedKeyboard","extend":"Keyboard","runInBackground":"enabled"})",
        L"shared-engine-%lu-%016llx.log",
        L"shared-engine-perf-%lu-%016llx.log",
        standalone::OpenSessionLog,
        true,
    };
    return kConfig;
}

void OnHotAttachServerStarted() {}
bool IsAuthorizedHotAttachClientExe(const wchar_t*, const wchar_t*) { return false; }
bool HasExtraSecondarySessionEnv() { return false; }
void ReadHostSecondarySessionsFromEnv() {}

bool IsNeutralUnityHost() {
    return background_host::Current() != nullptr;
}

bool IsNeutralEngineValidation() { return false; }
void ObserveNeutralEngineStartup() {}
HWND UnityHostSurface() { return hostSurface; }

bool PrepareUnityHostSurface() {
    if (hostSurface && IsWindow(hostSurface)) return true;
    static const ULONGLONG limitVal = GetTickCount64() + 30000;
    static bool failure = false;
    if (failure) return false;
    if (const HWND unity = FindInternalUnityWindow()) {
        const BOOL maskedFlag = TRUE;
        const bool cloaked = SUCCEEDED(DwmSetWindowAttribute(unity, DWMWA_CLOAK, &maskedFlag, sizeof(maskedFlag)));
        bool hiddenFlag = cloaked;
        if (!hiddenFlag) {
            // Use an empty region when DWM cloaking is unavailable.
            if (HRGN emptyVal = CreateRectRgn(0, 0, 0, 0)) {
                if (SetWindowRgn(unity, emptyVal, FALSE) != 0) {
                    hiddenFlag = true;
                } else {
                    DeleteObject(emptyVal);
                }
            }
        }
        if (hiddenFlag) {
            const bool excludedFlag = ExcludeSurfaceFromTaskbar(unity);
            const bool markedFlag = excludedFlag && SetPropW(unity, PROP_ENGINE_SURFACE,
                                                    reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(1)));
            // URP initialization requires active composition.
            ShowWindow(unity, SW_SHOWNA);
            if (markedFlag) {
                hostSurface = unity;
                if (cloaked && RemovePropW(unity, kStartupRegionProp)) {
                    SetWindowRgn(unity, nullptr, FALSE);
                    LogVerbose("host=surface_region_cleared");
                }
                if (RemovePropW(unity, kStartupHiddenProp)) LogVerbose("host=surface_cloaked_at_create");
                if (RemovePropW(unity, kStartupNoTaskbarProp)) LogVerbose("host=surface_no_taskbar_at_create");
                LogVerbose("host=surface_hidden");
                return true;
            }
        }
    }
    if (GetTickCount64() >= limitVal) {
        failure = true;
        Log("host=surface_unavailable");
        void (*exited)(int, const void*) = nullptr;
        if (BindMethod(FindClass("UnityEngine", "Application"), "Quit", 1, exited)) exited(7, nullptr);
    }
    return false;
}

void TickNeutralUnityHost() {
    static HostIdleTimer idleTimer;
    static bool stopRequested = false;
    static HWND surfaceReady = nullptr;
    if (stopRequested) return;
    if (surfaceReady != hostSurface) {
        auto* startup = background_host::Current();
        if (!startup || !hostSurface || !bootstrapApiReady || !viewCompositionApiReady) return;
        const auto params = PrimaryLinkParameters();
        if (!params) return;
        if (IntParameter(params, "port") != startup->NeutralPort()) {
            static bool signaled = false;
            if (!signaled) Log("host=unexpected_neutral_port");
            signaled = true;
            return;
        }
        // The host needs these calls before accepting the account that will create the first view.
        if (!BindBackgroundRenderApi()) {
            static bool signaled = false;
            if (!signaled) Log("host=background_render_api_unavailable");
            signaled = true;
            return;
        }
        worldApi.setRunInBackground(true);
        if (!SetEnvironmentVariableW(GetHostConfig().hotAttachEnvVarW, L"1")) return;
        if (!SetPropW(hostSurface, background_host::ReadyProperty, reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(1)))) return;
        if (!startup->MarkReady()) {
            RemovePropW(hostSurface, background_host::ReadyProperty);
            return;
        }
        if (!startup->FirstAccount().empty()) {
            const bool staged = StageFirstLauncherAccount(startup->FirstAccount());
            startup->ClearFirstAccount();
            if (!staged) {
                Log("host=first_account_rejected");
                stopRequested = true;
                RemovePropW(hostSurface, background_host::ReadyProperty);
                void (*exited)(int, const void*) = nullptr;
                if (BindMethod(FindClass("UnityEngine", "Application"), "Quit", 1, exited)) exited(7, nullptr);
                else TerminateProcess(GetCurrentProcess(), ERROR_INVALID_DATA);
                return;
            }
        }
        surfaceReady = hostSurface;
        StartHotAttachServer();
        Log("host=ready");
    }

    const ULONGLONG nowTick = GetTickCount64();

    AcquireSRWLockShared(&hotAttachLock);
    const auto slots = CollectActiveOrQueuedAccounts();
    ReleaseSRWLockShared(&hotAttachLock);
    gpu_trace::activeOrQueued.store(static_cast<unsigned>(slots.count()), std::memory_order_relaxed);

    // Keep windows from the same launch together, including accounts still queued for startup.
    if (RevealGroupedViews(slots)) {
        Log("host=windows_shown");
    }

    if (!idleTimer.ShutdownDue(nowTick, slots.any())) return;

    AcquireSRWLockExclusive(&hotAttachLock);
    const bool justReceivedAccount = CollectActiveOrQueuedAccounts().any();
    if (!justReceivedAccount) hotAttachActive.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&hotAttachLock);
    if (justReceivedAccount) {
        idleTimer.ShutdownDue(nowTick, true);
        return;
    }

    stopRequested = true;
    RemovePropW(hostSurface, background_host::ReadyProperty);
    MuteEngineShutdownAudio();
    const UINT exitCodeVal = idleTimer.HadAccounts() ? 0u : 1u;
    if (HANDLE watchdog = CreateThread(nullptr, 0,
            [](LPVOID param) -> DWORD {
                Sleep(1500);
                Log("host=shutdown_forced_timeout");
                TerminateProcess(GetCurrentProcess(), static_cast<UINT>(reinterpret_cast<std::uintptr_t>(param)));
                return 0;
            },
            reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(exitCodeVal)), 0, nullptr)) {
        CloseHandle(watchdog);
    }
    void (*exited)(int, const void*) = nullptr;
    if (BindMethod(FindClass("UnityEngine", "Application"), "Quit", 1, exited)) {
        Log(idleTimer.HadAccounts() ? "host=last_window_closed" : "host=no_account_received");
        exited(static_cast<int>(exitCodeVal), nullptr);
    } else {
        TerminateProcess(GetCurrentProcess(), exitCodeVal);
    }
}

void NotifyNeutralUnityHostClosing(int) {}
int ReadRequestedAccountRevision() { return 0; }

bool BindAccountsApi(HMODULE game) {
    return Resolve(game, "il2cpp_string_chars", il2cppStringChars);
}

int AccountFromBus(void* bus) {
    if (!bus) return -1;
    bool hasPublishedSecondary = false;
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        const auto* secondaryObj = publishedSessions[s].load(std::memory_order_acquire);
        if (secondaryObj) {
            hasPublishedSecondary = true;
            if (bus == secondaryObj->bus) return s;
        }
    }
    AcquireSRWLockExclusive(&primaryBusLock);
    if (!primaryBusHandle && !hasPublishedSecondary) primaryBusHandle = viewApi.keep(bus, false);
    const bool primaryObj = primaryBusHandle && viewApi.target(primaryBusHandle) == bus;
    ReleaseSRWLockExclusive(&primaryBusLock);
    return primaryObj ? 0 : -1;
}

bool LoadAddedAccountProfile(int, const AddedAccountLaunch&) { return false; }
bool LoadAccountContexts() { requestedAccountContexts = false; return true; }
bool ReadPendingAccounts(std::uint16_t&, AddedAccountLaunch*) { return false; }
bool PrepareSecondaryNetwork() { return true; }
void OnSessionSlotClosed(int) {}
void* CachedConfiguration(void*) { return nullptr; }
void AttachChatNetwork(void*, int) {}

void HandleSharedVideoUrl(void* compPtr, void* url, const void* original, const void* methodInfo) {
    reinterpret_cast<void (*)(void*, void*, const void*)>(original)(compPtr, url, methodInfo);
}

std::uintptr_t HandleAccountHttpCall(void* argument, std::uintptr_t next, void*, SessionCall call,
                               const void* original, const void* methodInfo, void* third) {
    if (call == SessionCall::BuildEubHandler) {
        reinterpret_cast<void (*)(void*, void*, void*, const void*)>(original)(
            argument, reinterpret_cast<void*>(next), third, methodInfo);
        return 0;
    }
    if (call == SessionCall::BuildEouAccountApi) {
        reinterpret_cast<void (*)(void*, void*, const void*)>(original)(
            argument, reinterpret_cast<void*>(next), methodInfo);
        return 0;
    }
    reinterpret_cast<void (*)(void*, const void*)>(original)(argument, methodInfo);
    return 0;
}

std::uintptr_t HandleSharedWebRequest(void* url, const void* original, const void* methodInfo) {
    return reinterpret_cast<std::uintptr_t (*)(void*, const void*)>(original)(url, methodInfo);
}

std::uintptr_t HandleConfigurationCall(void* argument, void*, SessionCall,
                                  const void* original, const void* methodInfo) {
    return reinterpret_cast<std::uintptr_t (*)(void*, const void*)>(original)(argument, methodInfo);
}

std::uintptr_t HandleAccountCall(void* argument, std::uintptr_t next, void*, SessionCall call,
                           const void* original, const void* methodInfo, void* third) {
    if (call == SessionCall::AccountId || call == SessionCall::AccountChatId) {
        return reinterpret_cast<std::uintptr_t (*)(const void*)>(original)(methodInfo);
    }
    void* destTarget = reinterpret_cast<void*>(next);
    if (call == SessionCall::AccountGameConnect) {
        return reinterpret_cast<std::uintptr_t (*)(void*, void*, const void*)>(original)(argument, destTarget, methodInfo);
    }
    return reinterpret_cast<std::uintptr_t (*)(void*, void*, void*, const void*)>(original)(argument, destTarget, third, methodInfo);
}

} // namespace shared_engine

// Internal callbacks are outside the version.dll export table.
extern "C" void SharedEngineStart(HMODULE game, shared_engine::SecondaryOptions* options) {
    shared_engine::standalone::RefreshCrashFilter();
    shared_engine::SafeStart(game, options);
}

extern "C" void SharedEngineTick(void* compositor) {
    shared_engine::SafeTick(compositor);
}

extern "C" std::uintptr_t SharedEngineScopedCall(
    void* argument, std::uintptr_t next, void* owner, unsigned call,
    const void* original, const void* methodInfo, void* progress) {
    return shared_engine::SafeScopedCall(argument, next, owner, call, original, methodInfo, progress);
}
