#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tuff::vkc {

// Parsed entity from .litematic / .schem / .nbt (world-space coordinates).
struct SchematicEntity {
  std::string id; // e.g. "minecraft:creeper", "minecraft:item_frame"
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  float yaw = 0.0f;   // Minecraft yaw in degrees (0 = +Z South, 90 = -X West)
  float pitch = 0.0f; // Minecraft pitch in degrees

  // Hanging / attachment data (item_frame, glow_item_frame, painting)
  int32_t facing = -1; // 0=DOWN(-Y), 1=UP(+Y), 2=NORTH(-Z), 3=SOUTH(+Z), 4=WEST(-X), 5=EAST(+X)
  int32_t tileX = 0;
  int32_t tileY = 0;
  int32_t tileZ = 0;
  bool hasTilePos = false;

  // Common state flags
  bool invisible = false;
  bool isBaby = false;
  bool sitting = false;
  bool sleeping = false;
  bool noBasePlate = false;
  bool showArms = false;
  bool smallArmorStand = false;
  bool sheared = false;

  // Variant / sizing fields
  int32_t size = 0;         // slime / magma_cube / phantom size
  int32_t variantInt = -1;  // llama / horse / rabbit / tropical_fish / etc.
  int32_t collarColor = -1; // wolf / cat / sheep dye color (0..15)
  std::string variantStr;   // fox.Type, panda.MainGene, boat.Type, painting.variant, villager.type
  std::string professionStr;// villager / zombie_villager profession

  // Held / framed / dropped item & armor
  std::string itemId;       // Item.id (dropped item, item_frame, item_display)
  int32_t itemRotation = 0; // item_frame ItemRotation (0..7, 45 deg increments)
  std::array<std::string, 4> armorItems{}; // [0]=boots, [1]=leggings, [2]=chestplate, [3]=helmet
  std::array<std::string, 2> handItems{};  // [0]=mainHand, [1]=offHand

  // Block display / falling block / minecart custom display
  std::string blockStateName;
  std::array<float, 16> displayTransform{};
  bool hasDisplayTransform = false;

  // Armor stand pose angles in degrees (X, Y, Z Euler)
  std::array<float, 3> poseHead{0.0f, 0.0f, 0.0f};
  std::array<float, 3> poseBody{0.0f, 0.0f, 0.0f};
  std::array<float, 3> poseLeftArm{-10.0f, 0.0f, -10.0f};
  std::array<float, 3> poseRightArm{-15.0f, 0.0f, 10.0f};
  std::array<float, 3> poseLeftLeg{-1.0f, 0.0f, -1.0f};
  std::array<float, 3> poseRightLeg{1.0f, 0.0f, 1.0f};
  bool hasCustomPose = false;
};

// Parsed sign face text (MC 1.20+ front_text/back_text and legacy Text1..Text4).
struct SignFaceText {
  std::array<std::string, 4> lines{};
  std::string color = "black";
  bool glowing = false;

  bool hasAnyText() const noexcept {
    for (const auto& s : lines) {
      if (!s.empty()) return true;
    }
    return false;
  }
};

// Parsed sign / hanging_sign block entity from TileEntities.
struct SchematicSign {
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
  SignFaceText front{};
  SignFaceText back{};
};

// Vertex format for shared entity mesh templates (32 bytes).
struct EntityVertex {
  float pos[3];    // Local template-space position in blocks
  float normal[3]; // Local template-space unit normal
  float uv[2];     // Normalized [0..1] UV within the texture's active region
};
static_assert(sizeof(EntityVertex) == 32, "EntityVertex must be 32 bytes");

// Shared indexed triangle mesh template (one per entity/item archetype).
struct EntityMeshTemplate {
  uint32_t vertexOffset = 0;
  uint32_t indexOffset = 0;
  uint32_t indexCount = 0;
  std::string debugName;
};

// Per-instance GPU payload for hardware instanced drawing (96 bytes, std430).
struct alignas(16) EntityInstanceGpu {
  float model[16];     // Column-major mat4: template local space -> world space (relative to worldOrigin)
  float uvRect[4];     // (uOff, vOff, uScale, vScale) in entity atlas (or (0,0,1,1) for block atlas)
  uint32_t texLayer;   // Layer index into uEntityTex (or uBlockTex if flags & 4)
  uint32_t tintRgba;   // Packed UNORM8 RGBA tint (R in bits 0..7, ..., A in bits 24..31)
  uint32_t flags;      // bit 0: emissive/fullbright, bit 1: doubleSided, bit 2: useBlockAtlas
  uint32_t pad0;
};
static_assert(sizeof(EntityInstanceGpu) == 96, "EntityInstanceGpu must be 96 bytes");
static_assert(offsetof(EntityInstanceGpu, model) == 0);
static_assert(offsetof(EntityInstanceGpu, uvRect) == 64);
static_assert(offsetof(EntityInstanceGpu, texLayer) == 80);

// Contiguous range of instances sharing one EntityMeshTemplate (1 vkCmdDrawIndexed call).
struct EntityDrawBatch {
  uint32_t templateId = 0;
  uint32_t firstInstance = 0;
  uint32_t instanceCount = 0;
};

// Crisp 2D texture array holding all referenced entity & item textures (1:1 texels, top-left aligned).
struct EntityTextureAtlas {
  uint32_t width = 128;
  uint32_t height = 128;
  uint32_t layerCount = 0;
  std::vector<uint8_t> rgbaLayers; // layerCount * width * height * 4
};

// Complete GPU-ready instanced entity scene.
struct EntityRenderScene {
  // Double-precision world origin subtracted from EntityInstanceGpu::model translation
  // so float32 mat4 stays razor-precise even at huge coordinates.
  double originX = 0.0;
  double originY = 0.0;
  double originZ = 0.0;

  std::vector<EntityVertex> vertices;
  std::vector<uint32_t> indices;
  std::vector<EntityMeshTemplate> templates;
  std::vector<EntityInstanceGpu> instances;
  std::vector<EntityDrawBatch> batches;
  EntityTextureAtlas texAtlas;

  uint32_t parsedEntityCount = 0;
  double buildMs = 0.0;

  bool empty() const noexcept { return instances.empty() || batches.empty(); }

  void clearCpuData() {
    std::vector<EntityVertex>().swap(vertices);
    std::vector<uint32_t>().swap(indices);
    std::vector<EntityInstanceGpu>().swap(instances);
    std::vector<uint8_t>().swap(texAtlas.rgbaLayers);
  }
};

} // namespace tuff::vkc
