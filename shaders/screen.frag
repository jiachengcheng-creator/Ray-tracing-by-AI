#version 450
// screen.frag - sample the RT image 1:1. rtImage row 0 (out row 0) is the top
// of the render; Vulkan NDC y=-1 is the top of the screen, so vUV.y=0 already
// maps to the top row. No flip needed.
layout(set = 0, binding = 0) uniform sampler2D rtSampler;

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = texture(rtSampler, vUV);
}