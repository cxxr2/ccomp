#version 450
// One pass of the dual Kawase blur: halving (down) or doubling (up) the size while spreading the
// picture a little each time. Shares win.vert and its push constants, used for other things here:
//   rect: the part of the target drawn, in its pixels   screen: target size
//   shadow_off: 1 / source size   opacity: source pixels per target pixel
//   dim: 0 = down, 1 = up   radius: how far apart the samples are, in source pixels
layout(push_constant) uniform PC {
    vec4 rect;
    vec2 screen;
    float radius;
    float dim;
    float shadow;
    float sigma;
    vec2 shadow_off;
    float opacity;
    float margin;
    vec4 shadow_color;
} pc;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(location = 0) in vec2 pix;
layout(location = 0) out vec4 color;

void main() {
    vec2 uv = pix * pc.opacity * pc.shadow_off, h = pc.shadow_off * pc.radius;
    if (pc.dim < 0.5) {
        vec4 s = texture(src, uv) * 4.0;
        s += texture(src, uv - h) + texture(src, uv + h);
        s += texture(src, uv + vec2(h.x, -h.y)) + texture(src, uv - vec2(h.x, -h.y));
        color = s / 8.0;
    } else {
        vec4 s = texture(src, uv + vec2(-2.0 * h.x, 0.0)) + texture(src, uv + vec2(2.0 * h.x, 0.0));
        s += texture(src, uv + vec2(0.0, -2.0 * h.y)) + texture(src, uv + vec2(0.0, 2.0 * h.y));
        s += 2.0 * (texture(src, uv + vec2(-h.x, h.y)) + texture(src, uv + vec2(h.x, h.y)));
        s += 2.0 * (texture(src, uv + vec2(h.x, -h.y)) + texture(src, uv + vec2(-h.x, -h.y)));
        color = s / 12.0;
    }
}
