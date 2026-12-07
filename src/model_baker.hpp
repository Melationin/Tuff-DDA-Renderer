#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "assets.hpp"
#include "json_lite.hpp"
#include "vk_types.hpp"

namespace tuff::vkc {

class ModelBaker {
public:
  ModelBaker() = default;

  bool init(const std::filesystem::path& clientJarPath,
            const std::filesystem::path& fallbackAssetDir);

  // Thread-safe on-demand blockstate baking & interning.
  // ID 0 is always minecraft:air. IDs 1..27 correspond to RenderBlockId::Stone..SandStone.
  uint16_t internBlockState(
      std::string_view blockName,
      const std::vector<std::pair<std::string, std::string>>& props = {});

  const BiomeColormapData& colormaps() const { return colormaps_; }
  const JarArchive& jar() const { return jar_; }
  uint32_t internedStateCount() const { return static_cast<uint32_t>(blockInfos_.size()); }
  uint32_t bakedQuadCount() const { return static_cast<uint32_t>(bakedQuads_.size()); }

  std::string_view blockNameOf(uint16_t stateId) const;
  std::string_view stateDescriptionOf(uint16_t stateId) const;
  const BlockRenderInfo& blockInfoOf(uint16_t stateId) const;
  uint8_t lodQuarterWeightOf(uint16_t stateId) const;
  uint16_t customArenaCostOf(uint16_t stateId) const;
  void resetForNewWorld();

  // Builds the final TextureAtlasArray (loading only referenced textures) + AssetPack.
  AssetPack finalizeAssetPack();
  void releaseTransientCaches();

private:
  struct LoadedTexture {
    std::vector<uint8_t> rgba16;
    uint32_t width = 16;
    uint32_t height = 16;
    TextureAlphaKind alphaKind = TextureAlphaKind::Opaque;
    bool fromJar = false;
    bool fromDir = false;
    bool fromProcedural = false;
  };

  struct EntitySheet {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> rgba;
    bool fromJar = false;
    bool fromDir = false;
  };

  struct TextureBinding {
    std::string sprite;
    bool forceTranslucent = false;
  };

  struct ResolvedModel {
    bool found = false;
    bool ambientOcclusion = true;
    std::unordered_map<std::string, TextureBinding> textures;
    const json::Value* elements = nullptr; // points into cached modelJsonCache_
  };

  void preInternSyntheticPalette();
  uint16_t internSyntheticFastBlock(RenderBlockId id);

  uint16_t getOrRegisterTexture(std::string_view texRef, TextureAlphaKind* outAlpha = nullptr);
  const LoadedTexture& loadTextureCached(const std::string& normTexPath);
  const EntitySheet& loadEntitySheetCached(const std::string& sheetRelPath);
  uint16_t getOrRegisterEntitySubTile(std::string_view sheetRelPath,
                                      int rx, int ry, int rw, int rh, bool flipV,
                                      std::string_view fallbackStyle);
  bool tryBakeBlockEntityFallback(std::string_view shortName,
                                  const std::vector<std::pair<std::string, std::string>>& sortedProps,
                                  std::vector<BakedQuadGpu>& outQuads,
                                  std::vector<RaymarchBoxGpu>* outBoxes = nullptr);

  const json::Value* loadBlockstateJson(const std::string& shortBlockName);
  const json::Value* loadModelJson(const std::string& normModelPath);
  bool resolveModel(const std::string& modelRef, ResolvedModel& out);

  void bakeModelVariant(
      std::string_view shortBlockName,
      const std::vector<std::pair<std::string, std::string>>& props,
      const json::Value& variantObj,
      std::vector<BakedQuadGpu>& outQuads,
      bool& outAllSimpleOpaqueCube,
      std::array<uint16_t, 6>& outSimpleCubeTex,
      bool& outSimpleCubeOccludes,
      bool& outHasAnyFace,
      std::vector<RaymarchBoxGpu>* outBoxes = nullptr);

  std::filesystem::path fallbackAssetDir_;
  JarArchive jar_;
  bool hasJar_ = false;
  BiomeColormapData colormaps_;

  mutable std::mutex mutex_;

  std::unordered_map<std::string, uint16_t> stateCache_;
  std::vector<BlockRenderInfo> blockInfos_;
  std::vector<uint8_t> lodQuarterWeights_;
  std::vector<BakedQuadGpu> bakedQuads_;
  std::vector<RaymarchBoxGpu> raymarchBoxes_;
  std::vector<std::string> stateNames_;
  std::vector<std::string> stateDescriptions_;

  // Texture registry (ordered layers)
  std::unordered_map<std::string, uint16_t> texLayerMap_;
  std::vector<std::string> texLayerNames_;
  std::unordered_map<std::string, LoadedTexture> texCache_;
  std::unordered_map<std::string, EntitySheet> entitySheetCache_;

  // Parsed JSON caches
  std::unordered_map<std::string, json::Value> blockstateJsonCache_;
  std::unordered_map<std::string, json::Value> modelJsonCache_;
  std::unordered_map<std::string, bool> missingJsonCache_;

  uint16_t waterStillLayer_ = 0;
};

} // namespace tuff::vkc
