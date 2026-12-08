#version 460

layout(std430, set = 0, binding = 0) readonly buffer OutPixelBuf {
    uint outRgba[];
};

layout(std430, set = 0, binding = 1) readonly buffer OutDepthBuf {
    vec4 outDepthTrans[];
};

layout(push_constant) uniform SeedPC {
    uint width;
    uint bandRows;
} pc;

layout(location = 0) out vec4 outColor;

void main() {
    uint px = min(uint(gl_FragCoord.x), pc.width - 1u);
    uint py = min(uint(gl_FragCoord.y), pc.bandRows - 1u);
    uint idx = py * pc.width + px;
    outColor = unpackUnorm4x8(outRgba[idx]);
    gl_FragDepth = outDepthTrans[idx].x;
}
