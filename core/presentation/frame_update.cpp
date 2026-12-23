#include "win32_view.h"
#include "view_state.h"
#include "runtime/perf_telemetry.h"

namespace shared_engine {

#ifdef DOFUS_SHARED_ENGINE

void PresentViewFrame(const ViewFrame& viewFrame) {
    const bool profile = viewFrame.hasFirstFrame && IsPerfEnabled();
    if (profile) {
        const int focusS = viewFrame.focusedSession;
        const char focusChar = IsValidSession(focusS) ? SessionLetter(focusS) : '-';
        BeginPerfFrame(focusChar, viewFrame.windowCount, static_cast<int>(viewFrame.presentation.visibleCount),
                       viewApi.targetFrameRate(nullptr), viewApi.currentVsync(nullptr));
    }
    const std::uint64_t tPresent = profile ? PerfClock() : 0;
    for (int s = 1; s < MAX_SESSIONS; ++s) {
        if (!views[s].textureHandle) continue;
        __try {
            UpdateView(s, viewFrame);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            StopViewOnException(s);
        }
    }
    if (tPresent) AddPerfSection(PerfSection::PresentViews, tPresent);
}

#endif // DOFUS_SHARED_ENGINE

} // namespace shared_engine
