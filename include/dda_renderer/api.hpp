#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace dda {

enum class Backend : uint8_t {
  Gpu = 0, // Headless Vulkan 1.3 Compute DDA (1080-row band streaming, up to 64K)
  Cpu = 1, // Pure-CPU multi-threaded DDA (zero Vulkan / zero GPU / 0 MB VRAM)
};

enum class PtDenoiser : uint8_t {
  Oidn = 0, // Intel Open Image Denoise neural network (CUDA GPU / CPU fallback)
  Svgf = 1, // Variance-guided edge-preserving A-Trous wavelet denoiser (Vulkan Compute)
  None = 2, // Raw Monte Carlo HDR (no denoiser)
};

struct CameraOverride {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  float yawRad = 0.78539816f;
  float pitchRad = -0.47996554f;
};

struct RenderOptions {
  std::filesystem::path schematicPath;      // .litematic / .schem / .nbt
  std::filesystem::path clientJarPath;      // Minecraft client JAR for vanilla textures & models
  std::filesystem::path outputPath;         // Single PNG output path (optional if fourCornersPrefix/twoCornersPrefix set)
  std::filesystem::path fourCornersPrefix;  // Prefix for _NE/_NW/_SW/_SE.png (optional)
  std::filesystem::path twoCornersPrefix;   // Prefix for _SE/_NW.png (southeast + northwest in one load, optional)
  std::filesystem::path dumpAovsPrefix;     // Optional prefix to dump raw HDR (.exr/.png), Albedo, Normal, Depth (.exr/.png)
  std::filesystem::path shaderDir;          // Optional override for raymarch_snapshot.comp.spv directory

  Backend backend = Backend::Gpu;
  uint32_t width = 3840;
  uint32_t height = 2160;
  uint32_t ssaa = 8;                        // 1, 2 (4 spp), 4 (16 spp), 8 (64 spp), or 16 (256 spp)
  bool adaptiveAa = true;                   // GPU 2-pass adaptive SSAA (4->16->64 for ssaa=8, 16->64->256 for ssaa=16)
  bool smaa = false;                        // Lightweight 3-pass Depth+Color SMAA post-process (~1-2 ms)
  float fovDeg = 28.0f;                     // Vertical FOV in degrees (1..140)
  float pitchDeg = -27.5f;                  // Camera pitch in degrees (-85..85)
  float yawDeg = 45.0f;                     // Single-view azimuth in degrees (default 45 = NE)
  bool orthographic = false;                // Parallel projection (zero perspective distortion)
  bool sunShadow = false;                   // Ray-traced sun shadow
  bool volumetricTranslucent = false;       // Beer-Lambert homogeneous medium vs vanilla surface
  bool sliceEnabled = false;
  int32_t sliceMinY = -64;
  int32_t sliceMaxY = 384;
  float timeOfDay = 0.25f;                  // 0.25 = bright noon, 0.0/0.48 = golden hour, 0.75 = night
  bool pathTrace = false;                   // Enable physically based GPU Monte Carlo Path Tracing
  uint32_t ptSpp = 48;                      // Path tracing samples per pixel (default: 48)
  uint32_t ptBounces = 4;                   // Max indirect bounces (1..8)
  bool ptDenoise = true;                    // Enable denoiser (false overrides ptDenoiser to None)
  PtDenoiser ptDenoiser = PtDenoiser::Oidn; // OIDN neural denoiser (default) or SVGF A-Trous
  float ptExposure = 1.0f;                  // Filmic exposure multiplier
  bool customSun = false;                   // Override sun direction from timeOfDay
  float sunAzimuthDeg = 135.0f;             // Custom sun azimuth in degrees
  float sunElevationDeg = 38.0f;            // Custom sun elevation in degrees (-20..89)
  size_t memoryLimitMB = 4096;              // Soft/hard process RAM budget in MB (default 4 GB; 0 = unlimited)
  std::optional<CameraOverride> cameraOverride;
};

struct RenderResult {
  std::string schematicName;
  std::string deviceName;
  int32_t sizeX = 0;
  int32_t sizeY = 0;
  int32_t sizeZ = 0;
  uint64_t nonAirBlocks = 0;
  uint32_t regionCount = 0;
  uint32_t brickCount = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t viewCount = 0;
  uint32_t cpuThreads = 0;
  double loadMs = 0.0;
  double packMs = 0.0;
  double uploadMs = 0.0;
  double renderMs = 0.0;
  double saveMs = 0.0;
  double totalMs = 0.0;
  double gridMB = 0.0;
  double vramMB = 0.0;
  double ramRenderMB = 0.0;
  double ramAfterFreeMB = 0.0;
  double peakRamMB = 0.0;
  std::vector<std::filesystem::path> outputFiles;
};

// Loads a schematic (.litematic / .schem / .nbt), packs a paletted 2-level sparse DDA grid,
// and renders one or four bird's-eye PNG views on GPU (Vulkan Compute) or pure CPU.
bool renderSchematic(const RenderOptions& opts, RenderResult& outResult, std::string& outError);

} // namespace dda
