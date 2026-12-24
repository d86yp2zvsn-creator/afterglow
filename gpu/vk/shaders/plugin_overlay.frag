#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
// The picture's pixels (B, G, R, A bytes, premultiplied) read from the buffer they were copied to: exact at its own size,
// smoothed when the target has another one (a test run's picture)
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Pixels { uint at[]; };
layout(push_constant) uniform P { uvec2 pixels; uvec2 size; vec4 rect; vec2 target; } p;
layout(location = 0) out vec4 colour;
vec4 texel(ivec2 t) {
    t = clamp(t, ivec2(0), ivec2(p.size) - 1);
    return unpackUnorm4x8(Pixels(p.pixels).at[uint(t.y) * p.size.x + uint(t.x)]).zyxw;
}
void main() {
    const vec2 at = (gl_FragCoord.xy - p.rect.xy) * vec2(p.size) / p.rect.zw - 0.5;
    const ivec2 t = ivec2(floor(at + 1.0 / 512.0));
    const vec2 f = max(at - vec2(t), 0.0);
    if (max(f.x, f.y) < 1.0 / 128.0) { colour = texel(t); return; }
    colour = mix(mix(texel(t), texel(t + ivec2(1, 0)), f.x), mix(texel(t + ivec2(0, 1)), texel(t + ivec2(1, 1)), f.x), f.y);
}
