// CameraFilters - shared HLSL sources (D3D11 and D3D12 use the same code,
// compiled as vs_4_0/ps_4_0 for D3D11 and vs_5_0/ps_5_0 for D3D12).
#include <cmath>
#include <string>

#include "filter.h"
#include "shaders_hlsl.h"

namespace cfx {
namespace shaders {

const char* kVsSrc = R"HLSL(
void VSMain(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)
{
    uv = float2((id << 1) & 2, id & 2);
    pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
}
)HLSL";

// Shared cbuffer + helpers --------------------------------------------------
const char* kPsHeader = R"HLSL(
Texture2D tColor : register(t10);
Texture3D tLut   : register(t11);
Texture2D tBloom : register(t12);
SamplerState sLinear : register(s10);

cbuffer CBFilters : register(b10)
{
    int   flags;
    float frame;
    float exposure;
    float temperature;
    float tint;
    float brightness;
    float contrast;
    float saturation;
    float gamma;
    float sharpenAmount;
    float sharpenRadius;
    float vignetteStrength;
    float vignetteRadius;
    float4 vignetteColor; // .a = precomputed exp2(TuneExposure(exposure))
    float grainAmount;
    float lutSize;
    float2 texelSize;
    float bloomThreshold;
    float bloomIntensity;
    float bloomRadius;
    float dofStrength;
    float dofFocusX;
    float dofFocusY;
    float dofFocusRadius;
    float dofBlurScale;
    float hdrPaperWhite;
    float hdrPeakNits;
    float hdrBlack;
    float hdrLocal;
    float hdrLocalRadius;
    float autoHdrStrength;
    float autoHdrTarget;
    float tempGainR;
    float lggLiftR; float lggLiftG; float lggLiftB; float gamutMap;
    float lggGammaR; float lggGammaG; float lggGammaB; float tintGainG;
    float lggGainR; float lggGainG; float lggGainB; float tempGainB;
    float levelBlack; float levelWhite; float levelMid; float curveStrength;
    float toneCurve; float clarityStrength; float clarityRadius; float debandThreshold;
    float debandRadius; float multiScaleBloom; float hudProtect; float hudMargin;
};

#define FLAG_SHARPEN   1
#define FLAG_VIGNETTE  2
#define FLAG_GRAIN     4
#define FLAG_LUT       8
#define FLAG_HDR       16
#define FLAG_BLOOM     32
#define FLAG_DOF       64
#define FLAG_PQ        128
#define FLAG_CAS       256
#define FLAG_DEBAND    512
#define FLAG_CLARITY   1024
#define FLAG_VIBRANCE  2048
#define FLAG_LGG       4096
#define FLAG_LEVELS    8192
#define FLAG_SRGB      16384
#define FLAG_SCRGB     32768
#define FLAG_AUTOHDR   65536
#define FLAG_SDR_IN_HDR 131072
#define FLAG_HUD_PROTECT 262144
#define FLAG_HUD_GRADE_EDGES 524288
#define FLAG_MERGED 1048576
#define FLAG_HUD_DEBUG 2097152
#define FLAG_HUD_HALF 4194304

// SMPTE ST 2084 (PQ). 0..1 encodes 0..10000 nits.
float3 PQToLinear(float3 p)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    float3 p2 = pow(max(p, 0.0), 1.0 / m2);
    float3 num = max(p2 - c1, 0.0);
    float3 den = max(c2 - c3 * p2, 1e-6);
    return pow(num / den, 1.0 / m1); // 1.0 = 10000 nits
}

float3 LinearToPQ(float3 L)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    float3 Lm = pow(max(L, 0.0), m1);
    float3 num = c1 + c2 * Lm;
    float3 den = 1.0 + c3 * Lm;
    return pow(max(num / den, 0.0), m2);
}

// Paper-white-relative display linear: 1.0 = paper white, >1 = HDR headroom.
float3 ToDisplayLinear(float3 pq)
{
    return PQToLinear(pq) * (10000.0 / max(hdrPaperWhite, 1.0));
}

float3 FromDisplayLinear(float3 lin)
{
    return LinearToPQ(max(lin, 0.0) * (max(hdrPaperWhite, 1.0) / 10000.0));
}

// scRGB: 1.0 = 80 nits (DXGI convention), paper-white-relative for grading.
float3 ToDisplayLinearSCRGB(float3 c)
{
    return c * (80.0 / max(hdrPaperWhite, 1.0));
}
float3 FromDisplayLinearSCRGB(float3 c)
{
    return c * (max(hdrPaperWhite, 1.0) / 80.0);
}

float3 SRGBToLinear(float3 c)
{
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(hi, lo, step(c, 0.04045));
}
float3 LinearToSRGB(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(hi, lo, step(c, 0.0031308));
}

float3 ApplyVibrance(float3 c, float amount)
{
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float sat = max(max(c.r, c.g), c.b) - min(min(c.r, c.g), c.b);
    float k = 1.0 + (amount - 1.0) * (1.0 - saturate(sat));
    return lerp(float3(l, l, l), c, k);
}

float3 ApplyLGG(float3 c)
{
    float3 lift = float3(lggLiftR, lggLiftG, lggLiftB);
    float3 gammaRgb = max(float3(lggGammaR, lggGammaG, lggGammaB), 1e-3);
    float3 gain = float3(lggGainR, lggGainG, lggGainB);
    c = c * gain + lift * (1.0 - c);
    return pow(max(c, 0.0), 1.0 / gammaRgb);
}

float3 ApplyLevels(float3 c)
{
    float b = levelBlack;
    float w = max(levelWhite, b + 1e-3);
    c = (c - b) / (w - b);
    return pow(max(c, 0.0), 1.0 / max(levelMid, 1e-3));
}

// ACES fit constants: Krzysztof Narkowicz, "ACES Filmic Tone Mapping Curve".
float3 ApplyToneCurve(float3 c)
{
    // Clamp negative out-of-gamut components before evaluating rational tone
    // curves (Reinhard divides by 0 at c == -1; ACES flips sign for c < 0).
    float3 p = max(c, 0.0);
    float3 t = p;
    if (toneCurve > 2.5)
        t = 1.0 - exp(-p);                                        // stable filmic shoulder
    else if (toneCurve > 1.5)
        t = p / (1.0 + p);                                        // Reinhard
    else if (toneCurve > 0.5) {
        const float a = 2.51, b = 0.03, cc = 2.43, d = 0.59, e = 0.14;
        t = saturate((p * (a * p + b)) / (p * (cc * p + d) + e)); // ACES fit
    }
    return lerp(c, t, saturate(curveStrength));
}

// Grading in paper-white-relative linear space (exposure in stops, gains for
// temperature/tint, multiplicative brightness).
float3 ApplyColorGradingLinear(float3 c)
{
    // Gains are precomputed on the CPU (FillCB), so no exp2 per pixel here.
    c *= vignetteColor.a;
    c *= float3(tempGainR, tintGainG, tempGainB);
    c *= (1.0 + brightness);
    c = (c - 0.5) * contrast + 0.5;
    if (flags & FLAG_VIBRANCE)
        c = ApplyVibrance(c, saturation);
    else {
        float l = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = lerp(float3(l, l, l), c, saturation);
    }
    // gamma is a uniform, so this branch is coherent and skips the pow chain
    // for the common gamma = 1 case.
    if (abs(gamma - 1.0) > 1e-4)
        c = pow(max(c, 0.0), 1.0 / max(gamma, 1e-4));
    // Leave out-of-gamut negative components intact so GamutMapLinear can
    // compress them and scRGB wide-gamut colors are not prematurely clipped.
    return c;
}

float3 DecodeToWorkLinear(float3 c)
{
    // This is used for rt1 / bloom, which are always encoded as the native
    // container format. SDR-in-HDR decoding happens only in GradeRaw(), where
    // the final pass reads the original source frame.
    if (flags & FLAG_PQ)
        return ToDisplayLinear(c);
    if (flags & FLAG_SCRGB)
        return ToDisplayLinearSCRGB(c);
    if (flags & FLAG_SRGB)
        return SRGBToLinear(c);
    return c;
}

// Soft-shoulder tone mapping: identity below `knee`, exponential roll-off
// above it, asymptotic to the display peak.
float3 ToneMapDisplayLinear(float3 L, float knee)
{
    float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
    peakRel = max(peakRel, 1.0);
    float black = saturate(hdrBlack);
    L = max(L - black, 0.0) / max(1.0 - black, 1e-3);
    float3 over = max(L - knee, 0.0);
    float range = max(peakRel - knee, 1e-3);
    float3 soft = knee + range * (1.0 - exp(-over / range));
    return L + (soft - L) * step(1e-6, over);
}

float3 ApplyColorGrading(float3 c)
{
    c *= vignetteColor.a;
    c.r += temperature * 0.08;
    c.b -= temperature * 0.08;
    c.g += tint * 0.08;
    c += brightness;
    c = (c - 0.5) * contrast + 0.5;
    if (flags & FLAG_VIBRANCE)
        c = ApplyVibrance(c, saturation);
    else {
        float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
        c = lerp(float3(luma, luma, luma), c, saturation);
    }
    if (abs(gamma - 1.0) > 1e-4)
        c = pow(max(c, 0.0), 1.0 / max(gamma, 1e-4));
    return c;
}

// Edge-preserving average: only neighbours within debandThreshold of the
// centre are averaged, so real edges survive. A 4-tap cross is enough for
// gradient banding and halves the sample count.
float3 ApplyDeband(float2 uv, float3 c)
{
    float2 o = texelSize * max(debandRadius, 1.0);
    float3 s0 = tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb;
    float3 s1 = tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb;
    float3 s2 = tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb;
    float3 s3 = tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb;
    float3 sum = 0.0;
    float wsum = 0.0;
    float3 d3 = float3(0.3333333, 0.3333333, 0.3333333);
    float w0 = dot(abs(s0 - c), d3) < debandThreshold ? 1.0 : 0.0;
    float w1 = dot(abs(s1 - c), d3) < debandThreshold ? 1.0 : 0.0;
    float w2 = dot(abs(s2 - c), d3) < debandThreshold ? 1.0 : 0.0;
    float w3 = dot(abs(s3 - c), d3) < debandThreshold ? 1.0 : 0.0;
    sum = s0 * w0 + s1 * w1 + s2 * w2 + s3 * w3;
    wsum = w0 + w1 + w2 + w3;
    return wsum > 0.0 ? lerp(c, sum / wsum, 0.5) : c;
}

float3 ApplySharpen(float2 uv, float3 c)
{
    float2 o = texelSize * max(sharpenRadius, 1.0);
    float3 blur = (tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb +
                   tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb +
                   tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb +
                   tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb) * 0.25;
    return c + (c - blur) * sharpenAmount;
}

// Simplified contrast-adaptive sharpening (cross, 5 taps), HDR-headroom safe.
// Independent CameraFilters implementation inspired by AMD FidelityFX CAS
// (MIT); no FidelityFX source code is included.
float3 ApplyCAS(float2 uv, float3 c)
{
    float2 o = texelSize * max(sharpenRadius, 1.0);
    float3 n = tColor.SampleLevel(sLinear, uv + float2(0.0, -1.0) * o, 0.0).rgb;
    float3 s = tColor.SampleLevel(sLinear, uv + float2(0.0, 1.0) * o, 0.0).rgb;
    float3 w = tColor.SampleLevel(sLinear, uv + float2(-1.0, 0.0) * o, 0.0).rgb;
    float3 e = tColor.SampleLevel(sLinear, uv + float2(1.0, 0.0) * o, 0.0).rgb;
    float3 avg = (n + s + w + e) * 0.25;
    float3 mn = min(min(n, s), min(w, e));
    float3 mx = max(max(n, s), max(w, e));
    float scale = (flags & FLAG_SCRGB) ? max(max(max(mx.r, mx.g), mx.b), 1.0) : 1.0;
    float3 mnN = mn / scale;
    float3 mxN = mx / scale;
    float3 amp = saturate(min(mnN, 1.0 - mxN) / max(mxN, 1e-4));
    float3 peak = -0.15 * amp + 0.42;
    float3 outC = c + (c - avg) * peak * sharpenAmount;
    return (flags & FLAG_HDR) ? max(outC, 0.0) : saturate(outC);
}

// Local contrast from 4 neighbour taps.
float3 ApplyClarity(float2 uv, float3 c)
{
    float2 o = texelSize * max(clarityRadius, 1.0);
    float3 avg = (tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb +
                  tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb +
                  tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb +
                  tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb) * 0.25;
    float lc = dot(c, float3(0.2126, 0.7152, 0.0722));
    float la = dot(avg, float3(0.2126, 0.7152, 0.0722));
    return c + (lc - la) * clarityStrength * 2.0;
}

float3 FinishOutput(float3 c)
{
    if (flags & FLAG_HDR)
        c = max(c, 0.0);
    else
        c = saturate(c);
    return c;
}

// --- Gamut mapping ---------------------------------------------------------
// BT.709/sRGB primaries -> BT.2020 primaries in linear light. Every row sums
// to 1, so neutral greys stay neutral. Prevents SDR content from looking
// oversaturated when it is re-encoded into an HDR10 (BT.2020) container.
float3 BT709ToBT2020(float3 c)
{
    return float3(dot(c, float3(0.6274, 0.3293, 0.0433)),
                  dot(c, float3(0.0691, 0.9195, 0.0114)),
                  dot(c, float3(0.0164, 0.0880, 0.8956)));
}

// Hue- and luminance-preserving out-of-gamut compression. Negative channels
// (the usual result of saturation/contrast) are pulled toward the pixel's
// luminance until they reach zero, so per-channel clipping no longer shifts the
// hue. amt = 0 leaves the colour untouched.
float3 GamutMapLinear(float3 c, float amt)
{
    amt = saturate(amt);
    if (amt <= 0.001)
        return c;
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float mn = min(min(c.r, c.g), c.b);
    if (mn >= 0.0)
        return c;
    float t = saturate(l / max(l - mn, 1e-6));
    float3 mapped = lerp(float3(l, l, l), c, t);
    return lerp(c, mapped, amt);
}

// --- UI/HUD protection mask ------------------------------------------------
float SampleLuma(float2 uv)
{
    return dot(tColor.SampleLevel(sLinear, uv, 0.0).rgb, float3(0.2126, 0.7152, 0.0722));
}

// Screen-space, temporal-free estimate of "this pixel is HUD/UI". Two cues:
//  * short high-contrast detail surrounded by a flatter ring (text, numbers,
//    small icons),
//  * an optional soft screen-edge band (health bars, minimap, corner HUD).
// The outer ring rejects long edges (horizon, in-world lines), and the widened
// inner taps give the mask a soft 4-6 px feather instead of a hard cut.
float HudThin(float2 uv)
{
    if ((flags & FLAG_HUD_PROTECT) == 0)
        return 0.0;

    // Half-rate mode evaluates the same pattern on a 2x texel grid, which
    // smooths single-pixel UI noise and makes the mask behave like a half-res
    // buffer without a separate target.
    float2 t = texelSize * (((flags & FLAG_HUD_HALF) != 0) ? 2.0 : 1.0);
    float c0 = SampleLuma(uv);
    float mn = c0, mx = c0;
    float v;
    if (flags & FLAG_HUD_HALF) {
        // Half-rate: four inner taps on the 2x grid (9 taps total, down from 13).
        v = SampleLuma(uv + float2( 2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2(-2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0,  2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0, -2.0) * t); mn = min(mn, v); mx = max(mx, v);
    } else {
        // Full-rate: inner detail along the axes at 2 px and 5 px.
        v = SampleLuma(uv + float2( 2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2(-2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0,  2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0, -2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 5.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2(-5.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0,  5.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + float2( 0.0, -5.0) * t); mn = min(mn, v); mx = max(mx, v);
    }

    // Outer ring at 12 px (axes only): a flat ring means a short glyph, a
    // high-contrast ring means a long edge, which the edge band handles instead.
    float o0 = SampleLuma(uv + float2( 12.0,  0.0) * t);
    float o1 = SampleLuma(uv + float2(-12.0,  0.0) * t);
    float o2 = SampleLuma(uv + float2( 0.0,  12.0) * t);
    float o3 = SampleLuma(uv + float2( 0.0, -12.0) * t);
    float outerAvg = (o0 + o1 + o2 + o3) * 0.25;
    float outerMax = max(max(o0, o1), max(o2, o3));
    float outerMin = min(min(o0, o1), min(o2, o3));
    float outerRange = outerMax - outerMin;

    float range = mx - mn;
    // Wider smoothsteps keep partial values on the feather instead of snapping.
    return smoothstep(0.03, 0.22, abs(c0 - outerAvg)) *
           smoothstep(0.05, 0.30, range) *
           (1.0 - smoothstep(0.12, 0.45, outerRange));
}

// Soft screen-edge band (health bars, minimap, corner HUD). The ramp runs over
// the whole margin so it fades into the picture instead of ending in a line.
float HudEdgeBand(float2 uv)
{
    if ((flags & FLAG_HUD_PROTECT) == 0 || hudMargin <= 0.001)
        return 0.0;
    float2 e = abs(uv - 0.5);
    return smoothstep(0.5 - hudMargin, 0.5, max(e.x, e.y));
}

// Text/icons only, for the colour grade and LUT: a wide edge band here would
// leave an ungraded frame, which is visible with a strong grade.
float HudGradeLevel(float thin)
{
    return saturate(thin * saturate(hudProtect));
}

// Text/icons + edge band, for sharpen, clarity, bloom, grain, vignette and DoF.
float HudSpatialLevel(float thin, float2 uv)
{
    return saturate(max(thin, HudEdgeBand(uv)) * saturate(hudProtect));
}
)HLSL";

// Final grade pass (full res) -----------------------------------------------
static const std::string s_psFinal = std::string(kPsHeader) + R"HLSL(
// Grade one raw (output-encoded) colour. The centre pixel and the DoF blur
// use the same function, so both take exactly the same colour path.
float3 GradeWork(float3 raw, float hud)
{
    const bool pq = (flags & FLAG_PQ) != 0;
    const bool srgb = (flags & FLAG_SRGB) != 0;
    const bool scrgb = (flags & FLAG_SCRGB) != 0;
    const bool sdrInHdr = (flags & FLAG_SDR_IN_HDR) != 0;
    const bool linearSpace = pq || srgb || scrgb;

    float3 c = raw;
    if (sdrInHdr) {
        // SDR content is BT.709; the HDR10 container is BT.2020. Convert the
        // primaries (not just the transfer function) or SDR looks oversaturated.
        c = BT709ToBT2020(SRGBToLinear(raw));
    } else if (pq)
        c = ToDisplayLinear(raw);
    else if (srgb)
        c = SRGBToLinear(raw);
    else if (scrgb)
        c = ToDisplayLinearSCRGB(raw);

    // Ungraded reference for HUD/UI pixels (still in the correct primaries).
    float3 base = c;

    if (flags & FLAG_LGG)
        c = ApplyLGG(c);
    if (flags & FLAG_LEVELS)
        c = ApplyLevels(c);

    c = linearSpace ? ApplyColorGradingLinear(c) : ApplyColorGrading(c);
    if (linearSpace)
        c = GamutMapLinear(c, gamutMap);
    if (toneCurve > 0.5)
        c = ApplyToneCurve(c);

    // Keep HUD/UI out of the grade (and out of the gamut compression).
    c = lerp(c, base, saturate(hud));
    return c; // linear for HDR/sRGB, encoded for plain UNORM SDR
}

// Encode a work colour back into the container (two-pass final -> rt1).
float3 EncodeWork(float3 c)
{
    if (flags & FLAG_SDR_IN_HDR)
        return (flags & FLAG_PQ) ? FromDisplayLinear(c) : FromDisplayLinearSCRGB(c);
    if (flags & FLAG_PQ)
        return FromDisplayLinear(c);
    if (flags & FLAG_SRGB)
        return LinearToSRGB(max(c, 0.0));
    if (flags & FLAG_SCRGB)
        return FromDisplayLinearSCRGB(c);
    return c;
}

float3 GradeRaw(float3 raw, float hud)
{
    return EncodeWork(GradeWork(raw, hud));
}

// Screen-space DoF: average the 24 raw taps first and run the colour pipeline
// once. Uses true golden-angle spiral and aspect-corrected circular bokeh.
float3 ApplyDoF(float2 uv, float3 rawCenter, float hudGrade, float hudSpatial)
{
    float aspect = texelSize.y > 0.0 ? (texelSize.y / max(texelSize.x, 1e-6)) : 1.0;
    float2 delta = uv - float2(dofFocusX, dofFocusY);
    delta.x *= aspect;
    float d = length(delta);
    float f = smoothstep(dofFocusRadius, dofFocusRadius * 2.0, d) * dofStrength;
    if (f <= 0.001)
        return GradeWork(rawCenter, hudGrade);

    float3 acc = rawCenter;
    float r = f * dofBlurScale * 0.012;
    [unroll]
    for (int i = 0; i < 6; ++i)
    {
        float a = float(i) * 2.39996323; // golden angle (~137.5 deg)
        float w = 1.0 + 0.5 * float(i & 1);
        float2 off = float2(cos(a) / aspect, sin(a)) * r * w;
        acc += tColor.SampleLevel(sLinear, uv + off, 0.0).rgb;
        acc += tColor.SampleLevel(sLinear, uv - off * 0.7, 0.0).rgb;
    }
    // HUD/UI stays sharp: blend back to the centre sample before grading.
    float3 avg = lerp(acc / 13.0, rawCenter, saturate(hudSpatial));
    return GradeWork(avg, hudGrade);
}

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float3 raw = tColor.SampleLevel(sLinear, uv, 0.0).rgb;
    float thin = HudThin(uv);
    float hudSpatial = HudSpatialLevel(thin, uv);
    float hudGrade = (flags & FLAG_HUD_GRADE_EDGES) ? hudSpatial : HudGradeLevel(thin);

    // Debug view: red = text/icon mask, green = spatial mask, blue = edge band.
    if (flags & FLAG_HUD_DEBUG)
    {
        float edge = HudEdgeBand(uv);
        float spatial = saturate(max(thin, edge));
        float3 dbg = float3(thin, spatial, edge);
        return float4(FinishOutput(EncodeWork(dbg)), 1.0);
    }

    if (flags & FLAG_DEBAND)
        raw = ApplyDeband(uv, raw);

    // Single-pass display path: sharpen/clarity run on the raw frame (the
    // composite is skipped), then grade + tone map + encode below.
    if (flags & FLAG_MERGED)
    {
        float3 rawOrig = raw;
        if (flags & FLAG_CAS)
            raw = ApplyCAS(uv, raw);
        else if (flags & FLAG_SHARPEN)
            raw = ApplySharpen(uv, raw);
        if (flags & FLAG_CLARITY)
            raw = ApplyClarity(uv, raw);
        raw = lerp(rawOrig, raw, 1.0 - hudSpatial);
    }

    float3 work = (flags & FLAG_DOF) ? ApplyDoF(uv, raw, hudGrade, hudSpatial) : GradeWork(raw, hudGrade);

    float3 c;
    if (flags & FLAG_MERGED)
    {
        c = work;
        if (flags & FLAG_HDR)
        {
            float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
            peakRel = max(peakRel, 1.0);
            float knee = peakRel * 0.85;
            // Native HDR: a higher paper white brightens the image. SDR-in-HDR
            // already maps SDR white to paper white in FromDisplayLinear, so it
            // needs no extra compensation.
            if ((flags & FLAG_SDR_IN_HDR) == 0)
                c *= pow(max(hdrPaperWhite, 1.0) / 203.0, 0.5);
            c = ToneMapDisplayLinear(c, knee);
            c = (flags & FLAG_PQ) ? FromDisplayLinear(c) : FromDisplayLinearSCRGB(c);
        }
        else if (flags & FLAG_SRGB)
        {
            c = LinearToSRGB(max(c, 0.0));
        }
    }
    else
    {
        c = EncodeWork(work);
    }

    if (flags & FLAG_LUT)
    {
        float3 beforeLut = c;
        // On scRGB (linear nits/80), shape through PQ so highlights > 80 nits
        // are not clipped to 1.0 when sampling the [0, 1] 3D LUT.
        const bool scrgbLut = (flags & FLAG_SCRGB) != 0;
        float3 lc = scrgbLut ? FromDisplayLinear(ToDisplayLinearSCRGB(c)) : c;
        lc = clamp(lc, 0.0, 1.0);
        float3 uvw = lc * ((lutSize - 1.0) / lutSize) + (0.5 / lutSize);
        c = tLut.SampleLevel(sLinear, uvw, 0.0).rgb;
        if (scrgbLut)
            c = FromDisplayLinearSCRGB(ToDisplayLinear(c));
        c = lerp(c, beforeLut, hudGrade);
    }

    if (flags & FLAG_VIGNETTE)
    {
        float d = distance(uv, float2(0.5, 0.5));
        float f = smoothstep(vignetteRadius * 0.25, vignetteRadius, d) * vignetteStrength;
        f *= (1.0 - hudSpatial);
        c = lerp(c, vignetteColor.rgb, saturate(f));
    }

    // Grain lives here now, so the composite pass does not need the expensive
    // HUD mask (it only uses the cheap edge band there).
    if (flags & FLAG_GRAIN)
    {
        float2 p = pos.xy + float2(5.588238, 5.588238) * fmod(frame, 64.0);
        float n = frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
        c += (n - 0.5) * grainAmount * (1.0 - hudSpatial);
    }

    return float4(FinishOutput(c), 1.0);
}
)HLSL";
const char* kPsFinal = s_psFinal.c_str();

// Bloom brightpass (writes half-res RT) --------------------------------------
static const std::string s_psBright = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    const bool pq = (flags & FLAG_PQ) != 0;
    const bool srgb = (flags & FLAG_SRGB) != 0;
    const bool scrgb = (flags & FLAG_SCRGB) != 0;
    // rt1 is already graded (and output-encoded by the final pass). Decode it to
    // paper-white linear, threshold, and re-encode. Grading it a second time
    // here used to double-apply exposure/saturation to the bloom source.
    float3 c = DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv, 0.0).rgb);

    float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    float w = saturate((luma - bloomThreshold) / max(bloomThreshold, 1e-4));
    c *= w;
    if (pq)
        c = FromDisplayLinear(c);
    else if (srgb)
        c = LinearToSRGB(max(c, 0.0));
    else if (scrgb)
        c = FromDisplayLinearSCRGB(c);
    return float4(FinishOutput(c), 1.0);
}
)HLSL";
const char* kPsBright = s_psBright.c_str();

// Separable gaussian blur (half-res, 9 taps) ----------------------------------
static const std::string s_psBlurH = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    const float weights[5] = { 0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216 };
    float3 c = tColor.SampleLevel(sLinear, uv, 0.0).rgb * weights[0];
    [unroll]
    for (int i = 1; i < 5; ++i)
    {
        float2 off = float2(texelSize.x * float(i) * bloomRadius, 0.0);
        c += tColor.SampleLevel(sLinear, uv + off, 0.0).rgb * weights[i];
        c += tColor.SampleLevel(sLinear, uv - off, 0.0).rgb * weights[i];
    }
    return float4(c, 1.0);
}
)HLSL";
const char* kPsBlurH = s_psBlurH.c_str();

static const std::string s_psBlurV = std::string(kPsHeader) + R"HLSL(
float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    const float weights[5] = { 0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216 };
    float3 c = tColor.SampleLevel(sLinear, uv, 0.0).rgb * weights[0];
    [unroll]
    for (int i = 1; i < 5; ++i)
    {
        float2 off = float2(0.0, texelSize.y * float(i) * bloomRadius);
        c += tColor.SampleLevel(sLinear, uv + off, 0.0).rgb * weights[i];
        c += tColor.SampleLevel(sLinear, uv - off, 0.0).rgb * weights[i];
    }
    return float4(c, 1.0);
}
)HLSL";
const char* kPsBlurV = s_psBlurV.c_str();

// Final composite (graded full-res + bloom + grain, writes the back buffer) ---
static const std::string s_psComposite = std::string(kPsHeader) + R"HLSL(
float3 SampleBloomWorkLinear(float2 uv)
{
    // Blend the encoded taps first and decode once: 1 PQ decode instead of 5.
    float3 e0 = tBloom.SampleLevel(sLinear, uv, 0.0).rgb;
    if (multiScaleBloom > 0.5)
    {
        float2 o = texelSize * 6.0;
        float3 ex1 = tBloom.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb;
        float3 ex2 = tBloom.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb;
        float3 ey1 = tBloom.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb;
        float3 ey2 = tBloom.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb;
        return DecodeToWorkLinear(e0 * 0.4 + (ex1 + ex2 + ey1 + ey2) * 0.15);
    }
    return DecodeToWorkLinear(e0);
}

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    // The final pass already produced the debug mask; only blit it through.
    if (flags & FLAG_HUD_DEBUG)
        return float4(tColor.SampleLevel(sLinear, uv, 0.0).rgb, 1.0);

    const bool pq = (flags & FLAG_PQ) != 0;
    const bool srgb = (flags & FLAG_SRGB) != 0;
    const bool scrgb = (flags & FLAG_SCRGB) != 0;

    float3 raw = tColor.SampleLevel(sLinear, uv, 0.0).rgb;
    // The thin HUD mask is computed once in the final pass; this pass only needs
    // the cheap edge band, so it adds no texture taps.
    float hudSpatial = saturate(HudEdgeBand(uv) * saturate(hudProtect));
    float hudGrade = hudSpatial;
    float3 sharpened = raw;
    if (flags & FLAG_CAS)
        sharpened = ApplyCAS(uv, sharpened);
    else if (flags & FLAG_SHARPEN)
        sharpened = ApplySharpen(uv, sharpened);
    if (flags & FLAG_CLARITY)
        sharpened = ApplyClarity(uv, sharpened);
    // Keep HUD/UI crisp: no sharpening halos on text, icons or the edge band.
    raw = lerp(raw, sharpened, 1.0 - hudSpatial);

    float3 c = DecodeToWorkLinear(raw);

    if (pq || scrgb)
    {
        float peakRel = max(hdrPeakNits, hdrPaperWhite) / max(hdrPaperWhite, 1.0);
        float knee = peakRel * 0.85;
        const bool autoHdr = (flags & FLAG_AUTOHDR) != 0;
        float avg = 0.0;
        if (autoHdr || hdrLocal > 0.001)
        {
            // AutoHDR uses a wider 9-tap local average so it adapts to the
            // local scene instead of a single pixel. Pure Local tone map keeps
            // its own radius.
            float radius = autoHdr ? max(hdrLocalRadius, 24.0) : hdrLocalRadius;
            float2 o = texelSize * max(radius, 1.0);
            const float3 lumaW = float3(0.2126, 0.7152, 0.0722);
            // 5-tap cross: enough for a local average at a 24 px radius and much
            // cheaper than decoding 9 PQ taps.
            float sum = dot(c, lumaW);
            sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv + float2(o.x, 0.0), 0.0).rgb), lumaW);
            sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv - float2(o.x, 0.0), 0.0).rgb), lumaW);
            sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv + float2(0.0, o.y), 0.0).rgb), lumaW);
            sum += dot(DecodeToWorkLinear(tColor.SampleLevel(sLinear, uv - float2(0.0, o.y), 0.0).rgb), lumaW);
            avg = sum / 5.0;
        }

        if (autoHdr)
        {
            float strength = saturate(autoHdrStrength);
            float target = clamp(autoHdrTarget, 0.10, 0.30);
            // Lift dark/mid content toward the paper-white-relative target.
            // Never darken already-bright HDR: gain is clamped to >= 1.
            float gain = clamp(target / max(avg, 1e-4), 1.0, 1.6);
            // Protect highlights and pure black: lift falls off for bright
            // pixels, and an all-black local patch stays black.
            float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
            float highlightGuard = 1.0 - smoothstep(0.6, 1.2, luma) * 0.5;
            float blackGuard = smoothstep(0.0, 0.01, avg);
            gain = 1.0 + (gain - 1.0) * highlightGuard * blackGuard;
            c *= lerp(1.0, gain, strength * (1.0 - hudGrade));
            // Slightly earlier shoulder so the added brightness stays in range.
            knee = lerp(knee, peakRel * 0.75, strength * 0.25);
        }

        if (hdrLocal > 0.001)
            knee = lerp(peakRel * 0.85, peakRel * 0.55, saturate(avg / max(peakRel, 1e-3)) * hdrLocal);

        // Native HDR: a higher paper white brightens the image (203 = neutral).
        // SDR-in-HDR already maps SDR white to paper white in FromDisplayLinear,
        // so it needs no extra compensation.
        if ((flags & FLAG_SDR_IN_HDR) == 0)
            c *= pow(max(hdrPaperWhite, 1.0) / 203.0, 0.5);

        if (flags & FLAG_BLOOM)
            c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);

        c = ToneMapDisplayLinear(c, knee);
        c = pq ? FromDisplayLinear(c) : FromDisplayLinearSCRGB(c);
    }
    else if (srgb)
    {
        if (flags & FLAG_BLOOM)
            c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);
        c = LinearToSRGB(max(c, 0.0));
    }
    else if (flags & FLAG_BLOOM)
    {
        c += SampleBloomWorkLinear(uv) * bloomIntensity * (1.0 - hudSpatial);
    }

    return float4(FinishOutput(c), 1.0);
}
)HLSL";
const char* kPsComposite = s_psComposite.c_str();

void FillCB(CB& cb, const Settings& s, uint32_t frame, uint32_t width, uint32_t height,
            int lutSize, float peakNits, const CBFormatFlags& fmtFlags)
{
    cb = {};
    cb.flags = 0;
    if (s.sharpenAmount > 0.001f)
        cb.flags |= FLAG_SHARPEN;
    if (s.vignetteStrength > 0.001f)
        cb.flags |= FLAG_VIGNETTE;
    if (s.grainAmount > 0.001f)
        cb.flags |= FLAG_GRAIN;
    if (s.dofEnabled && s.dofStrength > 0.001f)
        cb.flags |= FLAG_DOF;
    if (lutSize > 0)
        cb.flags |= FLAG_LUT;
    if (s.bloomEnabled && s.bloomIntensity > 0.001f)
        cb.flags |= FLAG_BLOOM;
    const int hdrMode = (s.hdrMode >= 0 && s.hdrMode <= 3) ? s.hdrMode : 0;
    const bool isPq = fmtFlags.isPq;
    const bool isScRgb = fmtFlags.isScRgb;
    if (hdrMode == 3) {
        // SDR mode: treat the frame as sRGB SDR. On an HDR10/scRGB container,
        // decode sRGB and re-encode into that container.
        if (isPq)
            cb.flags |= FLAG_HDR | FLAG_PQ | FLAG_SDR_IN_HDR;
        else if (isScRgb)
            cb.flags |= FLAG_HDR | FLAG_SCRGB | FLAG_SDR_IN_HDR;
        else if (fmtFlags.isSrgbUnorm && s.srgbInput)
            cb.flags |= FLAG_SRGB;
    } else {
        // Auto / HDR10 PQ / AutoHDR all use the native HDR format when
        // available; AutoHDR additionally enables the local adaptive path.
        if (isPq)
            cb.flags |= FLAG_HDR | FLAG_PQ;
        else if (isScRgb)
            cb.flags |= FLAG_HDR | FLAG_SCRGB;
        else if (fmtFlags.isSrgbUnorm && s.srgbInput)
            cb.flags |= FLAG_SRGB;
        if (hdrMode == 2 && (isPq || isScRgb) && s.autoHdrStrength > 0.001f)
            cb.flags |= FLAG_AUTOHDR;
    }
    if (s.casEnabled && s.sharpenAmount > 0.001f)
        cb.flags |= FLAG_CAS;
    if (s.debandEnabled)
        cb.flags |= FLAG_DEBAND;
    if (s.clarity > 0.001f)
        cb.flags |= FLAG_CLARITY;
    if (s.vibranceMode)
        cb.flags |= FLAG_VIBRANCE;
    if (s.advancedColor)
        cb.flags |= FLAG_LGG | FLAG_LEVELS;
    const bool anyGrade = s.exposure != 0.0f || s.temperature != 0.0f || s.tint != 0.0f ||
                          s.brightness != 0.0f || s.contrast != 1.0f || s.saturation != 1.0f ||
                          s.gamma != 1.0f || s.advancedColor || lutSize > 0 || s.toneCurve != 0;
    const bool anySpatial = s.sharpenAmount > 0.001f || s.clarity > 0.001f ||
                            s.grainAmount > 0.001f || s.vignetteStrength > 0.001f ||
                            (s.bloomEnabled && s.bloomIntensity > 0.001f) ||
                            (s.dofEnabled && s.dofStrength > 0.001f) ||
                            s.debandEnabled || hdrMode == 2;
    if ((s.hudProtectEnabled && s.hudProtect > 0.001f && (anyGrade || anySpatial)) || s.hudDebug) {
        cb.flags |= FLAG_HUD_PROTECT;
        if (s.hudDebug)
            cb.flags |= FLAG_HUD_DEBUG;
        if (s.hudHalfRes)
            cb.flags |= FLAG_HUD_HALF;
        if (s.hudGradeEdges && s.hudMargin > 0.001f)
            cb.flags |= FLAG_HUD_GRADE_EDGES;
    }
    // Single-pass display path. Bloom needs the graded half-res source, and
    // AutoHDR/local tone map analyse the graded image, so those keep the
    // two-pass pipeline. LUTs are applied by the final shader itself, so they
    // no longer force a second pass.
    if (fmtFlags.allowMerged && !(cb.flags & FLAG_BLOOM) &&
        !(cb.flags & FLAG_AUTOHDR) && s.hdrLocal <= 0.001f)
        cb.flags |= FLAG_MERGED;

    cb.frame = static_cast<float>(frame & 0xFFFFFFu);
    cb.exposure = TuneExposure(s.exposure);
    cb.temperature = s.temperature;
    cb.tint = s.tint;
    cb.brightness = TuneBrightness(s.brightness);
    cb.contrast = TuneContrast(s.contrast);
    cb.saturation = TuneSaturation(s.saturation);
    cb.gamma = s.gamma;
    cb.sharpenAmount = s.sharpenAmount;
    cb.sharpenRadius = s.sharpenRadius;
    cb.vignetteStrength = s.vignetteStrength;
    cb.vignetteRadius = s.vignetteRadius;
    cb.vcR = s.vignetteColor[0];
    cb.vcG = s.vignetteColor[1];
    cb.vcB = s.vignetteColor[2];
    // White-balance/exposure gains: 4 exp2 calls saved per pixel.
    cb.exposureGain = exp2f(TuneExposure(s.exposure));
    cb.tempGainR = exp2f(s.temperature * 0.15f);
    cb.tintGainG = exp2f(s.tint * 0.10f);
    cb.tempGainB = exp2f(-s.temperature * 0.15f);
    cb.grainAmount = s.grainAmount;
    cb.lutSize = static_cast<float>(lutSize > 0 ? lutSize : 1);
    cb.tsX = width > 0 ? 1.0f / static_cast<float>(width) : 0.0f;
    cb.tsY = height > 0 ? 1.0f / static_cast<float>(height) : 0.0f;
    cb.bloomThreshold = s.bloomThreshold;
    cb.bloomIntensity = s.bloomIntensity;
    cb.bloomRadius = s.bloomRadius;
    cb.dofStrength = s.dofStrength;
    cb.dofFocusX = s.dofFocusX;
    cb.dofFocusY = s.dofFocusY;
    cb.dofFocusRadius = s.dofFocusRadius;
    cb.dofBlurScale = s.dofBlurScale;
    cb.hdrPaperWhite = s.hdrPaperWhite;
    // A manual peak applies immediately (the renderer only queries the display
    // peak for the 0 = auto case). Never hand the shader a degenerate peak: 0
    // would make peakRel == 1 and clip HDR highlights; failed display queries
    // fall back to 1000 nits.
    const float effectivePeak = s.hdrPeakNits > 0.0f ? s.hdrPeakNits : peakNits;
    cb.hdrPeakNits = effectivePeak >= 100.0f ? effectivePeak : 1000.0f;
    cb.hdrBlack = TuneHdrBlack(s.hdrBlack);
    cb.hdrLocal = s.hdrLocal;
    cb.hdrLocalRadius = s.hdrLocalRadius;
    cb.autoHdrStrength = s.autoHdrStrength;
    cb.autoHdrTarget = s.autoHdrTarget;
    cb.gamutMap = s.gamutMap;
    cb.lggLiftR = s.lggLift[0];
    cb.lggLiftG = s.lggLift[1];
    cb.lggLiftB = s.lggLift[2];
    cb.lggGammaR = TuneLggGamma(s.lggGamma[0]);
    cb.lggGammaG = TuneLggGamma(s.lggGamma[1]);
    cb.lggGammaB = TuneLggGamma(s.lggGamma[2]);
    cb.lggGainR = s.lggGain[0];
    cb.lggGainG = s.lggGain[1];
    cb.lggGainB = s.lggGain[2];

    cb.levelBlack = s.levelBlack;
    cb.levelWhite = s.levelWhite;
    cb.levelMid = s.levelMid;
    cb.curveStrength = s.curveStrength;
    cb.toneCurve = static_cast<float>(s.toneCurve);
    cb.clarityStrength = s.clarity;
    cb.clarityRadius = s.clarityRadius;
    cb.debandThreshold = s.debandThreshold;
    cb.debandRadius = s.debandRadius;
    cb.multiScaleBloom = s.multiScaleBloom ? 1.0f : 0.0f;
    cb.hudProtect = s.hudProtectEnabled ? s.hudProtect : 0.0f;
    cb.hudMargin = s.hudMargin;
}

} // namespace shaders
} // namespace cfx
