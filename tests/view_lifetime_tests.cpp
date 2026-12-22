#include "audio/audio_bindings.h"
#include "input/input_state.h"
#include "presentation/view_state.h"
#include "sessions/options_state.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "sessions/view_bindings.h"
#include "world/map_state.h"
#include "world/world_state.h"
#include "test_check.h"
#include <limits>
#include <string_view>
#include <thread>

namespace shared_engine {

void CheckMetadata();
void CheckAnimatorQueue();
void CheckAnimatorWorker();
void CheckDeferredRelease();
void CheckPresenter();
void CheckWarpFrame(bool resizeBeforeDraw);
void EmitHeapSamples();
void CheckFighterReset();
void CheckDetachedUi();
void CheckSpriteCache();
void CheckFrameDelivery();
void CheckWindowCreation();
void CheckResizeRecovery();
void CheckWindowEvents();
void CheckDisplayChanges();
void CheckDpiInput();
void CheckResizeBurst();
void CheckWorldViewport();
void CheckStaticCollections();
void CheckFactoryLifetime();
void CheckPanelEviction();
void CheckSkinDeferral();

namespace {

constexpr int last = MAX_SESSIONS - 1;
std::array<SecondaryOptions, MAX_SECONDARY_SESSIONS> options{};

void CheckPublication() {
    uiApiReady = true;
    sessionApi.documentPanelSettings = [](void* doc, const void*) { return *static_cast<void**>(doc); };
    int owner{}, panelA{}, panelB{};
    void* a = &panelA;
    void* b = &panelB;
    SecondarySession session{};
    session.compObj = &owner;
    session.hostDocument = &a;
    session.secondaryDocument = &b;
    bootstraps[last].compObj = &owner;
    bootstraps[last].stateObj = BootstrapState::Stopped;
    CHECK(SessionFromCompositor(&owner) == UNKNOWN_SESSION);
    CHECK(!IsSecondarySessionView(last, &owner, a, b));

    publishedSessions[last].store(&session);
    CHECK(SessionFromCompositor(&owner) == last);
    CHECK(IsSecondarySessionView(last, &owner, a, b));
    CHECK(!IsSecondarySessionView(last, &owner, b, a));
    CHECK(!IsSecondarySessionView(last, &session, a, b));
    publishedSessions[last].store(nullptr);
    CHECK(!IsSecondarySessionView(last, &owner, a, b));
    CHECK(SessionFromCompositor(&owner) == UNKNOWN_SESSION);
}

void CheckPanelFocus() {
    struct Settings { void* panel; void* texture; };
    static int host{}, panel{}, texture{}, calls{};
    Settings primary{&host, nullptr}, secondary{&panel, &texture};
    auto& view = views[1];
    view.window = reinterpret_cast<HWND>(&view);
    view.panelHandle = &secondary;
    view.primaryPanelHandle = &primary;
    view.textureHandle = &texture;
    viewApi.panelClass = &view;
    api.objectGetClass = [](void*) { return viewApi.panelClass; };
    viewApi.panelTexture = [](void* s, const void*) { return static_cast<Settings*>(s)->texture; };
    pointerApi.panelObj = [](void* s, const void*) { return static_cast<Settings*>(s)->panel; };
    pointerApiReady = true;
    auto blur = +[](void* p, const void* method) {
        CHECK(p == &panel && method == &texture);
        ++calls;
    };
    CHECK(SessionFromPanel(&panel) == 1);
    visualSession = 0;
    HandlePanelBlur(&panel, reinterpret_cast<const void*>(blur), &texture);
    CHECK(calls == 0);
    visualSession = 1;
    HandlePanelBlur(&panel, reinterpret_cast<const void*>(blur), &texture);
    CHECK(calls == 1);
    secondary.texture = &host;
    CHECK(!CurrentSecondaryPanel(1));
    secondary.texture = &texture;
    secondary.panel = &host;
    CHECK(!CurrentSecondaryPanel(1));
}

void CheckViewCleanup() {
    static int texture{}, previous{}, pointer{}, waited{};
    static bool textureDestroyed{}, previousDestroyed{};
    static std::array<int, 3> released{};
    auto& view = views[1];
    view.textureHandle = &texture;
    view.renderTarget.owned = true;
    view.replacedTextureHandle = &previous;
    view.pointerDataHandle = &pointer;
    view.hasFrame = true;
    view.readbackHead = MAX_READBACKS - 1;
    view.readbackCount = 2;
    view.readbacks.back() = {&texture, 41};
    view.readbacks.front() = {&texture, 42};
    viewApi.waitForReadback = [](Readback* request, const void*) {
        CHECK(request->pointer == &texture && request->version == 41 + waited);
        ++waited;
    };
    viewApi.destroyObject = [](void* object, const void*) {
        CHECK(waited == 2 && (object == &texture || object == &previous));
        auto& destroyed = object == &texture ? textureDestroyed : previousDestroyed;
        CHECK(!destroyed);
        destroyed = true;
    };
    viewApi.release = [](void* handle) {
        CHECK(waited == 2);
        if (handle == &texture) { CHECK(textureDestroyed); ++released[0]; }
        else if (handle == &previous) { CHECK(previousDestroyed); ++released[1]; }
        else { CHECK(handle == &pointer); ++released[2]; }
    };
    StopViewOnException(1);
    CHECK(!view.hasFrame && !view.readbackCount && !view.textureHandle && !view.pointerDataHandle);
    ReleaseView(1);
    CHECK((released == decltype(released){1, 1, 1}));
    CHECK(waited == 2 && textureDestroyed && previousDestroyed);
}

void CheckOptions() {
    static int writes{};
    std::array<std::uint8_t, 3> flags{1, 0, 0};
    optionsStateApiReady = uiApiReady = true;
    optionsStateApi.mirrorFields = {&flags[0], &flags[1], &flags[2]};
    pointerApi.readStatic = [](void* field, void* out) {
        *static_cast<std::uint8_t*>(out) = *static_cast<std::uint8_t*>(field);
    };
    uiApi.writeStatic = [](void* field, void* value) {
        ++writes;
        *static_cast<std::uint8_t*>(field) = *static_cast<std::uint8_t*>(value);
    };
    options[0].loaded[1] = 7;
    options[last - 1].loaded[2] = 1;
    SyncOptionMirrors(0);
    flags[2] = 1;
    const auto host = flags;
    SyncOptionMirrors(1);
    CHECK((flags == decltype(flags){0, 1, 0}));
    CHECK(writes == 3);
    SyncOptionMirrors(1);
    SyncOptionMirrors(MAX_SESSIONS);
    CHECK(writes == 3);
    SyncOptionMirrors(last);
    CHECK((flags == decltype(flags){0, 0, 1}));
    SyncOptionMirrors(0);
    CHECK(flags == host && writes == 6);

    // Closing or reusing a secondary slot must clear its loaded-option flags and restore host flags
    // so a later session reusing the slot does not fire SubscribeToChangesAfterLoad early.
    options[last - 1].loaded[0] = 1;
    options[last - 1].loaded[1] = 1;
    options[last - 1].loaded[2] = 1;
    SyncOptionMirrors(last);
    CHECK((flags == decltype(flags){1, 1, 1}) && activeOptionMirrors == last);
    // A worker with no owner must not restore the host's option flags
    // while the Unity thread is using a secondary session.
    const int beforeWorker = writes;
    std::thread worker([] {
        const auto previous = EnterVisualContext(UNKNOWN_SESSION);
        LeaveVisualContext(previous);
        const auto outer = EnterVisualContext(1);
        CHECK(visualSession == 1);
        const auto inner = EnterVisualContext(0);
        CHECK(visualSession == 0);
        LeaveVisualContext(inner);
        CHECK(visualSession == 1);
        LeaveVisualContext(outer);
        CHECK(visualSession == UNKNOWN_SESSION);
    });
    worker.join();
    CHECK(writes == beforeWorker && activeOptionMirrors == last);
    CHECK((flags == decltype(flags){1, 1, 1}));
    ResetSessionOptions(last);
    CHECK(options[last - 1].loaded[0] == 0 && options[last - 1].loaded[1] == 0 && options[last - 1].loaded[2] == 0);
    CHECK(activeOptionMirrors == 0 && flags == host);
}

void CheckMapState() {
    static int host{}, child{}, released{};
    static void* parent = &host;
    static std::uint8_t drag = 1;
    static std::array<void*, MAX_SESSIONS> refs{};
    static int allocations{};
    mapApiReady = viewCompositionApiReady = entityFactoryApiReady = true;
    pointerApi.initClass = [](void*) {};
    viewCompositionApi.allocArray = [](void*, size_t count) -> void* {
        CHECK(count == refs.size());
        return ++allocations == 1 ? nullptr : refs.data();
    };
    viewApi.keep = [](void* array, bool) { return array; };
    mapApi.staticTilesParentField = &parent;
    mapApi.staticCameraDragField = &drag;
    worldApi.arrayHeaderBytes = [] { return 0u; };
    viewCompositionApi.writeArrayElement = [](void*, void** slot, void* val) { *slot = val; };
    pointerApi.readStatic = [](void* field, void* out) {
        if (field == &parent) *static_cast<void**>(out) = parent;
        else { CHECK(field == &drag); *static_cast<std::uint8_t*>(out) = drag; }
    };
    uiApi.writeStatic = [](void* field, void* value) {
        if (field == &parent) parent = value;
        else { CHECK(field == &drag); drag = *static_cast<std::uint8_t*>(value); }
    };
    viewApi.release = [](void* h) { CHECK(h == sessionTileParents); ++released; };
    CHECK(!PrepareStaticMapState(last) && !sessionTileParents);
    CHECK(PrepareStaticMapState(last));
    CHECK(PrepareStaticMapState(1) && allocations == 2);
    SwitchStaticMapState(last);
    CHECK(!parent && !drag && refs[0] == &host);
    parent = &child;
    SwitchStaticMapState(0);
    CHECK(parent == &host && drag);
    SwitchStaticMapState(last);
    CHECK(parent == &child && !drag);
    ReleaseStaticMapState();
    ReleaseStaticMapState();
    CHECK(parent == &host && drag && !sessionTileParents && released == 1);
}

void CheckOwnership() {
    int bus{}, entityField{}, busField{};
    void* service = &bus;
    UnityScene scene = 12;
    void* entity = &scene;
    options[last - 1].bus = &bus;
    entityFactoryApiReady = true;
    entityFactoryApi.entityObjectField = &entityField;
    entityFactoryApi.populationBusField = &busField;
    api.fieldGetValue = [](void* object, void*, void* out) { *static_cast<void**>(out) = *static_cast<void**>(object); };
    worldApi.objectScene = [](void* obj, const void*) { return *static_cast<UnityScene*>(obj); };
    worlds[last].created = worlds[1].created = true;
    sessionRenders[last].scene = scene;
    sessionRenders[1].scene = 23;
    CHECK(GuardSessionEntity(&entity, &service) == &entity);
    scene = 23;
    CHECK(!GuardSessionEntity(&entity, &service));
    scene = 12;
    worlds[last].created = false;
    CHECK(!GuardSessionEntity(&entity, &service));
    service = nullptr;
    CHECK(GuardSessionEntity(&entity, &service) == &entity);
}

void CheckCamera() {
    static int writes{}, released{}, mask{};
    static bool accept{};
    static UnityScene current = 4;
    api.objectGetClass = [](void*) { return viewApi.cameraClass; };
    viewApi.cameraClass = &mask;
    viewApi.release = [](void* h) { CHECK(h == &current); ++released; };
    worldApi.isSceneValid = [](UnityScene* s, const void*) { return *s > 0; };
    worldApi.isSceneLoaded = [](UnityScene* s, const void*) { return *s == 8; };
    worldApi.getCameraScene = [](void*, const void*) { return current; };
    worldApi.setCameraScene = [](void*, UnityScene s, const void*) { ++writes; if (accept) current = s; };
    worldApi.setCameraCullingMask = [](void*, int value, const void*) { mask = value; };
    SessionRender view{};
    view.camera = &current;
    view.initialCameraScene = current;
    view.initialMaskKnown = true;
    view.initialCameraMask = 42;
    view.scene = 7;
    CHECK(!MaintainCameraScene(view, view.camera) && !writes);
    view.scene = 8;
    CHECK(!MaintainCameraScene(view, view.camera) && !view.sceneAssigned);
    accept = true;
    CHECK(MaintainCameraScene(view, view.camera) && current == 8);
    CHECK(MaintainCameraScene(view, view.camera) && writes == 2);
    ReleaseSceneCamera(view, 0);
    ReleaseSceneCamera(view, 0);
    CHECK(current == 4 && mask == 42 && released == 1 && !view.camera);
    view.camera = &current;
    CHECK(MaintainCameraScene(view, view.camera));
    current = 17;
    ReleaseSceneCamera(view, 1);
    CHECK(current == 17 && released == 2);
}

void CheckShaderState() {
    struct Settings { int wind, waves; };
    struct Scene { Settings* settings; float time; };
    static int camera{}, apply{}, staging{}, manager{}, frequency{}, timeField{}, timeId{};
    static int wind{}, waves{}, count{}, postProcess{}, settingsField{}, calls{}, updates{};
    static float zoom = 12.5f, shaderTime{};
    static Settings incomplete{0, 1}, fallback{1, 1}, live{2, 1};
    static Scene first{&incomplete, 3.5f}, second{&live, 9.0f};
    sessionRenders[1].mapOwner = &first;
    sessionRenders[last].mapOwner = &second;
    mapApiReady = pointerApiReady = true;
    viewApi.cameraClass = &camera;
    api.objectGetClass = [](void* obj) -> void* { return obj == &camera ? &camera : &staging; };
    mapApi.applyUeGlobalsMethod = &apply;
    mapApi.ueRenderedTuField = &settingsField;
    mapApi.syncTimeShaderIdField = &timeId;
    mapApi.ueStagingField = mapApi.eozStagingClass = &staging;
    mapApi.eozStagingManagerField = &manager;
    mapApi.stagingFreqManagerField = &frequency;
    mapApi.freqSyncOffsetField = &timeField;
    mapApi.tuWindDictField = &wind;
    mapApi.tuWavesDictField = &waves;
    mapApi.tuTexDictCountField = &count;
    mapApi.tuPostProcessField = &postProcess;
    mapApi.getOrthoSize = [](void*, const void*) { return zoom; };
    mapApi.setOrthoSize = [](void*, float value, const void*) { zoom = value; };
    mapApi.shaderSetGlobalFloat = [](int id, float value, const void*) {
        CHECK(id == 11);
        shaderTime = value;
        ++updates;
    };
    pointerApi.readStatic = [](void* field, void* out) { CHECK(field == &timeId); *static_cast<int*>(out) = 11; };
    api.fieldGetValue = [](void* obj, void* field, void* out) {
        if (field == &timeField) *static_cast<float*>(out) = static_cast<Scene*>(obj)->time;
        else if (field == &count) *static_cast<int*>(out) = *static_cast<int*>(obj);
        else if (field == &settingsField) *static_cast<void**>(out) = static_cast<Scene*>(obj)->settings;
        else if (field == &wind) *static_cast<void**>(out) = &static_cast<Settings*>(obj)->wind;
        else if (field == &waves) *static_cast<void**>(out) = &static_cast<Settings*>(obj)->waves;
        else {
            CHECK(field == &staging || field == &manager || field == &frequency || field == &postProcess);
            *static_cast<void**>(out) = obj;
        }
    };
    bootstrapApi.writeRefField = [](void* obj, void* field, void* value) {
        CHECK(obj == &first && field == &settingsField);
        first.settings = static_cast<Settings*>(value);
    };
    pointerApi.invoke = [](const void* method, void* obj, void**, void** error) -> void* {
        CHECK(method == &apply && replayingShaderGlobals);
        CHECK(static_cast<Scene*>(obj)->settings == (obj == &first ? &fallback : &live));
        ++calls;
        zoom = 99;
        if (obj == &first) *error = &apply;
        return nullptr;
    };
    ReplaySessionShaderGlobals(&camera, 1);
    CHECK(!calls && shaderTime == 3.5f);
    tuGlobalsSnapshot[1] = &fallback;
    ReplaySessionShaderGlobals(&camera, 1);
    CHECK(calls == 1 && first.settings == &incomplete && zoom == 12.5f && !replayingShaderGlobals);
    ReplaySessionShaderGlobals(&camera, last);
    CHECK(calls == 2 && shaderTime == 9.0f && zoom == 12.5f);
    second.time = 10.0f;
    ReplaySessionShaderGlobals(&camera, last);
    CHECK(calls == 2 && shaderTime == 10.0f && updates == 4);
    second.time = std::numeric_limits<float>::quiet_NaN();
    ReplaySessionShaderGlobals(&camera, last);
    CHECK(updates == 4 && shaderTime == 10.0f);
}

void CheckInput() {
    CHECK(UnityKey(VK_RETURN, 0x1c << 16) == 2);
    CHECK(UnityKey(VK_RETURN, 0x11c << 16) == 77);
    CHECK(UnityKey('A', 0x10 << 16) == 31);
    CHECK(UnityKey('Q', 0x10 << 16) == 31);
    secondaryKeyboards[1].keyCount = secondaryKeyboards[last].keyCount = 2;
    secondaryKeyboards[1].evt.stateObj.back() = 1;
    CancelKeyboard(1);
    CHECK(!secondaryKeyboards[1].keyCount && secondaryKeyboards[1].clearFn);
    CHECK(secondaryKeyboards[last].keyCount == 2);
    CancelKeyboard(last);
    CHECK(!secondaryKeyboards[last].keyCount && !secondaryKeyboards[last].clearFn);
}

void CheckPointer() {
    static int panel{}, other{}, data{}, event{}, pressed{}, cancelled{}, sent{}, disposed{};
    static void* current = &other;
    static bool fail = true;
    static Vec3 delta{};
    visualSession = 1;
    auto& view = views[1];
    view.pointerId = 3;
    view.unityButtons = 1;
    view.unityPositionKnown = true;
    pointerApi.panelFromPointer = [](int id, int, const void*) { CHECK(id == 3); return current; };
    pointerApi.screenToPanel = [](void*, Vec2 p, const void*) { return Vec3{p.x, p.y, 0}; };
    pointerApi.pressButton = [](int id, int button, const void*) { CHECK(id == 3 && button == 0); ++pressed; };
    pointerApi.releaseAllButtons = [](int id, const void*) { CHECK(id == 3); ++cancelled; };
    pointerApi.position = pointerApi.localPosition = [](void*, Vec3, const void*) {};
    pointerApi.moveEvent = [](void*, Vec3 d, const void*) { delta = d; };
    pointerApi.mouseBtn = pointerApi.buttons = pointerApi.clicks = pointerApi.modifiers =
        [](void*, int, const void*) {};
    pointerApi.invoke = [](const void*, void* instance, void** args, void** error) -> void* {
        if (instance) {
            CHECK(instance == &event && !args);
            ++disposed;
            return nullptr;
        }
        CHECK(args[0] == &data);
        if (fail) *error = &other;
        return &event;
    };
    pointerApi.sendEvent = [](void* target, void* e, int mode, const void*) {
        CHECK(target == &panel && e == &event && mode == 2);
        ++sent;
    };
    pointerApi.isPropagationStopped = [](void*, const void*) { return true; };
    auto send = [](const WindowEvent& e) { return DispatchPointer(1, &panel, &data, e); };
    const WindowEvent press{InputKind::Press, {4, 5}, 0, 1, 1, 0};
    CHECK(!send(press));
    CHECK(!view.unityButtons && !view.unityPositionKnown);
    current = &panel;
    CHECK(!send({InputKind::Press, {std::numeric_limits<float>::infinity(), 5}, 0, 1, 1, 0}));
    CHECK(!pressed && !cancelled);
    CHECK(!send(press));
    CHECK(pressed == 1 && cancelled == 1 && !view.unityButtons && !sent);
    CHECK(send({InputKind::Release, {4, 5}, 0, 0, 1, 0}));
    CHECK(!sent && !disposed);

    fail = false;
    CHECK(send({InputKind::Move, {8, 9}, -1, 0, 0, 0}));
    CHECK(delta.x == 0 && delta.y == 0 && worlds[1].pointerOverUi);
    CHECK(send({InputKind::Move, {11, 7}, -1, 0, 0, 0}));
    CHECK(delta.x == 3 && delta.y == -2);
    CHECK(send({InputKind::Cancel, {11, 7}, -1, 0, 0, 0}));
    CHECK(!view.unityPositionKnown && cancelled == 2 && sent == 3 && disposed == 3);

    static int wheel{}, wheelDispose{}, order{};
    pointerApi.releaseWheelEvent = &wheelDispose;
    pointerApi.createWheelEvent = [](const Vec3* amount, void* source, const void*) -> void* {
        CHECK(source == &event && amount->x == 1.5f && amount->y == -6 && amount->z == 0);
        CHECK(++order == 1);
        return &wheel;
    };
    pointerApi.sendEvent = [](void* target, void* item, int mode, const void*) {
        CHECK(target == &panel && item == &wheel && mode == 2 && ++order == 2);
    };
    pointerApi.invoke = [](const void* method, void* item, void** args, void**) -> void* {
        if (!item) {
            CHECK(args[0] == &data);
            return &event;
        }
        if (item == &wheel) CHECK(method == &wheelDispose && ++order == 3);
        else CHECK(item == &event && ++order == 4);
        return nullptr;
    };
    worlds[1].pointerOverUi = false;
    CHECK(send({InputKind::Wheel, {8, 9}, -1, 0, 0, 0, {60, 240}}));
    CHECK(order == 4 && worlds[1].pointerOverUi);
}

void CheckDispatch() {
    static int language{}, method{};
    static constexpr std::uintptr_t token = 0x1234567887654321ULL;
    auto read = +[](const void* m) { CHECK(m == &method); return token; };
    auto set = +[](void* arg, std::uintptr_t value, const void* m) {
        CHECK(arg == &language && m == &method && value == token);
        return value + 1;
    };
    CHECK(OriginalCall(SessionCall::LoadingScreen, nullptr, 0, reinterpret_cast<const void*>(read), &method) == token);
    CHECK(OriginalCall(SessionCall::ChangeLanguage, &language, token, reinterpret_cast<const void*>(set), &method) == token + 1);
}

void CheckMissingRuntime() {
    HMODULE process = GetModuleHandleW(nullptr);
    api.domainGet = []() -> void* { return nullptr; };
    keyboardApi.readerClass = keyboardApi.keyboardClass = mouseApi.clsPtr = process;
    CHECK(!BindKeyboardApi(process) && !keyboardApi.keyboardClass && !keyboardApi.readerClass);
    CHECK(!BindMouseApi(process) && !mouseApi.clsPtr);
    viewBindings.initialized = true;
    audioApi.audioManagerClass = process;
    CHECK(!BindAudioApi(process) && !viewBindings.initialized && !audioApi.audioManagerClass);
}

} // namespace
} // namespace shared_engine

int main(int argc, char** argv) {
    using namespace shared_engine;
    mainThread = GetCurrentThreadId();
    secondaryOptions = options.data();
    viewApi.target = [](void* h) { return h; };
    viewApi.isAlive = [](void* o, const void*) { return o != nullptr; };
    CHECK(argc == 2);
    const std::string_view scenario = argv[1];
    if (scenario == "publication") CheckPublication();
    else if (scenario == "focus") CheckPanelFocus();
    else if (scenario == "cleanup") CheckViewCleanup();
    else if (scenario == "options") CheckOptions();
    else if (scenario == "map") CheckMapState();
    else if (scenario == "ownership") CheckOwnership();
    else if (scenario == "camera") CheckCamera();
    else if (scenario == "shaders") CheckShaderState();
    else if (scenario == "input") CheckInput();
    else if (scenario == "pointer") CheckPointer();
    else if (scenario == "dispatch") CheckDispatch();
    else if (scenario == "runtime") CheckMissingRuntime();
    else if (scenario == "metadata") CheckMetadata();
    else if (scenario == "animator") CheckAnimatorQueue();
    else if (scenario == "worker") CheckAnimatorWorker();
    else if (scenario == "release") CheckDeferredRelease();
    else if (scenario == "presenter") CheckPresenter();
    else if (scenario == "warp") CheckWarpFrame(false);
    else if (scenario == "warp_resize") CheckWarpFrame(true);
    else if (scenario == "heap") EmitHeapSamples();
    else if (scenario == "fighter_reset") CheckFighterReset();
    else if (scenario == "detached_ui") CheckDetachedUi();
    else if (scenario == "sprites") CheckSpriteCache();
    else if (scenario == "delivery") CheckFrameDelivery();
    else if (scenario == "creation") CheckWindowCreation();
    else if (scenario == "resize") CheckResizeRecovery();
    else if (scenario == "events") CheckWindowEvents();
    else if (scenario == "displays") CheckDisplayChanges();
    else if (scenario == "dpi") CheckDpiInput();
    else if (scenario == "resize_burst") CheckResizeBurst();
    else if (scenario == "viewport") CheckWorldViewport();
    else if (scenario == "collections") CheckStaticCollections();
    else if (scenario == "factories") CheckFactoryLifetime();
    else if (scenario == "eviction") CheckPanelEviction();
    else if (scenario == "skin") CheckSkinDeferral();
    else CHECK(false);
}
