#version 450
// shaders/overlay.vert with the quad turned into the panel's orientation (rot: 1 ROTATE_90, -1 ROTATE_270, 0 none), for the present in one pass:
// rot.vert's map read backwards, the window's clip-space (x, y) is the panel's (-y, x) for ROTATE_90 and (y, -x) for ROTATE_270
layout(push_constant) uniform Q { vec4 pos; vec4 uv; float alpha; float rot; } q;
layout(location = 0) out vec2 uv;
void main() {
    const int corner[6] = int[6](0, 1, 2, 2, 1, 3);
    vec2 c = vec2(corner[gl_VertexIndex] & 1, corner[gl_VertexIndex] >> 1), p = mix(q.pos.xy, q.pos.zw, c);
    uv = mix(q.uv.xy, q.uv.zw, c);
    gl_Position = vec4(q.rot > 0.5 ? vec2(-p.y, p.x) : q.rot < -0.5 ? vec2(p.y, -p.x) : p, 0.0, 1.0);
}
