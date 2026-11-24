// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler;
#ifdef HDR_NATIVE
// bbport (Lantern Engine S1-F92 native mode, hdr10 == 2): the frame's gain map (hdr_native.comp:
// how much brighter the game's own scene is where its tonemap compressed the highlights; 1 for
// midtones, negative where the frame has UI, magnitude 1 there), filtered, over the whole frame.
layout (binding = 1) uniform sampler2D gainMap;
#endif

layout (push_constant) uniform settings {
    float gamma;
    bool hdr;
    bool srgb_input;
    // bbport (Lantern Engine S1-F92, BB_HDR=1): the output is HDR10 (BT.2020, PQ); the SDR frame
    // is shown with its white at paper_white nits and its highlights expanded towards the peak.
    uint hdr10;
    float paper_white; // nits of SDR white
    float peak;        // nits the display reaches
    float boost;       // 0: SDR white at paper white .. 1: SDR white at the peak
} pp;

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
vec3 gamma(vec3 rgb) {
    return mix(
        a * pow(rgb, vec3(1.0 / (2.4 + 1.0 - pp.gamma))) - b,
        d * rgb / pp.gamma,
        lessThan(rgb, vec3(cutoff))
    );
}

// Exact inverse of gamma() at unit gamma, for buffers that are sRGB encoded but must be sampled
// through a UNORM view because Vulkan has no sRGB variant of the 10-bit format.
vec3 degamma(vec3 rgb) {
    return mix(
        pow(max(rgb + b, 0.0) / a, vec3(2.4)),
        rgb / d,
        lessThan(rgb, vec3(d * cutoff))
    );
}

// bbport (Lantern Engine hdr_output.frag, expand mode). Linear brightness (SDR white = 1) above
// which the highlights are expanded: high, so large bright areas stay near paper white.
const float KNEE = 0.8;
// BT.709 -> BT.2020 primaries (columns).
const mat3 BT709_TO_BT2020 = mat3(
    0.6274, 0.0691, 0.0164,
    0.3293, 0.9195, 0.0880,
    0.0433, 0.0114, 0.8956);

// SMPTE ST 2084 inverse EOTF; y: luminance / 10000 nits.
vec3 PqEncode(vec3 y) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 ym = pow(clamp(y, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * ym) / (1.0 + c3 * ym), vec3(m2));
}

// Inverse tone map of the brightest channel (hue and saturation kept): unchanged up to KNEE,
// then a curve with the same slope there that reaches `white` at SDR white.
vec3 ExpandHighlights(vec3 rgb, float white) {
    float m = max(rgb.r, max(rgb.g, rgb.b));
    if (white <= 1.0 || m <= KNEE) {
        return rgb;
    }
    float t = (m - KNEE) / (1.0 - KNEE);
    float expanded = m + (white - 1.0) * t * t;
    return rgb * (expanded / m);
}

void main() {
    vec4 color_linear = texture(texSampler, uv);
    if (pp.hdr10 != 0u) {
        // The SDR picture as an SDR display shows it: the sRGB-encoded values (with the gamma
        // setting) through a 2.2 power curve (the piecewise curve lifts Bloodborne's shadows).
        if (pp.srgb_input) color_linear.rgb = degamma(color_linear.rgb);
        vec3 sdr = pow(clamp(gamma(max(color_linear.rgb, vec3(0.0))), 0.0, 1.0), vec3(2.2));
        float peak_white = max(pp.peak / max(pp.paper_white, 1.0), 1.0);
        float white = max(mix(1.0, peak_white, clamp(pp.boost, 0.0, 1.0)), 1.0);
#ifdef HDR_NATIVE
        vec3 linear = ExpandHighlights(sdr, white);
        if (pp.hdr10 == 2u) {
            // The map keeps the brightest channel within the peak; filtering can step over it by
            // a little. The UI (negative) keeps gain 1: paper white.
            float g = textureLod(gainMap, uv, 0.0).r;
            linear = min(sdr * max(abs(g), 1.0), vec3(peak_white));
        }
        vec3 nits = max(BT709_TO_BT2020 * linear, vec3(0.0)) * pp.paper_white;
#else
        vec3 nits = max(BT709_TO_BT2020 * ExpandHighlights(sdr, white), vec3(0.0)) * pp.paper_white;
#endif
        color = vec4(PqEncode(nits / 10000.0), 1.0);
    } else if (pp.hdr) {
        color = color_linear;
    } else {
        if (pp.srgb_input) color_linear.rgb = degamma(color_linear.rgb);
        color = vec4(gamma(color_linear.rgb), color_linear.a);
    }
}
