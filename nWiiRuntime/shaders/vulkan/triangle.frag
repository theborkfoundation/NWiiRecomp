#version 450
// One TEV stage: texture colour times the vertex colour. Untextured draws bind
// a white 1x1 so the same shader serves both.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_uv;

layout(set = 0, binding = 1) uniform sampler2D u_tex;

layout(location = 0) out vec4 out_color;

void main() {
    out_color = texture(u_tex, v_uv) * v_color;
}
