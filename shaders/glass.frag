#version 450
// Stained glass: the blurred picture of what is behind a window, inside the window's rounded shape,
// with its colours deepened and an optional tint. The window itself is drawn over it.
//   rect: the window   screen: screen size   radius: corners   opacity: the window's
//   dim: brightness   sigma: saturation   shadow_color: tint (rgb) and how much of it (a)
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
layout(set = 0, binding = 0) uniform sampler2D blurred; // the whole screen at half size
layout(location = 0) in vec2 pix;
layout(location = 0) out vec4 color;

float rounded_box(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main() {
    vec2 half_size = pc.rect.zw * 0.5, centre = pc.rect.xy + half_size;
    float r = min(pc.radius, min(half_size.x, half_size.y));
    float inside = clamp(0.5 - rounded_box(pix - centre, half_size, r), 0.0, 1.0);
    vec3 c = texture(blurred, pix / pc.screen).rgb;
    float grey = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = max(mix(vec3(grey), c, pc.sigma), 0.0);
    c = mix(c, pc.shadow_color.rgb, pc.shadow_color.a) * pc.dim;
    color = vec4(c, 1.0) * inside * pc.opacity;
}
