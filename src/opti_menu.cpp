// CameraFilters - tab inside OptiScaler's own in-game menu.
//
// OptiScaler's Plugin API is plain C and versioned by size, so the tab is drawn
// through api->* widgets instead of linking ImGui. Registering a tab (rather
// than opening a second ImGui overlay) means OptiScaler keeps ownership of the
// window proc, input, fonts, HDR and scaling.
//
// Note on localization: older OptiScaler builds create the menu font atlas from
// ImGui::GetGlyphRangesDefault() (Latin only). Current builds load
// [Menu] TTFFontPath and merge CJK glyphs on demand, so we localize the tab and
// offer a one-click button that writes TTFFontPath into OptiScaler.ini.
#include "opti_menu.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "filter.h"
#include "hooks.h"
#include "i18n.h"
#include "logg.h"
#include "presets.h"
#include "settings.h"
#include "version.h"

namespace cfx {
namespace opti_menu {

namespace {

const OptiPluginApi* g_api = nullptr;
OptiPlugin* g_plugin = nullptr;
bool g_active = false;
// Registration happens under OptiScaler's loader lock, so the diagnostic log
// (which opens a file) is deferred to the first present/draw on the render
// thread.
bool g_startupLogged = false;

char g_status[512] = { 0 };
int g_presetSelection = 0;

using i18n::Key;

// ---------------------------------------------------------------------------
// OptiScaler.ini CJK font configuration
//
// OptiScaler loads its menu font from [Menu] UseHQFont / TTFFontPath. Its
// nightly ImGui backend loads CJK glyphs on demand, so pointing TTFFontPath at
// a system CJK font and restarting makes the tab render Chinese/Japanese.
// We never inject fonts ourselves; we only make sure the config is present.
//
// Design note: this workflow was inspired by OpenRR-ASI (TheAutomatic,
// PolyForm Noncommercial 1.0.0). The implementation below is original to
// CameraFilters; no OpenRR-ASI source code is included. See LICENSES/README.md.
// ---------------------------------------------------------------------------
bool g_optiFontReadyAtLaunch = false;
bool g_fontConfiguredPendingRestart = false;
std::string g_fontError;
ULONGLONG g_lastFontGuard = 0;

std::wstring Utf8ToWide(const char* s)
{
    if (!s || !*s)
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    w.resize(static_cast<size_t>(n - 1));
    return w;
}

std::string WideToUtf8(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<size_t>(n - 1));
    return s;
}

std::wstring TrimW(std::wstring s)
{
    const size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos)
        return {};
    const size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::wstring OptiIniPathW()
{
    std::wstring p = Utf8ToWide(settings::IniPath());
    const size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        p.resize(slash + 1);
    return p + L"OptiScaler.ini";
}

std::wstring ReadIniW(const std::wstring& path, const wchar_t* section, const wchar_t* key)
{
    wchar_t buf[1024] = {};
    GetPrivateProfileStringW(section, key, L"", buf, 1024, path.c_str());
    return TrimW(buf);
}

bool WriteIniW(const std::wstring& path, const wchar_t* section, const wchar_t* key, const std::wstring& value)
{
    return WritePrivateProfileStringW(section, key, value.c_str(), path.c_str()) != FALSE;
}

bool FileExistsW(const std::wstring& path)
{
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool OptiFontReady()
{
    const std::wstring ini = OptiIniPathW();
    const std::wstring hq = ReadIniW(ini, L"Menu", L"UseHQFont");
    if (hq == L"false" || hq == L"0" || hq == L"off" || hq == L"no")
        return false;
    const std::wstring font = ReadIniW(ini, L"Menu", L"TTFFontPath");
    return !font.empty() && font != L"auto" && FileExistsW(font);
}

// RegisterTab runs from OptiScaler's DllMain, so it must not touch files. The
// diagnostic lines are written on the first present/draw instead.
void EnsureStartupLogged()
{
    if (!g_active || g_startupLogged || !g_api)
        return;
    g_startupLogged = true;
    logg::Write("opti_menu: registered tab in the OptiScaler menu (API v%u, size %u)", g_api->version, g_api->size);

    // Log the host module path once. When a user reports "no tab", the path /
    // folder usually identifies the OptiScaler build (fork, nightly, repack).
    HMODULE host = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(g_api->RegisterTab), &host) &&
        host) {
        wchar_t pathW[MAX_PATH] = {};
        if (GetModuleFileNameW(host, pathW, MAX_PATH) > 0) {
            char pathU[MAX_PATH * 3] = {};
            WideCharToMultiByte(CP_UTF8, 0, pathW, -1, pathU, sizeof(pathU) - 1, nullptr, nullptr);
            logg::Write("opti_menu: host module: %s", pathU);
        }
    }
}

std::wstring PickCjkFontW(int language)
{
    wchar_t winDir[MAX_PATH] = {};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::wstring dir = std::wstring(winDir) + L"\\Fonts\\";
    const wchar_t* zh[] = { L"msyh.ttc", L"msyhbd.ttc", L"simhei.ttf", L"simsun.ttc", nullptr };
    const wchar_t* ja[] = { L"YuGothR.ttc", L"YuGothM.ttc", L"meiryo.ttc", L"msgothic.ttc", L"msmincho.ttc", nullptr };
    const wchar_t* any[] = { L"msyh.ttc", L"simhei.ttf", L"msgothic.ttc", L"malgun.ttf", L"simsun.ttc", nullptr };
    const wchar_t** lists[3] = { language == 3 ? ja : zh, language == 3 ? zh : ja, any };
    for (const wchar_t** list : lists) {
        for (int i = 0; list[i]; ++i) {
            const std::wstring p = dir + list[i];
            if (FileExistsW(p))
                return p;
        }
    }
    return {};
}

void ConfigureCjkFont(int language, std::string& error)
{
    const std::wstring font = PickCjkFontW(language);
    if (font.empty()) {
        error = i18n::Tr3("No CJK font found in C:\\Windows\\Fonts.",
                          "在 C:\\Windows\\Fonts 中未找到 CJK 字体。",
                          "C:\\Windows\\Fonts にCJKフォントが見つかりません。");
        return;
    }
    const std::wstring ini = OptiIniPathW();
    if (!WriteIniW(ini, L"Menu", L"UseHQFont", L"true") ||
        !WriteIniW(ini, L"Menu", L"TTFFontPath", font)) {
        error = i18n::Tr3("Could not write OptiScaler.ini. Check file permissions.",
                          "无法写入 OptiScaler.ini，请检查文件权限。",
                          "OptiScaler.ini に書き込めません。権限を確認してください。");
        return;
    }
    const std::string utf8 = WideToUtf8(font);
    std::snprintf(g_settings.cjkFontPath, sizeof(g_settings.cjkFontPath), "%s", utf8.c_str());
    settings::SetString("CjkFontPath", g_settings.cjkFontPath);
    error.clear();
    logg::Write("opti_menu: configured OptiScaler.ini [Menu] TTFFontPath = %s", utf8.c_str());
}

// If OptiScaler saves its config and resets TTFFontPath to auto, put it back.
// Only runs for CJK languages with a stored path; never overrides a custom font.
void TickFontGuard()
{
    if (static_cast<int>(i18n::Language()) < 2 || !g_settings.cjkFontPath[0])
        return;
    const ULONGLONG now = GetTickCount64();
    if (now - g_lastFontGuard < 2000)
        return;
    g_lastFontGuard = now;
    const std::wstring ini = OptiIniPathW();
    const std::wstring cur = ReadIniW(ini, L"Menu", L"TTFFontPath");
    if (!cur.empty() && cur != L"auto")
        return;
    const std::wstring font = Utf8ToWide(g_settings.cjkFontPath);
    if (!FileExistsW(font))
        return;
    WriteIniW(ini, L"Menu", L"UseHQFont", L"true");
    WriteIniW(ini, L"Menu", L"TTFFontPath", font);
    logg::Write("opti_menu: restored OptiScaler.ini [Menu] TTFFontPath");
}


// Presets live in presets.h so this tab and the standalone menu cannot drift.

// Preset changes crossfade over ~220 ms instead of snapping, so switching a
// look does not tear the picture. The INI is written with the final target
// immediately; only the live g_settings values are animated.
constexpr int kLookFields = 10;
float g_lookFrom[kLookFields] = {};
float g_lookTo[kLookFields] = {};
bool g_lookActive = false;
ULONGLONG g_lookStart = 0;

void ReadPresetFields(const Preset& p, float* v)
{
    v[0] = p.exposure;
    v[1] = p.temperature;
    v[2] = p.tint;
    v[3] = p.brightness;
    v[4] = p.contrast;
    v[5] = p.saturation;
    v[6] = p.gamma;
    v[7] = p.sharpen;
    v[8] = p.vignette;
    v[9] = p.grain;
}

void ReadCurrentLook(float* v)
{
    v[0] = g_settings.exposure;
    v[1] = g_settings.temperature;
    v[2] = g_settings.tint;
    v[3] = g_settings.brightness;
    v[4] = g_settings.contrast;
    v[5] = g_settings.saturation;
    v[6] = g_settings.gamma;
    v[7] = g_settings.sharpenAmount;
    v[8] = g_settings.vignetteStrength;
    v[9] = g_settings.grainAmount;
}

void WriteLiveLook(const float* v)
{
    g_settings.exposure = v[0];
    g_settings.temperature = v[1];
    g_settings.tint = v[2];
    g_settings.brightness = v[3];
    g_settings.contrast = v[4];
    g_settings.saturation = v[5];
    g_settings.gamma = v[6];
    g_settings.sharpenAmount = v[7];
    g_settings.vignetteStrength = v[8];
    g_settings.grainAmount = v[9];
}

void TickLookTransition()
{
    if (!g_lookActive)
        return;
    const float durationMs = 220.0f;
    float t = static_cast<float>(GetTickCount64() - g_lookStart) / durationMs;
    if (t >= 1.0f) {
        t = 1.0f;
        g_lookActive = false;
    }
    const float e = t * t * (3.0f - 2.0f * t); // smoothstep ease
    float v[kLookFields];
    for (int i = 0; i < kLookFields; ++i)
        v[i] = g_lookFrom[i] + (g_lookTo[i] - g_lookFrom[i]) * e;
    WriteLiveLook(v);
}

void ApplyPreset(const Preset& p)
{
    Preset actual = p;
    if (p.name == i18n::Key::PresetCustom)
        filter::LoadCustomPreset(actual);

    // Persist the final target now (the sliders will settle on it).
    settings::SetFloat("Exposure", actual.exposure);
    settings::SetFloat("Temperature", actual.temperature);
    settings::SetFloat("Tint", actual.tint);
    settings::SetFloat("Brightness", actual.brightness);
    settings::SetFloat("Contrast", actual.contrast);
    settings::SetFloat("Saturation", actual.saturation);
    settings::SetFloat("Gamma", actual.gamma);
    settings::SetFloat("SharpenAmount", actual.sharpen);
    settings::SetFloat("VignetteStrength", actual.vignette);
    settings::SetFloat("GrainAmount", actual.grain);

    // Animate the live values from whatever is on screen to the target.
    ReadCurrentLook(g_lookFrom);
    ReadPresetFields(actual, g_lookTo);
    g_lookStart = GetTickCount64();
    g_lookActive = true;
}

// ---------------------------------------------------------------------------
// LUT
// ---------------------------------------------------------------------------
void ReloadLut()
{
    settings::SetString("LutPath", g_settings.lutPath);

    if (!g_settings.lutPath[0]) {
        filter::ClearLut();
        snprintf(g_status, sizeof(g_status), "%s", i18n::Tr(Key::LutCleared));
        return;
    }

    char err[512] = { 0 };
    if (filter::LoadLutFromFile(g_settings.lutPath, err, sizeof(err)))
        snprintf(g_status, sizeof(g_status), "%s", i18n::Tr(Key::LutLoaded));
    else
        snprintf(g_status, sizeof(g_status), "%s%s", i18n::Tr(Key::LutLoadFailed), err);
}

// ---------------------------------------------------------------------------
// Widget helpers
// ---------------------------------------------------------------------------
void Section(const char* title)
{
    if (g_api && g_api->Section)
        g_api->Section(title);
}

void TextDisabled(const char* text)
{
    if (g_api && g_api->TextDisabled)
        g_api->TextDisabled(text);
}

void TextColored(float r, float g, float b, float a, const char* text)
{
    // OPTI_API_HAS also checks api->size, so an older plugin API never reads a
    // field past the end of the running struct.
    if (g_api && OPTI_API_HAS(g_api, TextColored))
        g_api->TextColored(r, g, b, a, text);
}

// One-line "is the filter actually running?" indicator, shown next to the
// enable checkbox.
void RuntimeStatusLine()
{
    // The crash-guard warning already explains the disabled case.
    if (!g_settings.enabled && filter::GuardTripped())
        return;

    const auto state = filter::RuntimeStatus();
    const char* text = nullptr;
    float r = 0.65f, g = 0.65f, b = 0.65f;
    switch (state) {
    case filter::RuntimeState::Running:
        r = 0.35f;
        g = 0.85f;
        b = 0.45f;
        text = i18n::Tr3("Filter is running", "滤镜运行中", "フィルター動作中");
        break;
    case filter::RuntimeState::Disabled:
        text = i18n::Tr3("Filter is off", "滤镜已关闭", "フィルターはオフです");
        break;
    case filter::RuntimeState::Comparing:
        r = 0.35f;
        g = 0.65f;
        b = 1.0f;
        text = i18n::Tr3("Comparing (filter bypassed)", "对比中（滤镜已旁路）",
                         "比較中（フィルター一時停止）");
        break;
    case filter::RuntimeState::WaitingForSwapchain:
        r = 1.0f;
        g = 0.65f;
        b = 0.10f;
        text = i18n::Tr3("Waiting for the game swapchain", "等待游戏交换链", "ゲームのスワップチェーン待機中");
        break;
    case filter::RuntimeState::WaitingForFirstFrame:
        r = 1.0f;
        g = 0.65f;
        b = 0.10f;
        text = i18n::Tr3("Waiting for the first filtered frame", "等待滤镜首帧", "フィルター初回フレーム待機中");
        break;
    case filter::RuntimeState::PipelineFailed:
        r = 1.0f;
        g = 0.30f;
        b = 0.30f;
        text = i18n::Tr3("Filter pipeline failed - see log", "滤镜管线失败，请查看日志",
                         "パイプライン失敗（ログ参照）");
        break;
    }
    if (!text)
        return;
    if (g_api && OPTI_API_HAS(g_api, TextColored))
        TextColored(r, g, b, 1.0f, text);
    else
        TextDisabled(text);
}

void Tooltip(const char* text)
{
    if (g_api && g_api->ItemTooltip)
        g_api->ItemTooltip(text);
}

// Slider that writes the value to CameraFilters.ini once the user releases it,
// instead of on every frame of the drag (WritePrivateProfileString does real
// file I/O).
void Slider(const char* label, float* value, float minValue, float maxValue, const char* format, const char* key)
{
    if (!g_api || !g_api->SliderFloat)
        return;
    const bool changed = g_api->SliderFloat(label, value, minValue, maxValue, format);
    if (changed)
        g_lookActive = false; // manual edit wins over the preset crossfade
    if (g_api->ItemDeactivatedAfterEdit && g_api->ItemDeactivatedAfterEdit())
        settings::SetFloat(key, *value);
}

void HelpMarker(const char* text)
{
    // Single "?" keeps the row compact next to the reset button.
    TextDisabled("?");
    Tooltip(text);
}

// Localized label for every per-control reset button. "##key" keeps the widget
// ID unique without showing the key.
const char* ResetLabel()
{
    return i18n::Tr3("Reset", "重置", "リセット");
}

void ResetFloatButton(const char* key, float* value, float defaultValue)
{
    if (!g_api || !g_api->Button)
        return;
    char label[96];
    std::snprintf(label, sizeof(label), "%s##%s", ResetLabel(), key);
    if (g_api->Button(label)) {
        *value = defaultValue;
        settings::SetFloat(key, defaultValue);
    }
}

// Slider + compact reset + help marker. The reset button writes the default
// immediately; the help marker shows a translated description on hover.
void SliderRow(const char* label, float* value, float minValue, float maxValue, const char* format,
               const char* key, float defaultValue, const char* help)
{
    Slider(label, value, minValue, maxValue, format, key);
    if (g_api->SameLine)
        g_api->SameLine();
    ResetFloatButton(key, value, defaultValue);
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(help);
}

void CheckboxRow(const char* label, bool* value, const char* key, bool defaultValue, const char* help)
{
    if (g_api->Checkbox && g_api->Checkbox(label, value))
        settings::SetBool(key, *value);
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button) {
        char reset[96];
        std::snprintf(reset, sizeof(reset), "%s##%s", ResetLabel(), key);
        if (g_api->Button(reset)) {
            *value = defaultValue;
            settings::SetBool(key, defaultValue);
        }
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(help);
}

void ColorRow(const char* label, float* rgba, const char* keyR, const char* keyG, const char* keyB,
              float defR, float defG, float defB, const char* help)
{
    if (g_api->ColorEdit) {
        g_api->ColorEdit(label, rgba, false);
        if (g_api->ItemDeactivatedAfterEdit && g_api->ItemDeactivatedAfterEdit()) {
            settings::SetFloat(keyR, rgba[0]);
            settings::SetFloat(keyG, rgba[1]);
            settings::SetFloat(keyB, rgba[2]);
        }
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button) {
        char reset[96];
        std::snprintf(reset, sizeof(reset), "%s##%s", ResetLabel(), keyR);
        if (g_api->Button(reset)) {
            rgba[0] = defR;
            rgba[1] = defG;
            rgba[2] = defB;
            settings::SetFloat(keyR, defR);
            settings::SetFloat(keyG, defG);
            settings::SetFloat(keyB, defB);
        }
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(help);
}

const char* Help(const char* en, const char* zh, const char* ja)
{
    return i18n::Tr3(en, zh, ja);
}

void DrawColorSection()
{
    Section(i18n::Tr(Key::ColorSection));

    // Saturation / Vibrance share one amount slider; the mode picks the formula.
    const char* kAmountModes[] = { i18n::Tr3("Saturation", "饱和度", "彩度"),
                                   i18n::Tr3("Vibrance", "鲜艳度", "自然な彩度") };
    int amountMode = g_settings.vibranceMode ? 1 : 0;
    if (g_api->Combo && g_api->Combo(i18n::Tr3("Amount mode", "强度模式", "強度モード"), &amountMode, kAmountModes, 2, nullptr)) {
        g_settings.vibranceMode = amountMode == 1;
        settings::SetBool("VibranceMode", g_settings.vibranceMode);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button) {
        if (g_api->Button(i18n::Tr3("Reset##VibranceMode", "重置##VibranceMode", "リセット##VibranceMode"))) {
            g_settings.vibranceMode = false;
            settings::SetBool("VibranceMode", false);
        }
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(i18n::Tr3("Saturation: uniform. Vibrance: protects already-saturated colors and skin tones.",
                         "饱和度：均匀调整。鲜艳度：保护已经饱和的颜色和肤色。",
                         "彩度：均一に調整。自然な彩度：既に彩度が高い色と肌色を保護します。"));

    SliderRow(i18n::Tr(Key::Exposure), &g_settings.exposure, -3.0f, 3.0f, "%.2f", "Exposure", 0.0f,
              Help("Exposure in stops. 0 = neutral; negative darkens, positive brightens.",
                   "曝光，单位 EV。0 = 中性；负值变暗，正值变亮。",
                   "露出（EV）。0 = ニュートラル。負で暗く、正で明るくなります。"));
    SliderRow(i18n::Tr(Key::Temperature), &g_settings.temperature, -1.0f, 1.0f, "%.2f", "Temperature", 0.0f,
              Help("Warm/cool balance. 0 = neutral.", "色温/冷暖平衡。0 = 中性。", "色温度の暖/寒バランス。0 = ニュートラル。"));
    SliderRow(i18n::Tr(Key::Tint), &g_settings.tint, -1.0f, 1.0f, "%.2f", "Tint", 0.0f,
              Help("Green/magenta balance. 0 = neutral.", "绿/品红平衡。0 = 中性。", "緑/マゼンタのバランス。0 = ニュートラル。"));
    SliderRow(i18n::Tr(Key::Brightness), &g_settings.brightness, -1.0f, 1.0f, "%.2f", "Brightness", 0.0f,
              Help("Midtone lift. 0 = neutral.", "中间调提亮。0 = 中性。", "中間調の持ち上げ。0 = ニュートラル。"));
    SliderRow(i18n::Tr(Key::Contrast), &g_settings.contrast, 0.0f, 2.0f, "%.2f", "Contrast", 1.0f,
              Help("Contrast around mid-gray. Eased: 0..2 covers only +-10%, so 1.0 -> 1.1 is ~1%.",
                   "以中灰为中心的对比度。已平滑：0..2 只对应 ±10%，1.0 → 1.1 约 1%。",
                   "中間グレー中心のコントラスト。0..2 で ±10% のみ、1.0 → 1.1 は約 1% です。"));
    SliderRow(i18n::Tr(Key::Saturation), &g_settings.saturation, 0.0f, 2.0f, "%.2f", "Saturation", 1.0f,
              Help("Color intensity. Eased so small moves stay subtle; 0 = grayscale, 1 = neutral.",
                   "颜色强度。已做平滑，小幅滑动更柔和；0 = 灰度，1 = 中性。",
                   "彩度。滑らかに補正済みで小さな操作は控えめ。0 = グレースケール、1 = ニュートラル。"));
    SliderRow(i18n::Tr(Key::Gamma), &g_settings.gamma, 0.5f, 2.0f, "%.2f", "Gamma", 1.0f,
              Help("Midtone gamma. 1 = neutral.", "中间调伽马。1 = 中性。", "中間調ガンマ。1 = ニュートラル。"));
}

void DrawAdvancedColorSection()
{
    Section(i18n::Tr3("Advanced color", "高级调色", "高度な色調整"));

    CheckboxRow(i18n::Tr3("Lift / Gamma / Gain + Levels", "提升/伽马/增益 + 色阶", "リフト/ガンマ/ゲイン + レベル"),
                &g_settings.advancedColor, "AdvancedColor", false,
                i18n::Tr3("Optional three-way grading and levels on top of Exposure/Contrast.",
                          "在曝光/对比度之上可选的三向调色和色阶。",
                          "露出/コントラストに加える任意の3ウェイ調色とレベル。"));

    if (g_settings.advancedColor) {
        ColorRow(i18n::Tr3("Lift", "提升", "リフト"), g_settings.lggLift, "LggLiftR", "LggLiftG", "LggLiftB",
                 0.0f, 0.0f, 0.0f,
                 Help("Per-channel shadow lift. 0 keeps shadows neutral.",
                      "逐通道阴影提升。0 保持阴影中性。",
                      "チャンネル別シャドウリフト。0 でニュートラル。"));
        ColorRow(i18n::Tr3("Gain", "增益", "ゲイン"), g_settings.lggGain, "LggGainR", "LggGainG", "LggGainB",
                 1.0f, 1.0f, 1.0f,
                 Help("Per-channel highlight gain. 1 keeps highlights neutral.",
                      "逐通道高光增益。1 保持高光中性。",
                      "チャンネル別ハイライトゲイン。1 でニュートラル。"));
        SliderRow(i18n::Tr3("Gamma R", "伽马 R", "ガンマ R"), &g_settings.lggGamma[0], 0.2f, 3.0f, "%.2f", "LggGammaR", 1.0f,
                  Help("Red channel gamma. Smoothed to avoid abrupt color shifts.",
                       "红通道伽马。已平滑，避免颜色突变。",
                       "赤チャンネルのガンマ。急な色変化を避けるため平滑化済み。"));
        SliderRow(i18n::Tr3("Gamma G", "伽马 G", "ガンマ G"), &g_settings.lggGamma[1], 0.2f, 3.0f, "%.2f", "LggGammaG", 1.0f,
                  Help("Green channel gamma. Smoothed to avoid abrupt color shifts.",
                       "绿通道伽马。已平滑，避免颜色突变。",
                       "緑チャンネルのガンマ。急な色変化を避けるため平滑化済み。"));
        SliderRow(i18n::Tr3("Gamma B", "伽马 B", "ガンマ B"), &g_settings.lggGamma[2], 0.2f, 3.0f, "%.2f", "LggGammaB", 1.0f,
                  Help("Blue channel gamma. Smoothed to avoid abrupt color shifts.",
                       "蓝通道伽马。已平滑，避免颜色突变。",
                       "青チャンネルのガンマ。急な色変化を避けるため平滑化済み。"));
        SliderRow(i18n::Tr3("Levels black", "色阶 黑场", "レベル 黒"), &g_settings.levelBlack, 0.0f, 0.5f, "%.3f", "LevelBlack", 0.0f,
                  Help("Black input level. Raise to crush shadows.",
                       "黑场输入。提高会压暗阴影。",
                       "黒レベル入力。上げるとシャドウが潰れます。"));
        SliderRow(i18n::Tr3("Levels white", "色阶 白场", "レベル 白"), &g_settings.levelWhite, 0.5f, 2.0f, "%.2f", "LevelWhite", 1.0f,
                  Help("White input level. Lower to brighten highlights.",
                       "白场输入。降低会提亮高光。",
                       "白レベル入力。下げるとハイライトが明るくなります。"));
        SliderRow(i18n::Tr3("Levels midtone", "色阶 中间调", "レベル 中間"), &g_settings.levelMid, 0.2f, 3.0f, "%.2f", "LevelMid", 1.0f,
                  Help("Midtone gamma for the levels stage.",
                       "色阶阶段的中间调伽马。",
                       "レベル段階の中間調ガンマ。"));
    }

    const char* kCurves[] = { i18n::Tr3("Off", "关闭", "オフ"), "ACES", "Reinhard", "Filmic" };
    int curve = g_settings.toneCurve;
    if (curve < 0 || curve > 3)
        curve = 0;
    if (g_api->Combo && g_api->Combo(i18n::Tr3("Tone curve", "色调曲线", "トーンカーブ"), &curve, kCurves, 4, nullptr)) {
        g_settings.toneCurve = curve;
        settings::SetInt("ToneCurve", curve);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button && g_api->Button(i18n::Tr3("Reset##ToneCurve", "重置##ToneCurve", "リセット##ToneCurve"))) {
        g_settings.toneCurve = 0;
        settings::SetInt("ToneCurve", 0);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(i18n::Tr3("Creative tone curve: ACES, Reinhard or Filmic. Filmic is now a stable shoulder, not a clamped smoothstep.",
                         "创意色调曲线：ACES、Reinhard 或 Filmic。Filmic 已改为稳定的肩部曲线，不再使用会突变的 smoothstep。",
                         "クリエイティブなトーンカーブ：ACES / Reinhard / Filmic。Filmic は急変しない安定したショルダーに変更。"));
    SliderRow(i18n::Tr3("Curve strength", "曲线强度", "カーブ強度"), &g_settings.curveStrength, 0.0f, 1.0f, "%.2f", "CurveStrength", 1.0f,
              Help("Blend between the graded image and the tone curve.",
                   "在调色结果和色调曲线之间混合。",
                   "調色結果とトーンカーブのブレンド。"));
}

void DrawSharpenSection()
{
    Section(i18n::Tr(Key::SharpenSection));

    const char* kModes[] = { i18n::Tr3("Unsharp mask", "非锐化掩膜", "アンシャープマスク"), "CAS" };
    int mode = g_settings.casEnabled ? 1 : 0;
    if (g_api->Combo && g_api->Combo(i18n::Tr3("Sharpen mode", "锐化模式", "シャープモード"), &mode, kModes, 2, nullptr)) {
        g_settings.casEnabled = mode == 1;
        settings::SetBool("CasEnable", g_settings.casEnabled);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button && g_api->Button(i18n::Tr3("Reset##CasEnable", "重置##CasEnable", "リセット##CasEnable"))) {
        g_settings.casEnabled = false;
        settings::SetBool("CasEnable", false);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(i18n::Tr3("CAS (contrast-adaptive sharpening) is cleaner than the unsharp mask; CAS strength was increased slightly.",
                         "CAS（对比度自适应锐化）比非锐化掩膜更干净；CAS 强度已略微提高。",
                         "CAS（コントラスト適応シャープニング）はアンシャープマスクより自然。CAS 強度を少し上げました。"));

    SliderRow(i18n::Tr(Key::SharpenAmount), &g_settings.sharpenAmount, 0.0f, 5.0f, "%.2f", "SharpenAmount", 0.0f,
              Help("Sharpening strength. 0 = off; 1.0 is standard CAS; 5.0 is extreme.",
                   "锐化强度。0 = 关闭；1.0 是标准 CAS；5.0 非常强。",
                   "シャープ強度。0 = オフ、1.0 が標準 CAS、5.0 で非常に強くなります。"));
    SliderRow(i18n::Tr(Key::SharpenRadius), &g_settings.sharpenRadius, 1.0f, 3.0f, "%.1f", "SharpenRadius", 1.0f,
              Help("Sharpening sample radius. Larger = wider halos.",
                   "锐化采样半径。越大光晕越宽。",
                   "シャープのサンプル半径。大きいほどハローが広がります。"));
    TextDisabled(i18n::Tr(Key::SharpenTooltip));
}

void DrawDebandSection()
{
    Section(i18n::Tr3("Deband", "去色带", "バンディング除去"));

    CheckboxRow(i18n::Tr3("Enable deband", "启用去色带", "バンディング除去を有効にする"),
                &g_settings.debandEnabled, "DebandEnable", false,
                i18n::Tr3("Edge-preserving 3x3 average: removes gradient banding without blurring edges.",
                          "保边 3x3 平均：去除渐变条带而不会模糊边缘。",
                          "エッジ保持 3x3 平均：エッジをぼかさずグラデーションのバンディングを除去します。"));

    if (g_settings.debandEnabled) {
        SliderRow(i18n::Tr3("Threshold", "阈值", "しきい値"), &g_settings.debandThreshold, 0.0f, 0.2f, "%.3f", "DebandThreshold", 0.02f,
                  Help("Neighbour difference treated as banding. Higher = stronger.",
                       "被视为色带的最大邻域差。越高越强。",
                       "バンディングとみなす隣接差。高いほど強くなります。"));
        SliderRow(i18n::Tr3("Radius", "半径", "半径"), &g_settings.debandRadius, 1.0f, 4.0f, "%.1f", "DebandRadius", 1.0f,
                  Help("Deband sample radius.", "去色带采样半径。", "バンディング除去のサンプル半径。"));
    }
}

void DrawClaritySection()
{
    Section(i18n::Tr3("Clarity", "清晰度", "クラリティ"));

    SliderRow(i18n::Tr3("Clarity", "清晰度", "クラリティ"), &g_settings.clarity, 0.0f, 1.0f, "%.2f", "Clarity", 0.0f,
              Help("Local contrast. Adds depth without the halo of global sharpening.",
                   "局部对比度。增加层次感，没有全局锐化的光晕。",
                   "局所コントラスト。グローバルシャープのハローなしで奥行きを追加します。"));
    SliderRow(i18n::Tr3("Clarity radius", "清晰度半径", "クラリティ半径"), &g_settings.clarityRadius, 1.0f, 8.0f, "%.1f", "ClarityRadius", 2.0f,
              Help("Local contrast radius. Larger = broader depth.",
                   "局部对比度半径。越大范围越广。",
                   "局所コントラストの半径。大きいほど広範囲。"));
    TextDisabled(i18n::Tr3("Local contrast: adds depth without the halo of global sharpening.",
                           "局部对比度：增加层次感，没有全局锐化的光晕。",
                           "局所コントラスト：グローバルシャープのハローなしで奥行きを追加します。"));
}

void DrawVignetteSection()
{
    Section(i18n::Tr(Key::VignetteSection));

    SliderRow(i18n::Tr(Key::VignetteStrength), &g_settings.vignetteStrength, 0.0f, 1.0f, "%.2f", "VignetteStrength", 0.0f,
              Help("Darkening at the frame edges. 0 = off.",
                   "画面边缘压暗。0 = 关闭。",
                   "画面端の暗さ。0 = オフ。"));
    SliderRow(i18n::Tr(Key::VignetteRadius), &g_settings.vignetteRadius, 0.2f, 1.5f, "%.2f", "VignetteRadius", 1.0f,
              Help("Vignette radius. Smaller = tighter dark corners.",
                   "暗角半径。越小暗角越靠近中心。",
                   "周辺減光の半径。小さいほど中心寄り。"));
    ColorRow(i18n::Tr(Key::VignetteColor), g_settings.vignetteColor, "VignetteR", "VignetteG", "VignetteB",
             0.0f, 0.0f, 0.0f,
             Help("Vignette tint. Black is a neutral darkening.",
                  "暗角颜色。黑色是中性压暗。",
                  "周辺減光の色。黒はニュートラルな暗さ。"));
}

void DrawGrainSection()
{
    Section(i18n::Tr(Key::GrainSection));

    SliderRow(i18n::Tr(Key::GrainAmount), &g_settings.grainAmount, 0.0f, 0.5f, "%.3f", "GrainAmount", 0.0f,
              Help("Animated film grain. 0 = off.",
                   "动态胶片颗粒。0 = 关闭。",
                   "アニメーションするフィルムグレイン。0 = オフ。"));
    TextDisabled(i18n::Tr(Key::GrainTooltip));
}

void DrawHudSection()
{
    Section(i18n::Tr3("UI / HUD", "界面 / HUD", "UI / HUD"));

    CheckboxRow(i18n::Tr3("Protect HUD / UI", "保护 HUD / 界面", "HUD / UI を保護"),
                &g_settings.hudProtectEnabled, "HudProtectEnable", true,
                i18n::Tr3("Keeps text, icons and the edge HUD out of grading, sharpening, bloom, grain, vignette and DoF. Screen-space, temporal-free and feathered over 4-6 px, so it cannot ghost, flicker or leave a hard seam.",
                          "让文字、图标和边缘 HUD 不参与调色、锐化、泛光、颗粒、暗角和景深。纯屏幕空间、无时域信息，带 4–6 像素柔和过渡，不会拖影、闪烁或出现硬边。",
                          "文字・アイコン・端の HUD を調色・シャープ・ブルーム・グレイン・ビネット・DoF から除外します。スクリーンスペースのみで 4～6 px の柔らかいフェード付き。残像・ちらつき・硬い継ぎ目は出ません。"));

    if (g_settings.hudProtectEnabled) {
        SliderRow(i18n::Tr3("HUD strength", "HUD 保护强度", "HUD 保護の強さ"),
                  &g_settings.hudProtect, 0.0f, 1.0f, "%.2f", "HudProtect", 0.85f,
                  Help("How strongly protected pixels keep their original look. 1.0 = fully ungraded.",
                       "受保护像素保留原始画面的程度。1.0 = 完全不调色。",
                       "保護されたピクセルが元の見た目を保つ強さ。1.0 = 完全に未調色。"));
        SliderRow(i18n::Tr3("HUD edge band", "HUD 边缘带", "HUD エッジ帯"),
                  &g_settings.hudMargin, 0.0f, 0.25f, "%.2f", "HudMargin", 0.05f,
                  Help("Soft band at the screen edges for health bars, minimaps and corner HUD. 0 = text/icon detection only.",
                       "屏幕边缘的柔和保护带，用于血条、小地图和角落 HUD。0 = 只检测文字/图标。",
                       "体力バー・ミニマップ・隅の HUD 用の画面端の柔らかい帯。0 = 文字/アイコン検出のみ。"));
        CheckboxRow(i18n::Tr3("Edge HUD also skips the grade", "边缘 HUD 也跳过调色", "端の HUD も調色から除外"),
                    &g_settings.hudGradeEdges, "HudGradeEdges", false,
                    Help("Off: only text/icons skip the grade, so the picture has no ungraded border. On: the edge band also skips the grade (protects big flat HUD panels) but can leave a soft ungraded frame.",
                         "关闭：只有文字/图标跳过调色，画面没有未调色边框。开启：边缘带也跳过调色（保护大块 HUD 面板），但可能出现一圈柔和的未调色边框。",
                         "オフ：文字/アイコンのみ調色をスキップし、未調色の枠は出ません。オン：端の帯全体も調色をスキップ（大きな HUD パネルを保護）しますが、柔らかい未調色の枠が出ることがあります。"));
        TextDisabled(i18n::Tr3("Detection is screen-space and stable. If a bright scene detail loses the grade, lower HUD strength.",
                               "检测基于屏幕空间且稳定。如果明亮场景细节也被保护，降低“HUD 保护强度”。",
                               "検出はスクリーンスペースで安定しています。明るい風景まで保護される場合は強度を下げてください。"));
    }
    CheckboxRow(i18n::Tr3("Half-rate HUD mask", "半分辨率 HUD 遮罩", "HUD マスクを半解像度で"),
                &g_settings.hudHalfRes, "HudHalfRes", false,
                Help("Samples the mask on a 2x texel grid: softer, less sensitive to single-pixel UI and cheaper-looking edges. The debug view shows the result.",
                     "以 2 倍像素间隔计算遮罩：更柔和、对单像素 UI 不敏感，边缘更省。调试视图可查看结果。",
                     "2 倍のテクセル間隔でマスクを計算します。より滑らかで単一ピクセルの UI に敏感になりにくく、デバッグ表示で結果を確認できます。"));
    CheckboxRow(i18n::Tr3("Show HUD mask (debug)", "显示 HUD 遮罩（调试）", "HUD マスクを表示（デバッグ）"),
                &g_settings.hudDebug, "HudDebug", false,
                Help("Outputs the mask instead of the graded frame: red = text/icon, green = spatial mask, blue = edge band.",
                     "输出遮罩而不是调色画面：红 = 文字/图标，绿 = 空间遮罩，蓝 = 边缘带。",
                     "調色済み画面の代わりにマスクを出力します。赤 = 文字/アイコン、緑 = 空間マスク、青 = エッジバンド。"));
}

void DrawBloomSection()
{
    Section(i18n::Tr(Key::BloomSection));

    CheckboxRow(i18n::Tr(Key::BloomEnable), &g_settings.bloomEnabled, "BloomEnable", false,
                i18n::Tr3("Adds a soft glow around bright highlights.",
                          "在明亮高光周围增加柔和光晕。",
                          "明るいハイライトの周囲に柔らかなグローを追加します。"));
    SliderRow(i18n::Tr(Key::BloomThreshold), &g_settings.bloomThreshold, 0.5f, 3.0f, "%.2f", "BloomThreshold", 1.0f,
              Help("Luma above which bloom starts. Higher = fewer highlights bloom.",
                   "开始泛光的亮度阈值。越高泛光越少。",
                   "ブルームを始める輝度。高いほど少なくなります。"));
    SliderRow(i18n::Tr(Key::BloomIntensity), &g_settings.bloomIntensity, 0.0f, 1.5f, "%.2f", "BloomIntensity", 0.5f,
              Help("Bloom brightness added to the composite.",
                   "合成时加入的泛光亮度。",
                   "合成時に加えるブルームの明るさ。"));
    SliderRow(i18n::Tr(Key::BloomRadius), &g_settings.bloomRadius, 0.5f, 3.0f, "%.2f", "BloomRadius", 1.0f,
              Help("Bloom blur radius. Larger = wider glow.",
                   "泛光模糊半径。越大光晕越宽。",
                   "ブルームのぼかし半径。大きいほど広がります。"));
    CheckboxRow(i18n::Tr3("Multi-scale bloom", "多尺度泛光", "マルチスケールブルーム"),
                &g_settings.multiScaleBloom, "MultiScaleBloom", true,
                i18n::Tr3("Adds wider bloom taps in the composite for a softer, film-like glow.",
                          "在合成阶段增加更宽的泛光采样，形成更柔和、胶片感的光晕。",
                          "合成時に広いブルームタップを追加し、より柔らかなフィルム風のグローにします。"));
}

void DrawDofSection()
{
    Section(i18n::Tr(Key::DofSection));

    CheckboxRow(i18n::Tr(Key::DofEnable), &g_settings.dofEnabled, "DofEnable", false,
                i18n::Tr3("Screen-space focus blur: blurs outside the focus circle. No game depth buffer is read.",
                          "屏幕空间聚焦模糊：模糊焦点圆以外的区域，不读取游戏深度缓冲。",
                          "スクリーンスペースのフォーカスぼかし。フォーカス円の外側をぼかし、深度バッファは読みません。"));
    SliderRow(i18n::Tr(Key::DofStrength), &g_settings.dofStrength, 0.0f, 1.0f, "%.2f", "DofStrength", 0.0f,
              Help("Blur strength outside the focus circle.",
                   "焦点圆外的模糊强度。",
                   "フォーカス円外のぼかし強度。"));
    SliderRow(i18n::Tr(Key::DofFocusX), &g_settings.dofFocusX, 0.0f, 1.0f, "%.2f", "DofFocusX", 0.5f,
              Help("Focus circle center X (0 = left, 1 = right).",
                   "焦点圆中心 X（0 = 左，1 = 右）。",
                   "フォーカス円の中心 X（0 = 左、1 = 右）。"));
    SliderRow(i18n::Tr(Key::DofFocusY), &g_settings.dofFocusY, 0.0f, 1.0f, "%.2f", "DofFocusY", 0.5f,
              Help("Focus circle center Y (0 = top, 1 = bottom).",
                   "焦点圆中心 Y（0 = 上，1 = 下）。",
                   "フォーカス円の中心 Y（0 = 上、1 = 下）。"));
    SliderRow(i18n::Tr(Key::DofFocusRadius), &g_settings.dofFocusRadius, 0.02f, 0.8f, "%.2f", "DofFocusRadius", 0.25f,
              Help("Clear area radius. Larger = more of the frame stays sharp.",
                   "清晰区域半径。越大越多的画面保持清晰。",
                   "クリア領域の半径。大きいほど広範囲がシャープ。"));
    SliderRow(i18n::Tr(Key::DofBlurScale), &g_settings.dofBlurScale, 0.2f, 4.0f, "%.2f", "DofBlurScale", 1.0f,
              Help("Blur radius multiplier.", "模糊半径倍率。", "ぼかし半径の倍率。"));
    TextDisabled(i18n::Tr(Key::DofTooltip));
}

void DrawLutSection()
{
    Section(i18n::Tr(Key::LutSection));

    bool lutDeactivated = false;
    if (g_api->InputText) {
        g_api->InputText(i18n::Tr(Key::LutPath), g_settings.lutPath, sizeof(g_settings.lutPath));
        lutDeactivated = g_api->ItemDeactivatedAfterEdit && g_api->ItemDeactivatedAfterEdit();
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button && g_api->Button(i18n::Tr3("Reset##LutPath", "重置##LutPath", "リセット##LutPath"))) {
        g_settings.lutPath[0] = '\0';
        ReloadLut();
        lutDeactivated = false;
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(i18n::Tr3("3D .cube LUT path. Reloaded when the field loses focus; the reset clears it.",
                         "3D .cube LUT 路径。输入框失焦时重新加载；重置按钮会清空。",
                         "3D .cube LUT のパス。フォーカスを外すと再読み込みし、リセットでクリアします。"));
    // Apply once the text field loses focus, not on every keystroke.
    if (lutDeactivated)
        ReloadLut();

    if (g_api->Button && g_api->Button(i18n::Tr(Key::LutReload)))
        ReloadLut();
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button && g_api->Button(i18n::Tr(Key::LutClear))) {
        g_settings.lutPath[0] = '\0';
        ReloadLut();
    }
    if (g_status[0])
        TextDisabled(g_status);
}

void DrawHdrSection()
{
    Section(i18n::Tr3("HDR (PQ)", "HDR (PQ)", "HDR (PQ)"));

    const char* hdrModes[] = {
        i18n::Tr3("Auto (recommended)", "自动（推荐）", "自動（推奨）"),
        i18n::Tr3("HDR10 PQ", "HDR10 PQ", "HDR10 PQ"),
        i18n::Tr3("AutoHDR", "自动 HDR", "オート HDR"),
        i18n::Tr3("SDR", "SDR", "SDR"),
    };
    int hdrMode = g_settings.hdrMode;
    if (hdrMode < 0 || hdrMode > 3)
        hdrMode = 0;
    if (g_api->Combo && g_api->Combo(i18n::Tr3("HDR mode", "HDR 模式", "HDR モード"), &hdrMode, hdrModes, 4, nullptr)) {
        g_settings.hdrMode = hdrMode;
        settings::SetInt("HdrMode", hdrMode);
        settings::SetBool("AutoHdr", hdrMode == 2); // legacy key
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button && g_api->Button(i18n::Tr3("Reset##HdrMode", "重置##HdrMode", "リセット##HdrMode"))) {
        g_settings.hdrMode = 0;
        settings::SetInt("HdrMode", 0);
        settings::SetBool("AutoHdr", false);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(i18n::Tr3("Auto follows the swap chain; HDR10 PQ / AutoHDR / SDR force a pipeline.",
                         "自动跟随交换链；HDR10 PQ / 自动 HDR / SDR 强制使用对应管线。",
                         "自動はスワップチェーンに追従。HDR10 PQ / オート HDR / SDR は明示的に選択します。"));

    SliderRow(i18n::Tr3("Paper white (nits)", "纸张白 (尼特)", "ペーパーホワイト (nit)"), &g_settings.hdrPaperWhite, 100.0f, 500.0f, "%.0f", "HdrPaperWhite", 203.0f,
              Help("HDR reference white in nits. Higher = brighter; 203 = neutral. SDR-in-HDR maps SDR white directly to this value.",
                   "HDR 参考白（尼特）。越高越亮；203 = 中性。SDR-in-HDR 会把 SDR 白直接映射到这个值。",
                   "HDR 基準白（nit）。高いほど明るくなります。203 = ニュートラル。SDR-in-HDR は SDR 白をこの値に直接マップします。"));
    SliderRow(i18n::Tr3("Peak nits (0 = auto)", "峰值尼特 (0 = 自动)", "ピーク nit (0 = 自動)"), &g_settings.hdrPeakNits, 0.0f, 4000.0f, "%.0f", "HdrPeakNits", 1000.0f,
              Help("Peak used by the tone map. 0 = display peak (auto); 1000 is the default HDR target.",
                   "色调映射使用的峰值。0 = 显示器峰值（自动）；1000 是默认 HDR 目标。",
                   "トーンマップのピーク。0 = 表示ピーク（自動）、1000 が既定の HDR ターゲットです。"));
    if (g_settings.hdrPeakNits <= 0.0f) {
        float peak = hooks::CachedDisplayPeakNits();
        char buf[96];
        if (peak >= 100.0f)
            snprintf(buf, sizeof(buf), i18n::Tr3("Auto: %.0f nits (display peak)", "自动：%.0f 尼特（显示器峰值）",
                                                 "自動：%.0f nit（表示ピーク）"),
                     peak);
        else
            snprintf(buf, sizeof(buf), "%s", i18n::Tr3("Auto: display peak", "自动：显示器峰值", "自動：表示ピーク"));
        TextDisabled(buf);
    }
    SliderRow(i18n::Tr3("Black point", "黑场", "黒レベル"), &g_settings.hdrBlack, 0.0f, 0.1f, "%.3f", "HdrBlack", 0.0f,
              Help("HDR black lift. Smoothed 0.15x, so small moves stay very gentle.",
                   "HDR 黑场提升。已做 0.15 倍平滑，小幅滑动非常柔和。",
                   "HDR 黒レベルの持ち上げ。0.15 倍に平滑化済みで、小さな操作は非常に控えめです。"));
    SliderRow(i18n::Tr3("Local tone map", "局部色调映射", "ローカルトーンマップ"), &g_settings.hdrLocal, 0.0f, 1.0f, "%.2f", "HdrLocal", 0.0f,
              Help("Local highlight compression strength.",
                   "局部高光压缩强度。",
                   "ローカルハイライト圧縮の強さ。"));
    SliderRow(i18n::Tr3("Local radius (px)", "局部半径 (像素)", "ローカル半径 (px)"), &g_settings.hdrLocalRadius, 1.0f, 16.0f, "%.0f", "HdrLocalRadius", 4.0f,
              Help("Radius for local tone map and AutoHDR analysis.",
                   "局部色调映射和 AutoHDR 分析的半径。",
                   "ローカルトーンマップと AutoHDR 解析の半径。"));
    SliderRow(i18n::Tr3("AutoHDR strength", "自动 HDR 强度", "オート HDR 強度"), &g_settings.autoHdrStrength, 0.0f, 1.0f, "%.2f", "AutoHdrStrength", 0.5f,
              Help("How much AutoHDR lifts dark/mid content. Start around 0.3–0.6.",
                   "AutoHDR 提亮暗部/中间调的程度。建议从 0.3–0.6 开始。",
                   "AutoHDR が暗部/中間調を持ち上げる量。0.3–0.6 程度から。"));
    SliderRow(i18n::Tr3("AutoHDR target", "自动 HDR 目标亮度", "オート HDR ターゲット"), &g_settings.autoHdrTarget, 0.10f, 0.30f, "%.2f", "AutoHdrTarget", 0.18f,
              Help("Paper-white-relative target key for AutoHDR. 0.18 is a neutral middle gray.",
                   "AutoHDR 的目标纸白相对亮度。0.18 是中性中灰。",
                   "AutoHDR のペーパーホワイト相対ターゲット。0.18 はニュートラルなミドルグレー。"));
    SliderRow(i18n::Tr3("Gamut mapping", "色域映射", "色域マッピング"), &g_settings.gamutMap, 0.0f, 1.0f, "%.2f", "GamutMap", 1.0f,
              Help("Hue/luma-preserving compression of out-of-gamut colours. SDR-in-HDR also converts BT.709 to BT.2020, so SDR no longer looks oversaturated.",
                   "对超出色域的颜色做保色相、保亮度压缩。SDR-in-HDR 还会把 BT.709 转到 BT.2020，SDR 不再过饱和。",
                   "色域外の色を色相・輝度を保って圧縮します。SDR-in-HDR では BT.709 を BT.2020 に変換し、過飽和を防ぎます。"));

    const char* modeNote = i18n::Tr3("Auto: HDR10 PQ on PQ, scRGB on float, SDR on UNORM.",
                                     "自动：PQ 用 HDR10 PQ，浮点用 scRGB，UNORM 用 SDR。",
                                     "自動：PQ は HDR10 PQ、浮動小数点は scRGB、UNORM は SDR。");
    if (g_settings.hdrMode == 1)
        modeNote = i18n::Tr3("Native HDR: PQ on HDR10, scRGB on float; falls back to SDR on UNORM.",
                             "原生 HDR：HDR10 用 PQ，浮点用 scRGB；UNORM 回退到 SDR。",
                             "ネイティブ HDR：HDR10 は PQ、浮動小数点は scRGB。UNORM は SDR にフォールバック。");
    else if (g_settings.hdrMode == 2)
        modeNote = i18n::Tr3("Local adaptive HDR expansion; HDR10/scRGB only; falls back to SDR on UNORM.",
                             "局部自适应 HDR 扩展；仅 HDR10/scRGB；UNORM 回退到 SDR。",
                             "局所適応 HDR 拡張。HDR10/scRGB のみ。UNORM は SDR にフォールバック。");
    else if (g_settings.hdrMode == 3)
        modeNote = i18n::Tr3("Treat the frame as sRGB SDR; on HDR10/scRGB it re-encodes into the HDR container.",
                             "把画面当作 sRGB SDR；在 HDR10/scRGB 上会重新编码到 HDR 容器。",
                             "フレームを sRGB SDR として扱い、HDR10/scRGB では HDR コンテナに再エンコードします。");
    TextDisabled(modeNote);
}

void DrawLanguageSection()
{
    Section(i18n::Tr3("Language", "语言", "言語"));

    const bool ready = g_optiFontReadyAtLaunch;
    const char* items[4] = {
        i18n::Tr3("Auto", "自动", "自動"),
        "English",
        ready ? "中文" : "Chinese",
        ready ? "日本語" : "Japanese",
    };
    int sel = g_settings.language;
    if (sel < 0 || sel > 3)
        sel = 0;
    if (g_api->Combo && g_api->Combo("##cfx_lang", &sel, items, 4, nullptr)) {
        g_settings.language = sel;
        settings::SetInt("Language", sel);
        i18n::SetLanguage(static_cast<i18n::Lang>(sel));
        i18n::SetCjkAvailable(ready);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    if (g_api->Button && g_api->Button(i18n::Tr3("Reset##Language", "重置##Language", "リセット##Language"))) {
        g_settings.language = 0;
        settings::SetInt("Language", 0);
        i18n::SetLanguage(i18n::Lang::Auto);
        i18n::SetCjkAvailable(ready);
    }
    if (g_api->SameLine)
        g_api->SameLine();
    HelpMarker(i18n::Tr3("UI language. Auto follows Windows; CJK needs a font in OptiScaler.ini.",
                         "界面语言。自动跟随 Windows；中日文需要 OptiScaler.ini 里的字体。",
                         "UI 言語。自動は Windows に追従。CJK は OptiScaler.ini のフォントが必要です。"));

    if (!ready) {
        TextColored(0.95f, 0.78f, 0.25f, 1.0f,
                    i18n::Tr3("OptiScaler's built-in font has Latin glyphs only. Configure "
                              "[Menu] TTFFontPath in OptiScaler.ini and restart to display this language.",
                              "OptiScaler 内置字体只有拉丁字形。请配置 OptiScaler.ini 的 [Menu] TTFFontPath 并重启游戏以显示该语言。",
                              "OptiScaler の内蔵フォントはラテン文字のみです。OptiScaler.ini の [Menu] TTFFontPath を設定してゲームを再起動してください。"));
        if (g_api->Button && g_api->Button(i18n::Tr3("Configure CJK Font in OptiScaler.ini",
                                                     "在 OptiScaler.ini 中配置 CJK 字体",
                                                     "OptiScaler.ini にCJKフォントを設定"))) {
            g_fontError.clear();
            // Resolve Auto to the actual system language so a Japanese Windows
            // gets Yu Gothic rather than a Chinese-only font.
            const int target = static_cast<int>(i18n::Language());
            ConfigureCjkFont(target >= 2 ? target : 2, g_fontError);
            if (g_fontError.empty())
                g_fontConfiguredPendingRestart = true;
        }
        if (g_fontConfiguredPendingRestart) {
            TextColored(0.45f, 0.85f, 0.45f, 1.0f,
                        i18n::Tr3("Updated OptiScaler.ini ([Menu] TTFFontPath). Restart the game to display non-Latin text.",
                                  "已更新 OptiScaler.ini（[Menu] TTFFontPath）。重启游戏即可显示中文。",
                                  "OptiScaler.ini（[Menu] TTFFontPath）を更新しました。ゲームを再起動すると日本語が表示されます。"));
        }
        if (!g_fontError.empty())
            TextColored(0.95f, 0.45f, 0.45f, 1.0f, g_fontError.c_str());
    } else {
        TextDisabled(i18n::Tr3("CJK font loaded from OptiScaler.ini.",
                               "已从 OptiScaler.ini 加载 CJK 字体。",
                               "OptiScaler.ini からCJKフォントを読み込みました。"));
    }
}

void DrawOtherSection()
{
    Section(i18n::Tr(Key::OtherSection));

    CheckboxRow(i18n::Tr3("sRGB input (UNORM swap chain)", "sRGB 输入 (UNORM 交换链)", "sRGB 入力 (UNORM スワップチェーン)"),
                &g_settings.srgbInput, "SrgbInput", false,
                i18n::Tr3("Only for R8G8B8A8_UNORM games whose output is sRGB-encoded. _SRGB formats are already converted by the GPU.",
                          "仅用于输出为 sRGB 编码的 R8G8B8A8_UNORM 游戏。_SRGB 格式已由 GPU 转换。",
                          "出力が sRGB エンコードされた R8G8B8A8_UNORM のゲーム向け。_SRGB 形式は GPU が既に変換しています。"));

    CheckboxRow(i18n::Tr3("Filter once per frame (FG dedup)", "每帧只过滤一次 (FG 去重)", "1フレーム1回のみフィルタ (FG 重複除去)"),
                &g_settings.fgDedup, "FgDedup", true,
                i18n::Tr3("Skips a repeat present of the same back buffer within 1 ms. Keeps frame generation from paying the filter cost twice.",
                          "跳过 1 毫秒内对同一后台缓冲区的重复 Present。避免帧生成重复支付滤镜开销。",
                          "1ms 以内に同じバックバッファが再 Present された場合にスキップします。フレーム生成でフィルタコストを二重に払わないようにします。"));

    CheckboxRow(i18n::Tr3("GPU timing (D3D11/D3D12)", "GPU 计时 (D3D11/D3D12)", "GPU タイミング (D3D11/D3D12)"),
                &g_settings.gpuTiming, "GpuTiming", false,
                i18n::Tr3("Reads timestamp queries once the GPU finishes the frame. The last total filter time is shown below.",
                          "GPU 完成一帧后读取时间戳查询，下方显示最近一次滤镜总耗时。",
                          "GPU がフレームを完了した後にタイムスタンプクエリを読み取ります。直近のフィルター合計時間を下に表示します。"));
    {
        char gpu[96];
        const float gpuMs = filter::GpuTimingMs();
        if (!filter::GpuTimingSupported())
            snprintf(gpu, sizeof(gpu), "%s",
                     i18n::Tr3("GPU timing: N/A on this backend", "GPU 计时：此渲染后端不支持",
                               "GPU タイミング：このバックエンドでは未対応"));
        else if (gpuMs > 0.0f)
            snprintf(gpu, sizeof(gpu), "GPU: %.2f ms", gpuMs);
        else
            snprintf(gpu, sizeof(gpu), "%s",
                     i18n::Tr3("GPU timing: waiting for a filtered frame", "GPU 计时：等待滤镜绘制首帧",
                               "GPU タイミング：フィルター初回フレーム待機中"));
        TextDisabled(gpu);
    }

    // The tab has no F12/standalone entry: OptiScaler's menu font is Latin-only
    // unless [Menu] TTFFontPath points at a CJK font (see DrawLanguageSection).
    DrawLanguageSection();

    long hooked = hooks::HookedSwapChainCount();
    char buf[160];
    if (hooked > 0) {
        snprintf(buf, sizeof(buf), i18n::Tr(Key::StatusHooked), static_cast<int>(hooked));
        TextDisabled(buf);
    } else {
        TextDisabled(i18n::Tr(Key::StatusNoSwapchain));
    }

    snprintf(buf, sizeof(buf), "%s: %s", i18n::Tr3("Version", "版本", "バージョン"), CFX_VERSION);
    TextDisabled(buf);
    snprintf(buf, sizeof(buf), "%s: %s", i18n::Tr3("INI", "INI", "INI"), settings::IniPath());
    TextDisabled(buf);
}

void DrawTab(void*)
{
    if (!g_api || !g_active)
        return;

    EnsureStartupLogged();

    // Snapshot the font state BEFORE TickFontGuard can write the INI. If it
    // writes the font now, OptiScaler only loads it on the next launch, so this
    // session must stay English to avoid missing-glyph boxes.
    static bool fontReadyComputed = false;
    if (!fontReadyComputed) {
        fontReadyComputed = true;
        g_optiFontReadyAtLaunch = OptiFontReady();
        logg::Write("opti_menu: CJK font ready at first draw=%d (language=%d)",
                    g_optiFontReadyAtLaunch ? 1 : 0, g_settings.language);
    }

    TickFontGuard();
    // OptiScaler's atlas and the standalone atlas are separate; this tab can
    // only use CJK glyphs when OptiScaler loaded the configured TTF.
    i18n::SetLanguage(static_cast<i18n::Lang>(g_settings.language));
    i18n::SetCjkAvailable(g_optiFontReadyAtLaunch);

    // Advance the preset crossfade before the sliders read g_settings.
    TickLookTransition();

    try {
        Section(i18n::Tr(Key::Title));

        CheckboxRow(i18n::Tr(Key::EnableFilters), &g_settings.enabled, "Enable", true,
                    i18n::Tr(Key::EnableTooltip));
        if (!g_settings.enabled && filter::GuardTripped()) {
            TextColored(1.0f, 0.65f, 0.10f, 1.0f,
                        i18n::Tr3("Filters were turned off because the previous session ended while they were "
                                  "active. Enable them again.",
                                  "上次会话在滤镜开启时结束，已自动关闭滤镜。请重新勾选“启用相机滤镜”。",
                                  "前回のセッションがフィルター有効のまま終了したため、自動でオフになりました。"
                                  "もう一度有効にしてください。"));
        } else if (g_settings.enabled) {
            filter::ClearGuardTripped();
        }
        RuntimeStatusLine();

        // Presets ----------------------------------------------------------
        Section(i18n::Tr(Key::PresetSection));
        const char* presets[kPresetCount];
        for (int i = 0; i < kPresetCount; ++i)
            presets[i] = i18n::Tr(kPresets[i].name);
        if (g_api->Combo && g_api->Combo("##preset", &g_presetSelection, presets, kPresetCount, nullptr)) {
            if (g_presetSelection >= 0 && g_presetSelection < kPresetCount)
                ApplyPreset(kPresets[g_presetSelection]);
        }
        if (g_api->SameLine)
            g_api->SameLine();
        HelpMarker(i18n::Tr(Key::PresetTooltip));
        TextDisabled(i18n::Tr(Key::PresetTooltip));
        TextDisabled(i18n::Tr3("Hold F10 to compare before/after",
                               "按住 F10 对比滤镜前后", "F10 を押している間はフィルター前後を比較"));
        if (g_api->Button && g_api->Button(i18n::Tr3("Save current as Custom", "保存为自定义预设",
                                                     "現在の設定をカスタムに保存"))) {
            filter::SaveCustomPreset();
            snprintf(g_status, sizeof(g_status), "%s",
                     i18n::Tr3("Saved to Custom", "已保存到自定义预设", "カスタムに保存しました"));
        }

        if (g_api->Button && g_api->Button(i18n::Tr(Key::SaveSettings))) {
            filter::SaveSettingsToIni();
            snprintf(g_status, sizeof(g_status), "%s", i18n::Tr(Key::SaveDone));
        }
        if (g_api->SameLine)
            g_api->SameLine();
        if (g_api->Button && g_api->Button(i18n::Tr3("Reset all", "全部重置", "すべてリセット"))) {
            filter::ResetToDefaults();
            g_presetSelection = 0;
            snprintf(g_status, sizeof(g_status), "%s", i18n::Tr(Key::ResetDone));
        }
        if (g_status[0])
            TextDisabled(g_status);

        // ReShade-style order: output/HDR -> color/tonemap -> sharpen ->
        // clarity/deband -> bloom/DoF -> vignette/grain -> LUT -> misc.
        DrawHdrSection();
        DrawColorSection();
        DrawAdvancedColorSection();
        DrawSharpenSection();
        DrawClaritySection();
        DrawDebandSection();
        DrawBloomSection();
        DrawDofSection();
        DrawVignetteSection();
        DrawGrainSection();
        DrawHudSection();
        DrawLutSection();
        DrawOtherSection();
    } catch (...) {
        // A widget must never take the game down.
    }
}

bool HasRequiredApi(const OptiPluginApi* api)
{
    return api && OPTI_API_HAS(api, RegisterTab) && OPTI_API_HAS(api, Section) &&
           OPTI_API_HAS(api, SameLine) && OPTI_API_HAS(api, ItemTooltip) &&
           OPTI_API_HAS(api, ItemDeactivatedAfterEdit) && OPTI_API_HAS(api, TextDisabled) &&
           OPTI_API_HAS(api, Button) && OPTI_API_HAS(api, Checkbox) && OPTI_API_HAS(api, SliderFloat) &&
           OPTI_API_HAS(api, Combo) && OPTI_API_HAS(api, InputText) && OPTI_API_HAS(api, ColorEdit);
}

} // namespace

void CancelPresetTransition()
{
    g_lookActive = false;
}

void Tick()
{
    EnsureStartupLogged();
    // DrawTab only runs while the tab is visible. Tick the preset crossfade
    // from the present hook too, so a preset applied right before closing the
    // menu does not freeze halfway.
    TickLookTransition();
}

bool Register(const OptiPluginApi* api, OptiPlugin* plugin)
{
    if (g_active)
        return true;
    if (!plugin || !HasRequiredApi(api))
        return false;

    g_api = api;
    g_plugin = plugin;

    // Keep everything OptiScaler stores for the sidebar ASCII. Some OptiScaler
    // builds/menu fonts draw the tab header with a font that has no CJK glyphs,
    // so a localized label can end up blank and the tab becomes unclickable.
    // The tab content itself is still localized.
    const bool ok = api->RegisterTab(
        plugin, "Camera Filters",
        "ReShade-style camera filters: color, sharpen, vignette, grain, bloom, DoF, LUT",
        &DrawTab, nullptr);
    if (!ok) {
        g_api = nullptr;
        g_plugin = nullptr;
        return false;
    }

    g_active = true;
    return true;
}

bool Active()
{
    return g_active;
}

} // namespace opti_menu
} // namespace cfx
