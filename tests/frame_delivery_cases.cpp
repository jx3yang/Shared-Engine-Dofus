#include "input/input_state.h"
#include "presentation/renderers/d3d12_presenter.h"
#include "presentation/view_state.h"
#include "presentation/win32_view.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "world/map_state.h"
#include "world/world_state.h"
#include "display_fixture.h"
#include "presentation/renderers/gdi_presenter.h"
#include "test_check.h"

#include <algorithm>
#include <array>
#include <cstdint>

namespace shared_engine {

void SetPresenterStatus(bool failed, std::uint64_t frames);
void ExpectSwapTarget(int slot, unsigned width, unsigned height);
void SetOfflineSurface(HWND window);

namespace {

constexpr int slot = 1;
constexpr int width = 8, height = 4;
constexpr int bytes = width * height * 4;
struct Texture {
    int w = width, h = height;
    bool destroyed = false;
};
struct Capture {
    bool ready = true, failed = false;
    int layers = 1, size = bytes;
    std::array<std::uint32_t, width * height> pixels{};
};

Texture original, replacement;
int camera{}, primary{}, secondary{}, canvas{}, compositor{};
void* panelTarget = &original;
void* cameraTarget = &original;
bool cameraOn{}, allowCreation{}, allowRetention{};
int renderCount{}, requested{}, copied{}, cameraChanges{}, releasedOld{};
std::array<Capture, 8> captures{};
auto& view = views[slot];

HWND MakeWindow(DWORD style = WS_POPUP, int index = slot) {
    WNDCLASSW cls{};
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpfnWndProc = ViewWndProc;
    cls.lpszClassName = L"SharedEngine.OfflineView";
    CHECK(RegisterClassW(&cls) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE, cls.lpszClassName, L"", style,
        0, 0, 64, 32, nullptr, nullptr, cls.hInstance, reinterpret_cast<void*>(static_cast<INT_PTR>(index)));
    CHECK(window && GetWindowLongPtrW(window, GWLP_USERDATA) == index && !IsWindowVisible(window));
    views[index].window = window;
    return window;
}

ViewFrame SetupFrame(DWORD style = WS_POPUP) {
    MakeWindow(style);
    view.hasFrame = true;
    view.compositorHandle = &compositor;
    view.cameraHandle = &camera;
    view.textureHandle = &original;
    view.panelHandle = &secondary;
    view.primaryPanelHandle = &primary;
    view.bytes = bytes;
    auto& header = view.bitmap.bmiHeader;
    header.biSize = sizeof(header);
    header.biWidth = width;
    header.biHeight = -height;
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    viewApi.cameraClass = &camera;
    viewApi.panelClass = &primary;
    api.objectGetClass = [](void* obj) -> void* { return obj == &camera ? &camera : &primary; };
    viewApi.panelTexture = [](void*, const void*) { return panelTarget; };
    viewApi.setPanelTarget = [](void*, void* t, const void*) { panelTarget = t; };
    viewApi.setCameraTarget = [](void*, void* t, const void*) { cameraTarget = t; };
    viewApi.activeCameraGetter = [](void*, const void*) { return cameraOn; };
    viewApi.activeCamera = [](void*, bool on, const void*) { ++cameraChanges; cameraOn = on; };
    viewApi.width = [](void* t, const void*) { return static_cast<Texture*>(t)->w; };
    viewApi.height = [](void* t, const void*) { return static_cast<Texture*>(t)->h; };
    viewApi.release = [](void* h) { if (h == &original) ++releasedOld; };
    viewApi.destroyObject = [](void* t, const void*) {
        auto& texture = *static_cast<Texture*>(t);
        CHECK(!texture.destroyed);
        texture.destroyed = true;
    };
    pointerApi.panelObj = [](void* settings, const void*) -> void* {
        return settings == &secondary ? &canvas : &primary;
    };
    viewApi.renderPanel = [](void* p, bool force, const void*) { CHECK(p == &canvas && force); ++renderCount; };
    ViewFrame frame{};
    frame.presentation.render.set(slot - FIRST_SECONDARY_SESSION);
    return frame;
}

void InstallReadbacks() {
    viewApi.request = [](void* t, int mip, int format, void*, const void*) {
        CHECK(t == &original && !mip && format == BGRA32);
        CHECK(requested < static_cast<int>(captures.size()));
        auto& capture = captures[requested++];
        capture.pixels.fill(0xff001000u + requested);
        return Readback{&capture, requested};
    };
    viewApi.hasError = [](Readback* r, const void*) { return static_cast<Capture*>(r->pointer)->failed; };
    viewApi.done = [](Readback* r, const void*) { return static_cast<Capture*>(r->pointer)->ready; };
    viewApi.layerBytes = [](Readback* r, const void*) { return static_cast<Capture*>(r->pointer)->size; };
    viewApi.layers = [](Readback* r, const void*) { return static_cast<Capture*>(r->pointer)->layers; };
    viewApi.pixels = [](Readback* r, int layer, const void*) -> void* {
        CHECK(layer == 0);
        ++copied;
        return static_cast<Capture*>(r->pointer)->pixels.data();
    };
}

void ExpectImage(const Capture& capture) {
    auto* pixels = static_cast<const std::uint32_t*>(view.dibBuffers[view.displayedBuffer].pixels);
    CHECK(pixels && std::equal(capture.pixels.begin(), capture.pixels.end(), pixels));
}

} // namespace

void CheckWindowCreation() {
    static int host{}, hostCamera{}, pointer{}, mouse{}, count{}, handles{};
    static bool clear = true, occupied{}, constructorError{};
    static const void* allocationFailure{};
    static void* retentionFailure{};
    moduleHandle = GetModuleHandleW(nullptr);
    const HWND surface = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Offline", WS_POPUP,
        0, 0, 640, 360, nullptr, nullptr, moduleHandle, nullptr);
    CHECK(surface);
    SetOfflineSurface(surface);
    ready = true;
    viewApiReady = pointerApiReady = true;
    primaryHandle = &host;
    SecondarySession session{};
    session.compObj = &compositor;
    session.hostDocument = &primary;
    session.secondaryDocument = &secondary;
    publishedSessions[slot].store(&session);
    sessionApi.documentPanelSettings = [](void* doc, const void*) { return doc; };
    api.objectGetClass = [](void* obj) -> void* {
        if (obj == &camera || obj == &hostCamera) return &camera;
        if (obj == &primary || obj == &secondary) return &primary;
        return &host;
    };
    api.classGetFieldFromName = [](void* type, const char*) { return type; };
    api.fieldGetValue = [](void* obj, void*, void* out) { *static_cast<void**>(out) = obj; };
    viewApi.cameraClass = &camera;
    viewApi.panelClass = &primary;
    viewApi.cameraTexture = [](void* obj, const void*) { return obj == &camera ? cameraTarget : &original; };
    viewApi.panelTexture = [](void* obj, const void*) { return obj == &secondary ? panelTarget : &original; };
    viewApi.cameraWidth = [](void*, const void*) { return 640; };
    viewApi.cameraHeight = [](void*, const void*) { return 360; };
    viewApi.width = [](void* obj, const void*) { return static_cast<Texture*>(obj)->w; };
    viewApi.height = [](void* obj, const void*) { return static_cast<Texture*>(obj)->h; };
    viewApi.setCameraTarget = [](void*, void* tex, const void*) { cameraTarget = tex; };
    viewApi.setPanelTarget = [](void*, void* tex, const void*) { panelTarget = tex; };
    viewApi.setClearColor = [](void*, const void*) { return clear; };
    viewApi.setClearFlags = [](void*, bool value, const void*) { clear = value; };
    viewApi.screenMode = [](const void*) { return 3; };
    viewApi.graphicsDeviceType = [](const void*) { return 0; };
    viewApi.keep = [](void* obj, bool) -> void* {
        if (obj == retentionFailure) return nullptr;
        ++handles;
        return obj;
    };
    viewApi.release = [](void*) { CHECK(--handles >= 0); };
    viewApi.renderTextureClass = &replacement;
    viewApi.constructTexture = [](void* t, int w, int h, int, const void*) {
        CHECK(t == &replacement);
        replacement = {w, h, false};
    };
    viewApi.createTexture = [](void*, const void*) { return allowCreation; };
    viewApi.destroyObject = [](void* t, const void*) {
        CHECK(t == &replacement && !replacement.destroyed);
        replacement.destroyed = true;
    };
    pointerApi.initClass = [](void*) {};
    pointerApi.pointerCountField = &count;
    pointerApi.mouseTypeField = &mouse;
    pointerApi.readStatic = [](void* field, void* out) {
        if (field == &count) *static_cast<int*>(out) = 8;
        else { CHECK(field == &mouse); *static_cast<void**>(out) = &mouse; }
    };
    pointerApi.panelObj = [](void* settings, const void*) { return settings; };
    pointerApi.panelFromPointer = [](int, int, const void*) -> void* { return occupied ? &host : nullptr; };
    pointerApi.dataClass = &pointer;
    pointerApi.allocObject = [](const void* type) {
        return type == allocationFailure ? nullptr : const_cast<void*>(type);
    };
    pointerApi.invoke = [](const void*, void*, void**, void** error) -> void* {
        if (constructorError) *error = &pointer;
        return nullptr;
    };
    pointerApi.identVal = [](void* obj, int id, const void*) { CHECK(obj == &pointer && id == 7); };
    pointerApi.type = [](void*, void* type, const void*) { CHECK(type == &mouse); };
    pointerApi.primaryMouseId = [](void*, bool value, const void*) { CHECK(value); };
    auto open = [] { return OpenView(slot, &compositor, &hostCamera, &primary, &camera, &secondary); };
    occupied = true;
    CHECK(!open() && !handles && !view.window);
    occupied = false;
    auto expectRollback = [&] {
        CHECK(!open() && !handles && !view.window && !view.textureHandle);
        CHECK(clear && cameraTarget == &original && panelTarget == &original && !original.destroyed);
    };
    constructorError = true;
    expectRollback();
    constructorError = false;
    for (const void* type : {pointerApi.dataClass, viewApi.renderTextureClass}) {
        allocationFailure = type;
        expectRollback();
    }
    allocationFailure = nullptr;
    for (void* object : {static_cast<void*>(&camera), static_cast<void*>(&original), static_cast<void*>(&replacement)}) {
        retentionFailure = object;
        expectRollback();
    }
    retentionFailure = nullptr;
    CHECK(!open() && replacement.destroyed && !handles && !view.window);
    CHECK(cameraTarget == &original && panelTarget == &original && clear);
    allowCreation = true;
    CHECK(open() && !open());
    CHECK(view.window && !IsWindowVisible(view.window) && !view.hasFrame);
    CHECK(view.renderTarget.owned && !clear && cameraTarget == &replacement && panelTarget == &replacement);
    const auto bounds = SessionRenderZone(slot);
    CHECK(bounds.widthPx == 640 && bounds.heightPx == 360 && view.bytes == 640 * 360 * 4);
    ReleaseView(slot);
    CHECK(!handles && clear && replacement.destroyed && cameraTarget == &original && panelTarget == &original);

    Texture borrowed{320, 200, false};
    cameraTarget = panelTarget = &borrowed;
    retentionFailure = &borrowed;
    CHECK(!open() && !handles && !view.window && !borrowed.destroyed);
    retentionFailure = nullptr;
    CHECK(open() && !view.renderTarget.owned && view.textureHandle == &borrowed);
    CHECK(view.bytes == 320 * 200 * 4 && clear);
    ReleaseView(slot);
    CHECK(!handles && cameraTarget == &borrowed && panelTarget == &borrowed && !borrowed.destroyed);
    publishedSessions[slot].store(nullptr);
    SetOfflineSurface(nullptr);
    CHECK(DestroyWindow(surface));
}

void CheckFrameDelivery() {
    auto frame = SetupFrame();
    InstallReadbacks();
    panelTarget = nullptr;
    UpdateView(slot, frame);
    CHECK(cameraOn && view.shouldRenderFrame && panelTarget == &original);
    captures[0].ready = false;
    for (size_t i = 0; i < MAX_READBACKS; ++i) FinishViewRender(slot);
    CHECK(requested == 3 && renderCount == 3);
    UpdateView(slot, frame);
    CHECK(!cameraOn && !view.shouldRenderFrame && !copied && view.readbackCount == MAX_READBACKS);
    FinishViewRender(slot);
    CHECK(requested == 3 && renderCount == 3);

    captures[0].ready = true;
    captures[2].ready = false;
    UpdateView(slot, frame);
    CHECK(cameraOn && view.readbackCount == 1 && copied == 1);
    ExpectImage(captures[1]);
    const auto firstBuffer = view.displayedBuffer;
    FinishViewRender(slot);
    FinishViewRender(slot);
    captures[2].failed = true;
    captures[3].layers = 2;
    captures[4].size = bytes - 1;
    UpdateView(slot, frame);
    CHECK(!view.readbackCount && view.displayedBuffer == firstBuffer && copied == 1);
    ExpectImage(captures[1]);

    FinishViewRender(slot);
    frame.presentation.render.reset();
    UpdateView(slot, frame);
    CHECK(!cameraOn && cameraChanges == 4 && view.displayedBuffer != firstBuffer && copied == 2);
    ExpectImage(captures[5]);
    frame.presentation.render.set();
    UpdateView(slot, frame);
    original.w += 1;
    FinishViewRender(slot);
    CHECK(view.readbackFailed && requested == 6);
    UpdateView(slot, frame);
    CHECK(!view.window && !view.textureHandle && !view.dibBuffers[0].pixels && !view.dibBuffers[1].pixels);
    CHECK(!original.destroyed && releasedOld == 1);
}

void CheckResizeRecovery() {
    const auto frame = SetupFrame();
    view.renderTarget.owned = true; // This test checks retirement of a view-created target.
    view.bitmap.bmiHeader.biHeight = height; // D3D12 bottom-up DIB
    CHECK(EnsureViewDibBuffers(slot));
    view.displayedBuffer = 1;
    SetPresenterStatus(false, 12);
    bootstraps[slot].texture = &original;
    viewApi.graphicsDeviceType = [](const void*) { return DIRECT3D12; };
    static int allocAttempts{};
    allocAttempts = 0;
    pointerApi.allocObject = [](const void*) -> void* {
        ++allocAttempts;
        replacement = {};
        return &replacement;
    };
    viewApi.constructTexture = [](void* obj, int w, int h, int depth, const void*) {
        CHECK(obj == &replacement && depth == 24);
        replacement.w = w;
        replacement.h = h;
    };
    viewApi.createTexture = [](void*, const void*) { return allowCreation; };
    viewApi.keep = [](void* obj, bool) { return allowRetention ? obj : nullptr; };

    // Verify retry deadline respects 150ms backoff without unsigned wrap for both creation and keep failures.
    display.window = view.window;
    display.now = 10'000;
    SendMessageW(view.window, WM_SIZE, SIZE_RESTORED, MAKELPARAM(800, 450));
    display.now += 350;
    UpdateView(slot, frame);
    CHECK(allocAttempts == 1 && replacement.destroyed && view.textureResizeRetries == 1
          && view.nextResizeRetryMs == 10'500 && view.lastClientResizeMs == 0);
    display.now += 16;
    UpdateView(slot, frame);
    CHECK(allocAttempts == 1);
    display.now = 10'499;
    UpdateView(slot, frame);
    CHECK(allocAttempts == 1);
    allowCreation = true;
    display.now = 10'500;
    UpdateView(slot, frame);
    CHECK(allocAttempts == 2 && replacement.destroyed && view.textureResizeRetries == 2
          && view.nextResizeRetryMs == 10'650 && panelTarget == &original && !view.replacedTextureHandle);
    display.now = 10'649;
    UpdateView(slot, frame);
    CHECK(allocAttempts == 2);
    allowRetention = true;
    CHECK(view.dibBuffers[0].pixels && view.dibBuffers[1].pixels);
    display.now = 10'650;
    UpdateView(slot, frame);
    CHECK(allocAttempts == 3 && !replacement.destroyed && replacement.w == 800 && replacement.h == 450
          && view.textureResizeRetries == 0 && view.nextResizeRetryMs == 0);
    CHECK(view.bitmap.bmiHeader.biHeight == 450);
    CHECK(!view.dibBuffers[0].pixels && !view.dibBuffers[1].pixels && view.displayedBuffer == 0);
    CHECK(view.bytes == 800 * 450 * 4 && view.textureHandle == &replacement);
    CHECK(cameraTarget == &replacement && panelTarget == &replacement && bootstraps[slot].texture == &replacement);
    CHECK(view.replacedTextureHandle == &original && !original.destroyed && !releasedOld);
    CHECK(view.lastPresentedImages == 12);
    view.releaseReplacedTextureMs = 0;
    UpdateView(slot, frame);
    CHECK(original.destroyed && releasedOld == 1 && !view.replacedTextureHandle);
    display = {};

    SetPresenterStatus(true, 12);
    UpdateView(slot, frame);
    CHECK(view.d3d12InitDeferred && view.d3d12Recoveries == 1 && !GetD3D12PresentationStatus(slot).active);
    CHECK(view.lastPresentedImages == 0);
    // Force the recovery deadline without sleeps, with the graphics device unavailable.
    viewApi.graphicsDeviceType = [](const void*) { return 0; };
    view.nextD3D12RetryMs = UINT64_MAX;
    FinishViewRender(slot);
    CHECK(!view.d3d12InitAttempts);
    for (unsigned attempt = 1; attempt <= 15; ++attempt) {
        view.nextD3D12RetryMs = 0;
        FinishViewRender(slot);
        CHECK(view.d3d12InitAttempts == attempt && view.d3d12InitDeferred == (attempt < 15));
        if (attempt < 15) CHECK(view.nextD3D12RetryMs != 0);
    }
    CHECK(view.loggedD3D12Failure && !view.readbackFailed && view.window);
    viewApi.graphicsDeviceType = [](const void*) { return DIRECT3D12; };
    SetPresenterStatus(false, 1);
    UpdateView(slot, frame);
    CHECK(view.lastPresentedImages == 1);
    view.d3d12Recoveries = 8;
    SetPresenterStatus(true, 12);
    UpdateView(slot, frame);
    CHECK(!view.d3d12InitDeferred && !GetD3D12PresentationStatus(slot).active);
    ReleaseView(slot);
    CHECK(releasedOld == 1);
}

HWND MakeWarpWindow() {
    view.bitmap.bmiHeader.biWidth = 16;
    view.bitmap.bmiHeader.biHeight = 8;
    return MakeWindow();
}

static void CheckResizedMapInput() {
    static int frustum, conversions;
    auto& world = worlds[slot];
    world.created = world.show = true;
    worldApi.frameCount = [] { return 12; };
    worldApi.panelRootElement = [](void*, const void*) -> void* { return &canvas; };
    worldApi.elementWorldBound = [](void* item, const void*) {
        return item == &canvas ? UnityRect{0, 0, 1920, 1040} : UnityRect{0, 0, 100, 100};
    };
    worldApi.pointerCaptured = [](void*, int, const void*) -> void* { return nullptr; };
    worldApi.pickElement = [](void*, Vec2 p, int, const void*) -> void* {
        return p.x < 100 && p.y < 100 ? &secondary : &canvas;
    };
    worldApi.visualElementParent = [](void*, const void*) -> void* { return &canvas; };
    worldApi.selectionMode = [](void*, const void*) { return 0; };
    for (const int i : {0, 2}) RouteMapInput(slot, &canvas, {50, 50}, view.inputEvents[i]);
    CHECK(world.pointerOverUi && !world.buttons[0].isDown && !world.wheel.y);
    for (const int i : {0, 2}) RouteMapInput(slot, &canvas, view.inputEvents[i].position, view.inputEvents[i]);
    CHECK(!world.pointerOverUi && world.buttons[0].isDown && world.wheel.y == WHEEL_DELTA);
    CHECK(!worlds[2].buttons[0].isDown && !worlds[2].wheel.y);

    // Exercise the real map path through to the Unity boundary. No second viewport transform.
    mapApiReady = viewInstancesApiReady = true;
    secondaryFbeServices[slot] = &frustum;
    const auto previousRead = api.fieldGetValue;
    api.fieldGetValue = [](void* obj, void*, void* result) {
        CHECK(obj == &frustum);
        *static_cast<void**>(result) = nullptr;
    };
    viewInstancesApi.nearClipPlane = [](void*, const void*) { return 0.3f; };
    mapApi.screenToWorld = [](void* obj, Vec3 p, const void*) {
        CHECK(obj == &camera && p.x == 1440 && p.y == 779 && p.z == 0.3f);
        ++conversions;
        return Vec3{};
    };
    UpdateFrustum(slot);
    CHECK(conversions == 1);
    api.fieldGetValue = previousRead;
    mapApiReady = viewInstancesApiReady = false;
    secondaryFbeServices[slot] = nullptr;
    world.created = world.show = false;
}

void CheckWorldViewport() {
    const auto frame = SetupFrame(WS_OVERLAPPEDWINDOW);
    display.window = view.window;
    SetPresenterStatus(false, 1);
    original = {958, 1000, false};
    view.bitmap.bmiHeader.biWidth = original.w;
    view.bitmap.bmiHeader.biHeight = -original.h;
    view.bytes = original.w * original.h * 4;
    auto& owner = bootstraps[slot];
    owner.secondaryCamera = &camera;
    owner.secondaryPanel = &secondary;
    owner.texture = &original;
    static int controller, bus, otherBus, otherCamera, cameraField, rect, bars;
    static void* boundCamera = &camera;
    static void* boundBus = &bus;
    static int rectCalls{}, barCalls{};
    static bool failRect{};
    auto& session = secondarySessions[slot];
    session.bus = &bus;
    session.secondaryDocument = &canvas;
    publishedSessions[slot].store(&session);
    // The other view keeps its narrow target, even when it held the previous context.
    views[2].bitmap.bmiHeader.biWidth = 958;
    views[2].bitmap.bmiHeader.biHeight = -1000;
    visualSession = 2;
    uiApiReady = true;
    uiApi.services[UiApi::viewportIndex] = {&controller, &bus};
    static UnityRect viewport{};
    uiApi.viewportRect = [](void* obj, const void*) {
        CHECK(obj == &camera);
        return viewport;
    };
    uiApi.viewportCameraField = &cameraField;
    uiApi.viewportApplyRect = &rect;
    uiApi.viewportLayoutBars = &bars;
    api.objectGetClass = [](void* obj) -> void* {
        return obj == &controller || obj == &camera ? obj : &primary;
    };
    api.fieldGetValue = [](void* obj, void* field, void* result) {
        CHECK(obj == &controller && (field == &bus || field == &cameraField));
        *static_cast<void**>(result) = field == &bus ? boundBus : boundCamera;
    };
    viewApi.keepWeak = viewApi.keep = [](void* obj, bool) { return obj; };
    viewApi.cameraTexture = [](void*, const void*) { return cameraTarget; };
    viewApi.cameraWidth = [](void*, const void*) { return static_cast<Texture*>(cameraTarget)->w; };
    viewApi.cameraHeight = [](void*, const void*) { return static_cast<Texture*>(cameraTarget)->h; };
    pointerApi.allocObject = [](const void*) -> void* { return &replacement; };
    viewApi.constructTexture = [](void* obj, int w, int h, int, const void*) {
        *static_cast<Texture*>(obj) = {w, h, false};
    };
    viewApi.createTexture = [](void*, const void*) { return true; };
    pointerApi.invoke = [](const void* method, void* obj, void**, void** exception) -> void* {
        CHECK(obj == &controller && visualSession == slot);
        const auto w = ScopedCallFn(nullptr, 0, nullptr, SessionCall::SessionScreenWidth, nullptr, nullptr);
        const auto h = ScopedCallFn(nullptr, 0, nullptr, SessionCall::SessionScreenHeight, nullptr, nullptr);
        CHECK(cameraTarget == panelTarget);
        if (cameraTarget == &original) {
            CHECK(w == 958 && h == 1000);
        } else {
            CHECK(cameraTarget == &replacement && w == 1920 && h == 1040);
        }
        if (method == &rect) {
            ++rectCalls;
            if (failRect) *exception = &rect;
            else {
                // Stand in for the client's 4:3 lower bound in these two cases.
                const float fraction = (std::min)(1.0f, 0.75f * static_cast<float>(w) / static_cast<float>(h));
                viewport = {0, (1 - fraction) * 0.5f, 1, fraction};
            }
        } else {
            CHECK(method == &bars && rectCalls >= 1);
            ++barCalls;
        }
        return nullptr;
    };
    CHECK(HandleUiCall(SessionCall::TooltipsDocument, nullptr, &controller, nullptr, nullptr)
          == reinterpret_cast<std::uintptr_t>(&canvas));
    CHECK(owner.viewportHandle == &controller && !rectCalls);
    UpdateView(slot, frame);
    CHECK(rectCalls == 1 && barCalls == 1 && viewport.heightPx > 0.718f && viewport.heightPx < 0.719f);
    FinishViewRender(slot);
    CHECK(barCalls == 2 && visualSession == 2);
    rectCalls = barCalls = renderCount = 0;
    display.resize({0, 0, 1920, 1040}, SIZE_MAXIMIZED);
    display.now += 349;
    UpdateView(slot, frame);
    CHECK(!rectCalls && !barCalls);
    ++display.now;
    UpdateView(slot, frame);
    CHECK(rectCalls == 1 && barCalls == 1 && visualSession == 2);
    CHECK(viewport.x == 0 && viewport.y == 0 && viewport.widthPx == 1 && viewport.heightPx == 1);
    CHECK(view.bitmap.bmiHeader.biHeight == -1040 && ViewHeight(slot) == 1040);
    CHECK(SessionRenderZone(2).widthPx == 958 && SessionRenderZone(2).heightPx == 1000);
    FinishViewRender(slot);
    UpdateView(slot, frame);
    CHECK(renderCount == 1 && rectCalls == 1 && barCalls == 2 && visualSession == 2);
    view.pointerDataHandle = &view;
    SendMessageW(view.window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(1440, 260));
    SendMessageW(view.window, WM_LBUTTONUP, 0, MAKELPARAM(1440, 260));
    SendMessageW(view.window, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), MAKELPARAM(1440, 260));
    CHECK(view.inputEventCount == 3 && view.inputEvents[2].type == InputKind::Wheel);
    for (int i = 0; i < 3; ++i) {
        CHECK(view.inputEvents[i].position.x == 1440 && view.inputEvents[i].position.y == 260);
    }
    CheckResizedMapInput();
    boundCamera = &otherCamera;
    view.viewportPending = true;
    view.viewportRetries = 0;
    // Sustain >15 refusals to verify slow backoff keeps the pending refresh armed indefinitely.
    for (int i = 0; i < 20; ++i) {
        UpdateView(slot, frame);
    }
    CHECK(view.viewportPending && rectCalls == 1 && barCalls == 2);
    boundCamera = &camera;
    for (int i = 0; i < 20 && view.viewportPending; ++i) {
        UpdateView(slot, frame);
    }
    CHECK(!view.viewportPending && view.viewportAfterLayout && rectCalls == 2 && barCalls == 3);
    boundCamera = &otherCamera;
    for (int i = 0; i < 20; ++i) {
        FinishViewRender(slot);
    }
    CHECK(view.viewportAfterLayout && barCalls == 3);
    // A new WM_SIZE resets fast retries so the next frame retries immediately.
    SendMessageW(view.window, WM_SIZE, SIZE_RESTORED, MAKELPARAM(1920, 1040));
    CHECK(view.viewportLayoutRetries == 0);
    boundCamera = &camera;
    FinishViewRender(slot);
    CHECK(!view.viewportAfterLayout && barCalls == 4);
    boundBus = &otherBus;
    view.viewportPending = true;
    view.viewportRetries = 0;
    UpdateView(slot, frame);
    CHECK(view.viewportPending && rectCalls == 2 && barCalls == 4);
    boundBus = &bus;
    failRect = true;
    UpdateView(slot, frame);
    CHECK(rectCalls == 3 && barCalls == 4 && !view.viewportAfterLayout && visualSession == 2);
    view.viewportPending = false;
    CHECK(view.renderTarget.borrowedBeforeResize == &original && !view.replacedTextureHandle);
    ReleaseView(slot, false);
    CHECK(!original.destroyed && replacement.destroyed && releasedOld == 1);
    CHECK(cameraTarget == &original && panelTarget == &original);
    display = {};
}

void CheckResizeBurst() {
    const auto frame = SetupFrame(WS_OVERLAPPEDWINDOW);
    display.window = view.window;
    SetPresenterStatus(false, 1);
    view.renderTarget.owned = true;
    bootstraps[slot].texture = &original;
    static std::array<Texture, 3> targets{};
    static unsigned allocations{}, releases{};
    pointerApi.allocObject = [](const void*) -> void* {
        CHECK(allocations < targets.size());
        return &targets[allocations++];
    };
    viewApi.constructTexture = [](void* item, int w, int h, int depth, const void*) {
        CHECK(depth == 24);
        *static_cast<Texture*>(item) = {w, h, false};
    };
    viewApi.createTexture = [](void*, const void*) { return true; };
    viewApi.keep = [](void* item, bool) { return item; };
    viewApi.release = [](void* item) {
        if (item == &original) ++releasedOld;
        for (auto& target : targets) {
            if (item == &target) {
                CHECK(target.destroyed);
                ++releases;
            }
        }
    };
    auto advance = [&](unsigned elapsed) {
        display.now += elapsed;
        UpdateView(slot, frame);
    };
    auto expectTexture = [](Texture& texture, int w, int h) {
        CHECK(!texture.destroyed && texture.w == w && texture.h == h);
        CHECK(cameraTarget == &texture && panelTarget == &texture && view.textureHandle == &texture);
        CHECK(bootstraps[slot].texture == &texture && view.bytes == static_cast<size_t>(w) * h * 4);
        CHECK(view.bitmap.bmiHeader.biWidth == w && ViewHeight(slot) == h);
        CHECK(view.bitmap.bmiHeader.biHeight == -h);
    };
    auto clickCenter = [](float x, float y) {
        const auto& r = display.frame;
        const LPARAM center = MAKELPARAM((r.right - r.left) / 2, (r.bottom - r.top) / 2);
        view.pointerDataHandle = &view;
        view.inputEventCount = 0;
        SendMessageW(view.window, WM_LBUTTONDOWN, MK_LBUTTON, center);
        SendMessageW(view.window, WM_LBUTTONUP, 0, center);
        CHECK(view.inputEventCount == 2 && !display.capture);
        for (size_t i = 0; i < 2; ++i) {
            CHECK(view.inputEvents[i].position.x == x && view.inputEvents[i].position.y == y);
        }
        view.pointerDataHandle = nullptr;
    };

    display.resize({0, 0, 319, 200});
    advance(350);
    display.resize({0, 0, 320, 199});
    advance(350);
    CHECK(!allocations);
    display.resize({0, 0, 320, 200});
    display.resize({}, SIZE_MINIMIZED);
    advance(500);
    CHECK(!allocations);
    ExpectSwapTarget(slot, 320, 200);
    display.resize({0, 0, 320, 200});
    advance(349);
    CHECK(!allocations);
    advance(1);
    expectTexture(targets[0], 320, 200);
    CHECK(allocations == 1 && view.replacedTextureHandle == &original);

    display.dpi(144, {-1600, -180, -400, 720});
    advance(499);
    CHECK(!original.destroyed && !releasedOld && allocations == 1);
    clickCenter(160, 100);
    advance(1);
    CHECK(original.destroyed && releasedOld == 1 && allocations == 2);
    expectTexture(targets[1], 1200, 900);
    CHECK(view.replacedTextureHandle == &targets[0]);
    clickCenter(600, 450);
    display.resize(display.frame);
    advance(500);
    CHECK(targets[0].destroyed && releases == 1 && allocations == 2);
    CHECK(!view.replacedTextureHandle);

    for (int step = 0; step < 128; ++step) {
        const int x = -1600 + step * 16;
        display.resize({x, 0, x + 1200 + step, 900 - step});
        if (step == 96) display.dpi(96, {32, 32, 832, 632});
        advance(16);
        CHECK(allocations == 2 && !targets[1].destroyed);
    }
    display.resize({0, 0, 7680, 4320}, SIZE_MAXIMIZED);
    ExpectSwapTarget(slot, 7680, 4320);
    advance(349);
    expectTexture(targets[1], 1200, 900);
    advance(1);
    expectTexture(targets[2], 3840, 2160);
    clickCenter(1920, 1080);
    CHECK(allocations == 3 && !targets[1].destroyed);
    display.resize({0, 0, 0, 0});
    ExpectSwapTarget(slot, 0, 0);
    CHECK(view.targetClientWidth == 7680 && view.targetClientHeight == 4320);
    ReleaseView(slot, false);
    CHECK(targets[1].destroyed && targets[2].destroyed && releases == 3 && releasedOld == 1);
    CHECK(!view.window && !view.textureHandle && !view.replacedTextureHandle);
    display = {};
}

void CheckDisplayChanges() {
    HWND window = MakeWindow(WS_OVERLAPPEDWINDOW);
    // Let Windows compute the actual client area before switching to virtual monitors.
    CHECK(::SetWindowPos(window, nullptr, 0, 0, 692, 470, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    RECT client{};
    CHECK(::GetClientRect(window, &client));
    CHECK(client.right > 0 && client.bottom > 0 && client.right < 692 && client.bottom < 470);
    ExpectSwapTarget(slot, client.right, client.bottom);
    CHECK(view.targetClientWidth == static_cast<unsigned>(client.right));
    CHECK(view.targetClientHeight == static_cast<unsigned>(client.bottom));

    const HWND sibling = MakeWindow(WS_POPUP, 2);
    SendMessageW(sibling, WM_SIZE, SIZE_RESTORED, MAKELPARAM(1024, 768));
    display.window = window;
    display.resize(display.primary.rcWork, SIZE_MAXIMIZED);
    display.displayChanged();
    CHECK(!display.moves);
    display.dpi(144, display.secondary.rcWork);
    display.expect(display.secondary.rcWork);
    ExpectSwapTarget(slot, 2560, 1392);
    display.displayChanged();
    CHECK(display.moves == 1 && display.maximized);
    display.resize({-1600, -180, -400, 720});
    ExpectSwapTarget(slot, 1200, 900);
    display.resize({}, SIZE_MINIMIZED);
    display.connected = false;
    display.displayChanged();
    display.dpi(96, {80, 60, 880, 660});
    CHECK(display.moves == 1);
    ExpectSwapTarget(slot, 1200, 900);
    display.resize(display.frame);
    display.displayChanged();
    display.expect({360, 70, 1560, 970});
    display.connected = true;
    display.displayChanged();
    CHECK(display.moves == 2);
    display.dpi(96, {80, 60, 880, 660});
    display.expect({80, 60, 880, 660});
    ExpectSwapTarget(slot, 800, 600);
    CHECK(DestroyWindow(window));

    display = {};
    display.window = MakeWindow();
    const auto previousMonitor = display.secondary.rcMonitor;
    display.secondary.rcMonitor = {INT32_MIN, -360, 0, 1080};
    display.dpi(144, {-1700, -300, -500, 600});
    CHECK(!display.moves);
    display.secondary.rcMonitor = previousMonitor;
    display.dpi(144, {-1700, -300, -500, 600});
    display.expect(display.secondary.rcMonitor);
    ExpectSwapTarget(slot, 2560, 1440);
    display.secondary.rcMonitor = {-1440, -1480, 0, 1080};
    display.secondary.rcWork = {-1440, -1480, 0, 1040};
    display.displayChanged();
    display.expect(display.secondary.rcMonitor);
    ExpectSwapTarget(slot, 1440, 2560);
    display.connected = false;
    display.displayChanged();
    display.expect(display.primary.rcMonitor);
    ExpectSwapTarget(slot, 1920, 1080);
    display.displayChanged();
    CHECK(display.moves == 3);
    ExpectSwapTarget(2, 1024, 768);
    CHECK(views[2].targetClientWidth == 1024 && views[2].targetClientHeight == 768);
    SendMessageW(sibling, WM_SIZE, SIZE_MAXIMIZED, MAKELPARAM(2560, 1440));
    ExpectSwapTarget(2, 2560, 1440);
    ExpectSwapTarget(slot, 1920, 1080);
    CHECK(DestroyWindow(view.window));
    display = {};
    CHECK(!view.window && views[2].window == sibling && IsWindow(sibling));
    CHECK(DestroyWindow(sibling));
}

void CheckDpiInput() {
    SetupFrame(WS_OVERLAPPEDWINDOW);
    display.window = view.window;
    view.pointerDataHandle = &view;
    CHECK(EnsureViewDibBuffers(slot));
    auto* pixels = static_cast<std::uint32_t*>(view.dibBuffers[view.displayedBuffer].pixels);
    std::fill_n(pixels, width * height, 0x0000ff00u);
    pixels[width + 2] = 0x00ff00ffu;

    auto verify = [](int x, int y, int marginX, int marginY) {
        RECT bounds{};
        CHECK(GetClientRect(view.window, &bounds));
        HDC dc = CreateCompatibleDC(nullptr);
        CHECK(dc);
        HBITMAP image = CreateBitmap(bounds.right, bounds.bottom, 1, 32, nullptr);
        CHECK(image);
        HGDIOBJ previous = SelectObject(dc, image);
        CHECK(previous);
        PaintViewImage(slot, dc, bounds, true);
        CHECK(GetPixel(dc, x, y) == RGB(255, 0, 255));
        CHECK(GetPixel(dc, marginX, marginY) == RGB(0, 0, 0));
        CHECK(SelectObject(dc, previous) == image);
        CHECK(DeleteObject(image) && DeleteDC(dc));

        view.inputEventCount = 0;
        SendMessageW(view.window, WM_LBUTTONDOWN, 0, MAKELPARAM(marginX, marginY));
        CHECK(!display.capture && !view.inputEventCount);
        SendMessageW(view.window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
        CHECK(display.capture == view.window);
        SendMessageW(view.window, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
        CHECK(!display.capture);
        SendMessageW(view.window, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA),
                     MAKELPARAM(display.frame.left + x, display.frame.top + y));
        CHECK(view.inputEventCount == 3 && view.inputEvents[0].type == InputKind::Press);
        CHECK(view.inputEvents[1].type == InputKind::Release && view.inputEvents[2].type == InputKind::Wheel);
        for (size_t i = 0; i < 3; ++i) {
            const auto p = view.inputEvents[i].position;
            CHECK(static_cast<int>(p.x) == 2 && static_cast<int>(p.y) == 1);
        }
    };
    display.dpi(96, {60, 80, 860, 680});
    verify(250, 250, 400, 99);
    display.dpi(144, {-1600, -300, -400, 600});
    verify(375, 375, 600, 750);
    // A wide client switches the black bars to the sides. Wheel coordinates are signed screen pixels.
    display.dpi(192, {-2300, -350, -700, 50});
    verify(650, 150, 399, 200);
    display.dpi(96, {60, 80, 860, 680});
    verify(250, 250, 400, 500);
    CHECK(display.moves == 4 && !view.win32Buttons);
    view.inputEventCount = 0;
    SendMessageW(view.window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(250, 250));
    display.dpi(144, {-1600, -300, -400, 600});
    CHECK(display.capture == view.window && view.win32Buttons == 1);
    SendMessageW(view.window, WM_LBUTTONUP, 0, MAKELPARAM(375, 375));
    CHECK(!display.capture && !view.win32Buttons && view.inputEventCount == 2);
    CHECK(view.inputEvents[0].type == InputKind::Press && view.inputEvents[1].type == InputKind::Release);
    CHECK(view.inputEvents[0].position.x == 2.5f && view.inputEvents[0].position.y == 1.5f);
    CHECK(view.inputEvents[1].position.x == 2.5f && view.inputEvents[1].position.y == 1.5f);
    view.pointerDataHandle = nullptr;
    ReleaseView(slot, false);
    CHECK(!view.window && !view.dibBuffers[0].pixels && !view.dibBuffers[1].pixels);
    display = {};
}

void CheckWindowEvents() {
    const auto window = MakeWindow();
    SendMessageW(window, WM_SIZE, SIZE_RESTORED, MAKELPARAM(900, 600));
    SendMessageW(window, WM_SIZE, SIZE_MINIMIZED, 0);
    CHECK(view.targetClientWidth == 900 && view.targetClientHeight == 600);
    view.win32Buttons = 1;
    view.trackingLeave = true;
    SendMessageW(window, WM_MOUSELEAVE, 0, 0);
    CHECK(!view.inputEventCount && !view.trackingLeave);
    SendMessageW(window, WM_CAPTURECHANGED, 0, 0);
    SendMessageW(window, WM_CAPTURECHANGED, 0, 0);
    CHECK(view.inputEventCount == 1 && view.inputEvents[0].type == InputKind::Cancel && !view.win32Buttons);
    view.trackingLeave = true;
    SendMessageW(window, WM_MOUSELEAVE, 0, 0);
    CHECK(view.inputEventCount == 2 && view.inputEvents[1].type == InputKind::Leave);
    view.win32Buttons = view.unityButtons = 1;
    view.unityPositionKnown = view.textFieldActive = view.lastClientPointKnown = true;
    view.uiKeyEventCount = 3;
    view.lastWin32Position = {19, 21};
    secondaryKeyboards[slot].keyCount = 2;
    secondaryKeyboards[slot].evt.stateObj[0] = 4;
    SendMessageW(window, WM_KILLFOCUS, 0, 0);
    CHECK(view.inputEventCount == 2 && view.inputEvents[0].type == InputKind::Cancel && view.inputEvents[1].type == InputKind::Leave);
    CHECK(view.inputEvents[0].position.x == 19 && view.inputEvents[1].position.y == 21);
    CHECK(!view.uiKeyEventCount && !view.textFieldActive && !view.lastClientPointKnown);
    CHECK(!secondaryKeyboards[slot].keyCount && secondaryKeyboards[slot].clearFn && !view.win32Buttons);
    SendMessageW(window, WM_CLOSE, 0, 0);
    CHECK(!IsWindow(window) && !view.window);
}

} // namespace shared_engine
