#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tuff::vkc {

constexpr uint32_t kSectionSize = 16;
constexpr uint32_t kPaddedSize = 18;
constexpr uint32_t kPaddedVolume = kPaddedSize * kPaddedSize * kPaddedSize; // 5832
constexpr uint32_t kMaxBatchSections = 256;
constexpr uint32_t kBucketCount = 21; // 0..5:Opaque, 6..11:CutoutCube, 12:CutoutDouble, 13:Translucent, 14..16:CustomOpaqueInst, 17..19:CustomCutoutInst, 20:CustomTranslucent
constexpr uint32_t kMaxRenderBlocks = 65535u;
constexpr uint32_t kMaxQuadsPerDraw = 65536u;
constexpr uint32_t kOpaqueDistanceBins = 4;
constexpr uint32_t kBlockFlagSmartLeaf = (1u << 21u);
constexpr uint32_t kBlockFlagWaterlogged = (1u << 22u);
constexpr uint32_t kNearTranslucentScratchFaces = 65536u;
constexpr uint32_t kNearCustomTranslucentScratch = 32768u;
constexpr uint32_t kMeshletMaxFaces = 32u;

enum class RenderBlockId : uint16_t {
  Air = 0,
  Stone,
  Dirt,
  GrassBlock,
  Cobblestone,
  Bedrock,
  Sand,
  Gravel,
  OakLog,
  OakLeaves,
  BirchLog,
  BirchLeaves,
  SpruceLog,
  SpruceLeaves,
  Water,
  TallGrass,
  Poppy,
  Dandelion,
  Glass,
  Ice,
  SnowBlock,
  Deepslate,
  CoalOre,
  IronOre,
  DiamondOre,
  OakPlanks,
  Clay,
  SandStone,
  Count
};

enum RenderLayer : uint8_t {
  RL_Air = 0,
  RL_Opaque = 1,
  RL_CutoutCube = 2,
  RL_CrossPlant = 3,
  RL_Water = 4,
  RL_TranslucentCube = 5,
  RL_CustomModel = 6
};

enum TintMode : uint8_t {
  TM_None = 0,
  TM_Grass = 1,
  TM_Foliage = 2,
  TM_Water = 3,
  TM_GrassTopAndOverlay = 4,
  TM_FixedTint = 5
};

enum QuadKind : uint8_t {
  QK_Cube = 0,
  QK_WaterTop = 1,
  QK_CrossA = 2,
  QK_CrossB = 3,
  QK_GrassOverlay = 4,
  QK_WaterUnderside = 5
};

// 48 bytes, std430-compatible
struct alignas(16) BlockRenderInfo {
  uint32_t faceTex[3]; // [0]=(+X | (-X<<16)), [1]=(+Y | (-Y<<16)), [2]=(+Z | (-Z<<16))
  // bits 0..3: renderLayer, bit 4: occludes, bit 5: cullSameType,
  // bits 6..8: tintMode (0=none,1=grass,2=foliage,3=water,4=grassTop+overlay,5=fixedTint),
  // bits 9..20: overlayTexLayer (12b), bit 21: smartLeaf, bit 22: waterlogged
  uint32_t meta;
  uint32_t bakedQuadOffset;
  uint32_t bakedQuadCount;
  uint32_t waterTexLayer;
  // bits 0..1: lodClass (0=Air,1=Opaque,2=Cutout,3=Translucent), bits 2..7: lodFaceOccludes (+X,-X,+Y,-Y,+Z,-Z),
  // bit 8: lodCullSameType, bit 9: lodDoubleSided, bits 10..12: lodTintMode,
  // bit 13: lodIsThin, bit 14: lodIsStair, bit 15: reserved, bits 16..31: lodFixedTint565
  uint32_t lodMeta;
  // 6 faces x 5-bit inset (0..15 in 1/16th block units): dir d at bits (d*5 .. d*5+4)
  uint32_t lodFaceInset;
  // pad[0]=raymarchBoxOffset, pad[1]=raymarchBoxCount,
  // pad[2]=PBR material packed word:
  //   bits 0..7: emission (0..255 -> 0..16.0 linear radiance)
  //   bits 8..15: roughness (0..255 -> 0.02..1.0)
  //   bits 16..23: metallic (0..255 -> 0.0..1.0)
  //   bits 24..27: matClass (0=Standard, 1=Glass/Ice, 2=Water, 3=Foliage, 4=EmissiveOverride)
  //   bits 28..31: emissiveTint (0=Albedo, 1=WarmTorch, 2=SeaCyan, 3=Redstone, 4=Purple, 5=LavaFire)
  uint32_t pad[3];
};
static_assert(sizeof(BlockRenderInfo) == 48, "BlockRenderInfo must be 48 bytes");
static_assert(offsetof(BlockRenderInfo, faceTex) == 0);
static_assert(offsetof(BlockRenderInfo, meta) == 12);
static_assert(offsetof(BlockRenderInfo, bakedQuadOffset) == 16);
static_assert(offsetof(BlockRenderInfo, bakedQuadCount) == 20);
static_assert(offsetof(BlockRenderInfo, waterTexLayer) == 24);
static_assert(offsetof(BlockRenderInfo, lodMeta) == 28);
static_assert(offsetof(BlockRenderInfo, lodFaceInset) == 32);
static_assert(offsetof(BlockRenderInfo, pad) == 36);

inline constexpr uint32_t packBlockPbrMaterial(uint8_t emission, uint8_t roughness, uint8_t metallic,
                                               uint8_t matClass = 0u, uint8_t emissiveTint = 0u) {
  return static_cast<uint32_t>(emission) |
         (static_cast<uint32_t>(roughness) << 8) |
         (static_cast<uint32_t>(metallic) << 16) |
         ((static_cast<uint32_t>(matClass) & 0xFu) << 24) |
         ((static_cast<uint32_t>(emissiveTint) & 0xFu) << 28);
}

inline constexpr uint32_t packBlockLodMeta(uint8_t lodClass, uint8_t lodFaceOccludes,
                                           bool lodCullSameType, bool lodDoubleSided,
                                           uint8_t lodTintMode, bool lodIsThin,
                                           bool lodIsStair, uint16_t lodFixedTint565 = 0xFFFFu) {
  return (static_cast<uint32_t>(lodClass) & 0x3u) |
         ((static_cast<uint32_t>(lodFaceOccludes) & 0x3Fu) << 2) |
         (lodCullSameType ? (1u << 8) : 0u) |
         (lodDoubleSided ? (1u << 9) : 0u) |
         ((static_cast<uint32_t>(lodTintMode) & 0x7u) << 10) |
         (lodIsThin ? (1u << 13) : 0u) |
         (lodIsStair ? (1u << 14) : 0u) |
         (static_cast<uint32_t>(lodFixedTint565) << 16);
}

inline constexpr uint32_t packBlockMeta(RenderLayer layer, bool occludes, bool cullSameType,
                                        uint8_t tintMode, uint16_t overlayTexLayer = 0,
                                        bool smartLeaf = false, bool waterlogged = false) {
  return (static_cast<uint32_t>(layer) & 0xFu) |
         (occludes ? (1u << 4) : 0u) |
         (cullSameType ? (1u << 5) : 0u) |
         ((static_cast<uint32_t>(tintMode) & 0x7u) << 6) |
         ((static_cast<uint32_t>(overlayTexLayer) & 0xFFFu) << 9) |
         (smartLeaf ? kBlockFlagSmartLeaf : 0u) |
         (waterlogged ? kBlockFlagWaterlogged : 0u);
}

// 96 bytes, std430-compatible template quad for RL_CustomModel
struct alignas(16) BakedQuadGpu {
  float pos[4][3]; // 48B: 4 vertices in [0..1] local block space (CCW viewed from outside)
  float uv[4][2];  // 32B: 4 UVs in [0..1]
  uint32_t texLayer;
  // bits 0..2: cullFace (0..5, 7=none); bits 3..5: shadeDir (0..5, 6=noShade->1.0);
  // bits 6..7: renderPass (0=CustomOpaque, 1=CustomCutout, 2=CustomTranslucent);
  // bits 8..10: tintMode (0=none,1=grass,2=foliage,3=water,5=fixedTint);
  // bit 11: useAo; bits 16..31: fixedTintRGB565
  uint32_t meta;
  uint32_t pad0;
  uint32_t pad1;
};
static_assert(sizeof(BakedQuadGpu) == 96, "BakedQuadGpu must be 96 bytes");
static_assert(offsetof(BakedQuadGpu, pos) == 0);
static_assert(offsetof(BakedQuadGpu, uv) == 48);
static_assert(offsetof(BakedQuadGpu, texLayer) == 80);
static_assert(offsetof(BakedQuadGpu, meta) == 84);

inline constexpr uint32_t packBakedQuadMeta(uint8_t cullFace, uint8_t shadeDir, uint8_t renderPass,
                                            uint8_t tintMode, bool useAo, uint16_t fixedTint565 = 0xFFFFu) {
  return (static_cast<uint32_t>(cullFace) & 0x7u) |
         ((static_cast<uint32_t>(shadeDir) & 0x7u) << 3) |
         ((static_cast<uint32_t>(renderPass) & 0x3u) << 6) |
         ((static_cast<uint32_t>(tintMode) & 0x7u) << 8) |
         (useAo ? (1u << 11) : 0u) |
         (static_cast<uint32_t>(fixedTint565) << 16);
}

// 12 bytes exact, std430-compatible instance emitted into customArena[]
struct CustomQuadInstance {
  // lx(4) | ly(4) | lz(4) | bakedQuadId(20)
  uint32_t w0;
  // ao0(2)|ao1(2)|ao2(2)|ao3(2) | tintRGB565(16) | shadeDir(3) | flipDiag(1) | flags(4)
  uint32_t w1;
  // c0(8)|c1(8)|c2(8)|c3(8)
  uint32_t w2;
};
static_assert(sizeof(CustomQuadInstance) == 12, "CustomQuadInstance must be 12 bytes");
static_assert(alignof(CustomQuadInstance) == 4, "CustomQuadInstance alignment must be 4");

// Per-section compute input payload (19456 bytes, std430-compatible)
// Padded index: x + z * 18 + y * 324, for x,y,z in [0, 17] (local [0..15] sits at [1..16])
struct alignas(16) SectionUploadPayload {
  int32_t secX;
  int32_t secY;
  int32_t secZ;
  uint32_t sectionSlot;
  uint32_t packedVoxels[kPaddedVolume / 2];       // 2916 uint32 -> 5832 uint16
  uint32_t packedLight[kPaddedVolume / 4];        // 1458 uint32 -> 5832 uint8 ((sky<<4)|block)
  uint32_t biomeGrassFoliage[kPaddedSize * kPaddedSize]; // 324 uint32: low16=grass565, high16=foliage565
  uint32_t biomeWater[(kPaddedSize * kPaddedSize) / 2];  // 162 uint32: 2x water565 per uint32
};
static_assert(sizeof(SectionUploadPayload) == 19456, "SectionUploadPayload must be 19456 bytes");
static_assert(offsetof(SectionUploadPayload, secX) == 0);
static_assert(offsetof(SectionUploadPayload, sectionSlot) == 12);
static_assert(offsetof(SectionUploadPayload, packedVoxels) == 16);
static_assert(offsetof(SectionUploadPayload, packedLight) == 16 + 2916 * 4);
static_assert(offsetof(SectionUploadPayload, biomeGrassFoliage) == 16 + 2916 * 4 + 1458 * 4);
static_assert(offsetof(SectionUploadPayload, biomeWater) == 16 + 2916 * 4 + 1458 * 4 + 324 * 4);

// 12 bytes exact, std430-compatible (GLSL: struct PackedFace { uint w0; uint w1; uint w2; };)
struct PackedFace {
  // x(4) | y(4) | z(4) | faceDir(3) | quadKind(3) | flipDiag(1) | texLayer(12) | layerBit(1)
  uint32_t w0;
  // ao0(2)|ao1(2)|ao2(2)|ao3(2) | tintRGB565(16) | wMinus1(4) | hMinus1(4)
  uint32_t w1;
  // c0(8)|c1(8)|c2(8)|c3(8), each byte is (skyLight<<4)|blockLight
  uint32_t w2;
};
static_assert(sizeof(PackedFace) == 12, "PackedFace must be 12 bytes");
static_assert(alignof(PackedFace) == 4, "PackedFace alignment must be 4");

// 192 bytes, std430-compatible
struct alignas(16) SectionGpuMeta {
  int32_t secX;
  int32_t secY;
  int32_t secZ;
  uint32_t flags; // bit 0 = active, bit 1 = hasLodParent
  uint32_t firstFace[kBucketCount];
  uint32_t faceCount[kBucketCount];
  uint32_t instMaxQuads[2]; // 6 packed uint8: byte t (0..5) = exact max bakedQuadCount [1..255] for bucket 14+t
};
static_assert(sizeof(SectionGpuMeta) == 192, "SectionGpuMeta must be 192 bytes");
static_assert(offsetof(SectionGpuMeta, firstFace) == 16);
static_assert(offsetof(SectionGpuMeta, faceCount) == 100);
static_assert(offsetof(SectionGpuMeta, instMaxQuads) == 184);

// 8 bytes exact, std430-compatible LOD face (L1..L4)
struct PackedLodFace {
  // lx(4) | ly(4) | lz(4) | dir(3) | wMinus1(4) | hMinus1(4) | isTranslucent(1) | light(8: sky4|blk4)
  uint32_t w0;
  // texLayer(12) | tintRGB565(16) | aoLevel(2) | hasOverlay(1) | isCutout(1)
  uint32_t w1;
};
static_assert(sizeof(PackedLodFace) == 8, "PackedLodFace must be 8 bytes");
static_assert(alignof(PackedLodFace) == 4, "PackedLodFace alignment must be 4");

// 80 bytes exact, std430-compatible
struct alignas(16) LodSectionGpuMeta {
  int32_t secX;
  int32_t secY;
  int32_t secZ;
  uint32_t flags;        // bit 0: active, bit 1: hasParent, bit 2: hasChildren, bit 3: l0ChildrenResident, bits 8..10: lodLevel (1..4)
  uint32_t firstFace[8]; // 0..5: Opaque (+X,-X,+Y,-Y,+Z,-Z), 6: Translucent, 7: Cutout
  uint32_t faceCount[8];
};
static_assert(sizeof(LodSectionGpuMeta) == 80, "LodSectionGpuMeta must be 80 bytes");
static_assert(offsetof(LodSectionGpuMeta, firstFace) == 16);
static_assert(offsetof(LodSectionGpuMeta, faceCount) == 48);

// 16 bytes exact, std430-compatible
struct alignas(16) LodDrawMeta {
  int32_t secX;
  int32_t secY;
  int32_t secZ;
  uint32_t firstFaceAndLod; // firstFace = bits 0..28, lodLevel = bits 29..31
};
static_assert(sizeof(LodDrawMeta) == 16, "LodDrawMeta must be 16 bytes");

// 16 bytes, std430-compatible
struct alignas(16) LodArenaControl {
  uint32_t faceCursor;
  uint32_t maxFaces;
  uint32_t overflowCount;
  uint32_t requestedFaces;
};
static_assert(sizeof(LodArenaControl) == 16, "LodArenaControl must be 16 bytes");

// 48 bytes, std430-compatible (offsets 0, 4, 8 match vkCmdDrawIndexedIndirectCount countBuffer offsets!)
struct alignas(16) LodCullStats {
  uint32_t opaqueDraws;         // 0
  uint32_t translucentDraws;    // 4
  uint32_t cutoutDraws;         // 8
  uint32_t visibleSections[5];  // 12..28
  uint32_t visibleFaces;        // 32
  uint32_t hizOccludedSections; // 36
  uint32_t pad0;                // 40
  uint32_t pad1;                // 44
};
static_assert(sizeof(LodCullStats) == 48, "LodCullStats must be 48 bytes");
static_assert(offsetof(LodCullStats, opaqueDraws) == 0);
static_assert(offsetof(LodCullStats, translucentDraws) == 4);
static_assert(offsetof(LodCullStats, cutoutDraws) == 8);
static_assert(offsetof(LodCullStats, visibleSections) == 12);

struct LodMeshPushConstants {
  uint32_t batchCount;
  uint32_t maxLodSections;
  uint32_t lodLevel;
  uint32_t pad;
};
static_assert(sizeof(LodMeshPushConstants) == 16, "LodMeshPushConstants must be 16 bytes");

struct LodCullPushConstants {
  uint32_t phase;
  uint32_t enableHiZ;
  uint32_t hizWidth;
  uint32_t hizHeight;
  uint32_t hizMipCount;
  uint32_t activeLodSections;
  uint32_t maxLodOpaqueDraws;
  uint32_t maxLodTranslucentDraws;
  uint32_t maxLodCutoutDraws;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pad2;
};
static_assert(sizeof(LodCullPushConstants) == 48, "LodCullPushConstants must be 48 bytes");

struct SsaoPushConstants {
  float invWidth;
  float invHeight;
  float strength;
  float radius;
};
static_assert(sizeof(SsaoPushConstants) == 16, "SsaoPushConstants must be 16 bytes");

// 48 bytes exact, std430-compatible local [0..1] AABB for experimental raymarcher
struct alignas(16) RaymarchBoxGpu {
  float bmin[3];       // local [0..1]
  uint32_t meta;       // bits 0..2: tintMode, bit 3: isCutout, bit 4: useBoxLocalUv, bits 16..31: fixedTint565
  float bmax[3];       // local [0..1]
  uint32_t pad0;
  uint32_t faceTex[3]; // [0]=(+X | (-X<<16)), [1]=(+Y | (-Y<<16)), [2]=(+Z | (-Z<<16))
  uint32_t pad1;
};
static_assert(sizeof(RaymarchBoxGpu) == 48, "RaymarchBoxGpu must be 48 bytes");

// 16 bytes exact, std430-compatible (GLSL: uvec4 brickMeta[])
struct alignas(16) RaymarchBrickMeta {
  uint32_t maskLo;     // 4x4x4 sub-brick occupancy bitmask low 32 bits
  uint32_t maskHi;     // 4x4x4 sub-brick occupancy bitmask high 32 bits
  uint32_t dataOffset; // offset in uint32_t words into brickVoxels
  uint32_t packInfo;   // low 3 bits: bpeLog2 (0=1b, 1=2b, 2=4b, 3=8b, 4=16b direct); high 29 bits: palWords
};
static_assert(sizeof(RaymarchBrickMeta) == 16, "RaymarchBrickMeta must be 16 bytes");

struct RaymarchWorldData {
  int32_t minSecX = 0, minSecY = 0, minSecZ = 0;
  uint32_t dimSecX = 0, dimSecY = 0, dimSecZ = 0;
  uint32_t brickCount = 0;
  std::vector<int32_t> sectionGrid;         // 0=air, <0=uniform -(stateId+1), >0=brickIdx+1
  std::vector<RaymarchBrickMeta> brickMeta; // brickCount * 16B: occupancy mask + palette packing metadata
  std::vector<uint32_t> brickVoxels;        // variable-length paletted bit-packed voxels per brick
  std::vector<uint32_t> brickLights;        // brickCount * 1024 uint32 (4x uint8 per uint32), empty when uniform 0xF0

  uint16_t readBrickVoxel(uint32_t brickIdx, uint32_t localIdx) const {
    const RaymarchBrickMeta& m = brickMeta[brickIdx];
    const uint32_t base = m.dataOffset;
    const uint32_t bpeLog2 = m.packInfo & 7u;
    if (bpeLog2 == 4u) {
      const uint32_t w = brickVoxels[static_cast<size_t>(base) + (localIdx >> 1u)];
      return static_cast<uint16_t>((localIdx & 1u) ? (w >> 16u) : (w & 0xFFFFu));
    }
    const uint32_t palWords = m.packInfo >> 3u;
    const uint32_t perWordLog2 = 5u - bpeLog2;
    const uint32_t wordIdx = localIdx >> perWordLog2;
    const uint32_t lane = localIdx & ((1u << perWordLog2) - 1u);
    const uint32_t mask = (1u << (1u << bpeLog2)) - 1u;
    const uint32_t palIdx =
        (brickVoxels[static_cast<size_t>(base) + palWords + wordIdx] >> (lane << bpeLog2)) & mask;
    const uint32_t pw = brickVoxels[static_cast<size_t>(base) + (palIdx >> 1u)];
    return static_cast<uint16_t>((palIdx & 1u) ? (pw >> 16u) : (pw & 0xFFFFu));
  }

  void clearCpuData() {
    std::vector<int32_t>().swap(sectionGrid);
    std::vector<RaymarchBrickMeta>().swap(brickMeta);
    std::vector<uint32_t>().swap(brickVoxels);
    std::vector<uint32_t>().swap(brickLights);
  }
};

struct RaymarchPushConstants {
  int32_t minSecX, minSecY, minSecZ;
  uint32_t dimSecX, dimSecY, dimSecZ;
  uint32_t maxSteps;
  uint32_t flags; // bit 0: enableSunShadow, bit 1: hasBrickLights
};
static_assert(sizeof(RaymarchPushConstants) == 32, "RaymarchPushConstants must be 32 bytes");

// 16 bytes, std430-compatible
struct alignas(16) DrawMeta {
  int32_t secX;
  int32_t secY;
  int32_t secZ;
  uint32_t firstFace;
};
static_assert(sizeof(DrawMeta) == 16, "DrawMeta must be 16 bytes");

// 20 bytes, matches VkDrawIndexedIndirectCommand (std430 stride 20)
struct VkDrawIndexedIndirectCmd {
  uint32_t indexCount;
  uint32_t instanceCount;
  uint32_t firstIndex;
  int32_t vertexOffset;
  uint32_t firstInstance;
};
static_assert(sizeof(VkDrawIndexedIndirectCmd) == 20, "VkDrawIndexedIndirectCmd must be 20 bytes");
static_assert(alignof(VkDrawIndexedIndirectCmd) == 4, "VkDrawIndexedIndirectCmd align must be 4");

// 32 bytes, std430-compatible
struct alignas(16) ArenaControl {
  uint32_t faceCursor;
  uint32_t maxFaces;
  uint32_t overflowCount;
  uint32_t requestedFaces;
  uint32_t customCursor;
  uint32_t maxCustomQuads;
  uint32_t customOverflowCount;
  uint32_t requestedCustomQuads;
};
static_assert(sizeof(ArenaControl) == 32, "ArenaControl must be 32 bytes");

struct MeshPushConstants {
  uint32_t batchCount;
  uint32_t maxSections;
  uint32_t enableGreedy;
  uint32_t enableSmartLeaves;
};
static_assert(sizeof(MeshPushConstants) == 16, "MeshPushConstants must be 16 bytes");

struct CullPushConstants {
  uint32_t phase;
  uint32_t enableHiZ;
  uint32_t hizWidth;
  uint32_t hizHeight;
  uint32_t hizMipCount;
  uint32_t useMeshShader;
  uint32_t enableTranslucentSort;
  uint32_t pad;
};
static_assert(sizeof(CullPushConstants) == 32, "CullPushConstants must be 32 bytes");

struct HiZPushConstants {
  uint32_t srcWidth;
  uint32_t srcHeight;
  uint32_t dstWidth;
  uint32_t dstHeight;
};
static_assert(sizeof(HiZPushConstants) == 16, "HiZPushConstants must be 16 bytes");

struct SortPushConstants {
  uint32_t countFieldIndex; // 0 = translucentDraws, 1 = customTranslucentDraws
};
static_assert(sizeof(SortPushConstants) == 4, "SortPushConstants must be 4 bytes");

// 32 bytes, std430-compatible
struct alignas(16) MeshletDesc {
  int32_t secX;
  int32_t secY;
  int32_t secZ;
  uint32_t firstFace;
  uint32_t faceCount;
  uint32_t pad0;
  uint32_t pad1;
  uint32_t pad2;
};
static_assert(sizeof(MeshletDesc) == 32, "MeshletDesc must be 32 bytes");

// 12 bytes exact, matches VkDrawMeshTasksIndirectCommandEXT
struct VkDrawMeshTasksIndirectCmd {
  uint32_t groupCountX;
  uint32_t groupCountY;
  uint32_t groupCountZ;
};
static_assert(sizeof(VkDrawMeshTasksIndirectCmd) == 12, "VkDrawMeshTasksIndirectCmd must be 12 bytes");

// 16 bytes aligned slot wrapping VkDrawMeshTasksIndirectCmd
struct alignas(16) MeshTaskSlot {
  uint32_t groupCountX;
  uint32_t groupCountY;
  uint32_t groupCountZ;
  uint32_t pad;
};
static_assert(sizeof(MeshTaskSlot) == 16, "MeshTaskSlot must be 16 bytes");

// 8 bytes, std430-compatible
struct TranslucentSortKey {
  float distSq;
  uint32_t drawIdx;
};
static_assert(sizeof(TranslucentSortKey) == 8, "TranslucentSortKey must be 8 bytes");

// 208 bytes, std430-compatible
// Byte offsets match vkCmdDrawIndexedIndirectCount countBuffer and vkCmdDrawMeshTasksIndirectEXT offsets!
struct alignas(16) CullStats {
  uint32_t opaqueDraws[kOpaqueDistanceBins];          // 0, 4, 8, 12
  uint32_t cutoutCubeDraws[kOpaqueDistanceBins];      // 16, 20, 24, 28
  uint32_t cutoutDoubleDraws;                         // 32
  uint32_t translucentDraws;                          // 36
  uint32_t visibleSections;                           // 40
  uint32_t visibleFaces;                              // 44
  uint32_t totalCulledSections;                       // 48
  uint32_t hizOccludedSections;                       // 52
  uint32_t nearTranslucentCursor;                     // 56
  uint32_t pad0;                                      // 60
  MeshTaskSlot opaqueMeshTasks[kOpaqueDistanceBins];  // 64, 80, 96, 112
  MeshTaskSlot cutoutMeshTasks[kOpaqueDistanceBins];  // 128, 144, 160, 176
  uint32_t customOpaqueDraws;                         // 192
  uint32_t customCutoutDraws;                         // 196
  uint32_t customTranslucentDraws;                    // 200
  uint32_t nearCustomTranslucentCursor;               // 204
};
static_assert(sizeof(CullStats) == 208, "CullStats must be 208 bytes");
static_assert(offsetof(CullStats, opaqueDraws) == 0);
static_assert(offsetof(CullStats, cutoutCubeDraws) == 16);
static_assert(offsetof(CullStats, cutoutDoubleDraws) == 32);
static_assert(offsetof(CullStats, translucentDraws) == 36);
static_assert(offsetof(CullStats, hizOccludedSections) == 52);
static_assert(offsetof(CullStats, nearTranslucentCursor) == 56);
static_assert(offsetof(CullStats, opaqueMeshTasks) == 64);
static_assert(offsetof(CullStats, cutoutMeshTasks) == 128);
static_assert(offsetof(CullStats, customOpaqueDraws) == 192);
static_assert(offsetof(CullStats, customCutoutDraws) == 196);
static_assert(offsetof(CullStats, customTranslucentDraws) == 200);
static_assert(offsetof(CullStats, nearCustomTranslucentCursor) == 204);

// 384 bytes, std140/std430-compatible
struct alignas(16) FrameUniforms {
  float viewProj[16];          // camera-relative VP (camera at origin)
  float invViewProj[16];       // for sky dome
  float frustumPlanes[6][4];   // camera-relative normalized planes (ax+by+cz+d >= 0 is inside)
  int32_t camSec[4];           // xyz = floor(camPos/16), w = activeSectionCount
  float camFract[4];           // xyz = camPos - camSec*16, w = renderDistanceBlocks
  float fogColor[4];           // rgb = fog/horizon color, w = fogStart
  float skyZenith[4];          // rgb = zenith color, w = fogEnd
  float sunDir[4];             // xyz = normalized sun dir, w = timeOfDay (0..1)
  uint32_t maxDrawsPerPass[4]; // x=maxOpaquePerBin, y=maxCutoutCubePerBin, z=maxCutoutDouble, w=maxTranslucent
  uint32_t maxMeshletsPerBin[4]; // x=maxOpaqueMeshletsPerBin, y=maxCutoutMeshletsPerBin, z=arenaScratchBase, w=0
  uint32_t maxCustomDraws[4];    // x=maxCustomOpaque, y=maxCustomCutout, z=maxCustomTranslucent, w=customScratchBase
  float sliceBounds[4];          // x=sliceMinY, y=sliceMaxY, z=sliceEnabled (0/1), w=reserved
  float lodParams[4];            // x=lod0Dist, y=lodBias, z=lodEnabled (0/1), w=maxLod (4.0)
};
static_assert(sizeof(FrameUniforms) == 384, "FrameUniforms must be 384 bytes");
static_assert(offsetof(FrameUniforms, invViewProj) == 64);
static_assert(offsetof(FrameUniforms, frustumPlanes) == 128);
static_assert(offsetof(FrameUniforms, camSec) == 224);
static_assert(offsetof(FrameUniforms, camFract) == 240);
static_assert(offsetof(FrameUniforms, fogColor) == 256);
static_assert(offsetof(FrameUniforms, skyZenith) == 272);
static_assert(offsetof(FrameUniforms, sunDir) == 288);
static_assert(offsetof(FrameUniforms, maxDrawsPerPass) == 304);
static_assert(offsetof(FrameUniforms, maxMeshletsPerBin) == 320);
static_assert(offsetof(FrameUniforms, maxCustomDraws) == 336);
static_assert(offsetof(FrameUniforms, sliceBounds) == 352);
static_assert(offsetof(FrameUniforms, lodParams) == 368);

struct DebugLineVertex {
  float x, y, z;
  uint32_t rgba;
};
static_assert(sizeof(DebugLineVertex) == 16, "DebugLineVertex must be 16 bytes");

struct SchematicRegionInfo {
  std::string name;
  int32_t minX = 0, minY = 0, minZ = 0;
  int32_t maxX = 0, maxY = 0, maxZ = 0;
  uint64_t nonAirBlocks = 0;
  bool visible = true;
};

struct BlockRaycastHit {
  bool hit = false;
  int32_t x = 0, y = 0, z = 0;
  int32_t faceX = 0, faceY = 0, faceZ = 0;
  uint16_t stateId = 0;
  int32_t regionIndex = -1;
  double distance = 0.0;
};

struct MaterialEntry {
  uint16_t stateId = 0;
  std::string blockName;
  std::string zhName;
  uint64_t count = 0;
};

struct SchematicMeta {
  std::string name;
  std::string author;
  int32_t minX = 0, minY = 0, minZ = 0;
  int32_t maxX = 0, maxY = 0, maxZ = 0;
  uint64_t totalNonAirBlocks = 0;
  double loadMs = 0.0;
};

struct WorldChunkStats {
  uint32_t totalChunks = 0;
  uint32_t nonEmptySections = 0;
  double genMs = 0.0;
};

struct CameraPose {
  double x = 0.0;
  double y = 95.0;
  double z = 0.0;
  float yaw = 0.7f;
  float pitch = -0.35f;
};

struct SliceConfig {
  bool enabled = false;
  int32_t minY = -64;
  int32_t maxY = 384;
};

} // namespace tuff::vkc
