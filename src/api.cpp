#include "dda_renderer/api.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

#include "assets.hpp"
#include "cpu_snapshot.hpp"
#include "entity_mesher.hpp"
#include "headless_snapshot.hpp"
#include "model_baker.hpp"
#include "schematic_loader.hpp"
#include "streaming_litematic.hpp"
#include "vk_types.hpp"

namespace dda {
namespace {

using namespace tuff::vkc;

constexpr float kDegToRad = 0.01745329251994329577f;

double queryProcessRamMB() {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(),
                           reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                           sizeof(pmc))) {
    return static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
  }
  return 0.0;
}

double queryPeakProcessRamMB() {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(),
                           reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                           sizeof(pmc))) {
    return static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
  }
  return 0.0;
}

std::wstring lowerExt(const std::filesystem::path& p) {
  std::wstring ext = p.extension().wstring();
  for (wchar_t& ch : ext) {
    ch = static_cast<wchar_t>(std::towlower(ch));
  }
  return ext;
}

inline int32_t signExtend21(uint64_t v) {
  v &= 0x1FFFFFULL;
  if (v & 0x100000ULL) v |= ~0x1FFFFFULL;
  return static_cast<int32_t>(v);
}

void buildFullbrightLightmap(std::array<uint8_t, 16 * 16 * 4>& out) {
  for (int i = 0; i < 256; ++i) {
    out[static_cast<size_t>(i) * 4u + 0u] = 255u;
    out[static_cast<size_t>(i) * 4u + 1u] = 255u;
    out[static_cast<size_t>(i) * 4u + 2u] = 255u;
    out[static_cast<size_t>(i) * 4u + 3u] = 255u;
  }
}

void computeCameraBasis(const CameraPose& cam,
                        double& fx, double& fy, double& fz,
                        double& rx, double& ry, double& rz,
                        double& ux, double& uy, double& uz) {
  const float clampedPitch = std::clamp(cam.pitch, -1.569f, 1.569f);
  const double cy = std::cos(static_cast<double>(cam.yaw));
  const double sy = std::sin(static_cast<double>(cam.yaw));
  const double cp = std::cos(static_cast<double>(clampedPitch));
  const double sp = std::sin(static_cast<double>(clampedPitch));
  fx = cy * cp;
  fy = sp;
  fz = sy * cp;

  const double horiz = std::sqrt(fx * fx + fz * fz);
  rx = 0.0;
  ry = 0.0;
  rz = 1.0;
  if (horiz > 1e-6) {
    rx = -fz / horiz;
    rz = fx / horiz;
  }
  ux = ry * fz - rz * fy;
  uy = rz * fx - rx * fz;
  uz = rx * fy - ry * fx;
}

struct FramingBox {
  double x0, y0, z0;
  double x1, y1, z1;
};

CameraPose framePerspectiveOnBounds(
    const std::vector<FramingBox>& boxes,
    int32_t minX, int32_t minY, int32_t minZ,
    int32_t maxX, int32_t maxY, int32_t maxZ,
    float yawRad, float pitchRad, float fovDeg,
    uint32_t imgW, uint32_t imgH,
    double& outDist) {
  const double bx0 = static_cast<double>(minX);
  const double by0 = static_cast<double>(minY);
  const double bz0 = static_cast<double>(minZ);
  const double bx1 = static_cast<double>(maxX) + 1.0;
  const double by1 = static_cast<double>(maxY) + 1.0;
  const double bz1 = static_cast<double>(maxZ) + 1.0;
  const double cx = 0.5 * (bx0 + bx1);
  const double cy = 0.5 * (by0 + by1);
  const double cz = 0.5 * (bz0 + bz1);

  std::vector<FramingBox> fallback;
  const std::vector<FramingBox>& useBoxes = boxes.empty()
      ? (fallback.push_back({bx0, by0, bz0, bx1, by1, bz1}), fallback)
      : boxes;

  CameraPose cam{};
  cam.yaw = yawRad;
  cam.pitch = pitchRad;
  double fx = 0.0, fy = 0.0, fz = 0.0;
  double rx = 0.0, ry = 0.0, rz = 0.0;
  double ux = 0.0, uy = 0.0, uz = 0.0;
  computeCameraBasis(cam, fx, fy, fz, rx, ry, rz, ux, uy, uz);

  const double tanHalf = std::tan(static_cast<double>(fovDeg) * 0.5 * 0.01745329251994329577);
  const double aspect = static_cast<double>(std::max(1u, imgW)) / static_cast<double>(std::max(1u, imgH));
  constexpr double kFillTarget = 0.965;

  double tx = cx, ty = cy, tz = cz;
  double reqDist = 12.0;
  for (const FramingBox& b : useBoxes) {
    const double xs[2] = {b.x0, b.x1};
    const double ys[2] = {b.y0, b.y1};
    const double zs[2] = {b.z0, b.z1};
    for (int ix = 0; ix < 2; ++ix) {
      for (int iy = 0; iy < 2; ++iy) {
        for (int iz = 0; iz < 2; ++iz) {
          const double dx = xs[ix] - cx;
          const double dy = ys[iy] - cy;
          const double dz = zs[iz] - cz;
          const double pFwd = dx * fx + dy * fy + dz * fz;
          const double pRight = std::abs(dx * rx + dy * ry + dz * rz);
          const double pUp = std::abs(dx * ux + dy * uy + dz * uz);
          reqDist = std::max(reqDist, 6.0 - pFwd);
          reqDist = std::max(reqDist, pRight / (kFillTarget * aspect * tanHalf) - pFwd);
          reqDist = std::max(reqDist, pUp / (kFillTarget * tanHalf) - pFwd);
        }
      }
    }
  }

  for (int iter = 0; iter < 6; ++iter) {
    cam.x = tx - fx * reqDist;
    cam.y = ty - fy * reqDist;
    cam.z = tz - fz * reqDist;

    double minNdcX = 1e9, maxNdcX = -1e9;
    double minNdcY = 1e9, maxNdcY = -1e9;
    double minCamZ = 1e9;
    for (const FramingBox& b : useBoxes) {
      const double xs[2] = {b.x0, b.x1};
      const double ys[2] = {b.y0, b.y1};
      const double zs[2] = {b.z0, b.z1};
      for (int ix = 0; ix < 2; ++ix) {
        for (int iy = 0; iy < 2; ++iy) {
          for (int iz = 0; iz < 2; ++iz) {
            const double dx = xs[ix] - cam.x;
            const double dy = ys[iy] - cam.y;
            const double dz = zs[iz] - cam.z;
            const double zCam = std::max(0.5, dx * fx + dy * fy + dz * fz);
            const double xCam = dx * rx + dy * ry + dz * rz;
            const double yCam = dx * ux + dy * uy + dz * uz;
            const double nx = xCam / (zCam * aspect * tanHalf);
            const double ny = yCam / (zCam * tanHalf);
            minNdcX = std::min(minNdcX, nx);
            maxNdcX = std::max(maxNdcX, nx);
            minNdcY = std::min(minNdcY, ny);
            maxNdcY = std::max(maxNdcY, ny);
            minCamZ = std::min(minCamZ, zCam);
          }
        }
      }
    }

    const double shiftX = 0.5 * (minNdcX + maxNdcX) * reqDist * aspect * tanHalf;
    const double shiftY = 0.5 * (minNdcY + maxNdcY) * reqDist * tanHalf;
    tx += rx * shiftX + ux * shiftY;
    ty += ry * shiftX + uy * shiftY;
    tz += rz * shiftX + uz * shiftY;

    const double spanX = std::max(1e-4, 0.5 * (maxNdcX - minNdcX));
    const double spanY = std::max(1e-4, 0.5 * (maxNdcY - minNdcY));
    const double maxSpan = std::max(spanX, spanY);
    reqDist = std::max(reqDist * (maxSpan / kFillTarget), reqDist - minCamZ + 6.0);
  }

  cam.x = tx - fx * reqDist;
  cam.y = ty - fy * reqDist;
  cam.z = tz - fz * reqDist;
  outDist = reqDist;
  return cam;
}

CameraPose frameOrthoOnBounds(
    const std::vector<FramingBox>& boxes,
    int32_t minX, int32_t minY, int32_t minZ,
    int32_t maxX, int32_t maxY, int32_t maxZ,
    float yawRad, float pitchRad,
    uint32_t imgW, uint32_t imgH,
    double& outDist, float& outHalfHeight, double& outMaxFwd) {
  const double bx0 = static_cast<double>(minX);
  const double by0 = static_cast<double>(minY);
  const double bz0 = static_cast<double>(minZ);
  const double bx1 = static_cast<double>(maxX) + 1.0;
  const double by1 = static_cast<double>(maxY) + 1.0;
  const double bz1 = static_cast<double>(maxZ) + 1.0;
  const double cx = 0.5 * (bx0 + bx1);
  const double cy = 0.5 * (by0 + by1);
  const double cz = 0.5 * (bz0 + bz1);

  std::vector<FramingBox> fallback;
  const std::vector<FramingBox>& useBoxes = boxes.empty()
      ? (fallback.push_back({bx0, by0, bz0, bx1, by1, bz1}), fallback)
      : boxes;

  CameraPose cam{};
  cam.yaw = yawRad;
  cam.pitch = pitchRad;
  double fx = 0.0, fy = 0.0, fz = 0.0;
  double rx = 0.0, ry = 0.0, rz = 0.0;
  double ux = 0.0, uy = 0.0, uz = 0.0;
  computeCameraBasis(cam, fx, fy, fz, rx, ry, rz, ux, uy, uz);

  const double aspect = static_cast<double>(std::max(1u, imgW)) / static_cast<double>(std::max(1u, imgH));
  constexpr double kFillTarget = 0.965;

  double minRight = 1e18, maxRight = -1e18;
  double minUp = 1e18, maxUp = -1e18;
  double minFwd = 1e18, maxFwd = -1e18;
  for (const FramingBox& b : useBoxes) {
    const double xs[2] = {b.x0, b.x1};
    const double ys[2] = {b.y0, b.y1};
    const double zs[2] = {b.z0, b.z1};
    for (int ix = 0; ix < 2; ++ix) {
      for (int iy = 0; iy < 2; ++iy) {
        for (int iz = 0; iz < 2; ++iz) {
          const double dx = xs[ix] - cx;
          const double dy = ys[iy] - cy;
          const double dz = zs[iz] - cz;
          const double pFwd = dx * fx + dy * fy + dz * fz;
          const double pRight = dx * rx + dy * ry + dz * rz;
          const double pUp = dx * ux + dy * uy + dz * uz;
          minRight = std::min(minRight, pRight);
          maxRight = std::max(maxRight, pRight);
          minUp = std::min(minUp, pUp);
          maxUp = std::max(maxUp, pUp);
          minFwd = std::min(minFwd, pFwd);
          maxFwd = std::max(maxFwd, pFwd);
        }
      }
    }
  }

  const double midRight = 0.5 * (minRight + maxRight);
  const double midUp = 0.5 * (minUp + maxUp);
  const double halfRight = std::max(1e-4, 0.5 * (maxRight - minRight));
  const double halfUp = std::max(1e-4, 0.5 * (maxUp - minUp));
  const double halfH = std::max(halfUp, halfRight / aspect) / kFillTarget;
  const double dist = std::max(64.0, -minFwd + 64.0);
  cam.x = cx + rx * midRight + ux * midUp - fx * dist;
  cam.y = cy + ry * midRight + uy * midUp - fy * dist;
  cam.z = cz + rz * midRight + uz * midUp - fz * dist;
  outDist = dist;
  outHalfHeight = static_cast<float>(std::max(1.0, halfH));
  outMaxFwd = maxFwd;
  return cam;
}

void packPalettedBrick(const uint16_t tmpUnpack[4096],
                       uint64_t mask,
                       std::vector<int16_t>& stateToPal,
                       RaymarchWorldData& out,
                       uint32_t& outBrickIdx) {
  uint16_t localPalette[257];
  uint32_t uniqueCount = 0u;
  for (size_t i = 0; i < 4096u; ++i) {
    const uint16_t sid = tmpUnpack[i];
    if (sid >= stateToPal.size()) {
      stateToPal.resize(static_cast<size_t>(sid) + 1024u, -1);
    }
    if (stateToPal[sid] < 0) {
      if (uniqueCount <= 256u) {
        stateToPal[sid] = static_cast<int16_t>(uniqueCount);
        localPalette[uniqueCount] = sid;
      }
      ++uniqueCount;
    }
  }

  uint32_t bpeLog2 = 4u;
  uint32_t palWords = 0u;
  uint32_t idxWords = 2048u;
  if (uniqueCount <= 2u) {
    bpeLog2 = 0u;
    palWords = 1u;
    idxWords = 128u;
  } else if (uniqueCount <= 4u) {
    bpeLog2 = 1u;
    palWords = (uniqueCount + 1u) >> 1u;
    idxWords = 256u;
  } else if (uniqueCount <= 16u) {
    bpeLog2 = 2u;
    palWords = (uniqueCount + 1u) >> 1u;
    idxWords = 512u;
  } else if (uniqueCount <= 256u) {
    bpeLog2 = 3u;
    palWords = (uniqueCount + 1u) >> 1u;
    idxWords = 1024u;
  }

  outBrickIdx = out.brickCount++;
  const size_t vBase = out.brickVoxels.size();
  RaymarchBrickMeta meta{};
  meta.maskLo = static_cast<uint32_t>(mask & 0xFFFFFFFFULL);
  meta.maskHi = static_cast<uint32_t>(mask >> 32u);
  meta.dataOffset = static_cast<uint32_t>(vBase);
  meta.packInfo = bpeLog2 | (palWords << 3u);
  out.brickMeta.push_back(meta);

  out.brickVoxels.resize(vBase + palWords + idxWords);
  uint32_t* dst = out.brickVoxels.data() + vBase;
  if (bpeLog2 == 4u) {
    for (size_t i = 0; i < 2048u; ++i) {
      dst[i] = static_cast<uint32_t>(tmpUnpack[i * 2u]) |
               (static_cast<uint32_t>(tmpUnpack[i * 2u + 1u]) << 16u);
    }
  } else {
    for (uint32_t p = 0; p < palWords; ++p) {
      const uint16_t lo = localPalette[p * 2u];
      const uint16_t hi = (p * 2u + 1u < uniqueCount) ? localPalette[p * 2u + 1u] : 0u;
      dst[p] = static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16u);
    }
    uint32_t* idxDst = dst + palWords;
    if (bpeLog2 == 0u) {
      for (size_t w = 0; w < 128u; ++w) {
        uint32_t acc = 0u;
        const size_t base = w * 32u;
        for (uint32_t k = 0; k < 32u; ++k) {
          acc |= (static_cast<uint32_t>(stateToPal[tmpUnpack[base + k]]) << k);
        }
        idxDst[w] = acc;
      }
    } else if (bpeLog2 == 1u) {
      for (size_t w = 0; w < 256u; ++w) {
        uint32_t acc = 0u;
        const size_t base = w * 16u;
        for (uint32_t k = 0; k < 16u; ++k) {
          acc |= (static_cast<uint32_t>(stateToPal[tmpUnpack[base + k]]) << (k * 2u));
        }
        idxDst[w] = acc;
      }
    } else if (bpeLog2 == 2u) {
      for (size_t w = 0; w < 512u; ++w) {
        uint32_t acc = 0u;
        const size_t base = w * 8u;
        for (uint32_t k = 0; k < 8u; ++k) {
          acc |= (static_cast<uint32_t>(stateToPal[tmpUnpack[base + k]]) << (k * 4u));
        }
        idxDst[w] = acc;
      }
    } else {
      for (size_t w = 0; w < 1024u; ++w) {
        const size_t base = w * 4u;
        idxDst[w] = static_cast<uint32_t>(stateToPal[tmpUnpack[base + 0u]]) |
                    (static_cast<uint32_t>(stateToPal[tmpUnpack[base + 1u]]) << 8u) |
                    (static_cast<uint32_t>(stateToPal[tmpUnpack[base + 2u]]) << 16u) |
                    (static_cast<uint32_t>(stateToPal[tmpUnpack[base + 3u]]) << 24u);
      }
    }
  }

  const uint32_t resetCount = std::min<uint32_t>(uniqueCount, 257u);
  for (uint32_t k = 0; k < resetCount; ++k) {
    stateToPal[localPalette[k]] = -1;
  }
  if (uniqueCount > 257u) {
    std::fill(stateToPal.begin(), stateToPal.end(), -1);
  }
}

// Directly packs LoadedSchematic -> paletted RaymarchWorldData while progressively freeing
// each region's PackedSection map (zero WorldSource / ChunkMem intermediate copy!).
bool buildRaymarchFromSchematic(LoadedSchematic& sch,
                                RaymarchWorldData& out,
                                std::string& outError) {
  out = RaymarchWorldData{};
  int32_t mnSx = INT32_MAX, mnSy = INT32_MAX, mnSz = INT32_MAX;
  int32_t mxSx = INT32_MIN, mxSy = INT32_MIN, mxSz = INT32_MIN;
  size_t estSections = 0;

  for (const auto& reg : sch.regions) {
    if (!reg.info.visible) continue;
    for (const auto& [secKey, ps] : reg.sections) {
      if (ps.isUniformAir()) continue;
      const int32_t sx = signExtend21(secKey >> 42);
      const int32_t sy = signExtend21(secKey >> 21);
      const int32_t sz = signExtend21(secKey);
      mnSx = std::min(mnSx, sx);
      mxSx = std::max(mxSx, sx);
      mnSy = std::min(mnSy, sy);
      mxSy = std::max(mxSy, sy);
      mnSz = std::min(mnSz, sz);
      mxSz = std::max(mxSz, sz);
      ++estSections;
    }
  }
  if (estSections == 0) {
    outError = "Schematic contains no non-air blocks.";
    return false;
  }

  const uint32_t dimX = static_cast<uint32_t>(mxSx - mnSx + 1);
  const uint32_t dimY = static_cast<uint32_t>(mxSy - mnSy + 1);
  const uint32_t dimZ = static_cast<uint32_t>(mxSz - mnSz + 1);
  const size_t totalGrid = static_cast<size_t>(dimX) * dimY * dimZ;
  if (totalGrid > 16'777'216ull) {
    outError = "Schematic section bounding grid exceeds 16M cells.";
    return false;
  }

  out.minSecX = mnSx;
  out.minSecY = mnSy;
  out.minSecZ = mnSz;
  out.dimSecX = dimX;
  out.dimSecY = dimY;
  out.dimSecZ = dimZ;
  out.sectionGrid.assign(totalGrid, 0);
  out.brickMeta.reserve(estSections);
  out.brickVoxels.reserve(estSections * 320u);

  uint16_t tmpUnpack[4096];
  uint16_t tmpOverlay[4096];
  std::vector<int16_t> stateToPal(4096, -1);

  auto analyzeAndPack = [&](size_t gridIdx, const uint16_t voxels[4096]) {
    bool anyNonAir = false;
    bool allSame = true;
    const uint16_t firstSid = voxels[0];
    uint64_t mask = 0ULL;
    for (int ly = 0; ly < 16; ++ly) {
      const int by = ly >> 2;
      for (int lz = 0; lz < 16; ++lz) {
        const int bz = lz >> 2;
        const int rowOff = (ly << 8) | (lz << 4);
        for (int lx = 0; lx < 16; ++lx) {
          const uint16_t sid = voxels[rowOff | lx];
          if (sid != firstSid) allSame = false;
          if (sid != 0u) {
            anyNonAir = true;
            const int bit = (lx >> 2) + bz * 4 + by * 16;
            mask |= (1ULL << bit);
          }
        }
      }
    }
    if (!anyNonAir) {
      out.sectionGrid[gridIdx] = 0;
      return;
    }
    if (allSame) {
      out.sectionGrid[gridIdx] = -(static_cast<int32_t>(firstSid) + 1);
      return;
    }
    uint32_t brickIdx = 0u;
    packPalettedBrick(voxels, mask, stateToPal, out, brickIdx);
    out.sectionGrid[gridIdx] = static_cast<int32_t>(brickIdx + 1u);
  };

  for (auto& reg : sch.regions) {
    if (!reg.info.visible) {
      reg.sections.clear();
      continue;
    }
    for (const auto& [secKey, ps] : reg.sections) {
      if (ps.isUniformAir()) continue;
      const int32_t sx = signExtend21(secKey >> 42);
      const int32_t sy = signExtend21(secKey >> 21);
      const int32_t sz = signExtend21(secKey);
      const size_t gx = static_cast<size_t>(sx - mnSx);
      const size_t gy = static_cast<size_t>(sy - mnSy);
      const size_t gz = static_cast<size_t>(sz - mnSz);
      const size_t gridIdx = gx + gz * dimX + gy * static_cast<size_t>(dimX) * dimZ;

      const int32_t existing = out.sectionGrid[gridIdx];
      if (existing == 0) {
        if (ps.isUniform()) {
          out.sectionGrid[gridIdx] = -(static_cast<int32_t>(ps.uniformBlock) + 1);
        } else {
          ps.unpackTo(tmpUnpack);
          analyzeAndPack(gridIdx, tmpUnpack);
        }
      } else {
        // Multi-region overlap on the same 16x16x16 section: unpack existing + overlay non-air
        if (existing < 0) {
          const uint16_t uSid = static_cast<uint16_t>(-(existing + 1));
          std::fill_n(tmpUnpack, 4096u, uSid);
        } else {
          const uint32_t oldBrick = static_cast<uint32_t>(existing - 1);
          for (uint32_t i = 0; i < 4096u; ++i) {
            tmpUnpack[i] = out.readBrickVoxel(oldBrick, i);
          }
        }
        ps.unpackTo(tmpOverlay);
        for (size_t i = 0; i < 4096u; ++i) {
          if (tmpOverlay[i] != 0u) tmpUnpack[i] = tmpOverlay[i];
        }
        analyzeAndPack(gridIdx, tmpUnpack);
      }
    }
    // Immediately release this region's section map to keep peak RAM low!
    std::unordered_map<uint64_t, PackedSection>().swap(reg.sections);
  }
  sch.regions.clear();
  sch.regions.shrink_to_fit();
  return true;
}

} // namespace

bool renderSchematic(const RenderOptions& opts, RenderResult& outResult, std::string& outError) {
  outResult = {};
  const auto wallStart = std::chrono::steady_clock::now();

  if (opts.schematicPath.empty()) {
    outError = "schematicPath is required.";
    return false;
  }
  if (opts.outputPath.empty() && opts.fourCornersPrefix.empty() && opts.twoCornersPrefix.empty()) {
    outError = "Specify outputPath, twoCornersPrefix, and/or fourCornersPrefix.";
    return false;
  }

  std::filesystem::path jarPath = opts.clientJarPath;
  if (jarPath.empty()) {
    std::error_code ec;
    auto findJarInDir = [&](const std::filesystem::path& dir) -> std::filesystem::path {
      if (!std::filesystem::is_directory(dir, ec)) return {};
      std::filesystem::path best;
      uintmax_t bestSize = 0;
      for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (lowerExt(entry.path()) == L".jar") {
          const uintmax_t sz = entry.file_size(ec);
          if (best.empty() || sz > bestSize) {
            best = entry.path();
            bestSize = sz;
          }
        }
      }
      return best;
    };

    // 1. Prefer a .jar placed next to tuff_dda_render.exe or in current working directory
    wchar_t exeBuf[MAX_PATH]{};
    const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (exeLen > 0 && exeLen < MAX_PATH) {
      jarPath = findJarInDir(std::filesystem::path(exeBuf).parent_path());
    }
    if (jarPath.empty()) {
      jarPath = findJarInDir(std::filesystem::current_path(ec));
    }

    // 2. Fallback: %APPDATA%\.minecraft\versions\*\*.jar
    if (jarPath.empty()) {
      wchar_t appData[MAX_PATH]{};
      const DWORD len = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
      if (len > 0 && len < MAX_PATH) {
        const std::filesystem::path verDir = std::filesystem::path(appData) / L".minecraft" / L"versions";
        if (std::filesystem::is_directory(verDir, ec)) {
          for (const auto& entry : std::filesystem::directory_iterator(verDir, ec)) {
            if (!entry.is_directory(ec)) continue;
            const auto cand = entry.path() / (entry.path().filename().wstring() + L".jar");
            if (std::filesystem::is_regular_file(cand, ec)) {
              jarPath = cand;
              break;
            }
          }
        }
      }
    }
  }

  auto baker = std::make_unique<ModelBaker>();
  if (!baker->init(jarPath, {})) {
    outError = "ModelBaker init failed (jar=" + jarPath.string() + ").";
    return false;
  }

  const size_t memoryLimitBytes = (opts.memoryLimitMB > 0)
                                      ? (opts.memoryLimitMB * 1024ull * 1024ull)
                                      : 0ull;

  int32_t bMinX = 0, bMinY = 0, bMinZ = 0;
  int32_t bMaxX = 0, bMaxY = 0, bMaxZ = 0;
  RaymarchWorldData rmData;
  AssetPack assets;
  EntityRenderScene entityScene;

  const std::wstring schExt = lowerExt(opts.schematicPath);
  if (schExt == L".litematic") {
    StreamingLitematicMeta sMeta;
    if (!loadLitematicStreamingToRaymarch(opts.schematicPath, *baker, memoryLimitBytes,
                                          rmData, sMeta, outError)) {
      return false;
    }
    outResult.schematicName = sMeta.name;
    outResult.sizeX = sMeta.maxX - sMeta.minX + 1;
    outResult.sizeY = sMeta.maxY - sMeta.minY + 1;
    outResult.sizeZ = sMeta.maxZ - sMeta.minZ + 1;
    outResult.nonAirBlocks = sMeta.totalNonAirBlocks;
    outResult.regionCount = sMeta.regionCount;
    outResult.loadMs = sMeta.streamAndDecodeMs;
    outResult.packMs = sMeta.mergeMs;
    bMinX = sMeta.minX;
    bMinY = sMeta.minY;
    bMinZ = sMeta.minZ;
    bMaxX = sMeta.maxX;
    bMaxY = sMeta.maxY;
    bMaxZ = sMeta.maxZ;

    if (!sMeta.entities.empty()) {
      preInternEntityBlockStates(sMeta.entities, *baker);
    }
    assets = baker->finalizeAssetPack();
    if (!sMeta.entities.empty() || !sMeta.signs.empty() || hasAnyInternedSignState(*baker)) {
      const double originX = 0.5 * (static_cast<double>(bMinX) + static_cast<double>(bMaxX) + 1.0);
      const double originY = 0.5 * (static_cast<double>(bMinY) + static_cast<double>(bMaxY) + 1.0);
      const double originZ = 0.5 * (static_cast<double>(bMinZ) + static_cast<double>(bMaxZ) + 1.0);
      entityScene = buildEntityRenderScene(sMeta.entities, sMeta.signs, rmData, *baker, assets, originX, originY, originZ);
      std::vector<SchematicEntity>().swap(sMeta.entities);
      std::vector<SchematicSign>().swap(sMeta.signs);
    }
    baker.reset();
  } else {
    LoadedSchematic sch;
    std::string schErr;
    if (!loadSchematicFile(opts.schematicPath, *baker, sch, schErr)) {
      outError = "Failed to load schematic: " + schErr;
      return false;
    }

    outResult.schematicName = sch.meta.name;
    outResult.sizeX = sch.meta.maxX - sch.meta.minX + 1;
    outResult.sizeY = sch.meta.maxY - sch.meta.minY + 1;
    outResult.sizeZ = sch.meta.maxZ - sch.meta.minZ + 1;
    outResult.nonAirBlocks = sch.meta.totalNonAirBlocks;
    outResult.regionCount = static_cast<uint32_t>(sch.regions.size());
    outResult.loadMs = sch.meta.loadMs;

    bMinX = sch.meta.minX;
    bMinY = sch.meta.minY;
    bMinZ = sch.meta.minZ;
    bMaxX = sch.meta.maxX;
    bMaxY = sch.meta.maxY;
    bMaxZ = sch.meta.maxZ;

    assets = baker->finalizeAssetPack();
    baker.reset(); // Release all JSON / ZIP baker caches immediately

    const auto packStart = std::chrono::steady_clock::now();
    if (!buildRaymarchFromSchematic(sch, rmData, outError)) {
      return false;
    }
    const auto packEnd = std::chrono::steady_clock::now();
    outResult.packMs = std::chrono::duration<double, std::milli>(packEnd - packStart).count();
  }

  outResult.brickCount = rmData.brickCount;
  outResult.gridMB =
      (static_cast<double>(rmData.sectionGrid.size()) * sizeof(int32_t) +
       static_cast<double>(rmData.brickMeta.size()) * sizeof(RaymarchBrickMeta) +
       static_cast<double>(rmData.brickVoxels.size()) * sizeof(uint32_t)) /
      (1024.0 * 1024.0);

  // Tighten framing bounds to actual occupied surface 4x4x4 sub-bricks (eliminates both air padding
  // and wasted empty-AABB-corner sky margins on irregular/L-shaped/flat-diamond builds!)
  std::vector<FramingBox> framingBoxes;
  if (rmData.dimSecX > 0 && rmData.dimSecY > 0 && rmData.dimSecZ > 0) {
    int32_t tMinX = INT32_MAX, tMinY = INT32_MAX, tMinZ = INT32_MAX;
    int32_t tMaxX = INT32_MIN, tMaxY = INT32_MIN, tMaxZ = INT32_MIN;
    const uint32_t strideZ = rmData.dimSecX;
    const uint32_t strideY = rmData.dimSecX * rmData.dimSecZ;
    framingBoxes.reserve(std::min<size_t>(rmData.brickCount + 1024u, 65536u));
    for (uint32_t syIdx = 0; syIdx < rmData.dimSecY; ++syIdx) {
      const int32_t secBaseY = (rmData.minSecY + static_cast<int32_t>(syIdx)) * 16;
      if (opts.sliceEnabled && (secBaseY + 15 < opts.sliceMinY || secBaseY > opts.sliceMaxY)) {
        continue;
      }
      for (uint32_t szIdx = 0; szIdx < rmData.dimSecZ; ++szIdx) {
        const int32_t secBaseZ = (rmData.minSecZ + static_cast<int32_t>(szIdx)) * 16;
        const size_t rowBase = static_cast<size_t>(syIdx) * strideY + static_cast<size_t>(szIdx) * strideZ;
        for (uint32_t sxIdx = 0; sxIdx < rmData.dimSecX; ++sxIdx) {
          const size_t gridIdx = rowBase + sxIdx;
          const int32_t cell = rmData.sectionGrid[gridIdx];
          if (cell == 0) continue;
          const int32_t secBaseX = (rmData.minSecX + static_cast<int32_t>(sxIdx)) * 16;
          int32_t sMinX = INT32_MAX, sMinY = INT32_MAX, sMinZ = INT32_MAX;
          int32_t sMaxX = INT32_MIN, sMaxY = INT32_MIN, sMaxZ = INT32_MIN;
          if (cell < 0) {
            sMinX = secBaseX; sMaxX = secBaseX + 15;
            sMinY = secBaseY; sMaxY = secBaseY + 15;
            sMinZ = secBaseZ; sMaxZ = secBaseZ + 15;
          } else {
            const uint32_t brickIdx = static_cast<uint32_t>(cell - 1);
            uint64_t mask = ~0ULL;
            if (brickIdx < rmData.brickMeta.size()) {
              const RaymarchBrickMeta& m = rmData.brickMeta[brickIdx];
              mask = static_cast<uint64_t>(m.maskLo) | (static_cast<uint64_t>(m.maskHi) << 32u);
            }
            while (mask != 0ULL) {
              const uint32_t bit = static_cast<uint32_t>(std::countr_zero(mask));
              mask &= (mask - 1ULL);
              const int32_t bx = static_cast<int32_t>(bit & 3u);
              const int32_t bz = static_cast<int32_t>((bit >> 2u) & 3u);
              const int32_t by = static_cast<int32_t>(bit >> 4u);
              sMinX = std::min(sMinX, secBaseX + bx * 4);
              sMaxX = std::max(sMaxX, secBaseX + bx * 4 + 3);
              sMinY = std::min(sMinY, secBaseY + by * 4);
              sMaxY = std::max(sMaxY, secBaseY + by * 4 + 3);
              sMinZ = std::min(sMinZ, secBaseZ + bz * 4);
              sMaxZ = std::max(sMaxZ, secBaseZ + bz * 4 + 3);
            }
          }
          if (sMinX > sMaxX) continue;
          if (opts.sliceEnabled) {
            sMinY = std::max(sMinY, opts.sliceMinY);
            sMaxY = std::min(sMaxY, opts.sliceMaxY);
            if (sMinY > sMaxY) continue;
          }
          tMinX = std::min(tMinX, sMinX); tMaxX = std::max(tMaxX, sMaxX);
          tMinY = std::min(tMinY, sMinY); tMaxY = std::max(tMaxY, sMaxY);
          tMinZ = std::min(tMinZ, sMinZ); tMaxZ = std::max(tMaxZ, sMaxZ);

          // Skip strictly interior sections enclosed on all 6 faces by solid uniform sections
          const bool enclosed =
              (sxIdx > 0u && sxIdx + 1u < rmData.dimSecX &&
               syIdx > 0u && syIdx + 1u < rmData.dimSecY &&
               szIdx > 0u && szIdx + 1u < rmData.dimSecZ &&
               rmData.sectionGrid[gridIdx - 1u] < 0 &&
               rmData.sectionGrid[gridIdx + 1u] < 0 &&
               rmData.sectionGrid[gridIdx - strideZ] < 0 &&
               rmData.sectionGrid[gridIdx + strideZ] < 0 &&
               rmData.sectionGrid[gridIdx - strideY] < 0 &&
               rmData.sectionGrid[gridIdx + strideY] < 0);
          if (!enclosed) {
            framingBoxes.push_back({
                static_cast<double>(sMinX), static_cast<double>(sMinY), static_cast<double>(sMinZ),
                static_cast<double>(sMaxX) + 1.0, static_cast<double>(sMaxY) + 1.0, static_cast<double>(sMaxZ) + 1.0
            });
          }
        }
      }
    }
    if (tMinX <= tMaxX && tMinY <= tMaxY && tMinZ <= tMaxZ) {
      bMinX = std::max(bMinX, tMinX);
      bMaxX = std::min(bMaxX, tMaxX);
      bMinY = std::max(bMinY, tMinY);
      bMaxY = std::min(bMaxY, tMaxY);
      bMinZ = std::max(bMinZ, tMinZ);
      bMaxZ = std::min(bMaxZ, tMaxZ);
      if (opts.sliceEnabled) {
        bMinY = std::max(bMinY, opts.sliceMinY);
        bMaxY = std::min(bMaxY, opts.sliceMaxY);
      }
    }
  }

  const uint32_t snapW = std::max(64u, opts.width);
  const uint32_t snapH = std::max(64u, opts.height);
  const float fovDeg = std::clamp(opts.fovDeg, 1.0f, 140.0f);
  const float pitchRad = std::clamp(opts.pitchDeg, -85.0f, 85.0f) * kDegToRad;
  const double sx = static_cast<double>(bMaxX - bMinX + 1);
  const double sy = static_cast<double>(bMaxY - bMinY + 1);
  const double sz = static_cast<double>(bMaxZ - bMinZ + 1);
  const double diag = std::sqrt(sx * sx + sy * sy + sz * sz);

  std::vector<SnapshotView> views;
  auto appendCornerViews = [&](const std::filesystem::path& rawPrefix, bool onlySeNw) {
    std::filesystem::path basePrefix = rawPrefix;
    const std::wstring ext = lowerExt(basePrefix);
    if (ext == L".png" || ext == L".bmp") {
      basePrefix.replace_extension();
    }
    struct CornerSpec {
      const wchar_t* suffix;
      const char* label;
      float yawDeg;
    };
    constexpr CornerSpec kFourCorners[4] = {
        {L"_NE.png", "NE", 45.0f},
        {L"_NW.png", "NW", 135.0f},
        {L"_SW.png", "SW", -135.0f},
        {L"_SE.png", "SE", -45.0f},
    };
    constexpr CornerSpec kTwoCorners[2] = {
        {L"_SE.png", "SE", -45.0f},
        {L"_NW.png", "NW", 135.0f},
    };
    const CornerSpec* list = onlySeNw ? kTwoCorners : kFourCorners;
    const size_t count = onlySeNw ? 2u : 4u;
    for (size_t i = 0; i < count; ++i) {
      const CornerSpec& cs = list[i];
      SnapshotView sv{};
      double dist = 0.0;
      sv.fovDeg = fovDeg;
      sv.orthographic = opts.orthographic;
      if (opts.orthographic) {
        double maxFwd = 0.0;
        sv.camera = frameOrthoOnBounds(framingBoxes, bMinX, bMinY, bMinZ, bMaxX, bMaxY, bMaxZ,
                                       cs.yawDeg * kDegToRad, pitchRad, snapW, snapH,
                                       dist, sv.orthoHalfHeight, maxFwd);
        sv.renderDistanceBlocks = static_cast<float>(std::max(2048.0, dist + std::max(0.0, maxFwd) + 256.0));
      } else {
        sv.camera = framePerspectiveOnBounds(framingBoxes, bMinX, bMinY, bMinZ, bMaxX, bMaxY, bMaxZ,
                                             cs.yawDeg * kDegToRad, pitchRad, sv.fovDeg, snapW, snapH, dist);
        sv.renderDistanceBlocks = static_cast<float>(std::max(2048.0, dist + diag * 3.5 + 512.0));
      }
      sv.outputPath = std::filesystem::path(basePrefix.wstring() + cs.suffix);
      sv.label = cs.label;
      views.push_back(std::move(sv));
    }
  };
  if (!opts.fourCornersPrefix.empty()) {
    appendCornerViews(opts.fourCornersPrefix, false);
  }
  if (!opts.twoCornersPrefix.empty()) {
    appendCornerViews(opts.twoCornersPrefix, true);
  }
  if (!opts.outputPath.empty()) {
    SnapshotView sv{};
    sv.orthographic = opts.orthographic;
    sv.fovDeg = fovDeg;
    if (opts.cameraOverride.has_value()) {
      sv.camera.x = opts.cameraOverride->x;
      sv.camera.y = opts.cameraOverride->y;
      sv.camera.z = opts.cameraOverride->z;
      sv.camera.yaw = opts.cameraOverride->yawRad;
      sv.camera.pitch = opts.cameraOverride->pitchRad;
      sv.renderDistanceBlocks = static_cast<float>(std::max(2048.0, diag * 3.5 + 512.0));
      if (opts.orthographic) {
        double dummyDist = 0.0, dummyFwd = 0.0;
        (void)frameOrthoOnBounds(framingBoxes, bMinX, bMinY, bMinZ, bMaxX, bMaxY, bMaxZ,
                                 sv.camera.yaw, sv.camera.pitch, snapW, snapH,
                                 dummyDist, sv.orthoHalfHeight, dummyFwd);
      }
    } else if (opts.orthographic) {
      double dist = 0.0, maxFwd = 0.0;
      sv.camera = frameOrthoOnBounds(framingBoxes, bMinX, bMinY, bMinZ, bMaxX, bMaxY, bMaxZ,
                                     opts.yawDeg * kDegToRad, pitchRad, snapW, snapH,
                                     dist, sv.orthoHalfHeight, maxFwd);
      sv.renderDistanceBlocks = static_cast<float>(std::max(2048.0, dist + std::max(0.0, maxFwd) + 256.0));
    } else {
      double dist = 0.0;
      sv.camera = framePerspectiveOnBounds(framingBoxes, bMinX, bMinY, bMinZ, bMaxX, bMaxY, bMaxZ,
                                           opts.yawDeg * kDegToRad, pitchRad, sv.fovDeg, snapW, snapH, dist);
      sv.renderDistanceBlocks = static_cast<float>(std::max(2048.0, dist + diag * 3.5 + 512.0));
    }
    sv.outputPath = opts.outputPath;
    sv.label = "Snapshot";
    views.push_back(std::move(sv));
  }

  for (const auto& sv : views) {
    if (sv.outputPath.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(sv.outputPath.parent_path(), ec);
    }
    outResult.outputFiles.push_back(sv.outputPath);
  }

  HeadlessSnapshotConfig snapCfg{};
  snapCfg.width = snapW;
  snapCfg.height = snapH;
  snapCfg.ssaa = (opts.ssaa >= 16u) ? 16u
                 : ((opts.ssaa >= 8u) ? 8u : ((opts.ssaa >= 4u) ? 4u : ((opts.ssaa == 2u) ? 2u : 1u)));
  snapCfg.adaptiveAa = opts.adaptiveAa;
  snapCfg.smaa = opts.smaa;
  snapCfg.timeOfDay = opts.timeOfDay;
  snapCfg.enableSunShadow = opts.sunShadow;
  snapCfg.volumetricTranslucent = opts.volumetricTranslucent;
  snapCfg.pathTrace = opts.pathTrace;
  snapCfg.ptSpp = std::max(1u, opts.ptSpp);
  snapCfg.ptBounces = std::clamp(opts.ptBounces, 1u, 8u);
  snapCfg.ptDenoise = opts.ptDenoise && (opts.ptDenoiser != PtDenoiser::None);
  snapCfg.ptDenoiserMode = snapCfg.ptDenoise ? static_cast<uint32_t>(opts.ptDenoiser) : 2u;
  snapCfg.ptExposure = std::max(0.05f, opts.ptExposure);
  snapCfg.customSun = opts.customSun;
  snapCfg.sunAzimuthDeg = opts.sunAzimuthDeg;
  snapCfg.sunElevationDeg = opts.sunElevationDeg;
  snapCfg.slice.enabled = opts.sliceEnabled;
  snapCfg.slice.minY = opts.sliceMinY;
  snapCfg.slice.maxY = opts.sliceMaxY;
  snapCfg.dumpAovsPrefix = opts.dumpAovsPrefix;
  snapCfg.shaderDir = opts.shaderDir;

  std::array<uint8_t, 16 * 16 * 4> lightmapRgba{};
  buildFullbrightLightmap(lightmapRgba);

  outResult.width = snapW;
  outResult.height = snapH;
  outResult.viewCount = static_cast<uint32_t>(views.size());

  if (opts.backend == Backend::Cpu) {
    CpuSnapshotStats cpuStats{};
    if (!runCpuRaymarchSnapshots(assets, rmData, lightmapRgba, snapCfg, views, cpuStats, outError)) {
      return false;
    }
    outResult.deviceName = "Pure CPU (" + std::to_string(cpuStats.threadCount) + " threads)";
    outResult.cpuThreads = cpuStats.threadCount;
    outResult.renderMs = cpuStats.totalCpuRenderMs;
    outResult.saveMs = cpuStats.totalSaveMs;
    outResult.ramRenderMB = queryProcessRamMB();
    rmData.clearCpuData();
    outResult.ramAfterFreeMB = queryProcessRamMB();
  } else {
    HeadlessSnapshotStats gpuStats{};
    if (!runHeadlessRaymarchSnapshots(assets, rmData, lightmapRgba, snapCfg, views, gpuStats, outError,
                                      entityScene.empty() ? nullptr : &entityScene)) {
      return false;
    }
    outResult.deviceName = gpuStats.gpuName;
    outResult.uploadMs = gpuStats.uploadMs;
    outResult.renderMs = gpuStats.totalGpuRenderMs;
    outResult.saveMs = gpuStats.totalSaveMs;
    outResult.vramMB = gpuStats.vramUsedMB;
    outResult.ramRenderMB = queryProcessRamMB();
    outResult.ramAfterFreeMB = outResult.ramRenderMB;
  }

  outResult.peakRamMB = queryPeakProcessRamMB();
  const auto wallEnd = std::chrono::steady_clock::now();
  outResult.totalMs = std::chrono::duration<double, std::milli>(wallEnd - wallStart).count();
  return true;
}

} // namespace dda
