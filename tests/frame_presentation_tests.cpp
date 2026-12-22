#include "presentation/frame_presentation.h"
#include "session_slots.h"
#include "test_check.h"

#include <array>
#include <cstdint>
#include <limits>

using shared_engine::MAX_SECONDARY_SESSIONS;
using shared_engine::SchedulePresentation;
using shared_engine::ViewPresentation;

namespace {

void LoadingViewsReceiveTheirFirstFrame() {
    std::array<ViewPresentation, MAX_SECONDARY_SESSIONS> views{};
    views[0] = ViewPresentation::Loading;
    views[1] = ViewPresentation::Foreground;
    views[5] = ViewPresentation::Loading;

    for (std::uint64_t frame = 0; frame < 60; ++frame) {
        const auto plan = SchedulePresentation(frame, views, false);
        CHECK(plan.visibleCount == 1);
        CHECK(plan.render.count() == 3);
        CHECK(plan.render.test(0) && plan.render.test(1) && plan.render.test(5));
        CHECK(plan.visible == plan.render);
    }

    views.fill(ViewPresentation::Inactive);
    const auto plan = SchedulePresentation(60, views, false);
    CHECK(plan.visibleCount == 0 && plan.render.none() && plan.visible.none());
}

void VisibleBackgroundUsesOneBudgetPerFrame() {
    std::array<ViewPresentation, MAX_SECONDARY_SESSIONS> views{};
    views.fill(ViewPresentation::VisibleBackground);
    for (std::uint64_t frame = 0; frame < 3 * views.size(); ++frame) {
        const auto plan = SchedulePresentation(frame, views, false);
        CHECK(plan.visibleCount == views.size() && plan.render.count() == 1);
        CHECK(plan.render.test(frame % views.size()));
    }
}

void VisibilitySetsCadenceWithoutChangingDeclaredWindowOrder() {
    std::array<ViewPresentation, MAX_SECONDARY_SESSIONS> views{};
    views[0] = ViewPresentation::Foreground;
    views[3] = ViewPresentation::VisibleBackground;
    views[5] = ViewPresentation::VisibleBackground;

    const auto threeVisibleTurn0 = SchedulePresentation(0, views, false);
    CHECK(threeVisibleTurn0.visibleCount == 3);
    CHECK(threeVisibleTurn0.render.count() == 2 && threeVisibleTurn0.render.test(3));
    const auto threeVisibleIdle = SchedulePresentation(2, views, false);
    CHECK(threeVisibleIdle.visibleCount == 3);
    CHECK(threeVisibleIdle.render.count() == 1 && threeVisibleIdle.render.test(0));
    const auto fourVisible = SchedulePresentation(2, views, true);
    CHECK(fourVisible.visibleCount == 4);
    CHECK(fourVisible.render.count() == 1 && fourVisible.render.test(0));
    const auto followingTurn = SchedulePresentation(5, views, true);
    CHECK(followingTurn.render.count() == 2 && followingTurn.render.test(5));
}

void CoveredPreviewsAreStaggeredAcrossEverySlot() {
    using shared_engine::CoveredPreviewFrameInterval;

    std::array<ViewPresentation, MAX_SECONDARY_SESSIONS> views{};
    views.fill(ViewPresentation::Covered);
    std::array<unsigned, MAX_SECONDARY_SESSIONS> counts{};
    for (std::uint64_t frame = 0; frame < 5 * CoveredPreviewFrameInterval; ++frame) {
        const auto plan = SchedulePresentation(frame, views, false);
        CHECK(plan.visibleCount == 0 && plan.visible.none() && plan.render.count() <= 1);
        for (std::size_t slot = 0; slot < views.size(); ++slot) {
            if (plan.render.test(slot)) ++counts[slot];
        }
    }
    for (unsigned count : counts) CHECK(count == 5);
}

void CoveredPreviewsAvoidHostRefresh() {
    for (std::size_t backgrounds = 0; backgrounds <= 3; ++backgrounds) {
        std::array<ViewPresentation, MAX_SECONDARY_SESSIONS> views{};
        views.fill(ViewPresentation::Covered);
        views[1] = ViewPresentation::Foreground;
        for (std::size_t i = 0; i < backgrounds; ++i) views[2 + i] = ViewPresentation::VisibleBackground;
        std::array<unsigned, MAX_SECONDARY_SESSIONS> counts{};
        for (std::uint64_t frame = 0; frame < shared_engine::CoveredPreviewFrameInterval; ++frame) {
            const auto plan = SchedulePresentation(frame, views, false);
            CHECK(plan.render.count() <= 2);
            for (std::size_t i = 0; i < views.size(); ++i) {
                if (views[i] == ViewPresentation::Covered && plan.render.test(i)) {
                    CHECK(frame != 0);
                    ++counts[i];
                }
            }
        }
        for (std::size_t i = 0; i < views.size(); ++i) {
            if (views[i] == ViewPresentation::Covered) CHECK(counts[i] == 1);
        }
    }
}

void CoveredPreviewsAvoidVisibleBackgroundCollisions() {
    using shared_engine::CoveredPreviewFrameInterval;

    std::array<ViewPresentation, MAX_SECONDARY_SESSIONS> views{};
    views.fill(ViewPresentation::Covered);
    views[0] = ViewPresentation::Foreground;
    views[1] = ViewPresentation::VisibleBackground;

    std::array<unsigned, MAX_SECONDARY_SESSIONS> counts{};
    for (std::uint64_t frame = 0; frame < 3 * CoveredPreviewFrameInterval; ++frame) {
        const auto plan = SchedulePresentation(frame, views, false);
        CHECK(plan.visibleCount == 2);
        CHECK(plan.visible.test(0) && plan.visible.test(1) && plan.visible.count() == 2);
        CHECK(plan.render.test(0));
        // Never collide a Covered preview with VisibleBackground when idle frames exist.
        CHECK(plan.render.count() <= 2);
        for (std::size_t slot = 0; slot < views.size(); ++slot) {
            if (plan.render.test(slot)) ++counts[slot];
        }
    }
    CHECK(counts[0] == 3 * CoveredPreviewFrameInterval);
    CHECK(counts[1] == CoveredPreviewFrameInterval);
    for (std::size_t slot = 2; slot < views.size(); ++slot) {
        CHECK(counts[slot] == 3);
    }
}

void TimeGatedThrottlingCapsHighRefreshRatesAndPreserves60Hz() {
    using shared_engine::AllowThrottledRender;
    using shared_engine::CoveredPreviewFrameInterval;
    using shared_engine::CoveredPreviewMinIntervalMs;
    using shared_engine::NeutralHostMinIntervalMs;

    // Rounding to 15.625 ms Windows ticks must preserve every 1 Hz preview slot at 60 Hz.
    std::uint64_t lastCovered60 = 0;
    unsigned coveredRenders60 = 0;
    for (std::uint64_t frame = 0; frame < 300; ++frame) {
        const double realMs = 1000.0 + static_cast<double>(frame) * (1000.0 / 60.0);
        const auto tick64Ms = static_cast<std::uint64_t>(static_cast<std::uint64_t>(realMs / 15.625) * 15.625);
        if (frame % CoveredPreviewFrameInterval == 0
            && AllowThrottledRender(tick64Ms, lastCovered60, CoveredPreviewMinIntervalMs)) {
            ++coveredRenders60;
        }
    }
    CHECK(coveredRenders60 == 5);

    // At 240 Hz and 250 Hz, time gating caps covered previews to ~1 Hz.
    const auto checkRate = [](unsigned hz, unsigned previews, unsigned hostFrames) {
        std::uint64_t lastCovered = 0, lastNeutral = 0;
        unsigned coveredRenders = 0, neutralRenders = 0;
        for (std::uint64_t frame = 0; frame < 1200; ++frame) {
            const auto nowMs = 1000 + frame * 1000 / hz;
            if (frame % CoveredPreviewFrameInterval == 0
                && AllowThrottledRender(nowMs, lastCovered, CoveredPreviewMinIntervalMs)) ++coveredRenders;
            if (frame % 60 == 0
                && AllowThrottledRender(nowMs, lastNeutral, NeutralHostMinIntervalMs)) ++neutralRenders;
        }
        CHECK(coveredRenders == previews);
        CHECK(neutralRenders == hostFrames);
    };
    checkRate(240, 5, 5);
    checkRate(250, 5, 4);
}

void ThrottleUsesTheLastAcceptedFrameAcrossClockWrap() {
    using shared_engine::AllowThrottledRender;
    constexpr auto start = std::numeric_limits<std::uint64_t>::max() - 99;
    std::uint64_t last = 0;
    CHECK(AllowThrottledRender(start, last, 150));
    CHECK(!AllowThrottledRender(49, last, 150) && last == start);
    CHECK(AllowThrottledRender(50, last, 150) && last == 50);
    CHECK(!AllowThrottledRender(50, last, 150));
}

} // namespace

int main() {
    LoadingViewsReceiveTheirFirstFrame();
    VisibleBackgroundUsesOneBudgetPerFrame();
    VisibilitySetsCadenceWithoutChangingDeclaredWindowOrder();
    CoveredPreviewsAreStaggeredAcrossEverySlot();
    CoveredPreviewsAvoidHostRefresh();
    CoveredPreviewsAvoidVisibleBackgroundCollisions();
    TimeGatedThrottlingCapsHighRefreshRatesAndPreserves60Hz();
    ThrottleUsesTheLastAcceptedFrameAcrossClockWrap();
}
