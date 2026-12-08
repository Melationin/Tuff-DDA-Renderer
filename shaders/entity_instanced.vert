#version 460

struct EntityInstanceGpu {
    mat4 model;
    vec4 uvRect;
    uint texLayer;
    uint tintRgba;
    uint flags;
    uint pad0;
};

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

layout(std430, set = 0, binding = 1) readonly buffer EntityInstanceBuf {
    EntityInstanceGpu instances[];
};

layout(push_constant) uniform EntityDrawPC {
    vec3 originToCam; // scene.origin - camWorldPos
    uint width;
    float bandScaleY;
    float bandBiasY;
    uint bandRows;
    uint flags;
} pc;

layout(location = 0) in vec3 inPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;

layout(location = 0) out vec3 vWorldRel;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUv;
layout(location = 3) flat out uint vTexLayer;
layout(location = 4) flat out uint vTintRgba;
layout(location = 5) flat out uint vFlags;
layout(location = 6) flat out vec4 vUvRect;

void main() {
    EntityInstanceGpu inst = instances[gl_InstanceIndex];
    vec4 localWorld = inst.model * vec4(inPos, 1.0);
    vec3 worldRel = localWorld.xyz + pc.originToCam;

    mat3 m3 = mat3(inst.model);
    float det = determinant(m3);
    mat3 normalMat = (abs(det) > 1e-8) ? transpose(inverse(m3)) : mat3(1.0);
    vec3 wn = normalMat * inNormal;
    float nLen = length(wn);
    vNormal = (nLen > 1e-6) ? (wn / nLen) : vec3(0.0, 1.0, 0.0);

    vWorldRel = worldRel;
    vUv = inst.uvRect.xy + inUv * inst.uvRect.zw;
    vTexLayer = inst.texLayer;
    vTintRgba = inst.tintRgba;
    vFlags = inst.flags;
    vUvRect = inst.uvRect;

    vec4 clip = ubo.viewProj * vec4(worldRel, 1.0);
    clip.y = clip.y * pc.bandScaleY + clip.w * pc.bandBiasY;
    gl_Position = clip;
}
