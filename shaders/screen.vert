#version 450
// screen.vert - fullscreen triangle used to blit RT image to swapchain.
layout(location = 0) out vec2 vUV;

void main() {
    // Build a fullscreen triangle covering the clip space.
    vec2 pos[3] = vec2[3](
        vec2(-1.0, -1.0),
        vec2( 3.0, -1.0),
        vec2(-1.0,  3.0)
    );
    vec2 uv  = pos[gl_VertexIndex] * 0.5 + 0.5;
    vUV = uv;
    gl_Position = vec4(pos[gl_VertexIndex], 0.0, 1.0);
}