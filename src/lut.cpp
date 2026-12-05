// CameraFilters - shared 3D .cube LUT parser (API independent).
// Renderers poll GetParsedLut() and rebuild their texture when dirty.
// The .cube text format is ReShade-compatible; this parser is an independent
// CameraFilters implementation. No ReShade source code is included.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>
#include <wchar.h>

#include "filter.h"

namespace cfx {
namespace filter {

namespace {

struct LutState {
    std::vector<float> data; // size*size*size*3, r fastest
    int size = 0;
    uint64_t generation = 0;
};
LutState g_lut;
std::mutex g_lutMutex;

bool StartsWithCI(const char* s, const char* prefix)
{
    while (*prefix) {
        char a = static_cast<char>(tolower(static_cast<unsigned char>(*s)));
        char b = static_cast<char>(tolower(static_cast<unsigned char>(*prefix)));
        if (!*s || a != b)
            return false;
        ++s;
        ++prefix;
    }
    return true;
}

const char* SkipWs(const char* p)
{
    while (*p == ' ' || *p == '\t')
        ++p;
    return p;
}

// Locale-independent ASCII float triple parser (handles European Windows locales
// where sscanf("%f") expects ',' instead of '.').
bool ParseFloat3C(const char* s, float& r, float& g, float& b)
{
    const char* end = s + std::strlen(s);
    float vals[3] = {};
    const char* cur = s;
    for (int i = 0; i < 3; ++i) {
        cur = SkipWs(cur);
        if (cur >= end)
            return false;
        auto res = std::from_chars(cur, end, vals[i]);
        if (res.ec != std::errc() || !std::isfinite(vals[i]))
            return false;
        cur = res.ptr;
    }
    r = vals[0];
    g = vals[1];
    b = vals[2];
    return true;
}

// Trilinear sample of a size^3 LUT (R fastest, B slowest) at normalized u,v,w in [0,1].
void SampleLut3D(const std::vector<float>& src, int size, float u, float v, float w, float out[3])
{
    auto clamp01 = [](float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); };
    const float fx = clamp01(u) * static_cast<float>(size - 1);
    const float fy = clamp01(v) * static_cast<float>(size - 1);
    const float fz = clamp01(w) * static_cast<float>(size - 1);
    const int x0 = static_cast<int>(fx);
    const int y0 = static_cast<int>(fy);
    const int z0 = static_cast<int>(fz);
    const int x1 = std::min(x0 + 1, size - 1);
    const int y1 = std::min(y0 + 1, size - 1);
    const int z1 = std::min(z0 + 1, size - 1);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);
    const float tz = fz - static_cast<float>(z0);

    auto at = [&](int x, int y, int z, int c) {
        const size_t idx = (static_cast<size_t>(z) * size * size + static_cast<size_t>(y) * size + x) * 3 + c;
        return src[idx];
    };

    for (int c = 0; c < 3; ++c) {
        const float c000 = at(x0, y0, z0, c);
        const float c100 = at(x1, y0, z0, c);
        const float c010 = at(x0, y1, z0, c);
        const float c110 = at(x1, y1, z0, c);
        const float c001 = at(x0, y0, z1, c);
        const float c101 = at(x1, y0, z1, c);
        const float c011 = at(x0, y1, z1, c);
        const float c111 = at(x1, y1, z1, c);
        const float c00 = c000 + (c100 - c000) * tx;
        const float c10 = c010 + (c110 - c010) * tx;
        const float c01 = c001 + (c101 - c001) * tx;
        const float c11 = c011 + (c111 - c011) * tx;
        const float c0 = c00 + (c10 - c00) * ty;
        const float c1 = c01 + (c11 - c01) * ty;
        out[c] = c0 + (c1 - c0) * tz;
    }
}

} // namespace

bool LoadLutFromFile(const char* utf8Path, char* errOut, size_t errSize)
{
    if (errOut && errSize)
        errOut[0] = '\0';

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, nullptr, 0);
    if (wlen <= 0) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "invalid path encoding");
        return false;
    }
    std::vector<wchar_t> wbuf(static_cast<size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, utf8Path, -1, wbuf.data(), wlen);

    FILE* f = _wfopen(wbuf.data(), L"rb");
    if (!f) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "cannot open file: %s", utf8Path);
        return false;
    }

    std::vector<float> data;
    int size = 0;
    bool sawSize = false;
    bool overflow = false;
    float domMin[3] = { 0.0f, 0.0f, 0.0f };
    float domMax[3] = { 1.0f, 1.0f, 1.0f };
    constexpr int kMaxLutSize = 65;
    size_t maxFloats = static_cast<size_t>(kMaxLutSize) * kMaxLutSize * kMaxLutSize * 3;
    char line[512];
    bool firstLine = true;
    try {
        while (fgets(line, sizeof(line), f)) {
            const char* p = line;
            if (firstLine) {
                firstLine = false;
                if (static_cast<unsigned char>(p[0]) == 0xEF && static_cast<unsigned char>(p[1]) == 0xBB &&
                    static_cast<unsigned char>(p[2]) == 0xBF)
                    p += 3;
            }
            const char* s = SkipWs(p);
            if (!*s || *s == '\n' || *s == '\r' || *s == '#')
                continue;
            if (StartsWithCI(s, "LUT_3D_SIZE")) {
                size = atoi(s + 11);
                sawSize = true;
                if (size < 2 || size > kMaxLutSize) {
                    fclose(f);
                    if (errOut && errSize)
                        snprintf(errOut, errSize, "missing or invalid LUT_3D_SIZE (2..%d supported)", kMaxLutSize);
                    return false;
                }
                maxFloats = static_cast<size_t>(size) * size * size * 3;
                data.reserve(maxFloats);
                continue;
            }
            if (StartsWithCI(s, "LUT_1D_SIZE")) {
                fclose(f);
                if (errOut && errSize)
                    snprintf(errOut, errSize, "1D LUTs are not supported, use a 3D .cube file");
                return false;
            }
            if (StartsWithCI(s, "DOMAIN_MIN")) {
                float a = 0, b = 0, c = 0;
                if (ParseFloat3C(s + 10, a, b, c)) {
                    domMin[0] = a;
                    domMin[1] = b;
                    domMin[2] = c;
                }
                continue;
            }
            if (StartsWithCI(s, "DOMAIN_MAX")) {
                float a = 1, b = 1, c = 1;
                if (ParseFloat3C(s + 10, a, b, c)) {
                    domMax[0] = a;
                    domMax[1] = b;
                    domMax[2] = c;
                }
                continue;
            }
            if (StartsWithCI(s, "TITLE"))
                continue;
            float r = 0, g = 0, b = 0;
            if (ParseFloat3C(s, r, g, b)) {
                if (data.size() + 3 > maxFloats) {
                    overflow = true;
                    break;
                }
                data.push_back(r);
                data.push_back(g);
                data.push_back(b);
            }
        }
    } catch (const std::bad_alloc&) {
        fclose(f);
        if (errOut && errSize)
            snprintf(errOut, errSize, "out of memory loading LUT");
        return false;
    }
    fclose(f);

    if (!sawSize || size < 2 || size > kMaxLutSize) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "missing or invalid LUT_3D_SIZE (2..%d supported)", kMaxLutSize);
        return false;
    }
    if (overflow || static_cast<long long>(data.size()) != static_cast<long long>(size) * size * size * 3) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "data point count does not match LUT_3D_SIZE");
        return false;
    }
    if (domMax[0] <= domMin[0] + 1e-5f || domMax[1] <= domMin[1] + 1e-5f || domMax[2] <= domMin[2] + 1e-5f) {
        if (errOut && errSize)
            snprintf(errOut, errSize, "invalid DOMAIN_MIN / DOMAIN_MAX range");
        return false;
    }

    // If the .cube file specifies a non-unit input domain, resample the table
    // onto [0, 1]^3 once at load time so shaders can sample directly in [0, 1].
    const bool customDomain =
        (std::fabs(domMin[0]) > 1e-5f || std::fabs(domMin[1]) > 1e-5f || std::fabs(domMin[2]) > 1e-5f ||
         std::fabs(domMax[0] - 1.0f) > 1e-5f || std::fabs(domMax[1] - 1.0f) > 1e-5f ||
         std::fabs(domMax[2] - 1.0f) > 1e-5f);
    if (customDomain && domMax[0] > domMin[0] + 1e-5f && domMax[1] > domMin[1] + 1e-5f &&
        domMax[2] > domMin[2] + 1e-5f) {
        std::vector<float> resampled;
        try {
            resampled.resize(data.size());
        } catch (const std::bad_alloc&) {
            if (errOut && errSize)
                snprintf(errOut, errSize, "out of memory loading LUT");
            return false;
        }
        const float invN = 1.0f / static_cast<float>(size - 1);
        for (int z = 0; z < size; ++z) {
            const float inB = static_cast<float>(z) * invN;
            const float w = (inB - domMin[2]) / (domMax[2] - domMin[2]);
            for (int y = 0; y < size; ++y) {
                const float inG = static_cast<float>(y) * invN;
                const float v = (inG - domMin[1]) / (domMax[1] - domMin[1]);
                for (int x = 0; x < size; ++x) {
                    const float inR = static_cast<float>(x) * invN;
                    const float u = (inR - domMin[0]) / (domMax[0] - domMin[0]);
                    float rgb[3] = {};
                    SampleLut3D(data, size, u, v, w, rgb);
                    const size_t idx = (static_cast<size_t>(z) * size * size + static_cast<size_t>(y) * size + x) * 3;
                    resampled[idx + 0] = rgb[0];
                    resampled[idx + 1] = rgb[1];
                    resampled[idx + 2] = rgb[2];
                }
            }
        }
        data.swap(resampled);
    }

    {
        std::lock_guard<std::mutex> lk(g_lutMutex);
        g_lut.data.swap(data);
        g_lut.size = size;
        ++g_lut.generation;
    }
    return true;
}

void ClearLut()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    g_lut.data.clear();
    g_lut.size = 0;
    ++g_lut.generation;
}

bool HasLut()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    return !g_lut.data.empty();
}

namespace detail {

uint64_t LutGeneration()
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    return g_lut.generation;
}

void GetLutSnapshot(std::vector<float>& outData, int& outSize, uint64_t& outGeneration)
{
    std::lock_guard<std::mutex> lk(g_lutMutex);
    outData = g_lut.data;
    outSize = g_lut.size;
    outGeneration = g_lut.generation;
}

} // namespace detail

} // namespace filter
} // namespace cfx
