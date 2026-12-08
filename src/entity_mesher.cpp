#include "entity_mesher.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define GLM_FORCE_RADIANS
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tuff::vkc {
namespace {

constexpr float kDegToRad = 0.01745329251994329577f;
constexpr uint32_t kAtlasSize = 128u;

std::string stripNamespace(std::string_view id) {
  const size_t colon = id.find(':');
  if (colon != std::string_view::npos) {
    return std::string(id.substr(colon + 1));
  }
  return std::string(id);
}

uint32_t packRgba8(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255u) noexcept {
  return static_cast<uint32_t>(r) |
         (static_cast<uint32_t>(g) << 8u) |
         (static_cast<uint32_t>(b) << 16u) |
         (static_cast<uint32_t>(a) << 24u);
}

// Vanilla Minecraft dye palette (0=white .. 15=black)
uint32_t dyeColorRgba(int32_t dyeIdx) noexcept {
  static constexpr uint8_t kDyes[16][3] = {
      {249, 255, 254}, // 0 white
      {249, 128,  29}, // 1 orange
      {199,  78, 189}, // 2 magenta
      { 58, 179, 218}, // 3 light_blue
      {254, 216,  61}, // 4 yellow
      {128, 199,  31}, // 5 lime
      {243, 139, 170}, // 6 pink
      { 71,  79,  82}, // 7 gray
      {157, 157, 151}, // 8 light_gray
      { 22, 156, 156}, // 9 cyan
      {137,  50, 184}, // 10 purple
      { 60,  68, 170}, // 11 blue
      {131,  84,  50}, // 12 brown
      { 94, 124,  22}, // 13 green
      {176,  46,  38}, // 14 red
      { 29,  29,  33}, // 15 black
  };
  if (dyeIdx < 0 || dyeIdx > 15) return 0xFFFFFFFFu;
  return packRgba8(kDyes[dyeIdx][0], kDyes[dyeIdx][1], kDyes[dyeIdx][2], 255u);
}

// Resolve 2D item texture path inside assets/minecraft/textures/item/
bool resolveItemSpritePath(const JarArchive& jar, const std::string& shortItem, std::string& outEntryPath) {
  if (shortItem.empty()) return false;
  // Common multi-state item aliases
  auto tryPath = [&](const std::string& name) -> bool {
    const std::string p = "assets/minecraft/textures/item/" + name + ".png";
    if (jar.hasEntry(p)) {
      outEntryPath = p;
      return true;
    }
    return false;
  };
  if (shortItem == "crossbow" && tryPath("crossbow_standby")) return true;
  if (shortItem == "bow" && tryPath("bow_standby")) return true;
  if (shortItem == "clock" && tryPath("clock_00")) return true;
  if (shortItem == "compass" && tryPath("compass_00")) return true;
  if (shortItem == "recovery_compass" && tryPath("recovery_compass_00")) return true;
  if (shortItem == "shield") return false;
  if (tryPath(shortItem)) return true;
  return false;
}

bool isPreferBlockItem(const JarArchive& jar, const std::string& shortItem) {
  if (shortItem.empty()) return false;
  // Items that have an explicit 2D item sprite (e.g. hopper, cauldron, comparator, redstone, item_frame,
  // writable_book, swords, feather, chicken) render as 2D item sprites unless they have no item texture.
  std::string dummy;
  if (resolveItemSpritePath(jar, shortItem, dummy)) {
    return false;
  }
  return true;
}

// ============================================================================
// Entity Texture Atlas Builder (128x128 2D Array, 1:1 texels top-left aligned)
// ============================================================================
struct TexSlice {
  uint32_t layer = 0;
  float uvRect[4]{0.0f, 0.0f, 1.0f, 1.0f};
  uint32_t origW = 16;
  uint32_t origH = 16;
  bool valid = false;
};

class EntityAtlasBuilder {
public:
  explicit EntityAtlasBuilder(const JarArchive& jar) : jar_(jar) {
    // Layer 0: clean fallback white/checker texture
    addSolidLayer("__white__", 255, 255, 255, 255);
  }

  TexSlice loadFromJar(const std::string& jarEntryPath, uint8_t fbR = 200, uint8_t fbG = 200, uint8_t fbB = 200) {
    auto it = cache_.find(jarEntryPath);
    if (it != cache_.end()) return it->second;

    TexSlice slice{};
    std::vector<uint8_t> pngBytes;
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba;
    if (jar_.isOpen() && jar_.readEntry(jarEntryPath, pngBytes) &&
        decodePngNative(pngBytes.data(), pngBytes.size(), false, w, h, rgba) && w > 0 && h > 0) {
      // Handle vertical animated item strips (e.g. 16x512 compass/prismarine) by taking top square
      if (w == 16 && h > 16 && (h % 16) == 0 && jarEntryPath.find("/item/") != std::string::npos) {
        h = 16;
      }
      const uint32_t layerIdx = layerCount_++;
      const size_t layerOffset = size_t(layerIdx) * kAtlasSize * kAtlasSize * 4u;
      rgbaLayers_.resize(size_t(layerCount_) * kAtlasSize * kAtlasSize * 4u, 0u);
      uint8_t* dst = rgbaLayers_.data() + layerOffset;

      const bool isFontSheet = (jarEntryPath.find("/font/") != std::string::npos);
      uint32_t placedW = w;
      uint32_t placedH = h;
      if (w <= kAtlasSize && h <= kAtlasSize) {
        for (uint32_t y = 0; y < h; ++y) {
          std::memcpy(dst + size_t(y) * kAtlasSize * 4u,
                      rgba.data() + size_t(y) * w * 4u,
                      size_t(w) * 4u);
        }
        slice.layer = layerIdx;
        slice.uvRect[0] = 0.0f;
        slice.uvRect[1] = 0.0f;
        slice.uvRect[2] = static_cast<float>(w) / static_cast<float>(kAtlasSize);
        slice.uvRect[3] = static_cast<float>(h) / static_cast<float>(kAtlasSize);
        slice.origW = w;
        slice.origH = h;
        slice.valid = true;
      } else {
        // Nearest-neighbor downsample into kAtlasSize x kAtlasSize
        placedW = std::min(w, kAtlasSize);
        placedH = std::min(h, kAtlasSize);
        for (uint32_t y = 0; y < placedH; ++y) {
          const uint32_t sy = (y * h) / placedH;
          for (uint32_t x = 0; x < placedW; ++x) {
            const uint32_t sx = (x * w) / placedW;
            std::memcpy(dst + (size_t(y) * kAtlasSize + x) * 4u,
                        rgba.data() + (size_t(sy) * w + sx) * 4u, 4u);
          }
        }
        slice.layer = layerIdx;
        slice.uvRect[0] = 0.0f;
        slice.uvRect[1] = 0.0f;
        slice.uvRect[2] = static_cast<float>(placedW) / static_cast<float>(kAtlasSize);
        slice.uvRect[3] = static_cast<float>(placedH) / static_cast<float>(kAtlasSize);
        slice.origW = placedW;
        slice.origH = placedH;
        slice.valid = true;
      }
      if (!isFontSheet && placedW > 0u && placedH > 0u) {
        // 2-pass color alpha-bleed inside [0..placedW, 0..placedH] prevents dark bilinear fringes on cutout edges!
        std::vector<uint8_t> tmp(size_t(placedW) * placedH * 4u);
        for (int pass = 0; pass < 2; ++pass) {
          for (uint32_t y = 0; y < placedH; ++y) {
            for (uint32_t x = 0; x < placedW; ++x) {
              const uint8_t* sp = dst + (size_t(y) * kAtlasSize + x) * 4u;
              uint8_t* tp = tmp.data() + (size_t(y) * placedW + x) * 4u;
              if (sp[3] > 0u) {
                tp[0] = sp[0]; tp[1] = sp[1]; tp[2] = sp[2]; tp[3] = sp[3];
                continue;
              }
              uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
              for (int dy = -1; dy <= 1; ++dy) {
                const int ny = static_cast<int>(y) + dy;
                if (ny < 0 || ny >= static_cast<int>(placedH)) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                  const int nx = static_cast<int>(x) + dx;
                  if (nx < 0 || nx >= static_cast<int>(placedW)) continue;
                  const uint8_t* np = dst + (size_t(ny) * kAtlasSize + static_cast<uint32_t>(nx)) * 4u;
                  if (np[3] > 0u || (pass > 0 && (np[0] | np[1] | np[2]) != 0u)) {
                    sr += np[0]; sg += np[1]; sb += np[2]; ++cnt;
                  }
                }
              }
              if (cnt > 0u) {
                tp[0] = static_cast<uint8_t>(sr / cnt);
                tp[1] = static_cast<uint8_t>(sg / cnt);
                tp[2] = static_cast<uint8_t>(sb / cnt);
              } else {
                tp[0] = sp[0]; tp[1] = sp[1]; tp[2] = sp[2];
              }
              tp[3] = 0u;
            }
          }
          for (uint32_t y = 0; y < placedH; ++y) {
            std::memcpy(dst + size_t(y) * kAtlasSize * 4u,
                        tmp.data() + size_t(y) * placedW * 4u,
                        size_t(placedW) * 4u);
          }
        }
        // Clamp-extend edge pixels across unused 128x128 padding so mip levels 1..4 NEVER bleed transparent black!
        for (uint32_t y = 0; y < placedH; ++y) {
          const uint8_t* edgePx = dst + (size_t(y) * kAtlasSize + (placedW - 1u)) * 4u;
          for (uint32_t x = placedW; x < kAtlasSize; ++x) {
            std::memcpy(dst + (size_t(y) * kAtlasSize + x) * 4u, edgePx, 4u);
          }
        }
        for (uint32_t y = placedH; y < kAtlasSize; ++y) {
          std::memcpy(dst + size_t(y) * kAtlasSize * 4u,
                      dst + size_t(placedH - 1u) * kAtlasSize * 4u,
                      size_t(kAtlasSize) * 4u);
        }
      }
      // Cache raw 16x16 item pixel alpha for crisp 3D extrusion
      if (w <= 32 && h <= 32 && jarEntryPath.find("/item/") != std::string::npos) {
        ItemSpritePixels sp{};
        sp.w = w;
        sp.h = h;
        sp.rgba.assign(rgba.begin(), rgba.begin() + static_cast<ptrdiff_t>(size_t(w) * h * 4u));
        spritePixels_[jarEntryPath] = std::move(sp);
      }
      cache_.emplace(jarEntryPath, slice);
      return slice;
    }

    // Fallback colored layer
    const std::string fbKey = "__fb_" + std::to_string(fbR) + "_" + std::to_string(fbG) + "_" + std::to_string(fbB);
    slice = addSolidLayer(fbKey, fbR, fbG, fbB, 255);
    slice.valid = false;
    cache_.emplace(jarEntryPath, slice);
    return slice;
  }

  TexSlice loadFirstAvailable(const std::vector<std::string>& candidates,
                              uint8_t fbR = 190, uint8_t fbG = 190, uint8_t fbB = 190) {
    for (const auto& c : candidates) {
      if (jar_.hasEntry(c)) {
        return loadFromJar(c, fbR, fbG, fbB);
      }
    }
    return candidates.empty()
               ? addSolidLayer("__white__", 255, 255, 255, 255)
               : loadFromJar(candidates.front(), fbR, fbG, fbB);
  }

  struct ItemSpritePixels {
    uint32_t w = 16;
    uint32_t h = 16;
    std::vector<uint8_t> rgba;
  };

  const ItemSpritePixels* getSpritePixels(const std::string& jarEntryPath) const {
    auto it = spritePixels_.find(jarEntryPath);
    return (it != spritePixels_.end()) ? &it->second : nullptr;
  }

  EntityTextureAtlas finalize() {
    EntityTextureAtlas out{};
    out.width = kAtlasSize;
    out.height = kAtlasSize;
    out.layerCount = layerCount_;
    out.rgbaLayers = std::move(rgbaLayers_);
    return out;
  }

  // Allocate a blank white-transparent (255,255,255,0) 128x128 layer for dynamic glyph packing
  // so bilinear filtering & Alpha-to-Coverage produce zero dark fringes around colored sign text!
  uint32_t allocateBlankLayer() {
    const uint32_t layerIdx = layerCount_++;
    const size_t base = size_t(layerIdx) * kAtlasSize * kAtlasSize * 4u;
    rgbaLayers_.resize(size_t(layerCount_) * kAtlasSize * kAtlasSize * 4u, 0u);
    uint8_t* p = rgbaLayers_.data() + base;
    for (size_t i = 0; i < size_t(kAtlasSize) * kAtlasSize; ++i) {
      p[i * 4u + 0u] = 255u;
      p[i * 4u + 1u] = 255u;
      p[i * 4u + 2u] = 255u;
      p[i * 4u + 3u] = 0u;
    }
    return layerIdx;
  }

  uint8_t* layerPixels(uint32_t layerIdx) {
    return rgbaLayers_.data() + size_t(layerIdx) * kAtlasSize * kAtlasSize * 4u;
  }

  const uint8_t* layerPixels(uint32_t layerIdx) const {
    return rgbaLayers_.data() + size_t(layerIdx) * kAtlasSize * kAtlasSize * 4u;
  }

private:
  TexSlice addSolidLayer(const std::string& key, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second;
    const uint32_t layerIdx = layerCount_++;
    rgbaLayers_.resize(size_t(layerCount_) * kAtlasSize * kAtlasSize * 4u, 0u);
    uint8_t* dst = rgbaLayers_.data() + size_t(layerIdx) * kAtlasSize * kAtlasSize * 4u;
    for (uint32_t y = 0; y < 16u; ++y) {
      for (uint32_t x = 0; x < 16u; ++x) {
        const size_t p = (size_t(y) * kAtlasSize + x) * 4u;
        dst[p + 0] = r;
        dst[p + 1] = g;
        dst[p + 2] = b;
        dst[p + 3] = a;
      }
    }
    TexSlice s{};
    s.layer = layerIdx;
    s.uvRect[0] = 0.0f;
    s.uvRect[1] = 0.0f;
    s.uvRect[2] = 16.0f / static_cast<float>(kAtlasSize);
    s.uvRect[3] = 16.0f / static_cast<float>(kAtlasSize);
    s.origW = 16;
    s.origH = 16;
    s.valid = true;
    cache_.emplace(key, s);
    return s;
  }

  const JarArchive& jar_;
  uint32_t layerCount_ = 0;
  std::vector<uint8_t> rgbaLayers_;
  std::unordered_map<std::string, TexSlice> cache_;
  std::unordered_map<std::string, ItemSpritePixels> spritePixels_;
};

// ============================================================================
// Vanilla Minecraft ModelPart Box Geometry Builder
// ============================================================================
struct MeshBuilder {
  std::vector<EntityVertex>& verts;
  std::vector<uint32_t>& indices;
  uint32_t baseVertex = 0;

  void addQuad(const glm::vec3& p0, const glm::vec3& p1, const glm::vec3& p2, const glm::vec3& p3,
               const glm::vec2& uv0, const glm::vec2& uv1, const glm::vec2& uv2, const glm::vec2& uv3,
               const glm::vec3& normal) {
    const uint32_t v0 = static_cast<uint32_t>(verts.size()) - baseVertex;
    const glm::vec3 n = (glm::dot(normal, normal) > 1e-8f) ? glm::normalize(normal) : glm::vec3(0.0f, 1.0f, 0.0f);
    auto pushV = [&](const glm::vec3& p, const glm::vec2& uv) {
      EntityVertex ev{};
      ev.pos[0] = p.x; ev.pos[1] = p.y; ev.pos[2] = p.z;
      ev.normal[0] = n.x; ev.normal[1] = n.y; ev.normal[2] = n.z;
      ev.uv[0] = uv.x; ev.uv[1] = uv.y;
      verts.push_back(ev);
    };
    pushV(p0, uv0);
    pushV(p1, uv1);
    pushV(p2, uv2);
    pushV(p3, uv3);
    indices.push_back(v0 + 0u);
    indices.push_back(v0 + 1u);
    indices.push_back(v0 + 2u);
    indices.push_back(v0 + 0u);
    indices.push_back(v0 + 2u);
    indices.push_back(v0 + 3u);
  }

  // Exact vanilla Minecraft ModelPart.Cube builder!
  // pivot: MC pixel coords (x, y, z) where y=24 is ground, y=0 is 1.5 blocks up, -z is front
  // rotDeg: MC Euler angles in degrees (xRot, yRot, zRot) applied as Rz * Ry * Rx
  // boxOrigin: (ox, oy, oz) in pixels relative to pivot
  // boxSize: (dx, dy, dz) in pixels
  // u, v: UV origin in pixels on texture of size (texW, texH)
  void addMcBox(glm::vec3 pivot,
                glm::vec3 rotDeg,
                glm::vec3 boxOrigin,
                glm::vec3 boxSize,
                float inflate,
                float u, float v,
                float texW, float texH,
                bool mirror = false) {
    const float x0 = boxOrigin.x - inflate;
    const float y0 = boxOrigin.y - inflate;
    const float z0 = boxOrigin.z - inflate;
    const float x1 = boxOrigin.x + boxSize.x + inflate;
    const float y1 = boxOrigin.y + boxSize.y + inflate;
    const float z1 = boxOrigin.z + boxSize.z + inflate;

    glm::mat3 rot(1.0f);
    if (rotDeg.z != 0.0f) rot = rot * glm::mat3(glm::rotate(glm::mat4(1.0f), rotDeg.z * kDegToRad, glm::vec3(0, 0, 1)));
    if (rotDeg.y != 0.0f) rot = rot * glm::mat3(glm::rotate(glm::mat4(1.0f), rotDeg.y * kDegToRad, glm::vec3(0, 1, 0)));
    if (rotDeg.x != 0.0f) rot = rot * glm::mat3(glm::rotate(glm::mat4(1.0f), rotDeg.x * kDegToRad, glm::vec3(1, 0, 0)));

    auto toWorld = [&](float px, float py, float pz) -> glm::vec3 {
      const glm::vec3 m = pivot + rot * glm::vec3(px, py, pz);
      // Minecraft LivingEntityRenderer: scale(-1, -1, 1) + translate(0, -1.5, 0)
      return glm::vec3(-m.x / 16.0f, (24.0f - m.y) / 16.0f, m.z / 16.0f);
    };

    const float dx = boxSize.x;
    const float dy = boxSize.y;
    const float dz = boxSize.z;
    const float invW = 1.0f / std::max(1.0f, texW);
    const float invH = 1.0f / std::max(1.0f, texH);

    auto emitFace = [&](const glm::vec3& tl, const glm::vec3& tr,
                        const glm::vec3& br, const glm::vec3& bl,
                        float uA, float vA, float uB, float vB) {
      if (mirror) std::swap(uA, uB);
      const glm::vec2 uvTL(uA * invW, vA * invH);
      const glm::vec2 uvTR(uB * invW, vA * invH);
      const glm::vec2 uvBR(uB * invW, vB * invH);
      const glm::vec2 uvBL(uA * invW, vB * invH);
      const glm::vec3 n = glm::cross(bl - tl, tr - tl);
      addQuad(tl, bl, br, tr, uvTL, uvBL, uvBR, uvTR, n);
    };

    const glm::vec3 p000 = toWorld(x0, y0, z0);
    const glm::vec3 p100 = toWorld(x1, y0, z0);
    const glm::vec3 p010 = toWorld(x0, y1, z0);
    const glm::vec3 p110 = toWorld(x1, y1, z0);
    const glm::vec3 p001 = toWorld(x0, y0, z1);
    const glm::vec3 p101 = toWorld(x1, y0, z1);
    const glm::vec3 p011 = toWorld(x0, y1, z1);
    const glm::vec3 p111 = toWorld(x1, y1, z1);

    // 1. Front (-Z, z0)
    emitFace(p000, p100, p110, p010, u + dz, v + dz, u + dz + dx, v + dz + dy);
    // 2. Back (+Z, z1)
    emitFace(p101, p001, p011, p111, u + dz + dx + dz, v + dz, u + dz + dx + dz + dx, v + dz + dy);
    // 3. Mob's Right (x0 -> +wx)
    const float rU0 = mirror ? (u + dz + dx) : u;
    const float rU1 = mirror ? (u + dz + dx + dz) : (u + dz);
    emitFace(p001, p000, p010, p011, rU0, v + dz, rU1, v + dz + dy);
    // 4. Mob's Left (x1 -> -wx)
    const float lU0 = mirror ? u : (u + dz + dx);
    const float lU1 = mirror ? (u + dz) : (u + dz + dx + dz);
    emitFace(p100, p101, p111, p110, lU0, v + dz, lU1, v + dz + dy);
    // 5. Top (+Y, y0)
    emitFace(p001, p101, p100, p000, u + dz, v, u + dz + dx, v + dz);
    // 6. Bottom (-Y, y1)
    emitFace(p010, p110, p111, p011, u + dz + dx, v, u + dz + dx + dx, v + dz);
  }

  // Simple axis-aligned Y-up box in local blocks with explicit per-face UV [0..1]
  void addLocalBox(const glm::vec3& mn, const glm::vec3& mx,
                   float u0 = 0.0f, float v0 = 0.0f, float u1 = 1.0f, float v1 = 1.0f) {
    // +Z
    addQuad({mn.x, mx.y, mx.z}, {mn.x, mn.y, mx.z}, {mx.x, mn.y, mx.z}, {mx.x, mx.y, mx.z},
            {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, {0, 0, 1});
    // -Z
    addQuad({mx.x, mx.y, mn.z}, {mx.x, mn.y, mn.z}, {mn.x, mn.y, mn.z}, {mn.x, mx.y, mn.z},
            {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, {0, 0, -1});
    // +X
    addQuad({mx.x, mx.y, mx.z}, {mx.x, mn.y, mx.z}, {mx.x, mn.y, mn.z}, {mx.x, mx.y, mn.z},
            {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, {1, 0, 0});
    // -X
    addQuad({mn.x, mx.y, mn.z}, {mn.x, mn.y, mn.z}, {mn.x, mn.y, mx.z}, {mn.x, mx.y, mx.z},
            {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, {-1, 0, 0});
    // +Y
    addQuad({mn.x, mx.y, mn.z}, {mn.x, mx.y, mx.z}, {mx.x, mx.y, mx.z}, {mx.x, mx.y, mn.z},
            {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, {0, 1, 0});
    // -Y
    addQuad({mn.x, mn.y, mx.z}, {mn.x, mn.y, mn.z}, {mx.x, mn.y, mn.z}, {mx.x, mn.y, mx.z},
            {u0, v0}, {u0, v1}, {u1, v1}, {u1, v0}, {0, -1, 0});
  }
};

// ============================================================================
// Template Registry (each unique archetype built ONCE -> 1 instanced draw call)
// ============================================================================
class TemplateLibrary {
public:
  EntityRenderScene& scene;
  std::unordered_map<std::string, uint32_t> nameToId;

  explicit TemplateLibrary(EntityRenderScene& s) : scene(s) {}

  template <typename Fn>
  uint32_t getOrBuild(const std::string& key, Fn&& buildFn) {
    auto it = nameToId.find(key);
    if (it != nameToId.end()) return it->second;

    const uint32_t tplId = static_cast<uint32_t>(scene.templates.size());
    EntityMeshTemplate tpl{};
    tpl.vertexOffset = static_cast<uint32_t>(scene.vertices.size());
    tpl.indexOffset = static_cast<uint32_t>(scene.indices.size());
    tpl.debugName = key;

    MeshBuilder mb{scene.vertices, scene.indices, tpl.vertexOffset};
    buildFn(mb);

    tpl.indexCount = static_cast<uint32_t>(scene.indices.size()) - tpl.indexOffset;
    scene.templates.push_back(std::move(tpl));
    nameToId.emplace(key, tplId);
    return tplId;
  }

  // Build authentic 3D-extruded 16x16 pixel item sprite template (centered at 0,0,0, size 1x1x(1/16))
  uint32_t getOrBuildExtrudedItem(const std::string& key, const EntityAtlasBuilder::ItemSpritePixels* sp) {
    return getOrBuild(key, [&](MeshBuilder& mb) {
      constexpr float kHalfThick = 0.03125f; // 1/16 block thick
      if (!sp || sp->w == 0 || sp->h == 0 || sp->rgba.size() < size_t(sp->w) * sp->h * 4u) {
        // Simple double-sided textured card
        mb.addQuad({-0.5f, 0.5f, kHalfThick}, {-0.5f, -0.5f, kHalfThick},
                   {0.5f, -0.5f, kHalfThick}, {0.5f, 0.5f, kHalfThick},
                   {0, 0}, {0, 1}, {1, 1}, {1, 0}, {0, 0, 1});
        mb.addQuad({0.5f, 0.5f, -kHalfThick}, {0.5f, -0.5f, -kHalfThick},
                   {-0.5f, -0.5f, -kHalfThick}, {-0.5f, 0.5f, -kHalfThick},
                   {0, 0}, {0, 1}, {1, 1}, {1, 0}, {0, 0, -1});
        return;
      }
      // Front & Back crisp cutout quads
      mb.addQuad({-0.5f, 0.5f, kHalfThick}, {-0.5f, -0.5f, kHalfThick},
                 {0.5f, -0.5f, kHalfThick}, {0.5f, 0.5f, kHalfThick},
                 {0, 0}, {0, 1}, {1, 1}, {1, 0}, {0, 0, 1});
      mb.addQuad({0.5f, 0.5f, -kHalfThick}, {0.5f, -0.5f, -kHalfThick},
                 {-0.5f, -0.5f, -kHalfThick}, {-0.5f, 0.5f, -kHalfThick},
                 {1, 0}, {1, 1}, {0, 1}, {0, 0}, {0, 0, -1});
      // Extruded pixel perimeter rims (vanilla Minecraft ItemModelGenerator style!)
      const int W = static_cast<int>(sp->w);
      const int H = static_cast<int>(sp->h);
      const float invW = 1.0f / static_cast<float>(W);
      const float invH = 1.0f / static_cast<float>(H);
      auto isOpaque = [&](int x, int y) -> bool {
        if (x < 0 || y < 0 || x >= W || y >= H) return false;
        return sp->rgba[(size_t(y) * size_t(W) + size_t(x)) * 4u + 3u] >= 26u;
      };
      for (int y = 0; y < H; ++y) {
        const float yTop = 0.5f - static_cast<float>(y) * invH;
        const float yBot = 0.5f - static_cast<float>(y + 1) * invH;
        const float vMid = (static_cast<float>(y) + 0.5f) * invH;
        for (int x = 0; x < W; ++x) {
          if (!isOpaque(x, y)) continue;
          const float xL = -0.5f + static_cast<float>(x) * invW;
          const float xR = -0.5f + static_cast<float>(x + 1) * invW;
          const float uMid = (static_cast<float>(x) + 0.5f) * invW;
          const glm::vec2 uvC(uMid, vMid);
          if (!isOpaque(x - 1, y)) {
            mb.addQuad({xL, yTop, -kHalfThick}, {xL, yBot, -kHalfThick},
                       {xL, yBot, kHalfThick}, {xL, yTop, kHalfThick},
                       uvC, uvC, uvC, uvC, {-1, 0, 0});
          }
          if (!isOpaque(x + 1, y)) {
            mb.addQuad({xR, yTop, kHalfThick}, {xR, yBot, kHalfThick},
                       {xR, yBot, -kHalfThick}, {xR, yTop, -kHalfThick},
                       uvC, uvC, uvC, uvC, {1, 0, 0});
          }
          if (!isOpaque(x, y - 1)) {
            mb.addQuad({xL, yTop, -kHalfThick}, {xL, yTop, kHalfThick},
                       {xR, yTop, kHalfThick}, {xR, yTop, -kHalfThick},
                       uvC, uvC, uvC, uvC, {0, 1, 0});
          }
          if (!isOpaque(x, y + 1)) {
            mb.addQuad({xL, yBot, kHalfThick}, {xL, yBot, -kHalfThick},
                       {xR, yBot, -kHalfThick}, {xR, yBot, kHalfThick},
                       uvC, uvC, uvC, uvC, {0, -1, 0});
          }
        }
      }
    });
  }

  // Build 3D mini-block template centered at (-0.5..+0.5)^3 grouped by block texLayer!
  // Returns list of (templateId, blockTexLayer) pairs for a block state (usually 1..3 parts).
  struct BlockPartTemplate {
    uint32_t templateId = 0;
    uint32_t blockTexLayer = 0;
  };

  std::vector<BlockPartTemplate> getOrBuildBlockStateParts(uint16_t stateId, const AssetPack& assets) {
    auto it = blockPartsCache_.find(stateId);
    if (it != blockPartsCache_.end()) return it->second;

    std::vector<BlockPartTemplate> parts;
    if (stateId == 0u || stateId >= assets.blockInfos.size()) {
      return parts;
    }
    const BlockRenderInfo& bi = assets.blockInfos[stateId];
    if (bi.bakedQuadCount > 0u && bi.bakedQuadOffset + bi.bakedQuadCount <= assets.bakedQuads.size()) {
      // Group baked quads by texLayer so each texture layer becomes one instanced template
      std::unordered_map<uint32_t, std::vector<const BakedQuadGpu*>> byLayer;
      for (uint32_t qi = 0; qi < bi.bakedQuadCount; ++qi) {
        const BakedQuadGpu& q = assets.bakedQuads[bi.bakedQuadOffset + qi];
        byLayer[q.texLayer & 0xFFFu].push_back(&q);
      }
      for (const auto& [layer, quads] : byLayer) {
        const std::string key = "blk_" + std::to_string(stateId) + "_t" + std::to_string(layer);
        const uint32_t tid = getOrBuild(key, [&](MeshBuilder& mb) {
          for (const BakedQuadGpu* q : quads) {
            const glm::vec3 p0(q->pos[0][0] - 0.5f, q->pos[0][1] - 0.5f, q->pos[0][2] - 0.5f);
            const glm::vec3 p1(q->pos[1][0] - 0.5f, q->pos[1][1] - 0.5f, q->pos[1][2] - 0.5f);
            const glm::vec3 p2(q->pos[2][0] - 0.5f, q->pos[2][1] - 0.5f, q->pos[2][2] - 0.5f);
            const glm::vec3 p3(q->pos[3][0] - 0.5f, q->pos[3][1] - 0.5f, q->pos[3][2] - 0.5f);
            const glm::vec3 n = glm::cross(p1 - p0, p2 - p0);
            mb.addQuad(p0, p1, p2, p3,
                       {q->uv[0][0], q->uv[0][1]}, {q->uv[1][0], q->uv[1][1]},
                       {q->uv[2][0], q->uv[2][1]}, {q->uv[3][0], q->uv[3][1]}, n);
          }
        });
        parts.push_back({tid, layer});
      }
    } else {
      // Simple 6-face cube using bi.faceTex[0..2]
      const uint32_t fTex[6] = {
          bi.faceTex[0] & 0xFFFu,         // 0: +X
          (bi.faceTex[0] >> 16u) & 0xFFFu,// 1: -X
          bi.faceTex[1] & 0xFFFu,         // 2: +Y
          (bi.faceTex[1] >> 16u) & 0xFFFu,// 3: -Y
          bi.faceTex[2] & 0xFFFu,         // 4: +Z
          (bi.faceTex[2] >> 16u) & 0xFFFu,// 5: -Z
      };
      std::unordered_map<uint32_t, std::vector<int>> byLayer;
      for (int d = 0; d < 6; ++d) byLayer[fTex[d]].push_back(d);
      for (const auto& [layer, dirs] : byLayer) {
        const std::string key = "cube_" + std::to_string(stateId) + "_t" + std::to_string(layer);
        const uint32_t tid = getOrBuild(key, [&](MeshBuilder& mb) {
          for (int d : dirs) {
            if (d == 0) mb.addQuad({0.5f,0.5f,0.5f},{0.5f,-0.5f,0.5f},{0.5f,-0.5f,-0.5f},{0.5f,0.5f,-0.5f},{0,0},{0,1},{1,1},{1,0},{1,0,0});
            else if (d == 1) mb.addQuad({-0.5f,0.5f,-0.5f},{-0.5f,-0.5f,-0.5f},{-0.5f,-0.5f,0.5f},{-0.5f,0.5f,0.5f},{0,0},{0,1},{1,1},{1,0},{-1,0,0});
            else if (d == 2) mb.addQuad({-0.5f,0.5f,-0.5f},{-0.5f,0.5f,0.5f},{0.5f,0.5f,0.5f},{0.5f,0.5f,-0.5f},{0,0},{0,1},{1,1},{1,0},{0,1,0});
            else if (d == 3) mb.addQuad({-0.5f,-0.5f,0.5f},{-0.5f,-0.5f,-0.5f},{0.5f,-0.5f,-0.5f},{0.5f,-0.5f,0.5f},{0,0},{0,1},{1,1},{1,0},{0,-1,0});
            else if (d == 4) mb.addQuad({-0.5f,0.5f,0.5f},{-0.5f,-0.5f,0.5f},{0.5f,-0.5f,0.5f},{0.5f,0.5f,0.5f},{0,0},{0,1},{1,1},{1,0},{0,0,1});
            else if (d == 5) mb.addQuad({0.5f,0.5f,-0.5f},{0.5f,-0.5f,-0.5f},{-0.5f,-0.5f,-0.5f},{-0.5f,0.5f,-0.5f},{0,0},{0,1},{1,1},{1,0},{0,0,-1});
          }
        });
        parts.push_back({tid, layer});
      }
    }
    blockPartsCache_.emplace(stateId, parts);
    return parts;
  }

private:
  std::unordered_map<uint16_t, std::vector<BlockPartTemplate>> blockPartsCache_;
};

// ============================================================================
// Vanilla Mob & Entity Template Builders
// ============================================================================
uint32_t buildCreeperTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("creeper", [](MeshBuilder& mb) {
    mb.addMcBox({0, 6, 0}, {0, 0, 0}, {-4, -8, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, 6, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.0f, 16, 16, 64, 32);
    mb.addMcBox({-2, 18, 4}, {0, 0, 0}, {-2, 0, -2}, {4, 6, 4}, 0.0f, 0, 16, 64, 32);
    mb.addMcBox({2, 18, 4}, {0, 0, 0}, {-2, 0, -2}, {4, 6, 4}, 0.0f, 0, 16, 64, 32);
    mb.addMcBox({-2, 18, -4}, {0, 0, 0}, {-2, 0, -2}, {4, 6, 4}, 0.0f, 0, 16, 64, 32);
    mb.addMcBox({2, 18, -4}, {0, 0, 0}, {-2, 0, -2}, {4, 6, 4}, 0.0f, 0, 16, 64, 32);
  });
}

uint32_t buildFoxTpl(TemplateLibrary& lib, bool sitting, bool sleeping) {
  const std::string key = sleeping ? "fox_sleep" : (sitting ? "fox_sit" : "fox");
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    if (sleeping) {
      // Curled up sleeping fox on ground
      mb.addMcBox({0, 21, 0}, {90, 0, 0}, {-3, -5, -3}, {6, 11, 6}, 0.0f, 24, 15, 48, 32);
      mb.addMcBox({-2, 21, -5}, {0, 45, 0}, {-3, -3, -3}, {8, 6, 6}, 0.0f, 1, 5, 48, 32);
      mb.addMcBox({-2, 21, -5}, {0, 45, 0}, {-1, 1, -6}, {4, 2, 3}, 0.0f, 6, 18, 48, 32);
      mb.addMcBox({2, 21.5f, 3}, {90, 50, 0}, {-2, 0, -1}, {4, 9, 5}, 0.0f, 30, 0, 48, 32);
      return;
    }
    const glm::vec3 headPiv = sitting ? glm::vec3(-1.0f, 13.0f, -2.5f) : glm::vec3(-1.0f, 16.5f, -3.0f);
    mb.addMcBox(headPiv, {0, 0, 0}, {-3, -2, -5}, {8, 6, 6}, 0.0f, 1, 5, 48, 32);
    mb.addMcBox(headPiv, {0, 0, 0}, {-3, -4, -4}, {2, 2, 1}, 0.0f, 8, 1, 48, 32);
    mb.addMcBox(headPiv, {0, 0, 0}, {3, -4, -4}, {2, 2, 1}, 0.0f, 15, 1, 48, 32);
    mb.addMcBox(headPiv, {0, 0, 0}, {-1, 2, -8}, {4, 2, 3}, 0.0f, 6, 18, 48, 32);

    if (sitting) {
      mb.addMcBox({0, 16, -2}, {45, 0, 0}, {-3, 0, -3}, {6, 11, 6}, 0.0f, 24, 15, 48, 32);
      mb.addMcBox({0, 21.5f, 5}, {85, 0, 0}, {-2, 0, -2}, {4, 9, 5}, 0.0f, 30, 0, 48, 32);
      mb.addMcBox({-2, 18, -3}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 4, 24, 48, 32);
      mb.addMcBox({2, 18, -3}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 13, 24, 48, 32);
      mb.addMcBox({-2, 22, 2}, {-70, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 4, 24, 48, 32);
      mb.addMcBox({2, 22, 2}, {-70, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 13, 24, 48, 32);
    } else {
      mb.addMcBox({0, 16, -6}, {90, 0, 0}, {-3, 3, -3}, {6, 11, 6}, 0.0f, 24, 15, 48, 32);
      mb.addMcBox({0, 16.5f, 8}, {90, 0, 0}, {-2, 0, -2.5f}, {4, 9, 5}, 0.0f, 30, 0, 48, 32);
      mb.addMcBox({-2, 18, 6}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 4, 24, 48, 32);
      mb.addMcBox({2, 18, 6}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 13, 24, 48, 32);
      mb.addMcBox({-2, 18, -1}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 4, 24, 48, 32);
      mb.addMcBox({2, 18, -1}, {0, 0, 0}, {-1, 0, -1}, {2, 6, 2}, 0.0f, 13, 24, 48, 32);
    }
  });
}

uint32_t buildGoatTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("goat", [](MeshBuilder& mb) {
    // Body + wool coat
    mb.addMcBox({0, 24, 0}, {0, 0, 0}, {-4, -17, -7}, {9, 11, 16}, 0.0f, 1, 1, 64, 64);
    mb.addMcBox({0, 24, 0}, {0, 0, 0}, {-5, -18, -8}, {10, 11, 16}, 0.0f, 0, 28, 64, 64);
    // Head tilted down slightly (vanilla goat pose)
    mb.addMcBox({1, 14, -8}, {55, 0, 0}, {-3, -6, -8}, {5, 7, 10}, 0.0f, 34, 46, 64, 64);
    mb.addMcBox({1, 14, -8}, {0, 0, 0}, {-2.5f, -10, -2}, {2, 7, 2}, 0.0f, 12, 55, 64, 64);
    mb.addMcBox({1, 14, -8}, {0, 0, 0}, {0.5f, -10, -2}, {2, 7, 2}, 0.0f, 12, 55, 64, 64);
    mb.addMcBox({1, 14, -8}, {0, 0, 0}, {-6, -4, -2}, {3, 2, 1}, 0.0f, 2, 61, 64, 64);
    mb.addMcBox({1, 14, -8}, {0, 0, 0}, {3, -4, -2}, {3, 2, 1}, 0.0f, 2, 61, 64, 64, true);
    mb.addMcBox({1, 14, -8}, {0, 0, 0}, {-0.5f, 0, -6}, {1, 4, 2}, 0.0f, 23, 52, 64, 64);
    // 4 legs
    mb.addMcBox({-3, 14, 4}, {0, 0, 0}, {0, 0, 0}, {3, 10, 3}, 0.0f, 36, 29, 64, 64);
    mb.addMcBox({1, 14, 4}, {0, 0, 0}, {0, 0, 0}, {3, 10, 3}, 0.0f, 49, 29, 64, 64);
    mb.addMcBox({-3, 14, -6}, {0, 0, 0}, {0, 0, 0}, {3, 10, 3}, 0.0f, 49, 2, 64, 64);
    mb.addMcBox({1, 14, -6}, {0, 0, 0}, {0, 0, 0}, {3, 10, 3}, 0.0f, 35, 2, 64, 64);
  });
}

uint32_t buildLlamaTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("llama", [](MeshBuilder& mb) {
    // Head + long neck + 2 ears (128x64 vanilla LlamaModel)
    mb.addMcBox({0, 7, -6}, {0, 0, 0}, {-2, -14, -10}, {4, 4, 9}, 0.0f, 0, 0, 128, 64);
    mb.addMcBox({0, 7, -6}, {0, 0, 0}, {-4, -16, -6}, {8, 18, 6}, 0.0f, 0, 14, 128, 64);
    mb.addMcBox({0, 7, -6}, {0, 0, 0}, {-4, -19, -4}, {3, 3, 2}, 0.0f, 17, 0, 128, 64);
    mb.addMcBox({0, 7, -6}, {0, 0, 0}, {1, -19, -4}, {3, 3, 2}, 0.0f, 17, 0, 128, 64);
    // Body rotated 90 deg
    mb.addMcBox({0, 5, 2}, {90, 0, 0}, {-6, -10, -7}, {12, 18, 10}, 0.0f, 29, 0, 128, 64);
    // 4 Legs
    mb.addMcBox({-3.5f, 10, 6}, {0, 0, 0}, {-2, 0, -2}, {4, 14, 4}, 0.0f, 29, 29, 128, 64);
    mb.addMcBox({3.5f, 10, 6}, {0, 0, 0}, {-2, 0, -2}, {4, 14, 4}, 0.0f, 29, 29, 128, 64);
    mb.addMcBox({-3.5f, 10, -5}, {0, 0, 0}, {-2, 0, -2}, {4, 14, 4}, 0.0f, 29, 29, 128, 64);
    mb.addMcBox({3.5f, 10, -5}, {0, 0, 0}, {-2, 0, -2}, {4, 14, 4}, 0.0f, 29, 29, 128, 64);
  });
}

uint32_t buildMagmaCubeTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("magma_cube", [](MeshBuilder& mb) {
    // Authentic 26.2 64x64 magmacube.png layout:
    // Slices 0..3 at u=0, v=i*9 (slice 2 has orange eyes, slice 3 has yellow eyes)
    // Slices 4..7 at u=32, v=(i-4)*9; glowing lava core 4x4x4 at (24, 40)
    for (int i = 0; i < 8; ++i) {
      const float u = (i < 4) ? 0.0f : 32.0f;
      const float v = static_cast<float>((i & 3) * 9);
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4.0f, static_cast<float>(16 + i), -4.0f}, {8, 1, 8},
                  0.0f, u, v, 64, 64);
    }
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-2, 18, -2}, {4, 4, 4}, 0.0f, 24, 40, 64, 64);
  });
}

uint32_t buildSlimeTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("slime", [](MeshBuilder& mb) {
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-3, 17, -3}, {6, 6, 6}, 0.0f, 0, 16, 64, 32);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-3.25f, 18, -3.5f}, {2, 2, 2}, 0.0f, 32, 0, 64, 32);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {1.25f, 18, -3.5f}, {2, 2, 2}, 0.0f, 32, 4, 64, 32);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {0, 21, -3.5f}, {1, 1, 1}, 0.0f, 32, 8, 64, 32);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 16, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 32);
  });
}

uint32_t buildBipedTpl(TemplateLibrary& lib, bool zombieArms, bool piglinHead, bool isBaby) {
  const std::string key = std::string("biped") + (zombieArms ? "_z" : "") + (piglinHead ? "_p" : "") + (isBaby ? "_b" : "");
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    const float headS = isBaby ? 1.5f : 1.0f;
    if (piglinHead) {
      // Authentic Piglin / Zombified Piglin wide 10x8x8 head + protruding 4x4x1 snout + floppy ears!
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-5 * headS, -8 * headS, -4 * headS}, {10 * headS, 8 * headS, 8 * headS}, 0.0f, 0, 0, 64, 64);
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-2 * headS, -4 * headS, -5 * headS}, {4 * headS, 4 * headS, 1 * headS}, 0.0f, 31, 1, 64, 64);
      mb.addMcBox({-4.5f * headS, -6 * headS, 0}, {0, 0, 30}, {-0.5f, 0, -2}, {1, 5, 4}, 0.0f, 39, 6, 64, 64);
      mb.addMcBox({4.5f * headS, -6 * headS, 0}, {0, 0, -30}, {-0.5f, 0, -2}, {1, 5, 4}, 0.0f, 51, 6, 64, 64);
    } else {
      // Standard Humanoid 8x8x8 head + hat layer
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4 * headS, -8 * headS, -4 * headS}, {8 * headS, 8 * headS, 8 * headS}, 0.0f, 0, 0, 64, 64);
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4 * headS, -8 * headS, -4 * headS}, {8 * headS, 8 * headS, 8 * headS}, 0.45f, 32, 0, 64, 64);
    }
    // Torso + jacket
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.0f, 16, 16, 64, 64);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.25f, 16, 32, 64, 64);
    // Arms
    const float armPitch = zombieArms ? -85.0f : 0.0f;
    mb.addMcBox({-5, 2, 0}, {armPitch, 0, 0}, {-3, -2, -2}, {4, 12, 4}, 0.0f, 40, 16, 64, 64);
    mb.addMcBox({5, 2, 0}, {armPitch, 0, 0}, {-1, -2, -2}, {4, 12, 4}, 0.0f, 32, 48, 64, 64);
    // Legs
    mb.addMcBox({-1.9f, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.0f, 0, 16, 64, 64);
    mb.addMcBox({1.9f, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.0f, 16, 48, 64, 64);
  });
}

uint32_t buildSkeletonTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("skeleton", [](MeshBuilder& mb) {
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, -8, -4}, {8, 8, 8}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.0f, 16, 16, 64, 32);
    mb.addMcBox({-5, 2, 0}, {-15, 0, 0}, {-1, -2, -1}, {2, 12, 2}, 0.0f, 40, 16, 64, 32);
    mb.addMcBox({5, 2, 0}, {-15, 0, 0}, {-1, -2, -1}, {2, 12, 2}, 0.0f, 40, 16, 64, 32, true);
    mb.addMcBox({-2, 12, 0}, {0, 0, 0}, {-1, 0, -1}, {2, 12, 2}, 0.0f, 0, 16, 64, 32);
    mb.addMcBox({2, 12, 0}, {0, 0, 0}, {-1, 0, -1}, {2, 12, 2}, 0.0f, 0, 16, 64, 32, true);
  });
}

uint32_t buildVillagerLikeTpl(TemplateLibrary& lib, bool crossedArms, bool illagerArms, float extraInflate = 0.0f) {
  const std::string key = std::string("villager") + (crossedArms ? "_c" : (illagerArms ? "_i" : "_z")) +
                          (extraInflate > 0.0f ? "_ov" : "");
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, -10, -4}, {8, 10, 8}, extraInflate, 0, 0, 64, 64);
    if (extraInflate <= 0.0f) {
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-1, -3, -6}, {2, 4, 2}, 0.0f, 24, 0, 64, 64);
    }
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -3}, {8, 12, 6}, extraInflate, 16, 20, 64, 64);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -3}, {8, 20, 6}, 0.5f + extraInflate, 0, 38, 64, 64);
    if (crossedArms) {
      mb.addMcBox({0, 3, -1}, {-43, 0, 0}, {-8, -2, -2}, {4, 8, 4}, extraInflate, 44, 22, 64, 64);
      mb.addMcBox({0, 3, -1}, {-43, 0, 0}, {4, -2, -2}, {4, 8, 4}, extraInflate, 44, 22, 64, 64, true);
      mb.addMcBox({0, 3, -1}, {-43, 0, 0}, {-4, 2, -2}, {8, 4, 4}, extraInflate, 40, 38, 64, 64);
    } else if (illagerArms) {
      mb.addMcBox({-5, 2, 0}, {-45, 0, 0}, {-3, -2, -2}, {4, 12, 4}, extraInflate, 40, 46, 64, 64);
      mb.addMcBox({5, 2, 0}, {-35, 0, 0}, {-1, -2, -2}, {4, 12, 4}, extraInflate, 40, 46, 64, 64, true);
    } else {
      // Zombie villager outstretched arms
      mb.addMcBox({-5, 2, 0}, {-85, 0, 0}, {-3, -2, -2}, {4, 12, 4}, extraInflate, 44, 22, 64, 64);
      mb.addMcBox({5, 2, 0}, {-85, 0, 0}, {-1, -2, -2}, {4, 12, 4}, extraInflate, 44, 22, 64, 64, true);
    }
    mb.addMcBox({-2, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, extraInflate, 0, 22, 64, 64);
    mb.addMcBox({2, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, extraInflate, 0, 22, 64, 64, true);
  });
}

uint32_t buildGuardianTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("guardian", [](MeshBuilder& mb) {
    // Central cube body + side/top/bottom plates
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-6, -6, -8}, {12, 12, 16}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-8, -6, -6}, {2, 12, 12}, 0.0f, 0, 28, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {6, -6, -6}, {2, 12, 12}, 0.0f, 0, 28, 64, 64, true);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-6, -8, -6}, {12, 2, 12}, 0.0f, 16, 40, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-6, 6, -6}, {12, 2, 12}, 0.0f, 16, 40, 64, 64);
    // Eye
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-1, -1, -8.25f}, {2, 2, 1}, 0.0f, 8, 0, 64, 64);
    // 3-segment tail + fin
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-2, -2, 7}, {4, 4, 8}, 0.0f, 40, 0, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-1.5f, -1.5f, 14}, {3, 3, 7}, 0.0f, 0, 54, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-1, -1, 20}, {2, 2, 6}, 0.0f, 41, 32, 64, 64);
    mb.addMcBox({0, 16, 0}, {0, 0, 0}, {-0.5f, -4.5f, 23}, {1, 9, 9}, 0.0f, 25, 19, 64, 64);
    // 12 spikes (vanilla GuardianModel angles)
    const glm::vec3 spikePos[12] = {
        {0, 10, -7}, {0, 10, 7}, {-7, 10, 0}, {7, 10, 0},
        {0, 22, -7}, {0, 22, 7}, {-7, 22, 0}, {7, 22, 0},
        {-7, 16, -7}, {7, 16, -7}, {-7, 16, 7}, {7, 16, 7},
    };
    const glm::vec3 spikeRot[12] = {
        {-45, 0, 0}, {45, 0, 0}, {0, 0, -45}, {0, 0, 45},
        {-135, 0, 0}, {135, 0, 0}, {0, 0, -135}, {0, 0, 135},
        {-90, 0, -45}, {-90, 0, 45}, {90, 0, -45}, {90, 0, 45},
    };
    for (int i = 0; i < 12; ++i) {
      mb.addMcBox(spikePos[i], spikeRot[i], {-1, -7, -1}, {2, 9, 2}, 0.0f, 0, 0, 64, 64);
    }
  });
}

uint32_t buildPandaTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("panda", [](MeshBuilder& mb) {
    // Chunky panda body
    mb.addMcBox({0, 10, 0}, {90, 0, 0}, {-9.5f, -13, -6.5f}, {19, 26, 13}, 0.0f, 0, 25, 64, 64);
    // Head + snout + 2 round ears
    mb.addMcBox({0, 11.5f, -17}, {0, 0, 0}, {-6.5f, -5, -4}, {13, 10, 9}, 0.0f, 0, 6, 64, 64);
    mb.addMcBox({0, 11.5f, -17}, {0, 0, 0}, {-3.5f, 0, -6}, {7, 5, 2}, 0.0f, 45, 16, 64, 64);
    mb.addMcBox({0, 11.5f, -17}, {0, 0, 0}, {-8.5f, -8, -1}, {5, 4, 1}, 0.0f, 52, 25, 64, 64);
    mb.addMcBox({0, 11.5f, -17}, {0, 0, 0}, {3.5f, -8, -1}, {5, 4, 1}, 0.0f, 52, 25, 64, 64);
    // 4 thick legs
    mb.addMcBox({-5.5f, 15, 9}, {0, 0, 0}, {-3, 0, -3}, {6, 9, 6}, 0.0f, 40, 0, 64, 64);
    mb.addMcBox({5.5f, 15, 9}, {0, 0, 0}, {-3, 0, -3}, {6, 9, 6}, 0.0f, 40, 0, 64, 64);
    mb.addMcBox({-5.5f, 15, -9}, {0, 0, 0}, {-3, 0, -3}, {6, 9, 6}, 0.0f, 40, 0, 64, 64);
    mb.addMcBox({5.5f, 15, -9}, {0, 0, 0}, {-3, 0, -3}, {6, 9, 6}, 0.0f, 40, 0, 64, 64);
  });
}

uint32_t buildWolfTpl(TemplateLibrary& lib, bool sitting, float extraInflate = 0.0f) {
  const std::string key = std::string(sitting ? "wolf_sit" : "wolf") + (extraInflate > 0.0f ? "_ov" : "");
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    // Head + snout + ears
    const glm::vec3 hp(-1, 13.5f, -7);
    mb.addMcBox(hp, {0, 0, 0}, {-2, -3, -2}, {6, 6, 4}, extraInflate, 0, 0, 64, 32);
    mb.addMcBox(hp, {0, 0, 0}, {-2, -5, 0}, {2, 2, 1}, extraInflate, 16, 14, 64, 32);
    mb.addMcBox(hp, {0, 0, 0}, {2, -5, 0}, {2, 2, 1}, extraInflate, 16, 14, 64, 32);
    mb.addMcBox(hp, {0, 0, 0}, {-0.5f, 0, -5}, {3, 3, 4}, extraInflate, 0, 10, 64, 32);
    if (sitting) {
      mb.addMcBox({-1, 16, -3}, {72, 0, 0}, {-3, -3, -3}, {8, 6, 7}, extraInflate, 21, 0, 64, 32);
      mb.addMcBox({0, 18, 0}, {45, 0, 0}, {-3, -2, -3}, {6, 9, 6}, extraInflate, 18, 14, 64, 32);
      mb.addMcBox({-1, 21, 6}, {98, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 9, 18, 64, 32);
      mb.addMcBox({-2.5f, 22, 2}, {-78, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
      mb.addMcBox({0.5f, 22, 2}, {-78, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
      mb.addMcBox({-2.5f, 17, -4}, {-15, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
      mb.addMcBox({0.5f, 17, -4}, {-15, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
    } else {
      mb.addMcBox({-1, 14, -3}, {90, 0, 0}, {-3, -3, -3}, {8, 6, 7}, extraInflate, 21, 0, 64, 32);
      mb.addMcBox({0, 14, 2}, {90, 0, 0}, {-3, -2, -3}, {6, 9, 6}, extraInflate, 18, 14, 64, 32);
      mb.addMcBox({-1, 12, 8}, {45, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 9, 18, 64, 32);
      mb.addMcBox({-2.5f, 16, 7}, {0, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
      mb.addMcBox({0.5f, 16, 7}, {0, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
      mb.addMcBox({-2.5f, 16, -4}, {0, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
      mb.addMcBox({0.5f, 16, -4}, {0, 0, 0}, {0, 0, -1}, {2, 8, 2}, extraInflate, 0, 18, 64, 32);
    }
  });
}

uint32_t buildArmorStandTpl(TemplateLibrary& lib, bool basePlate, bool showArms) {
  const std::string key = std::string("armor_stand") + (basePlate ? "_b" : "") + (showArms ? "_a" : "");
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    if (basePlate) {
      mb.addMcBox({0, 24, 0}, {0, 0, 0}, {-6, -1, -6}, {12, 1, 12}, 0.0f, 0, 32, 64, 64);
    }
    mb.addMcBox({0, 1, 0}, {0, 0, 0}, {-1, -7, -1}, {2, 7, 2}, 0.0f, 0, 0, 64, 64);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-6, 0, -1.5f}, {12, 3, 3}, 0.0f, 0, 26, 64, 64);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-3, 3, -1}, {2, 7, 2}, 0.0f, 16, 0, 64, 64);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {1, 3, -1}, {2, 7, 2}, 0.0f, 48, 16, 64, 64);
    mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 10, -1}, {8, 2, 2}, 0.0f, 0, 48, 64, 64);
    mb.addMcBox({-1.9f, 12, 0}, {0, 0, 0}, {-1, 0, -1}, {2, 11, 2}, 0.0f, 8, 0, 64, 64);
    mb.addMcBox({1.9f, 12, 0}, {0, 0, 0}, {-1, 0, -1}, {2, 11, 2}, 0.0f, 40, 16, 64, 64);
    if (showArms) {
      mb.addMcBox({-5, 2, 0}, {-15, 0, 10}, {-2, -2, -1}, {2, 12, 2}, 0.0f, 24, 0, 64, 64);
      mb.addMcBox({5, 2, 0}, {-10, 0, -10}, {0, -2, -1}, {2, 12, 2}, 0.0f, 32, 16, 64, 64);
    }
  });
}

// Reusable Humanoid Armor Templates (64x32 equipment/humanoid & humanoid_leggings UV!)
uint32_t buildArmorSlotTpl(TemplateLibrary& lib, int slot) {
  const std::string key = "armor_slot_" + std::to_string(slot);
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    if (slot == 3) { // Helmet
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, -8, -4}, {8, 8, 8}, 0.85f, 0, 0, 64, 32);
    } else if (slot == 2) { // Chestplate
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.75f, 16, 16, 64, 32);
      mb.addMcBox({-5, 2, 0}, {0, 0, 0}, {-3, -2, -2}, {4, 12, 4}, 0.75f, 40, 16, 64, 32);
      mb.addMcBox({5, 2, 0}, {0, 0, 0}, {-1, -2, -2}, {4, 12, 4}, 0.75f, 40, 16, 64, 32, true);
    } else if (slot == 1) { // Leggings (layer 2)
      mb.addMcBox({0, 0, 0}, {0, 0, 0}, {-4, 0, -2}, {8, 12, 4}, 0.45f, 16, 16, 64, 32);
      mb.addMcBox({-1.9f, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.45f, 0, 16, 64, 32);
      mb.addMcBox({1.9f, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.45f, 0, 16, 64, 32, true);
    } else if (slot == 0) { // Boots
      mb.addMcBox({-1.9f, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.75f, 0, 16, 64, 32);
      mb.addMcBox({1.9f, 12, 0}, {0, 0, 0}, {-2, 0, -2}, {4, 12, 4}, 0.75f, 0, 16, 64, 32, true);
    }
  });
}

// Item Frame Templates (centered at 0,0,0 facing +Z; total thickness 1/16 = [-0.03125..+0.03125])
uint32_t buildItemFrameWoodRimTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("item_frame_rim", [](MeshBuilder& mb) {
    constexpr float o = 6.0f / 16.0f; // 0.375
    constexpr float i = 5.0f / 16.0f; // 0.3125
    constexpr float z0 = -0.5f / 16.0f;
    constexpr float z1 = +0.5f / 16.0f;
    // Top, Bottom, Left, Right wooden border bars
    mb.addLocalBox({-o,  i, z0}, { o,  o, z1}, 0.125f, 0.125f, 0.875f, 0.1875f);
    mb.addLocalBox({-o, -o, z0}, { o, -i, z1}, 0.125f, 0.8125f, 0.875f, 0.875f);
    mb.addLocalBox({-o, -i, z0}, {-i,  i, z1}, 0.125f, 0.1875f, 0.1875f, 0.8125f);
    mb.addLocalBox({ i, -i, z0}, { o,  i, z1}, 0.8125f, 0.1875f, 0.875f, 0.8125f);
  });
}

uint32_t buildItemFrameBackTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("item_frame_back", [](MeshBuilder& mb) {
    constexpr float i = 5.0f / 16.0f;
    constexpr float z0 = -0.5f / 16.0f;
    constexpr float z1 = 0.0f;
    mb.addLocalBox({-i, -i, z0}, {i, i, z1}, 0.1875f, 0.1875f, 0.8125f, 0.8125f);
  });
}

// Common additional vanilla entities
uint32_t buildQuadrupedTpl(TemplateLibrary& lib, const std::string& key,
                           glm::vec3 headBox, glm::vec3 headPiv, glm::vec2 headUv,
                           glm::vec3 bodyBox, glm::vec3 bodyPiv, glm::vec2 bodyUv,
                           glm::vec3 legBox, float legX, float legZ0, float legZ1, float legY, glm::vec2 legUv,
                           float texW, float texH) {
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    mb.addMcBox(headPiv, {0, 0, 0}, {-headBox.x * 0.5f, -headBox.y * 0.5f, -headBox.z}, headBox, 0.0f, headUv.x, headUv.y, texW, texH);
    mb.addMcBox(bodyPiv, {90, 0, 0}, {-bodyBox.x * 0.5f, -bodyBox.y * 0.5f, -bodyBox.z * 0.5f}, bodyBox, 0.0f, bodyUv.x, bodyUv.y, texW, texH);
    mb.addMcBox({-legX, legY, legZ0}, {0, 0, 0}, {-legBox.x * 0.5f, 0, -legBox.z * 0.5f}, legBox, 0.0f, legUv.x, legUv.y, texW, texH);
    mb.addMcBox({ legX, legY, legZ0}, {0, 0, 0}, {-legBox.x * 0.5f, 0, -legBox.z * 0.5f}, legBox, 0.0f, legUv.x, legUv.y, texW, texH);
    mb.addMcBox({-legX, legY, legZ1}, {0, 0, 0}, {-legBox.x * 0.5f, 0, -legBox.z * 0.5f}, legBox, 0.0f, legUv.x, legUv.y, texW, texH);
    mb.addMcBox({ legX, legY, legZ1}, {0, 0, 0}, {-legBox.x * 0.5f, 0, -legBox.z * 0.5f}, legBox, 0.0f, legUv.x, legUv.y, texW, texH);
  });
}

uint32_t buildMinecartTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("minecart", [](MeshBuilder& mb) {
    // 5-wall vanilla Minecart (20x10x16 px)
    mb.addMcBox({0, 23, 0}, {0, 0, 0}, {-10, -1, -8}, {20, 2, 16}, 0.0f, 0, 10, 64, 32);
    mb.addMcBox({0, 18, -7}, {0, 0, 0}, {-8, -4, -1}, {16, 8, 2}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({0, 18, 7}, {0, 0, 0}, {-8, -4, -1}, {16, 8, 2}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({-9, 18, 0}, {0, 0, 0}, {-1, -4, -8}, {2, 8, 16}, 0.0f, 0, 0, 64, 32);
    mb.addMcBox({9, 18, 0}, {0, 0, 0}, {-1, -4, -8}, {2, 8, 16}, 0.0f, 0, 0, 64, 32);
  });
}

uint32_t buildBoatTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("boat", [](MeshBuilder& mb) {
    mb.addMcBox({0, 22, 0}, {0, 0, 0}, {-14, -1, -9}, {28, 3, 18}, 0.0f, 0, 0, 128, 64);
    mb.addMcBox({0, 18, -8}, {0, 0, 0}, {-14, -3, -1}, {28, 6, 2}, 0.0f, 0, 35, 128, 64);
    mb.addMcBox({0, 18, 8}, {0, 0, 0}, {-14, -3, -1}, {28, 6, 2}, 0.0f, 0, 43, 128, 64);
    mb.addMcBox({-13, 18, 0}, {0, 0, 0}, {-1, -3, -7}, {2, 6, 14}, 0.0f, 0, 19, 128, 64);
    mb.addMcBox({13, 18, 0}, {0, 0, 0}, {-1, -3, -7}, {2, 6, 14}, 0.0f, 0, 27, 128, 64);
  });
}

uint32_t buildFallbackBoxTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("fallback_box", [](MeshBuilder& mb) {
    mb.addLocalBox({-0.3f, 0.0f, -0.3f}, {0.3f, 0.8f, 0.3f});
  });
}

#include "entity_models_ext.hpp"

// Extract armor material name from item id e.g. "minecraft:netherite_boots" -> "netherite"
bool parseArmorItem(const std::string& itemId, std::string& outMaterial, uint32_t& outTint) {
  if (itemId.empty()) return false;
  const std::string s = stripNamespace(itemId);
  outTint = 0xFFFFFFFFu;
  auto starts = [&](std::string_view p) { return s.size() > p.size() && s.compare(0, p.size(), p) == 0; };
  if (starts("netherite_")) { outMaterial = "netherite"; return true; }
  if (starts("diamond_"))   { outMaterial = "diamond"; return true; }
  if (starts("iron_"))      { outMaterial = "iron"; return true; }
  if (starts("golden_"))    { outMaterial = "gold"; return true; }
  if (starts("chainmail_")) { outMaterial = "chainmail"; return true; }
  if (starts("copper_"))    { outMaterial = "copper"; return true; }
  if (starts("leather_"))   { outMaterial = "leather"; outTint = packRgba8(160, 101, 64, 255); return true; }
  if (s == "turtle_helmet") { outMaterial = "turtle_scute"; return true; }
  return false;
}

glm::mat4 itemFrameFacingMatrix(int32_t facing) {
  // Local +Z is outward face normal of the frame
  switch (facing) {
  case 0: return glm::rotate(glm::mat4(1.0f), +90.0f * kDegToRad, glm::vec3(1, 0, 0));  // DOWN (-Y)
  case 1: return glm::rotate(glm::mat4(1.0f), -90.0f * kDegToRad, glm::vec3(1, 0, 0));  // UP (+Y)
  case 2: return glm::rotate(glm::mat4(1.0f), 180.0f * kDegToRad, glm::vec3(0, 1, 0));  // NORTH (-Z)
  case 3: return glm::mat4(1.0f);                                                        // SOUTH (+Z)
  case 4: return glm::rotate(glm::mat4(1.0f), -90.0f * kDegToRad, glm::vec3(0, 1, 0));  // WEST (-X)
  case 5: return glm::rotate(glm::mat4(1.0f), +90.0f * kDegToRad, glm::vec3(0, 1, 0));  // EAST (+X)
  default: return glm::mat4(1.0f);
  }
}

struct alignas(16) PendingInstance {
  EntityInstanceGpu gpu{};
  uint32_t templateId = 0;
  uint32_t pad[3]{};
};

// ============================================================================
// Vanilla Bitmap (ascii.png) + Windows GDI Unicode/CJK Sign Font Atlas
// ============================================================================
struct GlyphMetric {
  uint32_t layer = 0;
  float uvRect[4]{0.0f, 0.0f, 0.0f, 0.0f};
  float quadW = 8.0f;    // width in MC font pixels
  float quadH = 8.0f;    // height in MC font pixels
  float yOffset = 0.0f;  // vertical alignment offset in MC font pixels (+ = up)
  float outlinePx = 1.0f;// 1.0 for 8px ASCII, 0.5 for fine CJK/Unicode (exact vanilla UnihexProvider!)
  float advance = 4.0f;  // horizontal cursor advance in MC font pixels
  bool drawable = false;
};

class SignFontAtlas {
public:
  explicit SignFontAtlas(EntityAtlasBuilder& atlas, const JarArchive& jar)
      : atlas_(atlas), jar_(jar) {}

  ~SignFontAtlas() {
    if (gdiFont_) DeleteObject(gdiFont_);
    if (gdiBmp_) DeleteObject(gdiBmp_);
    if (gdiDc_) DeleteDC(gdiDc_);
  }

  void ensureAsciiLoaded() {
    if (asciiReady_) return;
    asciiReady_ = true;
    const TexSlice asciiSlice = atlas_.loadFromJar("assets/minecraft/textures/font/ascii.png", 255, 255, 255);
    asciiLayer_ = asciiSlice.layer;
    uint8_t* pxMut = atlas_.layerPixels(asciiLayer_);
    // Set transparent texels in ascii.png to (255,255,255,0) for clean halo-free bilinear/A2C sign text
    for (size_t i = 0; i < size_t(kAtlasSize) * kAtlasSize; ++i) {
      if (pxMut[i * 4u + 3u] == 0u) {
        pxMut[i * 4u + 0u] = 255u;
        pxMut[i * 4u + 1u] = 255u;
        pxMut[i * 4u + 2u] = 255u;
      }
    }
    const uint8_t* px = pxMut;

    // Space (32) = 4 font px advance, not drawn
    GlyphMetric sp{};
    sp.advance = 4.0f;
    sp.drawable = false;
    cache_[32u] = sp;

    // Scan each 8x8 glyph cell in 128x128 ascii.png for exact vanilla proportional width!
    for (uint32_t cp = 33u; cp <= 126u; ++cp) {
      const uint32_t col = cp & 15u;
      const uint32_t row = (cp >> 4u) & 15u;
      const uint32_t x0 = col * 8u;
      const uint32_t y0 = row * 8u;

      int rightMost = -1;
      for (int cx = 7; cx >= 0; --cx) {
        bool anyOpaque = false;
        for (uint32_t cy = 0u; cy < 8u; ++cy) {
          const uint8_t a = px[(size_t(y0 + cy) * kAtlasSize + (x0 + static_cast<uint32_t>(cx))) * 4u + 3u];
          if (a >= 128u) {
            anyOpaque = true;
            break;
          }
        }
        if (anyOpaque) {
          rightMost = cx;
          break;
        }
      }

      GlyphMetric gm{};
      gm.layer = asciiLayer_;
      // Tight crop to glyph's actual width + 0.05 texel guard inset -> ZERO bleed from adjacent ascii.png cells!
      const float usedW = (rightMost >= 0) ? static_cast<float>(rightMost + 1) : 1.0f;
      gm.uvRect[0] = (static_cast<float>(x0) + 0.05f) / static_cast<float>(kAtlasSize);
      gm.uvRect[1] = (static_cast<float>(y0) + 0.05f) / static_cast<float>(kAtlasSize);
      gm.uvRect[2] = (usedW - 0.10f) / static_cast<float>(kAtlasSize);
      gm.uvRect[3] = (8.0f - 0.10f) / static_cast<float>(kAtlasSize);
      gm.quadW = usedW;
      gm.quadH = 8.0f;
      gm.yOffset = 0.0f;
      gm.outlinePx = 1.0f;
      gm.advance = (rightMost >= 0) ? static_cast<float>(rightMost + 2) : 4.0f;
      gm.drawable = (rightMost >= 0);
      cache_[cp] = gm;
    }
  }

  const GlyphMetric& getGlyph(uint32_t cp) {
    ensureAsciiLoaded();
    auto it = cache_.find(cp);
    if (it != cache_.end()) return it->second;
    if (cp == 0x20u || cp == 0x09u || cp == 0xA0u) {
      return cache_[32u];
    }
    return rasterizeUnicodeGlyph(cp);
  }

private:
  const GlyphMetric& rasterizeUnicodeGlyph(uint32_t cp) {
    if (!gdiDc_) {
      gdiDc_ = CreateCompatibleDC(nullptr);
      BITMAPINFO bmi{};
      bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bmi.bmiHeader.biWidth = 16;
      bmi.bmiHeader.biHeight = -16; // top-down
      bmi.bmiHeader.biPlanes = 1;
      bmi.bmiHeader.biBitCount = 32;
      bmi.bmiHeader.biCompression = BI_RGB;
      gdiBmp_ = CreateDIBSection(gdiDc_, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&gdiBits_), nullptr, 0);
      SelectObject(gdiDc_, gdiBmp_);
      // SimSun 12px uses Windows' hand-hinted pixel-art CJK bitmaps (zero dropped strokes, crisp Unifont look!)
      gdiFont_ = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             GB2312_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"SimSun");
      SelectObject(gdiDc_, gdiFont_);
      SetBkMode(gdiDc_, OPAQUE);
      SetBkColor(gdiDc_, RGB(0, 0, 0));
      SetTextColor(gdiDc_, RGB(255, 255, 255));
    }

    GlyphMetric gm{};
    if (!gdiBits_ || cp > 0xFFFFu) {
      gm.advance = 4.0f;
      gm.drawable = false;
      return cache_.emplace(cp, gm).first->second;
    }

    std::memset(gdiBits_, 0, 16u * 16u * 4u);
    const wchar_t wch = static_cast<wchar_t>(cp);
    RECT rc{0, 0, 14, 14};
    ExtTextOutW(gdiDc_, 1, 1, ETO_OPAQUE | ETO_CLIPPED, &rc, &wch, 1, nullptr);
    GdiFlush();

    int minX = 16, maxX = -1, minY = 16, maxY = -1;
    for (int y = 0; y < 14; ++y) {
      for (int x = 0; x < 14; ++x) {
        const uint8_t lum = gdiBits_[(y * 16 + x) * 4 + 1];
        if (lum >= 128u) {
          minX = std::min(minX, x);
          maxX = std::max(maxX, x);
          minY = std::min(minY, y);
          maxY = std::max(maxY, y);
        }
      }
    }
    if (maxX < minX) {
      gm.advance = 4.0f;
      gm.drawable = false;
      return cache_.emplace(cp, gm).first->second;
    }

    // Pack tightly into 8x8 grid of 16x16 cells per 128x128 dynamic layer (with clean transparent padding)
    if (uniSlot_ >= 64u || uniLayer_ == UINT32_MAX) {
      uniLayer_ = atlas_.allocateBlankLayer();
      uniSlot_ = 0u;
    }
    const uint32_t cellCol = uniSlot_ & 7u;
    const uint32_t cellRow = uniSlot_ >> 3u;
    ++uniSlot_;
    const uint32_t dstX0 = cellCol * 16u;
    const uint32_t dstY0 = cellRow * 16u;
    uint8_t* dst = atlas_.layerPixels(uniLayer_);

    const int gw = maxX - minX + 1;
    const int gh = maxY - minY + 1;
    for (int y = 0; y < gh; ++y) {
      for (int x = 0; x < gw; ++x) {
        const uint8_t lum = gdiBits_[((minY + y) * 16 + (minX + x)) * 4 + 1];
        uint8_t* p = dst + (size_t(dstY0 + static_cast<uint32_t>(y)) * kAtlasSize + (dstX0 + static_cast<uint32_t>(x))) * 4u;
        if (lum >= 128u) {
          p[0] = 255u; p[1] = 255u; p[2] = 255u; p[3] = 255u;
        }
      }
    }

    // Map 12px SimSun bitmap to ~8px MC font height (aligned cleanly with ASCII 7px cap height!)
    constexpr float kCjkScale = 7.6f / 12.0f;
    gm.layer = uniLayer_;
    gm.uvRect[0] = (static_cast<float>(dstX0) + 0.05f) / static_cast<float>(kAtlasSize);
    gm.uvRect[1] = (static_cast<float>(dstY0) + 0.05f) / static_cast<float>(kAtlasSize);
    gm.uvRect[2] = (static_cast<float>(gw) - 0.10f) / static_cast<float>(kAtlasSize);
    gm.uvRect[3] = (static_cast<float>(gh) - 0.10f) / static_cast<float>(kAtlasSize);
    gm.quadW = static_cast<float>(gw) * kCjkScale;
    gm.quadH = static_cast<float>(gh) * kCjkScale;
    // Vertically center CJK glyph against ASCII's 7px cap height (y = 0..-7)
    gm.yOffset = -(7.0f - gm.quadH) * 0.5f;
    gm.outlinePx = 0.55f; // Crisp half-pixel outline matching vanilla UnihexProvider!
    gm.advance = gm.quadW + 1.1f;
    gm.drawable = true;
    return cache_.emplace(cp, gm).first->second;
  }

  EntityAtlasBuilder& atlas_;
  const JarArchive& jar_;
  bool asciiReady_ = false;
  uint32_t asciiLayer_ = 0u;
  uint32_t uniLayer_ = UINT32_MAX;
  uint32_t uniSlot_ = 64u;
  std::unordered_map<uint32_t, GlyphMetric> cache_;
  HDC gdiDc_ = nullptr;
  HBITMAP gdiBmp_ = nullptr;
  HFONT gdiFont_ = nullptr;
  uint8_t* gdiBits_ = nullptr;
};

void decodeUtf8Codepoints(std::string_view s, std::vector<uint32_t>& out) {
  out.clear();
  size_t i = 0;
  while (i < s.size()) {
    const uint8_t b0 = static_cast<uint8_t>(s[i]);
    if (b0 < 0x80u) {
      out.push_back(b0);
      ++i;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < s.size()) {
      const uint32_t cp = ((b0 & 0x1Fu) << 6u) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
      out.push_back(cp);
      i += 2;
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < s.size()) {
      const uint32_t cp = ((b0 & 0x0Fu) << 12u) |
                          ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6u) |
                          (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
      out.push_back(cp);
      i += 3;
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < s.size()) {
      const uint32_t cp = ((b0 & 0x07u) << 18u) |
                          ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12u) |
                          ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6u) |
                          (static_cast<uint8_t>(s[i + 3]) & 0x3Fu);
      out.push_back(cp);
      i += 4;
    } else {
      ++i;
    }
  }
}

// Vanilla Minecraft DyeColor.getTextColor() RGB table (exact 1.20/26.1 values!)
void lookupSignDyeRgb(const std::string& colorName, uint8_t& r, uint8_t& g, uint8_t& b, bool& isBlack) {
  isBlack = false;
  if (colorName == "white")      { r = 255; g = 255; b = 255; return; }
  if (colorName == "orange")     { r = 249; g = 128; b =  29; return; }
  if (colorName == "magenta")    { r = 199; g =  78; b = 189; return; }
  if (colorName == "light_blue") { r =  58; g = 179; b = 218; return; }
  if (colorName == "yellow")     { r = 254; g = 216; b =  61; return; }
  if (colorName == "lime")       { r = 128; g = 199; b =  31; return; }
  if (colorName == "pink")       { r = 243; g = 139; b = 170; return; }
  if (colorName == "gray")       { r =  71; g =  79; b =  82; return; }
  if (colorName == "light_gray") { r = 157; g = 157; b = 151; return; }
  if (colorName == "cyan")       { r =  22; g = 156; b = 156; return; }
  if (colorName == "purple")     { r = 137; g =  50; b = 184; return; }
  if (colorName == "blue")       { r =  60; g =  68; b = 170; return; }
  if (colorName == "brown")      { r = 131; g =  84; b =  50; return; }
  if (colorName == "green")      { r =  94; g = 124; b =  22; return; }
  if (colorName == "red")        { r = 176; g =  46; b =  38; return; }
  // Default: black
  r = 0; g = 0; b = 0; isBlack = true;
}

std::string extractStateProp(std::string_view stateDesc, std::string_view propKey) {
  const size_t br = stateDesc.find('[');
  if (br == std::string_view::npos) return {};
  std::string_view body = stateDesc.substr(br + 1);
  if (!body.empty() && body.back() == ']') body.remove_suffix(1);
  while (!body.empty()) {
    const size_t comma = body.find(',');
    std::string_view pair = (comma == std::string_view::npos) ? body : body.substr(0, comma);
    const size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == propKey) {
      return std::string(pair.substr(eq + 1));
    }
    if (comma == std::string_view::npos) break;
    body.remove_prefix(comma + 1);
  }
  return {};
}

uint32_t buildUnitGlyphQuadTpl(TemplateLibrary& lib) {
  return lib.getOrBuild("unit_glyph_quad", [](MeshBuilder& mb) {
    // [0..1] x [-1..0] at z=0, facing +Z (left-to-right +X, top-to-bottom -Y)
    mb.addQuad({0.0f, 0.0f, 0.0f}, {0.0f, -1.0f, 0.0f},
               {1.0f, -1.0f, 0.0f}, {1.0f, 0.0f, 0.0f},
               {0.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f},
               {0.0f, 0.0f, 1.0f});
  });
}

bool isSignBlockShortName(std::string_view shortName) noexcept {
  return shortName.ends_with("_wall_hanging_sign") ||
         shortName.ends_with("_hanging_sign") ||
         shortName.ends_with("_wall_sign") ||
         shortName.ends_with("_sign");
}

// Helper: textured box in local sign coordinates (relative to block center (0.5, 0.5, 0.5))
// using explicit per-face normalized UV rectangles [u0, v0, u1, v1].
void addTexturedBoxUv(MeshBuilder& mb, const glm::vec3& mn, const glm::vec3& mx,
                      const std::array<float, 4>& uvFront,  // +Z
                      const std::array<float, 4>& uvBack,   // -Z
                      const std::array<float, 4>& uvRight,  // +X
                      const std::array<float, 4>& uvLeft,   // -X
                      const std::array<float, 4>& uvTop,    // +Y
                      const std::array<float, 4>& uvBot) {  // -Y
  mb.addQuad({mn.x, mx.y, mx.z}, {mn.x, mn.y, mx.z}, {mx.x, mn.y, mx.z}, {mx.x, mx.y, mx.z},
             {uvFront[0], uvFront[1]}, {uvFront[0], uvFront[3]}, {uvFront[2], uvFront[3]}, {uvFront[2], uvFront[1]}, {0, 0, 1});
  mb.addQuad({mx.x, mx.y, mn.z}, {mx.x, mn.y, mn.z}, {mn.x, mn.y, mn.z}, {mn.x, mx.y, mn.z},
             {uvBack[0], uvBack[1]}, {uvBack[0], uvBack[3]}, {uvBack[2], uvBack[3]}, {uvBack[2], uvBack[1]}, {0, 0, -1});
  mb.addQuad({mx.x, mx.y, mx.z}, {mx.x, mn.y, mx.z}, {mx.x, mn.y, mn.z}, {mx.x, mx.y, mn.z},
             {uvRight[0], uvRight[1]}, {uvRight[0], uvRight[3]}, {uvRight[2], uvRight[3]}, {uvRight[2], uvRight[1]}, {1, 0, 0});
  mb.addQuad({mn.x, mx.y, mn.z}, {mn.x, mn.y, mn.z}, {mn.x, mn.y, mx.z}, {mn.x, mx.y, mx.z},
             {uvLeft[0], uvLeft[1]}, {uvLeft[0], uvLeft[3]}, {uvLeft[2], uvLeft[3]}, {uvLeft[2], uvLeft[1]}, {-1, 0, 0});
  mb.addQuad({mn.x, mx.y, mn.z}, {mn.x, mx.y, mx.z}, {mx.x, mx.y, mx.z}, {mx.x, mx.y, mn.z},
             {uvTop[0], uvTop[1]}, {uvTop[0], uvTop[3]}, {uvTop[2], uvTop[3]}, {uvTop[2], uvTop[1]}, {0, 1, 0});
  mb.addQuad({mn.x, mn.y, mx.z}, {mn.x, mn.y, mn.z}, {mx.x, mn.y, mn.z}, {mx.x, mn.y, mx.z},
             {uvBot[0], uvBot[1]}, {uvBot[0], uvBot[3]}, {uvBot[2], uvBot[3]}, {uvBot[2], uvBot[1]}, {0, -1, 0});
}

// Authentic 26.2 32x32 sign texture templates (assets/minecraft/textures/block/<wood>_sign.png)
// Unclipped vanilla dimensions: board 1.0 x 0.5 x 0.0833 (y in [9.33..17.33]/16), post 0.0833 x 0.5833 x 0.0833!
uint32_t buildSignBoardTpl(TemplateLibrary& lib, bool isWall, bool isHanging, bool isWallHanging) {
  const std::string key = isWallHanging ? "sign_wall_hanging_32"
                          : (isHanging ? "sign_hanging_32"
                          : (isWall ? "sign_wall_32" : "sign_standing_32"));
  return lib.getOrBuild(key, [=](MeshBuilder& mb) {
    auto uv32 = [](float u0, float v0, float u1, float v1) -> std::array<float, 4> {
      return {u0 / 32.0f, v0 / 32.0f, u1 / 32.0f, v1 / 32.0f};
    };
    if (isHanging || isWallHanging) {
      // Board: [1..15, 0..10, 7..9]/16 relative to block center (0.5, 0.5, 0.5)
      addTexturedBoxUv(mb,
                       {-7.0f / 16.0f, -8.0f / 16.0f, -1.0f / 16.0f},
                       { 7.0f / 16.0f,  2.0f / 16.0f,  1.0f / 16.0f},
                       uv32( 2, 16, 16, 26), uv32(18, 16, 32, 26),
                       uv32(16, 16, 18, 26), uv32( 0, 16,  2, 26),
                       uv32( 2, 14, 16, 16), uv32( 2, 26, 16, 28));
      if (isWallHanging) {
        // Top crossbar [0..16, 14..16, 6..10]/16
        addTexturedBoxUv(mb,
                         {-8.0f / 16.0f, 6.0f / 16.0f, -2.0f / 16.0f},
                         { 8.0f / 16.0f, 8.0f / 16.0f,  2.0f / 16.0f},
                         uv32(0, 0, 16, 2), uv32(0, 4, 16, 6),
                         uv32(16, 4, 20, 6), uv32(16, 4, 20, 6),
                         uv32(0, 0, 16, 4), uv32(0, 7, 16, 11));
      }
      // Left & right iron chain strips
      const float chainTopY = isWallHanging ? (6.0f / 16.0f) : (8.0f / 16.0f);
      const auto chUv = uv32(28, 8, 31, 12);
      addTexturedBoxUv(mb, {-5.5f / 16.0f, 2.0f / 16.0f, -0.5f / 16.0f}, {-4.5f / 16.0f, chainTopY, 0.5f / 16.0f},
                       chUv, chUv, chUv, chUv, chUv, chUv);
      addTexturedBoxUv(mb, { 4.5f / 16.0f, 2.0f / 16.0f, -0.5f / 16.0f}, { 5.5f / 16.0f, chainTopY, 0.5f / 16.0f},
                       chUv, chUv, chUv, chUv, chUv, chUv);
      return;
    }

    // Regular Standing / Wall sign using 32x32 block/<wood>_sign.png
    const auto fUv = uv32(0,  2, 24, 14);
    const auto bUv = uv32(0, 16, 24, 28);
    const auto sUv = uv32(24, 2, 26, 14);
    const auto tUv = uv32(0,  0, 24,  2);
    const auto dUv = uv32(0, 28, 24, 30);

    if (isWall) {
      // Wall sign board: [0..16, 4.33..12.33, 0.33..1.67]/16 relative to block center
      addTexturedBoxUv(mb,
                       {-8.0f / 16.0f, -3.67f / 16.0f, -7.67f / 16.0f},
                       { 8.0f / 16.0f,  4.33f / 16.0f, -6.33f / 16.0f},
                       fUv, bUv, sUv, sUv, tUv, dUv);
    } else {
      // Standing sign board: [0..16, 9.33..17.33, 7.33..8.67]/16 (UNCLIPPED full vanilla height!)
      addTexturedBoxUv(mb,
                       {-8.0f / 16.0f, 1.33f / 16.0f, -0.67f / 16.0f},
                       { 8.0f / 16.0f, 9.33f / 16.0f,  0.67f / 16.0f},
                       fUv, bUv, sUv, sUv, tUv, dUv);
      // Standing sign wooden post: [7.33..8.67, 0..9.33, 7.33..8.67]/16
      const auto pFront = uv32(28, 0, 30, 14);
      const auto pBack  = uv32(30, 0, 32, 14);
      const auto pSide  = uv32(28, 16, 30, 30);
      const auto pBot   = uv32(28, 30, 30, 32);
      addTexturedBoxUv(mb,
                       {-0.67f / 16.0f, -8.0f / 16.0f, -0.67f / 16.0f},
                       { 0.67f / 16.0f,  1.33f / 16.0f,  0.67f / 16.0f},
                       pFront, pBack, pSide, pSide, pBot, pBot);
    }
  });
}

uint64_t packBlockPosKey(int32_t x, int32_t y, int32_t z) noexcept {
  const uint64_t ux = static_cast<uint64_t>(x) & 0x1FFFFFULL;
  const uint64_t uy = static_cast<uint64_t>(y) & 0x1FFFFFULL;
  const uint64_t uz = static_cast<uint64_t>(z) & 0x1FFFFFULL;
  return (ux << 42u) | (uy << 21u) | uz;
}

} // namespace

void preInternEntityBlockStates(const std::vector<SchematicEntity>& entities, ModelBaker& baker) {
  if (entities.empty()) return;
  // Always intern birch_planks for item frame wooden borders
  bool needBirch = false;
  auto tryInternItemBlock = [&](const std::string& itemId) {
    if (itemId.empty()) return;
    const std::string shortName = stripNamespace(itemId);
    if (isPreferBlockItem(baker.jar(), shortName)) {
      baker.internBlockState(itemId, {});
    }
  };
  for (const auto& e : entities) {
    const std::string shortId = stripNamespace(e.id);
    if (shortId == "item_frame" || shortId == "glow_item_frame") {
      needBirch = true;
      tryInternItemBlock(e.itemId);
    } else if (shortId == "item" || shortId == "item_display") {
      tryInternItemBlock(e.itemId);
    } else if (shortId == "block_display" || shortId == "falling_block") {
      if (!e.blockStateName.empty()) baker.internBlockState(e.blockStateName, {});
    } else if (shortId == "tnt" || shortId == "tnt_minecart") {
      baker.internBlockState("minecraft:tnt", {});
    } else if (shortId == "chest_minecart") {
      baker.internBlockState("minecraft:chest", {});
    } else if (shortId == "hopper_minecart") {
      baker.internBlockState("minecraft:hopper", {});
    } else if (shortId == "furnace_minecart") {
      baker.internBlockState("minecraft:furnace", {});
    } else if (shortId == "command_block_minecart") {
      baker.internBlockState("minecraft:command_block", {});
    } else if (shortId == "spawner_minecart") {
      baker.internBlockState("minecraft:spawner", {});
    }
    for (const auto& h : e.handItems) {
      tryInternItemBlock(h);
    }
  }
  if (needBirch) {
    baker.internBlockState("minecraft:birch_planks", {});
  }
}

bool hasAnyInternedSignState(const ModelBaker& baker) {
  const uint32_t n = baker.internedStateCount();
  for (uint32_t sid = 1u; sid < n; ++sid) {
    if (isSignBlockShortName(stripNamespace(baker.blockNameOf(static_cast<uint16_t>(sid))))) {
      return true;
    }
  }
  return false;
}

EntityRenderScene buildEntityRenderScene(
    const std::vector<SchematicEntity>& entities,
    const std::vector<SchematicSign>& signs,
    const RaymarchWorldData& rmWorld,
    ModelBaker& baker,
    const AssetPack& assets,
    double originX,
    double originY,
    double originZ) {
  const auto t0 = std::chrono::steady_clock::now();
  EntityRenderScene scene{};
  scene.originX = originX;
  scene.originY = originY;
  scene.originZ = originZ;
  scene.parsedEntityCount = static_cast<uint32_t>(entities.size());
  const bool anySignStates = hasAnyInternedSignState(baker);
  if (entities.empty() && signs.empty() && !anySignStates) {
    return scene;
  }

  EntityAtlasBuilder atlas(baker.jar());
  TemplateLibrary lib(scene);
  std::vector<PendingInstance> pending;
  pending.reserve(entities.size() * 2u);

  auto emitEntityInst = [&](uint32_t tplId, const glm::mat4& modelMat, const TexSlice& tex,
                            uint32_t tint = 0xFFFFFFFFu, uint32_t flags = 0u) {
    PendingInstance pi{};
    pi.templateId = tplId;
    std::memcpy(pi.gpu.model, &modelMat[0][0], sizeof(pi.gpu.model));
    std::memcpy(pi.gpu.uvRect, tex.uvRect, sizeof(pi.gpu.uvRect));
    pi.gpu.texLayer = tex.layer;
    pi.gpu.tintRgba = tint;
    pi.gpu.flags = flags;
    pi.gpu.pad0 = 0u;
    pending.push_back(pi);
  };

  auto emitBlockInst = [&](uint32_t tplId, const glm::mat4& modelMat, uint32_t blockTexLayer,
                           uint32_t tint = 0xFFFFFFFFu, uint32_t flags = 0u) {
    PendingInstance pi{};
    pi.templateId = tplId;
    std::memcpy(pi.gpu.model, &modelMat[0][0], sizeof(pi.gpu.model));
    pi.gpu.uvRect[0] = 0.0f;
    pi.gpu.uvRect[1] = 0.0f;
    pi.gpu.uvRect[2] = 1.0f;
    pi.gpu.uvRect[3] = 1.0f;
    pi.gpu.texLayer = blockTexLayer;
    pi.gpu.tintRgba = tint;
    pi.gpu.flags = flags | 4u; // bit 2 = sample uBlockTex!
    pi.gpu.pad0 = 0u;
    pending.push_back(pi);
  };

  // Emit either a 2D extruded item sprite OR a 3D baked mini-block at the given world transform
  auto emitItemAt = [&](const std::string& itemId, const glm::mat4& xform, float itemScale, uint32_t extraFlags) {
    if (itemId.empty()) return;
    const std::string shortItem = stripNamespace(itemId);
    // Shulker boxes are block entities with empty block model JSONs; render crisp 3D cube using block/<name>.png!
    if (shortItem == "shulker_box" ||
        (shortItem.size() > 12 && shortItem.compare(shortItem.size() - 12, 12, "_shulker_box") == 0)) {
      const std::string texPath = "assets/minecraft/textures/block/" + shortItem + ".png";
      const TexSlice tex = atlas.loadFromJar(texPath, 155, 105, 155);
      const uint32_t tplId = lib.getOrBuild("unit_cube", [](MeshBuilder& mb) {
        mb.addLocalBox({-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f});
      });
      emitEntityInst(tplId, xform * glm::scale(glm::mat4(1.0f), glm::vec3(itemScale)), tex, 0xFFFFFFFFu, extraFlags);
      return;
    }
    std::string spritePath;
    if (resolveItemSpritePath(baker.jar(), shortItem, spritePath)) {
      const TexSlice tex = atlas.loadFromJar(spritePath, 220, 200, 180);
      const uint32_t tplId = lib.getOrBuildExtrudedItem("item2d_" + shortItem, atlas.getSpritePixels(spritePath));
      const glm::mat4 m = xform * glm::scale(glm::mat4(1.0f), glm::vec3(itemScale));
      emitEntityInst(tplId, m, tex, 0xFFFFFFFFu, extraFlags | 2u);
      return;
    }
    // Try 3D baked block model from ModelBaker/AssetPack
    const uint16_t sid = baker.internBlockState(itemId, {});
    if (sid != 0u && sid < assets.blockInfos.size()) {
      const auto parts = lib.getOrBuildBlockStateParts(sid, assets);
      if (!parts.empty()) {
        const glm::mat4 m = xform * glm::scale(glm::mat4(1.0f), glm::vec3(itemScale));
        for (const auto& p : parts) {
          emitBlockInst(p.templateId, m, p.blockTexLayer, 0xFFFFFFFFu, extraFlags);
        }
        return;
      }
    }
    // Fallback: try block texture directly as 3D cube
    const std::string blkTex = "assets/minecraft/textures/block/" + shortItem + ".png";
    const TexSlice tex = atlas.loadFromJar(blkTex, 180, 140, 220);
    const uint32_t tplId = lib.getOrBuild("unit_cube", [](MeshBuilder& mb) {
      mb.addLocalBox({-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f});
    });
    emitEntityInst(tplId, xform * glm::scale(glm::mat4(1.0f), glm::vec3(itemScale)), tex, 0xFFFFFFFFu, extraFlags);
  };

  auto emitEquippedArmor = [&](const SchematicEntity& e, const glm::mat4& bodyMat) {
    for (int slot = 0; slot < 4; ++slot) {
      std::string matName;
      uint32_t tint = 0xFFFFFFFFu;
      if (!parseArmorItem(e.armorItems[static_cast<size_t>(slot)], matName, tint)) continue;
      const bool isLegs = (slot == 1);
      const std::string texPath = isLegs
                                      ? ("assets/minecraft/textures/entity/equipment/humanoid_leggings/" + matName + ".png")
                                      : ("assets/minecraft/textures/entity/equipment/humanoid/" + matName + ".png");
      const std::string legacyPath = isLegs
                                         ? ("assets/minecraft/textures/models/armor/" + matName + "_layer_2.png")
                                         : ("assets/minecraft/textures/models/armor/" + matName + "_layer_1.png");
      const TexSlice tex = atlas.loadFirstAvailable({texPath, legacyPath}, 110, 105, 115);
      const uint32_t tplId = buildArmorSlotTpl(lib, slot);
      emitEntityInst(tplId, bodyMat, tex, tint, 2u);
    }
  };

  auto emitHandItem = [&](const std::string& itemId, const glm::mat4& bodyMat, bool rightHand, bool raised) {
    if (itemId.empty()) return;
    // Right hand in Y-up model space is at -X (~ -0.35), Y (~ 0.72 or 1.28 if raised), Z (~ -0.25 or -0.65 if raised)
    const float hx = rightHand ? -0.34f : 0.34f;
    const float hy = raised ? 1.22f : 0.78f;
    const float hz = raised ? -0.62f : -0.28f;
    glm::mat4 hm = bodyMat * glm::translate(glm::mat4(1.0f), glm::vec3(hx, hy, hz));
    hm = hm * glm::rotate(glm::mat4(1.0f), -90.0f * kDegToRad, glm::vec3(0, 1, 0));
    hm = hm * glm::rotate(glm::mat4(1.0f), (raised ? -20.0f : -45.0f) * kDegToRad, glm::vec3(0, 0, 1));
    emitItemAt(itemId, hm, 0.55f, 0u);
  };

  // Pre-fetch birch_planks block texture layer for item frames
  const uint16_t birchSid = baker.internBlockState("minecraft:birch_planks", {});
  const uint32_t birchTexLayer =
      (birchSid != 0u && birchSid < assets.blockInfos.size()) ? (assets.blockInfos[birchSid].faceTex[0] & 0xFFFu) : 0u;
  uint32_t fallbackCount = 0u;

  for (const auto& e : entities) {
    const std::string shortId = stripNamespace(e.id);
    const glm::vec3 posRel(
        static_cast<float>(e.x - originX),
        static_cast<float>(e.y - originY),
        static_cast<float>(e.z - originZ));

    // Standard Minecraft entity yaw matrix: model -Z maps to world facing direction
    const glm::mat4 baseTrans = glm::translate(glm::mat4(1.0f), posRel);
    const glm::mat4 yawRot = glm::rotate(glm::mat4(1.0f), (180.0f - e.yaw) * kDegToRad, glm::vec3(0, 1, 0));
    const glm::mat4 mobMat = baseTrans * yawRot;

    if (shortId == "item_frame" || shortId == "glow_item_frame") {
      const bool isGlow = (shortId == "glow_item_frame");
      const uint32_t glowFlag = isGlow ? 1u : 0u;
      const glm::mat4 frameMat = baseTrans * itemFrameFacingMatrix(e.facing);

      if (!e.invisible) {
        const uint32_t rimTpl = buildItemFrameWoodRimTpl(lib);
        const uint32_t backTpl = buildItemFrameBackTpl(lib);
        emitBlockInst(rimTpl, frameMat, birchTexLayer, 0xFFFFFFFFu, glowFlag);
        const TexSlice backTex = atlas.loadFromJar(
            isGlow ? "assets/minecraft/textures/block/glow_item_frame.png"
                   : "assets/minecraft/textures/block/item_frame.png",
            160, 110, 70);
        emitEntityInst(backTpl, frameMat, backTex, 0xFFFFFFFFu, glowFlag);
      }
      if (!e.itemId.empty()) {
        // Sit slightly forward of the backing (+0.045 along local +Z), rotated by -ItemRotation*45 deg
        glm::mat4 itemMat = frameMat * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 0.055f));
        itemMat = itemMat * glm::rotate(glm::mat4(1.0f), -static_cast<float>(e.itemRotation) * 45.0f * kDegToRad,
                                        glm::vec3(0, 0, 1));
        const std::string shortItem = stripNamespace(e.itemId);
        const bool isBlock = isPreferBlockItem(baker.jar(), shortItem);
        if (isBlock) {
          // Vanilla renders 3D blocks in item frames at 0.375..0.5 scale slightly shifted forward
          itemMat = frameMat * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 0.14f)) *
                    glm::rotate(glm::mat4(1.0f), -static_cast<float>(e.itemRotation) * 45.0f * kDegToRad, glm::vec3(0, 0, 1));
          emitItemAt(e.itemId, itemMat, 0.36f, glowFlag);
        } else {
          emitItemAt(e.itemId, itemMat, 0.50f, glowFlag);
        }
      }
      continue;
    }

    if (shortId == "item") {
      if (e.itemId.empty()) continue;
      const std::string shortItem = stripNamespace(e.itemId);
      const bool isBlock = isPreferBlockItem(baker.jar(), shortItem);
      // Dropped items hover slightly above ground (~0.25 blocks) and spin gently by yaw
      const glm::mat4 m = glm::translate(glm::mat4(1.0f), posRel + glm::vec3(0.0f, 0.24f, 0.0f)) * yawRot;
      emitItemAt(e.itemId, m, isBlock ? 0.28f : 0.42f, 0u);
      continue;
    }

    if (shortId == "creeper") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/creeper/creeper.png", 90, 175, 80);
      emitEntityInst(buildCreeperTpl(lib), mobMat, tex);
      continue;
    }

    if (shortId == "fox") {
      const bool isSnow = (e.variantStr == "snow");
      std::string texPath = isSnow
                                ? (e.sleeping ? "assets/minecraft/textures/entity/fox/fox_snow_sleep.png"
                                              : "assets/minecraft/textures/entity/fox/fox_snow.png")
                                : (e.sleeping ? "assets/minecraft/textures/entity/fox/fox_sleep.png"
                                              : "assets/minecraft/textures/entity/fox/fox.png");
      const TexSlice tex = atlas.loadFromJar(texPath, 215, 115, 45);
      const glm::mat4 fm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildFoxTpl(lib, e.sitting, e.sleeping), fm, tex);
      if (!e.handItems[0].empty()) {
        // Fox holds item in its mouth!
        glm::mat4 mouthMat = fm * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, e.sitting ? 0.56f : 0.34f, -0.68f));
        mouthMat = mouthMat * glm::rotate(glm::mat4(1.0f), 90.0f * kDegToRad, glm::vec3(1, 0, 0));
        emitItemAt(e.handItems[0], mouthMat, 0.35f, 0u);
      }
      continue;
    }

    if (shortId == "goat") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/goat/goat.png", 210, 200, 185);
      const glm::mat4 gm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildGoatTpl(lib), gm, tex);
      continue;
    }

    if (shortId == "llama" || shortId == "trader_llama") {
      static constexpr const char* kLlamaVars[4] = {
          "assets/minecraft/textures/entity/llama/llama_creamy.png",
          "assets/minecraft/textures/entity/llama/llama_white.png",
          "assets/minecraft/textures/entity/llama/llama_brown.png",
          "assets/minecraft/textures/entity/llama/llama_gray.png",
      };
      const int v = std::clamp(e.variantInt, 0, 3);
      const TexSlice tex = atlas.loadFromJar(kLlamaVars[v], 210, 195, 160);
      const glm::mat4 lm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildLlamaTpl(lib), lm, tex);
      continue;
    }

    if (shortId == "magma_cube") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/slime/magmacube.png", 180, 60, 20);
      // Vanilla magma cube: 0.5-block base cube scaled by (Size + 1)
      const float s = static_cast<float>(std::clamp(e.size, 0, 16) + 1);
      const glm::mat4 mm = mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(s));
      emitEntityInst(buildMagmaCubeTpl(lib), mm, tex, 0xFFFFFFFFu, 1u); // emissive lava core!
      continue;
    }

    if (shortId == "slime") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/slime/slime.png", 110, 210, 95);
      const float s = static_cast<float>(std::clamp(e.size, 0, 16) + 1);
      emitEntityInst(buildSlimeTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(s)), tex, 0xFFFFFFFFu, 2u);
      continue;
    }

    if (shortId == "pillager" || shortId == "vindicator" || shortId == "evoker" || shortId == "illusioner") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/illager/" + shortId + ".png", 130, 125, 120);
      emitEntityInst(buildVillagerLikeTpl(lib, false, true), mobMat, tex);
      emitEquippedArmor(e, mobMat);
      emitHandItem(e.handItems[0], mobMat, true, true);
      emitHandItem(e.handItems[1], mobMat, false, false);
      continue;
    }

    if (shortId == "villager" || shortId == "wandering_trader") {
      const std::string basePath = (shortId == "wandering_trader")
                                       ? "assets/minecraft/textures/entity/wandering_trader.png"
                                       : "assets/minecraft/textures/entity/villager/villager.png";
      const TexSlice baseTex = atlas.loadFromJar(basePath, 165, 115, 85);
      const glm::mat4 vm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildVillagerLikeTpl(lib, true, false, 0.0f), vm, baseTex);
      if (shortId == "villager") {
        const std::string biomeType = e.variantStr.empty() ? "plains" : stripNamespace(e.variantStr);
        const std::string typePath = "assets/minecraft/textures/entity/villager/type/" + biomeType + ".png";
        if (baker.jar().hasEntry(typePath)) {
          const TexSlice typeTex = atlas.loadFromJar(typePath);
          emitEntityInst(buildVillagerLikeTpl(lib, true, false, 0.15f), vm, typeTex, 0xFFFFFFFFu, 2u);
        }
        const std::string prof = stripNamespace(e.professionStr);
        if (!prof.empty() && prof != "none") {
          const std::string profPath = "assets/minecraft/textures/entity/villager/profession/" + prof + ".png";
          if (baker.jar().hasEntry(profPath)) {
            const TexSlice profTex = atlas.loadFromJar(profPath);
            emitEntityInst(buildVillagerLikeTpl(lib, true, false, 0.30f), vm, profTex, 0xFFFFFFFFu, 2u);
          }
        }
      }
      emitEquippedArmor(e, vm);
      continue;
    }

    if (shortId == "zombie_villager") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/zombie_villager/zombie_villager.png", 95, 130, 85);
      const glm::mat4 zm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildVillagerLikeTpl(lib, false, false, 0.0f), zm, tex);
      emitEquippedArmor(e, zm);
      emitHandItem(e.handItems[0], zm, true, true);
      continue;
    }

    if (shortId == "zombified_piglin" || shortId == "piglin" || shortId == "piglin_brute" ||
        shortId == "zombie" || shortId == "husk" || shortId == "drowned") {
      std::string texPath;
      if (shortId == "zombified_piglin") texPath = "assets/minecraft/textures/entity/piglin/zombified_piglin.png";
      else if (shortId == "piglin") texPath = "assets/minecraft/textures/entity/piglin/piglin.png";
      else if (shortId == "piglin_brute") texPath = "assets/minecraft/textures/entity/piglin/piglin_brute.png";
      else if (shortId == "husk") texPath = "assets/minecraft/textures/entity/zombie/husk.png";
      else if (shortId == "drowned") texPath = "assets/minecraft/textures/entity/zombie/drowned.png";
      else texPath = "assets/minecraft/textures/entity/zombie/zombie.png";

      const bool isPiglin = (shortId == "zombified_piglin" || shortId == "piglin" || shortId == "piglin_brute");
      const bool zArms = (shortId == "zombie" || shortId == "husk" || shortId == "drowned" || shortId == "zombified_piglin");
      const TexSlice tex = atlas.loadFromJar(texPath, 100, 145, 90);
      const float sc = (shortId == "husk") ? 1.0625f : 1.0f;
      const float babySc = e.isBaby ? 0.5f : 1.0f;
      const glm::mat4 bm = mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(sc * babySc));
      emitEntityInst(buildBipedTpl(lib, zArms, isPiglin, e.isBaby), bm, tex, 0xFFFFFFFFu, 2u);
      emitEquippedArmor(e, bm);
      emitHandItem(e.handItems[0], bm, true, zArms);
      emitHandItem(e.handItems[1], bm, false, false);
      continue;
    }

    if (shortId == "wither_skeleton" || shortId == "skeleton" || shortId == "stray" || shortId == "bogged") {
      const std::string texPath = "assets/minecraft/textures/entity/skeleton/" + shortId + ".png";
      const TexSlice tex = atlas.loadFromJar(texPath, 180, 180, 180);
      const float sc = (shortId == "wither_skeleton") ? 1.2f : 1.0f;
      const glm::mat4 sm = mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(sc));
      emitEntityInst(buildSkeletonTpl(lib), sm, tex);
      emitEquippedArmor(e, sm);
      emitHandItem(e.handItems[0], sm, true, false);
      emitHandItem(e.handItems[1], sm, false, false);
      continue;
    }

    if (shortId == "elder_guardian" || shortId == "guardian") {
      const bool isElder = (shortId == "elder_guardian");
      const TexSlice tex = atlas.loadFromJar(
          isElder ? "assets/minecraft/textures/entity/guardian/guardian_elder.png"
                  : "assets/minecraft/textures/entity/guardian/guardian.png",
          190, 185, 175);
      const float sc = isElder ? 2.35f : 1.0f;
      emitEntityInst(buildGuardianTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(sc)), tex);
      continue;
    }

    if (shortId == "panda") {
      std::string texPath = "assets/minecraft/textures/entity/panda/panda.png";
      if (!e.variantStr.empty() && e.variantStr != "normal") {
        const std::string cand = "assets/minecraft/textures/entity/panda/panda_" + e.variantStr + ".png";
        if (baker.jar().hasEntry(cand)) texPath = cand;
      }
      const TexSlice tex = atlas.loadFromJar(texPath, 235, 235, 235);
      const glm::mat4 pm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildPandaTpl(lib), pm, tex);
      continue;
    }

    if (shortId == "wolf") {
      const bool tamed = (e.collarColor >= 0);
      const TexSlice tex = atlas.loadFirstAvailable({
          tamed ? "assets/minecraft/textures/entity/wolf/wolf_tame.png"
                : "assets/minecraft/textures/entity/wolf/wolf.png",
          "assets/minecraft/textures/entity/wolf/wolf.png"}, 205, 200, 195);
      const glm::mat4 wm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(buildWolfTpl(lib, e.sitting, 0.0f), wm, tex);
      if (tamed && baker.jar().hasEntry("assets/minecraft/textures/entity/wolf/wolf_collar.png")) {
        const TexSlice colTex = atlas.loadFromJar("assets/minecraft/textures/entity/wolf/wolf_collar.png");
        emitEntityInst(buildWolfTpl(lib, e.sitting, 0.08f), wm, colTex, dyeColorRgba(e.collarColor), 2u);
      }
      continue;
    }

    if (shortId == "armor_stand") {
      const float sc = e.smallArmorStand ? 0.5f : 1.0f;
      const glm::mat4 am = mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(sc));
      if (!e.invisible) {
        const TexSlice tex = atlas.loadFirstAvailable({
            "assets/minecraft/textures/entity/armorstand/armorstand.png",
            "assets/minecraft/textures/entity/armorstand/wood.png"}, 185, 145, 95);
        emitEntityInst(buildArmorStandTpl(lib, !e.noBasePlate, e.showArms), am, tex);
      }
      emitEquippedArmor(e, am);
      emitHandItem(e.handItems[0], am, true, false);
      emitHandItem(e.handItems[1], am, false, false);
      continue;
    }

    if (shortId == "minecart" || shortId == "chest_minecart" || shortId == "hopper_minecart" ||
        shortId == "tnt_minecart" || shortId == "furnace_minecart" ||
        shortId == "command_block_minecart" || shortId == "spawner_minecart") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/minecart/minecart.png",
          "assets/minecraft/textures/entity/minecart.png"}, 120, 120, 125);
      emitEntityInst(buildMinecartTpl(lib), mobMat, tex);
      std::string cargo;
      if (shortId == "chest_minecart") cargo = "minecraft:chest";
      else if (shortId == "hopper_minecart") cargo = "minecraft:hopper";
      else if (shortId == "tnt_minecart") cargo = "minecraft:tnt";
      else if (shortId == "furnace_minecart") cargo = "minecraft:furnace";
      else if (shortId == "command_block_minecart") cargo = "minecraft:command_block";
      else if (shortId == "spawner_minecart") cargo = "minecraft:spawner";
      if (!cargo.empty()) {
        const glm::mat4 cm = mobMat * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.58f, 0.0f));
        emitItemAt(cargo, cm, 0.75f, 0u);
      }
      continue;
    }

    if (shortId == "boat" || shortId == "chest_boat" || shortId.find("_boat") != std::string::npos) {
      const std::string wood = e.variantStr.empty() ? "oak" : stripNamespace(e.variantStr);
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/boat/" + wood + ".png",
          "assets/minecraft/textures/entity/boat/oak.png"}, 165, 125, 75);
      emitEntityInst(buildBoatTpl(lib), mobMat, tex);
      continue;
    }

    if (shortId == "cow" || shortId == "mooshroom") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/cow/cow_temperate.png",
          "assets/minecraft/textures/entity/cow/cow.png"}, 100, 75, 55);
      const uint32_t tpl = buildQuadrupedTpl(lib, "cow", {8,8,6}, {0,4,-8}, {0,0},
                                             {12,18,10}, {0,5,2}, {18,4},
                                             {4,12,4}, 4.0f, 7.0f, -6.0f, 12.0f, {0,16}, 64, 64);
      emitEntityInst(tpl, e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat, tex);
      continue;
    }

    if (shortId == "pig") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/pig/pig_temperate.png",
          "assets/minecraft/textures/entity/pig/pig.png"}, 235, 165, 175);
      const uint32_t tpl = buildQuadrupedTpl(lib, "pig", {8,8,8}, {0,12,-6}, {0,0},
                                             {10,16,8}, {0,11,2}, {28,8},
                                             {4,6,4}, 3.0f, 7.0f, -5.0f, 18.0f, {0,16}, 64, 64);
      emitEntityInst(tpl, e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat, tex);
      continue;
    }

    if (shortId == "sheep") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/sheep/sheep.png", 230, 225, 220);
      const uint32_t tpl = buildQuadrupedTpl(lib, "sheep", {6,6,8}, {0,6,-8}, {0,0},
                                             {8,16,6}, {0,5,2}, {28,8},
                                             {4,12,4}, 3.0f, 7.0f, -5.0f, 12.0f, {0,16}, 64, 32);
      const glm::mat4 sm = e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat;
      emitEntityInst(tpl, sm, tex);
      continue;
    }

    if (shortId == "block_display" || shortId == "falling_block" || shortId == "tnt") {
      const std::string blk = (shortId == "tnt") ? "minecraft:tnt" : e.blockStateName;
      if (!blk.empty()) {
        glm::mat4 bm = baseTrans;
        if (e.hasDisplayTransform) {
          // NBT transformation is row-major 4x4; GLM is column-major
          glm::mat4 tr(1.0f);
          for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
              tr[c][r] = e.displayTransform[static_cast<size_t>(r * 4 + c)];
          bm = bm * tr * glm::translate(glm::mat4(1.0f), glm::vec3(0.5f));
        } else {
          bm = bm * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.5f, 0.0f));
        }
        emitItemAt(blk, bm, 1.0f, 0u);
      }
      continue;
    }

    if (shortId == "item_display") {
      if (!e.itemId.empty()) {
        emitItemAt(e.itemId, mobMat, 1.0f, 0u);
      }
      continue;
    }

    // ---- Extended Vanilla MC 1.20.1 / 26.x Entities (zero fallback boxes!) ----
    if (shortId == "marker" || shortId == "interaction" || shortId == "area_effect_cloud" || shortId == "text_display") {
      // Invisible utility/particle/text-only markers (text_display without text has no solid body)
      continue;
    }

    if (shortId == "chicken") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/chicken/chicken_temperate.png",
          "assets/minecraft/textures/entity/chicken.png"}, 235, 235, 235);
      emitEntityInst(buildChickenTpl(lib), e.isBaby ? (mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f))) : mobMat, tex);
      continue;
    }
    if (shortId == "horse" || shortId == "donkey" || shortId == "mule" ||
        shortId == "skeleton_horse" || shortId == "zombie_horse") {
      std::vector<std::string> cands;
      if (shortId == "donkey") cands = {"assets/minecraft/textures/entity/horse/donkey.png"};
      else if (shortId == "mule") cands = {"assets/minecraft/textures/entity/horse/mule.png"};
      else if (shortId == "skeleton_horse") cands = {"assets/minecraft/textures/entity/horse/horse_skeleton.png"};
      else if (shortId == "zombie_horse") cands = {"assets/minecraft/textures/entity/horse/horse_zombie.png"};
      else cands = {"assets/minecraft/textures/entity/horse/horse_brown.png", "assets/minecraft/textures/entity/horse/horse_chestnut.png"};
      const TexSlice tex = atlas.loadFirstAvailable(cands, 150, 105, 65);
      const float sc = (shortId == "donkey") ? 0.87f : ((shortId == "mule") ? 0.92f : 1.0f);
      const glm::mat4 hm = mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(e.isBaby ? sc * 0.55f : sc));
      emitEntityInst(buildHorseTpl(lib, shortId == "donkey" || shortId == "mule"), hm, tex);
      continue;
    }
    if (shortId == "cat" || shortId == "ocelot") {
      const TexSlice tex = atlas.loadFirstAvailable({
          shortId == "ocelot" ? "assets/minecraft/textures/entity/cat/ocelot.png"
                              : "assets/minecraft/textures/entity/cat/cat_tabby.png",
          "assets/minecraft/textures/entity/cat/cat_british_shorthair.png",
          "assets/minecraft/textures/entity/cat/cat_black.png"}, 215, 175, 110);
      const float sc = (shortId == "cat") ? 0.8f : 1.0f;
      emitEntityInst(buildCatTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(e.isBaby ? sc * 0.55f : sc)), tex);
      continue;
    }
    if (shortId == "spider" || shortId == "cave_spider") {
      const bool isCave = (shortId == "cave_spider");
      const TexSlice tex = atlas.loadFromJar(
          isCave ? "assets/minecraft/textures/entity/spider/cave_spider.png"
                 : "assets/minecraft/textures/entity/spider/spider.png", 55, 50, 60);
      const float sc = isCave ? 0.7f : 1.0f;
      emitEntityInst(buildSpiderTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(sc)), tex);
      continue;
    }
    if (shortId == "enderman") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/enderman/enderman.png", 25, 22, 30);
      emitEntityInst(buildEndermanTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "iron_golem") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/iron_golem/iron_golem.png", 210, 205, 195);
      emitEntityInst(buildIronGolemTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "snow_golem") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/snow_golem/snow_golem.png", 240, 248, 255);
      emitEntityInst(buildSnowGolemTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "witch") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/witch/witch.png", 85, 55, 105);
      emitEntityInst(buildWitchTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "player") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/player/wide/steve.png",
          "assets/minecraft/textures/entity/player/slim/alex.png"}, 180, 145, 115);
      emitEntityInst(buildBipedTpl(lib, false, false, false), mobMat, tex, 0xFFFFFFFFu, 2u);
      emitEquippedArmor(e, mobMat);
      emitHandItem(e.handItems[0], mobMat, true, false);
      continue;
    }
    if (shortId == "giant") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/zombie/zombie.png", 95, 145, 85);
      emitEntityInst(buildBipedTpl(lib, true, false, false), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(6.0f)), tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "bee") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/bee/bee.png", 235, 190, 50);
      emitEntityInst(buildBeeTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.7f)), tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "bat") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/bat/bat.png", 75, 65, 60);
      emitEntityInst(buildBatTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.55f)), tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "parrot") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/parrot/parrot_red_blue.png",
          "assets/minecraft/textures/entity/parrot/parrot_blue.png"}, 60, 120, 220);
      emitEntityInst(buildParrotTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "rabbit") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/rabbit/rabbit_brown.png", 165, 130, 95);
      emitEntityInst(buildRabbitTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.6f)), tex);
      continue;
    }
    if (shortId == "polar_bear") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/bear/polarbear.png", 242, 244, 248);
      emitEntityInst(buildPolarBearTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(1.2f)), tex);
      continue;
    }
    if (shortId == "turtle") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/turtle/turtle.png", 85, 155, 85);
      emitEntityInst(buildTurtleTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "dolphin") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/dolphin/dolphin.png", 175, 195, 215);
      emitEntityInst(buildDolphinTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "squid" || shortId == "glow_squid") {
      const bool isGlow = (shortId == "glow_squid");
      const TexSlice tex = atlas.loadFromJar(
          isGlow ? "assets/minecraft/textures/entity/squid/glow_squid.png"
                 : "assets/minecraft/textures/entity/squid/squid.png", 60, 85, 120);
      emitEntityInst(buildSquidTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.65f)), tex, 0xFFFFFFFFu, isGlow ? 1u : 0u);
      continue;
    }
    if (shortId == "cod") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/fish/cod.png", 180, 155, 120);
      emitEntityInst(buildFishTpl(lib, "cod", {2, 4, 7}, {0, 0}, {0.2f, 4, 4}, {22, 3}, 32, 32), mobMat, tex);
      continue;
    }
    if (shortId == "salmon") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/fish/salmon.png", 185, 85, 75);
      emitEntityInst(buildFishTpl(lib, "salmon", {2, 5, 12}, {0, 0}, {0.2f, 5, 5}, {20, 10}, 32, 32), mobMat, tex);
      continue;
    }
    if (shortId == "tropical_fish") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/fish/tropical_a.png", 235, 155, 65);
      emitEntityInst(buildFishTpl(lib, "tropical_fish", {2, 3, 6}, {0, 0}, {0.2f, 3, 4}, {22, -6}, 32, 32), mobMat, tex);
      continue;
    }
    if (shortId == "pufferfish") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/fish/pufferfish.png", 235, 195, 80);
      emitEntityInst(buildFishTpl(lib, "pufferfish", {8, 8, 8}, {0, 0}, {0.2f, 4, 3}, {15, 0}, 32, 32), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(0.75f)), tex);
      continue;
    }
    if (shortId == "tadpole") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/tadpole/tadpole.png", 85, 70, 55);
      emitEntityInst(buildFishTpl(lib, "tadpole", {3, 2, 3}, {0, 0}, {0.2f, 2, 7}, {0, 0}, 16, 16), mobMat, tex);
      continue;
    }
    if (shortId == "axolotl") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/axolotl/axolotl_lucy.png",
          "assets/minecraft/textures/entity/axolotl/axolotl_gold.png",
          "assets/minecraft/textures/entity/axolotl/axolotl_cyan.png"}, 245, 175, 200);
      emitEntityInst(buildAxolotlTpl(lib), mobMat, tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "frog") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/frog/frog_temperate.png", 195, 130, 55);
      emitEntityInst(buildFrogTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "camel") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/camel/camel.png", 215, 175, 105);
      emitEntityInst(buildCamelTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "sniffer") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/sniffer/sniffer.png", 155, 65, 55);
      emitEntityInst(buildSnifferTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "strider") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/strider/strider.png", 175, 75, 85);
      emitEntityInst(buildStriderTpl(lib), mobMat, tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "hoglin" || shortId == "zoglin") {
      const TexSlice tex = atlas.loadFromJar(
          shortId == "zoglin" ? "assets/minecraft/textures/entity/hoglin/zoglin.png"
                              : "assets/minecraft/textures/entity/hoglin/hoglin.png", 175, 110, 95);
      emitEntityInst(buildHoglinTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "ravager") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/illager/ravager.png", 110, 110, 115);
      emitEntityInst(buildRavagerTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "blaze") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/blaze/blaze.png", 245, 180, 45);
      emitEntityInst(buildBlazeTpl(lib), mobMat, tex, 0xFFFFFFFFu, 1u);
      continue;
    }
    if (shortId == "ghast") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/ghast/ghast.png", 240, 240, 245);
      emitEntityInst(buildGhastTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(4.0f)), tex);
      continue;
    }
    if (shortId == "shulker") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/shulker/shulker.png", 145, 95, 145);
      emitEntityInst(buildShulkerTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "silverfish" || shortId == "endermite") {
      const bool isEm = (shortId == "endermite");
      const TexSlice tex = atlas.loadFromJar(
          isEm ? "assets/minecraft/textures/entity/endermite/endermite.png"
               : "assets/minecraft/textures/entity/silverfish/silverfish.png", 120, 120, 125);
      emitEntityInst(buildSilverfishTpl(lib, isEm), mobMat, tex);
      continue;
    }
    if (shortId == "phantom") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/phantom/phantom.png", 75, 90, 145);
      emitEntityInst(buildPhantomTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "allay" || shortId == "vex") {
      const bool isAllay = (shortId == "allay");
      const TexSlice tex = atlas.loadFromJar(
          isAllay ? "assets/minecraft/textures/entity/allay/allay.png"
                  : "assets/minecraft/textures/entity/illager/vex.png", 105, 225, 245);
      emitEntityInst(buildAllayVexTpl(lib), mobMat, tex, 0xFFFFFFFFu, (isAllay ? 1u : 0u) | 2u);
      continue;
    }
    if (shortId == "warden") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/warden/warden.png", 25, 65, 75);
      emitEntityInst(buildWardenTpl(lib), mobMat, tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "wither") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/wither/wither.png", 45, 45, 50);
      emitEntityInst(buildWitherTpl(lib), mobMat * glm::scale(glm::mat4(1.0f), glm::vec3(2.0f)), tex);
      continue;
    }
    if (shortId == "ender_dragon") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/enderdragon/dragon.png", 35, 30, 42);
      emitEntityInst(buildEnderDragonTpl(lib), mobMat, tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "end_crystal") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/end_crystal/end_crystal.png", 230, 80, 230);
      emitEntityInst(buildEndCrystalTpl(lib), mobMat, tex, 0xFFFFFFFFu, 1u | 2u);
      continue;
    }
    if (shortId == "painting") {
      const std::string pName = e.variantStr.empty() ? "kebab" : stripNamespace(e.variantStr);
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/painting/" + pName + ".png",
          "assets/minecraft/textures/painting/kebab.png",
          "assets/minecraft/textures/painting/alban.png"}, 160, 120, 85);
      const glm::mat4 pm = baseTrans * itemFrameFacingMatrix(e.facing >= 0 ? e.facing : 3);
      emitEntityInst(buildPaintingTpl(lib), pm, tex);
      continue;
    }
    if (shortId == "leash_knot") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/lead_knot/lead_knot.png", 145, 110, 70);
      emitEntityInst(buildSmallCubeTpl(lib, "leash_knot", 0.19f, 0.45f), mobMat, tex);
      continue;
    }
    if (shortId == "evoker_fangs") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/illager/evoker_fangs.png", 105, 100, 110);
      emitEntityInst(buildEvokerFangsTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "arrow" || shortId == "spectral_arrow") {
      const TexSlice tex = atlas.loadFromJar(
          shortId == "spectral_arrow" ? "assets/minecraft/textures/entity/projectiles/arrow_spectral.png"
                                      : "assets/minecraft/textures/entity/projectiles/arrow.png", 220, 200, 140);
      emitEntityInst(buildArrowTpl(lib), mobMat, tex, 0xFFFFFFFFu, 2u);
      continue;
    }
    if (shortId == "trident") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/trident/trident.png", 80, 195, 185);
      emitEntityInst(buildTridentTpl(lib), mobMat, tex);
      continue;
    }
    if (shortId == "fishing_bobber") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/fishing/fishing_hook.png", 215, 65, 65);
      emitEntityInst(buildSmallCubeTpl(lib, "bobber", 0.12f, 0.24f), mobMat, tex);
      continue;
    }
    if (shortId == "experience_orb") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/experience/experience_orb.png", 140, 245, 65);
      emitEntityInst(buildSmallCubeTpl(lib, "xp_orb", 0.16f, 0.32f), mobMat, tex, packRgba8(150, 255, 70), 1u);
      continue;
    }
    if (shortId == "shulker_bullet") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/shulker/spark.png", 240, 235, 255);
      emitEntityInst(buildSmallCubeTpl(lib, "shulker_bullet", 0.18f, 0.36f), mobMat, tex, 0xFFFFFFFFu, 1u);
      continue;
    }
    if (shortId == "wither_skull") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/wither/wither.png", 50, 50, 55);
      emitEntityInst(buildSmallCubeTpl(lib, "wither_skull", 0.2f, 0.4f), mobMat, tex);
      continue;
    }
    if (shortId == "llama_spit") {
      const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/llama/llama_spit.png", 240, 240, 235);
      emitEntityInst(buildSmallCubeTpl(lib, "llama_spit", 0.15f, 0.3f), mobMat, tex);
      continue;
    }
    if (shortId == "lightning_bolt") {
      const TexSlice tex = atlas.loadFromJar("__white__", 220, 240, 255);
      emitEntityInst(buildLightningBoltTpl(lib), mobMat, tex, packRgba8(210, 238, 255), 1u);
      continue;
    }
    // Item-sprite projectiles (render as crisp 3D-extruded 16x16 sprites!)
    if (shortId == "snowball" || shortId == "egg" || shortId == "ender_pearl" ||
        shortId == "eye_of_ender" || shortId == "experience_bottle" ||
        shortId == "potion" || shortId == "splash_potion" ||
        shortId == "fireball" || shortId == "small_fireball" ||
        shortId == "dragon_fireball" || shortId == "firework_rocket") {
      std::string itemName = "minecraft:" + shortId;
      if (shortId == "eye_of_ender") itemName = "minecraft:ender_eye";
      else if (shortId == "fireball" || shortId == "small_fireball") itemName = "minecraft:fire_charge";
      else if (shortId == "potion") itemName = "minecraft:splash_potion";
      const uint32_t emiss = (shortId == "fireball" || shortId == "small_fireball" || shortId == "dragon_fireball") ? 1u : 0u;
      if (shortId == "dragon_fireball") {
        const TexSlice tex = atlas.loadFromJar("assets/minecraft/textures/entity/enderdragon/dragon_fireball.png", 200, 60, 220);
        emitEntityInst(buildSmallCubeTpl(lib, "dragon_fireball", 0.3f, 0.6f), mobMat, tex, 0xFFFFFFFFu, 1u);
      } else {
        emitItemAt(itemName, mobMat * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.25f, 0.0f)), 0.45f, emiss);
      }
      continue;
    }

    // Generic fallback for any modded/unknown entity IDs
    ++fallbackCount;
    const uint32_t h = static_cast<uint32_t>(std::hash<std::string>{}(shortId));
    const uint8_t cr = static_cast<uint8_t>(96u + (h & 0x7Fu));
    const uint8_t cg = static_cast<uint8_t>(96u + ((h >> 7u) & 0x7Fu));
    const uint8_t cb = static_cast<uint8_t>(96u + ((h >> 14u) & 0x7Fu));
    const TexSlice fbTex = atlas.loadFromJar("__missing_" + shortId, cr, cg, cb);
    emitEntityInst(buildFallbackBoxTpl(lib), mobMat, fbTex);
  }

  // Emit hardware-instanced sign boards + sign text glyphs (all in the exact same 1 MDI draw call!)
  size_t renderedSignBoardCount = 0;
  if (anySignStates || !signs.empty()) {
    // 1. Index parsed TileEntity sign texts by world block coordinate (x, y, z)
    std::unordered_map<uint64_t, const SchematicSign*> signTextByPos;
    signTextByPos.reserve(signs.size() * 2u + 1u);
    for (const auto& s : signs) {
      signTextByPos[packBlockPosKey(s.x, s.y, s.z)] = &s;
    }

    // 2. Fast palette-filtered scan of rmWorld to locate EVERY sign block (with or without text!)
    const uint32_t nStates = baker.internedStateCount();
    std::vector<uint8_t> isSignSid(nStates, 0u);
    for (uint32_t sid = 1u; sid < nStates; ++sid) {
      if (isSignBlockShortName(stripNamespace(baker.blockNameOf(static_cast<uint16_t>(sid))))) {
        isSignSid[sid] = 1u;
      }
    }

    struct PlacedSignBlock {
      int32_t x, y, z;
      uint16_t sid;
    };
    std::vector<PlacedSignBlock> placedSigns;
    if (anySignStates && !rmWorld.sectionGrid.empty()) {
      const uint32_t strideZ = rmWorld.dimSecX;
      const uint32_t strideY = rmWorld.dimSecX * rmWorld.dimSecZ;
      for (uint32_t sy = 0; sy < rmWorld.dimSecY; ++sy) {
        for (uint32_t sz = 0; sz < rmWorld.dimSecZ; ++sz) {
          const size_t rowBase = size_t(sy) * strideY + size_t(sz) * strideZ;
          for (uint32_t sx = 0; sx < rmWorld.dimSecX; ++sx) {
            const int32_t entry = rmWorld.sectionGrid[rowBase + sx];
            if (entry == 0) continue;
            const int32_t baseX = (rmWorld.minSecX + static_cast<int32_t>(sx)) * 16;
            const int32_t baseY = (rmWorld.minSecY + static_cast<int32_t>(sy)) * 16;
            const int32_t baseZ = (rmWorld.minSecZ + static_cast<int32_t>(sz)) * 16;
            if (entry < 0) {
              const uint16_t sid = static_cast<uint16_t>(-(entry + 1));
              if (sid < nStates && isSignSid[sid]) {
                for (int ly = 0; ly < 16; ++ly)
                  for (int lz = 0; lz < 16; ++lz)
                    for (int lx = 0; lx < 16; ++lx)
                      placedSigns.push_back({baseX + lx, baseY + ly, baseZ + lz, sid});
              }
              continue;
            }
            const uint32_t brickIdx = static_cast<uint32_t>(entry - 1);
            const RaymarchBrickMeta& bm = rmWorld.brickMeta[brickIdx];
            const uint32_t bpeLog2 = bm.packInfo & 7u;
            const uint32_t palWords = bm.packInfo >> 3u;
            const uint32_t* brickData = rmWorld.brickVoxels.data() + bm.dataOffset;
            if (bpeLog2 == 4u) {
              for (uint32_t wi = 0; wi < 2048u; ++wi) {
                const uint32_t w = brickData[wi];
                if (w == 0u) continue;
                const uint16_t s0 = static_cast<uint16_t>(w & 0xFFFFu);
                if (s0 < nStates && isSignSid[s0]) {
                  const uint32_t vIdx = wi * 2u;
                  placedSigns.push_back({baseX + static_cast<int32_t>(vIdx & 15u),
                                         baseY + static_cast<int32_t>(vIdx >> 8u),
                                         baseZ + static_cast<int32_t>((vIdx >> 4u) & 15u), s0});
                }
                const uint16_t s1 = static_cast<uint16_t>(w >> 16u);
                if (s1 < nStates && isSignSid[s1]) {
                  const uint32_t vIdx = wi * 2u + 1u;
                  placedSigns.push_back({baseX + static_cast<int32_t>(vIdx & 15u),
                                         baseY + static_cast<int32_t>(vIdx >> 8u),
                                         baseZ + static_cast<int32_t>((vIdx >> 4u) & 15u), s1});
                }
              }
              continue;
            }

            uint8_t localIsSign[256]{};
            uint16_t localSid[256]{};
            bool brickHasSign = false;
            const uint32_t palCap = std::min<uint32_t>(palWords, 128u);
            for (uint32_t pw = 0; pw < palCap; ++pw) {
              const uint32_t w = brickData[pw];
              const uint16_t s0 = static_cast<uint16_t>(w & 0xFFFFu);
              const uint16_t s1 = static_cast<uint16_t>(w >> 16u);
              localSid[pw * 2u] = s0;
              localSid[pw * 2u + 1u] = s1;
              if (s0 < nStates && isSignSid[s0]) {
                localIsSign[pw * 2u] = 1u;
                brickHasSign = true;
              }
              if (s1 < nStates && isSignSid[s1]) {
                localIsSign[pw * 2u + 1u] = 1u;
                brickHasSign = true;
              }
            }
            if (!brickHasSign) continue;

            const uint32_t* idxSrc = brickData + palWords;
            const uint32_t perWordLog2 = 5u - bpeLog2;
            const uint32_t perWord = 1u << perWordLog2;
            const uint32_t bitStep = 1u << bpeLog2;
            const uint32_t bitMask = (1u << bitStep) - 1u;
            const uint32_t idxWords = 4096u >> perWordLog2;
            const bool zeroIsSign = (localIsSign[0] != 0u);
            for (uint32_t wi = 0; wi < idxWords; ++wi) {
              uint32_t w = idxSrc[wi];
              if (w == 0u && !zeroIsSign) continue;
              const uint32_t baseV = wi << perWordLog2;
              for (uint32_t k = 0; k < perWord; ++k) {
                const uint32_t palIdx = w & bitMask;
                if (localIsSign[palIdx]) {
                  const uint32_t vIdx = baseV + k;
                  placedSigns.push_back({baseX + static_cast<int32_t>(vIdx & 15u),
                                         baseY + static_cast<int32_t>(vIdx >> 8u),
                                         baseZ + static_cast<int32_t>((vIdx >> 4u) & 15u),
                                         localSid[palIdx]});
                }
                w >>= bitStep;
              }
            }
          }
        }
      }
    }

    SignFontAtlas fontAtlas(atlas, baker.jar());
    const uint32_t glyphTplId = buildUnitGlyphQuadTpl(lib);
    std::vector<uint32_t> codepoints;

    auto emitFace = [&](const SignFaceText& face, const glm::mat4& faceMat, float maxLinePx, float lineHeightPx) {
      if (!face.hasAnyText()) return;
      uint8_t dr = 0, dg = 0, db = 0;
      bool isBlack = false;
      lookupSignDyeRgb(face.color, dr, dg, db, isBlack);

      const uint32_t darkCol = packRgba8(
          static_cast<uint8_t>(static_cast<float>(dr) * 0.4f),
          static_cast<uint8_t>(static_cast<float>(dg) * 0.4f),
          static_cast<uint8_t>(static_cast<float>(db) * 0.4f),
          255u);
      const uint32_t fgCol = face.glowing ? packRgba8(dr, dg, db, 255u) : darkCol;
      const uint32_t outlineCol = isBlack ? packRgba8(240, 235, 204, 255) : darkCol;
      const uint32_t glowFlag = face.glowing ? 1u : 0u;

      constexpr float kPxToBlock = 1.0f / 96.0f;
      const float totalTextH = 4.0f * lineHeightPx;

      for (int li = 0; li < 4; ++li) {
        if (face.lines[static_cast<size_t>(li)].empty()) continue;
        decodeUtf8Codepoints(face.lines[static_cast<size_t>(li)], codepoints);
        if (codepoints.empty()) continue;

        float lineW = 0.0f;
        size_t fitCount = 0;
        for (size_t ci = 0; ci < codepoints.size(); ++ci) {
          const float adv = fontAtlas.getGlyph(codepoints[ci]).advance;
          if (ci > 0 && lineW + adv > maxLinePx) break;
          lineW += adv;
          fitCount = ci + 1;
        }
        if (fitCount == 0) continue;

        float curX = -0.5f * lineW;
        const float lineTopY = 0.5f * totalTextH - static_cast<float>(li) * lineHeightPx - 1.0f;

        for (size_t ci = 0; ci < fitCount; ++ci) {
          const GlyphMetric gm = fontAtlas.getGlyph(codepoints[ci]);
          if (gm.drawable) {
            TexSlice slice{};
            slice.layer = gm.layer;
            std::memcpy(slice.uvRect, gm.uvRect, sizeof(slice.uvRect));

            if (face.glowing) {
              static constexpr float kOff[8][2] = {
                  {-1, -1}, {0, -1}, {1, -1},
                  {-1,  0},          {1,  0},
                  {-1,  1}, {0,  1}, {1,  1},
              };
              for (int oi = 0; oi < 8; ++oi) {
                const float gx = (curX + kOff[oi][0] * gm.outlinePx) * kPxToBlock;
                const float gy = (lineTopY + gm.yOffset + kOff[oi][1] * gm.outlinePx) * kPxToBlock;
                const glm::mat4 m = faceMat *
                                    glm::translate(glm::mat4(1.0f), glm::vec3(gx, gy, -0.0012f)) *
                                    glm::scale(glm::mat4(1.0f), glm::vec3(gm.quadW * kPxToBlock, gm.quadH * kPxToBlock, 1.0f));
                emitEntityInst(glyphTplId, m, slice, outlineCol, 1u | 2u);
              }
            }

            const float gx = curX * kPxToBlock;
            const float gy = (lineTopY + gm.yOffset) * kPxToBlock;
            const glm::mat4 m = faceMat *
                                glm::translate(glm::mat4(1.0f), glm::vec3(gx, gy, 0.0f)) *
                                glm::scale(glm::mat4(1.0f), glm::vec3(gm.quadW * kPxToBlock, gm.quadH * kPxToBlock, 1.0f));
            emitEntityInst(glyphTplId, m, slice, fgCol, glowFlag | 2u);
          }
          curX += gm.advance;
        }
      }
    };

    for (const auto& ps : placedSigns) {
      const std::string_view blkName = baker.blockNameOf(ps.sid);
      const std::string_view stateDesc = baker.stateDescriptionOf(ps.sid);
      const std::string shortBlk = stripNamespace(blkName);

      const bool isWallHanging = shortBlk.ends_with("_wall_hanging_sign");
      const bool isHanging = !isWallHanging && shortBlk.ends_with("_hanging_sign");
      const bool isWall = !isWallHanging && shortBlk.ends_with("_wall_sign");

      std::string wood = "oak";
      if (isWallHanging) wood = shortBlk.substr(0, shortBlk.size() - 18);
      else if (isHanging) wood = shortBlk.substr(0, shortBlk.size() - 13);
      else if (isWall) wood = shortBlk.substr(0, shortBlk.size() - 10);
      else if (shortBlk.ends_with("_sign")) wood = shortBlk.substr(0, shortBlk.size() - 5);

      float rotYDeg = 0.0f;
      if (isWall || isWallHanging) {
        const std::string facing = extractStateProp(stateDesc, "facing");
        if (facing == "west") rotYDeg = 90.0f;
        else if (facing == "north") rotYDeg = 180.0f;
        else if (facing == "east") rotYDeg = 270.0f;
        else rotYDeg = 0.0f;
      } else {
        const std::string rotStr = extractStateProp(stateDesc, "rotation");
        const int rotIdx = rotStr.empty() ? 0 : (std::atoi(rotStr.c_str()) & 15);
        // Smooth exact 22.5-degree vanilla standing/hanging sign rotation!
        rotYDeg = static_cast<float>(rotIdx) * 22.5f;
      }

      const glm::vec3 blockCenterRel(
          static_cast<float>(static_cast<double>(ps.x) + 0.5 - originX),
          static_cast<float>(static_cast<double>(ps.y) + 0.5 - originY),
          static_cast<float>(static_cast<double>(ps.z) + 0.5 - originZ));
      const glm::mat4 boardRot = glm::rotate(glm::mat4(1.0f), -rotYDeg * kDegToRad, glm::vec3(0, 1, 0));
      const glm::mat4 baseSignMat = glm::translate(glm::mat4(1.0f), blockCenterRel) * boardRot;

      // 3. Emit instanced sign board mesh with authentic 32x32 wood sign texture!
      const std::string signTexPath = (isHanging || isWallHanging)
                                          ? ("assets/minecraft/textures/block/" + wood + "_hanging_sign.png")
                                          : ("assets/minecraft/textures/block/" + wood + "_sign.png");
      const TexSlice signTex = atlas.loadFirstAvailable(
          {signTexPath, "assets/minecraft/textures/block/oak_sign.png"}, 175, 138, 85);
      const uint32_t boardTplId = buildSignBoardTpl(lib, isWall, isHanging, isWallHanging);
      emitEntityInst(boardTplId, baseSignMat, signTex);
      ++renderedSignBoardCount;

      // 4. Emit front & back sign text if a TileEntity exists at this position!
      auto it = signTextByPos.find(packBlockPosKey(ps.x, ps.y, ps.z));
      if (it == signTextByPos.end()) continue;
      const SchematicSign& sign = *it->second;

      // Unclipped full vanilla sign board centers!
      float boardYCenter = 13.33f / 16.0f;
      float frontZ = 8.67f / 16.0f;
      float backZ = 7.33f / 16.0f;
      float maxLinePx = 90.0f;
      float lineHeightPx = 10.0f;
      if (isWall) {
        boardYCenter = 8.33f / 16.0f;
        frontZ = 1.67f / 16.0f;
        backZ = 0.33f / 16.0f;
      } else if (isHanging || isWallHanging) {
        boardYCenter = 5.0f / 16.0f;
        frontZ = 9.0f / 16.0f;
        backZ = 7.0f / 16.0f;
        maxLinePx = 60.0f;
        lineHeightPx = 9.0f;
      }

      constexpr float kZBias = 0.005f;
      const glm::mat4 frontMat = baseSignMat * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, boardYCenter - 0.5f, (frontZ - 0.5f) + kZBias));
      emitFace(sign.front, frontMat, maxLinePx, lineHeightPx);

      if (!isWall && sign.back.hasAnyText()) {
        const glm::mat4 backMat = baseSignMat *
                                  glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, boardYCenter - 0.5f, (backZ - 0.5f) - kZBias)) *
                                  glm::rotate(glm::mat4(1.0f), 180.0f * kDegToRad, glm::vec3(0, 1, 0));
        emitFace(sign.back, backMat, maxLinePx, lineHeightPx);
      }
    }
  }

  // Sort ALL instances by templateId to coalesce into minimal hardware-instanced draw calls!
  std::sort(pending.begin(), pending.end(), [](const PendingInstance& a, const PendingInstance& b) {
    if (a.templateId != b.templateId) return a.templateId < b.templateId;
    return a.gpu.texLayer < b.gpu.texLayer;
  });

  scene.instances.reserve(pending.size());
  size_t i = 0;
  while (i < pending.size()) {
    const uint32_t tid = pending[i].templateId;
    const uint32_t first = static_cast<uint32_t>(scene.instances.size());
    while (i < pending.size() && pending[i].templateId == tid) {
      scene.instances.push_back(pending[i].gpu);
      ++i;
    }
    const uint32_t count = static_cast<uint32_t>(scene.instances.size()) - first;
    if (count > 0u && tid < scene.templates.size() && scene.templates[tid].indexCount > 0u) {
      scene.batches.push_back({tid, first, count});
    }
  }

  scene.texAtlas = atlas.finalize();
  scene.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

  std::printf("[EntityMesher] Parsed %u entities + %zu signs -> %zu GPU instances, 1 MDI draw call (%zu indirect batches, %zu templates, %u atlas layers, %zu verts, %zu indices, %u fallbacks, %.2f ms)\n",
              scene.parsedEntityCount,
              renderedSignBoardCount,
              scene.instances.size(),
              scene.batches.size(),
              scene.templates.size(),
              scene.texAtlas.layerCount,
              scene.vertices.size(),
              scene.indices.size(),
              fallbackCount,
              scene.buildMs);
  return scene;
}

} // namespace tuff::vkc
