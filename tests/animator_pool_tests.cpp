#include "world/loop_observer.h"
#include "world/animator_pool.h"
#include "presentation/frame_presentation.h"
#include "sessions/layer_state.h"
#include "test_check.h"
#include <cmath>
#include <iterator>
#include <string_view>
#include <limits>

namespace {
void CheckBackgroundLoop(int engineHz, int animationHz) {
    using namespace shared_engine;
    std::array<ViewPresentation, 8> views{};
    views[0] = ViewPresentation::Foreground;
    views[1] = ViewPresentation::VisibleBackground;
    Animator2DPacingInput anim{};
    anim.initialized = anim.active = anim.looping = true;
    anim.frameCount = 40;
    anim.frameRate = animationHz;
    const float duration = 1.0f / animationHz;
    int steps = 0;
    for (int tick = 1; tick <= engineHz * 10; ++tick) {
        const auto plan = SchedulePresentation(tick, views, false);
        anim.sessionRendered = plan.render.test(1) && plan.visible.test(1);
        anim.now = static_cast<float>(tick) / engineHz;
        const auto decision = ComputeAnimator2DPacing(anim);
        if (decision.action != Animator2DPacingAction::None) anim.lastFrameTime = decision.adjustedLastFrameTime;
        const int delta = static_cast<int>((anim.now - anim.lastFrameTime) / duration);
        CHECK(delta == 0 || (anim.sessionRendered && delta == 1));
        if (delta) {
            ++steps;
            anim.lastFrameTime = anim.now;
        }
    }
    // At most one background presentation period of delay per step.
    CHECK(steps >= (engineHz * 10) / ((engineHz + animationHz - 1) / animationHz + 3));
    CHECK(steps <= animationHz * 10);
}
} // namespace

int main() {
    {
        shared_engine::LoopObserver observer{};
        auto step = [&](int tick, int clip, bool loop, int frame = 0, bool held = false, int slot = 1) {
            observer.Observe(16, slot, tick, tick * 0.125f, clip, frame, loop, !clip, held, true, 20);
        };
        step(1, 1, true);
        step(2, 2, false);
        step(3, 2, false);
        step(4, 1, true);
        step(5, 1, true, 1);
        step(6, 1, true, 2);
        CHECK(observer.counts.same == 1 && observer.counts.moving == 1);
        step(7, 2, false);
        for (int i = 8; i <= 13; ++i) step(i, 3, true);
        CHECK(observer.counts.changed == 1 && observer.counts.unchanged == 1);
        step(14, 2, false);
        for (int i = 15; i <= 19; ++i) step(i, 3, true, 0, true);
        CHECK(observer.counts.held == 1);
        step(20, 2, false);
        step(22, 1, true);
        step(23, 2, false);
        step(24, 3, true, 0, false, 2);
        CHECK(observer.counts.same == 2 && observer.counts.changed == 1);
        CHECK(observer.foreground.returns == 3 && observer.foreground.multi == 3);
        CHECK(observer.foreground.stillMulti == 1 && !observer.foreground.direct);
        auto pose = [&](int tick, int clip, bool loop, int frames, bool focused) {
            observer.Observe(16, 2, tick, tick * 0.125f, clip, 0, loop, false, false, focused, frames);
        };
        pose(25, 4, true, 1, true);
        CHECK(observer.foreground.direct == 1 && observer.foreground.single == 1);
        pose(26, 5, true, 20, false); // focus change starts a fresh observation
        pose(27, 2, false, 0, false);
        for (int i = 28; i <= 32; ++i) pose(i, 4, true, 1, false);
        CHECK(observer.background.returns == 1 && observer.background.single == 1);
        CHECK(!observer.background.stillMulti && !observer.background.direct);
        pose(33, 5, true, 0, false);
        CHECK(observer.background.unknown == 1 && observer.background.direct == 1);
    }
    using namespace shared_engine;

    {
        LoopObserver trace{};
        auto step = [&](unsigned tick, int clip, int instance, bool loop, int frames, bool pending = false) {
            trace.Observe(16, 1, tick, tick * 0.05f, clip, 0, loop, pending, false, true, frames, instance);
        };
        auto last = [&]() -> const LoopObserver::Event& {
            CHECK(trace.eventCount > 0);
            return trace.events[trace.eventCount - 1];
        };
        step(1, 11, 101, true, 1);
        step(2, 15, 0, false, 0);
        step(3, 0, 0, false, 0);
        step(4, 11, 101, true, 1);
        CHECK(std::string_view(last().kind) == "uncertain" && last().actionTicks == 2);
        CHECK(trace.foreground.returns == 0 && trace.counts.same == 0);

        // A genuine one-frame return followed by a hidden action must never
        // look like a direct recovery, even when the wrapper stays the same.
        step(5, 15, 0, false, 0);
        step(6, 11, 101, true, 1);
        CHECK(std::string_view(last().kind) == "return" && last().same);
        step(7, 15, 0, false, 0, true);
        step(8, 11, 102, true, 30);
        CHECK(std::string_view(last().kind) == "uncertain" && !last().same);
        CHECK(trace.foreground.direct == 0 && trace.foreground.returns == 1);
        step(9, 11, 102, true, 30, true);
        step(10, 11, 102, true, 30);
        CHECK(last().tick == 10 && std::string_view(last().kind) == "uncertain");

        step(11, 11, 103, true, 30);
        CHECK(std::string_view(last().kind) == "direct" && !last().same);
        step(12, 15, 0, false, 0);
        step(13, 11, 104, true, 1);
        CHECK(std::string_view(last().kind) == "return" && !last().same);
        CHECK(trace.counts.changed == 1 && trace.counts.same == 1);
        step(14, 11, 104, true, 30);
        CHECK(std::string_view(last().kind) == "uncertain" && last().before == 1 && last().after == 30);
        step(15, 11, 0, true, 0);
        step(16, 11, 105, true, 30);
        CHECK(last().tick == 16 && std::string_view(last().kind) == "uncertain");
        CHECK(trace.foreground.direct == 1 && trace.foreground.returns == 2);
        trace.Mark(LoopObserver::Marker::PopulationRepair, 1, 16);
        CHECK(std::string_view(last().kind) == "population_repair");
        trace.Mark(LoopObserver::Marker::CombatRepair, 1, 16);
        CHECK(std::string_view(last().kind) == "combat_repair");
    }

    {
        LoopObserver trace{};
        auto observe = [&](unsigned tick, int clip, bool loop, int frames, int actor = 16) {
            trace.Observe(actor, 1, tick, tick * 0.05f, clip, 0, loop, false, false, true, frames);
        };
        observe(1, 11, true, 1);
        trace.Mark(LoopObserver::Marker::Placement, 1, 1);
        trace.Mark(LoopObserver::Marker::Placement, 1, 1);
        trace.Mark(LoopObserver::Marker::Refresh, UNKNOWN_SESSION, 1);
        observe(2, 11, true, 1);
        observe(3, 15, false, 0);
        observe(4, 15, false, 0);
        observe(5, 11, true, 1);
        observe(6, 21, true, 30);
        CHECK(trace.eventCount == 5);
        CHECK(std::string_view(trace.events[1].kind) == "placement");
        CHECK(std::string_view(trace.events[2].kind) == "snapshot");
        const auto& returned = trace.events[3];
        CHECK(std::string_view(returned.kind) == "return" && returned.actionTicks == 2);
        CHECK(returned.before == 1 && returned.after == 1 && returned.same);
        CHECK(trace.events[4].track == returned.track && trace.events[4].after == 30);
        CHECK(std::string_view(trace.events[4].kind) == "direct");
        observe(8, 21, true, 30);
        CHECK(trace.events[5].track != returned.track);
        // Same bucket, different actor. Both histories must survive.
        observe(8, 21, true, 30, 8192);
        observe(9, 21, true, 30);
        observe(9, 21, true, 30, 8192);
        CHECK(trace.eventCount == 7 && trace.events[6].track != trace.events[5].track);
        for (unsigned i = 1; i <= 60; ++i) trace.Mark(LoopObserver::Marker::Refresh, 1, i);
        CHECK(trace.eventCount == trace.events.size() && trace.dropped == 3);
    }

    constexpr unsigned byCoreCount[] = {0, 0, 0, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4};
    for (unsigned cores = 0; cores <= 32; ++cores) {
        const unsigned expected = cores < std::size(byCoreCount) ? byCoreCount[cores] : 5;
        CHECK(ComputeExtraAnimatorWorkers(cores) == expected);
    }

    // An explicit zero keeps only the native worker.
    CHECK(ComputeExtraAnimatorWorkers(20, 0u) == 0);
    CHECK(ComputeExtraAnimatorWorkers(2, 3u) == 3);
    CHECK(ComputeExtraAnimatorWorkers(20, 8u) == 8);
    CHECK(ComputeExtraAnimatorWorkers(20, 99u) == MaxOverrideAnimatorWorkers);

    // Quiet queues need no extra workers.
    CHECK(ComputeActiveExtraAnimatorWorkers(-1, 5) == 0);
    CHECK(ComputeActiveExtraAnimatorWorkers(0, 5) == 0);
    constexpr int wakeAt[] = {16, 48, 96, 160, 240, 320, 400, 480};
    static_assert(std::size(wakeAt) == MaxOverrideAnimatorWorkers);
    for (unsigned limit = 0; limit <= MaxOverrideAnimatorWorkers; ++limit) {
        for (unsigned i = 0; i < limit; ++i) {
            CHECK(ComputeActiveExtraAnimatorWorkers(wakeAt[i] - 1, limit) == i);
            CHECK(ComputeActiveExtraAnimatorWorkers(wakeAt[i], limit) == i + 1);
        }
        CHECK(ComputeActiveExtraAnimatorWorkers(1000, limit) == limit);
    }

    // Each worker sleeps below its wake threshold. Both thresholds increase with the worker index.
    for (unsigned i = 0; i < MaxOverrideAnimatorWorkers; ++i) {
        CHECK(AnimatorWorkerSleepThreshold(i) < AnimatorWorkerWakeThreshold(i));
        if (i > 0) {
            CHECK(AnimatorWorkerWakeThreshold(i) > AnimatorWorkerWakeThreshold(i - 1));
            CHECK(AnimatorWorkerSleepThreshold(i) > AnimatorWorkerSleepThreshold(i - 1));
        }
    }

    // SessionDeCouche is the exact inverse of CoucheSession for all secondary slots.
    for (int s = FIRST_SECONDARY_SESSION; s < MAX_SESSIONS; ++s) {
        const int layer = SessionLayer(s);
        CHECK(IsSecondaryLayer(layer));
        CHECK(SessionFromLayer(layer) == s);
    }
    CHECK(SessionFromLayer(0) == 0);
    CHECK(SessionFromLayer(FIRST_SECONDARY_LAYER - 1) == 0);
    CHECK(SessionFromLayer(31) == 0);

    // Animator2D pacing: unrendered secondary view holds looping animators below 1 step,
    // then advances cleanly by 1 pre-buffered frame on its next rendered frame (16.67 ms later).
    Animator2DPacingInput base{};
    base.now = 100.0f;
    base.lastFrameTime = 99.90f; // 100 ms elapsed at 25 FPS (40 ms/frame -> delta=2)
    base.frameRate = 25;
    base.currentFrame = 4;
    base.frameCount = 20;
    base.bufferState = Animator2DBufferState::Pending;
    base.storedFrameIndex = 5;
    base.sessionRendered = false;
    base.looping = true;
    base.initialized = true;
    base.active = true;

    const auto held = ComputeAnimator2DPacing(base);
    CHECK(held.action == Animator2DPacingAction::HoldUnrendered);
    const float frameDuration = 1.0f / 25.0f;
    CHECK(static_cast<int>((base.now - held.adjustedLastFrameTime) / frameDuration) == 0);

    // Next frame 16.67 ms later when the view IS rendered: deltaFrames == 1 (hits Pending buffer).
    Animator2DPacingInput nextRendered = base;
    nextRendered.sessionRendered = true;
    nextRendered.now = base.now + (1.0f / 60.0f);
    nextRendered.lastFrameTime = held.adjustedLastFrameTime;
    CHECK(static_cast<int>((nextRendered.now - nextRendered.lastFrameTime) / frameDuration) == 1);
    CHECK(ComputeAnimator2DPacing(nextRendered).action == Animator2DPacingAction::None);

    // Unrendered view with elapsed below hold fraction needs no write.
    Animator2DPacingInput freshUnrendered = base;
    freshUnrendered.lastFrameTime = base.now - 0.010f;
    CHECK(ComputeAnimator2DPacing(freshUnrendered).action == Animator2DPacingAction::None);

    // Rendered view after a lag spike (130 ms -> deltaFrames=3) with Pending next frame:
    // clamps step to exactly 1 frame so Compute hits ApplyBufferedFrame instead of ComputeUnbufferedFrame.
    Animator2DPacingInput spikeRendered = base;
    spikeRendered.sessionRendered = true;
    spikeRendered.lastFrameTime = base.now - 0.130f;
    const auto clamped = ComputeAnimator2DPacing(spikeRendered);
    CHECK(clamped.action == Animator2DPacingAction::ClampToBufferedStep);
    CHECK(static_cast<int>((spikeRendered.now - clamped.adjustedLastFrameTime) / frameDuration) == 1);

    // Wrap-around check: last frame of loop (19) wraps next buffered frame to 0.
    Animator2DPacingInput wrap = spikeRendered;
    wrap.currentFrame = 19;
    wrap.storedFrameIndex = 0;
    CHECK(ComputeAnimator2DPacing(wrap).action == Animator2DPacingAction::ClampToBufferedStep);
    wrap.storedFrameIndex = 1;
    CHECK(ComputeAnimator2DPacing(wrap).action == Animator2DPacingAction::None);

    // Must not clamp if buffer is not Pending (Ready/Running) or if animation is non-looping / transitioning.
    Animator2DPacingInput notBuffered = spikeRendered;
    notBuffered.bufferState = Animator2DBufferState::Ready;
    CHECK(ComputeAnimator2DPacing(notBuffered).action == Animator2DPacingAction::None);
    notBuffered.bufferState = Animator2DBufferState::Running;
    CHECK(ComputeAnimator2DPacing(notBuffered).action == Animator2DPacingAction::None);

    Animator2DPacingInput oneShot = base;
    oneShot.looping = false;
    CHECK(ComputeAnimator2DPacing(oneShot).action == Animator2DPacingAction::None);
    oneShot.sessionRendered = true;
    CHECK(ComputeAnimator2DPacing(oneShot).action == Animator2DPacingAction::None);

    Animator2DPacingInput transitioning = base;
    transitioning.hasPendingAnimation = true;
    CHECK(ComputeAnimator2DPacing(transitioning).action == Animator2DPacingAction::None);

    Animator2DPacingInput forced = base;
    forced.forceRefresh = true;
    CHECK(ComputeAnimator2DPacing(forced).action == Animator2DPacingAction::None);

    Animator2DPacingInput inactive = base;
    inactive.active = false;
    CHECK(ComputeAnimator2DPacing(inactive).action == Animator2DPacingAction::None);

    Animator2DPacingInput badTime = base;
    badTime.now = std::numeric_limits<float>::quiet_NaN();
    CHECK(ComputeAnimator2DPacing(badTime).action == Animator2DPacingAction::None);

    // High uptime precision safety (28 hours = ~100000 s, 60 FPS animation): still never advances while held.
    Animator2DPacingInput highUptime = base;
    highUptime.now = 100000.0f;
    highUptime.lastFrameTime = 99999.0f;
    highUptime.frameRate = 60;
    const auto highHeld = ComputeAnimator2DPacing(highUptime);
    CHECK(highHeld.action == Animator2DPacingAction::HoldUnrendered);
    CHECK(static_cast<int>((highUptime.now - highHeld.adjustedLastFrameTime) / (1.0f / 60.0f)) <= 0);
    for (int hz : {60, 120, 144, 240}) {
        CheckBackgroundLoop(hz, 12);
        CheckBackgroundLoop(hz, 25);
    }
}
