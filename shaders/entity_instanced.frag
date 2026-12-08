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
layout(location = 6) flat in vec4 vUvRect;

layout(location = 0) out vec4 outColor;

// Analytical Sharp Bilinear pixel-art AA + trilinear/16x anisotropic mipmapping (or LOD 0 for glyph atlas)
vec4 sampleSharpEntityTex(sampler2DArray texArr, vec2 uv, uint layer, vec4 uvRect, bool isGlyph) {
    vec2 texSize = vec2(textureSize(texArr, 0).xy);
    vec2 dUdx = dFdx(uv);
    vec2 dUdy = dFdy(uv);
    vec2 dTcDx = dUdx * texSize;
    vec2 dTcDy = dUdy * texSize;
    vec2 fw = clamp(sqrt(dTcDx * dTcDx + dTcDy * dTcDy), vec2(1e-4), vec2(1.0));

    vec2 tc = uv * texSize;
    vec2 p = tc - 0.5;
    vec2 i = floor(p);
    vec2 f = p - i;
    vec2 fSharp = clamp((f - 0.5) / fw + 0.5, 0.0, 1.0);
    vec2 uvSharp = (i + fSharp + 0.5) / texSize;

    // Guard clamp inside instance's sub-rect so adjacent font cells / atlas borders never bleed!
    vec2 halfTex = 0.48 / texSize;
    vec2 uvMin = uvRect.xy + halfTex;
    vec2 uvMax = uvRect.xy + uvRect.zw - halfTex;
    uvSharp.x = (uvMin.x <= uvMax.x) ? clamp(uvSharp.x, uvMin.x, uvMax.x) : (0.5 * (uvMin.x + uvMax.x));
    uvSharp.y = (uvMin.y <= uvMax.y) ? clamp(uvSharp.y, uvMin.y, uvMax.y) : (0.5 * (uvMin.y + uvMax.y));

    if (isGlyph) {
        return textureLod(texArr, vec3(uvSharp, float(layer)), 0.0);
    }
    return textureGrad(texArr, vec3(uvSharp, float(layer)), dUdx, dUdy);
}

void main() {
    bool isGlyph = (vFlags & 2u) != 0u;
    vec4 texel;
    if ((vFlags & 4u) != 0u) {
        texel = sampleSharpEntityTex(uBlockTex, vUv, vTexLayer, vUvRect, false);
    } else {
        texel = sampleSharpEntityTex(uEntityTex, vUv, vTexLayer, vUvRect, isGlyph);
    }

    // Smooth derivative-sharpened coverage for 8x MSAA Alpha-to-Coverage on sign glyphs & cutout entities
    float covAlpha = texel.a;
    if (isGlyph || covAlpha < 0.99) {
        float fwA = max(fwidth(covAlpha), 1e-4);
        covAlpha = clamp((covAlpha - 0.5) / fwA + 0.5, 0.0, 1.0);
        if (covAlpha < 0.05) {
            discard;
        }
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
    outColor = vec4(lin, covAlpha);
}
