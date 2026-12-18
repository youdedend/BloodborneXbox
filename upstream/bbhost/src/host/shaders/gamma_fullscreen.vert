#version 450

layout(location = 0) out vec4 param0;

void main() {
    // The guest shader emits (-1,-1), (1,-1), and (-1,1), and
    // the rectangle stage completes the quad. Widen the two edges
    // so a single clipped triangle covers the identical pixels.
    vec2 corner = vec2(float(gl_VertexIndex & 1), float((gl_VertexIndex >> 1) & 1));
    gl_Position = vec4(corner * 4.0 - 1.0, 0.0, 1.0);
    param0 = vec4(1.0);
}
