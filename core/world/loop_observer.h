#pragma once
#include <array>
#include <cstdint>

namespace shared_engine {

// Frame-thread only. Identity tokens are compared locally, never dereferenced or logged.
struct LoopObserver {
    struct Counts {
        unsigned same{}, changed{}, moving{}, unchanged{}, held{};
    } counts;

    struct PoseCounts {
        unsigned direct{}, returns{}, single{}, multi{}, unknown{}, stillMulti{}, clamps{}, holds{};
    } foreground, background;

    struct Track {
        std::uintptr_t actor{}, clip{};
        std::uint64_t tick{};
        int slot{}, frame{};
        float time{}, started{};
        bool action{}, watching{}, focused{};
    };
    std::array<Track, 512> tracks{};

    void Observe(std::uintptr_t actor, int slot, std::uint64_t tick, float now,
                 std::uintptr_t clip, int frame, bool loop, bool pending, bool held,
                 bool focused, int frameCount) noexcept {
        auto& poses = focused ? foreground : background;
        auto& t = tracks[((actor >> 4) ^ (actor >> 13)) % tracks.size()];
        if (actor != t.actor || slot != t.slot || focused != t.focused || tick != t.tick + 1 || now < t.time
            || now - t.time > 0.25f) {
            t = {};
        }
        t.actor = actor;
        t.slot = slot;
        t.focused = focused;
        t.tick = tick;
        t.time = now;
        if (pending || !clip) {
            t.watching = false;
            return;
        }
        if (!loop) {
            t.action = t.clip != 0;
            t.watching = false;
            return;
        }
        // Count direct loop changes separately. A first sighting (including
        // after a focus switch) has no known prior pose to compare against.
        if (t.action || (t.clip && clip != t.clip)) {
            if (t.action) ++poses.returns;
            else ++poses.direct;
            if (frameCount == 1) ++poses.single;
            else if (frameCount > 1) ++poses.multi;
            else ++poses.unknown;
        }
        if (t.action) {
            if (clip == t.clip) ++counts.same;
            else ++counts.changed;
            t.action = false;
            t.watching = true;
            t.started = now;
            t.frame = frame;
        } else if (clip != t.clip) {
            t.watching = false;
        }
        t.clip = clip;
        if (!t.watching) return;
        if (frame != t.frame) ++counts.moving;
        else if (now - t.started < 0.5f) return;
        else if (held) ++counts.held;
        else {
            ++counts.unchanged;
            if (frameCount > 1) ++poses.stillMulti;
        }
        t.watching = false;
    }
};

#ifdef SHARED_PROFILE_BUILD
inline LoopObserver playback;
#endif
} // namespace shared_engine
