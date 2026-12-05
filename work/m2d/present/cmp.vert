#version 450
// The present in one pass (gfx_vk_present.cumul.c cmp_draw): one triangle covers the swapchain image, in the panel's orientation when pre-rotated; w is
// where each point is in the window, [0,1]^2 (m: the rows of a 2x2 matrix, t: the offset; shaders/rot.vert's map, the identity when not turned)
layout(push_constant) uniform C { vec4 m; vec2 t; vec2 fk; vec4 src; vec4 dst; } c;
layout(location = 0) out vec2 w;
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    w = vec2(dot(c.m.xy, p), dot(c.m.zw, p)) + c.t;
}
