#version 450
// The picture onto a swapchain image that is turned against it (present_rotate.cpp): one triangle over the viewport,
// with the source coordinates turned the other way.
layout(push_constant) uniform Turn {
    vec2 base;
    vec2 across;  // per unit of the viewport's x
    vec2 down;    // per unit of the viewport's y
} turn;
layout(location = 0) out vec2 uv;
void main() {
    const vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    uv = turn.base + p.x * turn.across + p.y * turn.down;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
