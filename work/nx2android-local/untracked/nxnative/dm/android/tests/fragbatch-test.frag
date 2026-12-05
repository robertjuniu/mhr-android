#version 450
layout(set=1, binding=1, std430) buffer Visibility { uint values[]; };
layout(location=0) out vec4 color;
void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    if (pixel == ivec2(0,0)) values[0] = 0xabcd3210u;
    if (pixel == ivec2(8,0)) values[0x100000] = 0x12345678u;
    color = vec4(1, 0, 0, 1);
}
