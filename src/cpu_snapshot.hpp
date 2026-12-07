#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "assets.hpp"
#include "headless_snapshot.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {

struct CpuSnapshotStats {
  uint32_t threadCount = 0;
  double totalCpuRenderMs = 0.0;
  double totalSaveMs = 0.0;
};

// Pure-CPU multi-threaded 2-level sparse DDA snapshot renderer (zero Vulkan / zero GPU).
// Visually matches raymarch_snapshot.comp (perspective + ortho, 1x/2x2/4x4 SSAA, custom AABBs,
// cross plants, translucent water/glass, 4-corner smooth AO, lightmap, optional sun shadows).
bool runCpuRaymarchSnapshots(
    const AssetPack& assets,
    const RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    const std::vector<SnapshotView>& views,
    CpuSnapshotStats& outStats,
    std::string& outError);

} // namespace tuff::vkc
