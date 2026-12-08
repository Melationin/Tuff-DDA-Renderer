#include "entity_mesher.hpp"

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

      if (w <= kAtlasSize && h <= kAtlasSize) {
        for (uint32_t y = 0; y < h; ++y) {
          std::memcpy(dst + size_t(y) * kAtlasSize * 4u,
                      rgba.data() + size_t(y) * w * 4u,
                      size_t(w) * 4u);
        }
        // Duplicate rightmost column & bottom row by 1px to avoid any edge clamping artifacts
        if (w < kAtlasSize) {
          for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(dst + (size_t(y) * kAtlasSize + w) * 4u,
                        dst + (size_t(y) * kAtlasSize + (w - 1u)) * 4u, 4u);
          }
        }
        if (h < kAtlasSize) {
          std::memcpy(dst + size_t(h) * kAtlasSize * 4u,
                      dst + size_t(h - 1u) * kAtlasSize * 4u,
                      size_t(std::min(w + 1u, kAtlasSize)) * 4u);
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
        const uint32_t dstW = std::min(w, kAtlasSize);
        const uint32_t dstH = std::min(h, kAtlasSize);
        for (uint32_t y = 0; y < dstH; ++y) {
          const uint32_t sy = (y * h) / dstH;
          for (uint32_t x = 0; x < dstW; ++x) {
            const uint32_t sx = (x * w) / dstW;
            std::memcpy(dst + (size_t(y) * kAtlasSize + x) * 4u,
                        rgba.data() + (size_t(sy) * w + sx) * 4u, 4u);
          }
        }
        slice.layer = layerIdx;
        slice.uvRect[0] = 0.0f;
        slice.uvRect[1] = 0.0f;
        slice.uvRect[2] = static_cast<float>(dstW) / static_cast<float>(kAtlasSize);
        slice.uvRect[3] = static_cast<float>(dstH) / static_cast<float>(kAtlasSize);
        slice.origW = dstW;
        slice.origH = dstH;
        slice.valid = true;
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
    }
    for (const auto& h : e.handItems) {
      tryInternItemBlock(h);
    }
  }
  if (needBirch) {
    baker.internBlockState("minecraft:birch_planks", {});
  }
}

EntityRenderScene buildEntityRenderScene(
    const std::vector<SchematicEntity>& entities,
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
  if (entities.empty()) {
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
        shortId == "tnt_minecart" || shortId == "furnace_minecart") {
      const TexSlice tex = atlas.loadFirstAvailable({
          "assets/minecraft/textures/entity/minecart/minecart.png",
          "assets/minecraft/textures/entity/minecart.png"}, 120, 120, 125);
      emitEntityInst(buildMinecartTpl(lib), mobMat, tex);
      std::string cargo;
      if (shortId == "chest_minecart") cargo = "minecraft:chest";
      else if (shortId == "hopper_minecart") cargo = "minecraft:hopper";
      else if (shortId == "tnt_minecart") cargo = "minecraft:tnt";
      else if (shortId == "furnace_minecart") cargo = "minecraft:furnace";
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

    // Generic fallback for any remaining entity IDs (visible tinted box so nothing silently vanishes)
    const uint32_t h = static_cast<uint32_t>(std::hash<std::string>{}(shortId));
    const uint8_t cr = static_cast<uint8_t>(96u + (h & 0x7Fu));
    const uint8_t cg = static_cast<uint8_t>(96u + ((h >> 7u) & 0x7Fu));
    const uint8_t cb = static_cast<uint8_t>(96u + ((h >> 14u) & 0x7Fu));
    const TexSlice fbTex = atlas.loadFromJar("__missing_" + shortId, cr, cg, cb);
    emitEntityInst(buildFallbackBoxTpl(lib), mobMat, fbTex);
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

  std::printf("[EntityMesher] Parsed %u entities -> %zu GPU instances, 1 MDI draw call (%zu indirect batches, %zu templates, %u atlas layers, %zu verts, %zu indices, %.2f ms)\n",
              scene.parsedEntityCount,
              scene.instances.size(),
              scene.batches.size(),
              scene.templates.size(),
              scene.texAtlas.layerCount,
              scene.vertices.size(),
              scene.indices.size(),
              scene.buildMs);
  return scene;
}

} // namespace tuff::vkc
