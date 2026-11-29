#version 450
// A window with rounded corners, dimmed if asked, over a soft shadow or glow. Premultiplied alpha.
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
    float border;    // width of i3's border, traced round the corners; 0 = none
    vec4 shadow_color;
    vec4 uv;         // the part of the image drawn in rect: x, y, w, h in 0..1
    vec4 marker;     // bold text's colour; w: 1 = give it the gradient
    vec4 grad;       // line height, where the first line starts, % lighter at the top, % darker at the bottom
    uvec4 bold_colors[2]; // the terminal's bright colours (0xRRGGBB), coloured bold text's; 0xffffffff: none
    vec4 bloom;      // text's glow: strength, radius in pixels, brightness threshold; w: 1 = tex is the glow
    vec4 border_from; // the border's gradient: its colour at the start; w: 1 = draw it
    vec4 border_to;   // and at the end; w: its direction, radians (0 = left to right)
} pc;

// Is this colour one that bold text is drawn in: the marker, or a bright colour?
bool bold_colour(vec3 c) {
    if (all(lessThan(abs(c - pc.marker.rgb), vec3(0.6 / 255.0)))) return true;
    uvec3 b = uvec3(round(c * 255.0));
    uint packed = b.r << 16 | b.g << 8 | b.b;
    for (int i = 0; i < 2; i++)
        if (any(equal(pc.bold_colors[i], uvec4(packed)))) return true;
    return false;
}
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 pix;
layout(location = 0) out vec4 color;

// Signed distance to a box of half-size b with corners rounded by r: < 0 inside.
float rounded_box(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

void main() {
    vec2 half_size = pc.rect.zw * 0.5, centre = pc.rect.xy + half_size;
    float r = min(pc.radius, min(half_size.x, half_size.y));
    float d = rounded_box(pix - centre, half_size, r);
    float inside = clamp(0.5 - d, 0.0, 1.0); // one pixel of smoothing on the edge
    if (pc.bloom.w > 0.5) { // a terminal's glow, drawn over it: light added, nothing covered
        vec2 tuv = pc.uv.xy + (pix - pc.rect.xy) / pc.rect.zw * pc.uv.zw;
        color = vec4(texture(tex, tuv).rgb * (pc.bloom.x * (1.0 - pc.dim) * pc.opacity * inside), 0.0);
        return;
    }

    vec4 win = vec4(0.0);
    if (inside > 0.0) {
        vec2 tuv = pc.uv.xy + (pix - pc.rect.xy) / pc.rect.zw * pc.uv.zw;
        win = texture(tex, tuv);
        if (pc.marker.w > 0.5 && win.a > 0.99 && bold_colour(win.rgb)) {
            // bold text, by its colour: lighter at the top of its line, darker at the bottom
            float y = tuv.y * float(textureSize(tex, 0).y) - pc.grad.y;
            float t = clamp(mod(y, pc.grad.x) / (pc.grad.x - 1.0), 0.0, 1.0);
            float k = mix(-pc.grad.z, pc.grad.w, t);
            win.rgb = k < 0.0 ? win.rgb + (1.0 - win.rgb) * -k : win.rgb * (1.0 - k);
        }
        if (pc.border > 0.0 && pc.border_from.w > 0.5) { // the whole border, in the gradient
            vec2 dir = vec2(cos(pc.border_to.w), sin(pc.border_to.w));
            float reach = abs(dir.x) * half_size.x + abs(dir.y) * half_size.y;
            float t = clamp(0.5 + dot(pix - centre, dir) / (2.0 * reach), 0.0, 1.0);
            float band = clamp(d + pc.border + 0.5, 0.0, 1.0);
            win = mix(win, vec4(mix(pc.border_from.rgb, pc.border_to.rgb, t), 1.0), band);
        } else if (pc.border > 0.0) { // the corners cut i3's border off: draw it along the curve, in its own colour
            vec2 q = abs(pix - centre) - half_size + r;
            float band = clamp(d + pc.border + 0.5, 0.0, 1.0);
            if (q.x > 0.0 && q.y > 0.0 && band > 0.0) { // the outermost column at this height is border
                float ex = pix.x < centre.x ? pc.rect.x + 0.5 : pc.rect.x + pc.rect.z - 0.5;
                vec4 edge = texture(tex, pc.uv.xy + (vec2(ex, pix.y) - pc.rect.xy) / pc.rect.zw * pc.uv.zw);
                win = mix(win, edge, band);
            }
        }
        win.rgb *= 1.0 - pc.dim;
        win *= inside * pc.opacity;
    }
    float sh = 0.0;
    if (pc.shadow > 0.0) { // a blurred copy of the shape, not drawn under the window itself
        float ds = rounded_box(pix - centre - pc.shadow_off, half_size, r);
        sh = pc.shadow * pc.opacity / (1.0 + exp(1.7 * ds / pc.sigma)) * (1.0 - inside);
    }
    // black darkens what is behind, a light colour makes it glow
    color = win + vec4(pc.shadow_color.rgb * sh, sh) * (1.0 - win.a);
}
