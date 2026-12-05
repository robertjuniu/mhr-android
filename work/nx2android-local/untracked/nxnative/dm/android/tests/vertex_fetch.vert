#version 450
#if INPUT_CLASS == 1
layout(location=0) in uvec4 value;
#elif INPUT_CLASS == 2
layout(location=0) in ivec4 value;
#else
layout(location=0) in vec4 value;
#endif
layout(location=0) flat out uvec4 words;
void main() {
    const vec2 corners[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));
    gl_Position = vec4(corners[gl_VertexIndex], 0, 1);
#if INPUT_CLASS == 0
    words = floatBitsToUint(value);
#else
    words = uvec4(value);
#endif
}
