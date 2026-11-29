#version 450
// The passes that make a terminal's glow, at half its size: keep only its bright pixels (dim 0), then
// blur them along one direction (dim 1), once across and once down. Shares win.vert and its push
// constants, used for other things here:
//   rect: all of the target, in its pixels   screen: target size
//   shadow_off: one blur step, in the source's 0..1   sigma: the blur's spread, in steps
//   bloom.z: brightness under which nothing glows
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
    float border;
    float pad_;
    vec4 shadow_color;
    vec4 uv;
    vec4 marker;
    vec4 grad;
    uvec4 bold_colors[2];
    vec4 bloom;
} pc;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(location = 0) in vec2 pix;
layout(location = 0) out vec4 color;

vec3 bright(vec3 c) { return c * smoothstep(pc.bloom.z, 1.0, dot(c, vec3(0.2126, 0.7152, 0.0722))); }

void main() {
    if (pc.dim < 0.5) { // each pixel here is 2x2 of the window's: thin strokes count before they are averaged
        ivec2 p = ivec2(pix) * 2, last = textureSize(src, 0) - 1;
        vec3 s = bright(texelFetch(src, min(p, last), 0).rgb) + bright(texelFetch(src, min(p + ivec2(1, 0), last), 0).rgb)
               + bright(texelFetch(src, min(p + ivec2(0, 1), last), 0).rgb) + bright(texelFetch(src, min(p + 1, last), 0).rgb);
        color = vec4(s * 0.25, 1.0);
    } else {
        vec2 uv = pix / pc.screen;
        vec3 s = vec3(0.0);
        float wsum = 0.0;
        for (int i = -4; i <= 4; i++) {
            float w = exp(-0.5 * float(i * i) / (pc.sigma * pc.sigma));
            s += texture(src, uv + float(i) * pc.shadow_off).rgb * w;
            wsum += w;
        }
        color = vec4(s / wsum, 1.0);
    }
}
