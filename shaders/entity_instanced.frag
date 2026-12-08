#version 460

layout(std140, set = 0, binding = 0) uniform FrameUniforms {
    mat4 viewProj;
    mat4 invViewProj;
    vec4 frustumPlanes[6];
    ivec4 camSec;
    vec4 camFract;
    vec4 fogColor;
    vec4 skyZenith;
    vec4 sunDir;
    uvec4 maxDrawsPerPass;
    uvec4 maxMeshletsPerBin;
    uvec4 maxCustomDraws;
    vec4 sliceBounds;
    vec4 lodParams;
} ubo;

layout(set = 0, binding = 2) uniform sampler2DArray uEntityTex;
layout(set = 0, binding = 3) uniform sampler2DArray uBlockTex;

layout(std430, set = 0, binding = 4) readonly buffer OutDepthBuf {
    vec4 outDepthTrans[];
};

layout(set = 0, binding = 5) uniform sampler2D uLightmap;

layout(push_constant) uniform EntityDrawPC {
    vec3 originToCam;
    uint width;
    float bandScaleY;
    float bandBiasY;
    uint bandRows;
    uint flags;
} pc;

layout(location = 0) in vec3 vWorldRel;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUv;
layout(location = 3) flat in uint vTexLayer;
layout(location = 4) flat in uint vTintRgba;
layout(location = 5) flat in uint vFlags;

layout(location = 0) out vec4 outColor;

void main() {
    vec4 texel;
    if ((vFlags & 4u) != 0u) {
        texel = texture(uBlockTex, vec3(vUv, float(vTexLayer)));
    } else {
        texel = texture(uEntityTex, vec3(vUv, float(vTexLayer)));
    }
    if (texel.a < 0.1) {
        discard;
    }

    vec4 tint = unpackUnorm4x8(vTintRgba);
    vec3 albedo = texel.rgb * tint.rgb;

    // Flip normal on back-facing double-sided triangles so thin parts shade smoothly
    vec3 n = normalize(vNormal);
    if (!gl_FrontFacing) {
        n = -n;
    }

    // Smooth vanilla Minecraft directional shading matching raymarch_snapshot.comp
    // (+Y=1.0, -Y=0.50, +-Z=0.80, +-X=0.60)
    float yShade = (n.y >= 0.0) ? 1.00 : 0.50;
    float dirShade = n.x * n.x * 0.60 + n.y * n.y * yShade + n.z * n.z * 0.80;

    // Sample fullbright / sky lightmap matching voxel DDA pass
    vec3 lm = texture(uLightmap, vec2(15.5 / 16.0, 15.5 / 16.0)).rgb;
    vec3 lit = albedo * lm * dirShade;

    // Subtle directional sun boost when sunShadow flag is active
    if ((pc.flags & 1u) != 0u && (vFlags & 1u) == 0u) {
        vec3 sunD = normalize(ubo.sunDir.xyz);
        if (dot(n, sunD) <= 0.0) {
            lit *= 0.85;
        }
    }

    // Emissive / glowing entities (glow_item_frame, magma_cube, etc.)
    if ((vFlags & 1u) != 0u) {
        lit = mix(lit, albedo, 0.65);
    }

    // Distance fog matching raymarch_snapshot.comp
    float cylDist = max(length(vWorldRel.xz), abs(vWorldRel.y));
    float fogStart = ubo.fogColor.w;
    float fogEnd = max(ubo.skyZenith.w, fogStart + 1.0);
    float fogFactor = clamp((cylDist - fogStart) / (fogEnd - fogStart), 0.0, 1.0);
    fogFactor *= fogFactor;
    lit = mix(lit, ubo.fogColor.rgb, fogFactor);

    // If entity fragment sits behind a translucent glass/water layer, composite the glass layer on top!
    uint px = min(uint(gl_FragCoord.x), pc.width - 1u);
    uint py = min(uint(gl_FragCoord.y), pc.bandRows - 1u);
    vec4 dt = outDepthTrans[py * pc.width + px];
    if (dt.y > 0.0 && gl_FragCoord.z < dt.y) {
        vec4 glass = unpackUnorm4x8(floatBitsToUint(dt.z));
        lit = glass.rgb + glass.a * lit;
    }

    vec3 c = clamp(lit, 0.0, 1.0);
    vec3 lin = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
    outColor = vec4(lin, 1.0);
}
