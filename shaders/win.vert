#version 450
// One quad per window: its rectangle grown by room for the shadow, in screen pixels.
layout(push_constant) uniform PC {
    vec4 rect;       // x, y, w, h of the window
    vec2 screen;     // screen size
    float radius;    // corner radius
    float dim;       // 0..1 darkening
    float shadow;    // shadow opacity, 0 = none
    float sigma;     // shadow softness
    vec2 shadow_off; // shadow offset
    float opacity;   // whole-window opacity
    float margin;    // how far the quad reaches past the window
    vec4 shadow_color; // rgb of the shadow or glow
} pc;
layout(location = 0) out vec2 pix;

void main() {
    vec2 corner = vec2[6](vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(1, 0), vec2(1, 1), vec2(0, 1))[gl_VertexIndex];
    vec2 lo = pc.rect.xy - pc.margin, size = pc.rect.zw + 2.0 * pc.margin;
    pix = lo + corner * size;
    gl_Position = vec4(pix / pc.screen * 2.0 - 1.0, 0.0, 1.0);
}
