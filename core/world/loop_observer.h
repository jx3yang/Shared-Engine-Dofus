#pragma once
#include <array>
#include <cstdint>
#include "session_slots.h"

namespace shared_engine {

// Frame-thread only. Identity tokens are compared locally, never dereferenced or logged.
struct LoopObserver {
    struct Counts {
        unsigned same{}, changed{}, moving{}, unchanged{}, held{};
    } counts;

    struct PoseCounts {
        unsigned direct{}, returns{}, single{}, multi{}, unknown{}, stillMulti{}, clamps{}, holds{};
    } foreground, background;

    // Anonymous numbers last only as long as the animator is observed
    // continuously in the same view. No allocation or logging on this path.
    struct Event {
        const char* kind{};
        std::uint64_t tick{}, actionTicks{};
        unsigned track{};
        int slot{}, before{}, after{};
        bool same{};
    };
    std::array<Event, 64> events{};
    unsigned eventCount{}, dropped{}, nextTrack{};

    void Record(Event event) noexcept {
        if (eventCount == events.size()) ++dropped;
        else events[eventCount++] = event;
    }

    enum class Marker : unsigned { Placement, Refresh, Path, Population, PopulationRepair, CombatRepair, Count };
    std::array<std::array<std::uint64_t, MAX_SESSIONS>, static_cast<unsigned>(Marker::Count)> markers{};

    void Mark(Marker marker, int slot, std::uint64_t tick) noexcept {
        if (!IsSecondarySession(slot) || !tick) return;
        constexpr const char* names[] = {"placement", "refresh", "path", "population",
                                         "population_repair", "combat_repair"};
        static_assert(sizeof(names) / sizeof(names[0]) == static_cast<unsigned>(Marker::Count));
        const auto index = static_cast<unsigned>(marker);
        if (index >= markers.size()) return;
        auto& last = markers[index][slot];
        if (last == tick) return;
        last = tick;
        Record({names[index], tick, 0, 0, slot});
    }

    struct Track {
        std::uintptr_t actor{}, clip{}, instance{};
        std::uint64_t tick{}, actionStart{}, placement{};
        unsigned number{};
        int slot{}, frame{}, frames{};
        float time{}, started{};
        bool action{}, watching{}, focused{}, gap{};
    };
    std::array<Track, 512> tracks{};

    void Observe(std::uintptr_t actor, int slot, std::uint64_t tick, float now,
                 std::uintptr_t clip, int frame, bool loop, bool pending, bool held,
                 bool focused, int frameCount, std::uintptr_t instance = 0) noexcept {
        auto& poses = focused ? foreground : background;
        if (!IsSecondarySession(slot) || !actor) return;
        // Probe a small bucket so two busy animators hashing to the same slot
        // do not continuously evict each other and flood the trace with starts.
        const auto base = ((actor >> 4) ^ (actor >> 13)) % tracks.size();
        auto* selected = &tracks[base];
        for (unsigned i = 0; i < 4; ++i) {
            auto& candidate = tracks[(base + i) % tracks.size()];
            if (candidate.actor == actor && candidate.slot == slot) {
                selected = &candidate;
                break;
            }
            if (candidate.tick < selected->tick) selected = &candidate;
        }
        auto& t = *selected;
        if (actor != t.actor || slot != t.slot || focused != t.focused || tick != t.tick + 1 || now < t.time
            || now - t.time > 0.25f) {
            t = {};
            t.number = ++nextTrack;
        }
        t.actor = actor;
        t.slot = slot;
        t.focused = focused;
        t.tick = tick;
        t.time = now;
        if (pending || !clip) {
            // The skipped sample may hide an action or an intervening loop.
            // Retain the last baseline for diagnostics only.
            t.gap = t.clip != 0;
            t.watching = false;
            return;
        }
        if (!loop) {
            if (!t.action) t.actionStart = tick;
            t.action = t.clip != 0;
            t.watching = false;
            return;
        }
        // An animation wrapper can stay alive while its underlying instance
        // changes. A different length alone cannot prove a clip switch.
        const bool sameWrapper = t.clip == clip;
        const bool changedInstance = t.instance && instance && t.instance != instance;
        const bool same = sameWrapper && !changedInstance;
        const bool uncertain = t.gap || (same && (t.instance != instance || t.frames != frameCount));
        if (focused) {
            const auto placement = markers[static_cast<unsigned>(Marker::Placement)][slot];
            const bool snapshot = placement && placement != t.placement && tick >= placement && tick - placement <= 2;
            t.placement = placement;
            const char* kind = uncertain ? "uncertain" : t.action ? "return" : !t.clip ? "initial" :
                !same ? "direct" : snapshot ? "snapshot" : nullptr;
            if (kind) {
                Record({kind, tick, t.action ? tick - t.actionStart : 0, t.number,
                        slot, t.frames, frameCount, same && t.instance == instance});
            }
        }
        t.frames = frameCount;
        t.instance = instance;
        if (uncertain) {
            t.gap = t.action = t.watching = false;
            t.clip = clip;
            return;
        }
        // Count direct loop changes separately. A first sighting (including
        // after a focus switch) has no known prior pose to compare against.
        if (t.action || (t.clip && !same)) {
            if (t.action) ++poses.returns;
            else ++poses.direct;
            if (frameCount == 1) ++poses.single;
            else if (frameCount > 1) ++poses.multi;
            else ++poses.unknown;
        }
        if (t.action) {
            if (same) ++counts.same;
            else ++counts.changed;
            t.action = false;
            t.watching = true;
            t.started = now;
            t.frame = frame;
        } else if (!same) {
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
