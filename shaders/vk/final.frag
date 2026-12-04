#version 450
#extension GL_GOOGLE_include_directive : require
#include "cbuffer.glsl"

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

// Grade one raw (output-encoded) colour. The centre pixel and the DoF blur
// use the same function, so both take exactly the same colour path.
vec3 GradeWork(vec3 rawCol, float hud)
{
    bool pq = (ubo.flags & FLAG_PQ) != 0;
    bool srgb = (ubo.flags & FLAG_SRGB) != 0;
    bool scrgb = (ubo.flags & FLAG_SCRGB) != 0;
    bool sdrInHdr = (ubo.flags & FLAG_SDR_IN_HDR) != 0;
    bool linearSpace = pq || srgb || scrgb;

    vec3 c = rawCol;
    if (sdrInHdr)
        c = BT709ToBT2020(SRGBToLinear(rawCol)); // BT.709 -> BT.2020 primaries
    else if (pq)
        c = ToDisplayLinear(rawCol);
    else if (srgb)
        c = SRGBToLinear(rawCol);
    else if (scrgb)
        c = ToDisplayLinearSCRGB(rawCol);

    // Ungraded reference for HUD/UI pixels (still in the correct primaries).
    vec3 base = c;

    if ((ubo.flags & FLAG_LGG) != 0)
        c = ApplyLGG(c);
    if ((ubo.flags & FLAG_LEVELS) != 0)
        c = ApplyLevels(c);

    c = linearSpace ? ApplyColorGradingLinear(c) : ApplyColorGrading(c);
    if (linearSpace)
        c = GamutMapLinear(c, ubo.gamutMap);
    if (ubo.toneCurve > 0.5)
        c = ApplyToneCurve(c);

    // Keep HUD/UI out of the grade (and out of the gamut compression).
    c = mix(c, base, clamp(hud, 0.0, 1.0));
    return c; // linear for HDR/sRGB, encoded for plain UNORM SDR
}

// Encode a work colour back into the container (two-pass final -> rt1).
vec3 EncodeWork(vec3 c)
{
    bool pq = (ubo.flags & FLAG_PQ) != 0;
    bool srgb = (ubo.flags & FLAG_SRGB) != 0;
    bool scrgb = (ubo.flags & FLAG_SCRGB) != 0;
    bool sdrInHdr = (ubo.flags & FLAG_SDR_IN_HDR) != 0;
    if (sdrInHdr)
        return pq ? FromDisplayLinear(c) : FromDisplayLinearSCRGB(c);
    if (pq)
        return FromDisplayLinear(c);
    if (srgb)
        return LinearToSRGB(max(c, vec3(0.0)));
    if (scrgb)
        return FromDisplayLinearSCRGB(c);
    return c;
}

// Screen-space DoF: average the 24 raw taps first and run the colour pipeline
// once. Uses true golden-angle spiral and aspect-corrected circular bokeh.
vec3 ApplyDoF(vec2 uv, vec3 rawCenter, float hudGrade, float hudSpatial)
{
    float aspect = ubo.texelSize.y > 0.0 ? (ubo.texelSize.y / max(ubo.texelSize.x, 1e-6)) : 1.0;
    vec2 delta = uv - vec2(ubo.dofFocusX, ubo.dofFocusY);
    delta.x *= aspect;
    float d = length(delta);
    float f = smoothstep(ubo.dofFocusRadius, ubo.dofFocusRadius * 2.0, d) * ubo.dofStrength;
    if (f <= 0.001)
        return GradeWork(rawCenter, hudGrade);

    vec3 acc = rawCenter;
    float r = f * ubo.dofBlurScale * 0.012;
    for (int i = 0; i < 6; ++i)
    {
        float a = float(i) * 2.39996323; // golden angle (~137.5 deg)
        float w = 1.0 + 0.5 * float(i & 1);
        vec2 off = vec2(cos(a) / aspect, sin(a)) * r * w;
        acc += textureLod(tColor, uv + off, 0.0).rgb;
        acc += textureLod(tColor, uv - off * 0.7, 0.0).rgb;
    }
    // HUD/UI stays sharp: blend back to the centre sample before grading.
    vec3 avg = mix(acc / 13.0, rawCenter, hudSpatial);
    return GradeWork(avg, hudGrade);
}

void main()
{
    vec3 raw = textureLod(tColor, vUv, 0.0).rgb;
    float thin = HudThin(vUv);
    float hudSpatial = HudSpatialLevel(thin, vUv);
    float hudGrade = ((ubo.flags & FLAG_HUD_GRADE_EDGES) != 0) ? hudSpatial : HudGradeLevel(thin);

    // Debug view: red = text/icon mask, green = spatial mask, blue = edge band.
    if ((ubo.flags & FLAG_HUD_DEBUG) != 0)
    {
        float edge = HudEdgeBand(vUv);
        float spatial = clamp(max(thin, edge), 0.0, 1.0);
        outColor = vec4(FinishOutput(EncodeWork(vec3(thin, spatial, edge))), 1.0);
        return;
    }

    if ((ubo.flags & FLAG_DEBAND) != 0)
        raw = ApplyDeband(vUv, raw);

    // Single-pass display path: sharpen/clarity run on the raw frame (the
    // composite is skipped), then grade + tone map + encode below.
    if ((ubo.flags & FLAG_MERGED) != 0)
    {
        vec3 rawOrig = raw;
        if ((ubo.flags & FLAG_CAS) != 0)
            raw = ApplyCAS(vUv, raw);
        else if ((ubo.flags & FLAG_SHARPEN) != 0)
            raw = ApplySharpen(vUv, raw);
        if ((ubo.flags & FLAG_CLARITY) != 0)
            raw = ApplyClarity(vUv, raw);
        raw = mix(rawOrig, raw, 1.0 - hudSpatial);
    }

    vec3 work = ((ubo.flags & FLAG_DOF) != 0) ? ApplyDoF(vUv, raw, hudGrade, hudSpatial)
                                              : GradeWork(raw, hudGrade);

    vec3 c;
    if ((ubo.flags & FLAG_MERGED) != 0)
    {
        c = work;
        if ((ubo.flags & FLAG_HDR) != 0)
        {
            float peakRel = max(ubo.hdrPeakNits, ubo.hdrPaperWhite) / max(ubo.hdrPaperWhite, 1.0);
            peakRel = max(peakRel, 1.0);
            float knee = peakRel * 0.85;
            // Native HDR: higher paper white = brighter. SDR-in-HDR already maps
            // SDR white to paper white in FromDisplayLinear.
            if ((ubo.flags & FLAG_SDR_IN_HDR) == 0)
                c *= pow(max(ubo.hdrPaperWhite, 1.0) / 203.0, 0.5);
            c = ToneMapDisplayLinear(c, knee);
            c = ((ubo.flags & FLAG_PQ) != 0) ? FromDisplayLinear(c) : FromDisplayLinearSCRGB(c);
        }
        else if ((ubo.flags & FLAG_SRGB) != 0)
        {
            c = LinearToSRGB(max(c, vec3(0.0)));
        }
    }
    else
    {
        c = EncodeWork(work);
    }

    if ((ubo.flags & FLAG_LUT) != 0)
    {
        vec3 beforeLut = c;
        // On scRGB (linear nits/80), shape through PQ so highlights > 80 nits
        // are not clipped to 1.0 when sampling the [0, 1] 3D LUT.
        bool scrgbLut = (ubo.flags & FLAG_SCRGB) != 0;
        vec3 lc = scrgbLut ? FromDisplayLinear(ToDisplayLinearSCRGB(c)) : c;
        lc = clamp(lc, 0.0, 1.0);
        vec3 uvw = lc * ((ubo.lutSize - 1.0) / ubo.lutSize) + (0.5 / ubo.lutSize);
        c = texture(tLut, uvw).rgb;
        if (scrgbLut)
            c = FromDisplayLinearSCRGB(ToDisplayLinear(c));
        c = mix(c, beforeLut, hudGrade);
    }

    if ((ubo.flags & FLAG_VIGNETTE) != 0)
    {
        float d = distance(vUv, vec2(0.5));
        float f = smoothstep(ubo.vignetteRadius * 0.25, ubo.vignetteRadius, d) * ubo.vignetteStrength;
        f *= (1.0 - hudSpatial);
        c = mix(c, ubo.vignetteColor.rgb, clamp(f, 0.0, 1.0));
    }

    // Grain lives here now, so the composite pass does not need the expensive
    // HUD mask (it only uses the cheap edge band there).
    if ((ubo.flags & FLAG_GRAIN) != 0)
    {
        vec2 p = gl_FragCoord.xy + vec2(5.588238) * mod(ubo.frame, 64.0);
        float n = fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
        c += (n - 0.5) * ubo.grainAmount * (1.0 - hudSpatial);
    }

    outColor = vec4(FinishOutput(c), 1.0);
}
