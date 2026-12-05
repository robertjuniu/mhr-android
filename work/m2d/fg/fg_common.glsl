// Frame generation (gfx_vk_present.cumul.c, fg.h): what every pass shares. Mob-FGSR's extrapolation (Yang et al., SIGGRAPH 2024,
// github.com/Mob-FGSR/MobFGSR, CC BY-NC 4.0) on Monster Hunter Rise's own motion vectors and depth, at the render size (rs) of the scene,
// and the game's final picture (os, the game's picture at crop) at the output size.
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, set = 0, binding = 0) readonly buffer Cap { uint cap[]; };   // the capture: motion vectors (RGBA16F, two uints a texel), then depth (one uint a texel, from dofs)
layout(std430, set = 0, binding = 1) buffer RDep { uint rdep[]; };          // splat: the nearest depth key that landed on each texel (0: none)
layout(std430, set = 0, binding = 2) buffer RIdx { uint ridx[]; };          // splat: which texel of the real frame it was (x | y << 16; NONE: none)
layout(std430, set = 0, binding = 3) buffer RFil { uint rfil[]; };          // ridx with cracks filled
layout(std430, set = 0, binding = 4) buffer Hud { uint hud[]; };            // output texels kept as they are (the HUD: unchanged while the scene under it moved)
layout(set = 0, binding = 5) uniform sampler2D cur;                         // the real frame's picture
layout(set = 0, binding = 6) uniform sampler2D prv;                         // the real frame before it
layout(set = 0, binding = 7, rgba8) uniform writeonly image2D gen0;         // the predicted pictures (two bindings, no array: no dynamic indexing needed)
layout(set = 0, binding = 9, rgba8) uniform writeonly image2D gen1;
layout(std430, set = 0, binding = 8) buffer Cal { uint cal[]; };            // calibration sums: 8 candidates, no motion, samples
layout(std430, set = 0, binding = 10) readonly buffer PCap { uint pcap[]; }; // interpolation: the previous real frame's capture (the same layout and size)
layout(set = 0, binding = 11) uniform sampler2D fin;                        // the real frame's final picture (the same as cur)
layout(std430, set = 0, binding = 12) readonly buffer UiC { uint uic[]; };  // flags bit 7: the real frame's HDR picture (os texels) before the HUD (A), then after it (B)
layout(std430, set = 0, binding = 13) readonly buffer UiP { uint uip[]; };  // the same for the real frame before it (interpolation)
layout(std430, set = 0, binding = 14) buffer MvF { uint mvf[]; };          // the motion each texel of the real frame is moved by (fg_mvfix.comp), packHalf2x16
layout(std430, set = 0, binding = 17) buffer ROff { uvec2 roff[]; };        // per source render texel: (packHalf2x16(o0), packHalf2x16(d1)), cached by splat for warp
layout(push_constant) uniform P {
    ivec2 rs;      // render size
    ivec2 os;      // output size (the window texture)
    ivec4 crop;    // the game's picture in it: x, y, w, h
    vec2 mvs;      // motion vector * mvs = this frame's position minus the last one's, in picture units (the calibrated candidate)
    float delta;   // the predicted frame's time after the real one, in game frames
    uint flags;    // bit 0: depth is a 32-bit float (else 24-bit unorm in the low bits); bit 1: smaller depth is nearer (else reversed Z); bit 4: splat's index pass; bit 8: which generated image
    uint dofs;     // where depth starts in cap (uints)
    float thr;     // HUD: a texel this close to the last real frame's is unchanged
    float maxpx;   // a motion longer than this many output texels a game frame counts as none (a camera cut)
    uint epoch;    // fg_splati1/fg_fill1: this generation's epoch, the top 16 bits of each rpack word (fg.h): a word of another epoch is a texel nothing landed on
    vec2 gmv;      // the camera's motion seen on far geometry over the last frames (fg_calib.comp, fg.h), picture units a game frame: the sky's, if it has no vectors
} p;
const uint NONE = 0xffffffffu;
const uint GAP_BG = 0x8000u;         // in rfil: a gap, with the background texel beside it found (fg_gap*.comp; x < 2048, so the bit is free)
const uint FIL_VFX = 0x20000000u;    // in rfil: rigid world surface (tight temporal depth & relative motion < 3 px) for smooth VFX/particle blending (own55)
const uint FIL_DIRECT = 0x40000000u; // in rfil: direct splat hit (not crack-filled), removes ridx[] read from fg_warpi
const uint FIL_EDGE = 0x80000000u;   // in rfil: next-frame depth edge (nearer cardinal neighbour at q1), removes edge_next() from fg_warpi
uint ri(ivec2 q) { return uint(q.y * p.rs.x + q.x); }
vec2 raw_mv(ivec2 q) { return unpackHalf2x16(cap[ri(q) * 2u]); }
vec2 mv_at(ivec2 q) {   // this texel's motion over one game frame, in picture units
    vec2 d = raw_mv(q) * p.mvs, px = d * vec2(p.crop.zw);
    return dot(px, px) > p.maxpx * p.maxpx ? vec2(0.0) : d;
}
vec2 mvf_at(ivec2 q) {
    if ((p.flags & 512u) != 0u) return unpackHalf2x16(mvf[ri(q)]);
    // Keep the same rounding as the bypass in fg_mvfix.comp without a dispatch or a temporary buffer write.
    return unpackHalf2x16(packHalf2x16(mv_at(q)));
}
float near_w(uint w) {   // nearness of a depth word: larger is nearer
    float z = (p.flags & 1u) != 0u ? uintBitsToFloat(w) : float(w & 0xffffffu) / 16777215.0;
    return (p.flags & 2u) != 0u ? 1.0 - z : z;
}
float near_at(ivec2 q) { return near_w(cap[p.dofs + ri(q)]); }
float near0_at(ivec2 q) { return near_w(pcap[p.dofs + ri(q)]); }   // (interpolation: the previous real frame's)
bool same_depth(float a, float b) { return abs(a - b) <= max(a, b) * 0.03 + 1e-5; }
// Temporal depth check: turning the camera by dtheta moves the same surface's depth by ~dtheta * tan(phi), phi its angle off the axis, (2u - 1) * tan(fov / 2):
// nothing at the centre, the most at the sides (own39 shots: a fixed 3% split 56% of the picture in a turn). own40: 1.2 * the motion everywhere; DM_FG_ZPOS=1
// (live, bit 20): weighted by the distance from the centre, the same at the sides and 3% at the centre, where the hunter and the companions stand (own41).
// at: where the texel is, picture units. DM_FG_ZROT=0 (live, bit 19): a fixed 3%
bool same_depth_t(float a, float b, vec2 d, vec2 at) {
    vec2 w = (p.flags & 1048576u) != 0u ? abs(at * 2.0 - 1.0) : vec2(1.0);
    float tol = (p.flags & 524288u) != 0u ? 0.03 : 0.03 + 1.2 * dot(abs(d), w);
    return abs(a - b) <= max(a, b) * tol + 1e-5;
}
vec2 mv0_at(ivec2 q) {
    vec2 d = unpackHalf2x16(pcap[ri(q) * 2u]) * p.mvs, px = d * vec2(p.crop.zw);
    return dot(px, px) > p.maxpx * p.maxpx ? vec2(0.0) : d;
}
uint key_of(float n) { return floatBitsToUint(clamp(n, 0.0, 1.0)) + 1u; }   // ordered as the nearness; 0 = nothing landed
float near_of(uint k) { return k == 0u ? -1.0 : uintBitsToFloat(k - 1u); }
bool in_rs(ivec2 q) { return all(greaterThanEqual(q, ivec2(0))) && all(lessThan(q, p.rs)); }
ivec2 rs_of(vec2 uv) { return clamp(ivec2(uv * vec2(p.rs)), ivec2(0), p.rs - 1); }   // picture units -> render texel
vec2 uv_of(ivec2 o) { return (vec2(o - p.crop.xy) + 0.5) / vec2(p.crop.zw); }        // output texel -> picture units
vec2 tex_of(vec2 uv) { return (vec2(p.crop.xy) + uv * vec2(p.crop.zw)) / vec2(p.os); }   // picture units -> texture coordinates of the output
void put(ivec2 o, vec4 v) { if ((p.flags & 256u) != 0u) imageStore(gen1, o, v); else imageStore(gen0, o, v); }
bool hudless() { return (p.flags & 128u) != 0u; }   // where the HUD drew is known exactly (uic, uip)
uint oi(ivec2 o) { return uint(o.y * p.os.x + o.x); }
bool ui1(ivec2 o) { uint i = oi(o), n = uint(p.os.x * p.os.y); return uic[i] != uic[n + i]; }   // the HUD drew on this texel of the real frame
bool ui1p(ivec2 o) { uint i = oi(o), n = uint(p.os.x * p.os.y); return uip[i] != uip[n + i]; }
bool ui_at(ivec2 o) {   // within 1 texel (the final pass may filter)
    for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) if (ui1(clamp(o + ivec2(x, y), ivec2(0), p.os - 1))) return true;
    return false;
}
bool ui_prev(ivec2 o) {
    for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) if (ui1p(clamp(o + ivec2(x, y), ivec2(0), p.os - 1))) return true;
    return false;
}
// One word per 8x8 HUD tile, after the temporal fallback mask. Bits identify
// which frame contains HUD anywhere in the tile.
// After the tile words: the panels pass's indirect dispatch (x, y, z, pad) and its list of tiles (x | y << 16), fg_mask.comp's (fg.h fg_pictures sizes it)
uint ui_args() { return uint(p.os.x * p.os.y + ((p.os.x + 7) / 8) * ((p.os.y + 7) / 8)); }
uint ui_tile_index(ivec2 tile) {
    return uint(p.os.x * p.os.y + tile.y * ((p.os.x + 7) / 8) + tile.x);
}
bool in_crop(ivec2 o) { return all(greaterThanEqual(o, p.crop.xy)) && all(lessThan(o, p.crop.xy + p.crop.zw)); }
