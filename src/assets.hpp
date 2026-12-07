#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "vk_types.hpp"

namespace tuff::vkc {

enum class TextureAlphaKind : uint8_t {
  Opaque = 0,
  Cutout = 1,
  Translucent = 2
};

struct TextureAtlasArray {
  uint32_t width = 16;
  uint32_t height = 16;
  uint32_t mipLevels = 5;
  uint32_t layerCount = 0;
  // mips[m] holds all layerCount layers concatenated tightly:
  // layerCount * mipW * mipH * 4 bytes (RGBA8)
  std::vector<std::vector<uint8_t>> mips;
};

struct BiomeColormapData {
  std::vector<uint8_t> grassRgba;   // 256x256 RGBA8
  std::vector<uint8_t> foliageRgba; // 256x256 RGBA8

  uint16_t sampleGrassRgb565(float temp, float downfall) const;
  uint16_t sampleFoliageRgb565(float temp, float downfall) const;
  static uint16_t packRgb565(uint8_t r, uint8_t g, uint8_t b);
};

struct AssetPack {
  TextureAtlasArray blockTextures;
  std::vector<BlockRenderInfo> blockInfos; // indexed by runtime block state ID (0 = air)
  std::vector<BakedQuadGpu> bakedQuads;    // template quads for RL_CustomModel
  std::vector<RaymarchBoxGpu> raymarchBoxes; // local [0..1] AABBs for experimental DDA raymarcher
  BiomeColormapData colormaps;
  uint32_t loadedFromJar = 0;
  uint32_t loadedFromDir = 0;
  uint32_t generatedFallback = 0;

  void releaseCpuTextures() {
    blockTextures.mips.clear();
    blockTextures.mips.shrink_to_fit();
  }
};

class JarArchive {
public:
  bool open(const std::filesystem::path& jarPath);
  bool isOpen() const { return !entries_.empty(); }
  const std::filesystem::path& jarPath() const { return jarPath_; }
  bool hasEntry(const std::string& name) const;
  bool readEntry(const std::string& name, std::vector<uint8_t>& outBytes) const;
  bool readEntryText(const std::string& name, std::string& outText) const;

private:
  struct ZipEntry {
    uint16_t method = 0;
    uint32_t compressedSize = 0;
    uint32_t uncompressedSize = 0;
    uint32_t localHeaderOffset = 0;
  };

  std::filesystem::path jarPath_;
  mutable std::mutex fileMutex_;
  mutable std::ifstream file_;
  std::unordered_map<std::string, ZipEntry> entries_;
};

// Reusable texture/colormap utilities shared by loadAssetPack & ModelBaker.
bool decodePngNative(const uint8_t* bytes, size_t byteCount, bool cropAnimatedStrip,
                     uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba);
bool decodePngToRgba(const uint8_t* bytes, size_t byteCount, bool cropTopSquare,
                     uint32_t targetW, uint32_t targetH, std::vector<uint8_t>& outRgba);
bool readBinaryFile(const std::filesystem::path& path, std::vector<uint8_t>& outBytes);
std::vector<uint8_t> makeProceduralBlockTexture(std::string_view shortName);
void buildFallbackColormaps(BiomeColormapData& out);
void loadColormapsFromJar(const JarArchive& jar, BiomeColormapData& out);
TextureAlphaKind classifyTextureAlpha(const std::vector<uint8_t>& rgba16);
void buildAtlasFromLayers(const std::vector<std::vector<uint8_t>>& layerBaseRgba,
                          const std::vector<bool>& layerIsCutout,
                          TextureAtlasArray& outAtlas,
                          uint32_t targetTileSize = 16);

void loadZhCnBlockNames(const JarArchive& jar,
                        std::unordered_map<std::string, std::string>& outNames);
bool exportMaterialListCsv(const std::filesystem::path& path,
                           const std::vector<MaterialEntry>& materials);

AssetPack loadAssetPack(const std::filesystem::path& clientJarPath,
                        const std::filesystem::path& fallbackAssetDir);

void buildVanillaLightmap(float timeOfDay, float gamma,
                          std::array<uint8_t, 16 * 16 * 4>& outRgba);

bool saveRgbaImage(const std::filesystem::path& path, const uint8_t* rgba,
                   uint32_t width, uint32_t height);

// Streaming row-band PNG/BMP writer for gigapixel snapshots (16K/32K/64K with constant low RAM).
class StreamingImageWriter {
public:
  StreamingImageWriter();
  ~StreamingImageWriter();
  StreamingImageWriter(const StreamingImageWriter&) = delete;
  StreamingImageWriter& operator=(const StreamingImageWriter&) = delete;

  bool begin(const std::filesystem::path& path, uint32_t width, uint32_t height);
  bool writeBandRgba(const uint8_t* rgba, uint32_t bandRows);
  bool finish();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Converts UTF-8 string to std::filesystem::path cleanly on Windows (supports Unicode/CJK paths).
std::filesystem::path pathFromUtf8(const std::string& utf8);
std::string utf8FromWide(const std::wstring& wide);

} // namespace tuff::vkc
