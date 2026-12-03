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

vec4 dolphin_chan(int chan, vec3 pos, vec3 nrm, vec4 vcol) {
    int ctrl = ch.uChanCtrl[chan];
    int actrl = ch.uChanCtrl[chan + 2];
    bool matsrc_vtx  = (ctrl & 1) != 0;
    bool lit         = (ctrl & 2) != 0;
    bool ambsrc_vtx  = (ctrl & 0x40) != 0;
    int  diffusefunc = (ctrl >> 7) & 3;
    int  attnfunc    = (ctrl >> 9) & 3;
    int  lightmask   = ((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4);
    bool amatsrc_vtx = (actrl & 1) != 0;
    bool alit        = (actrl & 2) != 0;
    bool aambsrc_vtx = (actrl & 0x40) != 0;

    vec4 mat = vec4(matsrc_vtx ? vcol.rgb : ch.uMatColor[chan].rgb,
                    amatsrc_vtx ? vcol.a : ch.uMatColor[chan].a);
    vec4 lacc = vec4(lit  ? (ambsrc_vtx  ? vcol.rgb : ch.uAmbColor[chan].rgb) : vec3(1.0),
                     alit ? (aambsrc_vtx ? vcol.a   : ch.uAmbColor[chan].a)   : 1.0);

#ifndef FAST_UNLIT
    if (lit) {
        vec3 _normal = safe_normalize(nrm, vec3(0.0, 0.0, 1.0));
        for (int i = 0; i < 8; ++i) {
            if ((lightmask & (1 << i)) == 0) continue;
            vec3 ldir; float attn;
            if (attnfunc == 3) { // spot
                ldir = ch.uLightPos[i].xyz - pos;
                float dist2 = dot(ldir, ldir);
                float dist = sqrt(dist2);
                ldir = dist > 0.0 ? ldir / dist : _normal;
                attn = max(0.0, dot(ldir, ch.uLightDir[i].xyz));
                float spot_den = dot(ch.uLightDistAtt[i].xyz, vec3(1.0, dist, dist2));
                attn = spot_den != 0.0
                    ? max(0.0, ch.uLightCosAtt[i].x + ch.uLightCosAtt[i].y * attn +
                               ch.uLightCosAtt[i].z * attn * attn) / spot_den
                    : 0.0;
            } else if (attnfunc == 1) { // specular
                ldir = safe_normalize(ch.uLightPos[i].xyz - pos, _normal);
                attn = (dot(_normal, ldir) >= 0.0)
                           ? max(0.0, dot(_normal, ch.uLightDir[i].xyz)) : 0.0;
                vec3 cosAttn = ch.uLightCosAtt[i].xyz;
                vec3 distAttn = (diffusefunc == 0) ? ch.uLightDistAtt[i].xyz
                                                   : safe_normalize(ch.uLightDistAtt[i].xyz, vec3(1.0, 0.0, 0.0));
                float spec_den = dot(distAttn, vec3(1.0, attn, attn * attn));
                attn = spec_den != 0.0
                    ? max(0.0, dot(cosAttn, vec3(1.0, attn, attn * attn))) / spec_den
                    : 0.0;
            } else { // none / directional
                ldir = safe_normalize(ch.uLightPos[i].xyz - pos, _normal);
                attn = 1.0;
            }
            float ndl = (diffusefunc == 0) ? 1.0
                      : ((diffusefunc == 1) ? dot(ldir, _normal)
                                            : max(0.0, dot(ldir, _normal)));
            lacc.rgb += attn * ndl * ch.uLightCol[i].rgb;
            lacc.a   += attn * ndl * ch.uLightCol[i].a;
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
