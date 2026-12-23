#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace shared_engine {

// A clean secondary scene only contributes to the camera count, which is
// consumed after a sweep. Avoid querying Unity for every scene on idle frames.
template<class Worlds, class Scenes, class Probe>
bool HasLayerSweepWork(const Worlds& worlds, const Scenes& scenes, std::uint64_t now, Probe available) {
    for (std::size_t s = 1; s < scenes.size(); ++s) {
        if (!worlds[s].created) continue;
        const auto& scene = scenes[s];
        if (worlds[s].layersToSync || scene.layerSweepScene != scene.scene || now >= scene.nextLayerSweep)
            return true;
    }
    // A neutral host may have no usable primary scene, even when its deadline is due.
    const auto& primary = scenes[0];
    return (primary.layerSweepScene != primary.scene || now >= primary.nextLayerSweep)
        && available(primary.scene);
}

template <std::size_t SceneCount>
class SceneSweepSchedule {
public:
    constexpr int Select(int frame, const std::array<bool, SceneCount>& due) {
        if (frame == lastFrame) return -1;
        lastFrame = frame;
        for (std::size_t offset = 0; offset < SceneCount; ++offset) {
            const auto scene = (nextScene + offset) % SceneCount;
            if (due[scene]) {
                nextScene = (scene + 1) % SceneCount;
                return static_cast<int>(scene);
            }
        }
        return -1;
    }

private:
    int lastFrame = -1;
    std::size_t nextScene = 0;
};

} // namespace shared_engine
