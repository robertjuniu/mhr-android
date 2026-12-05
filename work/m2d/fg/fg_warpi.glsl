// Interpolation (DM_FG=2): the picture in between two real frames (Mob-FGSR Warp_I). Each texel reads both real pictures where it was (prv) and where it will
// be (cur), along the path of the texel of the next frame that landed on it; where nothing landed (what the next frame covers), along the previous frame's own
// motion here. Both the same surface: the nearer in time, or a blend when they differ; different surfaces (one occludes the other in one of the frames): the
// farther one, the background, which is what shows here. So what a moving object uncovers comes from the frame that shows it (unlike the extrapolation,
// which has to make it up). The HUD stays as it is, from the next real frame.
// Two passes from this file (fg_warpi.comp, fg_warph.comp): HUD_PASS 0 every texel, the HUD's translucent panels taken as HUD (as through own31); HUD_PASS 1 only
// the texels under the next real frame's translucent panels, again, with the panels' darkening (dim_at). In one pass the darkening's factors took the warp from
// 13 registers to 16 and 14 waves to 12 for the 1-2% of texels they touch (own32, own33: the warp 1.95 -> 3.1 ms with the camera still; vk-shaderbench)
#include "fg_common.glsl"
#ifndef TRACE
#define TRACE 0   // fg_warpit.comp, fg_warpht.comp: with the pixel origin trace
#endif
layout(std430, set = 0, binding = 15) writeonly buffer Origin { uvec4 origin[]; };
const uint TRACE_ORIGIN = 2048u;
const uint SRC_OUTSIDE = 0u, SRC_HUD = 1u, SRC_FALLBACK = 2u, SRC_PREV = 3u, SRC_CUR = 4u, SRC_BOTH = 5u;
uint sample_pos(vec2 px) {
    uvec2 q = uvec2(clamp(round(px * 16.0), vec2(0.0), vec2(65534.0)));
    return q.x | (q.y << 16);
}
void trace_pixel(ivec2 o, uint info, uint prev, uint next, uint splat) {
    if (hudless()) {
        info |= 1u << 8;
        if (ui1(o)) { info |= 1u << 9 | 1u << 16; prev = uic[oi(o)]; next = uic[uint(p.os.x * p.os.y) + oi(o)]; }   // bit 16: prev, next = the HDR words before and after the HUD
        if (ui1p(o)) info |= 1u << 10;
    }
    origin[oi(o)] = uvec4(info, prev, next, splat);
}
vec4 catmull(sampler2D tex, vec2 t) {
    vec2 ts = vec2(p.os), sp = t * ts, t1 = floor(sp - 0.5) + 0.5, f = sp - t1;
    // On a texel's centre (what did not move, the camera still) the weights are 0, 1, 0, 0: one tap instead of nine, the same value (within 1/1000 of a texel)
    vec2 c0 = floor(sp) + 0.5;
    if (all(lessThan(abs(sp - c0), vec2(1e-3)))) return textureLod(tex, c0 / ts, 0.0);
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f), w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2, a = (t1 - 1.0) / ts, b = (t1 + w2 / w12) / ts, c = (t1 + 2.0) / ts;
    vec4 r = textureLod(tex, vec2(a.x, a.y), 0.0) * w0.x * w0.y + textureLod(tex, vec2(b.x, a.y), 0.0) * w12.x * w0.y + textureLod(tex, vec2(c.x, a.y), 0.0) * w3.x * w0.y
           + textureLod(tex, vec2(a.x, b.y), 0.0) * w0.x * w12.y + textureLod(tex, vec2(b.x, b.y), 0.0) * w12.x * w12.y + textureLod(tex, vec2(c.x, b.y), 0.0) * w3.x * w12.y
           + textureLod(tex, vec2(a.x, c.y), 0.0) * w0.x * w3.y + textureLod(tex, vec2(b.x, c.y), 0.0) * w12.x * w3.y + textureLod(tex, vec2(c.x, c.y), 0.0) * w3.x * w3.y;
    return clamp(r, 0.0, 1.0);
}
bool inside(vec2 s) { return all(greaterThanEqual(s, vec2(0.0))) && all(lessThan(s, vec2(1.0))); }
uint hud_tiles(ivec2 lo, ivec2 hi) {
    ivec2 t0 = lo / 8, t1 = hi / 8;
    uint tiles = hud[ui_tile_index(t0)];
    if (t0.x != t1.x) tiles |= hud[ui_tile_index(ivec2(t1.x, t0.y))];
    if (t0.y != t1.y) tiles |= hud[ui_tile_index(ivec2(t0.x, t1.y))] | hud[ui_tile_index(t1)];
    return tiles;
}
// The HUD's translucent dark panels (the minimap's, the quest list's): taken whole from the next real frame (APK own18-own31), each showed the real frame's scene
// through it, a box of the scene 1/2 frame off in a turn (own31 shot 001, 21% of the texels around the minimap). Where the HDR picture after the HUD is the one
// before times k < 1, the same in the three channels, the HUD only darkened the scene: the scene in between goes under it, darkened alike, and samples of a real
// picture taken under it have the darkening undone. Which texels, and k^(1/2.2): fg_mask.comp's hud_info, per texel in hud[] (this frame's bits 0-15, the previous
// frame's 16-31). flags bit 13 (DM_FG_HUDDIM=0, live): the panels kept whole, as before
uint hud_info(ivec2 o, bool prev) { return (hud[oi(o)] >> (prev ? 16u : 0u)) & 0xffffu; }   // (hudless only: else hud[] holds the counts)
bool hud_solid(ivec2 o, bool prev) { return (hud_info(o, prev) & 0x4000u) != 0u; }
bool hud_fixed(ivec2 o) { return (hud_info(o, false) & 0x6000u) == 0x4000u; }   // solid HUD kept stationary at o (moving 3D names carry bit 0x2000u, own53)
float dim_at(vec2 s, bool prev) {   // the HUD's darkening of a real picture at s, as it shows on the 8-bit picture (1: none)
#if HUD_PASS == 0
    return 1.0;
#endif
    if (!hudless()) return 1.0;
    ivec2 t = clamp(ivec2(floor(vec2(p.crop.xy) + s * vec2(p.crop.zw))), ivec2(0), p.os - 1);
    if ((hud[ui_tile_index(t / 8)] & (prev ? 2u : 1u)) == 0u) return 1.0;
    uint w = hud_info(t, prev);
    return (w & 0xc000u) == 0x8000u ? max(float(w & 0xffu), 1.0) / 255.0 : 1.0;
}
bool keep_hud(ivec2 o) {   // the next real frame's stationary HUD drawn on this texel or beside it (the final pass may filter), translucent panels & moving 3D HUD apart
    if (!hudless()) return (hud[oi(o)] & 1u) != 0u;
    ivec2 lo = max(o - 1, ivec2(0)), hi = min(o + 1, p.os - 1);
    if ((hud_tiles(lo, hi) & 1u) == 0u) return false;
    [[dont_unroll]] for (int i = 0; i < 9; i++) { ivec2 t = o + ivec2(i % 3 - 1, i / 3 - 1); if (all(greaterThanEqual(t, lo)) && all(lessThanEqual(t, hi)) && hud_fixed(t)) return true; }
    return false;
}
bool hud_at(vec2 s, bool prev, bool fast) {   // never take a texel the HUD drew on (in that real frame) for the scene
    vec2 px = vec2(p.crop.xy) + s * vec2(p.crop.zw);
    if (!hudless()) {
        ivec2 o = ivec2(floor(px));
        return in_crop(o) && (hud[oi(o)] & 1u) != 0u;
    }

    // Catmull-Rom reads base-1..base+2; bilinear (fast) reads only base..base+1.
    ivec2 base = ivec2(floor(px - 0.5));
    ivec2 lo = clamp(base - (fast ? 0 : 1), ivec2(0), p.os - 1);
    ivec2 hi = clamp(base + (fast ? 1 : 2), ivec2(0), p.os - 1);
    uint f = prev ? 2u : 1u;
    if ((hud_tiles(lo, hi) & f) == 0u) return false;
    ivec2 sz = hi - lo + 1;
    // the second pass reads a translucent darkening, then undoes it (dim_at); the first takes it as HUD
    [[dont_unroll]] for (int i = 0; i < sz.x * sz.y; i++) if ((hud_info(lo + ivec2(i % sz.x, i / sz.x), prev) & (HUD_PASS == 1 ? 0x4000u : 0x8000u)) != 0u) return true;
    return false;
}
// A real picture at s: Catmull-Rom, or one bilinear tap where the texel moves fast (flags bit 14 off, DM_FG_FASTBI=0 live: always Catmull-Rom). In a turn
// (~160 texels a game frame) the warp took 3.65 ms against 1.95 still (own31): nine taps for each picture on every texel, for detail the motion smears anyway
vec3 pic(sampler2D tex, vec2 s, bool fast) { return fast ? textureLod(tex, tex_of(s), 0.0).rgb : catmull(tex, tex_of(s)).rgb; }
// Exact HUD-free scene behind any HUD element (Wirebugs, ZL, health bar, minimap, + menu, own57; DM_FG_HUD_SCENE=0, bit 28: off):
// uic/uip first half holds the post-tonemap linear sRGB scene BEFORE the HUD pass (verified MAE 0.34/255 vs cur via sRGB OETF).
// Single-tap decode keeps fg_warpi at 12 regs / 16 waves while eliminating HUD-shaped shadow cutouts ("aura") when s0/s1 lands on HUD.
vec3 ui_scene(vec2 s, bool prev) {
    ivec2 t = clamp(ivec2(floor(vec2(p.crop.xy) + s * vec2(p.crop.zw))), ivec2(0), p.os - 1);
    uint w = prev ? uip[oi(t)] : uic[oi(t)];
    uvec3 v = uvec3(w & 0x7ffu, (w >> 11) & 0x7ffu, w >> 22), sh = uvec3(6u, 6u, 5u);
    vec3 lin = clamp(uintBitsToFloat((((v >> sh) + 112u) << 23) | ((v & ((uvec3(1u) << sh) - 1u)) << (uvec3(23u) - sh))), vec3(0.0), vec3(1.0));
    return pow(lin, vec3(1.0 / 2.2));
}
vec3 surface_sample(sampler2D tex, vec2 uv, float depth, bool prev) {
    vec2 px = vec2(p.crop.xy) + uv * vec2(p.crop.zw) - 0.5;
    ivec2 lo = ivec2(floor(px));
    vec2 f = fract(px);
    vec3 color = vec3(0);
    float weight = 0.0;
    // Filter only within the selected surface so taps cannot pull across an occlusion edge.
    for (int y = 0; y <= 1; y++) for (int x = 0; x <= 1; x++) {
        ivec2 tap = clamp(lo + ivec2(x, y), ivec2(0), p.os - 1);
        ivec2 q = rs_of(uv_of(tap));
        if (!same_depth(depth, prev ? near0_at(q) : near_at(q))) continue;
        float w = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
        color += texelFetch(tex, tap, 0).rgb * w;
        weight += w;
    }
    if (weight > 0.0) return color / weight;
    return texelFetch(tex, clamp(ivec2(floor(px + 0.5)), ivec2(0), p.os - 1), 0).rgb;
}
void main() {
#if HUD_PASS == 1
    uint tw = hud[ui_args() + 4u + gl_WorkGroupID.x];   // one workgroup a listed tile (fg_mask.comp)
    ivec2 o = ivec2(tw & 0xffffu, tw >> 16) * 8 + ivec2(gl_LocalInvocationID.xy);
#else
    ivec2 o = ivec2(gl_GlobalInvocationID.xy);
#endif
    if (any(greaterThanEqual(o, p.os))) return;
    bool trace = TRACE != 0 && (p.flags & TRACE_ORIGIN) != 0u;
#if HUD_PASS == 1
    if (!hudless() || (hud[ui_tile_index(o / 8)] & 1u) == 0u || (hud_info(o, false) & 0xc000u) != 0x8000u || keep_hud(o)) return;   // only under a translucent panel
#endif
    bool cropped = in_crop(o);
    bool hud_anim = cropped && (p.flags & 33554432u) == 0u && hudless();
    bool kh = cropped && keep_hud(o);
    vec2 gpx = p.gmv * vec2(p.crop.zw);
    float g2 = dot(gpx, gpx);
    // Smooth 60 fps HUD opening/closing animations (own55, DM_FG_HUD_ANIM=0, bit 25: off):
    // opening/still HUD: blend prv -> fin (stationary HUD has prv == fin so stays 100% crisp; turning camera over open translucent panels keeps fin).
    // closing HUD (stationary HUD in prv, none in cur, camera < 4 px): blend prv -> fin early and skip the warp (hud0 would have fallen back to fin anyway).
    bool hud_close = !kh && hud_anim && g2 < 16.0 && (hud[ui_tile_index(o / 8)] & 2u) != 0u && (hud_info(o, true) & 0x6000u) == 0x4000u;
    if (!cropped || kh || hud_close) {
        vec4 hc = texelFetch(fin, o, 0);
        // Guard on hud_info(o, false) having solid HUD so the 1-px outer dilation ring of keep_hud() never blends unwarped background (own56).
        if (hud_anim && (hud_close || ((hud_info(o, false) & 0x4000u) != 0u && (g2 < 4.0 || (hud_info(o, true) & 0x4000u) == 0u))))
            hc = mix(texelFetch(prv, o, 0), hc, p.delta);
        put(o, hc);
        if (trace) trace_pixel(o, cropped ? SRC_HUD : SRC_OUTSIDE, NONE, sample_pos(vec2(o) + 0.5), NONE);
        return;
    }
#if HUD_PASS == 0
    // Moving 3D HUD (floating character/companion names during camera turns, own53/54): marked by fg_mask.comp with bit 0x2000u and tile bit 8u.
    // Sample fin at o + p.gmv * (1 - delta) so names track the character at 60 fps (Early preamble=1). DM_FG_HUD_MOVE=0 (bit 24): off
    if ((p.flags & 16777216u) == 0u && hudless()) {
        vec2 shift = p.gmv * vec2(p.crop.zw) * (1.0 - p.delta);
        if (dot(shift, shift) > 1.0) {
            vec2 mpos = vec2(o) + shift;
            ivec2 mo = ivec2(round(mpos));
            if (in_crop(mo) && (hud[ui_tile_index(mo / 8)] & 8u) != 0u && (hud_info(mo, false) & 0x6000u) == 0x6000u) {
                put(o, textureLod(fin, (mpos + 0.5) / vec2(p.os), 0.0));
                if (trace) trace_pixel(o, SRC_HUD | (1u << 21), NONE, sample_pos(mpos + 0.5), NONE);
                return;
            }
        }
    }
#endif
    vec2 uv = uv_of(o);
    ivec2 rq = rs_of(uv);
    uint pixel = ri(rq), s = rfil[pixel];
    bool gap = s == NONE || (s & GAP_BG) != 0u;   // (GAP_BG: fg_gap*.comp found the background beside it)
    bool direct = !gap && (s & FIL_DIRECT) != 0u;
    float a = p.delta;
    vec2 s0, s1;   // where it was in the previous real frame, and where it will be in the next
    float zt = 2.0; bool bg = s != NONE && gap;   // zt: nearer than this is the occluder (2: no occluder around)
    if (!gap) {
        // (o0, d1) precomputed once per render texel in fg_splati1/fg_splati -> roff[] (saves cap/pcap MV+depth & same_depth_t across 2.07M output threads)
        uvec2 rm = roff[ri(ivec2(s & 0x7fffu, (s >> 16) & 0x1fffu))];
        s0 = uv + unpackHalf2x16(rm.x);
        s1 = s0 + unpackHalf2x16(rm.y);
    } else {
        vec2 d = bg ? unpackHalf2x16(roff[ri(ivec2(s & 0x7fffu, (s >> 16) & 0x1fffu))].y) : mv0_at(rq);
        if (bg) zt = uintBitsToFloat(rdep[pixel]);
        s0 = uv - d * a; s1 = s0 + d;
    }
    vec2 mo = (s1 - s0) * vec2(p.crop.zw);
    // Use bilinear (never 4x4 ringing Catmull-Rom) on fast motion and on gap/disocclusion pixels (prevents dark armor speckles in snow during sliding/running, own57).
    bool fast = ((p.flags & 16384u) == 0u && dot(mo, mo) > 32.0 * 32.0) || gap;
    bool bounds0 = inside(s0), bounds1 = inside(s1);
    bool use_ui = hudless() && (p.flags & 268435456u) == 0u;
    bool hud0 = bounds0 && hud_at(s0, true, fast);
    bool reject0 = false, stretch = false;
    // the previous frame shows the occluder there, not the background. Unless the next frame does not have the place at all: what leaves the screen in a turn is
    // no occluder, and refusing it (own31 shot 001) took the next frame's sky at the same texel, white columns down the screen's edge
    if (bg && bounds0 && (!hud0 || use_ui)) {
        reject0 = bounds1 && near0_at(rs_of(s0)) > zt;
        // Neither real frame shows the background here: the previous one has what stood in front of it then, the next one what covers the gap (it is a gap).
        // Read along the path, the next frame gave its occluder: dark blocks of the hunter's sword behind it as the camera turned around him (own35 shot 007).
        // The background texel beside the gap, stretched over it, instead. flags bit 15 (DM_FG_GAPBG=0, live): as before. (Before hud1: one HUD check for s1)
        if (reject0 && (p.flags & 32768u) == 0u && near_at(rs_of(s1)) > zt) { s1 = (vec2(ivec2(s & 0x7fffu, (s >> 16) & 0x1fffu)) + 0.5) / vec2(p.rs); stretch = true; }
    }
    bool hud1 = bounds1 && hud_at(s1, false, fast);
    if (gap && !bg && bounds0 && (!hud0 || use_ui)) {
        // The velocity at the hole can come from a different object than the previous sample.
        vec2 residual = (s0 + a * mv0_at(rs_of(s0)) - uv) * vec2(p.rs);
        reject0 = any(greaterThan(abs(residual), vec2(2.0)));
    }
    bool in0 = bounds0 && (!hud0 || use_ui) && !reject0, in1 = bounds1 && (!hud1 || use_ui);
    // Each picture read in one place (the shader doubled with the panels' code in every branch, own32: the warp 1.95 -> 3.1 ms still). The darkening of the
    // next real frame's panel here goes over the scene in between; a sample under a panel has its own undone (dim_at where used: kept live, the factors took registers)
    float z0 = in0 ? near0_at(rs_of(s0)) : 0.0, z1 = in1 ? near_at(rs_of(s1)) : 0.0;
    bool split = in0 && in1 && !hud0 && !hud1 && !same_depth_t(z0, z1, s1 - s0, uv);
    vec3 c0 = in0 && !split ? (hud0 ? ui_scene(s0, true) : pic(prv, s0, fast) / dim_at(s0, true)) : vec3(0.0);
    vec3 c1 = in1 && !split ? (hud1 ? ui_scene(s1, false) : pic(cur, s1, fast) / dim_at(s1, false)) : vec3(0.0);
    vec3 col;
    uint source;
    bool depth_split = false, edge = false;
    if (!in0 && !in1) { col = texelFetch(cur, o, 0).rgb / dim_at(uv, false); source = SRC_FALLBACK; }
    else if (!in0) { col = c1; source = SRC_CUR; }
    else if (!in1) { col = c0; source = SRC_PREV; }
    else {
        if (!split) {   // the same surface in both
            vec3 cd = abs(c1 - c0);
            // Close: a blend (shading that changed). Far apart, the vectors did not follow what is there (fur, effects, anything drawn without them): a blend
            // shows it twice, a ghost (the companions' fur as the camera turned around them, 2026-11-27); one frame shows it once. Between, the next frame's
            // share grows smoothly: two cuts (blend under 0.12, the next frame over) made a mosaic of every animated body, its pixels near 0.12 falling on
            // either side (own37: 16-19% of the hunter's neighbouring pixels from different sources, 2-6% in the background; the user: "todo ser que se
            // mova" crumbles). flags bit 16 (DM_FG_SMOOTH=0, live): the cuts as through own37
            float ld = cd.r * 0.5 + cd.b * 0.5 + cd.g;
            float wc = (p.flags & 65536u) == 0u ? smoothstep(0.06, 0.2, ld) : ld < 0.01 ? (a < 0.5 ? -1.0 : 1.0) : ld < 0.12 ? 0.0 : 1.0;   // (-1: the previous frame)
            // Transparent VFX/particles without motion vectors (Wirebug silk, sparks, kicked-up dirt/dust, own55; DM_FG_VFX_BLEND=0, bit 26: off):
            // FIL_VFX precomputed in fg_splati1/fg_fill1 (tight temporal depth <=0.4% & relative motion <3 px -> rigid world surface, zero extra regs in warp).
            if ((p.flags & 67108864u) == 0u && !gap && (s & FIL_VFX) != 0u) wc = 0.0;
            // The next frame's texel beside something nearer in it (a depth edge, precomputed into FIL_EDGE by splat/fill): only take previous when c1 is darker
            // than c0 (dark occluder AA over bright sky), so internal body/armour edges never pull dark occluded pixels from prev. flags bit 17 (DM_FG_EDGE=0, live)
            if (!gap && (s & FIL_EDGE) != 0u && ld > 0.03 && dot(c1, vec3(1.0)) < dot(c0, vec3(1.0)) && (p.flags & 131072u) == 0u) { wc = -1.0; edge = true; }
            col = wc < 0.0 ? c0 : mix(mix(c0, c1, a), c1, wc);
            source = wc < 0.0 ? SRC_PREV : wc > 0.5 ? SRC_CUR : SRC_BOTH;
        } else {
            // A direct, depth-validated splat is a visible foreground sample.
            // Filled neighbors and holes still fall back to the revealed background.
            bool visible = direct && z1 > z0 && same_depth(z1, near_at(ivec2(s & 0x7fffu, (s >> 16) & 0x1fffu)));
            depth_split = true;
            source = visible || z1 < z0 ? SRC_CUR : SRC_PREV;
            col = source == SRC_CUR ? surface_sample(cur, s1, z1, false) / dim_at(s1, false) : surface_sample(prv, s0, z0, true) / dim_at(s0, true);
        }
    }
    put(o, vec4(min(col, vec3(1.0)) * dim_at(uv, false), 1.0));
    if (trace) {
        uint info = source | (HUD_PASS == 1 ? 1u << 17 : 0u);   // bit 17: from the panels' pass
        if (hud0) info |= 1u << 11;
        if (hud1) info |= 1u << 12;
        if (direct) info |= 1u << 13;
        if (depth_split) info |= 1u << 14;
        if (reject0) info |= 1u << 15;
        if (stretch) info |= 1u << 18;   // the background beside a gap stretched over it
        if (edge) info |= 1u << 19;      // the next frame's texel at a depth edge: the previous frame's taken
        uint prev = bounds0 ? sample_pos(tex_of(s0) * vec2(p.os)) : NONE;
        uint next = bounds1 ? sample_pos(tex_of(s1) * vec2(p.os)) : NONE;
        trace_pixel(o, info, prev, next, s == NONE ? NONE : (s & 0x3fffffffu));
    }
}
