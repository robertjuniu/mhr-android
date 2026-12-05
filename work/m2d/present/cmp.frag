#version 450
// The game's picture into the window: fk.x > 0 (DM_PRESENT_FILL), stretched over the whole window by the curve the old blit cut into 32 strips,
// x = P(u) = (a u + (K - a) / 2 (t^3 + 1)) / K, t = 2u - 1 (a = fk.x, K = fk.y; P(0) = 0, P(1) = 1, P' >= a / K > 0), inverted by Newton;
// else (aspect kept) inside dst, black around it. src: the picture's rectangle in the image's texture coordinates (a negative height: stored bottom-up)
layout(location = 0) in vec2 w;
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform sampler2D pic;
layout(push_constant) uniform C { vec4 m; vec2 t; vec2 fk; vec4 src; vec4 dst; } c;
void main() {
    vec2 u;
    if (c.fk.x > 0.0) {
        float a = c.fk.x, K = c.fk.y, b = 0.5 * (K - a), s = w.x;
        for (int i = 0; i < 4; i++) { float t = 2.0 * s - 1.0; s = clamp(s - ((a * s + b * (t * t * t + 1.0)) / K - w.x) * K / (a + 6.0 * b * t * t), 0.0, 1.0); }
        u = vec2(s, w.y);
    } else {
        u = (w - c.dst.xy) / c.dst.zw;
        if (any(lessThan(u, vec2(0.0))) || any(greaterThan(u, vec2(1.0)))) { color = vec4(0.0, 0.0, 0.0, 1.0); return; }
    }
    color = texture(pic, c.src.xy + u * c.src.zw);
}
