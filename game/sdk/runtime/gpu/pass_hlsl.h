#pragma once

// HLSL of the renderers' own full screen passes: blits, depth copies, clears, SDR into an HDR10 swap chain
namespace gpu {

inline constexpr const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    int n = max((int)opts.z, 1);
    float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

inline constexpr const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";

inline constexpr const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";

// the frame with the panel over it into an HDR10 swap chain as Windows shows SDR: sRGB decoded, at its SDR white
inline constexpr const char* kSdrHdr10Hlsl = R"(
cbuffer P : register(b1) { float4 p0; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
float3 to_linear(float3 c) { return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c)); }
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
// p0.x: SDR white nits
float4 psmain(float4 pos : SV_Position) : SV_Target {
    int3 px = int3(pos.xy, 0);
    float3 f = to_linear(frame.Load(px).rgb);
    float4 u = ui.Load(px);
    float3 panel = to_linear(u.a > 0 ? u.rgb / u.a : 0);
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a)) * p0.x), 1);
}
)";

// LOCAL (ETM): camera motion blur. p0.xy: the blur's length in uv. The player, in the middle low part of the picture
// (the camera turns about him), is neither blurred nor smeared into what is around him.
inline constexpr const char* kMotionBlurHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float around(float2 uv) { return smoothstep(1.0, 1.8, length((uv - float2(0.5, 0.72)) / float2(0.085, 0.34))); }
float4 psmain(O i) : SV_Target {
    float4 c = img.SampleLevel(ls, i.uv, 0);
    float2 d = p0.xy * around(i.uv);
    float3 sum = c.rgb;
    float total = 1;
    for (int k = 0; k < 8; k++) {
        float2 uv = i.uv + d * ((k + 0.5) / 8 - 0.5);
        float w = around(uv);
        sum += img.SampleLevel(ls, uv, 0).rgb * w;
        total += w;
    }
    return float4(sum / total, c.a);
}
)";

// LOCAL (ETM): the built-in post effects, all written for this port. p0: one source pixel in uv, sharpen 0..1, bloom
// 0..1. p1.x: colour grade (0 none, 1 green, 2 contrast). t0 the scene, t1 the bloom (or the image a bloom step reads).
inline constexpr const char* kPostHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
Texture2D glow : register(t1);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 at(float2 uv) { return img.SampleLevel(ls, uv, 0).rgb; }

// anti-aliasing in the manner of FXAA: the edge's direction from the diagonal neighbours' luma, then a blur along it,
// the wider one dropped where it reaches past the edge
float4 fxaa(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    float2 t = p0.xy;
    float nw = luma(at(i.uv - t * 0.5)), ne = luma(at(i.uv + float2(0.5, -0.5) * t));
    float sw = luma(at(i.uv + float2(-0.5, 0.5) * t)), se = luma(at(i.uv + t * 0.5));
    float mid = luma(m.rgb);
    float lo = min(mid, min(min(nw, ne), min(sw, se))), hi = max(mid, max(max(nw, ne), max(sw, se)));
    if (hi - lo < max(0.03, hi * 0.125)) return m;
    float2 d = float2((sw + se) - (nw + ne), (nw + sw) - (ne + se));
    float damp = max((nw + ne + sw + se) * 0.03125, 1.0 / 128);
    d = clamp(d / (min(abs(d.x), abs(d.y)) + damp), -8, 8) * t;
    float3 a = 0.5 * (at(i.uv - d / 6) + at(i.uv + d / 6));
    float3 b = 0.5 * a + 0.25 * (at(i.uv - d * 0.5) + at(i.uv + d * 0.5));
    float l = luma(b);
    return float4(l < lo || l > hi ? a : b, m.a);
}

// bloom step 1, into a small target: what is bright in the block of source pixels under each of its pixels
float4 bright(O i) : SV_Target {
    float2 cell = float2(ddx(i.uv.x), ddy(i.uv.y));
    float3 sum = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            float3 c = at(i.uv + cell * ((float2(x, y) + 0.5) / 4 - 0.5));
            sum += c * smoothstep(0.55, 0.9, max(c.r, max(c.g, c.b)));
        }
    return float4(sum / 16, 1);
}

// bloom steps 2 and 3: a gaussian along p0.xy, the step between its taps
float4 blur(O i) : SV_Target {
    static const float w[5] = {0.227, 0.195, 0.122, 0.054, 0.016};
    float3 sum = at(i.uv) * w[0];
    for (int k = 1; k < 5; k++) sum += (at(i.uv + p0.xy * k) + at(i.uv - p0.xy * k)) * w[k];
    return float4(sum, 1);
}

// sharpen, bloom and grade in one
float4 finish(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    float3 c = m.rgb;
    if (p0.z > 0) {
        float3 n = at(i.uv - float2(0, p0.y)), s = at(i.uv + float2(0, p0.y));
        float3 w = at(i.uv - float2(p0.x, 0)), e = at(i.uv + float2(p0.x, 0));
        float3 lo = min(c, min(min(n, s), min(w, e))), hi = max(c, max(max(n, s), max(w, e)));
        // held to the neighbourhood's range, so no halos
        c = clamp(c + (c * 4 - n - s - w - e) * (p0.z * 0.4), lo, hi);
    }
    if (p0.w > 0) c += (1 - saturate(c)) * saturate(glow.SampleLevel(ls, i.uv, 0).rgb * (p0.w * 1.2));
    if (p1.x == 1) {
        // green: a little less saturated, green lifted in the middle tones, red and blue pulled down; black stays black
        // LOCAL (ETM): subtler than the first version (Remastered switches this on): half the desaturation and tint
        c = lerp(c, luma(c).xxx, 0.05);
        c = pow(saturate(c), float3(1.035, 0.975, 1.04));
        c = lerp(c, c * c * (3 - 2 * c), 0.05);
    } else if (p1.x == 2) {
        c = lerp(c, c * c * (3 - 2 * c), 0.22);
        c = lerp(luma(c).xxx, c, 1.06);
    }
    return float4(saturate(c), m.a);
}
)";

// LOCAL (ETM): ambient occlusion from the reversed depth buffer (research\ssao_plan.md, research\graphics_fx.md). Written
// for this port. Works on inverse depth iz = d + p1.z (d is 1 at the near plane, 0 at the far one; for a perspective
// projection iz is linear across a flat surface), so no near plane or field of view is needed, only the far/near ratio
// in p1.z (guess). p0.xy: one texel of the target being drawn in uv (blur: its step), p0.z strength 0..1, p0.w frame
// height in pixels; p1.xy: one full size pixel in uv. t0 the scene (apply) or the occlusion (blur), t1 the occlusion
// (apply), t2 the depth.
inline constexpr const char* kAoHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D img : register(t0);
Texture2D occ : register(t1);
Texture2D<float> zb : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float iz(float2 uv) { float d = zb.SampleLevel(ps, uv, 0); return d <= 1e-6 ? 0 : d + p1.z; }

// The centre of one full size pixel under this half size one. i.uv itself lies exactly on the corner of four, where
// rounding picks a different one from row to row: the slope then read as 0 on some rows, and the floor shaded itself
// in dark level lines across the screen (seen at 3440x1440, render 150%).
float2 centre(O i) { return (floor(i.p.xy) * 2 + 0.5) * p1.xy; }

float4 ssao(O i) : SV_Target {
    float2 at = centre(i);
    float ic = iz(at);
    if (ic <= 0) return 1;                       // sky
    float2 px = p1.xy;
    float zc = 1.0 / ic;
    float ex = iz(at + float2(px.x, 0)), wx = iz(at - float2(px.x, 0));
    float ey = iz(at + float2(0, px.y)), wy = iz(at - float2(0, px.y));
    // the surface's slope in inverse depth per pixel, from the smaller step; steep or broken: flat
    float gx = abs(ex - ic) < abs(ic - wx) ? ex - ic : ic - wx;
    float gy = abs(ey - ic) < abs(ic - wy) ? ey - ic : ic - wy;
    float lim = ic * 0.05;
    gx = clamp(gx, -lim, lim);
    gy = clamp(gy, -lim, lim);
    float rpx = max(3.0, p0.w * 0.06 / (1.0 + zc * (1.0 / 90.0)));
    float n = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    float sum = 0;
    [unroll] for (int k = 0; k < 16; k++) {
        float t = (k + 0.5) / 16;
        float a = n * 6.2831853 + k * 2.39996323;
        float2 o = round(float2(cos(a), sin(a)) * (rpx * (0.15 + 0.85 * t)));  // whole pixels, as the depth is read
        float2 tap = at + o * px;
        if (any(tap != saturate(tap))) continue;  // off the picture: the edge's depth repeated, not a surface
        float s = iz(tap);
        float expect = ic + gx * o.x + gy * o.y;
        float dz = (s - expect) / ic;            // above 0: the sample is nearer than the plane through this pixel
        sum += smoothstep(0.003, 0.02, dz) * (1 - smoothstep(0.05, 0.18, dz));
    }
    float fade = 1 - smoothstep(250.0, 900.0, zc);
    float a = 1 - saturate(sum / 16 * 7.0) * 0.8 * fade;
    return float4(a, a, a, 1);
}

// 9 taps along p0.xy, the weight dropped across a depth jump
float4 aoblur(O i) : SV_Target {
    static const float w[5] = {0.2, 0.17, 0.12, 0.07, 0.03};
    float2 at = centre(i);
    float ic = iz(at);
    float sum = img.SampleLevel(ls, i.uv, 0).r * w[0], tot = w[0];
    [unroll] for (int k = 1; k < 5; k++) {
        float2 d = p0.xy * k;
        float2 u0 = i.uv + d, u1 = i.uv - d;
        float w0 = w[k] * (1 - saturate(abs(iz(at + d) - ic) / (ic * 0.04 + 1e-6)));
        float w1 = w[k] * (1 - saturate(abs(iz(at - d) - ic) / (ic * 0.04 + 1e-6)));
        sum += img.SampleLevel(ls, u0, 0).r * w0 + img.SampleLevel(ls, u1, 0).r * w1;
        tot += w0 + w1;
    }
    float a = sum / tot;
    return float4(a, a, a, 1);
}

// multiplied into the scene, less on bright pixels (lights, glow, sky)
float4 aoapply(O i) : SV_Target {
    float4 m = img.SampleLevel(ls, i.uv, 0);
    // depth-aware upsample: the four half size texels around this pixel, weighted by how near their depth is to its own
    // depth, so the occlusion of the floor does not spill onto the player's legs
    float a;
    {
        float ic = iz(i.uv), sum = 0, tot = 1e-4;
        [unroll] for (int k = 0; k < 4; k++) {
            float2 o = float2(k & 1 ? 1 : -1, k & 2 ? 1 : -1) * p0.xy;
            float w = 0.25 * (1 - saturate(abs(iz(i.uv + o) - ic) / (ic * 0.03 + 1e-6)));
            sum += occ.SampleLevel(ps, i.uv + o, 0).r * w;
            tot += w;
        }
        a = tot > 1e-3 ? sum / tot : occ.SampleLevel(ls, i.uv, 0).r;
    }
    if (p1.w > 1.5) return float4(saturate(log2(max(iz(i.uv), 1e-7) * 1e6) / 20).xxx, 1);  // ETM_AO_DEBUG=2: inverse depth, log scale (black: 0)
    if (p1.w > 0.5) return float4(a.xxx, 1);                        // ETM_AO_DEBUG=1: the occlusion alone
    float l = dot(m.rgb, float3(0.299, 0.587, 0.114));
    a = pow(a, 1.7);  // darker where there is occlusion, the slider's top end is the full effect
    float k = saturate(p0.z * 1.3) * (1 - smoothstep(0.7, 1.0, l));
    // the player stands in the middle low part of the picture (as for the motion blur): his legs and the floor at his
    // feet get little occlusion, which otherwise shows as a dark halo; p1.w is the debug mode, p0.w unused here
    k *= lerp(0.2, 1, smoothstep(1.0, 1.8, length((i.uv - float2(0.5, 0.72)) / float2(0.075, 0.30))));
    return float4(m.rgb * lerp(1, a, k), m.a);
}
)";

}  // namespace gpu
