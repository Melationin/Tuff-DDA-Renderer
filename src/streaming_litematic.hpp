#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include <vector>

#include "entity_types.hpp"
#include "model_baker.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {

struct StreamingLitematicMeta {
  std::string name;
  int32_t minX = 0;
  int32_t minY = 0;
  int32_t minZ = 0;
  int32_t maxX = 0;
  int32_t maxY = 0;
  int32_t maxZ = 0;
  uint64_t totalNonAirBlocks = 0;
  uint32_t regionCount = 0;
  double streamAndDecodeMs = 0.0;
  double mergeMs = 0.0;
  double peakRamMB = 0.0;
  std::vector<SchematicEntity> entities;
  std::vector<SchematicSign> signs;
};

// Streams a .litematic file directly from disk/gzip into paletted RaymarchWorldData
// using a bounded-memory parallel worker pipeline (never materializes the full
// uncompressed NBT file or intermediate PackedSection maps in RAM).
// memoryLimitBytes == 0 disables the hard memory cap (still uses bounded streaming buffers).
bool loadLitematicStreamingToRaymarch(const std::filesystem::path& path,
                                      ModelBaker& baker,
                                      size_t memoryLimitBytes,
                                      RaymarchWorldData& outWorld,
                                      StreamingLitematicMeta& outMeta,
                                      std::string& outError);

} // namespace tuff::vkc
