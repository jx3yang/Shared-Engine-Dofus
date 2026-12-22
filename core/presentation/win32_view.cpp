#include "view_state.h"
#include "win32_view.h"
#include "window_placement.h"
#include "window_reveal.h"
#include "presentation_extent.h"
#include "render_target.h"
#include "view_target.h"
#include "renderers/d3d11_presenter.h"
#include "renderers/d3d12_presenter.h"
#include "renderers/d3d12_diagnostics.h"
#include "renderers/gdi_presenter.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "world/map_state.h"
#include "world/world_state.h"
#include "world/skin_deferral.h"
#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

namespace {

int CurrentGraphicsDeviceType() {
    return viewApi.graphicsDeviceType ? viewApi.graphicsDeviceType(nullptr) : 0;
}

bool IsNativeGpuBackend(int type) {
    return type == DIRECT3D12 || type == DIRECT3D11;
}

const char* GpuBackendName(int type) {
    if (type == DIRECT3D12) return "d3d12";
    if (type == DIRECT3D11) return "d3d11";
    return "other";
}

bool InitializeGpuPresenter(int s, HWND window, void* textureUnity, int width, int height,
                               const char** failure = nullptr) {
    const int type = CurrentGraphicsDeviceType();
    if (type == DIRECT3D12) {
        return InitializeD3D12Presenter(s, window, textureUnity, width, height, failure);
    }
    if (type == DIRECT3D11) {
        return InitializeD3D11Presenter(s, window, textureUnity, width, height, failure);
    }
    if (failure) *failure = "gpu_backend_unsupported";
    return false;
}

void ResizeGpuPresenter(int s, std::uint32_t width, std::uint32_t height) {
    ResizeD3D12Presenter(s, width, height);
    ResizeD3D11Presenter(s, width, height);
}

bool IsGpuPresenterActive(int s) {
    return IsD3D12PresenterActive(s) || IsD3D11PresenterActive(s);
}

D3D12PresentationStatus GetGpuPresentationStatus(int s) {
    const auto d12 = GetD3D12PresentationStatus(s);
    if (d12.active || d12.failed) return d12;
    const auto d11 = GetD3D11PresentationStatus(s);
    return {d11.active, d11.failed, d11.imagesPresented};
}

bool ScheduleGpuPresentation(int s, void* textureUnity) {
    return ScheduleD3D12Presentation(s, textureUnity) || ScheduleD3D11Presentation(s, textureUnity);
}

void CloseGpuPresenter(int s) {
    CloseD3D12Presenter(s);
    CloseD3D11Presenter(s);
}

constexpr unsigned VIEWPORT_FAST_RETRY_LIMIT = 15u;
constexpr unsigned VIEWPORT_SLOW_RETRY_INTERVAL = 15u;

bool ShouldAttemptViewportRetry(unsigned retries) noexcept {
    if (retries < VIEWPORT_FAST_RETRY_LIMIT) return true;
    return ((retries - VIEWPORT_FAST_RETRY_LIMIT) % VIEWPORT_SLOW_RETRY_INTERVAL)
        == (VIEWPORT_SLOW_RETRY_INTERVAL - 1u);
}

unsigned AdvanceViewportRetry(unsigned retries) noexcept {
    constexpr unsigned wrapThreshold = VIEWPORT_FAST_RETRY_LIMIT + VIEWPORT_SLOW_RETRY_INTERVAL * 1024u;
    return (retries >= wrapThreshold) ? (VIEWPORT_FAST_RETRY_LIMIT + 1u) : (retries + 1u);
}

void CloseViewWindow(int s, HWND window) {
    if (!window) return;
    // Release the swap chain before destroying its HWND; DXGI/UMD drivers can
    // fault if Present or Release runs against a destroyed window handle.
    CloseGpuPresenter(s);
    if (DeferD3D12WindowDestruction(s, window) || DeferD3D11WindowDestruction(s, window)) {
        ShowWindow(window, SW_HIDE);
        auto& v = views[s];
        if (v.window == window) {
            CancelMapPresses(s);
            CancelKeyboard(s);
            v.window = nullptr;
        }
        return;
    }
    DestroyWindow(window);
}

} // namespace

LRESULT CALLBACK ViewWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs) {
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }
    const int s = static_cast<int>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!IsSecondarySession(s)) {
        return DefWindowProcW(window, message, wParam, lParam);
    }
    auto& v = views[s];
    switch (message) {
    case WM_MOUSEMOVE:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        RecordPointerEvent(s, window, message, wParam, lParam);
        return 0;
    case WM_KEYDOWN: case WM_KEYUP:
        RecordUiKeyEvent(s, window, message, wParam, lParam);
        RecordKeyboardEvent(s, window, message, wParam, lParam);
        return 0;
    case WM_CHAR:
        RecordUiKeyEvent(s, window, message, wParam, lParam);
        return 0;
    case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        RecordUiKeyEvent(s, window, message, wParam, lParam);
        RecordKeyboardEvent(s, window, message, wParam, lParam);
        // Alt alone would enter DefWindowProcW's modal SC_KEYMENU loop and stall the view.
        if (wParam == VK_F4) break;
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_KEYMENU) return 0;
        break;
    case WM_SETFOCUS:
        if (window == v.window) {
            // All views share the Unity thread. A focus switch on that thread preserves mouse capture.
            if (const HWND capture = GetCapture(); capture && capture != window) {
                ReleaseCapture();
            }
            v.lastClientPointKnown = false;
            v.trackingLeave = false;
            InvalidateWindowOcclusion();
        }
        break;
    case WM_ACTIVATE:
        if (window == v.window) {
            if (LOWORD(wParam) == WA_INACTIVE) {
                if (GetCapture() == window) {
                    ReleaseCapture();
                }
                v.win32Buttons = 0;
                v.lastClientPointKnown = false;
                v.trackingLeave = false;
                CancelMapPresses(s);
                CancelKeyboard(s);
            } else {
                if (const HWND capture = GetCapture(); capture && capture != window) {
                    ReleaseCapture();
                }
                v.lastClientPointKnown = false;
                v.trackingLeave = false;
            }
            InvalidateWindowOcclusion();
        }
        break;
    case WM_KILLFOCUS:
        if (window == v.window) {
            if (GetCapture() == window) {
                ReleaseCapture();
            }
            v.inputEventCount = 0;
            v.uiKeyEventCount = 0;
            v.textFieldActive = false;
            v.win32Buttons = 0;
            v.lastClientPointKnown = false;
            v.trackingLeave = false;
            CancelMapPresses(s);
            CancelKeyboard(s);
            if (v.unityButtons) RecordWindowInput(s, {InputKind::Cancel, v.lastWin32Position, -1, 0, 0, 0});
            if (v.unityPositionKnown) RecordWindowInput(s, {InputKind::Leave, v.lastWin32Position, -1, 0, 0, 0});
        }
        break;
    case WM_CAPTURECHANGED:
        if (window == v.window && v.win32Buttons) {
            v.win32Buttons = 0;
            CancelMapPresses(s);
            RecordWindowInput(s, {InputKind::Cancel, v.lastWin32Position, -1, 0, 0, 0});
        }
        break;
    case WM_MOUSELEAVE:
        if (window == v.window && v.trackingLeave) {
            v.trackingLeave = false;
            if (!v.win32Buttons) {
                RecordWindowInput(s, {InputKind::Leave, v.lastWin32Position, -1, 0, 0, 0});
            }
        }
        return 0;
    case WM_SETICON:
        // The game destroys the previous shared HICON on update, invalidating other windows' icons.
        // Keep the native icon installed by ReprendIconesFenetre.
        return DefWindowProcW(window, WM_GETICON, wParam, 0);
    case WM_CLOSE:
        CloseViewWindow(s, window);
        return 0;
    case WM_NCDESTROY:
        if (v.window == window) {
            CancelMapPresses(s);
            CancelKeyboard(s);
            v.window = nullptr;
        }
        break;
    case WM_SETCURSOR:
        if (window == v.window && LOWORD(lParam) == HTCLIENT) {
            HCURSOR iterCursor = CurrentUnityCursor();
            HCURSOR effectiveVal = iterCursor ? iterCursor : LoadCursorW(nullptr, IDC_ARROW);
            SetCursor(effectiveVal);
            v.lastCursor = effectiveVal;
            return TRUE;
        }
        break;
    case WM_DPICHANGED:
        InvalidateWindowOcclusion();
        if (window == v.window && lParam && AdjustWindowForDisplay(window, reinterpret_cast<const RECT*>(lParam))) {
            if (v.primaryWindow) ResumeWindowIcons(v.primaryWindow, window);
            return 0;
        }
        break;
    case WM_DISPLAYCHANGE:
        InvalidateWindowOcclusion();
        if (window == v.window) AdjustWindowForDisplay(window, nullptr);
        break;
    case WM_SIZE:
        InvalidateWindowOcclusion();
        if (window == v.window && wParam != SIZE_MINIMIZED) {
            const std::uint32_t widthPx = LOWORD(lParam);
            const std::uint32_t heightPx = HIWORD(lParam);
            ResizeGpuPresenter(s, widthPx, heightPx);
            if (widthPx > 0 && heightPx > 0) {
                v.targetClientWidth = widthPx;
                v.targetClientHeight = heightPx;
                v.lastClientResizeMs = GetTickCount64();
                v.nextResizeRetryMs = 0;
                v.textureResizeRetries = 0;
                v.viewportRetries = 0;
                v.viewportLayoutRetries = 0;
            }
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        if (IsGpuPresenterActive(s)) {
            ValidateRect(window, nullptr);
            return 0;
        }
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(window, &paint);
        RECT bounds{};
        GetClientRect(window, &bounds);
        PaintViewImage(s, dc, bounds, true);
        EndPaint(window, &paint);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}


void* CurrentSecondaryPanel(int s) {
    if (!IsSecondarySession(s)) return nullptr;
    const auto& v = views[s];
    if (!v.panelHandle || !v.primaryPanelHandle) {
        return nullptr;
    }
    void* panelSettings = viewApi.target(v.panelHandle);
    void* primaryPanelSettings = viewApi.target(v.primaryPanelHandle);
    void* setPanelTarget = viewApi.target(v.textureHandle);
    if (!IsInstanceAlive(panelSettings, viewApi.panelClass) || !IsInstanceAlive(primaryPanelSettings, viewApi.panelClass)
        || viewApi.panelTexture(panelSettings, nullptr) != setPanelTarget) {
        return nullptr;
    }
    void* panelObj = pointerApi.panelObj(panelSettings, nullptr);
    return panelObj != pointerApi.panelObj(primaryPanelSettings, nullptr) ? panelObj : nullptr;
}


int SessionFromPanel(void* panelObj) {
    if (!panelObj) return UNKNOWN_SESSION;
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        if (views[s].window && panelObj == CurrentSecondaryPanel(s)) return s;
    }
    return 0;
}


void ReleaseView(int s, bool dispatchingCancel) {
    if (!IsSecondarySession(s)) return;
    ReleaseDeferredSkins(s);
    gpu_trace::Mark(gpu_trace::viewMask, s, false);
    auto& v = views[s];
    if (v.window) {
        CloseViewWindow(s, v.window);
    } else {
        CloseGpuPresenter(s);
    }
    if (v.pointerDataHandle) {
        if (dispatchingCancel) {
            if (void* panelObj = CurrentSecondaryPanel(s)) {
                void* dataBuf = viewApi.target(v.pointerDataHandle);
                if (dataBuf && v.unityButtons) {
                    DispatchPointer(s, panelObj, dataBuf, {InputKind::Cancel, v.lastWin32Position, -1, 0, 0, 0});
                }
                if (dataBuf && v.unityPositionKnown) {
                    DispatchPointer(s, panelObj, dataBuf, {InputKind::Leave, v.lastWin32Position, -1, 0, 0, 0});
                }
            }
        }
    }
    while (v.readbackCount > 0) {
        auto& rb = v.readbacks[v.readbackHead];
        v.readbackHead = (v.readbackHead + 1) % MAX_READBACKS;
        --v.readbackCount;
        viewApi.waitForReadback(&rb, nullptr);
    }
    void* owned = nullptr;
    ReleaseViewTarget(viewApi, v.renderTarget, v.textureHandle, v.cameraHandle, v.panelHandle, &owned);
    if (!DeferD3D12Targets(s, owned, v.replacedTextureHandle)) {
        for (void* handle : {owned, v.replacedTextureHandle}) {
            if (!handle) continue;
            void* texture = viewApi.target(handle);
            if (texture && viewApi.isAlive(texture, nullptr)) viewApi.destroyObject(texture, nullptr);
            viewApi.release(handle);
        }
    }
    for (void* handle : {v.pointerDataHandle, v.panelHandle, v.primaryPanelHandle,
                         v.compositorHandle, v.cameraHandle}) {
        if (handle) {
            viewApi.release(handle);
        }
    }
    ReleaseViewDibBuffers(s);
    v = {};
}


BOOL CALLBACK FindUnityWindow(HWND wnd, LPARAM result) {
    DWORD procHandle = 0;
    GetWindowThreadProcessId(wnd, &procHandle);
    if (procHandle == GetCurrentProcessId() && IsWindowVisible(wnd)) {
        wchar_t clsPtr[64]{};
        if (GetClassNameW(wnd, clsPtr, static_cast<int>(std::size(clsPtr))) && std::wcscmp(clsPtr, L"UnityWndClass") == 0) {
            *reinterpret_cast<HWND*>(result) = wnd;
            return FALSE;
        }
    }
    return TRUE;
}


static HICON DofusAppIcon(bool smallIcon, UINT dpi) {
    // Dofus.exe icon group (3.7.14.18).
    const int widthPx = GetSystemMetricsForDpi(smallIcon ? SM_CXSMICON : SM_CXICON, dpi);
    const int heightPx = GetSystemMetricsForDpi(smallIcon ? SM_CYSMICON : SM_CYICON, dpi);
    return static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(103), IMAGE_ICON,
                                         widthPx, heightPx, LR_SHARED));
}


void ResumeWindowIcons(HWND hostWindow, HWND secondaryWindow) {
    for (const auto byteSize : {ICON_BIG, ICON_SMALL}) {
        if (const HICON iconObj = DofusAppIcon(byteSize == ICON_SMALL, GetDpiForWindow(secondaryWindow))) {
            DefWindowProcW(secondaryWindow, WM_SETICON, byteSize, reinterpret_cast<LPARAM>(iconObj));
            continue;
        }
        DWORD_PTR iconObj = 0;
        SendMessageTimeoutW(hostWindow, WM_GETICON, byteSize, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 50, &iconObj);
        if (!iconObj) iconObj = GetClassLongPtrW(hostWindow, byteSize == ICON_BIG ? GCLP_HICON : GCLP_HICONSM);
        if (iconObj) DefWindowProcW(secondaryWindow, WM_SETICON, byteSize, static_cast<LPARAM>(iconObj));
    }
}

HWND CreateSecondaryWindow(int s, int widthPx, int heightPx) {
    const bool isNeutral = IsNeutralUnityHost();
    HWND hostWindow = nullptr;
    if (isNeutral) {
        hostWindow = UnityHostSurface();
        if (!hostWindow) return nullptr;
    } else {
        EnumWindows(FindUnityWindow, reinterpret_cast<LPARAM>(&hostWindow));
        if (hostWindow) unityPrimaryWindow = hostWindow;
    }
    views[s].primaryWindow = hostWindow;
    const DWORD styleA = hostWindow ? static_cast<DWORD>(GetWindowLongPtrW(hostWindow, GWL_STYLE)) : WS_OVERLAPPEDWINDOW;
    const int mode = viewApi.screenMode(nullptr);
    const bool isBorderless = mode == 0 || mode == 1 || ((styleA & WS_POPUP) != 0 && (styleA & WS_CAPTION) == 0);
    const bool isMaximized = !isBorderless && (mode == 2 || (hostWindow && IsZoomed(hostWindow)));
    DWORD style = isBorderless ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    if (isMaximized) style |= WS_MAXIMIZE;
    const UINT dpi = hostWindow ? GetDpiForWindow(hostWindow) : GetDpiForSystem();
    RECT frameRect{0, 0, widthPx, heightPx};
    AdjustWindowRectExForDpi(&frameRect, style, FALSE, 0, dpi);
    LONG frameWidth = frameRect.right - frameRect.left;
    LONG frameHeight = frameRect.bottom - frameRect.top;
    MONITORINFO screenRect{sizeof(MONITORINFO)};
    LONG x = CW_USEDEFAULT;
    LONG y = CW_USEDEFAULT;
    if (GetMonitorInfoW(MonitorFromWindow(hostWindow, MONITOR_DEFAULTTOPRIMARY), &screenRect)) {
        const auto& zone = isBorderless ? screenRect.rcMonitor : screenRect.rcWork;
        const LONG availWidth = zone.right - zone.left;
        const LONG availHeight = zone.bottom - zone.top;
        if (isBorderless) {
            frameWidth = availWidth;
            frameHeight = availHeight;
        } else if (frameWidth > availWidth) {
            frameHeight = MulDiv(frameHeight, availWidth, frameWidth);
            frameWidth = availWidth;
        }
        if (frameHeight > availHeight) {
            frameWidth = MulDiv(frameWidth, availHeight, frameHeight);
            frameHeight = availHeight;
        }
        const LONG offsetVal = (!isBorderless && !isMaximized)
            ? MulDiv((s - 1) * 28, static_cast<int>(dpi ? dpi : 96u), 96) : 0;
        x = std::min(zone.right - frameWidth, zone.left + (availWidth - frameWidth) / 2 + offsetVal);
        y = std::min(zone.bottom - frameHeight, zone.top + (availHeight - frameHeight) / 2 + offsetVal);
    }
    wchar_t title[128]{};
    if (!isNeutral || !GetWindowTextW(hostWindow, title, static_cast<int>(std::size(title)))) {
        _snwprintf_s(title, std::size(title), _TRUNCATE, L"Dofus — Compte %c", static_cast<wchar_t>(SessionLetter(s)));
    }
    const HWND wnd = CreateWindowExW(0, WindowClassName(), title, style,
                                         x, y, frameWidth, frameHeight, nullptr, nullptr, moduleHandle,
                                         reinterpret_cast<LPVOID>(static_cast<INT_PTR>(s)));
    if (wnd) {
        if (hostWindow) ResumeWindowIcons(hostWindow, wnd);
        LogVerbose(isBorderless ? "view=window_borderless" : isMaximized ? "view=window_maximized" : "view=window_normal");
    }
    return wnd;
}


namespace {

void ShowFirstFrame(int s) {
    views[s].hasFrame = true;
    if (!IsNeutralUnityHost()) RevealView(views[s].window);
}

} // namespace


bool OpenView(int s, void* compObj, void* hostCamera, void* hostPanel, void* secondaryCamera, void* secondaryPanel) {
    if (!IsSecondarySession(s)) return false;
    auto& v = views[s];
    if (!ready || GetCurrentThreadId() != mainThread || !viewApiReady || !pointerApiReady || v.textureHandle
        || !primaryHandle || !compObj || !IsSecondarySessionView(s, compObj, hostPanel, secondaryPanel)) {
        return false;
    }
    void* primaryCompositor = viewApi.target(primaryHandle);
    if (!primaryCompositor || primaryCompositor == compObj
        || !viewApi.isAlive(primaryCompositor, nullptr)) {
        return false;
    }
    void* clsPtr = api.objectGetClass(primaryCompositor);
    if (!IsInstanceAlive(compObj, clsPtr) || !DistinctServices(primaryCompositor, compObj, clsPtr)
        || hostCamera == secondaryCamera || hostPanel == secondaryPanel
        || !IsInstanceAlive(hostCamera, viewApi.cameraClass) || !IsInstanceAlive(secondaryCamera, viewApi.cameraClass)
        || !IsInstanceAlive(hostPanel, viewApi.panelClass) || !IsInstanceAlive(secondaryPanel, viewApi.panelClass)) {
        return false;
    }
    void* texture = viewApi.cameraTexture(secondaryCamera, nullptr);
    void* prevTarget = viewApi.panelTexture(secondaryPanel, nullptr);
    void* textureCameraA = viewApi.cameraTexture(hostCamera, nullptr);
    void* hostPanelTexture = viewApi.panelTexture(hostPanel, nullptr);
    const bool reusableTex = texture && viewApi.isAlive(texture, nullptr)
        && prevTarget == texture
        && texture != textureCameraA && texture != hostPanelTexture;
    const int requestedWidth = reusableTex ? viewApi.width(texture, nullptr) : viewApi.cameraWidth(hostCamera, nullptr);
    const int requestedHeight = reusableTex ? viewApi.height(texture, nullptr) : viewApi.cameraHeight(hostCamera, nullptr);
    const auto byteSize = FitViewRenderExtent(requestedWidth, requestedHeight);
    if (!byteSize.width) return false;
    const int width = static_cast<int>(byteSize.width);
    const int height = static_cast<int>(byteSize.height);
    const bool dedicatedTex = reusableTex && width == requestedWidth && height == requestedHeight;
    void* panelObj = pointerApi.panelObj(secondaryPanel, nullptr);
    int pointerCount = 0;
    void* mouse = nullptr;
    pointerApi.initClass(pointerApi.pointerIdClass);
    pointerApi.initClass(pointerApi.mouseTypeClass);
    pointerApi.readStatic(pointerApi.pointerCountField, &pointerCount);
    pointerApi.readStatic(pointerApi.mouseTypeField, &mouse);
    const int ptrId = pointerCount - s;
    if (!panelObj || panelObj == pointerApi.panelObj(hostPanel, nullptr) || !mouse || ptrId < 1
        || pointerApi.panelFromPointer(ptrId, 0, nullptr)) {
        return false;
    }
    void* dataBuf = pointerApi.allocObject(pointerApi.dataClass);
    if (!dataBuf) {
        return false;
    }
    void* exception = nullptr;
    pointerApi.invoke(pointerApi.dataCtor, dataBuf, nullptr, &exception);
    if (exception) {
        return false;
    }
    v.pointerId = ptrId;
    pointerApi.identVal(dataBuf, v.pointerId, nullptr);
    pointerApi.type(dataBuf, mouse, nullptr);
    pointerApi.primaryMouseId(dataBuf, true, nullptr);
    const UINT dpi = GetDpiForSystem();
    const WNDCLASSEXW windowClass{sizeof(WNDCLASSEXW), CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS, ViewWndProc,
                                 0, 0, moduleHandle, DofusAppIcon(false, dpi),
                                 nullptr, nullptr, nullptr, WindowClassName(), DofusAppIcon(true, dpi)};
    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    v.compositorHandle = viewApi.keep(compObj, false);
    v.panelHandle = viewApi.keep(secondaryPanel, false);
    v.primaryPanelHandle = viewApi.keep(hostPanel, false);
    v.pointerDataHandle = viewApi.keep(dataBuf, false);
    v.cameraHandle = viewApi.keep(secondaryCamera, false);
    v.bytes = static_cast<size_t>(width) * height * 4;
    if (!v.compositorHandle || !v.panelHandle || !v.primaryPanelHandle
        || !v.pointerDataHandle || !v.cameraHandle) {
        ReleaseView(s);
        return false;
    }
    if (!dedicatedTex) {
        if (!RetainPreviousTargets(viewApi, v.renderTarget, texture, prevTarget)) {
            LogTargetFailure(s, "target_retention_failed", byteSize);
            ReleaseView(s);
            return false;
        }
        texture = pointerApi.allocObject(viewApi.renderTextureClass);
        if (!texture) {
            LogTargetFailure(s, "texture_alloc_failed", byteSize);
            ReleaseView(s);
            return false;
        }
        v.textureHandle = viewApi.keep(texture, false);
        if (!v.textureHandle) {
            LogTargetFailure(s, "texture_handle_failed", byteSize);
            ReleaseView(s);
            return false;
        }
        v.renderTarget.owned = true;
        if (!CreateRenderTarget(texture, byteSize)) {
            LogTargetFailure(s, "texture_create_failed", byteSize);
            ReleaseView(s);
            return false;
        }
        AttachViewTarget(viewApi, v.renderTarget, texture, secondaryCamera, secondaryPanel);
    } else {
        v.textureHandle = viewApi.keep(texture, false);
        if (!v.textureHandle) {
            LogTargetFailure(s, "texture_handle_failed", byteSize);
            ReleaseView(s);
            return false;
        }
    }
    v.bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    v.bitmap.bmiHeader.biWidth = width;
    v.bitmap.bmiHeader.biHeight = viewApi.graphicsDeviceType(nullptr) == DIRECT3D12 ? height : -height;
    v.bitmap.bmiHeader.biPlanes = 1;
    v.bitmap.bmiHeader.biBitCount = 32;
    // Allocate the DIB pair only for GDI fallback (about 16 MiB per 1080p view).
    LARGE_INTEGER perfFreq{};
    if (!QueryPerformanceFrequency(&perfFreq)) {
        ReleaseView(s, false);
        return false;
    }
    v.counterFrequency = perfFreq.QuadPart;
    v.window = CreateSecondaryWindow(s, width, height);
    if (!v.window) {
        ReleaseView(s, false);
        return false;
    }
    const int gfxType = CurrentGraphicsDeviceType();
    if (!InitializeGpuPresenter(s, v.window, texture, width, height)
        && IsNativeGpuBackend(gfxType)) {
        v.d3d12InitDeferred = true;
    }
    v.openCount = GetTickCount64();
    gpu_trace::Mark(gpu_trace::viewMask, s, true);
    char msg[96]{};
    _snprintf_s(msg, sizeof(msg), _TRUNCATE, "view=attached session=%c resolution=%dx%d gfx=%s",
                SessionLetter(s), width, height, GpuBackendName(gfxType));
    Log(msg);
    return true;
}


// A secondary WM_SIZE never resizes the Unity player. Replay only the two
// synchronous steps of CheckCameraRatio, with Screen bound to this view's RT.
static bool RefreshWorldViewport(int s, void* camera, void* panel, void* texture, bool layoutOnly) {
    const auto& owner = bootstraps[s];
    const auto* session = publishedSessions[s].load(std::memory_order_acquire);
    if (!session || !session->bus || !owner.viewportHandle || !uiApiReady || !pointerApi.invoke
        || !camera || camera != owner.secondaryCamera || !panel || panel != owner.secondaryPanel || texture != owner.texture
        || !viewApi.isAlive(camera, nullptr) || !viewApi.isAlive(panel, nullptr)
        || viewApi.cameraTexture(camera, nullptr) != texture || viewApi.panelTexture(panel, nullptr) != texture) return false;

    void* controller = viewApi.target(owner.viewportHandle);
    const auto& service = uiApi.services[UiApi::viewportIndex];
    if (!controller || api.objectGetClass(controller) != service.clsPtr) return false;
    void* bus = nullptr;
    void* boundCamera = nullptr;
    api.fieldGetValue(controller, service.busField, &bus);
    api.fieldGetValue(controller, uiApi.viewportCameraField, &boundCamera);
    if (bus != session->bus || boundCamera != camera) {
        LogTargetFailure(s, "viewport_owner_mismatch", {static_cast<unsigned>(views[s].bitmap.bmiHeader.biWidth),
                                                        static_cast<unsigned>(ViewHeight(s))});
        return false;
    }

    const auto readRect = uiApi.viewportRect;
    const auto before = readRect && !layoutOnly ? readRect(camera, nullptr) : UnityRect{};
    void* exception = nullptr;
    const auto previous = EnterVisualContext(s);
    __try {
        if (!layoutOnly) pointerApi.invoke(uiApi.viewportApplyRect, controller, nullptr, &exception);
        if (!exception) pointerApi.invoke(uiApi.viewportLayoutBars, controller, nullptr, &exception);
    } __finally {
        LeaveVisualContext(previous);
    }
    if (!layoutOnly || exception) {
        char change[100] = "unavailable";
        if (readRect && !layoutOnly) {
            const auto after = readRect(camera, nullptr);
            _snprintf_s(change, sizeof(change), _TRUNCATE, "%.3f,%.3f,%.3f,%.3f->%.3f,%.3f,%.3f,%.3f",
                        before.x, before.y, before.widthPx, before.heightPx,
                        after.x, after.y, after.widthPx, after.heightPx);
        }
        char message[240]{};
        _snprintf_s(message, sizeof(message), _TRUNCATE,
                    "view=viewport session=%c target=%ldx%ld pixels=%dx%d rect=%s status=%s",
                    SessionLetter(s), views[s].bitmap.bmiHeader.biWidth, ViewHeight(s),
                    viewApi.cameraWidth(camera, nullptr), viewApi.cameraHeight(camera, nullptr), change,
                    exception ? "exception" : "ok");
        Log(message);
    }
    return !exception;
}

void FinishViewRender(int s) {
    if (!IsSecondarySession(s) || D3D12DeviceLost()) return;
    auto& v = views[s];
    if (v.readbackFailed || !v.window || IsIconic(v.window)) return;
    if (!v.shouldRenderFrame && v.hasFrame && GetForegroundWindow() != v.window) return;
    void* panelObj = CurrentSecondaryPanel(s);
    if (!panelObj) return;
    void* texture = viewApi.target(v.textureHandle);
    if (!ValidateViewTexture(viewApi, s, texture, v.bitmap.bmiHeader.biWidth, ViewHeight(s))) {
        v.readbackFailed = true;
        return;
    }
    PerfSectionGuard secondaryPanelGuard(PerfSection::SecondaryPanelRender);
    viewApi.renderPanel(panelObj, true, nullptr);
    // The D3D12 copy expects this exact target to have just received the UI pass.
    // A rebuild can replace the panel's target during composition.
    if (IsD3D12PresenterActive(s)) {
        void* settings = viewApi.target(v.panelHandle);
        if (!settings || !viewApi.isAlive(settings, nullptr) || viewApi.panelTexture(settings, nullptr) != texture) {
            InvalidateD3D12Source(s);
            return;
        }
    }
    // resolvedStyle may still describe the previous target until the panel has rendered.
    if (v.viewportAfterLayout) {
        if (ShouldAttemptViewportRetry(v.viewportLayoutRetries)) {
            if (RefreshWorldViewport(s, viewApi.target(v.cameraHandle), viewApi.target(v.panelHandle), texture, true)) {
                v.viewportAfterLayout = false;
                v.viewportLayoutRetries = 0;
            } else {
                v.viewportLayoutRetries = AdvanceViewportRetry(v.viewportLayoutRetries);
                if (v.viewportLayoutRetries == VIEWPORT_FAST_RETRY_LIMIT) {
                    char msg[96]{};
                    _snprintf_s(msg, sizeof(msg), _TRUNCATE, "view=viewport_layout_retry_backoff session=%c", SessionLetter(s));
                    LogVerbose(msg);
                }
            }
        } else {
            v.viewportLayoutRetries = AdvanceViewportRetry(v.viewportLayoutRetries);
        }
    }
    if (IsSecondaryMapVisible(s) && !v.loggedUiOnMap) {
        v.loggedUiOnMap = true;
        LogVerbose("ui=panel_composed_after_map");
    }

    if (v.d3d12InitDeferred && !IsGpuPresenterActive(s)) {
        const ULONGLONG nowTick = GetTickCount64();
        if (nowTick >= v.nextD3D12RetryMs) {
            const char* reasonStr = nullptr;
            if (InitializeGpuPresenter(s, v.window, texture, v.bitmap.bmiHeader.biWidth, ViewHeight(s), &reasonStr)) {
                v.d3d12InitDeferred = false;
                v.d3d12InitAttempts = 0;
                v.nextD3D12RetryMs = 0;
            } else if (++v.d3d12InitAttempts >= 15) {
                v.d3d12InitDeferred = false;
                if (!v.loggedD3D12Failure) {
                    v.loggedD3D12Failure = true;
                    char message[96]{};
                    _snprintf_s(message, sizeof(message), _TRUNCATE, "view=%s session=%c",
                                reasonStr ? reasonStr : "gpu_presenter_unavailable", SessionLetter(s));
                    Log(message);
                }
            } else {
                // Give the driver time to recover from a reset or resize.
                v.nextD3D12RetryMs = nowTick + (v.d3d12Recoveries > 0 ? 500ULL : 100ULL);
            }
        }
    }
    if (ScheduleGpuPresentation(s, texture)) return;

    if (!viewApi.request || v.readbackCount >= MAX_READBACKS) return;
    const Readback req = viewApi.request(texture, 0, BGRA32, nullptr, nullptr);
    if (!req.pointer) {
        if (!v.loggedSkippedReadback) {
            v.loggedSkippedReadback = true;
            Log("view=gpu_readback_unavailable");
        }
        return;
    }
    const size_t slot = (v.readbackHead + v.readbackCount) % MAX_READBACKS;
    v.readbacks[slot] = req;
    ++v.readbackCount;
    if (!v.hasFrame && v.readbackCount == 1) LogVerbose("view=gpu_composition_before_readback");
}


void UpdateView(int s, const ViewFrame& frame) {
    if (!IsSecondarySession(s)) return;
    auto& v = views[s];
    if (!v.textureHandle) {
        return;
    }
    if (v.readbackFailed || !v.window) {
        ReleaseView(s);
        return;
    }
    void* compObj = viewApi.target(v.compositorHandle);
    void* texture = viewApi.target(v.textureHandle);
    void* camera = viewApi.target(v.cameraHandle);
    if (!viewApi.isAlive(texture, nullptr)) {
        LogTargetFailure(s, "texture_lost", {static_cast<unsigned>(v.bitmap.bmiHeader.biWidth),
                                             static_cast<unsigned>(ViewHeight(s))});
        ReleaseView(s);
        return;
    }
    if (!viewApi.isAlive(compObj, nullptr)
        || !IsInstanceAlive(camera, viewApi.cameraClass)) {
        ReleaseView(s);
        return;
    }
    if (!v.hasFrame && GetTickCount64() - v.openCount >= 30000) {
        Log("view=first_frame_timeout");
        ReleaseView(s);
        return;
    }
    MaintainSecondaryCameraActive(s);
    if (SessionMapFocus(s)) {
        HCURSOR iterCursor = CurrentUnityCursor();
        HCURSOR effectiveVal = iterCursor ? iterCursor : LoadCursorW(nullptr, IDC_ARROW);
        if (effectiveVal != v.lastCursor) {
            POINT pt{};
            if (GetCursorPos(&pt) && WindowFromPoint(pt) == v.window) {
                SetCursor(effectiveVal);
            }
            v.lastCursor = effectiveVal;
        }
    }
    void* panelSettings = viewApi.target(v.panelHandle);
    const ULONGLONG nowMs = GetTickCount64();
    if (v.replacedTextureHandle && nowMs >= v.releaseReplacedTextureMs && CanRetireD3D12Source(s)) {
        void* prevTexture = viewApi.target(v.replacedTextureHandle);
        if (prevTexture && viewApi.isAlive(prevTexture, nullptr)) {
            viewApi.destroyObject(prevTexture, nullptr);
        }
        viewApi.release(v.replacedTextureHandle);
        v.replacedTextureHandle = nullptr;
        v.releaseReplacedTextureMs = 0;
    }
    const bool resizeDebounceReady = v.lastClientResizeMs != 0
        && (nowMs - v.lastClientResizeMs) >= 350ULL;
    const bool resizeRetryReady = v.nextResizeRetryMs != 0
        && nowMs >= v.nextResizeRetryMs;
    if (v.hasFrame && IsGpuPresenterActive(s) && !D3D12DeviceLost() && !v.replacedTextureHandle && !IsIconic(v.window)
        && (resizeDebounceReady || resizeRetryReady)) {
        v.lastClientResizeMs = 0;
        v.nextResizeRetryMs = 0;
        if (v.targetClientWidth >= 320 && v.targetClientHeight >= 200) {
            const auto newSize = FitViewRenderExtent(
                static_cast<int>(v.targetClientWidth), static_cast<int>(v.targetClientHeight));
            if (newSize.width > 0
                && (static_cast<int>(newSize.width) != v.bitmap.bmiHeader.biWidth
                    || static_cast<int>(newSize.height) != ViewHeight(s))) {
                void* newTexture = pointerApi.allocObject(viewApi.renderTextureClass);
                if (newTexture && CreateRenderTarget(newTexture, newSize)) {
                    if (void* newHandle = viewApi.keep(newTexture, false)) {
                        InvalidateD3D12Source(s);
                        viewApi.setCameraTarget(camera, newTexture, nullptr);
                        if (viewApi.isAlive(panelSettings, nullptr)) {
                            viewApi.setPanelTarget(panelSettings, newTexture, nullptr);
                        }
                        if (bootstraps[s].texture == texture) {
                            bootstraps[s].texture = newTexture;
                        }
                        if (v.renderTarget.owned) {
                            v.replacedTextureHandle = v.textureHandle;
                            v.releaseReplacedTextureMs = nowMs + 500ULL;
                        } else {
                            // The first target may belong to Unity. Restore it on detach,
                            // and only destroy the textures this view allocated.
                            v.renderTarget.borrowedBeforeResize = v.textureHandle;
                            v.renderTarget.owned = true;
                        }
                        v.textureHandle = newHandle;
                        texture = newTexture;
                        // A later GDI fallback must allocate for the new byte count.
                        ReleaseViewDibBuffers(s);
                        v.displayedBuffer = 0;
                        v.bitmap.bmiHeader.biWidth = static_cast<LONG>(newSize.width);
                        const LONG height = static_cast<LONG>(newSize.height);
                        v.bitmap.bmiHeader.biHeight = v.bitmap.bmiHeader.biHeight < 0 ? -height : height;
                        v.bytes = static_cast<size_t>(newSize.width) * newSize.height * 4;
                        v.viewportPending = true;
                        v.viewportRetries = 0;
                        v.viewportLayoutRetries = 0;
                        v.textureResizeRetries = 0;
                        v.nextResizeRetryMs = 0;
                        char msg[96]{};
                        _snprintf_s(msg, sizeof(msg), _TRUNCATE,
                                    "view=texture_resized session=%c size=%ux%u",
                                    SessionLetter(s), newSize.width, newSize.height);
                        LogVerbose(msg);
                    } else {
                        if (viewApi.isAlive(newTexture, nullptr)) {
                            viewApi.destroyObject(newTexture, nullptr);
                        }
                        if (++v.textureResizeRetries < 3u) {
                            v.nextResizeRetryMs = nowMs + 150ULL;
                        }
                    }
                } else {
                    if (newTexture && viewApi.isAlive(newTexture, nullptr)) {
                        viewApi.destroyObject(newTexture, nullptr);
                    }
                    LogTargetFailure(s, "texture_resize_failed", newSize);
                    if (++v.textureResizeRetries < 3u) {
                        v.nextResizeRetryMs = nowMs + 150ULL;
                    }
                }
            }
        }
    }
    if (viewApi.isAlive(panelSettings, nullptr) && viewApi.panelTexture(panelSettings, nullptr) != texture) {
        viewApi.setPanelTarget(panelSettings, texture, nullptr);
    }
    if (v.viewportPending) {
        if (ShouldAttemptViewportRetry(v.viewportRetries)) {
            if (RefreshWorldViewport(s, camera, panelSettings, texture, false)) {
                v.viewportPending = false;
                v.viewportRetries = 0;
                v.viewportAfterLayout = true;
                v.viewportLayoutRetries = 0;
            } else {
                v.viewportRetries = AdvanceViewportRetry(v.viewportRetries);
                if (v.viewportRetries == VIEWPORT_FAST_RETRY_LIMIT) {
                    char msg[96]{};
                    _snprintf_s(msg, sizeof(msg), _TRUNCATE, "view=viewport_retry_backoff session=%c", SessionLetter(s));
                    LogVerbose(msg);
                }
            }
        } else {
            v.viewportRetries = AdvanceViewportRetry(v.viewportRetries);
        }
    }

    auto presentation = GetGpuPresentationStatus(s);
    if (presentation.failed) {
        CloseGpuPresenter(s);
        // The replacement presenter counts from zero. Exclude the recovery
        // interval from partial FPS samples.
        v.lastPresentedImages = 0;
        v.frameSample.Interrupt();
        v.foregroundSample.Interrupt();
        presentation = {};
        // The 3.8 client lacks AsyncGPUReadback.Request. A transient GPU presenter failure
        // would leave the view blank without a retry.
        const int gfxType = CurrentGraphicsDeviceType();
        if (D3D12DeviceLost()) {
            v.d3d12InitDeferred = false;
        } else if (IsNativeGpuBackend(gfxType) && v.d3d12Recoveries < 8) {
            ++v.d3d12Recoveries;
            v.d3d12InitDeferred = true;
            v.d3d12InitAttempts = 0;
            v.nextD3D12RetryMs = GetTickCount64() + 500ULL;
            Log(gfxType == DIRECT3D11 ? "view=d3d11_recovery" : "view=d3d12_recovery");
        } else {
            Log(gfxType == DIRECT3D11 ? "view=d3d11_fallback_gdi" : "view=d3d12_fallback_gdi");
        }
    }

    const bool fgSession = frame.focusedSession == s;
    if (!fgSession) v.foregroundSample.Interrupt();
    const bool modeD3D12 = presentation.active;
    if (modeD3D12) {
        const auto presentedCount = presentation.imagesPresented;
        if (presentedCount > v.lastPresentedImages) {
            const auto deltaImages = presentedCount - v.lastPresentedImages;
            v.lastPresentedImages = presentedCount;
            if (!v.hasFrame) {
                ShowFirstFrame(s);
                char msg[80]{};
                _snprintf_s(msg, sizeof(msg), _TRUNCATE, "view=first_frame session=%c", SessionLetter(s));
                Log(msg);
            }
            RecordPresentedFrames(s, fgSession, deltaImages);
        }
    } else {
        bool hasNewFrame = false;
        Readback lastCompleted{};
        while (v.readbackCount > 0) {
            auto& headIdx = v.readbacks[v.readbackHead];
            const bool error = viewApi.hasError(&headIdx, nullptr);
            if (!error && !viewApi.done(&headIdx, nullptr)) break;
            Readback currVal = headIdx;
            v.readbackHead = (v.readbackHead + 1) % MAX_READBACKS;
            --v.readbackCount;
            if (error || viewApi.layers(&currVal, nullptr) != 1
                || viewApi.layerBytes(&currVal, nullptr) != static_cast<int>(v.bytes)) {
                if (!v.loggedSkippedReadback) {
                    v.loggedSkippedReadback = true;
                    Log("view=gpu_readback_skipped");
                }
                continue;
            }
            lastCompleted = currVal;
            hasNewFrame = true;
        }
        if (hasNewFrame && EnsureViewDibBuffers(s)) {
            const void* pixels = viewApi.pixels(&lastCompleted, 0, nullptr);
            if (pixels) {
                const size_t bgView = 1u - v.displayedBuffer;
                std::memcpy(v.dibBuffers[bgView].pixels, pixels, v.bytes);
                v.displayedBuffer = bgView;
                if (!v.hasFrame) {
                    ShowFirstFrame(s);
                    char msg[64]{};
                    _snprintf_s(msg, sizeof(msg), _TRUNCATE, "view=first_frame session=%c", SessionLetter(s));
                    Log(msg);
                }
                if (v.window && !IsIconic(v.window)) {
                    if (HDC dc = GetDC(v.window)) {
                        RECT bounds{};
                        GetClientRect(v.window, &bounds);
                        PaintViewImage(s, dc, bounds, false);
                        ReleaseDC(v.window, dc);
                    }
                }
                RecordPresentedFrames(s, fgSession, 1);
            }
        }
    }
    const bool readyForRender = modeD3D12 || v.readbackCount < MAX_READBACKS;
    const bool shouldRender = readyForRender && frame.presentation.render.test(s - FIRST_SECONDARY_SESSION);
    v.shouldRenderFrame = shouldRender;
    if (viewApi.activeCameraGetter(camera, nullptr) != shouldRender) viewApi.activeCamera(camera, shouldRender, nullptr);
}


void StopViewOnException(int s) {
    Log("view=native_exception");
    __try {
        ReleaseView(s, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("view=release_interrupted");
    }
}


void InitializeUnityCursor() {
    if (unityCursorManagerSlot || !worldApi.resolveIcall) return;
    // In UnityPlayer, SetCursor_Injected calls GetCursorManager (E8 rel32, 48 8B F0).
    // The getter reads g_CursorManager via RIP-relative MOV. The active HCURSOR is at +0x18.
    const auto* setCursor = static_cast<const std::uint8_t*>(
        worldApi.resolveIcall("UnityEngine.Cursor::SetCursor_Injected"));
    if (!setCursor) return;
    __try {
        const std::uint8_t* callSite = nullptr;
        for (std::size_t off = 0x10; off <= 0x60; ++off) {
            if (setCursor[off] == 0xe8 && setCursor[off + 5] == 0x48
                && setCursor[off + 6] == 0x8b && setCursor[off + 7] == 0xf0) {
                callSite = setCursor + off;
                break;
            }
        }
        if (!callSite) return;
        std::int32_t dispCall = 0;
        std::memcpy(&dispCall, callSite + 1, sizeof(dispCall));
        const auto* getMgr = callSite + 5 + dispCall;
        if (getMgr[0] != 0x48 || getMgr[1] != 0x83 || getMgr[2] != 0xec
            || getMgr[4] != 0x48 || getMgr[5] != 0x8b || getMgr[6] != 0x05
            || getMgr[11] != 0x48 || getMgr[12] != 0x85 || getMgr[13] != 0xc0) {
            return;
        }
        std::int32_t dispMgr = 0;
        std::memcpy(&dispMgr, getMgr + 7, sizeof(dispMgr));
        unityCursorManagerSlot = reinterpret_cast<void* const*>(getMgr + 11 + dispMgr);
        LogVerbose("view=unity_cursor_manager_resolved");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        unityCursorManagerSlot = nullptr;
    }
}


HCURSOR CurrentUnityCursor() {
    if (!unityCursorManagerSlot) return nullptr;
    const auto* mgr = static_cast<const std::uint8_t*>(*unityCursorManagerSlot);
    if (!mgr) return nullptr;
    HCURSOR iterCursor = nullptr;
    std::memcpy(&iterCursor, mgr + 0x18, sizeof(iterCursor));
    return iterCursor;
}


UnityRect SessionRenderZone(int s) {
    if (!IsSecondarySession(s)) return {};
    const auto& v = views[s];
    if (v.bitmap.bmiHeader.biWidth > 0 && ViewHeight(s) > 0) {
        return {0.0f, 0.0f, static_cast<float>(v.bitmap.bmiHeader.biWidth), static_cast<float>(ViewHeight(s))};
    }
    if (bootstraps[s].texture) {
        return {0.0f, 0.0f, static_cast<float>(viewApi.width(bootstraps[s].texture, nullptr)),
                            static_cast<float>(viewApi.height(bootstraps[s].texture, nullptr))};
    }
    return {};
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
