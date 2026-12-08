#pragma once

#include <string>
#include <vector>

#include "assets.hpp"
#include "entity_types.hpp"
#include "model_baker.hpp"

namespace tuff::vkc {

// Pre-interns any block states referenced by entities (dropped block items, item-frame blocks,
// block_display, falling_block, minecart cargo, item-frame wood border) BEFORE ModelBaker::finalizeAssetPack().
void preInternEntityBlockStates(const std::vector<SchematicEntity>& entities, ModelBaker& baker);

// Returns true if ModelBaker has interned at least one sign block state (standing/wall/hanging).
bool hasAnyInternedSignState(const ModelBaker& baker);

// Builds a hardware-instanced EntityRenderScene (shared template meshes + sorted EntityInstanceGpu batches
// + crisp 1:1 EntityTextureAtlas loaded directly from the Minecraft client JAR).
// Also emits instanced sign boards (unclipped vanilla geometry + 32x32 wood textures) and sign text glyphs
// into the exact same 1 MDI draw call.
EntityRenderScene buildEntityRenderScene(
    const std::vector<SchematicEntity>& entities,
    const std::vector<SchematicSign>& signs,
    const RaymarchWorldData& rmWorld,
    ModelBaker& baker,
    const AssetPack& assets,
    double originX,
    double originY,
    double originZ);

} // namespace tuff::vkc
