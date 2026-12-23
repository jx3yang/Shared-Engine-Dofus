#include "presentation/view_state.h"
#include "presentation/win32_view.h"
#include "runtime/perf_telemetry.h"
#include "test_check.h"

namespace {
bool profile = true;
int reports = 0;
int presentTimed = 0;
char lastFocus = '?';
int stopped = 0;
std::array<int, shared_engine::MAX_SESSIONS> updates{};
}

namespace shared_engine {
bool IsPerfEnabled() noexcept { return profile; }

void BeginPerfFrame(char focus, int windows, int visible, int rate, int sync) {
    CHECK(windows == 3 && visible == 2);
    CHECK(rate == 120 && sync == 1);
    lastFocus = focus;
    ++reports;
}

void AddPerfSection(PerfSection section, std::uint64_t frameStartTicks) {
    CHECK(section == PerfSection::PresentViews && frameStartTicks != 0);
    ++presentTimed;
}

void UpdateView(int slot, const ViewFrame&) {
    CHECK(IsSecondarySession(slot));
    ++updates[slot];
    if (slot == 2) RaiseException(0xe0420001, 0, 0, nullptr);
}

void StopViewOnException(int slot) {
    CHECK(slot == 2);
    ++stopped;
    views[slot].textureHandle = nullptr;
}
} // namespace shared_engine

int main() {
    using namespace shared_engine;
    ViewFrame frame{};
    PresentViewFrame(frame);
    CHECK(reports == 0 && presentTimed == 0 && stopped == 0);
    viewApi.targetFrameRate = [](const void*) { return 120; };
    viewApi.currentVsync = [](const void*) { return 1; };
    frame.hasViews = true;
    views[1].textureHandle = &updates[1];
    PresentViewFrame(frame);
    CHECK(updates[1] == 1 && reports == 0 && presentTimed == 0 && stopped == 0);
    updates.fill(0);
    for (int slot : {1, 2, MAX_SESSIONS - 1}) views[slot].textureHandle = &updates[slot];
    frame.hasViews = frame.hasFirstFrame = true;
    frame.focusedSession = 1;
    frame.windowCount = 3;
    frame.presentation.visibleCount = 2;
    PresentViewFrame(frame);
    CHECK(reports == 1 && presentTimed == 1 && lastFocus == 'B' && stopped == 1);
    CHECK(updates[1] == 1 && updates[2] == 1 && updates.back() == 1);
    frame.focusedSession = UNKNOWN_SESSION;
    PresentViewFrame(frame);
    CHECK(reports == 2 && presentTimed == 2 && lastFocus == '-' && stopped == 1);
    CHECK(updates[1] == 2 && updates[2] == 1 && updates.back() == 2);
    for (int index = 3; index < MAX_SESSIONS - 1; ++index) CHECK(updates[index] == 0);
    // With profiling disabled, presentation must never call the Unity timing getters.
    profile = false;
    viewApi.targetFrameRate = nullptr;
    viewApi.currentVsync = nullptr;
    PresentViewFrame(frame);
    CHECK(reports == 2 && presentTimed == 2);
    CHECK(updates[1] == 3 && updates.back() == 3);
}
