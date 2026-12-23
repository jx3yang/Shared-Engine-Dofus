#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace shared_engine {

// Animator2D normally uses one worker. Extra workers share its locked BufferRequest
// queue under load to reduce main-thread calls to ComputeUnbufferedFrame.
constexpr unsigned MaxExtraAnimatorWorkers = 5;
constexpr unsigned MaxOverrideAnimatorWorkers = 8;

constexpr unsigned ComputeExtraAnimatorWorkers(
    unsigned logicalCores,
    std::optional<unsigned> overrideExtra = std::nullopt) noexcept {
    if (overrideExtra.has_value()) {
        return std::min(*overrideExtra, MaxOverrideAnimatorWorkers);
    }
    if (logicalCores <= 2) return 0;
    if (logicalCores <= 4) return 1;
    const unsigned scaled = logicalCores / 3;
    return std::clamp(scaled, 2u, MaxExtraAnimatorWorkers);
}

constexpr int AnimatorWorkerWakeThreshold(unsigned workerIndex) noexcept {
    constexpr std::array<int, MaxExtraAnimatorWorkers> thresholds{16, 48, 96, 160, 240};
    if (workerIndex < thresholds.size()) return thresholds[workerIndex];
    return thresholds.back() + static_cast<int>(workerIndex - (thresholds.size() - 1)) * 80;
}

constexpr int AnimatorWorkerSleepThreshold(unsigned workerIndex) noexcept {
    constexpr std::array<int, MaxExtraAnimatorWorkers> thresholds{4, 20, 48, 88, 140};
    if (workerIndex < thresholds.size()) return thresholds[workerIndex];
    return thresholds.back() + static_cast<int>(workerIndex - (thresholds.size() - 1)) * 50;
}

constexpr unsigned ComputeActiveExtraAnimatorWorkers(int queueSize, unsigned maxExtra) noexcept {
    if (queueSize <= 0 || maxExtra == 0) return 0;
    unsigned active = 0;
    while (active < maxExtra && queueSize >= AnimatorWorkerWakeThreshold(active)) {
        ++active;
    }
    return active;
}

enum class Animator2DBufferState : std::int32_t {
    Ready = 0,
    Running = 1,
    Pending = 2,
};

struct Animator2DPacingInput {
    float now = 0.0f;
    float lastFrameTime = 0.0f;
    std::int32_t frameRate = 0;
    std::int32_t currentFrame = 0;
    std::int32_t frameCount = 0;
    Animator2DBufferState bufferState = Animator2DBufferState::Ready;
    std::int32_t storedFrameIndex = -1;
    bool sessionRendered = true;
    bool looping = false;
    bool initialized = false;
    bool active = false;
    bool suspended = false;
    bool paused = false;
    bool freezeAtZero = false;
    bool forceRefresh = false;
    bool hasPendingAnimation = false;
};

enum class Animator2DPacingAction : std::uint8_t {
    None = 0,
    HoldUnrendered,
    ClampToBufferedStep,
};

struct Animator2DPacingDecision {
    Animator2DPacingAction action = Animator2DPacingAction::None;
    float adjustedLastFrameTime = 0.0f;
};

// Keeps Animator2D out of its synchronous ComputeUnbufferedFrame fallback:
// 1. Looping animators in non-rendered secondary views stay just below the step
//    threshold so hidden views neither rebuild meshes nor flood the worker queue,
//    and advance by one pre-buffered frame on their next rendered preview.
// 2. After a frame spike, a rendered looping animator whose next frame is already
//    buffered (Pending) clamps its step to 1 frame instead of skipping past the
//    buffered frame and locking the main thread in a cache-miss death spiral.
inline Animator2DPacingDecision ComputeAnimator2DPacing(const Animator2DPacingInput& in) noexcept {
    if (!in.initialized || !in.active || in.suspended || in.paused || in.freezeAtZero) return {};
    if (!in.looping || in.forceRefresh || in.hasPendingAnimation) return {};
    if (in.frameRate <= 0 || in.frameCount <= 1) return {};
    if (!std::isfinite(in.now) || !std::isfinite(in.lastFrameTime)) return {};

    const float frameDuration = 1.0f / static_cast<float>(in.frameRate);
    const float elapsed = in.now - in.lastFrameTime;
    if (!(elapsed > 0.0f) || !std::isfinite(elapsed)) return {};

    constexpr float SingleStepFraction = 1.10f;

    if (!in.sessionRendered) {
        // Keep elapsed time until a step is actually due. A fixed fractional gap
        // can exceed the engine tick and indefinitely starve a background loop.
        if (elapsed < frameDuration) return {};
        float target = in.now - std::nextafter(frameDuration, 0.0f);
        // At long uptimes the timestamp itself can round back onto the step.
        if (in.now - target >= frameDuration) target = std::nextafter(target, in.now);
        return {Animator2DPacingAction::HoldUnrendered, target};
    }

    const int deltaFrames = static_cast<int>(elapsed / frameDuration);
    if (deltaFrames < 2) return {};
    if (in.bufferState != Animator2DBufferState::Pending) return {};
    const std::int32_t expectedNext = in.currentFrame >= 0
        ? ((in.currentFrame + 1) % in.frameCount)
        : 0;
    if (in.storedFrameIndex != expectedNext) return {};

    const float target = in.now - frameDuration * SingleStepFraction;
    if (static_cast<int>((in.now - target) / frameDuration) != 1) return {};
    return {Animator2DPacingAction::ClampToBufferedStep, target};
}

#ifdef DOFUS_SHARED_ENGINE
bool BindAnimator2DPoolApi(void* gameModule);
void MaintainAnimator2DPool(std::uint64_t nowMs = 0);
void PaceAnimators2D(std::uint32_t renderedSessionsMask, std::uint32_t visibleMask, int focusedSlot);
#endif

} // namespace shared_engine
