#version 450
// GX draw vertex shader. mvp is the projection matrix the GL renderer uploads
// as `mvp`. Vulkan's clip space differs from GL's: Y points down and Z runs
// 0..w.
layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec4 in_color;
layout(location = 2) in vec4 in_uv01;
layout(location = 3) in vec3 in_normal;
layout(location = 4) in vec4 in_uv23;
layout(location = 5) in vec4 in_uv45;
layout(location = 6) in vec4 in_uv67;

layout(push_constant) uniform U {
    mat4 mvp;
} u;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec4 v_uv01;
layout(location = 2) out vec4 v_color1;
layout(location = 3) out vec4 v_uv23;
layout(location = 4) out vec4 v_uv45;
layout(location = 5) out vec4 v_uv67;

// The same per-draw buffer used by the fragment TEV shader. Explicit offsets
// keep the vertex-only view aligned with VulkanTevUniform's std140 layout.
layout(set = 0, binding = 2) uniform ChannelU {
    layout(offset = 2736) vec4 uMatColor[2];
    vec4 uAmbColor[2];
    ivec4 uChanCtrl;
    vec4 uLightCol[8];
    vec4 uLightPos[8];
    vec4 uLightDir[8];
    vec4 uLightCosAtt[8];
    vec4 uLightDistAtt[8];
} ch;


vec3 safe_normalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return len2 > 0.0 ? v * inversesqrt(len2) : fallback;
}

#ifndef FAST_UNLIT
float light_factor(int ctrl, int i, vec3 pos, vec3 normal) {
    int diffusefunc = (ctrl >> 7) & 3;
    int attnfunc = (ctrl >> 9) & 3;
    vec3 ldir; float attn;
    if (attnfunc == 3) {
        ldir = ch.uLightPos[i].xyz - pos;
        float dist2 = dot(ldir, ldir);
        float dist = sqrt(dist2);
        ldir = dist > 0.0 ? ldir / dist : normal;
        float angle = max(0.0, dot(ldir, ch.uLightDir[i].xyz));
        float den = dot(ch.uLightDistAtt[i].xyz, vec3(1.0, dist, dist2));
        attn = den != 0.0 ? max(0.0, dot(ch.uLightCosAtt[i].xyz,
                                         vec3(1.0, angle, angle * angle))) / den : 0.0;
    } else if (attnfunc == 1) {
        ldir = safe_normalize(ch.uLightPos[i].xyz - pos, normal);
        float angle = dot(normal, ldir) >= 0.0 ? max(0.0, dot(normal, ch.uLightDir[i].xyz)) : 0.0;
        vec3 distAttn = diffusefunc == 0 ? ch.uLightDistAtt[i].xyz :
                        safe_normalize(ch.uLightDistAtt[i].xyz, vec3(1.0, 0.0, 0.0));
        float den = dot(distAttn, vec3(1.0, angle, angle * angle));
        attn = den != 0.0 ? max(0.0, dot(ch.uLightCosAtt[i].xyz,
                                         vec3(1.0, angle, angle * angle))) / den : 0.0;
    } else {
        ldir = safe_normalize(ch.uLightPos[i].xyz - pos, normal);
        attn = 1.0;
    }
    float ndl = diffusefunc == 0 ? 1.0 :
                diffusefunc == 1 ? dot(ldir, normal) : max(0.0, dot(ldir, normal));
    return attn * ndl;
}
#endif

vec4 dolphin_chan(int chan, vec3 pos, vec3 nrm, vec4 vcol) {
    int ctrl = ch.uChanCtrl[chan];
    int actrl = ch.uChanCtrl[chan + 2];
    bool lit = (ctrl & 2) != 0;
    bool alit = (actrl & 2) != 0;
    vec4 mat = vec4((ctrl & 1) != 0 ? vcol.rgb : ch.uMatColor[chan].rgb,
                    (actrl & 1) != 0 ? vcol.a : ch.uMatColor[chan].a);
    vec4 lacc = vec4(lit ? ((ctrl & 0x40) != 0 ? vcol.rgb : ch.uAmbColor[chan].rgb) : vec3(1.0),
                     alit ? ((actrl & 0x40) != 0 ? vcol.a : ch.uAmbColor[chan].a) : 1.0);
#ifndef FAST_UNLIT
    int rgb_mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
    int alpha_mask = ((actrl >> 2) & 15) | (((actrl >> 11) & 15) << 4);
    if (lit || alit) {
        vec3 normal = safe_normalize(nrm, vec3(0.0, 0.0, 1.0));
        for (int i = 0; i < 8; ++i) {
            if (lit && (rgb_mask & (1 << i)) != 0)
                lacc.rgb += light_factor(ctrl, i, pos, normal) * ch.uLightCol[i].rgb;
            if (alit && (alpha_mask & (1 << i)) != 0)
                lacc.a += light_factor(actrl, i, pos, normal) * ch.uLightCol[i].a;
        }
    }
#endif
    return clamp(mat * clamp(lacc, 0.0, 1.0), 0.0, 1.0);
}

void main() {
    vec4 p = u.mvp * vec4(in_pos, 1.0);
    p.y = -p.y;
    p.z = (p.z + p.w) * 0.5;
    gl_Position = p;
    v_color = dolphin_chan(0, in_pos, in_normal, in_color);
    v_color1 = dolphin_chan(1, in_pos, in_normal, in_color);
    v_uv01 = in_uv01;
    v_uv23 = in_uv23;
    v_uv45 = in_uv45;
    v_uv67 = in_uv67;
}
