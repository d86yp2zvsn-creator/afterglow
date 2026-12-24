#version 450
// A plugin's overlay picture (vk_plugin_ui.cpp): the rectangle it covers, in the target's pixels
layout(push_constant) uniform P { uvec2 pixels; uvec2 size; vec4 rect; vec2 target; } p;
void main() {
    const vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4((p.rect.xy + c * p.rect.zw) / p.target * 2.0 - 1.0, 0.0, 1.0);
}
