// Shared uniform block + samplers for the Vulkan filter shaders.
// std140 layout mirrors shaders_hlsl.h CB exactly (16 rows = 256 bytes).
layout(binding = 0, std140) uniform CBFilters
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
    vec4  vignetteColor;
    float grainAmount;
    float lutSize;
    vec2  texelSize;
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
} ubo;

layout(binding = 1) uniform sampler2D tColor;
layout(binding = 2) uniform sampler3D tLut;
layout(binding = 3) uniform sampler2D tBloom;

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
vec3 PQToLinear(vec3 p)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    vec3 p2 = pow(max(p, vec3(0.0)), vec3(1.0 / m2));
    vec3 num = max(p2 - c1, vec3(0.0));
    vec3 den = max(vec3(c2) - vec3(c3) * p2, vec3(1e-6));
    return pow(num / den, vec3(1.0 / m1));
}

vec3 LinearToPQ(vec3 L)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    vec3 Lm = pow(max(L, vec3(0.0)), vec3(m1));
    vec3 num = vec3(c1) + vec3(c2) * Lm;
    vec3 den = vec3(1.0) + vec3(c3) * Lm;
    return pow(max(num / den, vec3(0.0)), vec3(m2));
}

vec3 ToDisplayLinear(vec3 pq)
{
    return PQToLinear(pq) * (10000.0 / max(ubo.hdrPaperWhite, 1.0));
}
vec3 FromDisplayLinear(vec3 lin)
{
    return LinearToPQ(max(lin, vec3(0.0)) * (max(ubo.hdrPaperWhite, 1.0) / 10000.0));
}
vec3 ToDisplayLinearSCRGB(vec3 c)
{
    return c * (80.0 / max(ubo.hdrPaperWhite, 1.0));
}
vec3 FromDisplayLinearSCRGB(vec3 c)
{
    return c * (max(ubo.hdrPaperWhite, 1.0) / 80.0);
}

vec3 SRGBToLinear(vec3 c)
{
    vec3 lo = c / 12.92;
    vec3 hi = pow(max((c + 0.055) / 1.055, vec3(0.0)), vec3(2.4));
    return mix(hi, lo, step(c, vec3(0.04045)));
}
vec3 LinearToSRGB(vec3 c)
{
    vec3 lo = c * 12.92;
    vec3 hi = vec3(1.055) * pow(max(c, vec3(0.0)), vec3(1.0 / 2.4)) - vec3(0.055);
    return mix(hi, lo, step(c, vec3(0.0031308)));
}

vec3 ApplyVibrance(vec3 c, float amount)
{
    float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
    float sat = max(max(c.r, c.g), c.b) - min(min(c.r, c.g), c.b);
    float k = 1.0 + (amount - 1.0) * (1.0 - clamp(sat, 0.0, 1.0));
    return mix(vec3(l), c, k);
}

vec3 ApplyLGG(vec3 c)
{
    vec3 lift = vec3(ubo.lggLiftR, ubo.lggLiftG, ubo.lggLiftB);
    vec3 gammaRgb = max(vec3(ubo.lggGammaR, ubo.lggGammaG, ubo.lggGammaB), vec3(1e-3));
    vec3 gain = vec3(ubo.lggGainR, ubo.lggGainG, ubo.lggGainB);
    c = c * gain + lift * (vec3(1.0) - c);
    return pow(max(c, vec3(0.0)), vec3(1.0) / gammaRgb);
}

vec3 ApplyLevels(vec3 c)
{
    float b = ubo.levelBlack;
    float w = max(ubo.levelWhite, b + 1e-3);
    c = (c - b) / (w - b);
    return pow(max(c, vec3(0.0)), vec3(1.0 / max(ubo.levelMid, 1e-3)));
}

// ACES fit constants: Krzysztof Narkowicz, "ACES Filmic Tone Mapping Curve".
vec3 ApplyToneCurve(vec3 c)
{
    // Clamp negative out-of-gamut components before evaluating rational tone
    // curves (Reinhard divides by 0 at c == -1; ACES flips sign for c < 0).
    vec3 p = max(c, vec3(0.0));
    vec3 t = p;
    if (ubo.toneCurve > 2.5)
        t = vec3(1.0) - exp(-p);
    else if (ubo.toneCurve > 1.5)
        t = p / (vec3(1.0) + p);
    else if (ubo.toneCurve > 0.5)
    {
        const float a = 2.51, b = 0.03, cc = 2.43, d = 0.59, e = 0.14;
        t = clamp((p * (a * p + b)) / (p * (cc * p + d) + e), 0.0, 1.0);
    }
    return mix(c, t, clamp(ubo.curveStrength, 0.0, 1.0));
}

vec3 ApplyColorGradingLinear(vec3 c)
{
    // Gains are precomputed on the CPU (FillCB), so no exp2 per pixel here.
    c *= ubo.vignetteColor.a;
    c *= vec3(ubo.tempGainR, ubo.tintGainG, ubo.tempGainB);
    c *= (1.0 + ubo.brightness);
    c = (c - 0.5) * ubo.contrast + 0.5;
    if ((ubo.flags & FLAG_VIBRANCE) != 0)
        c = ApplyVibrance(c, ubo.saturation);
    else
    {
        float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
        c = mix(vec3(l), c, ubo.saturation);
    }
    if (abs(ubo.gamma - 1.0) > 1e-4)
        c = pow(max(c, vec3(0.0)), vec3(1.0 / max(ubo.gamma, 1e-4)));
    // Leave out-of-gamut negative components intact for GamutMapLinear / scRGB.
    return c;
}

vec3 DecodeToWorkLinear(vec3 c)
{
    // Used for rt1 / bloom, which are always encoded as the native container
    // format. SDR-in-HDR decoding happens only in GradeRaw().
    if ((ubo.flags & FLAG_PQ) != 0)
        return ToDisplayLinear(c);
    if ((ubo.flags & FLAG_SCRGB) != 0)
        return ToDisplayLinearSCRGB(c);
    if ((ubo.flags & FLAG_SRGB) != 0)
        return SRGBToLinear(c);
    return c;
}

vec3 ToneMapDisplayLinear(vec3 L, float knee)
{
    float peakRel = max(ubo.hdrPeakNits, ubo.hdrPaperWhite) / max(ubo.hdrPaperWhite, 1.0);
    peakRel = max(peakRel, 1.0);
    float black = clamp(ubo.hdrBlack, 0.0, 1.0);
    L = max(L - vec3(black), vec3(0.0)) / max(1.0 - black, 1e-3);
    vec3 over = max(L - vec3(knee), vec3(0.0));
    float range = max(peakRel - knee, 1e-3);
    vec3 soft = vec3(knee) + vec3(range) * (vec3(1.0) - exp(-over / range));
    return mix(L, soft, step(vec3(1e-6), over));
}

vec3 ApplyColorGrading(vec3 c)
{
    c *= ubo.vignetteColor.a;
    c.r += ubo.temperature * 0.08;
    c.b -= ubo.temperature * 0.08;
    c.g += ubo.tint * 0.08;
    c += ubo.brightness;
    c = (c - 0.5) * ubo.contrast + 0.5;
    if ((ubo.flags & FLAG_VIBRANCE) != 0)
        c = ApplyVibrance(c, ubo.saturation);
    else
    {
        float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
        c = mix(vec3(luma), c, ubo.saturation);
    }
    if (abs(ubo.gamma - 1.0) > 1e-4)
        c = pow(max(c, vec3(0.0)), vec3(1.0 / max(ubo.gamma, 1e-4)));
    return c;
}

vec3 ApplyDeband(vec2 uv, vec3 c)
{
    vec2 o = ubo.texelSize * max(ubo.debandRadius, 1.0);
    vec3 s0 = textureLod(tColor, uv + vec2(o.x, 0.0), 0.0).rgb;
    vec3 s1 = textureLod(tColor, uv - vec2(o.x, 0.0), 0.0).rgb;
    vec3 s2 = textureLod(tColor, uv + vec2(0.0, o.y), 0.0).rgb;
    vec3 s3 = textureLod(tColor, uv - vec2(0.0, o.y), 0.0).rgb;
    vec3 d3 = vec3(0.3333333);
    float w0 = dot(abs(s0 - c), d3) < ubo.debandThreshold ? 1.0 : 0.0;
    float w1 = dot(abs(s1 - c), d3) < ubo.debandThreshold ? 1.0 : 0.0;
    float w2 = dot(abs(s2 - c), d3) < ubo.debandThreshold ? 1.0 : 0.0;
    float w3 = dot(abs(s3 - c), d3) < ubo.debandThreshold ? 1.0 : 0.0;
    vec3 sum = s0 * w0 + s1 * w1 + s2 * w2 + s3 * w3;
    float wsum = w0 + w1 + w2 + w3;
    return wsum > 0.0 ? mix(c, sum / wsum, 0.5) : c;
}

vec3 ApplySharpen(vec2 uv, vec3 c)
{
    vec2 o = ubo.texelSize * max(ubo.sharpenRadius, 1.0);
    vec3 blur = (textureLod(tColor, uv + vec2(o.x, 0.0), 0.0).rgb +
                 textureLod(tColor, uv - vec2(o.x, 0.0), 0.0).rgb +
                 textureLod(tColor, uv + vec2(0.0, o.y), 0.0).rgb +
                 textureLod(tColor, uv - vec2(0.0, o.y), 0.0).rgb) * 0.25;
    return c + (c - blur) * ubo.sharpenAmount;
}

// Independent CameraFilters implementation inspired by AMD FidelityFX CAS
// (MIT); no FidelityFX source code is included.
vec3 ApplyCAS(vec2 uv, vec3 c)
{
    vec2 o = ubo.texelSize * max(ubo.sharpenRadius, 1.0);
    vec3 n = textureLod(tColor, uv + vec2(0.0, -1.0) * o, 0.0).rgb;
    vec3 s = textureLod(tColor, uv + vec2(0.0, 1.0) * o, 0.0).rgb;
    vec3 w = textureLod(tColor, uv + vec2(-1.0, 0.0) * o, 0.0).rgb;
    vec3 e = textureLod(tColor, uv + vec2(1.0, 0.0) * o, 0.0).rgb;
    vec3 avg = (n + s + w + e) * 0.25;
    vec3 mn = min(min(n, s), min(w, e));
    vec3 mx = max(max(n, s), max(w, e));
    float scale = ((ubo.flags & FLAG_SCRGB) != 0) ? max(max(max(mx.r, mx.g), mx.b), 1.0) : 1.0;
    vec3 mnN = mn / scale;
    vec3 mxN = mx / scale;
    vec3 amp = clamp(min(mnN, vec3(1.0) - mxN) / max(mxN, vec3(1e-4)), 0.0, 1.0);
    vec3 peak = -0.15 * amp + 0.42;
    vec3 outC = c + (c - avg) * peak * ubo.sharpenAmount;
    return ((ubo.flags & FLAG_HDR) != 0) ? max(outC, vec3(0.0)) : clamp(outC, 0.0, 1.0);
}

vec3 ApplyClarity(vec2 uv, vec3 c)
{
    vec2 o = ubo.texelSize * max(ubo.clarityRadius, 1.0);
    vec3 avg = (textureLod(tColor, uv + vec2(o.x, 0.0), 0.0).rgb +
                textureLod(tColor, uv - vec2(o.x, 0.0), 0.0).rgb +
                textureLod(tColor, uv + vec2(0.0, o.y), 0.0).rgb +
                textureLod(tColor, uv - vec2(0.0, o.y), 0.0).rgb) * 0.25;
    float lc = dot(c, vec3(0.2126, 0.7152, 0.0722));
    float la = dot(avg, vec3(0.2126, 0.7152, 0.0722));
    return c + (lc - la) * ubo.clarityStrength * 2.0;
}

vec3 FinishOutput(vec3 c)
{
    if ((ubo.flags & FLAG_HDR) != 0)
        c = max(c, vec3(0.0));
    else
        c = clamp(c, 0.0, 1.0);
    return c;
}

// --- Gamut mapping ---------------------------------------------------------
// BT.709/sRGB primaries -> BT.2020 primaries in linear light. Every row sums
// to 1, so neutral greys stay neutral. Prevents SDR content from looking
// oversaturated when it is re-encoded into an HDR10 (BT.2020) container.
vec3 BT709ToBT2020(vec3 c)
{
    return vec3(dot(c, vec3(0.6274, 0.3293, 0.0433)),
                dot(c, vec3(0.0691, 0.9195, 0.0114)),
                dot(c, vec3(0.0164, 0.0880, 0.8956)));
}

// Hue- and luminance-preserving out-of-gamut compression. Negative channels
// (the usual result of saturation/contrast) are pulled toward the pixel's
// luminance until they reach zero, so per-channel clipping no longer shifts the
// hue. amt = 0 leaves the colour untouched.
vec3 GamutMapLinear(vec3 c, float amt)
{
    amt = clamp(amt, 0.0, 1.0);
    if (amt <= 0.001)
        return c;
    float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
    float mn = min(min(c.r, c.g), c.b);
    if (mn >= 0.0)
        return c;
    float t = clamp(l / max(l - mn, 1e-6), 0.0, 1.0);
    vec3 mapped = mix(vec3(l), c, t);
    return mix(c, mapped, amt);
}

// --- UI/HUD protection mask ------------------------------------------------
float SampleLuma(vec2 uv)
{
    return dot(textureLod(tColor, uv, 0.0).rgb, vec3(0.2126, 0.7152, 0.0722));
}

// Short high-contrast detail surrounded by a flatter ring: text, numbers and
// small icons. The outer ring rejects long edges, and the wider inner taps give
// the mask a soft feather. Returns 0..1 before the strength slider.
float HudThin(vec2 uv)
{
    if ((ubo.flags & FLAG_HUD_PROTECT) == 0)
        return 0.0;

    // Half-rate mode evaluates the same pattern on a 2x texel grid, which
    // smooths single-pixel UI noise and makes the mask behave like a half-res
    // buffer without a separate target.
    vec2 t = ubo.texelSize * (((ubo.flags & FLAG_HUD_HALF) != 0) ? 2.0 : 1.0);
    float c0 = SampleLuma(uv);
    float mn = c0;
    float mx = c0;
    float v;
    if ((ubo.flags & FLAG_HUD_HALF) != 0) {
        // Half-rate: four inner taps on the 2x grid (9 taps total, down from 13).
        v = SampleLuma(uv + vec2( 2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2(-2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 0.0,  2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 0.0, -2.0) * t); mn = min(mn, v); mx = max(mx, v);
    } else {
        // Full-rate: inner detail along the axes at 2 px and 5 px.
        v = SampleLuma(uv + vec2( 2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2(-2.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 0.0,  2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 0.0, -2.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 5.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2(-5.0,  0.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 0.0,  5.0) * t); mn = min(mn, v); mx = max(mx, v);
        v = SampleLuma(uv + vec2( 0.0, -5.0) * t); mn = min(mn, v); mx = max(mx, v);
    }

    // Outer ring at 12 px (axes only): flat = short glyph, high-contrast = long edge.
    float o0 = SampleLuma(uv + vec2( 12.0,  0.0) * t);
    float o1 = SampleLuma(uv + vec2(-12.0,  0.0) * t);
    float o2 = SampleLuma(uv + vec2( 0.0,  12.0) * t);
    float o3 = SampleLuma(uv + vec2( 0.0, -12.0) * t);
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
float HudEdgeBand(vec2 uv)
{
    if ((ubo.flags & FLAG_HUD_PROTECT) == 0 || ubo.hudMargin <= 0.001)
        return 0.0;
    vec2 e = abs(uv - vec2(0.5));
    return smoothstep(0.5 - ubo.hudMargin, 0.5, max(e.x, e.y));
}

// Text/icons only, for the colour grade and LUT: a wide edge band here would
// leave an ungraded frame, which is visible with a strong grade.
float HudGradeLevel(float thin)
{
    return clamp(thin * clamp(ubo.hudProtect, 0.0, 1.0), 0.0, 1.0);
}

// Text/icons + edge band, for sharpen, clarity, bloom, grain, vignette and DoF.
float HudSpatialLevel(float thin, vec2 uv)
{
    return clamp(max(thin, HudEdgeBand(uv)) * clamp(ubo.hudProtect, 0.0, 1.0), 0.0, 1.0);
}
