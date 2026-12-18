#version 450

layout(location = 0) in uvec4 position_bits;

out gl_PerVertex {
    vec4 gl_Position;
};

void main() {
    gl_Position = vec4(uintBitsToFloat(position_bits.xyz), 1.0);
}
