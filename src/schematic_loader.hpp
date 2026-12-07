#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "model_baker.hpp"
#include "packed_section.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {

inline uint64_t packSectionKey(int32_t sx, int32_t sy, int32_t sz) {
  return (static_cast<uint64_t>(static_cast<uint32_t>(sx) & 0x1FFFFFu) << 42) |
         (static_cast<uint64_t>(static_cast<uint32_t>(sy) & 0x1FFFFFu) << 21) |
         static_cast<uint64_t>(static_cast<uint32_t>(sz) & 0x1FFFFFu);
}

struct SchematicSignText {
  int32_t x = 0, y = 0, z = 0;
  std::array<std::string, 4> frontLines{};
  std::array<std::string, 4> backLines{};
};

using SchematicProgressFn = std::function<void(const char* stage, float fraction, uint64_t current, uint64_t total)>;

struct SchematicRegionData {
  SchematicRegionInfo info;
  // Sparse 16x16x16 palette-bit-packed sections keyed by packSectionKey(secX, secY, secZ).
  std::unordered_map<uint64_t, PackedSection> sections;

  SchematicRegionData() = default;
  SchematicRegionData(SchematicRegionData&&) noexcept = default;
  SchematicRegionData& operator=(SchematicRegionData&&) noexcept = default;
  SchematicRegionData(const SchematicRegionData&) = delete;
  SchematicRegionData& operator=(const SchematicRegionData&) = delete;

  uint16_t getBlock(int32_t wx, int32_t wy, int32_t wz) const;
};

struct LoadedSchematic {
  SchematicMeta meta;
  std::vector<SchematicRegionData> regions;
  std::vector<SchematicSignText> signTexts;
};

bool loadSchematicFile(const std::filesystem::path& path, ModelBaker& baker,
                       LoadedSchematic& outSchematic, std::string& error,
                       SchematicProgressFn progress = {},
                       const std::atomic<bool>* cancel = nullptr);

} // namespace tuff::vkc
