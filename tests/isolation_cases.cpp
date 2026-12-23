#include "presentation/view_state.h"
#include "sessions/layer_state.h"
#include "sessions/options_state.h"
#include "sessions/session_state.h"
#include "sessions/ui_state.h"
#include "sessions/view_bindings.h"
#include "world/world_state.h"
#include "world/map_state.h"
#include "test_check.h"

#include <deque>
#include <cstring>
#include <set>
#include <string_view>

namespace shared_engine {
namespace {

struct Collection {
    std::vector<int> rows;
};

std::deque<std::vector<void*>> arrays;
std::deque<Collection> collections;
std::set<void*> retained;
std::array<std::int32_t, 2> bounds{7, 42};
std::int32_t selected = -1;
int constructor{}, add{}, failRow{}, failConstruction{};
constexpr int otherSlot = MAX_SESSIONS - 1;

bool IsValue(void* field) {
    return field == &bounds[0] || field == &bounds[1] || field == &selected;
}

void InstallCollections() {
    genericStaticsApiReady = viewCompositionApiReady = entityFactoryApiReady = true;
    worldApi.arrayHeaderBytes = [] { return 0u; };
    viewCompositionApi.allocArray = [](void*, size_t n) -> void* {
        return arrays.emplace_back(n, nullptr).data();
    };
    viewCompositionApi.writeArrayElement = [](void*, void** entry, void* value) { *entry = value; };
    viewApi.keep = [](void* obj, bool) { CHECK(retained.insert(obj).second); return obj; };
    viewApi.release = [](void* handle) { CHECK(retained.erase(handle) == 1); };
    optionsStateApi.getFieldType = [](const void* field) { return field; };
    viewApi.classFromType = [](const void* type) { return const_cast<void*>(type); };
    api.classGetName = [](void*) { return "List`1"; };
    viewApi.method = [](void*, const char* name, int arity) -> const void* {
        if (std::string_view(name) == ".ctor" && !arity) return &constructor;
        CHECK(std::string_view(name) == "Add" && arity == 1);
        return &add;
    };
    pointerApi.initClass = [](void*) {};
    pointerApi.allocObject = [](const void*) -> void* { return &collections.emplace_back(); };
    pointerApi.invoke = [](const void* method, void* obj, void** args, void** exception) -> void* {
        if (method == &constructor) {
            if (failConstruction && !--failConstruction) *exception = &constructor;
        } else {
            CHECK(method == &add);
            const int row = *static_cast<int*>(args[0]);
            if (row == failRow) *exception = &add;
            else static_cast<Collection*>(obj)->rows.push_back(row);
        }
        return nullptr;
    };
    pointerApi.readStatic = [](void* field, void* out) {
        if (IsValue(field)) std::memcpy(out, field, sizeof(std::int32_t));
        else *static_cast<void**>(out) = *static_cast<void**>(field);
    };
    uiApi.writeStatic = entityFactoryApi.writeStatic = [](void* field, void* value) {
        if (IsValue(field)) std::memcpy(field, value, sizeof(std::int32_t));
        else *static_cast<void**>(field) = value;
    };
}

} // namespace

void CheckStaticCollections() {
    InstallCollections();
    Collection hostRows{{4}}, hostList{{7}};
    void* rows = &hostRows;
    void* list = &hostList;
    genericStaticsApi.refs = {{&rows, &rows, true, true}, {&list, &list, false}};
    StaticValueField value{};
    value.fieldPtr = &selected;
    value.byteSize = sizeof(selected);
    genericStaticsApi.vals.push_back(value);

    failRow = 6;
    CHECK(!PrepareGenericStatics(1));
    CHECK(!genericStaticsRefs[1] && retained.size() == 1);
    CHECK(rows == &hostRows && list == &hostList);
    failRow = 0;
    CHECK(PrepareGenericStatics(1));
    SwitchGenericStatics(1);
    auto* first = static_cast<Collection*>(rows);
    const std::vector<int> initial{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    CHECK(first && first != &hostRows && first->rows == initial);
    CHECK(list && list != &hostList && selected == -1);
    first->rows.pop_back();
    list = nullptr;
    selected = 5;

    // A view created while another is active must inherit the host's collection policy.
    CHECK(PrepareGenericStatics(otherSlot));
    SwitchGenericStatics(otherSlot);
    CHECK(list && list != &hostList && selected == -1);
    CHECK(rows != first && static_cast<Collection*>(rows)->rows == initial);
    selected = 8;
    SwitchGenericStatics(1);
    CHECK(rows == first && first->rows.size() == 11 && !list && selected == 5);
    ReleaseGenericStatics(1);
    CHECK(rows == &hostRows && list == &hostList && selected == -1);
    CHECK(PrepareGenericStatics(1));
    SwitchGenericStatics(1);
    CHECK(rows != first && selected == -1 && static_cast<Collection*>(rows)->rows == initial);
    SwitchGenericStatics(otherSlot);
    CHECK(selected == 8);
    ReleaseGenericStatics();
    CHECK(retained.empty() && rows == &hostRows && list == &hostList && selected == -1);

    // Two plain static service references (matching StatBoostUI + StatBoostMinimizedUI) across reopen.
    int hostSvc[2]{}, bSvc[2]{}, cSvc[2]{};
    void* svcMain = &hostSvc[0];
    void* svcMini = &hostSvc[1];
    genericStaticsApi.refs = {{&svcMain, nullptr, false}, {&svcMini, nullptr, false}};
    genericStaticsApi.vals.clear();
    CHECK(PrepareGenericStatics(1));
    SwitchGenericStatics(1);
    CHECK(!svcMain && !svcMini);
    svcMain = &bSvc[0];
    svcMini = &bSvc[1];
    CHECK(PrepareGenericStatics(2));
    SwitchGenericStatics(2);
    CHECK(!svcMain && !svcMini);
    svcMain = &cSvc[0];
    svcMini = &cSvc[1];
    SwitchGenericStatics(1);
    CHECK(svcMain == &bSvc[0] && svcMini == &bSvc[1]);
    SwitchGenericStatics(0);
    CHECK(svcMain == &hostSvc[0] && svcMini == &hostSvc[1]);
    ReleaseGenericStatics(1);
    CHECK(PrepareGenericStatics(1));
    SwitchGenericStatics(1);
    CHECK(!svcMain && !svcMini);
    SwitchGenericStatics(2);
    CHECK(svcMain == &cSvc[0] && svcMini == &cSvc[1]);
    ReleaseGenericStatics();
    CHECK(retained.empty() && svcMain == &hostSvc[0] && svcMini == &hostSvc[1]);

    // TradeUiHub dynamic detection: isolate only static initonly List<AuctionHouseItemsList>
    // regardless of field order, ignoring List<TradeUi> and static literal constants.
    struct FakeField {
        int flags;
        void* type;
    };
    struct FakeClass {
        const char* name;
        std::vector<FakeField*> fields;
        FakeField* itemsField = nullptr;
        void* elemClass = nullptr;
    };
    static FakeClass clsTradeUi{"TradeUi", {}};
    static FakeClass clsAuctionItemsList{"AuctionHouseItemsList", {}};
    static FakeClass clsTradeUiArr{"TradeUi[]", {}, nullptr, &clsTradeUi};
    static FakeClass clsAuctionArr{"AuctionHouseItemsList[]", {}, nullptr, &clsAuctionItemsList};
    static FakeField fTradeItems{0x0001, &clsTradeUiArr};
    static FakeField fAuctionItems{0x0001, &clsAuctionArr};
    static FakeClass clsListTradeUi{"List`1", {}, &fTradeItems};
    static FakeClass clsListAuction{"List`1", {}, &fAuctionItems};
    static FakeField fChew{0x0010 | 0x0020, &clsListTradeUi};
    static FakeField fChex{0x0010 | 0x0040, &clsListAuction}; // static literal must be ignored
    static FakeField fChey{0x0010 | 0x0020, &clsListAuction};
    static FakeClass clsHubForward{"gmk", {&fChew, &fChex, &fChey}};
    static FakeClass clsHubReversed{"gmk", {&fChey, &fChex, &fChew}};
    static FakeClass clsHubWithoutCards{"gmk", {&fChew, &fChex}};

    const auto prevNextField = optionsStateApi.nextField;
    const auto prevFieldFlags = optionsStateApi.fieldFlags;
    const auto prevFieldType = optionsStateApi.getFieldType;
    const auto prevClassName = api.classGetName;
    const auto prevGetField = api.classGetFieldFromName;
    optionsStateApi.nextField = [](void* cls, void** cursor) -> void* {
        auto& fields = static_cast<FakeClass*>(cls)->fields;
        const size_t idx = reinterpret_cast<size_t>(*cursor);
        if (idx >= fields.size()) return nullptr;
        *cursor = reinterpret_cast<void*>(idx + 1);
        return fields[idx];
    };
    optionsStateApi.fieldFlags = [](const void* field) { return static_cast<const FakeField*>(field)->flags; };
    optionsStateApi.getFieldType = [](const void* field) -> const void* { return static_cast<const FakeField*>(field)->type; };
    api.classGetName = [](void* cls) { return static_cast<FakeClass*>(cls)->name; };
    api.classGetFieldFromName = [](void* cls, const char* name) -> void* {
        return std::string_view(name) == "_items" ? static_cast<FakeClass*>(cls)->itemsField : nullptr;
    };
    const auto getElem = [](void* cls) -> void* { return static_cast<FakeClass*>(cls)->elemClass; };

    CHECK(FindTradeHubAuctionListField(&clsHubForward, &clsAuctionItemsList, getElem) == &fChey);
    CHECK(FindTradeHubAuctionListField(&clsHubReversed, &clsAuctionItemsList, getElem) == &fChey);
    CHECK(FindTradeHubAuctionListField(&clsHubWithoutCards, &clsAuctionItemsList, getElem) == nullptr);
    CHECK(FindTradeHubAuctionListField(nullptr, &clsAuctionItemsList, getElem) == nullptr);
    CHECK(FindTradeHubAuctionListField(&clsHubForward, &clsAuctionItemsList, nullptr) == nullptr);

    optionsStateApi.nextField = prevNextField;
    optionsStateApi.fieldFlags = prevFieldFlags;
    optionsStateApi.getFieldType = prevFieldType;
    api.classGetName = prevClassName;
    api.classGetFieldFromName = prevGetField;

    // Collection constructor failure on a non-ActionBar collection (such as TradeUiHub's
    // List<AuctionHouseItemsList>) must abort PrepareStatiquesGeneriques cleanly rather than
    // exposing a null list to the secondary session.
    Collection hostCards{{421}};
    void* cards = &hostCards;
    genericStaticsApi.refs = {{&cards, &cards, true, false}};
    failConstruction = 1;
    CHECK(!PrepareGenericStatics(1));
    CHECK(!genericStaticsRefs[1] && cards == &hostCards && retained.size() == 1);
    failConstruction = 0;
    CHECK(PrepareGenericStatics(1));
    SwitchGenericStatics(1);
    auto* cardsB = static_cast<Collection*>(cards);
    CHECK(cardsB && cardsB != &hostCards && cardsB->rows.empty());
    cardsB->rows.push_back(6625);
    CHECK(PrepareGenericStatics(2));
    SwitchGenericStatics(2);
    auto* cardsC = static_cast<Collection*>(cards);
    CHECK(cardsC && cardsC != &hostCards && cardsC != cardsB && cardsC->rows.empty());
    ReleaseGenericStatics(1);
    CHECK(PrepareGenericStatics(1));
    SwitchGenericStatics(1);
    CHECK(cards != cardsB && cards != &hostCards && static_cast<Collection*>(cards)->rows.empty());
    SwitchGenericStatics(0);
    CHECK(cards == &hostCards && hostCards.rows == std::vector<int>{421});
    ReleaseGenericStatics();
    CHECK(retained.empty() && cards == &hostCards);
}

void CheckFactoryLifetime() {
    InstallCollections();
    auto& factory = entityFactoryApi;
    decltype(factory.references) fields{};
    int host{}, child{}, registry{};
    fields[0] = &host;
    for (size_t i = 0; i < fields.size(); ++i) factory.references[i] = &fields[i];
    factory.tileBounds = {&bounds[0], &bounds[1]};
    void* converters[] = {&host, nullptr};
    factory.previousConverters = {&converters[0], &converters[1]};
    void* owner = &registry;
    SecondarySession session{};
    session.compObj = &owner;
    publishedSessions[1].store(&session);
    api.fieldGetValue = [](void* obj, void*, void* out) { *static_cast<void**>(out) = *static_cast<void**>(obj); };

    failConstruction = 2;
    CHECK(!PrepareEntityFactory(1));
    CHECK(!entityFactories[1].references && retained.size() == 1 && fields[0] == &host);
    CHECK(PrepareEntityFactory(1));
    failConstruction = 1;
    CHECK(!PrepareActorConverters(1));
    CHECK(!actorConverters[1]);
    CHECK(PrepareActorConverters(1));
    SwitchEntityFactory(1);
    SwitchActorConverters(1);
    CHECK(!fields[0] && fields[5] && fields[9] && fields[5] != fields[9]);
    CHECK(bounds[0] == INT32_MAX && bounds[1] == INT32_MIN);
    CHECK(converters[0] && converters[0] != &host && converters[1] == &registry);
    auto* queue = fields[5];
    fields[0] = &child;
    bounds = {-3, 10};
    CHECK(PrepareEntityFactory(otherSlot));
    SwitchEntityFactory(otherSlot);
    CHECK(!fields[0] && fields[5] != queue && bounds[0] == INT32_MAX);
    // An entity-specific callback can borrow another factory without changing
    // the visual session. Nested combat callbacks still have an explicit owner.
    static int bus;
    static void* service = &bus;
    static void* receiver = &service;
    struct StateMachine { void* padding[2]; void* owner; } task{{}, &receiver};
    mapApiReady = uiApiReady = true;
    worlds[1].created = true;
    bootstraps[1].stateObj = BootstrapState::Running;
    SessionOptionsFor(1)->bus = &bus;
    api.objectGetClass = [](void* obj) { return obj; };
    mapApi.networkPlacementClass = &receiver;
    mapApi.placementServiceClass = &service;
    visualSession = 1;
    factoryInitialized[1] = true;
    static int callbacks{};
    const auto verifyOwner = +[](void*, const void*) {
        ++callbacks;
        CHECK(visualSession == 1);
        CHECK(activeEntityFactorySession == 1);
        CHECK(bounds[0] == -3 && bounds[1] == 10);
    };
    auto callback = reinterpret_cast<const void*>(verifyOwner);
    HandleCombatStateMachine(&task, SessionCall::CombatPlacementStateMachine, callback, nullptr);
    CHECK(callbacks == 1 && activeEntityFactorySession == otherSlot && !fields[0]);
    secondaryGphServices[1] = &receiver;
    HandleGphSequencerStateMachine(&task, callback, nullptr);
    CHECK(callbacks == 2 && activeEntityFactorySession == otherSlot && !fields[0]);

    // The entity refresh resolves its owner through the service bus even when
    // the visual session already matches. Restore the borrowed factory afterward.
    const auto savedBindings = viewBindings;
    viewBindings.initialized = true;
    viewBindings.entityStateBusField = &bus;
    struct EntityRefresh { void* padding[3]; void* owner; } refresh{{}, &service};
    HandleServiceBusStateMachine(&refresh, SessionCall::EntityStateUpdateStateMachine, callback, nullptr);
    CHECK(callbacks == 3 && activeEntityFactorySession == otherSlot && !fields[0]);
    viewBindings = savedBindings;

    // Drive the real outer callback. It borrows a peer's factory for movement
    // while the visual session stays at 1, then resumes a task owned by 1.
    SwitchEntityFactory(1);
    factoryInitialized[otherSlot] = true;
    worlds[otherSlot].created = true;
    sessionRenders[otherSlot].scene = 42;
    static int peerEntity{}, peerObject{}, objectField{}, serviceField{}, busField{};
    factory.entityObjectField = &objectField;
    factory.populationServiceField = &serviceField;
    factory.populationBusField = &busField;
    const auto savedGetField = api.fieldGetValue;
    api.fieldGetValue = [](void* obj, void* field, void* out) {
        if (obj == &peerEntity && field == &objectField) *static_cast<void**>(out) = &peerObject;
        else if (obj == &receiver && field == &serviceField) *static_cast<void**>(out) = &service;
        else if (obj == &service && field == &busField) *static_cast<void**>(out) = &bus;
        else CHECK(false);
    };
    worldApi.objectScene = [](void* obj, const void*) -> UnityScene {
        CHECK(obj == &peerObject);
        return 42;
    };
    worldApi.getObjectLayer = [](void* obj, const void*) {
        CHECK(obj == &peerObject);
        return SessionLayer(otherSlot);
    };
    struct Resume {
        SessionCall call;
        size_t index;
        void* owner;
    };
    const auto move = +[](void* obj, int, const void* info) {
        CHECK(obj == &peerEntity && visualSession == 1 && activeEntityFactorySession == otherSlot);
        const auto& resume = *static_cast<const Resume*>(info);
        std::array<void*, 6> machine{};
        machine[resume.index] = resume.owner;
        const auto inner = +[](void*, const void*) {
            CHECK(visualSession == 1 && activeEntityFactorySession == 1);
            CHECK(bounds[0] == -3 && bounds[1] == 10);
            ++callbacks;
        };
        HandleEntityStateMachine(machine.data(), resume.call, reinterpret_cast<const void*>(inner), nullptr);
        CHECK(visualSession == 1 && activeEntityFactorySession == otherSlot);
        CHECK(bounds[0] == INT32_MAX && bounds[1] == INT32_MIN);
    };
    const Resume resumes[] = {
        {SessionCall::EntityStateMachineEuz10, 2, &receiver},
        {SessionCall::EntityStateMachineEuz20, 4, &receiver},
        {SessionCall::EntityStateMachineEvh10, 2, &service},
        {SessionCall::EntityStateMachineEvh20, 4, &service},
        {SessionCall::EntityStateMachineEvh28, 5, &service},
    };
    for (const auto& resume : resumes) {
        const int before = callbacks;
        HandleWithEntityFactory(&peerEntity, 0, SessionCall::EntityMove,
                                reinterpret_cast<const void*>(move), &resume);
        CHECK(callbacks == before + 1 && visualSession == 1 && activeEntityFactorySession == 1);
        CHECK(fields[0] == &child && fields[5] == queue && bounds[0] == -3 && bounds[1] == 10);
    }
    api.fieldGetValue = savedGetField;
    worlds[otherSlot].created = false;
    SwitchEntityFactory(otherSlot);

    // No guessed owner for uninitialized factories or unrelated nested work.
    factoryInitialized[1] = false;
    const auto unready = EnterVisualContext(1, SwitchOrigin::Combat);
    CHECK(activeEntityFactorySession == otherSlot);
    LeaveVisualContext(unready);
    factoryInitialized[1] = true;
    const auto unrelated = EnterVisualContext(1);
    CHECK(activeEntityFactorySession == otherSlot);
    LeaveVisualContext(unrelated);
    secondaryGphServices[1] = nullptr;
    visualSession = UNKNOWN_SESSION;
    worlds[1].created = false;
    SessionOptionsFor(1)->bus = nullptr;
    mapApiReady = uiApiReady = false;
    SwitchEntityFactory(1);
    CHECK(fields[0] == &child && fields[5] == queue && bounds[0] == -3 && bounds[1] == 10);

    int handles[5]{};
    for (auto& h : handles) retained.insert(&h);
    pendingEntities = {{&handles[0], &handles[1], &handles[2], 11, 0, 1},
                        {nullptr, &handles[3], nullptr, 12, 0, otherSlot},
                        {nullptr, &handles[4], nullptr, 13, 0, 1}};
    ReleaseEntityFactories(1);
    CHECK(fields[0] == &host && bounds[0] == 7 && bounds[1] == 42);
    CHECK(converters[0] == &host && !converters[1]);
    CHECK(pendingEntities.size() == 1 && pendingEntities.front().id == 12);
    CHECK(retained.count(&handles[3]) == 1 && !retained.count(&handles[4]));
    publishedSessions[1].store(nullptr);
    ReleaseEntityFactories();
    CHECK(retained.empty() && pendingEntities.empty());
}

void CheckPanelEviction() {
    struct Element { void* panel; };
    struct Entry { int hash; Element* key; };
    struct Dictionary { Entry entries[4]; int count; };
    static int host{}, child{}, remove{}, countField{}, entriesField{};
    static Element active{&host}, closed{&child}, orphan{}, transient{}, rejected{&child};
    static Dictionary a{{{1, &active}, {2, &closed}, {3, &orphan}, {-1, &closed}}, 5};
    static Dictionary b{{{4, &transient}, {5, &orphan}, {6, &rejected}, {7, nullptr}}, 4};
    genericStaticsApiReady = uiApiReady = worldApiReady = pointerApiReady = true;
    for (auto* dict : {&a, &b}) {
        genericStaticsApi.pvVisualElementDicts.push_back(
            {dict, &entriesField, &countField, sizeof(Entry), offsetof(Entry, hash), offsetof(Entry, key), &remove});
    }
    worldApi.arrayHeaderBytes = [] { return 0u; };
    worldApi.arrayLength = [](void*) { return 4u; };
    uiApi.visualElementPanel = [](void* key, const void*) { return static_cast<Element*>(key)->panel; };
    pointerApi.readStatic = [](void* field, void* out) { *static_cast<void**>(out) = field; };
    api.fieldGetValue = [](void* obj, void* field, void* out) {
        auto& dict = *static_cast<Dictionary*>(obj);
        if (field == &entriesField) *static_cast<void**>(out) = dict.entries;
        else { CHECK(field == &countField); *static_cast<int*>(out) = dict.count; }
    };
    pointerApi.invoke = [](const void* method, void* obj, void** args, void** error) -> void* {
        CHECK(method == &remove);
        for (auto& entry : static_cast<Dictionary*>(obj)->entries) {
            if (entry.hash < 0 || entry.key != args[0]) continue;
            if (entry.key == &rejected) *error = &remove;
            else entry.hash = -1;
            return nullptr;
        }
        CHECK(false);
        return nullptr;
    };
    CHECK(PurgePanelVisualElementDicts(&child) == 1);
    CHECK(a.entries[1].hash < 0 && b.entries[2].hash == 6);
    // Detached VisualElements (panel == nullptr) belong to pooled ListViews / cached UIHub
    // windows on surviving sessions and must stay tracked when another session closes so
    // UIUtils.Clear can remove the previous item's manipulator on rebind.
    CHECK(a.entries[0].hash == 1 && a.entries[2].hash == 3);
    CHECK(b.entries[0].hash == 4 && b.entries[1].hash == 5);
    CHECK(PurgePanelVisualElementDicts(&child) == 0);
    CHECK(PurgePanelVisualElementDicts(nullptr) == 0);
    CHECK(a.entries[2].hash == 3 && b.entries[0].hash == 4 && b.entries[1].hash == 5);

    // Rebinding a detached pooled auction house row (previously Bilboquet) to Ortie must still find
    // its tracking entry in UIUtils after another session closed, replace the old manipulator,
    // and dispatch only Ortie on click.
    int clickedItemId = 0;
    std::vector<int> rowManipulators{6625};
    auto rebindRow = [&](Element* row, int newItemId) {
        bool tracked = false;
        for (const auto& entry : a.entries) {
            if (entry.hash >= 0 && entry.key == row) {
                tracked = true;
                break;
            }
        }
        if (tracked) rowManipulators.clear();
        rowManipulators.push_back(newItemId);
    };
    orphan.panel = &host;
    rebindRow(&orphan, 421);
    CHECK(rowManipulators.size() == 1);
    clickedItemId = rowManipulators.front(); // Clickable.ProcessDownEvent stops after first handler.
    CHECK(clickedItemId == 421);
}

} // namespace shared_engine
