#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "assets.hpp"
#include "entity_types.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {

struct SnapshotView {
  CameraPose camera{};
  float fovDeg = 55.0f;
  float renderDistanceBlocks = 2048.0f;
  bool orthographic = false;
  float orthoHalfHeight = 256.0f;
  std::filesystem::path outputPath;
  std::string label;
};

struct HeadlessSnapshotConfig {
  uint32_t width = 3840;
  uint32_t height = 2160;
  uint32_t ssaa = 2; // 1, 2 (2x2 RGSS), 4 (4x4), or 8 (8x8 = 64 spp)
  bool adaptiveAa = false; // GPU 2-pass adaptive SSAA (4 -> 16 -> 64 spp)
  bool smaa = false; // Lightweight 3-pass Depth+Color SMAA post-process (~1-2 ms)
  float timeOfDay = 0.25f;
  bool enableSunShadow = false;
  bool volumetricTranslucent = false;
  bool pathTrace = false;
  uint32_t ptSpp = 48;
  uint32_t ptBounces = 4;
  bool ptDenoise = true;
  uint32_t ptDenoiserMode = 0; // 0 = OIDN (neural, fallback SVGF), 1 = SVGF A-Trous, 2 = None
  float ptExposure = 1.0f;
  bool customSun = false;
  float sunAzimuthDeg = 135.0f;
  float sunElevationDeg = 38.0f;
  SliceConfig slice{};
  std::filesystem::path dumpAovsPrefix;
  std::filesystem::path shaderDir;
};

struct HeadlessSnapshotStats {
  std::string gpuName;
  double uploadMs = 0.0;
  double totalGpuRenderMs = 0.0;
  double totalSaveMs = 0.0;
  double vramUsedMB = 0.0;
};

bool runHeadlessRaymarchSnapshots(
    const AssetPack& assets,
    RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    const std::vector<SnapshotView>& views,
    HeadlessSnapshotStats& outStats,
    std::string& outError,
    EntityRenderScene* entityScene = nullptr);

} // namespace tuff::vkc
