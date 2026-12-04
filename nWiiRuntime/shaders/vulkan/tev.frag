#version 450
// GX TEV combiner as a runtime ubershader: the stage chain arrives in a uniform
// block instead of being baked into shader source, so a state change costs a
// buffer write rather than a pipeline compile.
//
// Stage fields are parallel arrays rather than an array of structs: MoltenVK
// failed to compile a pipeline reading a struct array from a uniform block
// (VK_ERROR_INITIALIZATION_FAILED
// from the MSL compile), while plain vec4/ivec4 arrays are fine.
layout(location = 0) in vec4 v_color;
layout(location = 1) in vec4 v_uv01;
layout(location = 2) in vec4 v_color1;
layout(location = 3) in vec4 v_uv23;
layout(location = 4) in vec4 v_uv45;
layout(location = 5) in vec4 v_uv67;

layout(set = 0, binding = 1) uniform sampler2D u_tex[8];

layout(set = 0, binding = 2) uniform TevU {
    int num_stages;
    // std140 aligns the following vec4 to offset 16. An int[3] here would
    // occupy three 16-byte slots, not 12 bytes, and shift every later member.
    vec4 konst[4];
    vec4 tevcol[4];
    ivec4 csel[16];   // colour inputs A, B, C, D
    ivec4 asel[16];   // alpha inputs A, B, C, D
    ivec4 cop[16];    // colour op, bias, scale, clamp
    ivec4 aop[16];
    ivec4 regs[16];   // colour reg id, alpha reg id, tex map, tex coord
    vec4 kcol[16];    // constant colour, resolved on the CPU
    vec4 kalpha[16];  // x holds the constant alpha
    ivec4 rswz[16];   // rasterised-colour channel swap (BP 0xF6 tables)
    ivec4 tswz[16];   // texture-colour channel swap
    ivec4 alpha_control;
    vec4 alpha_ref;
    ivec4 texture_flags[16];
    vec4 mat[2], amb[2];
    ivec4 chan_ctrl;
    vec4 light_col[8], light_pos[8], light_dir[8], light_cos[8], light_dist[8];
    ivec4 color_chan[16];
} tev;

layout(location = 0) out vec4 out_color;

float pick(vec4 v, int i) {
    return i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w;
}

bool alpha_compare(float a, float r, int op) {
    if (op == 0) return false;
    if (op == 1) return a < r;
    if (op == 2) return a == r;
    if (op == 3) return a <= r;
    if (op == 4) return a > r;
    if (op == 5) return a != r;
    if (op == 6) return a >= r;
    return true;
}

// Constant sampler indices avoid requiring optional dynamic sampler indexing.
vec4 sample_map(int map, vec2 uv) {
    switch (map) {
    case 0: return texture(u_tex[0], uv);
    case 1: return texture(u_tex[1], uv);
    case 2: return texture(u_tex[2], uv);
    case 3: return texture(u_tex[3], uv);
    case 4: return texture(u_tex[4], uv);
    case 5: return texture(u_tex[5], uv);
    case 6: return texture(u_tex[6], uv);
    case 7: return texture(u_tex[7], uv);
    default: return vec4(1.0);
    }
}

vec4 swz(vec4 v, ivec4 i) {
    return vec4(pick(v, i.x), pick(v, i.y), pick(v, i.z), pick(v, i.w));
}

vec3 sel_color(int a, vec4 r0, vec4 r1, vec4 r2, vec4 r3, vec4 ras, vec4 tex,
               vec3 kc) {
    if (a < 2) return a == 0 ? r0.rgb : vec3(r0.a);
    if (a < 4) return a == 2 ? r1.rgb : vec3(r1.a);
    if (a < 6) return a == 4 ? r2.rgb : vec3(r2.a);
    if (a < 8) return a == 6 ? r3.rgb : vec3(r3.a);
    if (a == 8) return tex.rgb;
    if (a == 9) return vec3(tex.a);
    if (a == 10) return ras.rgb;
    if (a == 11) return vec3(ras.a);
    if (a == 12) return vec3(1.0);
    if (a == 13) return vec3(0.5);
    if (a == 14) return kc;
    return vec3(0.0);
}

float sel_alpha(int a, vec4 r0, vec4 r1, vec4 r2, vec4 r3, float ra, float ta,
                float ka) {
    if (a == 0) return r0.a;
    if (a == 1) return r1.a;
    if (a == 2) return r2.a;
    if (a == 3) return r3.a;
    if (a == 4) return ta;
    if (a == 5) return ra;
    if (a == 6) return ka;
    return 0.0;
}

// Compare inputs are the low eight bits of the selected GX color registers.
// Round ties away from zero explicitly: GLSL round() may choose either
// direction for ties. Both HALF and a negative half-bias represent 128 in
// their low byte, even when an unclamped register contains a negative value.
ivec3 tev_bytes(vec3 v) {
    return ivec3(sign(v) * floor(abs(v) * 255.0 + 0.5)) & ivec3(255);
}
int tev_byte(float v) {
    return int(sign(v) * floor(abs(v) * 255.0 + 0.5)) & 255;
}

bool tev_compare(int op, ivec3 a, ivec3 b) {
    int av = a.r, bv = b.r;
    if (op >= 2) { av |= a.g << 8; bv |= b.g << 8; }
    if (op >= 4) { av |= a.b << 16; bv |= b.b << 16; }
    return (op & 1) == 0 ? av > bv : av == bv;
}

vec2 tex_coord(int tc) {
    if (tc == 0) return v_uv01.xy;
    if (tc == 1) return v_uv01.zw;
    if (tc == 2) return v_uv23.xy;
    if (tc == 3) return v_uv23.zw;
    if (tc == 4) return v_uv45.xy;
    if (tc == 5) return v_uv45.zw;
    if (tc == 6) return v_uv67.xy;
    if (tc == 7) return v_uv67.zw;
    return v_uv01.xy;
}

void main() {
#if defined(FAST_PATH) && FAST_PATH == 1
    int chan = tev.color_chan[0].x;
    vec4 ras = chan == 0 ? v_color : chan == 1 ? v_color1 : vec4(0.0, 0.0, 0.0, 1.0);
    out_color = clamp(texture(u_tex[0], v_uv01.xy) * ras, 0.0, 1.0);
#elif defined(FAST_PATH) && FAST_PATH == 2
    int chan = tev.color_chan[0].x;
    vec4 ras = chan == 0 ? v_color : chan == 1 ? v_color1 : vec4(0.0, 0.0, 0.0, 1.0);
    vec4 r1 = tev.tevcol[1];
    out_color = vec4(clamp(mix(ras.rgb, r1.rgb, r1.a), 0.0, 1.0), clamp(ras.a, 0.0, 1.0));
#elif defined(FAST_PATH) && FAST_PATH == 3
    vec4 t0 = texture(u_tex[0], v_uv01.xy);
#if S1_MAP == 0
    vec4 t1 = t0;
#elif S1_TC == 1
    vec4 t1 = texture(u_tex[S1_MAP], v_uv01.zw);
#else
    vec4 t1 = texture(u_tex[S1_MAP], v_uv01.xy);
#endif
    int chan = tev.color_chan[0].x;
    vec4 ras = chan == 0 ? v_color : chan == 1 ? v_color1 : vec4(0.0, 0.0, 0.0, 1.0);
    vec4 r0 = clamp(t0 * ras, 0.0, 1.0);
    vec4 r1 = tev.tevcol[1];
    out_color.rgb = clamp(mix(r0.rgb, r1.rgb, r1.a), 0.0, 1.0);
    out_color.a = clamp(ras.a * pick(t1, tev.tswz[1].w), 0.0, 1.0);
#elif defined(FAST_PATH) && FAST_PATH == 4
    vec4 r1 = tev.tevcol[1];
    vec4 tex0 = texture(u_tex[4], v_uv01.xy) - vec4(0.5);
    vec4 tex1 = texture(u_tex[3], v_uv01.xy) - vec4(0.5);
    vec4 tex2 = texture(u_tex[0], v_uv23.zw);
    vec4 r0;
    r0.rgb = r1.rgb + tex0.rgb * tev.kcol[0].rgb;
    r0.a   = r1.a   - tex0.a   * tev.kalpha[0].x;
    r0.rgb = (r0.rgb + tex1.rgb * tev.kcol[1].rgb) * 2.0;
    r0.a   = r0.a   - tex1.a   * tev.kalpha[1].x;
    r0     = clamp(r0 + tex2, 0.0, 1.0);
    out_color.rgb = clamp(mix(vec3(r0.a), r0.rgb, tev.kcol[3].rgb), 0.0, 1.0);
    out_color.a   = clamp(tev.kalpha[3].x * tev.kalpha[3].x, 0.0, 1.0);
#else
    // The GX TEV registers start from the TEV colour registers, not from zero.
    vec4 r0 = tev.tevcol[0], r1 = tev.tevcol[1];
    vec4 r2 = tev.tevcol[2], r3 = tev.tevcol[3];

#ifdef FIXED_STAGES
    for (int i = 0; i < FIXED_STAGES; ++i) {
#else
    for (int i = 0; i < tev.num_stages; ++i) {
#endif
        ivec4 cs = tev.csel[i];
        ivec4 as = tev.asel[i];
        ivec4 cp = tev.cop[i];
        ivec4 ap = tev.aop[i];
        ivec4 rg = tev.regs[i];
        vec3 kc = tev.kcol[i].rgb;
        float ka = tev.kalpha[i].x;
        vec4 tex = sample_map(rg.z, tex_coord(rg.w));
        if (tev.texture_flags[i].x != 0) tex -= vec4(0.5);
        int chan = tev.color_chan[i].x;
        vec4 raster = chan == 0 ? v_color : chan == 1 ? v_color1 : vec4(0.0, 0.0, 0.0, 1.0);
        vec4 rasw = swz(raster, tev.rswz[i]);
        tex = swz(tex, tev.tswz[i]);
        vec3 ca = sel_color(cs.x, r0, r1, r2, r3, rasw, tex, kc);
        vec3 cb = sel_color(cs.y, r0, r1, r2, r3, rasw, tex, kc);
        vec3 cc = sel_color(cs.z, r0, r1, r2, r3, rasw, tex, kc);
        vec3 cd = sel_color(cs.w, r0, r1, r2, r3, rasw, tex, kc);
        float aa = sel_alpha(as.x, r0, r1, r2, r3, rasw.a, tex.a, ka);
        float ba = sel_alpha(as.y, r0, r1, r2, r3, rasw.a, tex.a, ka);
        float ca2 = sel_alpha(as.z, r0, r1, r2, r3, rasw.a, tex.a, ka);
        float da = sel_alpha(as.w, r0, r1, r2, r3, rasw.a, tex.a, ka);
        vec3 c;
        if (cp.y == 3) {
            int op = cp.z * 2 + cp.x;
            ivec3 a8 = tev_bytes(ca), b8 = tev_bytes(cb);
            vec3 selected = vec3(tev_bytes(cc)) / 255.0;
            if (op >= 6) {
                bvec3 pass = op == 6 ? greaterThan(a8, b8) : equal(a8, b8);
                c = cd + mix(vec3(0.0), selected, pass);
            } else {
                c = cd + (tev_compare(op, a8, b8) ? selected : vec3(0.0));
            }
        } else {
            c = cp.x == 1 ? cd - mix(ca, cb, cc) : cd + mix(ca, cb, cc);
            c += cp.y == 1 ? 0.5 : cp.y == 2 ? -0.5 : 0.0;
            if (cp.z == 1) c *= 2.0; else if (cp.z == 2) c *= 4.0;
            else if (cp.z == 3) c *= 0.5;
        }
        float a;
        if (ap.y == 3) {
            int op = ap.z * 2 + ap.x;
            bool pass = op < 6 ? tev_compare(op, tev_bytes(ca), tev_bytes(cb)) :
                        op == 6 ? tev_byte(aa) > tev_byte(ba) : tev_byte(aa) == tev_byte(ba);
            a = da + (pass ? float(tev_byte(ca2)) / 255.0 : 0.0);
        } else {
            a = ap.x == 1 ? da - mix(aa, ba, ca2) : da + mix(aa, ba, ca2);
            a += ap.y == 1 ? 0.5 : ap.y == 2 ? -0.5 : 0.0;
            if (ap.z == 1) a *= 2.0; else if (ap.z == 2) a *= 4.0;
            else if (ap.z == 3) a *= 0.5;
        }
        if (cp.w == 1) c = clamp(c, 0.0, 1.0);
        if (ap.w == 1) a = clamp(a, 0.0, 1.0);
        if (rg.x == 0) r0.rgb = c; else if (rg.x == 1) r1.rgb = c;
        else if (rg.x == 2) r2.rgb = c; else r3.rgb = c;
        if (rg.y == 0) r0.a = a; else if (rg.y == 1) r1.a = a;
        else if (rg.y == 2) r2.a = a; else r3.a = a;
    }

    ivec2 dest = tev.regs[tev.num_stages - 1].xy;
    vec4 color_result = dest.x == 0 ? r0 : dest.x == 1 ? r1 : dest.x == 2 ? r2 : r3;
    vec4 alpha_result = dest.y == 0 ? r0 : dest.y == 1 ? r1 : dest.y == 2 ? r2 : r3;
    out_color = vec4(color_result.rgb, alpha_result.a);
#endif
#ifndef NO_ALPHA_TEST
    if (tev.alpha_control.w == 0) {
        bool a = alpha_compare(out_color.a, tev.alpha_ref.x, tev.alpha_control.x);
        bool b = alpha_compare(out_color.a, tev.alpha_ref.y, tev.alpha_control.y);
        int op = tev.alpha_control.z;
        bool pass = op == 0 ? a && b : op == 1 ? a || b : op == 2 ? a != b : a == b;
        if (!pass) discard;
    }
#endif
}
