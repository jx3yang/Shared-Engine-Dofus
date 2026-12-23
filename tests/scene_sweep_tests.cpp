#include "world/scene_sweep_schedule.h"
#include "test_check.h"

#include <array>

namespace {
void CheckLayerWorkGate() {
    struct World {
        bool created = true;
        bool layersToSync = false;
    };
    struct Scene {
        int scene = 1;
        int layerSweepScene = 1;
        std::uint64_t nextLayerSweep = 1500;
    };
    std::array<World, 9> worlds{};
    std::array<Scene, 9> scenes{};
    scenes[0].scene = scenes[0].layerSweepScene = 0;
    scenes[0].nextLayerSweep = 3000;
    unsigned probes = 0;
    bool hostLoaded = false;
    const auto available = [&](int scene) {
        ++probes;
        return scene != 0 || hostLoaded;
    };
    const auto pending = [&](std::uint64_t now) {
        return shared_engine::HasLayerSweepWork(worlds, scenes, now, available);
    };

    // Eight loaded secondaries, 30 ticks strictly before their 500 ms deadline.
    // The previous unconditional availability loop probed 240 scenes here.
    for (unsigned frame = 0; frame < 30; ++frame) {
        CHECK(!pending(1000 + frame * 1000 / 60));
    }
    CHECK(probes == 0);
    CHECK(pending(1500));
    worlds[8].layersToSync = true;
    CHECK(pending(1001));
    worlds[8].layersToSync = false;
    scenes[8].scene = 2;
    CHECK(pending(1001));
    worlds[8].created = false;
    CHECK(!pending(1001));
    CHECK(probes == 0);

    scenes[0].nextLayerSweep = 1001;
    CHECK(!pending(1001));
    CHECK(probes == 1);
    hostLoaded = true;
    CHECK(pending(1001));
    scenes[0].nextLayerSweep = 3000;
    scenes[0].scene = 3;
    CHECK(pending(1001));
    CHECK(probes == 3);
}
} // namespace

int main() {
    CheckLayerWorkGate();
    shared_engine::SceneSweepSchedule<8> schedule;
    std::array<bool, 8> due{};
    CHECK(schedule.Select(0, due) == -1);
    due.fill(true);
    CHECK(schedule.Select(0, due) == -1);

    // Even when every scene needs work, one periodic sweep is allowed per frame.
    for (int frame = 1; frame <= 800; ++frame) {
        CHECK(schedule.Select(frame, due) == (frame - 1) % 8);
        CHECK(schedule.Select(frame, due) == -1);
    }

    due.fill(false);
    due[2] = true;
    due[6] = true;
    CHECK(schedule.Select(801, due) == 2);
    CHECK(schedule.Select(802, due) == 6);
    CHECK(schedule.Select(803, due) == 2);
}
