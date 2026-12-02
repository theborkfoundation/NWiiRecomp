#version 450
// GX draw vertex shader. mvp is the projection matrix the GL renderer uploads
// as `mvp`. Vulkan's clip space differs from GL's: Y points down and Z runs
// 0..w.
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec4 in_color;
layout(location = 2) in vec2 in_uv;

layout(set = 0, binding = 0) uniform U {
    mat4 mvp;
} u;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_uv;

void main() {
    vec4 p = u.mvp * vec4(in_pos, 1.0);
    p.y = -p.y;
    p.z = (p.z + p.w) * 0.5;
    gl_Position = p;
    v_color = in_color;
    v_uv = in_uv;
}
