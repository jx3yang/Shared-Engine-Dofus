#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>

namespace shared_engine {

enum class ViewPresentation { Inactive, Loading, Foreground, Covered, VisibleBackground };

template <std::size_t ViewCount>
struct FramePresentation {
    std::bitset<ViewCount> render;
    std::bitset<ViewCount> visible;
    std::size_t visibleCount = 0;
};

inline constexpr std::size_t CoveredPreviewFrameInterval = 60;
inline constexpr std::uint64_t CoveredPreviewMinIntervalMs = 950;
inline constexpr std::uint64_t NeutralHostMinIntervalMs = 1000;

// Frame counts alone let previews run too often at high refresh rates.
// Keep covered taskbar/Alt-Tab previews fresh at ~1 Hz without stealing main-thread
// render budget from active game views.
inline bool AllowThrottledRender(std::uint64_t nowMs, std::uint64_t& lastRenderMs,
                                 std::uint64_t minIntervalMs) noexcept {
    if (lastRenderMs != 0 && (nowMs - lastRenderMs) < minIntervalMs) return false;
    lastRenderMs = nowMs;
    return true;
}

template <std::size_t ViewCount>
FramePresentation<ViewCount> SchedulePresentation(std::uint64_t frame,
                                                 const std::array<ViewPresentation, ViewCount>& views,
                                                 bool primaryVisible) {
    constexpr std::size_t previewInterval = CoveredPreviewFrameInterval;
    static_assert(ViewCount > 0 && ViewCount <= previewInterval);

    FramePresentation<ViewCount> result;
    result.visibleCount = primaryVisible ? 1 : 0;
    bool hasForeground = false;
    std::array<std::size_t, ViewCount> background{};
    std::size_t backgroundCount = 0;

    for (std::size_t i = 0; i < ViewCount; ++i) {
        switch (views[i]) {
        case ViewPresentation::Loading:
            result.visible.set(i);
            result.render.set(i);
            break;
        case ViewPresentation::Foreground:
            hasForeground = true;
            ++result.visibleCount;
            result.visible.set(i);
            result.render.set(i);
            break;
        case ViewPresentation::Covered:
            break;
        case ViewPresentation::VisibleBackground:
            ++result.visibleCount;
            result.visible.set(i);
            background[backgroundCount++] = i;
            break;
        case ViewPresentation::Inactive:
            break;
        }
    }

    const std::size_t baseInterval = result.visibleCount >= 4
        ? 4
        : ((hasForeground && backgroundCount > 0) ? 3 : 2);
    const std::size_t backgroundPeriod = (std::max)(baseInterval, backgroundCount);
    const auto turn = frame % backgroundPeriod;
    if (turn < backgroundCount) result.render.set(background[static_cast<std::size_t>(turn)]);

    // Stagger covered previews across all slots at ~1 Hz and nudge their phase off
    // VisibleBackground render frames whenever idle slots exist, avoiding 3-camera spikes.
    for (std::size_t i = 0; i < ViewCount; ++i) {
        if (views[i] != ViewPresentation::Covered) continue;
        // Center each preview in its slot. Phase zero is already used by the
        // neutral host and covered primary camera.
        std::size_t phase = (2 * i + 1) * previewInterval / (2 * ViewCount);
        if (backgroundCount > 0 && backgroundCount < backgroundPeriod) {
            const std::size_t rem = phase % backgroundPeriod;
            if (rem < backgroundCount) {
                phase = (phase + (backgroundCount - rem)) % previewInterval;
            }
        }
        if (frame % previewInterval == phase) result.render.set(i);
    }
    return result;
}

} // namespace shared_engine
