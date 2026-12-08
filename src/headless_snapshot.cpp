#include "headless_snapshot.hpp"
#include "embedded_shader_ids.hpp"
#include "exr_writer.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <vulkan/vulkan.h>
#include <vma/vk_mem_alloc.h>

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include <vector>

#if defined(TUFF_ENABLE_OIDN)
#include <OpenImageDenoise/oidn.h>
#endif

namespace tuff::vkc {
namespace {

struct SnapshotPushConstants {
  int32_t minSecX, minSecY, minSecZ;
  uint32_t dimSecX, dimSecY, dimSecZ;
  uint32_t maxSteps;
  uint32_t flags; // bit 0: sunShadow, bit 1: hasBrickLights, bit 2: volumetricTrans
  uint32_t width;
  uint32_t height;
  uint32_t ssaa; // 1, 2 (2x2), or 4 (4x4)
  uint32_t pad0;
};
static_assert(sizeof(SnapshotPushConstants) == 48, "SnapshotPushConstants must be 48 bytes");

struct PathTracePushConstants {
  int32_t minSecX, minSecY, minSecZ;
  uint32_t dimSecX, dimSecY, dimSecZ;
  uint32_t width;
  uint32_t height;
  uint32_t yOffset;
  uint32_t bandRows;
  uint32_t sampleStart;
  uint32_t sampleCount;
  uint32_t maxBounces;
  uint32_t flags; // bit 0: ortho, bit 1: sliceEnabled
};
static_assert(sizeof(PathTracePushConstants) == 56, "PathTracePushConstants must be 56 bytes");

struct PathTraceResolvePC {
  uint32_t width;
  uint32_t bandRows;
  uint32_t mode;     // 0 = A-Trous denoise, 1 = ACES Filmic resolve
  uint32_t stepSize; // 1, 2, 4
  float invTotalSpp;
  float exposure;
  uint32_t pad0;
  uint32_t pad1;
};
static_assert(sizeof(PathTraceResolvePC) == 32, "PathTraceResolvePC must be 32 bytes");

struct EntitySeedPC {
  uint32_t width;
  uint32_t bandRows;
};
static_assert(sizeof(EntitySeedPC) == 8, "EntitySeedPC must be 8 bytes");

struct EntityDrawPC {
  float originToCam[3];
  uint32_t width;
  float bandScaleY;
  float bandBiasY;
  uint32_t bandRows;
  uint32_t flags;
};
static_assert(sizeof(EntityDrawPC) == 32, "EntityDrawPC must be 32 bytes");

struct AdaptiveClassifyPC {
  uint32_t width;
  uint32_t bandRows;
  uint32_t mode; // 0 = classify + compact, 1 = write VkDispatchIndirectCommand
  float colorThresh;
};
static_assert(sizeof(AdaptiveClassifyPC) == 16, "AdaptiveClassifyPC must be 16 bytes");

struct SmaaPC {
  uint32_t width;
  uint32_t bandRows;
  uint32_t mode; // 0 = edge detect, 1 = area weights, 2 = linear blend
  float threshold;
};
static_assert(sizeof(SmaaPC) == 16, "SmaaPC must be 16 bytes");

struct EmissiveLightGpu {
  float posScale[4]; // xyz = grid-space voxel center, w = unbiased subsample weightScale
  float radCdf[4];   // rgb = linear emissive radiance, w = global power CDF in (0..1]
};
static_assert(sizeof(EmissiveLightGpu) == 32, "EmissiveLightGpu must be 32 bytes");

struct EmissiveCellGpu {
  uint32_t offset;
  uint32_t count;
};
static_assert(sizeof(EmissiveCellGpu) == 8, "EmissiveCellGpu must be 8 bytes");

struct EmissiveAliasGpu {
  float prob;
  uint32_t alias;
};
static_assert(sizeof(EmissiveAliasGpu) == 8, "EmissiveAliasGpu must be 8 bytes");

struct CoarseMaskGpu {
  uint32_t lo;
  uint32_t hi;
};
static_assert(sizeof(CoarseMaskGpu) == 8, "CoarseMaskGpu must be 8 bytes");

struct BuiltEmissiveGrid {
  std::vector<EmissiveLightGpu> lights;
  std::vector<EmissiveCellGpu> cells;
  std::vector<EmissiveAliasGpu> aliasTable;
  std::vector<uint32_t> macroNeighborPrefix; // 27 cumulative counts per macro-cell (element 26 == localTotal!)
  uint32_t macroDimX = 1;
  uint32_t macroDimY = 1;
  uint32_t macroDimZ = 1;
  uint32_t macroShift = 1; // 1 => 32x32x32 voxels/cell, 2 => 64x64x64 voxels/cell
  float totalGlobalPower = 0.0f;
  uint32_t rawFoundCount = 0;
  double buildMs = 0.0;
};

struct BuiltCoarseGrid {
  std::vector<CoarseMaskGpu> masks;
  uint32_t dimX = 1;
  uint32_t dimY = 1;
  uint32_t dimZ = 1;
};

BuiltCoarseGrid buildCoarseSectionMasks(const RaymarchWorldData& rmWorld) {
  BuiltCoarseGrid out{};
  out.dimX = std::max(1u, (rmWorld.dimSecX + 3u) >> 2u);
  out.dimY = std::max(1u, (rmWorld.dimSecY + 3u) >> 2u);
  out.dimZ = std::max(1u, (rmWorld.dimSecZ + 3u) >> 2u);
  out.masks.assign(size_t(out.dimX) * out.dimY * out.dimZ, {0u, 0u});
  const uint32_t strideZ = rmWorld.dimSecX;
  const uint32_t strideY = rmWorld.dimSecX * rmWorld.dimSecZ;
  const size_t cStrideZ = out.dimX;
  const size_t cStrideY = size_t(out.dimX) * out.dimZ;
  for (uint32_t sy = 0; sy < rmWorld.dimSecY; ++sy) {
    const uint32_t cy = sy >> 2u;
    const uint32_t ly = sy & 3u;
    for (uint32_t sz = 0; sz < rmWorld.dimSecZ; ++sz) {
      const uint32_t cz = sz >> 2u;
      const uint32_t lz = sz & 3u;
      const size_t rowBase = size_t(sy) * strideY + size_t(sz) * strideZ;
      for (uint32_t sx = 0; sx < rmWorld.dimSecX; ++sx) {
        if (rmWorld.sectionGrid[rowBase + sx] == 0) continue;
        const uint32_t cx = sx >> 2u;
        const uint32_t lx = sx & 3u;
        const uint32_t bit = lx + (lz << 2u) + (ly << 4u);
        auto& m = out.masks[size_t(cy) * cStrideY + size_t(cz) * cStrideZ + cx];
        if (bit < 32u) m.lo |= (1u << bit);
        else m.hi |= (1u << (bit - 32u));
      }
    }
  }
  return out;
}

glm::vec3 evalBlockEmissiveRadianceCpu(const AssetPack& assets, uint32_t stateId) {
  if (stateId == 0u || stateId >= assets.blockInfos.size()) return glm::vec3(0.0f);
  const BlockRenderInfo& bi = assets.blockInfos[stateId];
  const uint32_t pbr = bi.pad[2];
  const uint32_t emByte = pbr & 0xFFu;
  if (emByte == 0u) return glm::vec3(0.0f);

  const float emission = (static_cast<float>(emByte) / 255.0f) * 14.0f;
  const uint32_t emissTint = (pbr >> 28u) & 0xFu;

  // Estimate average linear albedo from face 0 texture mip (top mip = average color!)
  glm::vec3 linAlb(0.75f);
  const uint32_t texLayer = bi.faceTex[0] & 0xFFFu;
  const auto& atlas = assets.blockTextures;
  if (!atlas.mips.empty() && texLayer < atlas.layerCount) {
    const auto& smallestMip = atlas.mips.back();
    const uint32_t mW = std::max(1u, atlas.width >> (atlas.mips.size() - 1u));
    const uint32_t mH = std::max(1u, atlas.height >> (atlas.mips.size() - 1u));
    const size_t stride = size_t(mW) * mH * 4u;
    if ((size_t(texLayer) + 1u) * stride <= smallestMip.size()) {
      double r = 0.0, g = 0.0, b = 0.0, w = 0.0;
      const uint8_t* ptr = smallestMip.data() + size_t(texLayer) * stride;
      for (size_t i = 0; i < size_t(mW) * mH; ++i) {
        const float a = static_cast<float>(ptr[i * 4u + 3u]) / 255.0f;
        if (a > 0.05f) {
          r += std::pow(static_cast<float>(ptr[i * 4u + 0u]) / 255.0f, 2.2f) * a;
          g += std::pow(static_cast<float>(ptr[i * 4u + 1u]) / 255.0f, 2.2f) * a;
          b += std::pow(static_cast<float>(ptr[i * 4u + 2u]) / 255.0f, 2.2f) * a;
          w += a;
        }
      }
      if (w > 1e-4) {
        linAlb = glm::vec3(static_cast<float>(r / w), static_cast<float>(g / w), static_cast<float>(b / w));
      }
    }
  }

  glm::vec3 eCol;
  if (emissTint == 1u)      eCol = glm::mix(linAlb, glm::vec3(1.0f, 0.62f, 0.24f), 0.55f);
  else if (emissTint == 2u) eCol = glm::mix(linAlb, glm::vec3(0.45f, 0.92f, 1.0f), 0.45f);
  else if (emissTint == 3u) eCol = glm::mix(linAlb, glm::vec3(1.0f, 0.14f, 0.04f), 0.60f);
  else if (emissTint == 4u) eCol = glm::mix(linAlb, glm::vec3(0.72f, 0.30f, 1.0f), 0.50f);
  else if (emissTint == 5u) eCol = glm::mix(linAlb, glm::vec3(1.0f, 0.36f, 0.05f), 0.50f);
  else                      eCol = glm::max(linAlb, glm::vec3(0.35f));

  return eCol * emission;
}

BuiltEmissiveGrid buildEmissiveLightGrid(const AssetPack& assets, const RaymarchWorldData& rmWorld) {
  const auto t0 = std::chrono::steady_clock::now();
  BuiltEmissiveGrid out{};

  const size_t nBlocks = assets.blockInfos.size();
  std::vector<uint8_t> isEmissive(nBlocks, 0u);
  std::vector<uint8_t> isOccluder(nBlocks, 0u);
  std::vector<glm::vec3> blockRad(nBlocks, glm::vec3(0.0f));
  std::vector<float> blockArea(nBlocks, 1.0f);
  bool anyEmissiveBlock = false;
  for (size_t sid = 1; sid < nBlocks; ++sid) {
    const BlockRenderInfo& bi = assets.blockInfos[sid];
    if (((bi.meta >> 4u) & 1u) != 0u) {
      isOccluder[sid] = 1u;
    }
    const uint32_t emByte = bi.pad[2] & 0xFFu;
    if (emByte >= 20u) {
      isEmissive[sid] = 1u;
      blockRad[sid] = evalBlockEmissiveRadianceCpu(assets, static_cast<uint32_t>(sid));
      float area = 1.0f;
      if (bi.bakedQuadCount > 0u && bi.bakedQuadOffset + bi.bakedQuadCount <= assets.bakedQuads.size()) {
        float quadArea = 0.0f;
        for (uint32_t qi = 0u; qi < bi.bakedQuadCount; ++qi) {
          const BakedQuadGpu& q = assets.bakedQuads[bi.bakedQuadOffset + qi];
          const glm::vec3 p0(q.pos[0][0], q.pos[0][1], q.pos[0][2]);
          const glm::vec3 p1(q.pos[1][0], q.pos[1][1], q.pos[1][2]);
          const glm::vec3 p3(q.pos[3][0], q.pos[3][1], q.pos[3][2]);
          quadArea += glm::length(glm::cross(p1 - p0, p3 - p0));
        }
        area = std::clamp(quadArea * 0.25f, 0.14f, 1.0f);
      }
      blockArea[sid] = area;
      anyEmissiveBlock = true;
    }
  }
  if (!anyEmissiveBlock) {
    out.cells.resize(1, {0u, 0u});
    out.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out;
  }

  // Choose macro-cell size (32^3 or 64^3 voxels) so macro-cell table stays <= ~2 MB VRAM
  uint32_t shift = 1u;
  while (shift < 3u) {
    const uint32_t mx = (rmWorld.dimSecX + (1u << shift) - 1u) >> shift;
    const uint32_t my = (rmWorld.dimSecY + (1u << shift) - 1u) >> shift;
    const uint32_t mz = (rmWorld.dimSecZ + (1u << shift) - 1u) >> shift;
    if (uint64_t(mx) * my * mz <= 262144ull) break;
    ++shift;
  }
  out.macroShift = shift;
  out.macroDimX = std::max(1u, (rmWorld.dimSecX + (1u << shift) - 1u) >> shift);
  out.macroDimY = std::max(1u, (rmWorld.dimSecY + (1u << shift) - 1u) >> shift);
  out.macroDimZ = std::max(1u, (rmWorld.dimSecZ + (1u << shift) - 1u) >> shift);
  const size_t totalCells = size_t(out.macroDimX) * out.macroDimY * out.macroDimZ;

  struct RawLight {
    uint32_t cellIdx;
    float x, y, z;
    float weightScale;
    glm::vec3 rad;
  };
  std::vector<RawLight> raw;
  raw.reserve(16384u);

  const uint32_t strideZ = rmWorld.dimSecX;
  const uint32_t strideY = rmWorld.dimSecX * rmWorld.dimSecZ;
  auto calcCellIdx = [&](uint32_t sx, uint32_t sy, uint32_t sz) -> uint32_t {
    const uint32_t cx = sx >> shift;
    const uint32_t cy = sy >> shift;
    const uint32_t cz = sz >> shift;
    return cx + cz * out.macroDimX + cy * out.macroDimX * out.macroDimZ;
  };

  auto sampleVoxelFast = [&](int32_t gx, int32_t gy, int32_t gz) -> uint16_t {
    if (gx < 0 || gy < 0 || gz < 0) return 0u;
    const uint32_t sx = static_cast<uint32_t>(gx >> 4);
    const uint32_t sy = static_cast<uint32_t>(gy >> 4);
    const uint32_t sz = static_cast<uint32_t>(gz >> 4);
    if (sx >= rmWorld.dimSecX || sy >= rmWorld.dimSecY || sz >= rmWorld.dimSecZ) return 0u;
    const int32_t e = rmWorld.sectionGrid[size_t(sy) * strideY + size_t(sz) * strideZ + sx];
    if (e == 0) return 0u;
    if (e < 0) return static_cast<uint16_t>(-(e + 1));
    const uint32_t lv = static_cast<uint32_t>((gx & 15) + ((gz & 15) << 4) + ((gy & 15) << 8));
    return rmWorld.readBrickVoxel(static_cast<uint32_t>(e - 1), lv);
  };
  auto isOccludedAt = [&](int32_t gx, int32_t gy, int32_t gz) -> bool {
    const uint16_t nb = sampleVoxelFast(gx, gy, gz);
    return (nb < nBlocks) && (isOccluder[nb] != 0u);
  };

  for (uint32_t sy = 0; sy < rmWorld.dimSecY; ++sy) {
    for (uint32_t sz = 0; sz < rmWorld.dimSecZ; ++sz) {
      const size_t rowBase = size_t(sy) * strideY + size_t(sz) * strideZ;
      for (uint32_t sx = 0; sx < rmWorld.dimSecX; ++sx) {
        const int32_t entry = rmWorld.sectionGrid[rowBase + sx];
        if (entry == 0) continue;
        const uint32_t cIdx = calcCellIdx(sx, sy, sz);
        if (entry < 0) {
          const uint32_t sid = static_cast<uint32_t>(-(entry + 1));
          if (sid < nBlocks && isEmissive[sid]) {
            // Skip completely buried uniform emissive sections
            bool anyExposed = false;
            const int32_t ds[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
            for (int d = 0; d < 6; ++d) {
              const int32_t nsx = int32_t(sx) + ds[d][0];
              const int32_t nsy = int32_t(sy) + ds[d][1];
              const int32_t nsz = int32_t(sz) + ds[d][2];
              if (nsx < 0 || nsy < 0 || nsz < 0 ||
                  nsx >= int32_t(rmWorld.dimSecX) || nsy >= int32_t(rmWorld.dimSecY) || nsz >= int32_t(rmWorld.dimSecZ)) {
                anyExposed = true; break;
              }
              const int32_t ne = rmWorld.sectionGrid[size_t(nsy) * strideY + size_t(nsz) * strideZ + size_t(nsx)];
              if (ne >= 0) { anyExposed = true; break; }
              const uint32_t nsid = static_cast<uint32_t>(-(ne + 1));
              if (nsid >= nBlocks || isOccluder[nsid] == 0u) { anyExposed = true; break; }
            }
            if (anyExposed) {
              // Uniform emissive section: sample 2x2x2 strided representatives with 512x area weight
              for (int ly = 4; ly < 16; ly += 8) {
                for (int lz = 4; lz < 16; lz += 8) {
                  for (int lx = 4; lx < 16; lx += 8) {
                    raw.push_back({cIdx, float(sx * 16u + lx) + 0.5f, float(sy * 16u + ly) + 0.5f,
                                   float(sz * 16u + lz) + 0.5f, 512.0f, blockRad[sid]});
                  }
                }
              }
            }
          }
          continue;
        }

        const uint32_t brickIdx = static_cast<uint32_t>(entry - 1);
        const RaymarchBrickMeta& m = rmWorld.brickMeta[brickIdx];
        const uint32_t bpeLog2 = m.packInfo & 7u;
        const uint32_t palWords = m.packInfo >> 3u;
        // Fast local-palette pre-filter: skip 98% of non-emissive bricks in nanoseconds!
        if (bpeLog2 < 4u) {
          bool brickHasEmissive = false;
          for (uint32_t pw = 0; pw < palWords; ++pw) {
            const uint32_t w = rmWorld.brickVoxels[m.dataOffset + pw];
            const uint16_t s0 = static_cast<uint16_t>(w & 0xFFFFu);
            const uint16_t s1 = static_cast<uint16_t>(w >> 16u);
            if ((s0 < nBlocks && isEmissive[s0]) || (s1 < nBlocks && isEmissive[s1])) {
              brickHasEmissive = true;
              break;
            }
          }
          if (!brickHasEmissive) continue;
        }

        const int32_t baseX = static_cast<int32_t>(sx * 16u);
        const int32_t baseY = static_cast<int32_t>(sy * 16u);
        const int32_t baseZ = static_cast<int32_t>(sz * 16u);
        for (uint32_t vIdx = 0; vIdx < 4096u; ++vIdx) {
          const uint16_t sid = rmWorld.readBrickVoxel(brickIdx, vIdx);
          if (sid < nBlocks && isEmissive[sid]) {
            const int32_t lx = static_cast<int32_t>(vIdx & 15u);
            const int32_t lz = static_cast<int32_t>((vIdx >> 4u) & 15u);
            const int32_t ly = static_cast<int32_t>(vIdx >> 8u);
            const int32_t gx = baseX + lx;
            const int32_t gy = baseY + ly;
            const int32_t gz = baseZ + lz;
            // Cull completely buried emissive blocks (all 6 neighbors opaque occluders -> zero emitted light!)
            if (isOccludedAt(gx + 1, gy, gz) && isOccludedAt(gx - 1, gy, gz) &&
                isOccludedAt(gx, gy + 1, gz) && isOccludedAt(gx, gy - 1, gz) &&
                isOccludedAt(gx, gy, gz + 1) && isOccludedAt(gx, gy, gz - 1)) {
              continue;
            }
            raw.push_back({cIdx, float(gx) + 0.5f, float(gy) + 0.5f,
                           float(gz) + 0.5f, blockArea[sid], blockRad[sid]});
          }
        }
      }
    }
  }

  out.rawFoundCount = static_cast<uint32_t>(raw.size());
  out.cells.assign(totalCells, {0u, 0u});
  if (raw.empty()) {
    out.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out;
  }

  // Sort by macro-cell index so each cell owns a contiguous range in EmissiveLightGpu[]
  std::sort(raw.begin(), raw.end(), [](const RawLight& a, const RawLight& b) {
    return a.cellIdx < b.cellIdx;
  });

  // Cap total GPU lights at 65,536 via per-cell proportional subsampling (unbiased energy scaling!)
  constexpr size_t kMaxGpuLights = 65536u;
  std::vector<RawLight> kept;
  if (raw.size() <= kMaxGpuLights) {
    kept = std::move(raw);
  } else {
    kept.reserve(kMaxGpuLights);
    const double keepRatio = static_cast<double>(kMaxGpuLights) / static_cast<double>(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
      const uint32_t cIdx = raw[i].cellIdx;
      size_t j = i + 1u;
      while (j < raw.size() && raw[j].cellIdx == cIdx) ++j;
      const size_t cellCnt = j - i;
      const size_t target = std::max<size_t>(1u, static_cast<size_t>(std::round(cellCnt * keepRatio)));
      const size_t take = std::min(cellCnt, target);
      const float scaleUp = static_cast<float>(cellCnt) / static_cast<float>(take);
      for (size_t k = 0; k < take; ++k) {
        const size_t pick = i + (k * cellCnt) / take;
        RawLight rl = raw[pick];
        rl.weightScale *= scaleUp;
        kept.push_back(rl);
      }
      i = j;
    }
  }

  out.lights.resize(kept.size());
  double totalPower = 0.0;
  for (size_t i = 0; i < kept.size(); ++i) {
    const float lum = 0.299f * kept[i].rad.r + 0.587f * kept[i].rad.g + 0.114f * kept[i].rad.b;
    totalPower += static_cast<double>(lum) * static_cast<double>(kept[i].weightScale);
  }
  const double invPower = (totalPower > 1e-6) ? (1.0 / totalPower) : 1.0;

  double accumPower = 0.0;
  for (size_t i = 0; i < kept.size(); ++i) {
    const auto& rl = kept[i];
    const float lum = 0.299f * rl.rad.r + 0.587f * rl.rad.g + 0.114f * rl.rad.b;
    accumPower += static_cast<double>(lum) * static_cast<double>(rl.weightScale);
    EmissiveLightGpu g{};
    g.posScale[0] = rl.x;
    g.posScale[1] = rl.y;
    g.posScale[2] = rl.z;
    g.posScale[3] = rl.weightScale;
    g.radCdf[0] = rl.rad.r;
    g.radCdf[1] = rl.rad.g;
    g.radCdf[2] = rl.rad.b;
    g.radCdf[3] = static_cast<float>(std::min(1.0, accumPower * invPower));
    out.lights[i] = g;

    if (out.cells[rl.cellIdx].count == 0u) {
      out.cells[rl.cellIdx].offset = static_cast<uint32_t>(i);
    }
    ++out.cells[rl.cellIdx].count;
  }
  if (!out.lights.empty()) {
    out.lights.back().radCdf[3] = 1.0f;

    // 1. Build O(1) Walker-Vose Alias Table for global power-weighted emissive sampling!
    const size_t N = out.lights.size();
    out.aliasTable.resize(N);
    std::vector<double> scaled(N);
    std::vector<uint32_t> smallIdx;
    std::vector<uint32_t> largeIdx;
    smallIdx.reserve(N);
    largeIdx.reserve(N);
    const double scaleN = static_cast<double>(N) * invPower;
    for (size_t i = 0; i < N; ++i) {
      const float lum = 0.299f * out.lights[i].radCdf[0] + 0.587f * out.lights[i].radCdf[1] + 0.114f * out.lights[i].radCdf[2];
      const double p = static_cast<double>(lum) * static_cast<double>(out.lights[i].posScale[3]) * scaleN;
      scaled[i] = p;
      if (p < 1.0) smallIdx.push_back(static_cast<uint32_t>(i));
      else largeIdx.push_back(static_cast<uint32_t>(i));
    }
    while (!smallIdx.empty() && !largeIdx.empty()) {
      const uint32_t s = smallIdx.back(); smallIdx.pop_back();
      const uint32_t l = largeIdx.back(); largeIdx.pop_back();
      out.aliasTable[s] = {static_cast<float>(std::clamp(scaled[s], 0.0, 1.0)), l};
      scaled[l] = (scaled[l] + scaled[s]) - 1.0;
      if (scaled[l] < 1.0) smallIdx.push_back(l);
      else largeIdx.push_back(l);
    }
    for (uint32_t l : largeIdx) out.aliasTable[l] = {1.0f, l};
    for (uint32_t s : smallIdx) out.aliasTable[s] = {1.0f, s};
  }

  // 2. Precompute 27-neighbor cumulative prefix sums per macro-cell (k = (dy+1)*9 + (dz+1)*3 + (dx+1))
  out.macroNeighborPrefix.assign(totalCells * 27u, 0u);
  for (uint32_t cy = 0; cy < out.macroDimY; ++cy) {
    for (uint32_t cz = 0; cz < out.macroDimZ; ++cz) {
      for (uint32_t cx = 0; cx < out.macroDimX; ++cx) {
        const size_t mcIdx = size_t(cx) + size_t(cz) * out.macroDimX + size_t(cy) * out.macroDimX * out.macroDimZ;
        uint32_t* dst = out.macroNeighborPrefix.data() + mcIdx * 27u;
        uint32_t acc = 0u;
        uint32_t k = 0u;
        for (int dy = -1; dy <= 1; ++dy) {
          const int ny = int(cy) + dy;
          for (int dz = -1; dz <= 1; ++dz) {
            const int nz = int(cz) + dz;
            for (int dx = -1; dx <= 1; ++dx) {
              const int nx = int(cx) + dx;
              if (nx >= 0 && ny >= 0 && nz >= 0 &&
                  nx < int(out.macroDimX) && ny < int(out.macroDimY) && nz < int(out.macroDimZ)) {
                const size_t nIdx = size_t(nx) + size_t(nz) * out.macroDimX + size_t(ny) * out.macroDimX * out.macroDimZ;
                acc += out.cells[nIdx].count;
              }
              dst[k++] = acc;
            }
          }
        }
      }
    }
  }
  out.totalGlobalPower = static_cast<float>(totalPower);
  out.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return out;
}

struct AllocatedBuffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  VmaAllocationInfo info{};
  VkDeviceSize size = 0;
};

struct AllocatedImage {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
};

std::string vkResultStr(VkResult r) {
  return "VkResult(" + std::to_string(static_cast<int>(r)) + ")";
}

bool readSpirvWords(const std::filesystem::path& path, std::vector<uint32_t>& outWords, std::string& error) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    error = "Failed to open SPIR-V shader: " + path.string();
    return false;
  }
  const std::streamsize sz = ifs.tellg();
  if (sz <= 0 || (sz % 4) != 0) {
    error = "Invalid SPIR-V shader size: " + path.string();
    return false;
  }
  outWords.resize(static_cast<size_t>(sz) / 4);
  ifs.seekg(0, std::ios::beg);
  if (!ifs.read(reinterpret_cast<char*>(outWords.data()), sz)) {
    error = "Failed to read SPIR-V shader: " + path.string();
    return false;
  }
  return true;
}

std::filesystem::path resolveExeDir() {
  wchar_t buf[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    return std::filesystem::current_path();
  }
  return std::filesystem::path(buf).parent_path();
}

std::filesystem::path resolveShaderPathByName(const std::filesystem::path& shaderDir, const char* fileName) {
  std::error_code ec;
  if (!shaderDir.empty()) {
    const auto p = shaderDir / fileName;
    if (std::filesystem::exists(p, ec)) {
      return p;
    }
  }
  const auto exeDir = resolveExeDir();
  for (const auto& cand : {exeDir / "shaders" / fileName,
                            exeDir / fileName,
                            std::filesystem::current_path() / "shaders" / fileName}) {
    if (std::filesystem::exists(cand, ec)) {
      return cand;
    }
  }
  return shaderDir.empty() ? (exeDir / "shaders" / fileName) : (shaderDir / fileName);
}

uint16_t lookupEmbeddedShaderId(const char* fileName) {
  if (!fileName) return 0u;
  if (std::strcmp(fileName, "raymarch_snapshot.comp.spv") == 0)  return TUFF_IDR_SPV_RAYMARCH_SNAPSHOT;
  if (std::strcmp(fileName, "adaptive_classify.comp.spv") == 0)  return TUFF_IDR_SPV_ADAPTIVE_CLASSIFY;
  if (std::strcmp(fileName, "smaa_post.comp.spv") == 0)          return TUFF_IDR_SPV_SMAA_POST;
  if (std::strcmp(fileName, "pathtrace_snapshot.comp.spv") == 0) return TUFF_IDR_SPV_PATHTRACE_SNAPSHOT;
  if (std::strcmp(fileName, "pathtrace_resolve.comp.spv") == 0)  return TUFF_IDR_SPV_PATHTRACE_RESOLVE;
  if (std::strcmp(fileName, "entity_seed.vert.spv") == 0)        return TUFF_IDR_SPV_ENTITY_SEED_VERT;
  if (std::strcmp(fileName, "entity_seed.frag.spv") == 0)        return TUFF_IDR_SPV_ENTITY_SEED_FRAG;
  if (std::strcmp(fileName, "entity_instanced.vert.spv") == 0)   return TUFF_IDR_SPV_ENTITY_INST_VERT;
  if (std::strcmp(fileName, "entity_instanced.frag.spv") == 0)   return TUFF_IDR_SPV_ENTITY_INST_FRAG;
  return 0u;
}

bool loadEmbeddedSpirv(const char* fileName, std::vector<uint32_t>& outWords) {
  const uint16_t resId = lookupEmbeddedShaderId(fileName);
  if (resId == 0u) return false;
  HRSRC hRes = FindResourceW(nullptr, MAKEINTRESOURCEW(resId), RT_RCDATA);
  if (!hRes) return false;
  const DWORD byteSize = SizeofResource(nullptr, hRes);
  if (byteSize == 0u || (byteSize % 4u) != 0u) return false;
  HGLOBAL hData = LoadResource(nullptr, hRes);
  if (!hData) return false;
  const void* ptr = LockResource(hData);
  if (!ptr) return false;
  outWords.resize(byteSize / 4u);
  std::memcpy(outWords.data(), ptr, byteSize);
  return true;
}

bool loadSpirvShader(const std::filesystem::path& shaderDir, const char* fileName,
                     std::vector<uint32_t>& outWords, std::string& error) {
  std::error_code ec;
  // 1. Explicit developer shaderDir override takes precedence when present on disk
  if (!shaderDir.empty()) {
    const auto explicitPath = shaderDir / fileName;
    if (std::filesystem::exists(explicitPath, ec)) {
      return readSpirvWords(explicitPath, outWords, error);
    }
  }
  // 2. Embedded RCDATA shader inside single-file tuff_dda_render.exe (zero disk I/O!)
  if (loadEmbeddedSpirv(fileName, outWords)) {
    return true;
  }
  // 3. Fallback to external shaders/ directory on disk
  return readSpirvWords(resolveShaderPathByName(shaderDir, fileName), outWords, error);
}

std::filesystem::path resolveSnapshotShaderPath(const std::filesystem::path& shaderDir) {
  return resolveShaderPathByName(shaderDir, "raymarch_snapshot.comp.spv");
}

void cmdBufferBarrier(VkCommandBuffer cmd,
                      VkBuffer buffer,
                      VkPipelineStageFlags2 srcStage,
                      VkAccessFlags2 srcAccess,
                      VkPipelineStageFlags2 dstStage,
                      VkAccessFlags2 dstAccess,
                      VkDeviceSize size = VK_WHOLE_SIZE) {
  VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
  b.srcStageMask = srcStage;
  b.srcAccessMask = srcAccess;
  b.dstStageMask = dstStage;
  b.dstAccessMask = dstAccess;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.buffer = buffer;
  b.offset = 0;
  b.size = size;

  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.bufferMemoryBarrierCount = 1;
  dep.pBufferMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

void cmdImageBarrier(VkCommandBuffer cmd,
                     VkImage image,
                     VkImageLayout oldLayout,
                     VkImageLayout newLayout,
                     VkPipelineStageFlags2 srcStage,
                     VkAccessFlags2 srcAccess,
                     VkPipelineStageFlags2 dstStage,
                     VkAccessFlags2 dstAccess,
                     uint32_t mipLevels,
                     uint32_t layers,
                     VkImageAspectFlags aspectMask = VK_IMAGE_ASPECT_COLOR_BIT) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = srcStage;
  b.srcAccessMask = srcAccess;
  b.dstStageMask = dstStage;
  b.dstAccessMask = dstAccess;
  b.oldLayout = oldLayout;
  b.newLayout = newLayout;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange.aspectMask = aspectMask;
  b.subresourceRange.baseMipLevel = 0;
  b.subresourceRange.levelCount = mipLevels;
  b.subresourceRange.baseArrayLayer = 0;
  b.subresourceRange.layerCount = layers;

  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.imageMemoryBarrierCount = 1;
  dep.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

void extractFrustumPlanes(const glm::mat4& vp, float outPlanes[6][4]) {
  auto row = [&](int r) -> glm::vec4 {
    return glm::vec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]);
  };
  const glm::vec4 r0 = row(0);
  const glm::vec4 r1 = row(1);
  const glm::vec4 r2 = row(2);
  const glm::vec4 r3 = row(3);

  const glm::vec4 raw[6] = {
      r3 + r0,
      r3 - r0,
      r3 + r1,
      r3 - r1,
      r2,
      r3 - r2,
  };

  for (int i = 0; i < 6; ++i) {
    const float len = glm::length(glm::vec3(raw[i]));
    const glm::vec4 n = (len > 1e-8f) ? (raw[i] / len) : raw[i];
    outPlanes[i][0] = n.x;
    outPlanes[i][1] = n.y;
    outPlanes[i][2] = n.z;
    outPlanes[i][3] = n.w;
  }
}

void computeSkyAndFogColors(float timeOfDay,
                            glm::vec3& outSunDir,
                            glm::vec3& outHorizonFog,
                            glm::vec3& outZenith) {
  constexpr float kTwoPi = 6.2831853071795864769f;
  const float angle = timeOfDay * kTwoPi;
  outSunDir = glm::normalize(glm::vec3(std::cos(angle), std::sin(angle), -0.25f));

  const float sunY = outSunDir.y;
  const float dayFactor = std::clamp((sunY + 0.10f) / 0.32f, 0.0f, 1.0f);
  const float twilight = std::clamp(1.0f - std::abs(sunY) / 0.22f, 0.0f, 1.0f);

  const glm::vec3 dayZenith(0.47f, 0.66f, 1.00f);
  const glm::vec3 nightZenith(0.015f, 0.022f, 0.060f);
  const glm::vec3 dayHorizon(0.75f, 0.85f, 1.00f);
  const glm::vec3 nightHorizon(0.030f, 0.042f, 0.090f);
  const glm::vec3 sunsetHorizon(0.96f, 0.48f, 0.24f);

  outZenith = glm::mix(nightZenith, dayZenith, dayFactor);
  outHorizonFog = glm::mix(nightHorizon, dayHorizon, dayFactor);
  outHorizonFog = glm::mix(outHorizonFog, sunsetHorizon, twilight * twilight * 0.55f);
}

struct HeadlessCtx {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  bool hasGraphicsAndDynRendering = false;
  bool hasMultiDrawIndirect = false;
  float timestampPeriodNs = 1.0f;
  VmaAllocator allocator = VK_NULL_HANDLE;

  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkQueryPool queryPool = VK_NULL_HANDLE;

  AllocatedImage blockTexImage;
  VkSampler blockTexSampler = VK_NULL_HANDLE;
  VkSampler ddaBlockTexSampler = VK_NULL_HANDLE;
  AllocatedImage lightmapImage;
  VkSampler lightmapSampler = VK_NULL_HANDLE;

  AllocatedBuffer blockInfoBuffer;
  AllocatedBuffer raymarchBoxBuffer;
  AllocatedBuffer raymarchGridBuffer;
  AllocatedBuffer raymarchMaskBuffer;
  AllocatedBuffer raymarchVoxelBuffer;
  AllocatedBuffer raymarchLightBuffer;
  AllocatedBuffer uniformBuffer;
  AllocatedBuffer outPixelBuffer;
  AllocatedBuffer entityDepthBuffer;
  AllocatedBuffer adaptAccumBuffer;
  AllocatedBuffer adaptQueueBuffer;
  AllocatedBuffer adaptIndirectBuffer;
  AllocatedBuffer adaptStatsReadback;
  AllocatedBuffer smaaSrcBuffer;
  AllocatedBuffer smaaEdgeBuffer;
  AllocatedBuffer smaaWeightBuffer;
  AllocatedBuffer readbackBuffer;

  // Adaptive SSAA classify + stream-compaction pipeline
  VkDescriptorSetLayout adaptClassifySetLayout = VK_NULL_HANDLE;
  VkPipelineLayout adaptClassifyPipelineLayout = VK_NULL_HANDLE;
  VkPipeline adaptClassifyPipeline = VK_NULL_HANDLE;
  VkDescriptorPool adaptClassifyDescPool = VK_NULL_HANDLE;
  VkDescriptorSet adaptClassifySet = VK_NULL_HANDLE;

  // Lightweight 3-pass Depth+Color SMAA compute pipeline
  VkDescriptorSetLayout smaaSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout smaaPipelineLayout = VK_NULL_HANDLE;
  VkPipeline smaaPipeline = VK_NULL_HANDLE;
  VkDescriptorPool smaaDescPool = VK_NULL_HANDLE;
  VkDescriptorSet smaaSet = VK_NULL_HANDLE;

  // Instanced Entity Graphics Pass resources (allocated only when entities exist in DDA mode)
  AllocatedBuffer entityVertexBuffer;
  AllocatedBuffer entityIndexBuffer;
  AllocatedBuffer entityInstanceBuffer;
  AllocatedBuffer entityIndirectBuffer;
  AllocatedImage entityTexImage;
  VkSampler entityTexSampler = VK_NULL_HANDLE;
  AllocatedImage entityColorMsaa;
  AllocatedImage entityDepthMsaa;
  AllocatedImage entityResolveImg;
  VkDescriptorSetLayout entitySeedSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout entitySeedPipelineLayout = VK_NULL_HANDLE;
  VkPipeline entitySeedPipeline = VK_NULL_HANDLE;
  VkDescriptorSetLayout entityDrawSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout entityDrawPipelineLayout = VK_NULL_HANDLE;
  VkPipeline entityDrawPipeline = VK_NULL_HANDLE;
  VkDescriptorPool entityDescPool = VK_NULL_HANDLE;
  VkDescriptorSet entitySeedSet = VK_NULL_HANDLE;
  VkDescriptorSet entityDrawSet = VK_NULL_HANDLE;

  // Path tracer band buffers & pipelines (allocated only when cfg.pathTrace == true)
  AllocatedBuffer ptDiffA;
  AllocatedBuffer ptDiffB;
  AllocatedBuffer ptSpecEmiss;
  AllocatedBuffer ptSpecB;
  AllocatedBuffer ptGbufAlbedo;
  AllocatedBuffer ptGbufNormDepth;
  AllocatedBuffer ptEmissiveLightBuf;
  AllocatedBuffer ptEmissiveCellBuf;
  AllocatedBuffer ptAliasTableBuf;
  AllocatedBuffer ptMacroPrefixBuf;
  AllocatedBuffer ptCoarseMaskBuf;
  AllocatedBuffer ptOidnReadback;

  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkDescriptorSet descSet = VK_NULL_HANDLE;

  VkDescriptorSetLayout ptResolveSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout ptResolvePipelineLayout = VK_NULL_HANDLE;
  VkPipeline ptResolvePipeline = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSetA2B = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSetB2A = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSpecA2B = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSpecB2A = VK_NULL_HANDLE;

  ~HeadlessCtx() {
    if (device != VK_NULL_HANDLE) {
      vkDeviceWaitIdle(device);
    }
    auto destroyBuf = [&](AllocatedBuffer& b) {
      if (b.buffer != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, b.buffer, b.allocation);
      }
      b = {};
    };
    auto destroyImg = [&](AllocatedImage& img) {
      if (img.view != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
        vkDestroyImageView(device, img.view, nullptr);
      }
      if (img.image != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyImage(allocator, img.image, img.allocation);
      }
      img = {};
    };

    if (device != VK_NULL_HANDLE) {
      if (entityDescPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, entityDescPool, nullptr);
      if (adaptClassifyDescPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, adaptClassifyDescPool, nullptr);
      if (adaptClassifyPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, adaptClassifyPipeline, nullptr);
      if (adaptClassifyPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, adaptClassifyPipelineLayout, nullptr);
      if (adaptClassifySetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, adaptClassifySetLayout, nullptr);
      if (smaaDescPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, smaaDescPool, nullptr);
      if (smaaPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, smaaPipeline, nullptr);
      if (smaaPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, smaaPipelineLayout, nullptr);
      if (smaaSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, smaaSetLayout, nullptr);
      if (entityDrawPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, entityDrawPipeline, nullptr);
      if (entityDrawPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, entityDrawPipelineLayout, nullptr);
      if (entityDrawSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, entityDrawSetLayout, nullptr);
      if (entitySeedPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, entitySeedPipeline, nullptr);
      if (entitySeedPipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, entitySeedPipelineLayout, nullptr);
      if (entitySeedSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, entitySeedSetLayout, nullptr);
      if (entityTexSampler != VK_NULL_HANDLE) vkDestroySampler(device, entityTexSampler, nullptr);
      if (descPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descPool, nullptr);
      if (ptResolvePipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, ptResolvePipeline, nullptr);
      if (ptResolvePipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, ptResolvePipelineLayout, nullptr);
      if (ptResolveSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, ptResolveSetLayout, nullptr);
      if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
      if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
      if (setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
      if (blockTexSampler != VK_NULL_HANDLE) vkDestroySampler(device, blockTexSampler, nullptr);
      if (ddaBlockTexSampler != VK_NULL_HANDLE) vkDestroySampler(device, ddaBlockTexSampler, nullptr);
      if (lightmapSampler != VK_NULL_HANDLE) vkDestroySampler(device, lightmapSampler, nullptr);
      if (queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(device, queryPool, nullptr);
      if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
      if (cmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(device, cmdPool, nullptr);
    }

    destroyImg(entityResolveImg);
    destroyImg(entityDepthMsaa);
    destroyImg(entityColorMsaa);
    destroyImg(entityTexImage);
    destroyImg(blockTexImage);
    destroyImg(lightmapImage);
    destroyBuf(entityIndirectBuffer);
    destroyBuf(entityInstanceBuffer);
    destroyBuf(entityIndexBuffer);
    destroyBuf(entityVertexBuffer);
    destroyBuf(adaptStatsReadback);
    destroyBuf(smaaWeightBuffer);
    destroyBuf(smaaEdgeBuffer);
    destroyBuf(smaaSrcBuffer);
    destroyBuf(adaptIndirectBuffer);
    destroyBuf(adaptQueueBuffer);
    destroyBuf(adaptAccumBuffer);
    destroyBuf(entityDepthBuffer);
    destroyBuf(ptOidnReadback);
    destroyBuf(ptCoarseMaskBuf);
    destroyBuf(ptMacroPrefixBuf);
    destroyBuf(ptAliasTableBuf);
    destroyBuf(ptEmissiveCellBuf);
    destroyBuf(ptEmissiveLightBuf);
    destroyBuf(ptGbufNormDepth);
    destroyBuf(ptGbufAlbedo);
    destroyBuf(ptSpecB);
    destroyBuf(ptSpecEmiss);
    destroyBuf(ptDiffB);
    destroyBuf(ptDiffA);
    destroyBuf(readbackBuffer);
    destroyBuf(outPixelBuffer);
    destroyBuf(uniformBuffer);
    destroyBuf(raymarchLightBuffer);
    destroyBuf(raymarchVoxelBuffer);
    destroyBuf(raymarchMaskBuffer);
    destroyBuf(raymarchGridBuffer);
    destroyBuf(raymarchBoxBuffer);
    destroyBuf(blockInfoBuffer);

    if (allocator != VK_NULL_HANDLE) {
      vmaDestroyAllocator(allocator);
    }
    if (device != VK_NULL_HANDLE) {
      vkDestroyDevice(device, nullptr);
    }
    if (instance != VK_NULL_HANDLE) {
      vkDestroyInstance(instance, nullptr);
    }
  }

  bool createBuffer(VkDeviceSize size,
                    VkBufferUsageFlags usage,
                    VmaMemoryUsage memUsage,
                    VmaAllocationCreateFlags flags,
                    AllocatedBuffer& out,
                    std::string& error) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = memUsage;
    aci.flags = flags;

    const VkResult res = vmaCreateBuffer(allocator, &bci, &aci, &out.buffer, &out.allocation, &out.info);
    if (res != VK_SUCCESS) {
      error = "vmaCreateBuffer failed (" + std::to_string(size) + " bytes): " + vkResultStr(res);
      return false;
    }
    out.size = size;
    return true;
  }

  bool beginCmd(std::string& error) {
    VkResult res = vkResetCommandPool(device, cmdPool, 0);
    if (res != VK_SUCCESS) {
      error = "vkResetCommandPool failed: " + vkResultStr(res);
      return false;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = vkBeginCommandBuffer(cmd, &bi);
    if (res != VK_SUCCESS) {
      error = "vkBeginCommandBuffer failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool submitAndWait(std::string& error) {
    VkResult res = vkEndCommandBuffer(cmd);
    if (res != VK_SUCCESS) {
      error = "vkEndCommandBuffer failed: " + vkResultStr(res);
      return false;
    }
    res = vkResetFences(device, 1, &fence);
    if (res != VK_SUCCESS) {
      error = "vkResetFences failed: " + vkResultStr(res);
      return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    res = vkQueueSubmit(queue, 1, &si, fence);
    if (res != VK_SUCCESS) {
      error = "vkQueueSubmit failed: " + vkResultStr(res);
      return false;
    }
    res = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
    if (res != VK_SUCCESS) {
      error = "vkWaitForFences failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool uploadDeviceBuffer(const void* data,
                          VkDeviceSize byteSize,
                          VkBufferUsageFlags usage,
                          VkPipelineStageFlags2 dstStage,
                          VkAccessFlags2 dstAccess,
                          AllocatedBuffer& outBuf,
                          std::string& error) {
    const VkDeviceSize allocBytes = std::max<VkDeviceSize>(byteSize, 64ull);
    if (!createBuffer(allocBytes,
                      usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, outBuf, error)) {
      return false;
    }
    constexpr VkDeviceSize kMaxChunkBytes = 64ull * 1024ull * 1024ull;
    const VkDeviceSize stageBytes = std::min<VkDeviceSize>(allocBytes, kMaxChunkBytes);
    AllocatedBuffer staging{};
    if (!createBuffer(stageBytes,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                      staging, error)) {
      return false;
    }

    const uint8_t* srcBytes = static_cast<const uint8_t*>(data);
    bool ok = true;
    for (VkDeviceSize offset = 0; offset < allocBytes; offset += stageBytes) {
      const VkDeviceSize chunkBytes = std::min<VkDeviceSize>(stageBytes, allocBytes - offset);
      if (srcBytes != nullptr && offset < byteSize) {
        const VkDeviceSize copyLen = std::min<VkDeviceSize>(chunkBytes, byteSize - offset);
        std::memcpy(staging.info.pMappedData, srcBytes + offset, static_cast<size_t>(copyLen));
        if (copyLen < chunkBytes) {
          std::memset(static_cast<uint8_t*>(staging.info.pMappedData) + copyLen, 0,
                      static_cast<size_t>(chunkBytes - copyLen));
        }
      } else {
        std::memset(staging.info.pMappedData, 0, static_cast<size_t>(chunkBytes));
      }
      vmaFlushAllocation(allocator, staging.allocation, 0, chunkBytes);

      if (!beginCmd(error)) {
        ok = false;
        break;
      }
      const VkBufferCopy cpy{0, offset, chunkBytes};
      vkCmdCopyBuffer(cmd, staging.buffer, outBuf.buffer, 1, &cpy);
      if (offset + chunkBytes >= allocBytes) {
        cmdBufferBarrier(cmd, outBuf.buffer,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         dstStage, dstAccess);
      }
      if (!submitAndWait(error)) {
        ok = false;
        break;
      }
    }
    vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
    return ok;
  }

  bool uploadStorageBuffer(const void* data, VkDeviceSize byteSize, AllocatedBuffer& outBuf, std::string& error) {
    return uploadDeviceBuffer(data, byteSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                              outBuf, error);
  }

  bool initComputeDevice(std::string& outGpuName, std::string& error) {
    if (!GetModuleHandleW(L"vulkan-1.dll") && !LoadLibraryW(L"vulkan-1.dll")) {
      error = "vulkan-1.dll not found (install GPU driver or pass --cpu for pure CPU rendering).";
      return false;
    }

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "TuffMC Headless Snapshot";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "TuffVK";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_3;

    std::vector<const char*> layers;
    bool wantValidation = false;
#if !defined(NDEBUG)
    wantValidation = true;
#endif
    {
      char envBuf[8]{};
      const DWORD envLen = GetEnvironmentVariableA("TUFF_VK_VALIDATION", envBuf, static_cast<DWORD>(sizeof(envBuf)));
      if (envLen == 1 && envBuf[0] == '1') {
        wantValidation = true;
      }
    }
    if (wantValidation) {
      uint32_t layerCount = 0;
      vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
      std::vector<VkLayerProperties> avail(layerCount);
      vkEnumerateInstanceLayerProperties(&layerCount, avail.data());
      for (const auto& lp : avail) {
        if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
          layers.push_back("VK_LAYER_KHRONOS_validation");
          break;
        }
      }
    }

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = 0;
    ici.ppEnabledExtensionNames = nullptr;
    ici.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    VkResult res = vkCreateInstance(&ici, nullptr, &instance);
    if (res != VK_SUCCESS) {
      error = "vkCreateInstance(headless) failed: " + vkResultStr(res);
      return false;
    }

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(instance, &devCount, nullptr);
    if (devCount == 0) {
      error = "No Vulkan physical devices found.";
      return false;
    }
    std::vector<VkPhysicalDevice> devices(devCount);
    vkEnumeratePhysicalDevices(instance, &devCount, devices.data());

    struct Candidate {
      VkPhysicalDevice pd = VK_NULL_HANDLE;
      uint32_t qFamily = 0;
      int64_t score = -1;
      bool hasAniso = false;
      bool hasGraphicsDyn = false;
      bool hasMdi = false;
      float maxAniso = 1.0f;
      VkPhysicalDeviceProperties props{};
    } best{};

    for (VkPhysicalDevice pd : devices) {
      VkPhysicalDeviceProperties props{};
      vkGetPhysicalDeviceProperties(pd, &props);
      if (props.apiVersion < VK_API_VERSION_1_3) {
        continue;
      }

      VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
      VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      f2.pNext = &f13;
      vkGetPhysicalDeviceFeatures2(pd, &f2);
      if (!f13.synchronization2) {
        continue;
      }

      uint32_t qfCount = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
      std::vector<VkQueueFamilyProperties> qfs(qfCount);
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());

      bool foundQueue = false;
      bool queueHasGraphics = false;
      uint32_t chosenQf = 0;
      // Prefer a unified Graphics+Compute queue so Vulkan 1.3 instanced entity rasterization runs on the same queue!
      for (uint32_t i = 0; i < qfCount; ++i) {
        if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) &&
            qfs[i].timestampValidBits > 0) {
          chosenQf = i;
          foundQueue = true;
          queueHasGraphics = true;
          break;
        }
      }
      if (!foundQueue) {
        for (uint32_t i = 0; i < qfCount; ++i) {
          if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0 && qfs[i].timestampValidBits > 0) {
            chosenQf = i;
            foundQueue = true;
            break;
          }
        }
      }
      if (!foundQueue) {
        continue;
      }

      VkPhysicalDeviceMemoryProperties memProps{};
      vkGetPhysicalDeviceMemoryProperties(pd, &memProps);
      uint64_t vramBytes = 0;
      for (uint32_t h = 0; h < memProps.memoryHeapCount; ++h) {
        if ((memProps.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
          vramBytes += memProps.memoryHeaps[h].size;
        }
      }

      int64_t score = static_cast<int64_t>(vramBytes >> 20);
      if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        score += 1'000'000;
      } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        score += 10'000;
      }

      if (score > best.score) {
        best.pd = pd;
        best.qFamily = chosenQf;
        best.score = score;
        best.hasAniso = (f2.features.samplerAnisotropy == VK_TRUE);
        best.hasGraphicsDyn = queueHasGraphics && (f13.dynamicRendering == VK_TRUE);
        best.hasMdi = (f2.features.multiDrawIndirect == VK_TRUE) &&
                      (f2.features.drawIndirectFirstInstance == VK_TRUE);
        best.maxAniso = best.hasAniso ? std::min(16.0f, props.limits.maxSamplerAnisotropy) : 1.0f;
        best.props = props;
      }
    }

    if (best.pd == VK_NULL_HANDLE) {
      error = "No Vulkan 1.3 compute-capable physical device found.";
      return false;
    }

    physicalDevice = best.pd;
    queueFamily = best.qFamily;
    hasGraphicsAndDynRendering = best.hasGraphicsDyn;
    hasMultiDrawIndirect = best.hasMdi;
    timestampPeriodNs = best.props.limits.timestampPeriod;
    outGpuName = best.props.deviceName;

    VkPhysicalDeviceVulkan13Features enable13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    enable13.synchronization2 = VK_TRUE;
    enable13.dynamicRendering = best.hasGraphicsDyn ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceFeatures enable10{};
    enable10.samplerAnisotropy = best.hasAniso ? VK_TRUE : VK_FALSE;
    enable10.multiDrawIndirect = best.hasMdi ? VK_TRUE : VK_FALSE;
    enable10.drawIndirectFirstInstance = best.hasMdi ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceFeatures2 featChain{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    featChain.features = enable10;
    featChain.pNext = &enable13;

    const float queuePrio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queuePrio;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &featChain;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    res = vkCreateDevice(physicalDevice, &dci, nullptr, &device);
    if (res != VK_SUCCESS) {
      error = "vkCreateDevice(headless) failed: " + vkResultStr(res);
      return false;
    }
    vkGetDeviceQueue(device, queueFamily, 0, &queue);

    VmaAllocatorCreateInfo vmaCi{};
    vmaCi.vulkanApiVersion = VK_API_VERSION_1_3;
    vmaCi.physicalDevice = physicalDevice;
    vmaCi.device = device;
    vmaCi.instance = instance;
    res = vmaCreateAllocator(&vmaCi, &allocator);
    if (res != VK_SUCCESS) {
      error = "vmaCreateAllocator(headless) failed: " + vkResultStr(res);
      return false;
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = queueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    res = vkCreateCommandPool(device, &cpci, nullptr, &cmdPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateCommandPool failed: " + vkResultStr(res);
      return false;
    }

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    res = vkAllocateCommandBuffers(device, &cbai, &cmd);
    if (res != VK_SUCCESS) {
      error = "vkAllocateCommandBuffers failed: " + vkResultStr(res);
      return false;
    }

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    res = vkCreateFence(device, &fci, nullptr, &fence);
    if (res != VK_SUCCESS) {
      error = "vkCreateFence failed: " + vkResultStr(res);
      return false;
    }

    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 2;
    res = vkCreateQueryPool(device, &qpci, nullptr, &queryPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateQueryPool failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool uploadTextures(const AssetPack& assets,
                      const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
                      std::string& error) {
    const auto& atlas = assets.blockTextures;
    const uint32_t texW = std::max(1u, atlas.width);
    const uint32_t texH = std::max(1u, atlas.height);
    const uint32_t mipLevels = std::max(1u, std::min<uint32_t>(atlas.mipLevels, static_cast<uint32_t>(atlas.mips.size())));
    const uint32_t layerCount = std::max(1u, atlas.layerCount);

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {texW, texH, 1};
    ici.mipLevels = mipLevels;
    ici.arrayLayers = layerCount;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo iaci{};
    iaci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult res = vmaCreateImage(allocator, &ici, &iaci, &blockTexImage.image, &blockTexImage.allocation, nullptr);
    if (res != VK_SUCCESS) {
      error = "vmaCreateImage(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = blockTexImage.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.baseMipLevel = 0;
    ivci.subresourceRange.levelCount = mipLevels;
    ivci.subresourceRange.baseArrayLayer = 0;
    ivci.subresourceRange.layerCount = layerCount;
    res = vkCreateImageView(device, &ivci, nullptr, &blockTexImage.view);
    if (res != VK_SUCCESS) {
      error = "vkCreateImageView(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkImageCreateInfo lici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    lici.imageType = VK_IMAGE_TYPE_2D;
    lici.format = VK_FORMAT_R8G8B8A8_UNORM;
    lici.extent = {16, 16, 1};
    lici.mipLevels = 1;
    lici.arrayLayers = 1;
    lici.samples = VK_SAMPLE_COUNT_1_BIT;
    lici.tiling = VK_IMAGE_TILING_OPTIMAL;
    lici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    lici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    res = vmaCreateImage(allocator, &lici, &iaci, &lightmapImage.image, &lightmapImage.allocation, nullptr);
    if (res != VK_SUCCESS) {
      error = "vmaCreateImage(lightmap) failed: " + vkResultStr(res);
      return false;
    }

    VkImageViewCreateInfo livci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    livci.image = lightmapImage.image;
    livci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    livci.format = VK_FORMAT_R8G8B8A8_UNORM;
    livci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    livci.subresourceRange.levelCount = 1;
    livci.subresourceRange.layerCount = 1;
    res = vkCreateImageView(device, &livci, nullptr, &lightmapImage.view);
    if (res != VK_SUCCESS) {
      error = "vkCreateImageView(lightmap) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<VkDeviceSize> mipOffsets(mipLevels, 0);
    VkDeviceSize totalAtlasBytes = 0;
    for (uint32_t m = 0; m < mipLevels; ++m) {
      mipOffsets[m] = totalAtlasBytes;
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      totalAtlasBytes += VkDeviceSize(mw) * mh * 4u * layerCount;
    }
    const VkDeviceSize lmBytes = VkDeviceSize(16u * 16u * 4u);

    AllocatedBuffer staging{};
    if (!createBuffer(totalAtlasBytes + lmBytes,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                      staging, error)) {
      return false;
    }

    uint8_t* mapped = static_cast<uint8_t*>(staging.info.pMappedData);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      const size_t expectedBytes = size_t(mw) * mh * 4u * layerCount;
      if (m < atlas.mips.size() && atlas.mips[m].size() >= expectedBytes) {
        std::memcpy(mapped + mipOffsets[m], atlas.mips[m].data(), expectedBytes);
      } else {
        std::memset(mapped + mipOffsets[m], 0xFF, expectedBytes);
      }
    }
    std::memcpy(mapped + totalAtlasBytes, lightmapRgba.data(), static_cast<size_t>(lmBytes));
    vmaFlushAllocation(allocator, staging.allocation, 0, totalAtlasBytes + lmBytes);

    if (!beginCmd(error)) {
      vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
      return false;
    }

    cmdImageBarrier(cmd, blockTexImage.image,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    mipLevels, layerCount);

    std::vector<VkBufferImageCopy> regions(mipLevels);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      regions[m].bufferOffset = mipOffsets[m];
      regions[m].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      regions[m].imageSubresource.mipLevel = m;
      regions[m].imageSubresource.baseArrayLayer = 0;
      regions[m].imageSubresource.layerCount = layerCount;
      regions[m].imageOffset = {0, 0, 0};
      regions[m].imageExtent = {mw, mh, 1};
    }
    vkCmdCopyBufferToImage(cmd, staging.buffer, blockTexImage.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mipLevels, regions.data());

    const VkPipelineStageFlags2 texShaderStages =
        hasGraphicsAndDynRendering
            ? (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT)
            : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

    cmdImageBarrier(cmd, blockTexImage.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    texShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    mipLevels, layerCount);

    cmdImageBarrier(cmd, lightmapImage.image,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    1, 1);

    VkBufferImageCopy lmCopy{};
    lmCopy.bufferOffset = totalAtlasBytes;
    lmCopy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    lmCopy.imageSubresource.layerCount = 1;
    lmCopy.imageExtent = {16, 16, 1};
    vkCmdCopyBufferToImage(cmd, staging.buffer, lightmapImage.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &lmCopy);

    cmdImageBarrier(cmd, lightmapImage.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    texShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    1, 1);

    const bool ok = submitAndWait(error);
    vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
    if (!ok) {
      return false;
    }

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(physicalDevice, &devProps);
    VkPhysicalDeviceFeatures2 availFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &availFeat);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.anisotropyEnable = availFeat.features.samplerAnisotropy;
    sci.maxAnisotropy = availFeat.features.samplerAnisotropy ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy) : 1.0f;
    sci.minLod = 0.0f;
    sci.maxLod = static_cast<float>(mipLevels - 1);
    res = vkCreateSampler(device, &sci, nullptr, &blockTexSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    // Dedicated linear-magnification sampler for DDA analytical Sharp Bilinear pixel-art AA
    VkSamplerCreateInfo ddaSci = sci;
    ddaSci.magFilter = VK_FILTER_LINEAR;
    res = vkCreateSampler(device, &ddaSci, nullptr, &ddaBlockTexSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(ddaBlockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkSamplerCreateInfo lsci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    lsci.magFilter = VK_FILTER_LINEAR;
    lsci.minFilter = VK_FILTER_LINEAR;
    lsci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    lsci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lsci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lsci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    res = vkCreateSampler(device, &lsci, nullptr, &lightmapSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(lightmap) failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool createComputePipeline(const std::filesystem::path& shaderDir, std::string& error) {
    const VkDescriptorSetLayoutBinding bindings[13] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 13;
    dslci.pBindings = bindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &setLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(SnapshotPushConstants);

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> code;
    if (!loadSpirvShader(shaderDir, "raymarch_snapshot.comp.spv", code, error)) {
      return false;
    }

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t);
    smci.pCode = code.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &smci, nullptr, &mod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule failed: " + vkResultStr(res);
      return false;
    }

    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = pipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline);
    vkDestroyShaderModule(device, mod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 10},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    res = vkCreateDescriptorPool(device, &dpci, nullptr, &descPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool failed: " + vkResultStr(res);
      return false;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &setLayout;
    res = vkAllocateDescriptorSets(device, &dsai, &descSet);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo gridInfo{raymarchGridBuffer.buffer, 0, raymarchGridBuffer.size};
    const VkDescriptorBufferInfo maskInfo{raymarchMaskBuffer.buffer, 0, raymarchMaskBuffer.size};
    const VkDescriptorBufferInfo voxelInfo{raymarchVoxelBuffer.buffer, 0, raymarchVoxelBuffer.size};
    const VkDescriptorBufferInfo blockInfo{blockInfoBuffer.buffer, 0, blockInfoBuffer.size};
    const VkDescriptorBufferInfo boxInfo{raymarchBoxBuffer.buffer, 0, raymarchBoxBuffer.size};
    const VkDescriptorImageInfo texInfo{ddaBlockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo lightInfo{raymarchLightBuffer.buffer, 0, raymarchLightBuffer.size};
    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};
    const VkDescriptorBufferInfo depthInfo{entityDepthBuffer.buffer, 0, entityDepthBuffer.size};
    const VkDescriptorBufferInfo accumInfo{adaptAccumBuffer.buffer, 0, adaptAccumBuffer.size};
    const VkDescriptorBufferInfo queueInfo{adaptQueueBuffer.buffer, 0, adaptQueueBuffer.size};

    const VkWriteDescriptorSet writes[13] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &gridInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &maskInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &voxelInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &blockInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &boxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &texInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 8, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lightInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 10, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depthInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 11, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &accumInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 12, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &queueInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, 13, writes, 0, nullptr);
    return true;
  }

  bool createAdaptiveClassifyPipeline(const std::filesystem::path& shaderDir, std::string& error) {
    const VkDescriptorSetLayoutBinding bindings[4] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 4;
    dslci.pBindings = bindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &adaptClassifySetLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout(adaptClassify) failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(AdaptiveClassifyPC)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &adaptClassifySetLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &adaptClassifyPipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout(adaptClassify) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> code;
    if (!loadSpirvShader(shaderDir, "adaptive_classify.comp.spv", code, error)) {
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t);
    smci.pCode = code.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &smci, nullptr, &mod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule(adaptive_classify) failed: " + vkResultStr(res);
      return false;
    }

    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = adaptClassifyPipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &adaptClassifyPipeline);
    vkDestroyShaderModule(device, mod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines(adaptive_classify) failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &poolSize;
    res = vkCreateDescriptorPool(device, &dpci, nullptr, &adaptClassifyDescPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool(adaptClassify) failed: " + vkResultStr(res);
      return false;
    }
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = adaptClassifyDescPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &adaptClassifySetLayout;
    res = vkAllocateDescriptorSets(device, &dsai, &adaptClassifySet);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets(adaptClassify) failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};
    const VkDescriptorBufferInfo depthInfo{entityDepthBuffer.buffer, 0, entityDepthBuffer.size};
    const VkDescriptorBufferInfo queueInfo{adaptQueueBuffer.buffer, 0, adaptQueueBuffer.size};
    const VkDescriptorBufferInfo indInfo{adaptIndirectBuffer.buffer, 0, adaptIndirectBuffer.size};
    const VkWriteDescriptorSet writes[4] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, adaptClassifySet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, adaptClassifySet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depthInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, adaptClassifySet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &queueInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, adaptClassifySet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &indInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, 4, writes, 0, nullptr);
    return true;
  }

  bool createSmaaPipeline(const std::filesystem::path& shaderDir, std::string& error) {
    const VkDescriptorSetLayoutBinding bindings[5] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 5;
    dslci.pBindings = bindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &smaaSetLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout(smaa) failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SmaaPC)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &smaaSetLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &smaaPipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout(smaa) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> code;
    if (!loadSpirvShader(shaderDir, "smaa_post.comp.spv", code, error)) {
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t);
    smci.pCode = code.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &smci, nullptr, &mod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule(smaa_post) failed: " + vkResultStr(res);
      return false;
    }

    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = smaaPipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &smaaPipeline);
    vkDestroyShaderModule(device, mod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines(smaa_post) failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &poolSize;
    res = vkCreateDescriptorPool(device, &dpci, nullptr, &smaaDescPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool(smaa) failed: " + vkResultStr(res);
      return false;
    }
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = smaaDescPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &smaaSetLayout;
    res = vkAllocateDescriptorSets(device, &dsai, &smaaSet);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets(smaa) failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};
    const VkDescriptorBufferInfo depthInfo{entityDepthBuffer.buffer, 0, entityDepthBuffer.size};
    const VkDescriptorBufferInfo srcInfo{smaaSrcBuffer.buffer, 0, smaaSrcBuffer.size};
    const VkDescriptorBufferInfo edgeInfo{smaaEdgeBuffer.buffer, 0, smaaEdgeBuffer.size};
    const VkDescriptorBufferInfo wgtInfo{smaaWeightBuffer.buffer, 0, smaaWeightBuffer.size};
    const VkWriteDescriptorSet writes[5] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, smaaSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, smaaSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depthInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, smaaSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &srcInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, smaaSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &edgeInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, smaaSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &wgtInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, 5, writes, 0, nullptr);
    return true;
  }

  bool createEntityResourcesAndPipelines(const EntityRenderScene& scene,
                                         uint32_t width,
                                         uint32_t bandCapacityRows,
                                         const std::filesystem::path& shaderDir,
                                         std::string& error) {
    // 1. Upload shared vertex, index, instance, and Multi-Draw Indirect command buffers
    std::vector<VkDrawIndexedIndirectCommand> indirectCmds;
    indirectCmds.reserve(scene.batches.size());
    for (const auto& batch : scene.batches) {
      const auto& tpl = scene.templates[batch.templateId];
      VkDrawIndexedIndirectCommand ic{};
      ic.indexCount = tpl.indexCount;
      ic.instanceCount = batch.instanceCount;
      ic.firstIndex = tpl.indexOffset;
      ic.vertexOffset = static_cast<int32_t>(tpl.vertexOffset);
      ic.firstInstance = batch.firstInstance;
      indirectCmds.push_back(ic);
    }

    if (!uploadDeviceBuffer(scene.vertices.data(),
                            VkDeviceSize(scene.vertices.size()) * sizeof(EntityVertex),
                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT,
                            entityVertexBuffer, error) ||
        !uploadDeviceBuffer(scene.indices.data(),
                            VkDeviceSize(scene.indices.size()) * sizeof(uint32_t),
                            VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT,
                            entityIndexBuffer, error) ||
        !uploadDeviceBuffer(scene.instances.data(),
                            VkDeviceSize(scene.instances.size()) * sizeof(EntityInstanceGpu),
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                            entityInstanceBuffer, error) ||
        !uploadDeviceBuffer(indirectCmds.data(),
                            VkDeviceSize(indirectCmds.size()) * sizeof(VkDrawIndexedIndirectCommand),
                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                            entityIndirectBuffer, error)) {
      return false;
    }

    // 2. Upload entity texture array with 5-level alpha-weighted mipmaps + 16x anisotropic trilinear sampler
    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(physicalDevice, &devProps);
    VkPhysicalDeviceFeatures2 availFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &availFeat);

    const VkSampleCountFlags msaaMask =
        devProps.limits.framebufferColorSampleCounts & devProps.limits.framebufferDepthSampleCounts;
    const VkSampleCountFlagBits entityMsaaSamples =
        ((msaaMask & VK_SAMPLE_COUNT_8_BIT) != 0u) ? VK_SAMPLE_COUNT_8_BIT : VK_SAMPLE_COUNT_4_BIT;

    const uint32_t texW = std::max(1u, scene.texAtlas.width);
    const uint32_t texH = std::max(1u, scene.texAtlas.height);
    const uint32_t layers = std::max(1u, scene.texAtlas.layerCount);
    uint32_t mipLevels = 1u;
    {
      uint32_t d = std::min(texW, texH);
      while (d > 8u && mipLevels < 5u) {
        d >>= 1u;
        ++mipLevels;
      }
    }
    {
      VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = VK_FORMAT_R8G8B8A8_UNORM;
      ici.extent = {texW, texH, 1};
      ici.mipLevels = mipLevels;
      ici.arrayLayers = layers;
      ici.samples = VK_SAMPLE_COUNT_1_BIT;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      VmaAllocationCreateInfo aci{};
      aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      VkResult res = vmaCreateImage(allocator, &ici, &aci, &entityTexImage.image, &entityTexImage.allocation, nullptr);
      if (res != VK_SUCCESS) {
        error = "vmaCreateImage(entityTex) failed: " + vkResultStr(res);
        return false;
      }
      VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      ivci.image = entityTexImage.image;
      ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
      ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      ivci.subresourceRange.levelCount = mipLevels;
      ivci.subresourceRange.layerCount = layers;
      res = vkCreateImageView(device, &ivci, nullptr, &entityTexImage.view);
      if (res != VK_SUCCESS) {
        error = "vkCreateImageView(entityTex) failed: " + vkResultStr(res);
        return false;
      }

      // Build alpha-weighted mip chain on CPU (mip 0..mipLevels-1) so distant entities never shimmer or darken!
      std::vector<std::vector<uint8_t>> mipData(mipLevels);
      const size_t mip0Bytes = size_t(texW) * texH * 4u * layers;
      mipData[0].resize(mip0Bytes, 0xFFu);
      if (scene.texAtlas.rgbaLayers.size() >= mip0Bytes) {
        std::memcpy(mipData[0].data(), scene.texAtlas.rgbaLayers.data(), mip0Bytes);
      }
      VkDeviceSize totalBytes = mip0Bytes;
      uint32_t prevW = texW, prevH = texH;
      for (uint32_t m = 1u; m < mipLevels; ++m) {
        const uint32_t mw = std::max(1u, prevW >> 1u);
        const uint32_t mh = std::max(1u, prevH >> 1u);
        mipData[m].resize(size_t(mw) * mh * 4u * layers);
        totalBytes += mipData[m].size();
        for (uint32_t lay = 0u; lay < layers; ++lay) {
          const uint8_t* src = mipData[m - 1u].data() + size_t(lay) * prevW * prevH * 4u;
          uint8_t* dst = mipData[m].data() + size_t(lay) * mw * mh * 4u;
          for (uint32_t y = 0u; y < mh; ++y) {
            for (uint32_t x = 0u; x < mw; ++x) {
              uint32_t sr = 0, sg = 0, sb = 0, sa = 0, wSum = 0;
              for (uint32_t oy = 0u; oy < 2u; ++oy) {
                const uint32_t sy = std::min(prevH - 1u, y * 2u + oy);
                for (uint32_t ox = 0u; ox < 2u; ++ox) {
                  const uint32_t sx = std::min(prevW - 1u, x * 2u + ox);
                  const uint8_t* p = src + (size_t(sy) * prevW + sx) * 4u;
                  const uint32_t a = p[3];
                  const uint32_t w = (a > 0u) ? a : 1u;
                  sr += p[0] * w;
                  sg += p[1] * w;
                  sb += p[2] * w;
                  sa += a;
                  wSum += w;
                }
              }
              uint8_t* dp = dst + (size_t(y) * mw + x) * 4u;
              dp[0] = static_cast<uint8_t>((sr + wSum / 2u) / wSum);
              dp[1] = static_cast<uint8_t>((sg + wSum / 2u) / wSum);
              dp[2] = static_cast<uint8_t>((sb + wSum / 2u) / wSum);
              dp[3] = static_cast<uint8_t>((sa + 2u) / 4u);
            }
          }
        }
        prevW = mw;
        prevH = mh;
      }

      AllocatedBuffer staging{};
      if (!createBuffer(totalBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        staging, error)) {
        return false;
      }
      auto* mapped = static_cast<uint8_t*>(staging.info.pMappedData);
      std::vector<VkBufferImageCopy> copies(mipLevels);
      VkDeviceSize off = 0;
      for (uint32_t m = 0u; m < mipLevels; ++m) {
        const uint32_t mw = std::max(1u, texW >> m);
        const uint32_t mh = std::max(1u, texH >> m);
        std::memcpy(mapped + off, mipData[m].data(), mipData[m].size());
        VkBufferImageCopy cpy{};
        cpy.bufferOffset = off;
        cpy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        cpy.imageSubresource.mipLevel = m;
        cpy.imageSubresource.layerCount = layers;
        cpy.imageExtent = {mw, mh, 1};
        copies[m] = cpy;
        off += mipData[m].size();
      }
      vmaFlushAllocation(allocator, staging.allocation, 0, totalBytes);

      if (!beginCmd(error)) {
        vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
        return false;
      }
      cmdImageBarrier(cmd, entityTexImage.image,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      mipLevels, layers);
      vkCmdCopyBufferToImage(cmd, staging.buffer, entityTexImage.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             static_cast<uint32_t>(copies.size()), copies.data());
      cmdImageBarrier(cmd, entityTexImage.image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                      mipLevels, layers);
      const bool ok = submitAndWait(error);
      vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
      if (!ok) return false;

      VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sci.magFilter = VK_FILTER_LINEAR;
      sci.minFilter = VK_FILTER_LINEAR;
      sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
      sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sci.anisotropyEnable = availFeat.features.samplerAnisotropy;
      sci.maxAnisotropy = availFeat.features.samplerAnisotropy
                              ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy)
                              : 1.0f;
      sci.minLod = 0.0f;
      sci.maxLod = static_cast<float>(mipLevels - 1u);
      res = vkCreateSampler(device, &sci, nullptr, &entityTexSampler);
      if (res != VK_SUCCESS) {
        error = "vkCreateSampler(entityTex) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 3. Create offscreen band 4x MSAA Color + Depth attachments + 1x Resolve image
    auto createAttachment = [&](VkFormat fmt, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                VkImageAspectFlags aspect, AllocatedImage& outImg) -> bool {
      VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = fmt;
      ici.extent = {width, bandCapacityRows, 1};
      ici.mipLevels = 1;
      ici.arrayLayers = 1;
      ici.samples = samples;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = usage;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      VmaAllocationCreateInfo aci{};
      aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
      VkResult res = vmaCreateImage(allocator, &ici, &aci, &outImg.image, &outImg.allocation, nullptr);
      if (res != VK_SUCCESS) {
        error = "vmaCreateImage(entityAttachment) failed: " + vkResultStr(res);
        return false;
      }
      VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      ivci.image = outImg.image;
      ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      ivci.format = fmt;
      ivci.subresourceRange.aspectMask = aspect;
      ivci.subresourceRange.levelCount = 1;
      ivci.subresourceRange.layerCount = 1;
      res = vkCreateImageView(device, &ivci, nullptr, &outImg.view);
      if (res != VK_SUCCESS) {
        error = "vkCreateImageView(entityAttachment) failed: " + vkResultStr(res);
        return false;
      }
      return true;
    };

    if (!createAttachment(VK_FORMAT_R8G8B8A8_SRGB, entityMsaaSamples,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, entityColorMsaa) ||
        !createAttachment(VK_FORMAT_D32_SFLOAT, entityMsaaSamples,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, entityDepthMsaa) ||
        !createAttachment(VK_FORMAT_R8G8B8A8_SRGB, VK_SAMPLE_COUNT_1_BIT,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, entityResolveImg)) {
      return false;
    }

    // 4. Create Descriptor Set Layouts, Pipeline Layouts, and Vulkan 1.3 Dynamic Rendering Pipelines
    auto loadShaderMod = [&](const char* spvName, VkShaderModule& outMod) -> bool {
      std::vector<uint32_t> words;
      if (!loadSpirvShader(shaderDir, spvName, words, error)) return false;
      VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      smci.codeSize = words.size() * sizeof(uint32_t);
      smci.pCode = words.data();
      const VkResult res = vkCreateShaderModule(device, &smci, nullptr, &outMod);
      if (res != VK_SUCCESS) {
        error = std::string("vkCreateShaderModule(") + spvName + ") failed: " + vkResultStr(res);
        return false;
      }
      return true;
    };

    // 4a. Seed pipeline
    {
      const VkDescriptorSetLayoutBinding seedB[2] = {
          {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dslci.bindingCount = 2;
      dslci.pBindings = seedB;
      if (vkCreateDescriptorSetLayout(device, &dslci, nullptr, &entitySeedSetLayout) != VK_SUCCESS) {
        error = "vkCreateDescriptorSetLayout(entitySeed) failed";
        return false;
      }
      VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(EntitySeedPC)};
      VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      plci.setLayoutCount = 1;
      plci.pSetLayouts = &entitySeedSetLayout;
      plci.pushConstantRangeCount = 1;
      plci.pPushConstantRanges = &pcr;
      if (vkCreatePipelineLayout(device, &plci, nullptr, &entitySeedPipelineLayout) != VK_SUCCESS) {
        error = "vkCreatePipelineLayout(entitySeed) failed";
        return false;
      }
      VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
      if (!loadShaderMod("entity_seed.vert.spv", vs) || !loadShaderMod("entity_seed.frag.spv", fs)) {
        if (vs) vkDestroyShaderModule(device, vs, nullptr);
        if (fs) vkDestroyShaderModule(device, fs, nullptr);
        return false;
      }
      VkPipelineShaderStageCreateInfo stages[2]{};
      stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
      stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

      VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vp.viewportCount = 1;
      vp.scissorCount = 1;
      VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.lineWidth = 1.0f;
      VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      ms.rasterizationSamples = entityMsaaSamples;
      VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      ds.depthTestEnable = VK_TRUE;
      ds.depthWriteEnable = VK_TRUE;
      ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
      VkPipelineColorBlendAttachmentState cbAtt{};
      cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cb.attachmentCount = 1;
      cb.pAttachments = &cbAtt;
      const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dyn.dynamicStateCount = 2;
      dyn.pDynamicStates = dynStates;

      const VkFormat colorFmt = VK_FORMAT_R8G8B8A8_SRGB;
      VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      rci.colorAttachmentCount = 1;
      rci.pColorAttachmentFormats = &colorFmt;
      rci.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

      VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      gpci.pNext = &rci;
      gpci.stageCount = 2;
      gpci.pStages = stages;
      gpci.pVertexInputState = &vi;
      gpci.pInputAssemblyState = &ia;
      gpci.pViewportState = &vp;
      gpci.pRasterizationState = &rs;
      gpci.pMultisampleState = &ms;
      gpci.pDepthStencilState = &ds;
      gpci.pColorBlendState = &cb;
      gpci.pDynamicState = &dyn;
      gpci.layout = entitySeedPipelineLayout;
      const VkResult res = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &entitySeedPipeline);
      vkDestroyShaderModule(device, vs, nullptr);
      vkDestroyShaderModule(device, fs, nullptr);
      if (res != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines(entitySeed) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 4b. Instanced Entity Draw pipeline
    {
      const VkDescriptorSetLayoutBinding drawB[6] = {
          {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
          {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
          {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      dslci.bindingCount = 6;
      dslci.pBindings = drawB;
      if (vkCreateDescriptorSetLayout(device, &dslci, nullptr, &entityDrawSetLayout) != VK_SUCCESS) {
        error = "vkCreateDescriptorSetLayout(entityDraw) failed";
        return false;
      }
      VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(EntityDrawPC)};
      VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      plci.setLayoutCount = 1;
      plci.pSetLayouts = &entityDrawSetLayout;
      plci.pushConstantRangeCount = 1;
      plci.pPushConstantRanges = &pcr;
      if (vkCreatePipelineLayout(device, &plci, nullptr, &entityDrawPipelineLayout) != VK_SUCCESS) {
        error = "vkCreatePipelineLayout(entityDraw) failed";
        return false;
      }
      VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
      if (!loadShaderMod("entity_instanced.vert.spv", vs) || !loadShaderMod("entity_instanced.frag.spv", fs)) {
        if (vs) vkDestroyShaderModule(device, vs, nullptr);
        if (fs) vkDestroyShaderModule(device, fs, nullptr);
        return false;
      }
      VkPipelineShaderStageCreateInfo stages[2]{};
      stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
      stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

      VkVertexInputBindingDescription vBind{};
      vBind.binding = 0;
      vBind.stride = sizeof(EntityVertex);
      vBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
      const VkVertexInputAttributeDescription vAttrs[3] = {
          {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(EntityVertex, pos)},
          {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(EntityVertex, normal)},
          {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(EntityVertex, uv)},
      };
      VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      vi.vertexBindingDescriptionCount = 1;
      vi.pVertexBindingDescriptions = &vBind;
      vi.vertexAttributeDescriptionCount = 3;
      vi.pVertexAttributeDescriptions = vAttrs;

      VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vp.viewportCount = 1;
      vp.scissorCount = 1;
      VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.cullMode = VK_CULL_MODE_NONE;
      rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
      rs.lineWidth = 1.0f;
      VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      ms.rasterizationSamples = entityMsaaSamples;
      ms.alphaToCoverageEnable = VK_TRUE;
      VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      ds.depthTestEnable = VK_TRUE;
      ds.depthWriteEnable = VK_TRUE;
      ds.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL; // Reverse-Z!
      VkPipelineColorBlendAttachmentState cbAtt{};
      cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cb.attachmentCount = 1;
      cb.pAttachments = &cbAtt;
      const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dyn.dynamicStateCount = 2;
      dyn.pDynamicStates = dynStates;

      const VkFormat colorFmt = VK_FORMAT_R8G8B8A8_SRGB;
      VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      rci.colorAttachmentCount = 1;
      rci.pColorAttachmentFormats = &colorFmt;
      rci.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

      VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      gpci.pNext = &rci;
      gpci.stageCount = 2;
      gpci.pStages = stages;
      gpci.pVertexInputState = &vi;
      gpci.pInputAssemblyState = &ia;
      gpci.pViewportState = &vp;
      gpci.pRasterizationState = &rs;
      gpci.pMultisampleState = &ms;
      gpci.pDepthStencilState = &ds;
      gpci.pColorBlendState = &cb;
      gpci.pDynamicState = &dyn;
      gpci.layout = entityDrawPipelineLayout;
      const VkResult res = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &entityDrawPipeline);
      vkDestroyShaderModule(device, vs, nullptr);
      vkDestroyShaderModule(device, fs, nullptr);
      if (res != VK_SUCCESS) {
        error = "vkCreateGraphicsPipelines(entityDraw) failed: " + vkResultStr(res);
        return false;
      }
    }

    // 5. Allocate & write descriptor sets
    const VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 2;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(device, &dpci, nullptr, &entityDescPool) != VK_SUCCESS) {
      error = "vkCreateDescriptorPool(entity) failed";
      return false;
    }
    const VkDescriptorSetLayout layouts[2] = {entitySeedSetLayout, entityDrawSetLayout};
    VkDescriptorSet sets[2]{};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = entityDescPool;
    dsai.descriptorSetCount = 2;
    dsai.pSetLayouts = layouts;
    if (vkAllocateDescriptorSets(device, &dsai, sets) != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets(entity) failed";
      return false;
    }
    entitySeedSet = sets[0];
    entityDrawSet = sets[1];

    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo pxInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};
    const VkDescriptorBufferInfo depInfo{entityDepthBuffer.buffer, 0, entityDepthBuffer.size};
    const VkDescriptorBufferInfo instInfo{entityInstanceBuffer.buffer, 0, entityInstanceBuffer.size};
    const VkDescriptorImageInfo entTexInfo{entityTexSampler, entityTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo blkTexInfo{ddaBlockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    const VkWriteDescriptorSet writes[8] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entitySeedSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &pxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entitySeedSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &instInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &entTexInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &blkTexInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &depInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, entityDrawSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
    };
    vkUpdateDescriptorSets(device, 8, writes, 0, nullptr);
    return true;
  }

  bool createPathTracePipelines(const std::filesystem::path& shaderDir, std::string& error) {
    // 1. Path tracer compute pipeline (18 bindings: 13 core + 5 RIS/Alias/Prefix/CoarseMask SSBOs)
    const VkDescriptorSetLayoutBinding ptBindings[18] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {17, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 18;
    dslci.pBindings = ptBindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &setLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout(PT) failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PathTracePushConstants)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout(PT) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> ptCode;
    if (!loadSpirvShader(shaderDir, "pathtrace_snapshot.comp.spv", ptCode, error)) {
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = ptCode.size() * sizeof(uint32_t);
    smci.pCode = ptCode.data();
    VkShaderModule ptMod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &smci, nullptr, &ptMod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule(PT) failed: " + vkResultStr(res);
      return false;
    }
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = ptMod;
    cpci.stage.pName = "main";
    cpci.layout = pipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline);
    vkDestroyShaderModule(device, ptMod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines(PT) failed: " + vkResultStr(res);
      return false;
    }

    // 2. Denoise + ACES Filmic resolve pipeline (6 storage buffer bindings)
    const VkDescriptorSetLayoutBinding resBindings[6] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo rdsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    rdsl.bindingCount = 6;
    rdsl.pBindings = resBindings;
    res = vkCreateDescriptorSetLayout(device, &rdsl, nullptr, &ptResolveSetLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout(PTResolve) failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange rpcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PathTraceResolvePC)};
    VkPipelineLayoutCreateInfo rplci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    rplci.setLayoutCount = 1;
    rplci.pSetLayouts = &ptResolveSetLayout;
    rplci.pushConstantRangeCount = 1;
    rplci.pPushConstantRanges = &rpcr;
    res = vkCreatePipelineLayout(device, &rplci, nullptr, &ptResolvePipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout(PTResolve) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> resCode;
    if (!loadSpirvShader(shaderDir, "pathtrace_resolve.comp.spv", resCode, error)) {
      return false;
    }
    VkShaderModuleCreateInfo rsmci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    rsmci.codeSize = resCode.size() * sizeof(uint32_t);
    rsmci.pCode = resCode.data();
    VkShaderModule rMod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &rsmci, nullptr, &rMod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule(PTResolve) failed: " + vkResultStr(res);
      return false;
    }
    VkComputePipelineCreateInfo rcpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    rcpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    rcpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    rcpci.stage.module = rMod;
    rcpci.stage.pName = "main";
    rcpci.layout = ptResolvePipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &rcpci, nullptr, &ptResolvePipeline);
    vkDestroyShaderModule(device, rMod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines(PTResolve) failed: " + vkResultStr(res);
      return false;
    }

    // 3. Descriptor pool & sets (1 PT set + 4 Resolve ping-pong sets: Diff A<->B, Spec A<->B)
    const VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 39},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 5;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    res = vkCreateDescriptorPool(device, &dpci, nullptr, &descPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool(PT) failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorSetLayout layouts[5] = {
        setLayout, ptResolveSetLayout, ptResolveSetLayout, ptResolveSetLayout, ptResolveSetLayout};
    VkDescriptorSet sets[5]{};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 5;
    dsai.pSetLayouts = layouts;
    res = vkAllocateDescriptorSets(device, &dsai, sets);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets(PT) failed: " + vkResultStr(res);
      return false;
    }
    descSet = sets[0];
    ptResolveSetA2B = sets[1];
    ptResolveSetB2A = sets[2];
    ptResolveSpecA2B = sets[3];
    ptResolveSpecB2A = sets[4];

    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo gridInfo{raymarchGridBuffer.buffer, 0, raymarchGridBuffer.size};
    const VkDescriptorBufferInfo maskInfo{raymarchMaskBuffer.buffer, 0, raymarchMaskBuffer.size};
    const VkDescriptorBufferInfo voxelInfo{raymarchVoxelBuffer.buffer, 0, raymarchVoxelBuffer.size};
    const VkDescriptorBufferInfo blockInfo{blockInfoBuffer.buffer, 0, blockInfoBuffer.size};
    const VkDescriptorBufferInfo boxInfo{raymarchBoxBuffer.buffer, 0, raymarchBoxBuffer.size};
    const VkDescriptorImageInfo texInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo lightInfo{raymarchLightBuffer.buffer, 0, raymarchLightBuffer.size};
    const VkDescriptorBufferInfo diffAInfo{ptDiffA.buffer, 0, ptDiffA.size};
    const VkDescriptorBufferInfo diffBInfo{ptDiffB.buffer, 0, ptDiffB.size};
    const VkDescriptorBufferInfo specAInfo{ptSpecEmiss.buffer, 0, ptSpecEmiss.size};
    const VkDescriptorBufferInfo specBInfo{ptSpecB.buffer, 0, ptSpecB.size};
    const VkDescriptorBufferInfo albInfo{ptGbufAlbedo.buffer, 0, ptGbufAlbedo.size};
    const VkDescriptorBufferInfo ndInfo{ptGbufNormDepth.buffer, 0, ptGbufNormDepth.size};
    const VkDescriptorBufferInfo emLightInfo{ptEmissiveLightBuf.buffer, 0, ptEmissiveLightBuf.size};
    const VkDescriptorBufferInfo emCellInfo{ptEmissiveCellBuf.buffer, 0, ptEmissiveCellBuf.size};
    const VkDescriptorBufferInfo aliasInfo{ptAliasTableBuf.buffer, 0, ptAliasTableBuf.size};
    const VkDescriptorBufferInfo prefixInfo{ptMacroPrefixBuf.buffer, 0, ptMacroPrefixBuf.size};
    const VkDescriptorBufferInfo coarseInfo{ptCoarseMaskBuf.buffer, 0, ptCoarseMaskBuf.size};
    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};

    const VkWriteDescriptorSet writes[42] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &gridInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &maskInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &voxelInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &blockInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &boxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &texInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 8, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lightInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 10, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 11, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 12, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 13, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &emLightInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 14, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &emCellInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 15, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &aliasInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 16, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &prefixInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 17, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &coarseInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, 42, writes, 0, nullptr);
    return true;
  }

  double queryDeviceLocalUsedMB() const {
    if (!allocator || !physicalDevice) {
      return 0.0;
    }
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(allocator, budgets);

    double usedBytes = 0.0;
    for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
      if ((memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
        usedBytes += static_cast<double>(budgets[i].statistics.allocationBytes);
      }
    }
    return usedBytes / (1024.0 * 1024.0);
  }
};

#if defined(TUFF_ENABLE_OIDN)
struct OidnSession {
  OIDNDevice device = nullptr;
  OIDNBuffer colorBuf = nullptr;
  OIDNBuffer albedoBuf = nullptr;
  OIDNBuffer normalBuf = nullptr;
  OIDNFilter filter = nullptr;
  uint16_t* colorPtr = nullptr;  // IEEE-754 FP16 RGB (HALF3): 6 bytes/px -> fits 32K in 9.55 GB RAM!
  uint16_t* albedoPtr = nullptr;
  uint16_t* normalPtr = nullptr;
  std::string deviceLabel;
  uint32_t width = 0;
  uint32_t height = 0;

  static bool ensureOidnLoaded(std::string& outError) {
    if (GetModuleHandleW(L"OpenImageDenoise.dll")) {
      return true;
    }
    const std::filesystem::path exeDir = resolveExeDir();
    std::error_code ec;
    for (const std::filesystem::path& dir : {exeDir, exeDir / L"oidn"}) {
      const std::filesystem::path dllPath = dir / L"OpenImageDenoise.dll";
      if (!std::filesystem::is_regular_file(dllPath, ec)) {
        continue;
      }
      // SetDllDirectoryW ensures OpenImageDenoise_core.dll, tbb12.dll, and OIDN's dynamically loaded
      // OpenImageDenoise_device_*.dll backends are all resolved from the same directory.
      SetDllDirectoryW(dir.c_str());
      if (LoadLibraryW(dllPath.c_str())) {
        return true;
      }
    }
    SetDllDirectoryW(nullptr);
    if (LoadLibraryW(L"OpenImageDenoise.dll")) {
      return true;
    }
    outError = "OpenImageDenoise.dll not found beside exe or in oidn/ subfolder";
    return false;
  }

  bool init(uint32_t w, uint32_t h, std::string& outError) {
    release();
    if (!ensureOidnLoaded(outError)) {
      return false;
    }
    width = w;
    height = h;
    const size_t pxCount = size_t(w) * size_t(h);
    const size_t imgBytes = pxCount * 3u * sizeof(uint16_t);

    auto tryCreate = [&](OIDNDeviceType dtype, const char* fallbackName) -> bool {
      OIDNDevice dev = oidnNewDevice(dtype);
      if (!dev) return false;
      oidnCommitDevice(dev);
      const char* errMsg = nullptr;
      if (oidnGetDeviceError(dev, &errMsg) != OIDN_ERROR_NONE) {
        oidnReleaseDevice(dev);
        return false;
      }

      // Use HOST storage + HALF3 (FP16): 50% less RAM & 2x faster PCIe -> handles 32K effortlessly on 8 GB RTX 4060!
      OIDNBuffer cBuf = oidnNewBufferWithStorage(dev, imgBytes, OIDN_STORAGE_HOST);
      OIDNBuffer aBuf = oidnNewBufferWithStorage(dev, imgBytes, OIDN_STORAGE_HOST);
      OIDNBuffer nBuf = oidnNewBufferWithStorage(dev, imgBytes, OIDN_STORAGE_HOST);
      if (!cBuf || !aBuf || !nBuf || oidnGetDeviceError(dev, &errMsg) != OIDN_ERROR_NONE) {
        if (nBuf) oidnReleaseBuffer(nBuf);
        if (aBuf) oidnReleaseBuffer(aBuf);
        if (cBuf) oidnReleaseBuffer(cBuf);
        oidnReleaseDevice(dev);
        return false;
      }

      OIDNFilter flt = oidnNewFilter(dev, "RT");
      if (!flt) {
        oidnReleaseBuffer(nBuf);
        oidnReleaseBuffer(aBuf);
        oidnReleaseBuffer(cBuf);
        oidnReleaseDevice(dev);
        return false;
      }
      oidnSetFilterImage(flt, "color",  cBuf, OIDN_FORMAT_HALF3, w, h, 0, 0, 0);
      oidnSetFilterImage(flt, "albedo", aBuf, OIDN_FORMAT_HALF3, w, h, 0, 0, 0);
      oidnSetFilterImage(flt, "normal", nBuf, OIDN_FORMAT_HALF3, w, h, 0, 0, 0);
      oidnSetFilterImage(flt, "output", cBuf, OIDN_FORMAT_HALF3, w, h, 0, 0, 0);
      oidnSetFilterBool(flt, "hdr", true);
      oidnSetFilterBool(flt, "cleanAux", true);
      oidnSetFilterInt(flt, "quality", OIDN_QUALITY_HIGH);
      if (dtype == OIDN_DEVICE_TYPE_CUDA) {
        oidnSetFilterInt(flt, "maxMemoryMB", 2048);
      }
      oidnCommitFilter(flt);
      if (oidnGetDeviceError(dev, &errMsg) != OIDN_ERROR_NONE) {
        oidnReleaseFilter(flt);
        oidnReleaseBuffer(nBuf);
        oidnReleaseBuffer(aBuf);
        oidnReleaseBuffer(cBuf);
        oidnReleaseDevice(dev);
        return false;
      }

      device = dev;
      colorBuf = cBuf;
      albedoBuf = aBuf;
      normalBuf = nBuf;
      filter = flt;
      colorPtr = static_cast<uint16_t*>(oidnGetBufferData(colorBuf));
      albedoPtr = static_cast<uint16_t*>(oidnGetBufferData(albedoBuf));
      normalPtr = static_cast<uint16_t*>(oidnGetBufferData(normalBuf));
      deviceLabel = fallbackName;
      return (colorPtr && albedoPtr && normalPtr);
    };

    if (oidnIsCUDADeviceSupported(0) && tryCreate(OIDN_DEVICE_TYPE_CUDA, "OIDN 2.5 CUDA FP16 (GPU)")) {
      return true;
    }
    if (oidnIsCPUDeviceSupported() && tryCreate(OIDN_DEVICE_TYPE_CPU, "OIDN 2.5 CPU FP16")) {
      return true;
    }
    outError = "Failed to initialize Intel OIDN (neither CUDA nor CPU backend available).";
    return false;
  }

  bool execute(double& outMs, std::string& outError) {
    const auto t0 = std::chrono::steady_clock::now();
    oidnExecuteFilter(filter);
    oidnSyncDevice(device);
    const char* errMsg = nullptr;
    const OIDNError err = oidnGetDeviceError(device, &errMsg);
    outMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (err != OIDN_ERROR_NONE) {
      outError = std::string("OIDN execute failed: ") + (errMsg ? errMsg : "unknown error");
      return false;
    }
    return true;
  }

  void release() {
    if (filter) { oidnReleaseFilter(filter); filter = nullptr; }
    if (normalBuf) { oidnReleaseBuffer(normalBuf); normalBuf = nullptr; }
    if (albedoBuf) { oidnReleaseBuffer(albedoBuf); albedoBuf = nullptr; }
    if (colorBuf) { oidnReleaseBuffer(colorBuf); colorBuf = nullptr; }
    if (device) { oidnReleaseDevice(device); device = nullptr; }
    colorPtr = albedoPtr = normalPtr = nullptr;
  }

  ~OidnSession() { release(); }
};
#endif

inline uint8_t acesTonemapByte(float v, float exposure) {
  if (!std::isfinite(v) || v <= 0.0f) return 0u;
  const float x = v * exposure;
  constexpr float a = 2.51f, b = 0.03f, c = 2.43f, d = 0.59f, e = 0.14f;
  const float mapped = std::clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0f, 1.0f);
  const float srgb = std::pow(mapped, 1.0f / 2.2f);
  return static_cast<uint8_t>(std::clamp(srgb * 255.0f + 0.5f, 0.0f, 255.0f));
}

inline uint8_t linearToSrgbByte(float v) {
  const float c = std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f);
  return static_cast<uint8_t>(std::clamp(std::pow(c, 1.0f / 2.2f) * 255.0f + 0.5f, 0.0f, 255.0f));
}

struct AovDumpWriters {
  bool active = false;
  uint32_t width = 0;
  uint32_t height = 0;
  std::filesystem::path basePrefix;
  StreamingExrWriter rawHdrExr;
  StreamingExrWriter depthExr;
  StreamingImageWriter rawPreviewPng;
  StreamingImageWriter albedoPng;
  StreamingImageWriter normalPng;
  StreamingImageWriter depthPng;
  std::vector<uint8_t> tmpRawRgba;
  std::vector<uint8_t> tmpAlbRgba;
  std::vector<uint8_t> tmpNrmRgba;
  std::vector<uint8_t> tmpDepRgba;
  std::vector<float> tmpRowRgb;
  std::vector<float> tmpRowDepth;

  bool begin(const std::filesystem::path& prefix, uint32_t w, uint32_t h, uint32_t maxBandRows, std::string& err) {
    active = false;
    if (prefix.empty()) return true;
    width = w;
    height = h;
    basePrefix = prefix;
    if (prefix.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(prefix.parent_path(), ec);
    }
    const std::wstring ws = prefix.wstring();
    if (!rawHdrExr.begin(std::filesystem::path(ws + L"_raw_hdr.exr"), w, h, StreamingExrWriter::Mode::RgbHalf) ||
        !depthExr.begin(std::filesystem::path(ws + L"_depth.exr"), w, h, StreamingExrWriter::Mode::DepthFloat) ||
        !rawPreviewPng.begin(std::filesystem::path(ws + L"_raw_preview.png"), w, h) ||
        !albedoPng.begin(std::filesystem::path(ws + L"_albedo.png"), w, h) ||
        !normalPng.begin(std::filesystem::path(ws + L"_normal.png"), w, h) ||
        !depthPng.begin(std::filesystem::path(ws + L"_depth.png"), w, h)) {
      err = "Failed to initialize AOV output files at prefix: " + prefix.string();
      return false;
    }
    const size_t bandRgbaBytes = size_t(w) * size_t(maxBandRows) * 4u;
    tmpRawRgba.resize(bandRgbaBytes);
    tmpAlbRgba.resize(bandRgbaBytes);
    tmpNrmRgba.resize(bandRgbaBytes);
    tmpDepRgba.resize(bandRgbaBytes);
    tmpRowRgb.resize(size_t(w) * 3u);
    tmpRowDepth.resize(size_t(w));
    active = true;
    return true;
  }

  bool writeBand(const float* srcCol4, const float* srcAlb4, const float* srcNrm4,
                 uint32_t bandRows, float exposure, float depthNear, float depthFar, std::string& err) {
    if (!active) return true;
    const unsigned int nThreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    const uint32_t activeThreads = std::min<uint32_t>(nThreads, bandRows);
    std::vector<std::thread> workers;
    workers.reserve(activeThreads);
    for (uint32_t ti = 0u; ti < activeThreads; ++ti) {
      const uint32_t r0 = (bandRows * ti) / activeThreads;
      const uint32_t r1 = (bandRows * (ti + 1u)) / activeThreads;
      workers.emplace_back([&, r0, r1]() {
        for (uint32_t r = r0; r < r1; ++r) {
          const size_t rowPx = size_t(r) * size_t(width);
          uint8_t* rawOut = tmpRawRgba.data() + rowPx * 4u;
          uint8_t* albOut = tmpAlbRgba.data() + rowPx * 4u;
          uint8_t* nrmOut = tmpNrmRgba.data() + rowPx * 4u;
          uint8_t* depOut = tmpDepRgba.data() + rowPx * 4u;
          for (uint32_t x = 0u; x < width; ++x) {
            const size_t i = rowPx + x;
            const float* c4 = srcCol4 + i * 4u;
            rawOut[x * 4u + 0u] = acesTonemapByte(c4[0], exposure);
            rawOut[x * 4u + 1u] = acesTonemapByte(c4[1], exposure);
            rawOut[x * 4u + 2u] = acesTonemapByte(c4[2], exposure);
            rawOut[x * 4u + 3u] = 255u;

            const float* a4 = srcAlb4 + i * 4u;
            float ar = a4[0], ag = a4[1], ab = a4[2];
            const float aCnt = std::abs(a4[3]);
            if (aCnt > 0.5f) {
              const float invA = 1.0f / aCnt;
              ar *= invA; ag *= invA; ab *= invA;
            }
            albOut[x * 4u + 0u] = linearToSrgbByte(ar);
            albOut[x * 4u + 1u] = linearToSrgbByte(ag);
            albOut[x * 4u + 2u] = linearToSrgbByte(ab);
            albOut[x * 4u + 3u] = 255u;

            const float* n4 = srcNrm4 + i * 4u;
            const float depth = std::abs(n4[3]);
            const float nLen2 = n4[0] * n4[0] + n4[1] * n4[1] + n4[2] * n4[2];
            if (depth > 1e-4f && nLen2 > 1e-8f) {
              const float invN = 1.0f / std::sqrt(nLen2);
              const float nx = n4[0] * invN;
              const float ny = n4[1] * invN;
              const float nz = n4[2] * invN;
              nrmOut[x * 4u + 0u] = static_cast<uint8_t>(std::clamp((nx * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
              nrmOut[x * 4u + 1u] = static_cast<uint8_t>(std::clamp((ny * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
              nrmOut[x * 4u + 2u] = static_cast<uint8_t>(std::clamp((nz * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
              const float invSpan = 1.0f / std::max(16.0f, depthFar - depthNear);
              const float visD = 1.0f - std::clamp((depth - depthNear) * invSpan, 0.0f, 0.92f);
              const uint8_t dByte = static_cast<uint8_t>(std::clamp(visD * 255.0f + 0.5f, 16.0f, 255.0f));
              depOut[x * 4u + 0u] = dByte;
              depOut[x * 4u + 1u] = dByte;
              depOut[x * 4u + 2u] = dByte;
            } else {
              nrmOut[x * 4u + 0u] = 0u;
              nrmOut[x * 4u + 1u] = 0u;
              nrmOut[x * 4u + 2u] = 0u;
              depOut[x * 4u + 0u] = 0u;
              depOut[x * 4u + 1u] = 0u;
              depOut[x * 4u + 2u] = 0u;
            }
            nrmOut[x * 4u + 3u] = 255u;
            depOut[x * 4u + 3u] = 255u;
          }
        }
      });
    }
    for (auto& w : workers) w.join();

    if (!rawHdrExr.writeBandRgbFloat4(srcCol4, bandRows) ||
        !depthExr.writeBandDepthFromNormDepth4(srcNrm4, bandRows)) {
      err = "Failed to write EXR AOV band.";
      return false;
    }
    if (!rawPreviewPng.writeBandRgba(tmpRawRgba.data(), bandRows) ||
        !albedoPng.writeBandRgba(tmpAlbRgba.data(), bandRows) ||
        !normalPng.writeBandRgba(tmpNrmRgba.data(), bandRows) ||
        !depthPng.writeBandRgba(tmpDepRgba.data(), bandRows)) {
      err = "Failed to write PNG AOV band.";
      return false;
    }
    return true;
  }

  bool finish(std::string& err) {
    if (!active) return true;
    const bool ok = rawHdrExr.finish() && depthExr.finish() &&
                    rawPreviewPng.finish() && albedoPng.finish() &&
                    normalPng.finish() && depthPng.finish();
    active = false;
    if (!ok) {
      err = "Failed to finalize AOV output files.";
      return false;
    }
    return true;
  }
};

} // namespace

bool runHeadlessRaymarchSnapshots(
    const AssetPack& assets,
    RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    const std::vector<SnapshotView>& views,
    HeadlessSnapshotStats& outStats,
    std::string& outError,
    EntityRenderScene* entityScene) {
  outStats = {};
  if (views.empty()) {
    outError = "No snapshot views provided.";
    return false;
  }
  if (cfg.width == 0 || cfg.height == 0) {
    outError = "Invalid snapshot dimensions.";
    return false;
  }
  if (rmWorld.dimSecX == 0 || rmWorld.dimSecY == 0 || rmWorld.dimSecZ == 0 || rmWorld.sectionGrid.empty()) {
    outError = "RaymarchWorldData is empty.";
    return false;
  }

  HeadlessCtx ctx;
  if (!ctx.initComputeDevice(outStats.gpuName, outError)) {
    return false;
  }

  const auto uploadStart = std::chrono::steady_clock::now();

  if (!ctx.uploadTextures(assets, lightmapRgba, outError)) {
    return false;
  }

  const bool hasBrickLights = !rmWorld.brickLights.empty();
  if (!ctx.uploadStorageBuffer(assets.blockInfos.data(),
                               VkDeviceSize(assets.blockInfos.size()) * sizeof(BlockRenderInfo),
                               ctx.blockInfoBuffer, outError) ||
      !ctx.uploadStorageBuffer(assets.bakedQuads.data(),
                               VkDeviceSize(assets.bakedQuads.size()) * sizeof(BakedQuadGpu),
                               ctx.raymarchBoxBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.sectionGrid.data(),
                               VkDeviceSize(rmWorld.sectionGrid.size()) * sizeof(int32_t),
                               ctx.raymarchGridBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickMeta.data(),
                               VkDeviceSize(rmWorld.brickMeta.size()) * sizeof(RaymarchBrickMeta),
                               ctx.raymarchMaskBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickVoxels.data(),
                               VkDeviceSize(rmWorld.brickVoxels.size()) * sizeof(uint32_t),
                               ctx.raymarchVoxelBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickLights.empty() ? nullptr : rmWorld.brickLights.data(),
                               VkDeviceSize(rmWorld.brickLights.size()) * sizeof(uint32_t),
                               ctx.raymarchLightBuffer, outError)) {
    return false;
  }
  BuiltEmissiveGrid emissiveGrid;
  BuiltCoarseGrid coarseGrid;
  if (cfg.pathTrace) {
    emissiveGrid = buildEmissiveLightGrid(assets, rmWorld);
    coarseGrid = buildCoarseSectionMasks(rmWorld);
    std::printf("[PathTrace] Emissive RIS light grid: %u raw -> %zu GPU lights (macro %ux%ux%u, coarse %ux%ux%u, %.2f ms)\n",
                emissiveGrid.rawFoundCount, emissiveGrid.lights.size(),
                emissiveGrid.macroDimX, emissiveGrid.macroDimY, emissiveGrid.macroDimZ,
                coarseGrid.dimX, coarseGrid.dimY, coarseGrid.dimZ,
                emissiveGrid.buildMs);
    if (!ctx.uploadStorageBuffer(emissiveGrid.lights.empty() ? nullptr : emissiveGrid.lights.data(),
                                 VkDeviceSize(emissiveGrid.lights.size()) * sizeof(EmissiveLightGpu),
                                 ctx.ptEmissiveLightBuf, outError) ||
        !ctx.uploadStorageBuffer(emissiveGrid.cells.empty() ? nullptr : emissiveGrid.cells.data(),
                                 VkDeviceSize(emissiveGrid.cells.size()) * sizeof(EmissiveCellGpu),
                                 ctx.ptEmissiveCellBuf, outError) ||
        !ctx.uploadStorageBuffer(emissiveGrid.aliasTable.empty() ? nullptr : emissiveGrid.aliasTable.data(),
                                 VkDeviceSize(emissiveGrid.aliasTable.size()) * sizeof(EmissiveAliasGpu),
                                 ctx.ptAliasTableBuf, outError) ||
        !ctx.uploadStorageBuffer(emissiveGrid.macroNeighborPrefix.empty() ? nullptr : emissiveGrid.macroNeighborPrefix.data(),
                                 VkDeviceSize(emissiveGrid.macroNeighborPrefix.size()) * sizeof(uint32_t),
                                 ctx.ptMacroPrefixBuf, outError) ||
        !ctx.uploadStorageBuffer(coarseGrid.masks.empty() ? nullptr : coarseGrid.masks.data(),
                                 VkDeviceSize(coarseGrid.masks.size()) * sizeof(CoarseMaskGpu),
                                 ctx.ptCoarseMaskBuf, outError)) {
      return false;
    }
    std::vector<EmissiveLightGpu>().swap(emissiveGrid.lights);
    std::vector<EmissiveCellGpu>().swap(emissiveGrid.cells);
    std::vector<EmissiveAliasGpu>().swap(emissiveGrid.aliasTable);
    std::vector<uint32_t>().swap(emissiveGrid.macroNeighborPrefix);
    std::vector<CoarseMaskGpu>().swap(coarseGrid.masks);
  }
  const uint32_t gpuEmissiveLightCount = static_cast<uint32_t>(
      (cfg.pathTrace && emissiveGrid.rawFoundCount > 0u) ? (ctx.ptEmissiveLightBuf.size / sizeof(EmissiveLightGpu)) : 0u);
  // Immediately release CPU-side raymarch arrays now that all GPU buffers are resident!
  rmWorld.clearCpuData();

  const bool enableEntityPass =
      !cfg.pathTrace && ctx.hasGraphicsAndDynRendering && entityScene != nullptr && !entityScene->empty();
  const bool enableAdaptiveAa = !cfg.pathTrace && cfg.adaptiveAa;
  const bool enableSmaa = !cfg.pathTrace && cfg.smaa;

  // Allocate only a single row-band buffer and stream directly to PNG
  uint32_t maxBandRows = 1080u;
  if (cfg.pathTrace) {
    // Keep 6 vec4 HDR band buffers + output <= ~420 MB VRAM even at 16K/32K!
    const VkDeviceSize bytesPerRow = VkDeviceSize(cfg.width) * 100ull;
    const uint32_t capByVram = static_cast<uint32_t>(std::max<VkDeviceSize>(64ull, (420ull * 1024ull * 1024ull) / std::max<VkDeviceSize>(1ull, bytesPerRow)));
    maxBandRows = std::clamp(capByVram, 64u, 540u);
  } else if (enableEntityPass) {
    // Keep 8x MSAA Color+Depth + Resolve + DepthTrans SSBO <= ~180 MB VRAM at any resolution (4K/16K/32K)!
    const VkDeviceSize bytesPerRow = VkDeviceSize(cfg.width) * 84ull;
    const uint32_t capByVram = static_cast<uint32_t>(std::max<VkDeviceSize>(64ull, (180ull * 1024ull * 1024ull) / std::max<VkDeviceSize>(1ull, bytesPerRow)));
    maxBandRows = std::clamp(capByVram, 64u, 1080u);
  }
  if (enableAdaptiveAa) {
    if (cfg.ssaa >= 16u) {
      // Ultra adaptive (16 -> 64 -> 256 spp): keep band <= ~460k px (<= 120 rows at 4K) for Windows 2s TDR safety
      const uint32_t capByPx = static_cast<uint32_t>(std::max<VkDeviceSize>(32ull, 460'000ull / std::max<VkDeviceSize>(1ull, cfg.width)));
      maxBandRows = std::min(maxBandRows, std::clamp(capByPx, 32u, 120u));
    } else {
      // Keep adaptive band <= ~1.4M pixels (~30 MB VRAM & < 400 ms per submit for TDR safety at 4K..32K)
      const uint32_t capByPx = static_cast<uint32_t>(std::max<VkDeviceSize>(32ull, 1'400'000ull / std::max<VkDeviceSize>(1ull, cfg.width)));
      maxBandRows = std::min(maxBandRows, std::clamp(capByPx, 32u, 360u));
    }
  } else if (!cfg.pathTrace && cfg.ssaa >= 16u) {
    // Prevent Windows 2s TDR timeout on ultra-heavy 256-spp (16x16) reference dispatches at 4K+
    maxBandRows = std::min(maxBandRows, 48u);
  } else if (!cfg.pathTrace && cfg.ssaa >= 8u) {
    // Prevent Windows 2s TDR timeout on heavy 64-spp (8x8) dispatches at 4K+
    maxBandRows = std::min(maxBandRows, 180u);
  }
  if (enableSmaa) {
    // Keep SMAA band buffers (24 B/px + 16 B/px depth) <= ~120 MB VRAM even at 16K/32K
    const VkDeviceSize bytesPerRow = VkDeviceSize(cfg.width) * 40ull;
    const uint32_t capByVram = static_cast<uint32_t>(std::max<VkDeviceSize>(64ull, (120ull * 1024ull * 1024ull) / std::max<VkDeviceSize>(1ull, bytesPerRow)));
    maxBandRows = std::min(maxBandRows, std::clamp(capByVram, 64u, 1080u));
  }
  const uint32_t bandCapacityRows = std::min<uint32_t>(cfg.height, maxBandRows);
  const VkDeviceSize maxBandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 4ull;
  const VkDeviceSize entityDepthBytes =
      (enableEntityPass || enableAdaptiveAa || enableSmaa) ? (VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 16ull) : 64ull;
  const VkDeviceSize adaptAccumBytes =
      enableAdaptiveAa ? (VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 16ull) : 64ull;
  const VkDeviceSize adaptQueueBytes =
      enableAdaptiveAa ? (16ull + 2ull * VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 4ull) : 64ull;
  if (!ctx.createBuffer(sizeof(FrameUniforms),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.uniformBuffer, outError) ||
      !ctx.createBuffer(maxBandBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                        ctx.outPixelBuffer, outError) ||
      !ctx.createBuffer(entityDepthBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                        ctx.entityDepthBuffer, outError) ||
      !ctx.createBuffer(adaptAccumBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                        ctx.adaptAccumBuffer, outError) ||
      !ctx.createBuffer(adaptQueueBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                        ctx.adaptQueueBuffer, outError) ||
      !ctx.createBuffer(maxBandBytes,
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.readbackBuffer, outError)) {
    return false;
  }
  if (enableAdaptiveAa) {
    if (!ctx.createBuffer(32ull,
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                          VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                          ctx.adaptIndirectBuffer, outError) ||
        !ctx.createBuffer(16ull,
                          VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VMA_MEMORY_USAGE_AUTO,
                          VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                          ctx.adaptStatsReadback, outError)) {
      return false;
    }
  }
  if (enableSmaa) {
    const VkDeviceSize smaaPx = VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows);
    if (!ctx.createBuffer(smaaPx * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.smaaSrcBuffer, outError) ||
        !ctx.createBuffer(smaaPx * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.smaaEdgeBuffer, outError) ||
        !ctx.createBuffer(smaaPx * 16ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.smaaWeightBuffer, outError)) {
      return false;
    }
  }

  bool useOidn = false;
#if defined(TUFF_ENABLE_OIDN)
  OidnSession oidn;
  if (cfg.pathTrace && cfg.ptDenoise && cfg.ptDenoiserMode == 0u) {
    std::string oidnErr;
    if (oidn.init(cfg.width, cfg.height, oidnErr)) {
      useOidn = true;
      std::printf("[PathTrace] Neural denoiser ready: %s (%ux%u full-frame HDR+Albedo+Normal)\n",
                  oidn.deviceLabel.c_str(), cfg.width, cfg.height);
    } else {
      std::printf("[PathTrace] Warning: %s -- falling back to SVGF A-Trous denoiser.\n", oidnErr.c_str());
    }
  }
#endif

  const bool wantDumpAovs = cfg.pathTrace && !cfg.dumpAovsPrefix.empty();
  const bool needAovReadback = useOidn || wantDumpAovs;

  if (cfg.pathTrace) {
    const VkDeviceSize vec4BandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 16ull;
    const VkBufferUsageFlags srcStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                          (needAovReadback ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0u);
    if (!ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptDiffA, outError) ||
        !ctx.createBuffer(vec4BandBytes, srcStorage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptDiffB, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptSpecEmiss, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptSpecB, outError) ||
        !ctx.createBuffer(vec4BandBytes, srcStorage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptGbufAlbedo, outError) ||
        !ctx.createBuffer(vec4BandBytes, srcStorage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptGbufNormDepth, outError)) {
      return false;
    }
    if (needAovReadback) {
      if (!ctx.createBuffer(vec4BandBytes * 3ull,
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VMA_MEMORY_USAGE_AUTO,
                            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                            ctx.ptOidnReadback, outError)) {
        return false;
      }
    }
    if (!ctx.createPathTracePipelines(cfg.shaderDir, outError)) {
      return false;
    }
  } else {
    if (!ctx.createComputePipeline(cfg.shaderDir, outError)) {
      return false;
    }
    if (enableAdaptiveAa) {
      if (!ctx.createAdaptiveClassifyPipeline(cfg.shaderDir, outError)) {
        return false;
      }
    }
    if (enableSmaa) {
      if (!ctx.createSmaaPipeline(cfg.shaderDir, outError)) {
        return false;
      }
    }
    if (enableEntityPass) {
      if (!ctx.createEntityResourcesAndPipelines(*entityScene, cfg.width, bandCapacityRows, cfg.shaderDir, outError)) {
        return false;
      }
      entityScene->clearCpuData();
    }
  }

  const auto uploadEnd = std::chrono::steady_clock::now();
  outStats.uploadMs = std::chrono::duration<double, std::milli>(uploadEnd - uploadStart).count();
  outStats.vramUsedMB = ctx.queryDeviceLocalUsedMB();

  const uint32_t pcFlags =
      (cfg.enableSunShadow ? 1u : 0u) |
      (hasBrickLights ? 2u : 0u) |
      (cfg.volumetricTranslucent ? 4u : 0u);
  const uint32_t clampedSsaa = (cfg.ssaa >= 16u) ? 16u
                               : ((cfg.ssaa >= 8u) ? 8u : ((cfg.ssaa >= 4u) ? 4u : ((cfg.ssaa == 2u) ? 2u : 1u)));

  const uint32_t groupsX = (cfg.width + 7u) / 8u;

  for (size_t vi = 0; vi < views.size(); ++vi) {
    const SnapshotView& view = views[vi];

    const float clampedPitch = std::clamp(view.camera.pitch, -1.569f, 1.569f);
    const float cy = std::cos(view.camera.yaw);
    const float sy = std::sin(view.camera.yaw);
    const float cp = std::cos(clampedPitch);
    const float sp = std::sin(clampedPitch);
    const glm::vec3 fwd = glm::normalize(glm::vec3(cy * cp, sp, sy * cp));
    const glm::vec3 right = glm::normalize(glm::cross(fwd, glm::vec3(0.0f, 1.0f, 0.0f)));
    const glm::vec3 up = glm::cross(right, fwd);
    const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), fwd, glm::vec3(0.0f, 1.0f, 0.0f));

    const float aspect = static_cast<float>(cfg.width) / static_cast<float>(cfg.height);
    const float nearPlane = 0.1f;
    const float farPlane = std::max(view.renderDistanceBlocks * 2.5f, 8192.0f);
    glm::mat4 proj(0.0f);
    if (view.orthographic) {
      const float halfH = std::max(1.0f, view.orthoHalfHeight);
      const float halfW = halfH * aspect;
      proj[0][0] = 1.0f / halfW;
      proj[1][1] = -1.0f / halfH; // Vulkan Y-down clip space
      proj[2][2] = 1.0f / (farPlane - nearPlane);
      proj[3][2] = farPlane / (farPlane - nearPlane);
      proj[3][3] = 1.0f;
    } else {
      const float focalLen = 1.0f / std::tan(glm::radians(view.fovDeg) * 0.5f);
      proj[0][0] = focalLen / aspect;
      proj[1][1] = -focalLen; // Vulkan Y-down clip space
      proj[2][2] = nearPlane / (farPlane - nearPlane);
      proj[2][3] = -1.0f;
      proj[3][2] = (farPlane * nearPlane) / (farPlane - nearPlane);
    }
    const glm::mat4 viewProj = proj * viewMat;
    const glm::mat4 invViewProj = glm::inverse(viewProj);

    FrameUniforms ubo{};
    std::memcpy(ubo.viewProj, &viewProj[0][0], sizeof(ubo.viewProj));
    std::memcpy(ubo.invViewProj, &invViewProj[0][0], sizeof(ubo.invViewProj));
    if (view.orthographic) {
      ubo.frustumPlanes[0][0] = fwd.x;
      ubo.frustumPlanes[0][1] = fwd.y;
      ubo.frustumPlanes[0][2] = fwd.z;
      ubo.frustumPlanes[0][3] = 0.0f;
      ubo.frustumPlanes[1][0] = right.x;
      ubo.frustumPlanes[1][1] = right.y;
      ubo.frustumPlanes[1][2] = right.z;
      ubo.frustumPlanes[1][3] = 0.0f;
      ubo.frustumPlanes[2][0] = up.x;
      ubo.frustumPlanes[2][1] = up.y;
      ubo.frustumPlanes[2][2] = up.z;
      ubo.frustumPlanes[2][3] = 0.0f;
      ubo.lodParams[0] = std::max(1.0f, view.orthoHalfHeight);
      ubo.lodParams[1] = aspect;
    } else {
      extractFrustumPlanes(viewProj, ubo.frustumPlanes);
    }

    const int32_t camSecX = static_cast<int32_t>(std::floor(view.camera.x / 16.0));
    const int32_t camSecY = static_cast<int32_t>(std::floor(view.camera.y / 16.0));
    const int32_t camSecZ = static_cast<int32_t>(std::floor(view.camera.z / 16.0));
    ubo.camSec[0] = camSecX;
    ubo.camSec[1] = camSecY;
    ubo.camSec[2] = camSecZ;
    ubo.camSec[3] = 0;

    ubo.camFract[0] = static_cast<float>(view.camera.x - static_cast<double>(camSecX) * 16.0);
    ubo.camFract[1] = static_cast<float>(view.camera.y - static_cast<double>(camSecY) * 16.0);
    ubo.camFract[2] = static_cast<float>(view.camera.z - static_cast<double>(camSecZ) * 16.0);
    ubo.camFract[3] = view.renderDistanceBlocks;

    glm::vec3 sunDir{}, horizonFog{}, zenith{};
    computeSkyAndFogColors(cfg.timeOfDay, sunDir, horizonFog, zenith);
    if (cfg.customSun) {
      const float az = glm::radians(cfg.sunAzimuthDeg);
      const float el = glm::radians(cfg.sunElevationDeg);
      sunDir = glm::normalize(glm::vec3(std::cos(az) * std::cos(el), std::sin(el), std::sin(az) * std::cos(el)));
    }
    const float fogStart = std::max(16.0f, view.renderDistanceBlocks * 0.72f);
    const float fogEnd = std::max(fogStart + 16.0f, view.renderDistanceBlocks * 0.98f);

    ubo.fogColor[0] = horizonFog.r;
    ubo.fogColor[1] = horizonFog.g;
    ubo.fogColor[2] = horizonFog.b;
    ubo.fogColor[3] = fogStart;
    ubo.skyZenith[0] = zenith.r;
    ubo.skyZenith[1] = zenith.g;
    ubo.skyZenith[2] = zenith.b;
    ubo.skyZenith[3] = fogEnd;
    ubo.sunDir[0] = sunDir.x;
    ubo.sunDir[1] = sunDir.y;
    ubo.sunDir[2] = sunDir.z;
    ubo.sunDir[3] = cfg.timeOfDay;
    ubo.sliceBounds[0] = static_cast<float>(cfg.slice.minY);
    ubo.sliceBounds[1] = static_cast<float>(cfg.slice.maxY);
    ubo.sliceBounds[2] = cfg.slice.enabled ? 1.0f : 0.0f;
    ubo.lodParams[2] = cfg.ptExposure;
    ubo.lodParams[3] = 0.022f; // soft sun angular radius (~1.26 deg)
    ubo.maxDrawsPerPass[0] = emissiveGrid.macroDimX;
    ubo.maxDrawsPerPass[1] = emissiveGrid.macroDimY;
    ubo.maxDrawsPerPass[2] = emissiveGrid.macroDimZ;
    ubo.maxDrawsPerPass[3] = emissiveGrid.macroShift;
    ubo.maxMeshletsPerBin[0] = gpuEmissiveLightCount;
    uint32_t powerBits = 0u;
    std::memcpy(&powerBits, &emissiveGrid.totalGlobalPower, sizeof(powerBits));
    ubo.maxMeshletsPerBin[1] = powerBits;
    const float subRatio = (gpuEmissiveLightCount > 0u)
                               ? std::max(1.0f, static_cast<float>(emissiveGrid.rawFoundCount) /
                                                    static_cast<float>(gpuEmissiveLightCount))
                               : 1.0f;
    uint32_t subRatioBits = 0u;
    std::memcpy(&subRatioBits, &subRatio, sizeof(subRatioBits));
    ubo.maxMeshletsPerBin[2] = subRatioBits;
    ubo.maxCustomDraws[0] = coarseGrid.dimX;
    ubo.maxCustomDraws[1] = coarseGrid.dimY;
    ubo.maxCustomDraws[2] = coarseGrid.dimZ;
    ubo.maxCustomDraws[3] = 0u;

    std::memcpy(ctx.uniformBuffer.info.pMappedData, &ubo, sizeof(ubo));
    vmaFlushAllocation(ctx.allocator, ctx.uniformBuffer.allocation, 0, sizeof(ubo));

    // Tile vertically into bounded-VRAM bands and stream directly to PNG
    StreamingImageWriter imgWriter;
    if (!imgWriter.begin(view.outputPath, cfg.width, cfg.height)) {
      outError = "Failed to initialize streaming PNG writer: " + view.outputPath.string();
      return false;
    }
    AovDumpWriters aovDumper;
    if (wantDumpAovs) {
      std::filesystem::path viewAovPrefix = cfg.dumpAovsPrefix;
      if (views.size() > 1u && !view.label.empty()) {
        std::wstring ws = viewAovPrefix.wstring();
        ws.push_back(L'_');
        for (char ch : view.label) ws.push_back(static_cast<wchar_t>(ch));
        viewAovPrefix = std::filesystem::path(ws);
      }
      if (!aovDumper.begin(viewAovPrefix, cfg.width, cfg.height, bandCapacityRows, outError)) {
        return false;
      }
    }

    const uint32_t viewFlags = pcFlags | (view.orthographic ? 8u : 0u);
    double gpuMs = 0.0;
    double saveMs = 0.0;
    uint64_t adaptTotalEdgePx = 0;
    uint64_t adaptTotalTier2Px = 0;
    for (uint32_t yOff = 0u; yOff < cfg.height; yOff += maxBandRows) {
      const uint32_t bandRows = std::min<uint32_t>(maxBandRows, cfg.height - yOff);
      const uint32_t bandGroupsY = (bandRows + 7u) / 8u;
      const VkDeviceSize bandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandRows) * 4ull;

      if (cfg.pathTrace) {
        const uint32_t totalSpp = std::max(1u, cfg.ptSpp);
        const VkDeviceSize bandPx = VkDeviceSize(cfg.width) * VkDeviceSize(bandRows);
        const uint32_t sppPerSubmit = (bandPx > 5'000'000ull) ? 1u : ((bandPx > 2'400'000ull) ? 2u : 4u);
        const uint32_t ptFlags = (view.orthographic ? 1u : 0u) | (cfg.slice.enabled ? 2u : 0u);
        const uint32_t totalBands = (cfg.height + maxBandRows - 1u) / maxBandRows;
        const uint32_t bandIndex = yOff / maxBandRows + 1u;

        // Progressive multi-submit Monte Carlo accumulation (never triggers Windows 2s TDR!)
        for (uint32_t sStart = 0u; sStart < totalSpp; sStart += sppPerSubmit) {
          const uint32_t sCnt = std::min(sppPerSubmit, totalSpp - sStart);
          const PathTracePushConstants ptPc{
              rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
              cfg.width, cfg.height, yOff, bandRows,
              sStart, sCnt, std::clamp(cfg.ptBounces, 1u, 8u), ptFlags,
          };
          if (!ctx.beginCmd(outError)) return false;
          vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, 2);
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ptPc), &ptPc);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);
          if (!ctx.submitAndWait(outError)) return false;
          uint64_t ts[2]{};
          if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
          }
        }

        // SVGF Variance-Guided Denoiser (Pre-pass firefly rejection + 5-pass Diffuse + 3-pass Specular) + ACES Filmic Resolve
        if (!ctx.beginCmd(outError)) return false;
        vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, 2);
        vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
        vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.ptResolvePipeline);

        const float invSpp = 1.0f / static_cast<float>(totalSpp);
        auto dispatchResolve = [&](VkDescriptorSet dset, VkBuffer writtenBuf, uint32_t mode, uint32_t step, uint32_t flags) {
          const PathTraceResolvePC rPc{cfg.width, bandRows, mode, step, invSpp, cfg.ptExposure, flags, 0u};
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.ptResolvePipelineLayout, 0, 1, &dset, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.ptResolvePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rPc), &rPc);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
          if (writtenBuf != VK_NULL_HANDLE) {
            cmdBufferBarrier(ctx.cmd, writtenBuf,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          }
        };

        if (useOidn) {
#if defined(TUFF_ENABLE_OIDN)
          // Export pure linear HDR beauty -> ptDiffB (Mode 3) and read back beauty + albedo + normal/depth
          dispatchResolve(ctx.ptResolveSetA2B, VK_NULL_HANDLE, 3u, 1u, 0u);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);

          const VkDeviceSize bandVec4Bytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandRows) * 16ull;
          cmdBufferBarrier(ctx.cmd, ctx.ptDiffB.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.ptGbufAlbedo.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.ptGbufNormDepth.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

          const VkBufferCopy c0{0, 0, bandVec4Bytes};
          const VkBufferCopy c1{0, bandVec4Bytes, bandVec4Bytes};
          const VkBufferCopy c2{0, bandVec4Bytes * 2ull, bandVec4Bytes};
          vkCmdCopyBuffer(ctx.cmd, ctx.ptDiffB.buffer, ctx.ptOidnReadback.buffer, 1, &c0);
          vkCmdCopyBuffer(ctx.cmd, ctx.ptGbufAlbedo.buffer, ctx.ptOidnReadback.buffer, 1, &c1);
          vkCmdCopyBuffer(ctx.cmd, ctx.ptGbufNormDepth.buffer, ctx.ptOidnReadback.buffer, 1, &c2);
          cmdBufferBarrier(ctx.cmd, ctx.ptOidnReadback.buffer,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
          if (!ctx.submitAndWait(outError)) return false;

          uint64_t ts[2]{};
          if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
          }

          vmaInvalidateAllocation(ctx.allocator, ctx.ptOidnReadback.allocation, 0, bandVec4Bytes * 3ull);
          const float* srcBase = static_cast<const float*>(ctx.ptOidnReadback.info.pMappedData);
          const size_t bandPxCount = size_t(cfg.width) * size_t(bandRows);
          const float* srcCol = srcBase;
          const float* srcAlb = srcBase + bandPxCount * 4u;
          const float* srcNrm = srcBase + bandPxCount * 8u;
          const size_t dstBasePx = size_t(yOff) * size_t(cfg.width);
          uint16_t* dstCol = oidn.colorPtr + dstBasePx * 3u;
          uint16_t* dstAlb = oidn.albedoPtr + dstBasePx * 3u;
          uint16_t* dstNrm = oidn.normalPtr + dstBasePx * 3u;

          // Multi-threaded pack vec4 -> FP16 half3 directly into OIDN HOST buffers
          const unsigned int nThreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
          const uint32_t activeThreads = std::min<uint32_t>(nThreads, bandRows);
          std::vector<std::thread> packWorkers;
          packWorkers.reserve(activeThreads);
          for (uint32_t ti = 0u; ti < activeThreads; ++ti) {
            const size_t i0 = (bandPxCount * ti) / activeThreads;
            const size_t i1 = (bandPxCount * (ti + 1u)) / activeThreads;
            packWorkers.emplace_back([&, i0, i1]() {
              for (size_t i = i0; i < i1; ++i) {
                const float* c4 = srcCol + i * 4u;
                dstCol[i * 3u + 0u] = floatToHalf(c4[0]);
                dstCol[i * 3u + 1u] = floatToHalf(c4[1]);
                dstCol[i * 3u + 2u] = floatToHalf(c4[2]);

                const float* a4 = srcAlb + i * 4u;
                const float aCnt = std::abs(a4[3]);
                if (aCnt > 0.5f) {
                  const float invA = 1.0f / aCnt;
                  dstAlb[i * 3u + 0u] = floatToHalf(std::clamp(a4[0] * invA, 0.0f, 1.0f));
                  dstAlb[i * 3u + 1u] = floatToHalf(std::clamp(a4[1] * invA, 0.0f, 1.0f));
                  dstAlb[i * 3u + 2u] = floatToHalf(std::clamp(a4[2] * invA, 0.0f, 1.0f));
                } else {
                  dstAlb[i * 3u + 0u] = floatToHalf(std::clamp(a4[0], 0.0f, 1.0f));
                  dstAlb[i * 3u + 1u] = floatToHalf(std::clamp(a4[1], 0.0f, 1.0f));
                  dstAlb[i * 3u + 2u] = floatToHalf(std::clamp(a4[2], 0.0f, 1.0f));
                }

                const float* n4 = srcNrm + i * 4u;
                const float nLen2 = n4[0] * n4[0] + n4[1] * n4[1] + n4[2] * n4[2];
                if (nLen2 > 1e-8f) {
                  const float invN = 1.0f / std::sqrt(nLen2);
                  dstNrm[i * 3u + 0u] = floatToHalf(n4[0] * invN);
                  dstNrm[i * 3u + 1u] = floatToHalf(n4[1] * invN);
                  dstNrm[i * 3u + 2u] = floatToHalf(n4[2] * invN);
                } else {
                  dstNrm[i * 3u + 0u] = 0u;
                  dstNrm[i * 3u + 1u] = 0u;
                  dstNrm[i * 3u + 2u] = 0u;
                }
              }
            });
          }
          for (auto& w : packWorkers) w.join();

          if (aovDumper.active) {
            const auto aovT0 = std::chrono::steady_clock::now();
            const float worldCenterDist = std::max(64.0f, view.renderDistanceBlocks * 0.28f);
            const float dNear = std::max(1.0f, worldCenterDist * 0.35f);
            const float dFar = std::max(dNear + 128.0f, worldCenterDist * 1.45f);
            if (!aovDumper.writeBand(srcCol, srcAlb, srcNrm, bandRows, cfg.ptExposure, dNear, dFar, outError)) {
              return false;
            }
            saveMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - aovT0).count();
          }

          if (totalBands > 4u && (bandIndex == 1u || bandIndex == totalBands || (bandIndex % 4u) == 0u)) {
            std::printf("[PathTrace] Band %u/%u (rows %u..%u) elapsed GPU %.1f s\n",
                        bandIndex, totalBands, yOff, yOff + bandRows - 1u, gpuMs * 1e-3);
            std::fflush(stdout);
          }
          continue;
#endif
        }

        if (cfg.ptDenoise) {
          // 1. Diffuse channel: Pre-pass (A->B) + 5 variance-guided A-Trous passes (1,2,4,8,16 -> lands back in A!)
          dispatchResolve(ctx.ptResolveSetA2B, ctx.ptDiffB.buffer, 2u, 1u, 0u);
          const uint32_t diffSteps[5] = {1u, 2u, 4u, 8u, 16u};
          for (int pass = 0; pass < 5; ++pass) {
            const bool bToA = (pass % 2 == 0);
            dispatchResolve(bToA ? ctx.ptResolveSetB2A : ctx.ptResolveSetA2B,
                            bToA ? ctx.ptDiffA.buffer : ctx.ptDiffB.buffer,
                            0u, diffSteps[pass], 0u);
          }
          // 2. Specular/Glass channel: Pre-pass (A->B) + 1 tight RGB-aware A-Trous pass (B->A)
          dispatchResolve(ctx.ptResolveSpecA2B, ctx.ptSpecB.buffer, 2u, 1u, 1u);
          dispatchResolve(ctx.ptResolveSpecB2A, ctx.ptSpecEmiss.buffer, 0u, 1u, 1u);
        }

        // 3. Final ACES Filmic recombine (reads ptDiffA + ptSpecEmiss -> outPixelBuffer)
        dispatchResolve(ctx.ptResolveSetA2B, VK_NULL_HANDLE, 1u, 1u, cfg.ptDenoise ? 0u : 2u);
        vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);

        cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy copyRegion{0, 0, bandBytes};
        vkCmdCopyBuffer(ctx.cmd, ctx.outPixelBuffer.buffer, ctx.readbackBuffer.buffer, 1, &copyRegion);
        cmdBufferBarrier(ctx.cmd, ctx.readbackBuffer.buffer,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        if (!ctx.submitAndWait(outError)) return false;
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
          gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
        }
        if (totalBands > 4u && (bandIndex == 1u || bandIndex == totalBands || (bandIndex % 4u) == 0u)) {
          std::printf("[PathTrace] Band %u/%u (rows %u..%u) elapsed GPU %.1f s\n",
                      bandIndex, totalBands, yOff, yOff + bandRows - 1u, gpuMs * 1e-3);
          std::fflush(stdout);
        }
      } else {
        if (!ctx.beginCmd(outError)) {
          return false;
        }
        vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, 2);

        if (enableAdaptiveAa) {
          // Reset adaptHeader[0..3] = 0 for this band
          vkCmdFillBuffer(ctx.cmd, ctx.adaptQueueBuffer.buffer, 0, 16, 0u);
          cmdBufferBarrier(ctx.cmd, ctx.adaptQueueBuffer.buffer,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);

          // Pass 1: Base 4 spp progressive raymarch + intra-pixel perceptual/geometric metrics
          const SnapshotPushConstants pcPass1{
              rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
              1024u,
              viewFlags | 16u | 32u,
              cfg.width,
              cfg.height,
              clampedSsaa,
              yOff,
          };
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcPass1), &pcPass1);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);

          cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.entityDepthBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.adaptAccumBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

          // Pass 2a: Classify (intra-pixel + 3x3 neighborhood) & stream-compact active edge pixels
          const AdaptiveClassifyPC cpc0{cfg.width, bandRows, 0u, 0.035f};
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.adaptClassifyPipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.adaptClassifyPipelineLayout,
                                  0, 1, &ctx.adaptClassifySet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.adaptClassifyPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cpc0), &cpc0);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);

          cmdBufferBarrier(ctx.cmd, ctx.adaptQueueBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

          // Write DispatchIndirect args (1 thread)
          const AdaptiveClassifyPC cpc1{cfg.width, bandRows, 1u, 0.035f};
          vkCmdPushConstants(ctx.cmd, ctx.adaptClassifyPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cpc1), &cpc1);
          vkCmdDispatch(ctx.cmd, 1u, 1u, 1u);

          cmdBufferBarrier(ctx.cmd, ctx.adaptQueueBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.adaptIndirectBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.entityDepthBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

          // Pass 2b: Tier-1 compacted progressive refinement (4->16 or 16->64 spp) + Tier-2 compaction
          const SnapshotPushConstants pcPass2{
              rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
              1024u,
              viewFlags | 16u | 64u,
              cfg.width,
              cfg.height,
              clampedSsaa,
              yOff,
          };
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcPass2), &pcPass2);
          vkCmdDispatchIndirect(ctx.cmd, ctx.adaptIndirectBuffer.buffer, 0);

          if (clampedSsaa >= 8u) {
            // Pass 2c: Write Tier-2 DispatchIndirect args (1 thread) & run Tier-2 compacted queue (16->64 or 64->256 spp)
            // Zero 16-vs-64 warp divergence -> 100% SIMD occupancy!
            cmdBufferBarrier(ctx.cmd, ctx.adaptQueueBuffer.buffer,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            cmdBufferBarrier(ctx.cmd, ctx.adaptAccumBuffer.buffer,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
            cmdBufferBarrier(ctx.cmd, ctx.entityDepthBuffer.buffer,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);

            const AdaptiveClassifyPC cpc2{cfg.width, bandRows, 2u, 0.035f};
            vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.adaptClassifyPipeline);
            vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.adaptClassifyPipelineLayout,
                                    0, 1, &ctx.adaptClassifySet, 0, nullptr);
            vkCmdPushConstants(ctx.cmd, ctx.adaptClassifyPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cpc2), &cpc2);
            vkCmdDispatch(ctx.cmd, 1u, 1u, 1u);

            cmdBufferBarrier(ctx.cmd, ctx.adaptQueueBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.adaptIndirectBuffer.buffer,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);

            const SnapshotPushConstants pcPass3{
                rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
                rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
                1024u,
                viewFlags | 16u | 128u,
                cfg.width,
                cfg.height,
                clampedSsaa,
                yOff,
            };
            vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
            vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
            vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pcPass3), &pcPass3);
            vkCmdDispatchIndirect(ctx.cmd, ctx.adaptIndirectBuffer.buffer, 16);
          }

          // Copy 16-byte telemetry header (edgeCount, tier2Count) to host readback
          cmdBufferBarrier(ctx.cmd, ctx.adaptQueueBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
          const VkBufferCopy hdrCopy{0, 0, 16};
          vkCmdCopyBuffer(ctx.cmd, ctx.adaptQueueBuffer.buffer, ctx.adaptStatsReadback.buffer, 1, &hdrCopy);
          cmdBufferBarrier(ctx.cmd, ctx.adaptStatsReadback.buffer,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        } else {
          const SnapshotPushConstants pc{
              rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
              1024u,
              viewFlags | ((enableEntityPass || enableSmaa) ? 16u : 0u),
              cfg.width,
              cfg.height,
              clampedSsaa,
              yOff,
          };
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
        }

        if (enableSmaa) {
          // 3-pass Depth+Color guided analytical SMAA on DDA outPixelBuffer (before 8x MSAA entity overlay!)
          cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.entityDepthBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);

          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.smaaPipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.smaaPipelineLayout, 0, 1, &ctx.smaaSet, 0, nullptr);

          const SmaaPC spc0{cfg.width, bandRows, 0u, 0.08f};
          vkCmdPushConstants(ctx.cmd, ctx.smaaPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(spc0), &spc0);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);

          cmdBufferBarrier(ctx.cmd, ctx.smaaSrcBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.smaaEdgeBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);

          const SmaaPC spc1{cfg.width, bandRows, 1u, 0.08f};
          vkCmdPushConstants(ctx.cmd, ctx.smaaPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(spc1), &spc1);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);

          cmdBufferBarrier(ctx.cmd, ctx.smaaWeightBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);

          const SmaaPC spc2{cfg.width, bandRows, 2u, 0.08f};
          vkCmdPushConstants(ctx.cmd, ctx.smaaPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(spc2), &spc2);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
        }

        if (enableEntityPass) {
          // Hardware-instanced Vulkan 1.3 entity rasterization composited via Reverse-Z voxel depth + glass overlay
          cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          cmdBufferBarrier(ctx.cmd, ctx.entityDepthBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          cmdImageBarrier(ctx.cmd, ctx.entityColorMsaa.image,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          1, 1, VK_IMAGE_ASPECT_COLOR_BIT);
          cmdImageBarrier(ctx.cmd, ctx.entityDepthMsaa.image,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                          1, 1, VK_IMAGE_ASPECT_DEPTH_BIT);
          cmdImageBarrier(ctx.cmd, ctx.entityResolveImg.image,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          1, 1, VK_IMAGE_ASPECT_COLOR_BIT);

          VkRenderingAttachmentInfo colorAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
          colorAtt.imageView = ctx.entityColorMsaa.view;
          colorAtt.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
          colorAtt.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
          colorAtt.resolveImageView = ctx.entityResolveImg.view;
          colorAtt.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
          colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
          colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

          VkRenderingAttachmentInfo depthAtt{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
          depthAtt.imageView = ctx.entityDepthMsaa.view;
          depthAtt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
          depthAtt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
          depthAtt.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

          VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
          ri.renderArea = {{0, 0}, {cfg.width, bandRows}};
          ri.layerCount = 1;
          ri.colorAttachmentCount = 1;
          ri.pColorAttachments = &colorAtt;
          ri.pDepthAttachment = &depthAtt;
          vkCmdBeginRendering(ctx.cmd, &ri);

          const VkViewport vp{0.0f, 0.0f, static_cast<float>(cfg.width), static_cast<float>(bandRows), 0.0f, 1.0f};
          const VkRect2D sc{{0, 0}, {cfg.width, bandRows}};
          vkCmdSetViewport(ctx.cmd, 0, 1, &vp);
          vkCmdSetScissor(ctx.cmd, 0, 1, &sc);

          // 1) Seed 4x MSAA color + Reverse-Z opaque depth from voxel DDA pass
          const EntitySeedPC seedPc{cfg.width, bandRows};
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entitySeedPipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entitySeedPipelineLayout, 0, 1, &ctx.entitySeedSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.entitySeedPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(seedPc), &seedPc);
          vkCmdDraw(ctx.cmd, 3u, 1u, 0u, 0u);

          // 2) Hardware-instanced draw of every entity mesh template batch
          const float bandScaleY = static_cast<float>(cfg.height) / static_cast<float>(bandRows);
          const float bandBiasY =
              static_cast<float>(static_cast<int64_t>(cfg.height) - 2ll * static_cast<int64_t>(yOff) - static_cast<int64_t>(bandRows)) /
              static_cast<float>(bandRows);
          const EntityDrawPC drawPc{
              {static_cast<float>(entityScene->originX - view.camera.x),
               static_cast<float>(entityScene->originY - view.camera.y),
               static_cast<float>(entityScene->originZ - view.camera.z)},
              cfg.width,
              bandScaleY,
              bandBiasY,
              bandRows,
              viewFlags,
          };
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entityDrawPipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, ctx.entityDrawPipelineLayout, 0, 1, &ctx.entityDrawSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.entityDrawPipelineLayout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(drawPc), &drawPc);
          const VkDeviceSize vOff = 0;
          vkCmdBindVertexBuffers(ctx.cmd, 0, 1, &ctx.entityVertexBuffer.buffer, &vOff);
          vkCmdBindIndexBuffer(ctx.cmd, ctx.entityIndexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);
          if (ctx.hasMultiDrawIndirect) {
            // Single Multi-Draw Indirect (MDI) draw call covering ALL entity templates & instances!
            vkCmdDrawIndexedIndirect(ctx.cmd, ctx.entityIndirectBuffer.buffer, 0,
                                     static_cast<uint32_t>(entityScene->batches.size()),
                                     sizeof(VkDrawIndexedIndirectCommand));
          } else {
            for (const auto& batch : entityScene->batches) {
              const auto& tpl = entityScene->templates[batch.templateId];
              vkCmdDrawIndexed(ctx.cmd, tpl.indexCount, batch.instanceCount,
                               tpl.indexOffset, static_cast<int32_t>(tpl.vertexOffset),
                               batch.firstInstance);
            }
          }

          vkCmdEndRendering(ctx.cmd);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, ctx.queryPool, 1);

          cmdImageBarrier(ctx.cmd, ctx.entityResolveImg.image,
                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                          1, 1, VK_IMAGE_ASPECT_COLOR_BIT);
          VkBufferImageCopy imgToBuf{};
          imgToBuf.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
          imgToBuf.imageSubresource.layerCount = 1;
          imgToBuf.imageExtent = {cfg.width, bandRows, 1};
          vkCmdCopyImageToBuffer(ctx.cmd, ctx.entityResolveImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 ctx.readbackBuffer.buffer, 1, &imgToBuf);
          cmdBufferBarrier(ctx.cmd, ctx.readbackBuffer.buffer,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        } else {
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);

          cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
          const VkBufferCopy copyRegion{0, 0, bandBytes};
          vkCmdCopyBuffer(ctx.cmd, ctx.outPixelBuffer.buffer, ctx.readbackBuffer.buffer, 1, &copyRegion);
          cmdBufferBarrier(ctx.cmd, ctx.readbackBuffer.buffer,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        }

        if (!ctx.submitAndWait(outError)) {
          return false;
        }
        if (enableAdaptiveAa) {
          vmaInvalidateAllocation(ctx.allocator, ctx.adaptStatsReadback.allocation, 0, 16);
          const auto* hdr = static_cast<const uint32_t*>(ctx.adaptStatsReadback.info.pMappedData);
          adaptTotalEdgePx += hdr[0];
          adaptTotalTier2Px += hdr[1];
        }
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
          gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
        }
      }

      vmaInvalidateAllocation(ctx.allocator, ctx.readbackBuffer.allocation, 0, bandBytes);
      const auto saveStart = std::chrono::steady_clock::now();
      const bool bandOk = imgWriter.writeBandRgba(
          static_cast<const uint8_t*>(ctx.readbackBuffer.info.pMappedData), bandRows);
      const auto saveEnd = std::chrono::steady_clock::now();
      saveMs += std::chrono::duration<double, std::milli>(saveEnd - saveStart).count();
      if (!bandOk) {
        outError = "Failed to write snapshot PNG band: " + view.outputPath.string();
        return false;
      }
    }

    double oidnMs = 0.0;
    if (useOidn) {
#if defined(TUFF_ENABLE_OIDN)
      // Finalize pre-denoise AOV files before running OIDN in-place
      if (aovDumper.active) {
        const auto aovFinT0 = std::chrono::steady_clock::now();
        if (!aovDumper.finish(outError)) return false;
        saveMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - aovFinT0).count();
      }

      std::printf("[PathTrace] Running %s on %ux%u HDR+Albedo+Normal...\n",
                  oidn.deviceLabel.c_str(), cfg.width, cfg.height);
      std::fflush(stdout);
      if (!oidn.execute(oidnMs, outError)) {
        return false;
      }
      std::printf("[PathTrace] %s completed in %.2f ms\n", oidn.deviceLabel.c_str(), oidnMs);
      std::fflush(stdout);
      gpuMs += oidnMs;

      // Optional denoised linear HDR OpenEXR dump when --dump-aovs is enabled
      StreamingExrWriter denoisedExr;
      bool writeDenoisedExr = false;
      if (wantDumpAovs) {
        const std::wstring ws = aovDumper.basePrefix.wstring();
        writeDenoisedExr = denoisedExr.begin(
            std::filesystem::path(ws + L"_denoised_hdr.exr"), cfg.width, cfg.height,
            StreamingExrWriter::Mode::RgbHalf);
      }

      // Multi-threaded ACES Filmic tone mapping + sRGB gamma -> streaming PNG writer
      const uint32_t kChunkRows = 256u;
      std::vector<uint8_t> rgbaChunk(size_t(cfg.width) * size_t(std::min(kChunkRows, cfg.height)) * 4u);
      const unsigned int nThreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
      const float exposure = cfg.ptExposure;

      const auto tmStart = std::chrono::steady_clock::now();
      for (uint32_t yOff = 0u; yOff < cfg.height; yOff += kChunkRows) {
        const uint32_t rows = std::min(kChunkRows, cfg.height - yOff);
        const uint32_t activeThreads = std::min<uint32_t>(nThreads, rows);
        std::vector<std::thread> workers;
        workers.reserve(activeThreads);
        for (uint32_t ti = 0u; ti < activeThreads; ++ti) {
          const uint32_t r0 = (rows * ti) / activeThreads;
          const uint32_t r1 = (rows * (ti + 1u)) / activeThreads;
          workers.emplace_back([&, r0, r1]() {
            for (uint32_t r = r0; r < r1; ++r) {
              const uint16_t* srcRow = oidn.colorPtr + (size_t(yOff + r) * size_t(cfg.width)) * 3u;
              uint8_t* dstRow = rgbaChunk.data() + (size_t(r) * size_t(cfg.width)) * 4u;
              for (uint32_t x = 0u; x < cfg.width; ++x) {
                dstRow[x * 4u + 0u] = acesTonemapByte(halfToFloat(srcRow[x * 3u + 0u]), exposure);
                dstRow[x * 4u + 1u] = acesTonemapByte(halfToFloat(srcRow[x * 3u + 1u]), exposure);
                dstRow[x * 4u + 2u] = acesTonemapByte(halfToFloat(srcRow[x * 3u + 2u]), exposure);
                dstRow[x * 4u + 3u] = 255u;
              }
            }
          });
        }
        for (auto& w : workers) w.join();
        if (writeDenoisedExr) {
          const uint16_t* bandHalf3 = oidn.colorPtr + (size_t(yOff) * size_t(cfg.width)) * 3u;
          denoisedExr.writeBandRgbHalf3(bandHalf3, rows);
        }
        if (!imgWriter.writeBandRgba(rgbaChunk.data(), rows)) {
          outError = "Failed to write OIDN snapshot PNG band: " + view.outputPath.string();
          return false;
        }
      }
      if (writeDenoisedExr) {
        denoisedExr.finish();
      }
      saveMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tmStart).count();
#endif
    }

    const auto finStart = std::chrono::steady_clock::now();
    const bool finOk = imgWriter.finish();
    const auto finEnd = std::chrono::steady_clock::now();
    saveMs += std::chrono::duration<double, std::milli>(finEnd - finStart).count();
    if (!finOk) {
      outError = "Failed to finalize snapshot PNG: " + view.outputPath.string();
      return false;
    }

    outStats.totalGpuRenderMs += gpuMs;
    outStats.totalSaveMs += saveMs;

    const std::string tag = view.label.empty() ? ("View " + std::to_string(vi + 1)) : view.label;
    if (cfg.pathTrace) {
      const char* dnTag = useOidn ? ", OIDN+RIS" : (cfg.ptDenoise ? ", SVGF+RIS" : ", RIS");
      std::printf("[PathTrace] [%s] %ux%u (%u spp, %u bounces%s): GPU %.2f ms (OIDN %.2f ms), PNG save %.2f ms -> %s\n",
                  tag.c_str(), cfg.width, cfg.height, cfg.ptSpp, cfg.ptBounces,
                  dnTag, gpuMs, oidnMs, saveMs, view.outputPath.string().c_str());
    } else if (enableAdaptiveAa) {
      const double totalPx = std::max(1.0, static_cast<double>(cfg.width) * static_cast<double>(cfg.height));
      const uint64_t tier2Px = std::min(adaptTotalTier2Px, adaptTotalEdgePx);
      const uint64_t tier1Px = adaptTotalEdgePx - tier2Px;
      const uint64_t tier0Px = (static_cast<uint64_t>(cfg.width) * cfg.height > adaptTotalEdgePx)
                                   ? (static_cast<uint64_t>(cfg.width) * cfg.height - adaptTotalEdgePx)
                                   : 0ull;
      const bool ultraAdapt = (clampedSsaa >= 16u);
      const uint32_t t0Spp = ultraAdapt ? 16u : 4u;
      const uint32_t t1Spp = ultraAdapt ? 64u : 16u;
      const uint32_t t2Spp = ultraAdapt ? 256u : 64u;
      const double avgSpp = (static_cast<double>(tier0Px) * static_cast<double>(t0Spp) +
                             static_cast<double>(tier1Px) * static_cast<double>(t1Spp) +
                             static_cast<double>(tier2Px) * static_cast<double>(t2Spp)) / totalPx;
      std::printf("[AdaptiveSSAA] %u spp: %.1f%%, %u spp: %.1f%%, %u spp: %.1f%% (avg %.1f spp)\n",
                  t0Spp, 100.0 * static_cast<double>(tier0Px) / totalPx,
                  t1Spp, 100.0 * static_cast<double>(tier1Px) / totalPx,
                  t2Spp, 100.0 * static_cast<double>(tier2Px) / totalPx,
                  avgSpp);
      std::printf("[HeadlessSnapshot] [%s] %ux%u (Adaptive %u->%u spp): GPU %.2f ms, PNG save %.2f ms -> %s\n",
                  tag.c_str(), cfg.width, cfg.height, t0Spp, clampedSsaa * clampedSsaa,
                  gpuMs, saveMs, view.outputPath.string().c_str());
    } else {
      std::printf("[HeadlessSnapshot] [%s] %ux%u (%ux%u SSAA): GPU %.2f ms, PNG save %.2f ms -> %s\n",
                  tag.c_str(), cfg.width, cfg.height, clampedSsaa, clampedSsaa,
                  gpuMs, saveMs, view.outputPath.string().c_str());
    }
  }

  return true;
}

} // namespace tuff::vkc
