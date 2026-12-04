// CameraFilters - standalone ImGui menu (F12 toggle), bilingual.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_dx12.h"
#include "backends/imgui_impl_vulkan.h"

#include "filter.h"
#include "i18n.h"
#include "opti_menu.h"
#include "presets.h"
#include "settings.h"
#include "hooks.h"
#include "logg.h"

// ImGui 1.9x intentionally comments this declaration out (it drags <windows.h>
// into the header), so forward declare it here.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandlerEx(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                                               ImGuiIO& io);

namespace cfx {

// The one shared settings instance (declared extern in filter.h).
Settings g_settings;

namespace menu {

namespace {

HWND g_hwnd = nullptr;
bool g_initialized = false;
bool g_open = false;
bool g_standaloneEnabled = true;
ImGuiContext* g_ctx = nullptr;
ImGuiIO* g_io = nullptr;
// Recursive because ImGui_ImplWin32_WndProcHandlerEx calls ReleaseCapture()
// on mouse release, synchronously reentering MenuWndProc with WM_CAPTURECHANGED.
std::recursive_mutex g_inputMutex;
std::atomic<bool> g_wantCaptureMouse{ false };
std::atomic<bool> g_wantCaptureKeyboard{ false };
RenderApi g_activeBackend = RenderApi::None;
void* g_backendOwner = nullptr;
void (*g_backendShutdown)(void*) = nullptr;
WNDPROC g_origWndProc = nullptr;
char g_lutStatus[512] = { 0 };
// True when SetupFonts merged a CJK font into the standalone atlas. The
// OptiScaler tab has its own readiness flag (its font belongs to OptiScaler).
bool g_standaloneCjk = false;
int g_presetSel = 0;

// Presets live in presets.h so the OptiScaler tab and this menu cannot drift.
void ApplyPreset(const Preset& p)
{
    // A standalone-menu preset must not be overwritten by a tab crossfade
    // that happened to still be running.
    cfx::opti_menu::CancelPresetTransition();

    Preset actual = p;
    if (p.name == i18n::Key::PresetCustom)
        filter::LoadCustomPreset(actual);

    g_settings.exposure = actual.exposure;
    g_settings.temperature = actual.temperature;
    g_settings.tint = actual.tint;
    g_settings.brightness = actual.brightness;
    g_settings.contrast = actual.contrast;
    g_settings.saturation = actual.saturation;
    g_settings.gamma = actual.gamma;
    g_settings.sharpenAmount = actual.sharpen;
    g_settings.vignetteStrength = actual.vignette;
    g_settings.grainAmount = actual.grain;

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
}

// ---------------------------------------------------------------------------
// LUT
// ---------------------------------------------------------------------------
void ReloadLut()
{
    if (!g_settings.lutPath[0]) {
        filter::ClearLut();
        snprintf(g_lutStatus, sizeof(g_lutStatus), "%s", i18n::Tr(i18n::Key::LutCleared));
        settings::SetString("LutPath", g_settings.lutPath);
        return;
    }
    char err[512] = { 0 };
    if (filter::LoadLutFromFile(g_settings.lutPath, err, sizeof(err))) {
        snprintf(g_lutStatus, sizeof(g_lutStatus), "%s", i18n::Tr(i18n::Key::LutLoaded));
    } else {
        snprintf(g_lutStatus, sizeof(g_lutStatus), "%s%s", i18n::Tr(i18n::Key::LutLoadFailed), err);
    }
    settings::SetString("LutPath", g_settings.lutPath);
}

// ---------------------------------------------------------------------------
// Fonts
// ---------------------------------------------------------------------------
bool FileExistsW(const wchar_t* path)
{
    return path && *path && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

// Pick a system CJK font matching the selected language.
// Independent CameraFilters implementation; the OptiScaler.ini font workflow is
// inspired by OpenRR-ASI (no OpenRR-ASI code is included).
std::wstring PickCjkFontW(int language)
{
    wchar_t winDir[MAX_PATH] = {};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::wstring dir = std::wstring(winDir) + L"\\Fonts\\";

    static const wchar_t* kChinese[] = { L"msyh.ttc", L"msyhbd.ttc", L"simhei.ttf", L"simsun.ttc", nullptr };
    static const wchar_t* kJapanese[] = { L"YuGothR.ttc", L"YuGothM.ttc", L"meiryo.ttc", L"msgothic.ttc",
                                          L"msmincho.ttc", nullptr };
    static const wchar_t* kAny[] = { L"msyh.ttc", L"simhei.ttf", L"msgothic.ttc", L"malgun.ttf", L"simsun.ttc",
                                     nullptr };

    const wchar_t** lists[3] = {
        language == 3 ? kJapanese : kChinese,
        language == 3 ? kChinese : kJapanese,
        kAny,
    };
    for (const wchar_t** list : lists) {
        for (int i = 0; list[i]; ++i) {
            const std::wstring path = dir + list[i];
            if (FileExistsW(path.c_str()))
                return path;
        }
    }
    return {};
}

void SetupFonts()
{
    // The standalone overlay owns its ImGui context, so it can merge a real
    // CJK font into the built-in bitmap font. The OptiScaler tab cannot do
    // this and relies on [Menu] TTFFontPath instead (see opti_menu.cpp).
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->AddFontDefault();

    bool cjk = false;
    const int lang = static_cast<int>(i18n::Language());
    if (lang >= 2) {
        const std::wstring wide = PickCjkFontW(lang);
        if (!wide.empty()) {
            char path[1024] = {};
            WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, path, sizeof(path), nullptr, nullptr);
            // Use the CJK font as a complete replacement (these fonts also carry
            // Latin glyphs). MergeMode is not allowed on top of AddFontDefault
            // with an explicit size in current ImGui and asserts in debug.
            ImFont* font = io.Fonts->AddFontFromFileTTF(
                path, 17.0f, nullptr,
                lang == 3 ? io.Fonts->GetGlyphRangesJapanese()
                          : io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
            if (font) {
                io.FontDefault = font;
                cjk = true;
                logg::Write("menu: using CJK font %s", path);
            }
        }
    }
    g_standaloneCjk = cjk;
}

// ---------------------------------------------------------------------------
// Window proc hook: feed ImGui, swallow input while the menu wants it
// ---------------------------------------------------------------------------
LRESULT CALLBACK MenuWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    bool initialized = false;
    {
        std::lock_guard<std::recursive_mutex> lk(g_inputMutex);
        if (g_initialized && g_io) {
            initialized = true;
            // Use WndProcHandlerEx so the window thread never mutates the
            // process-wide GImGui pointer while the render thread is drawing.
            ImGui_ImplWin32_WndProcHandlerEx(hWnd, msg, wParam, lParam, *g_io);
        }
    }
    if (initialized && g_open) {
        const bool isMouse = msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST;
        const bool isKey = msg >= WM_KEYFIRST && msg <= WM_KEYLAST;
        if ((isMouse && g_wantCaptureMouse.load(std::memory_order_relaxed)) ||
            (isKey && g_wantCaptureKeyboard.load(std::memory_order_relaxed))) {
            return 0;
        }
    }
    return g_origWndProc ? CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam)
                         : DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Menu drawing
// ---------------------------------------------------------------------------
void Slider(const char* label, float* value, float minValue, float maxValue, const char* fmt, const char* key)
{
    ImGui::SliderFloat(label, value, minValue, maxValue, fmt);
    if (ImGui::IsItemDeactivatedAfterEdit())
        settings::SetFloat(key, *value);
}

void DrawRuntimeStatusLine()
{
    // The crash-guard warning already explains the disabled case.
    if (!g_settings.enabled && filter::GuardTripped())
        return;

    const auto state = filter::RuntimeStatus();
    ImVec4 color(0.65f, 0.65f, 0.65f, 1.0f);
    const char* text = nullptr;
    switch (state) {
    case filter::RuntimeState::Running:
        color = ImVec4(0.35f, 0.85f, 0.45f, 1.0f);
        text = i18n::Tr3("Filter is running", "滤镜运行中", "フィルター動作中");
        break;
    case filter::RuntimeState::Disabled:
        text = i18n::Tr3("Filter is off", "滤镜已关闭", "フィルターはオフです");
        break;
    case filter::RuntimeState::Comparing:
        color = ImVec4(0.35f, 0.65f, 1.0f, 1.0f);
        text = i18n::Tr3("Comparing (filter bypassed)", "对比中（滤镜已旁路）",
                         "比較中（フィルター一時停止）");
        break;
    case filter::RuntimeState::WaitingForSwapchain:
        color = ImVec4(1.0f, 0.65f, 0.10f, 1.0f);
        text = i18n::Tr3("Waiting for the game swapchain", "等待游戏交换链", "ゲームのスワップチェーン待機中");
        break;
    case filter::RuntimeState::WaitingForFirstFrame:
        color = ImVec4(1.0f, 0.65f, 0.10f, 1.0f);
        text = i18n::Tr3("Waiting for the first filtered frame", "等待滤镜首帧", "フィルター初回フレーム待機中");
        break;
    case filter::RuntimeState::PipelineFailed:
        color = ImVec4(1.0f, 0.30f, 0.30f, 1.0f);
        text = i18n::Tr3("Filter pipeline failed - see log", "滤镜管线失败，请查看日志",
                         "パイプライン失敗（ログ参照）");
        break;
    }
    if (text)
        ImGui::TextColored(color, "%s", text);
}

void DrawMenu()
{
    using i18n::Key;
    // The standalone atlas and OptiScaler's atlas are independent; make sure
    // Tr() reflects this overlay's glyph coverage while we draw.
    i18n::SetCjkAvailable(g_standaloneCjk);
    ImGui::SetNextWindowSize(ImVec2(460, 560), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(60, 60), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(i18n::Tr(Key::Title), &g_open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }

    bool enabled = g_settings.enabled;
    if (ImGui::Checkbox(i18n::Tr(Key::EnableFilters), &enabled)) {
        g_settings.enabled = enabled;
        settings::SetBool("Enable", enabled);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", i18n::Tr(Key::EnableTooltip));
    if (!g_settings.enabled && filter::GuardTripped())
        ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.10f, 1.0f), "%s",
                           i18n::Tr3("Filters were turned off because the previous session ended while they "
                                     "were active. Enable them again.",
                                     "上次会话在滤镜开启时结束，已自动关闭滤镜。请重新勾选“启用相机滤镜”。",
                                     "前回のセッションがフィルター有効のまま終了したため、自動でオフになりました。"
                                     "もう一度有効にしてください。"));
    else if (g_settings.enabled)
        filter::ClearGuardTripped();
    DrawRuntimeStatusLine();

    // Presets --------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::PresetSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        const char* presetNames[kPresetCount];
        for (int i = 0; i < kPresetCount; ++i)
            presetNames[i] = i18n::Tr(kPresets[i].name);
        if (ImGui::Combo("##preset", &g_presetSel, presetNames, kPresetCount)) {
            if (g_presetSel >= 0 && g_presetSel < kPresetCount)
                ApplyPreset(kPresets[g_presetSel]);
        }
        ImGui::TextDisabled("%s", i18n::Tr(Key::PresetTooltip));
        ImGui::TextDisabled("%s", i18n::Tr3("Hold F10 to compare before/after",
                                            "按住 F10 对比滤镜前后", "F10 を押している間はフィルター前後を比較"));
        if (ImGui::Button(i18n::Tr3("Save current as Custom", "保存为自定义预设",
                                    "現在の設定をカスタムに保存"))) {
            filter::SaveCustomPreset();
            SetStatus(i18n::Tr3("Saved to Custom", "已保存到自定义预设", "カスタムに保存しました"));
        }
    }

    // Color ----------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::ColorSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        Slider(i18n::Tr(Key::Exposure), &g_settings.exposure, -3.0f, 3.0f, "%.2f", "Exposure");
        Slider(i18n::Tr(Key::Temperature), &g_settings.temperature, -1.0f, 1.0f, "%.2f", "Temperature");
        Slider(i18n::Tr(Key::Tint), &g_settings.tint, -1.0f, 1.0f, "%.2f", "Tint");
        Slider(i18n::Tr(Key::Brightness), &g_settings.brightness, -1.0f, 1.0f, "%.2f", "Brightness");
        Slider(i18n::Tr(Key::Contrast), &g_settings.contrast, 0.0f, 2.0f, "%.2f", "Contrast");
        Slider(i18n::Tr(Key::Saturation), &g_settings.saturation, 0.0f, 2.0f, "%.2f", "Saturation");
        Slider(i18n::Tr(Key::Gamma), &g_settings.gamma, 0.5f, 2.0f, "%.2f", "Gamma");
    }

    // Sharpen ----------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::SharpenSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        Slider(i18n::Tr(Key::SharpenAmount), &g_settings.sharpenAmount, 0.0f, 5.0f, "%.2f", "SharpenAmount");
        Slider(i18n::Tr(Key::SharpenRadius), &g_settings.sharpenRadius, 1.0f, 3.0f, "%.1f", "SharpenRadius");
        ImGui::TextDisabled("%s", i18n::Tr(Key::SharpenTooltip));
    }

    // Vignette ----------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::VignetteSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        Slider(i18n::Tr(Key::VignetteStrength), &g_settings.vignetteStrength, 0.0f, 1.0f, "%.2f", "VignetteStrength");
        Slider(i18n::Tr(Key::VignetteRadius), &g_settings.vignetteRadius, 0.2f, 1.5f, "%.2f", "VignetteRadius");
        ImGui::ColorEdit3(i18n::Tr(Key::VignetteColor), g_settings.vignetteColor);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            settings::SetFloat("VignetteR", g_settings.vignetteColor[0]);
            settings::SetFloat("VignetteG", g_settings.vignetteColor[1]);
            settings::SetFloat("VignetteB", g_settings.vignetteColor[2]);
        }
    }

    // Grain --------------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::GrainSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        Slider(i18n::Tr(Key::GrainAmount), &g_settings.grainAmount, 0.0f, 0.5f, "%.3f", "GrainAmount");
        ImGui::TextDisabled("%s", i18n::Tr(Key::GrainTooltip));
    }

    // Bloom ---------------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::BloomSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        bool b = g_settings.bloomEnabled;
        if (ImGui::Checkbox(i18n::Tr(Key::BloomEnable), &b)) {
            g_settings.bloomEnabled = b;
            settings::SetBool("BloomEnable", b);
        }
        Slider(i18n::Tr(Key::BloomThreshold), &g_settings.bloomThreshold, 0.5f, 3.0f, "%.2f", "BloomThreshold");
        Slider(i18n::Tr(Key::BloomIntensity), &g_settings.bloomIntensity, 0.0f, 1.5f, "%.2f", "BloomIntensity");
        Slider(i18n::Tr(Key::BloomRadius), &g_settings.bloomRadius, 0.5f, 3.0f, "%.2f", "BloomRadius");
    }

    // Depth of field -------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::DofSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        bool b = g_settings.dofEnabled;
        if (ImGui::Checkbox(i18n::Tr(Key::DofEnable), &b)) {
            g_settings.dofEnabled = b;
            settings::SetBool("DofEnable", b);
        }
        Slider(i18n::Tr(Key::DofStrength), &g_settings.dofStrength, 0.0f, 1.0f, "%.2f", "DofStrength");
        Slider(i18n::Tr(Key::DofFocusX), &g_settings.dofFocusX, 0.0f, 1.0f, "%.2f", "DofFocusX");
        Slider(i18n::Tr(Key::DofFocusY), &g_settings.dofFocusY, 0.0f, 1.0f, "%.2f", "DofFocusY");
        Slider(i18n::Tr(Key::DofFocusRadius), &g_settings.dofFocusRadius, 0.02f, 0.8f, "%.2f", "DofFocusRadius");
        Slider(i18n::Tr(Key::DofBlurScale), &g_settings.dofBlurScale, 0.2f, 4.0f, "%.2f", "DofBlurScale");
        ImGui::TextDisabled("%s", i18n::Tr(Key::DofTooltip));
    }

    // HDR10 (PQ) tone mapping -------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr3("HDR (PQ)", "HDR (PQ)", "HDR (PQ)"), ImGuiTreeNodeFlags_DefaultOpen)) {
        const char* hdrModes[] = {
            i18n::Tr3("Auto (recommended)", "自动（推荐）", "自動（推奨）"),
            i18n::Tr3("HDR10 PQ", "HDR10 PQ", "HDR10 PQ"),
            i18n::Tr3("AutoHDR", "自动 HDR", "オート HDR"),
            i18n::Tr3("SDR", "SDR", "SDR"),
        };
        int hdrMode = g_settings.hdrMode;
        if (hdrMode < 0 || hdrMode > 3)
            hdrMode = 0;
        if (ImGui::Combo(i18n::Tr3("HDR mode", "HDR 模式", "HDR モード"), &hdrMode, hdrModes, 4)) {
            g_settings.hdrMode = hdrMode;
            settings::SetInt("HdrMode", hdrMode);
            settings::SetBool("AutoHdr", hdrMode == 2); // legacy key
        }

        Slider(i18n::Tr3("Paper white (nits)", "纸张白 (尼特)", "ペーパーホワイト (nit)"),
               &g_settings.hdrPaperWhite, 100.0f, 500.0f, "%.0f", "HdrPaperWhite");
        Slider(i18n::Tr3("Peak nits (0 = auto)", "峰值尼特 (0 = 自动)", "ピーク nit (0 = 自動)"),
               &g_settings.hdrPeakNits, 0.0f, 4000.0f, "%.0f", "HdrPeakNits");
        Slider(i18n::Tr3("Black point", "黑场", "黒レベル"),
               &g_settings.hdrBlack, 0.0f, 0.1f, "%.3f", "HdrBlack");
        Slider(i18n::Tr3("Local tone map", "局部色调映射", "ローカルトーンマップ"),
               &g_settings.hdrLocal, 0.0f, 1.0f, "%.2f", "HdrLocal");
        Slider(i18n::Tr3("Local radius (px)", "局部半径 (像素)", "ローカル半径 (px)"),
               &g_settings.hdrLocalRadius, 1.0f, 16.0f, "%.0f", "HdrLocalRadius");

        Slider(i18n::Tr3("AutoHDR strength", "自动 HDR 强度", "オート HDR 強度"),
               &g_settings.autoHdrStrength, 0.0f, 1.0f, "%.2f", "AutoHdrStrength");
        Slider(i18n::Tr3("AutoHDR target", "自动 HDR 目标亮度", "オート HDR ターゲット"),
               &g_settings.autoHdrTarget, 0.10f, 0.30f, "%.2f", "AutoHdrTarget");
        Slider(i18n::Tr3("Gamut mapping", "色域映射", "色域マッピング"),
               &g_settings.gamutMap, 0.0f, 1.0f, "%.2f", "GamutMap");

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
        ImGui::TextDisabled("%s", modeNote);
    }

    // UI / HUD --------------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr3("UI / HUD", "界面 / HUD", "UI / HUD"),
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::Checkbox(i18n::Tr3("Protect HUD / UI", "保护 HUD / 界面", "HUD / UI を保護"),
                            &g_settings.hudProtectEnabled))
            settings::SetBool("HudProtectEnable", g_settings.hudProtectEnabled);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", i18n::Tr3(
                "Keeps text, icons and the edge HUD out of grading/sharpening/grain/vignette/DoF.",
                "让文字、图标和边缘 HUD 不参与调色、锐化、颗粒、暗角和景深。",
                "文字・アイコン・端の HUD を調色・シャープ・グレイン・ビネット・DoF から除外します。"));
        Slider(i18n::Tr3("HUD strength", "HUD 保护强度", "HUD 保護の強さ"),
               &g_settings.hudProtect, 0.0f, 1.0f, "%.2f", "HudProtect");
        Slider(i18n::Tr3("HUD edge band", "HUD 边缘带", "HUD エッジ帯"),
               &g_settings.hudMargin, 0.0f, 0.25f, "%.2f", "HudMargin");
        if (ImGui::Checkbox(i18n::Tr3("Edge HUD also skips the grade", "边缘 HUD 也跳过调色", "端の HUD も調色から除外"),
                            &g_settings.hudGradeEdges))
            settings::SetBool("HudGradeEdges", g_settings.hudGradeEdges);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", i18n::Tr3(
                "Off: no ungraded border. On: big flat HUD panels keep their colour, but a soft frame can show.",
                "关闭：没有未调色边框。开启：大块 HUD 面板保留原色，但可能出现一圈柔和边框。",
                "オフ：未調色の枠なし。オン：大きな HUD パネルは元の色を保ちますが、柔らかい枠が出ることがあります。"));
    }
    if (ImGui::Checkbox(i18n::Tr3("Half-rate HUD mask", "半分辨率 HUD 遮罩", "HUD マスクを半解像度で"),
                        &g_settings.hudHalfRes))
        settings::SetBool("HudHalfRes", g_settings.hudHalfRes);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", i18n::Tr3(
            "Samples the mask on a 2x texel grid: softer and less sensitive to single-pixel UI.",
            "以 2 倍像素间隔计算遮罩：更柔和，对单像素 UI 不敏感。",
            "2 倍のテクセル間隔でマスクを計算します。より滑らかで単一ピクセルの UI に敏感になりにくくなります。"));
    if (ImGui::Checkbox(i18n::Tr3("Show HUD mask (debug)", "显示 HUD 遮罩（调试）", "HUD マスクを表示（デバッグ）"),
                        &g_settings.hudDebug))
        settings::SetBool("HudDebug", g_settings.hudDebug);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", i18n::Tr3(
            "Outputs the mask instead of the graded frame: red = text/icon, green = spatial, blue = edge band.",
            "输出遮罩而不是调色画面：红 = 文字/图标，绿 = 空间，蓝 = 边缘带。",
            "調色済み画面の代わりにマスクを出力します。赤 = 文字/アイコン、緑 = 空間、青 = エッジバンド。"));

    // LUT -------------------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::LutSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        bool edited = ImGui::InputText(i18n::Tr(Key::LutPath), g_settings.lutPath, sizeof(g_settings.lutPath));
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", i18n::Tr(Key::LutTooltip));
        if (edited && ImGui::IsItemDeactivatedAfterEdit())
            ReloadLut();
        if (ImGui::Button(i18n::Tr(Key::LutReload)))
            ReloadLut();
        ImGui::SameLine();
        if (ImGui::Button(i18n::Tr(Key::LutClear))) {
            g_settings.lutPath[0] = '\0';
            ReloadLut();
        }
        ImGui::TextDisabled("%s", g_lutStatus);
    }

    // Other --------------------------------------------------------------------------
    if (ImGui::CollapsingHeader(i18n::Tr(Key::OtherSection), ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::Button(i18n::Tr(Key::SaveSettings))) {
            filter::SaveSettingsToIni();
            snprintf(g_lutStatus, sizeof(g_lutStatus), "%s", i18n::Tr(Key::SaveDone));
        }
        ImGui::SameLine();
        if (ImGui::Button(i18n::Tr(Key::ResetDefaults))) {
            filter::ResetToDefaults();
            g_presetSel = 0;
            snprintf(g_lutStatus, sizeof(g_lutStatus), "%s", i18n::Tr(Key::ResetDone));
        }

        // Status
        long hooked = hooks::HookedSwapChainCount();
        if (hooked > 0) {
            char buf[128];
            snprintf(buf, sizeof(buf), i18n::Tr(Key::StatusHooked), (int)hooked);
            ImGui::TextDisabled("%s", buf);
        } else {
            ImGui::TextDisabled("%s", i18n::Tr(Key::StatusNoSwapchain));
        }
        const char* apiName = "None";
        switch (g_activeBackend) {
        case RenderApi::D3D11:
            apiName = "D3D11";
            break;
        case RenderApi::D3D12:
            apiName = "D3D12";
            break;
        case RenderApi::Vulkan:
            apiName = "Vulkan";
            break;
        default:
            break;
        }
        ImGui::TextDisabled("%s: %s", i18n::Tr(Key::ApiLabel), apiName);
        ImGui::TextDisabled("INI: %s", settings::IniPath());

        if (ImGui::Checkbox(i18n::Tr3("GPU timing (D3D11/D3D12)", "GPU 计时 (D3D11/D3D12)",
                                     "GPU タイミング (D3D11/D3D12)"),
                            &g_settings.gpuTiming))
            settings::SetBool("GpuTiming", g_settings.gpuTiming);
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
            ImGui::TextDisabled("%s", gpu);
        }
    }

    ImGui::TextDisabled("%s", i18n::Tr(Key::MenuHint));
    ImGui::End();
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
namespace {

// Fallback: find a visible window of this process (for games that bypassed
// the create hooks and never gave us an HWND).
DWORD g_enumPid = 0;

BOOL CALLBACK EnumWindowsProc(HWND h, LPARAM l)
{
    DWORD p = 0;
    GetWindowThreadProcessId(h, &p);
    if (p == g_enumPid && IsWindowVisible(h)) {
        *reinterpret_cast<HWND*>(l) = h;
        return FALSE;
    }
    return TRUE;
}

HWND FindGameWindow()
{
    HWND found = nullptr;
    g_enumPid = GetCurrentProcessId();
    EnumWindows(&EnumWindowsProc, reinterpret_cast<LPARAM>(&found));
    return found;
}

} // namespace

void Init(void* window)
{
    if (!g_standaloneEnabled) {
        logg::Write("menu::Init skipped (standalone overlay disabled, OptiScaler owns the menu)");
        return;
    }
    if (g_initialized || !window) {
        logg::Write("menu::Init skipped (initialized=%d, hwnd=%p)", g_initialized ? 1 : 0, window);
        return;
    }
    g_hwnd = static_cast<HWND>(window);

    // OptiScaler may already own an ImGui context on this thread. Create ours,
    // set everything up, then hand the thread-local current context back.
    ImGuiContext* prevCtx = ImGui::GetCurrentContext();

    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGui::StyleColorsDark();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // no imgui.ini clutter in the game folder
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    SetupFonts();
    logg::Write("menu: fonts ready (CJK %s)", g_standaloneCjk ? "on" : "off");

    if (!ImGui_ImplWin32_Init(g_hwnd)) {
        logg::Write("menu: ImGui_ImplWin32_Init FAILED (hwnd=%p)", g_hwnd);
        ImGui::DestroyContext(g_ctx);
        g_ctx = nullptr;
        g_io = nullptr;
        ImGui::SetCurrentContext(prevCtx);
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> lk(g_inputMutex);
        g_io = &io;
        g_initialized = true;
    }
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MenuWndProc)));
    logg::Write("menu: initialized (hwnd=%p, wndproc hook installed)", g_hwnd);

    // Settings are already loaded by the install worker before hooks/renderers
    // exist. Reloading here would overwrite any live changes with stale INI
    // values when the standalone overlay is initialized lazily.
    ImGui::SetCurrentContext(prevCtx);
}

void PollHotkey()
{
    // Compare key must work in both the standalone and OptiScaler-tab paths.
    filter::SetCompareActive((GetAsyncKeyState(VK_F10) & 0x8000) != 0);

    if (!g_standaloneEnabled)
        return;

    static bool down = false;
    const bool now = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
    if (now && !down) {
        g_open = !g_open;
        ::ShowCursor(g_open ? TRUE : FALSE);
        logg::Write("hotkey: menu %s", g_open ? "OPENED" : "closed");
    }
    down = now;

    // If we never captured a window (games that bypassed the create hooks),
    // retry discovery once a second so the menu can still come up.
    if (!g_initialized) {
        static ULONGLONG lastTry = 0;
        const ULONGLONG t = GetTickCount64();
        if (t - lastTry > 1000) {
            lastTry = t;
            HWND h = FindGameWindow();
            if (h) {
                logg::Write("menu: fallback window discovery found hwnd=%p", h);
                Init(h);
            }
        }
    }
}

bool IsOpen()
{
    // Never report "open" before ImGui/our context exists: the renderers use
    // this to decide whether to create their ImGui backend, and doing that on
    // OptiScaler's context would be fatal.
    return g_standaloneEnabled && g_open && g_initialized;
}

void SetStandaloneEnabled(bool enabled, bool logChange)
{
    if (g_standaloneEnabled == enabled)
        return;
    g_standaloneEnabled = enabled;
    if (enabled) {
        // If the menu had been initialized before being disabled, re-install
        // its window proc. If Init never ran (the usual OptiScaler case), the
        // PollHotkey fallback initializes it on the next frame.
        if (g_initialized && g_hwnd && !g_origWndProc) {
            g_origWndProc = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MenuWndProc)));
        }
        if (logChange)
            logg::Write("menu: standalone overlay enabled");
        return;
    }

    g_open = false;
    // Give the window proc back to the game/OptiScaler. The ImGui context is
    // left allocated but never touched again because IsOpen() stays false and
    // the renderers only create their ImGui backend when the menu is open.
    if (g_initialized && g_hwnd && g_origWndProc) {
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        g_origWndProc = nullptr;
    }
    if (logChange)
        logg::Write("menu: standalone overlay disabled (OptiScaler owns the menu)");
}

bool StandaloneEnabled()
{
    return g_standaloneEnabled;
}

void SetActiveBackend(RenderApi api)
{
    g_activeBackend = api;
}

void ClaimRendererBackend(void* owner, void (*shutdownFn)(void*))
{
    if (g_backendOwner && g_backendOwner != owner) {
        void* prevOwner = g_backendOwner;
        auto prevShutdown = g_backendShutdown;
        g_backendOwner = nullptr;
        g_backendShutdown = nullptr;
        g_activeBackend = RenderApi::None;
        if (prevShutdown)
            prevShutdown(prevOwner);
    }
    g_backendOwner = owner;
    g_backendShutdown = shutdownFn;
}

void ReleaseRendererBackend(void* owner)
{
    if (g_backendOwner == owner) {
        g_backendOwner = nullptr;
        g_backendShutdown = nullptr;
        g_activeBackend = RenderApi::None;
    }
}

void MakeCurrent()
{
    if (g_ctx)
        ImGui::SetCurrentContext(g_ctx);
}

void NewFrame()
{
    if (!g_initialized || !g_standaloneEnabled)
        return;

    MakeCurrent();

    switch (g_activeBackend) {
    case RenderApi::D3D11:
        ImGui_ImplDX11_NewFrame();
        break;
#ifdef CFX_HAVE_DX12_BACKEND
    case RenderApi::D3D12:
        ImGui_ImplDX12_NewFrame();
        break;
#endif
#ifdef CFX_HAVE_VULKAN_BACKEND
    case RenderApi::Vulkan:
        ImGui_ImplVulkan_NewFrame();
        break;
#endif
    default:
        break;
    }
    {
        std::lock_guard<std::recursive_mutex> lk(g_inputMutex);
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        g_wantCaptureMouse.store(ImGui::GetIO().WantCaptureMouse, std::memory_order_relaxed);
        g_wantCaptureKeyboard.store(ImGui::GetIO().WantCaptureKeyboard, std::memory_order_relaxed);
    }

    if (g_open)
        DrawMenu();

    ImGui::Render();
}

void* Window()
{
    return g_hwnd;
}

void SetStatus(const char* text)
{
    if (text)
        snprintf(g_lutStatus, sizeof(g_lutStatus), "%s", text);
}

} // namespace menu

// ---------------------------------------------------------------------------
// Settings <-> INI bridge (declared in filter.h under cfx::filter)
// ---------------------------------------------------------------------------
namespace filter {

namespace {
bool g_guardTripped = false;
std::atomic<unsigned long long> g_lastFilteredTick{ 0 };
std::atomic<bool> g_pipelineFailed{ false };
std::atomic<bool> g_compareActive{ false };
std::atomic<float> g_gpuTimingMs{ 0.0f };
std::atomic<bool> g_gpuTimingSupported{ false };
}

void LoadSettingsFromIni()
{
    using namespace cfx::settings;
    g_settings.enabled = GetBool("Enable", true);

    // Crash-loop guard. The renderer arms FilterGuard=1 just before its first
    // filtered frame and clears it after a few successful frames. If a previous
    // session ended while it was still armed, the filter is started disabled
    // for one launch so the game always boots; the tab can re-enable it.
    if (GetInt("FilterGuard", 0) != 0) {
        g_settings.enabled = false;
        g_guardTripped = true;
        SetInt("FilterGuard", 0);
        logg::Write("CameraFilters: previous session ended while the filter was active; starting with filters "
                    "OFF (enable them in the tab to try again)");
    }

    g_settings.exposure = GetFloat("Exposure", 0.0f);
    g_settings.temperature = GetFloat("Temperature", 0.0f);
    g_settings.tint = GetFloat("Tint", 0.0f);
    g_settings.brightness = GetFloat("Brightness", 0.0f);
    g_settings.contrast = GetFloat("Contrast", 1.0f);
    g_settings.saturation = GetFloat("Saturation", 1.0f);
    g_settings.gamma = GetFloat("Gamma", 1.0f);
    g_settings.sharpenAmount = GetFloat("SharpenAmount", 0.0f);
    g_settings.sharpenRadius = GetFloat("SharpenRadius", 1.0f);
    g_settings.vignetteStrength = GetFloat("VignetteStrength", 0.0f);
    g_settings.vignetteRadius = GetFloat("VignetteRadius", 1.0f);
    g_settings.vignetteColor[0] = GetFloat("VignetteR", 0.0f);
    g_settings.vignetteColor[1] = GetFloat("VignetteG", 0.0f);
    g_settings.vignetteColor[2] = GetFloat("VignetteB", 0.0f);
    g_settings.vignetteColor[3] = 1.0f;
    g_settings.grainAmount = GetFloat("GrainAmount", 0.0f);
    g_settings.bloomEnabled = GetBool("BloomEnable", false);
    g_settings.bloomThreshold = GetFloat("BloomThreshold", 1.0f);
    g_settings.bloomIntensity = GetFloat("BloomIntensity", 0.5f);
    g_settings.bloomRadius = GetFloat("BloomRadius", 1.0f);
    g_settings.dofEnabled = GetBool("DofEnable", false);
    g_settings.dofStrength = GetFloat("DofStrength", 0.0f);
    g_settings.dofFocusX = GetFloat("DofFocusX", 0.5f);
    g_settings.dofFocusY = GetFloat("DofFocusY", 0.5f);
    g_settings.dofFocusRadius = GetFloat("DofFocusRadius", 0.25f);
    g_settings.dofBlurScale = GetFloat("DofBlurScale", 1.0f);
    // Per-game override first; the global key remains the default for a game
    // that has not been tuned yet.
    g_settings.hdrPaperWhite = GetGameFloat("HdrPaperWhite", GetFloat("HdrPaperWhite", 203.0f));
    g_settings.hdrPeakNits = GetGameFloat("HdrPeakNits", GetFloat("HdrPeakNits", 1000.0f));
    g_settings.hdrBlack = GetFloat("HdrBlack", 0.0f);
    g_settings.hdrLocal = GetFloat("HdrLocal", 0.0f);
    g_settings.hdrLocalRadius = GetFloat("HdrLocalRadius", 4.0f);
    // HdrMode is the new control. Older local builds wrote AutoHdr=1; keep it
    // as a migration path so existing test configs still work.
    g_settings.hdrMode = GetInt("HdrMode", GetBool("AutoHdr", false) ? 2 : 0);
    if (g_settings.hdrMode < 0 || g_settings.hdrMode > 3)
        g_settings.hdrMode = 0;
    g_settings.autoHdrStrength = GetFloat("AutoHdrStrength", 0.5f);
    g_settings.autoHdrTarget = GetFloat("AutoHdrTarget", 0.18f);
    g_settings.gamutMap = GetFloat("GamutMap", 1.0f);
    g_settings.hudProtectEnabled = GetBool("HudProtectEnable", true);
    g_settings.hudProtect = GetFloat("HudProtect", 0.85f);
    g_settings.hudMargin = GetFloat("HudMargin", 0.05f);
    g_settings.hudGradeEdges = GetBool("HudGradeEdges", false);
    g_settings.hudHalfRes = GetBool("HudHalfRes", false);
    g_settings.hudDebug = GetBool("HudDebug", false);
    g_settings.advancedColor = GetBool("AdvancedColor", false);
    g_settings.lggLift[0] = GetFloat("LggLiftR", 0.0f);
    g_settings.lggLift[1] = GetFloat("LggLiftG", 0.0f);
    g_settings.lggLift[2] = GetFloat("LggLiftB", 0.0f);
    g_settings.lggGamma[0] = GetFloat("LggGammaR", 1.0f);
    g_settings.lggGamma[1] = GetFloat("LggGammaG", 1.0f);
    g_settings.lggGamma[2] = GetFloat("LggGammaB", 1.0f);
    g_settings.lggGain[0] = GetFloat("LggGainR", 1.0f);
    g_settings.lggGain[1] = GetFloat("LggGainG", 1.0f);
    g_settings.lggGain[2] = GetFloat("LggGainB", 1.0f);
    g_settings.levelBlack = GetFloat("LevelBlack", 0.0f);
    g_settings.levelWhite = GetFloat("LevelWhite", 1.0f);
    g_settings.levelMid = GetFloat("LevelMid", 1.0f);
    g_settings.toneCurve = GetInt("ToneCurve", 0);
    g_settings.curveStrength = GetFloat("CurveStrength", 1.0f);
    g_settings.clarity = GetFloat("Clarity", 0.0f);
    g_settings.clarityRadius = GetFloat("ClarityRadius", 2.0f);
    g_settings.debandEnabled = GetBool("DebandEnable", false);
    g_settings.debandThreshold = GetFloat("DebandThreshold", 0.02f);
    g_settings.debandRadius = GetFloat("DebandRadius", 1.0f);
    g_settings.casEnabled = GetBool("CasEnable", false);
    g_settings.vibranceMode = GetBool("VibranceMode", false);
    g_settings.multiScaleBloom = GetBool("MultiScaleBloom", true);
    g_settings.srgbInput = GetBool("SrgbInput", false);
    g_settings.fgDedup = GetBool("FgDedup", true);
    g_settings.gpuTiming = GetBool("GpuTiming", false);
    GetString("LutPath", g_settings.lutPath, sizeof(g_settings.lutPath), "");
    g_settings.language = GetInt("Language", 0);
    if (g_settings.language < 0 || g_settings.language > 3)
        g_settings.language = 0;
    GetString("CjkFontPath", g_settings.cjkFontPath, sizeof(g_settings.cjkFontPath), "");
    i18n::SetLanguage(static_cast<i18n::Lang>(g_settings.language));

    // Clamp to the current (gentle) slider ranges. Older ini files may contain
    // values from the much wider ranges (e.g. Exposure=5), which would look
    // like a flashbang on the first frame otherwise.
    auto clamp = [](float v, float lo, float hi) {
        if (!(v == v))
            return lo;
        return v < lo ? lo : (v > hi ? hi : v);
    };
    g_settings.exposure = clamp(g_settings.exposure, -3.0f, 3.0f);
    g_settings.temperature = clamp(g_settings.temperature, -1.0f, 1.0f);
    g_settings.tint = clamp(g_settings.tint, -1.0f, 1.0f);
    g_settings.brightness = clamp(g_settings.brightness, -1.0f, 1.0f);
    g_settings.contrast = clamp(g_settings.contrast, 0.0f, 2.0f);
    g_settings.saturation = clamp(g_settings.saturation, 0.0f, 2.0f);
    g_settings.gamma = clamp(g_settings.gamma, 0.5f, 2.0f);
    g_settings.sharpenAmount = clamp(g_settings.sharpenAmount, 0.0f, 5.0f);
    g_settings.sharpenRadius = clamp(g_settings.sharpenRadius, 1.0f, 3.0f);
    g_settings.vignetteStrength = clamp(g_settings.vignetteStrength, 0.0f, 1.0f);
    g_settings.vignetteRadius = clamp(g_settings.vignetteRadius, 0.2f, 1.5f);
    for (int i = 0; i < 3; ++i)
        g_settings.vignetteColor[i] = clamp(g_settings.vignetteColor[i], 0.0f, 1.0f);
    g_settings.grainAmount = clamp(g_settings.grainAmount, 0.0f, 0.5f);
    g_settings.bloomThreshold = clamp(g_settings.bloomThreshold, 0.5f, 3.0f);
    g_settings.bloomIntensity = clamp(g_settings.bloomIntensity, 0.0f, 1.5f);
    g_settings.bloomRadius = clamp(g_settings.bloomRadius, 0.5f, 3.0f);
    g_settings.dofStrength = clamp(g_settings.dofStrength, 0.0f, 1.0f);
    g_settings.dofFocusX = clamp(g_settings.dofFocusX, 0.0f, 1.0f);
    g_settings.dofFocusY = clamp(g_settings.dofFocusY, 0.0f, 1.0f);
    g_settings.dofFocusRadius = clamp(g_settings.dofFocusRadius, 0.02f, 0.8f);
    g_settings.dofBlurScale = clamp(g_settings.dofBlurScale, 0.2f, 4.0f);
    g_settings.hdrPaperWhite = clamp(g_settings.hdrPaperWhite, 100.0f, 500.0f);
    g_settings.hdrPeakNits = clamp(g_settings.hdrPeakNits, 0.0f, 4000.0f);
    g_settings.hdrBlack = clamp(g_settings.hdrBlack, 0.0f, 0.1f);
    g_settings.hdrLocal = clamp(g_settings.hdrLocal, 0.0f, 1.0f);
    g_settings.hdrLocalRadius = clamp(g_settings.hdrLocalRadius, 1.0f, 16.0f);
    g_settings.autoHdrStrength = clamp(g_settings.autoHdrStrength, 0.0f, 1.0f);
    g_settings.autoHdrTarget = clamp(g_settings.autoHdrTarget, 0.10f, 0.30f);
    g_settings.gamutMap = clamp(g_settings.gamutMap, 0.0f, 1.0f);
    g_settings.hudProtect = clamp(g_settings.hudProtect, 0.0f, 1.0f);
    g_settings.hudMargin = clamp(g_settings.hudMargin, 0.0f, 0.25f);
    for (int i = 0; i < 3; ++i) {
        g_settings.lggLift[i] = clamp(g_settings.lggLift[i], -0.5f, 0.5f);
        g_settings.lggGamma[i] = clamp(g_settings.lggGamma[i], 0.2f, 3.0f);
        g_settings.lggGain[i] = clamp(g_settings.lggGain[i], 0.0f, 2.0f);
    }
    g_settings.levelBlack = clamp(g_settings.levelBlack, 0.0f, 0.5f);
    g_settings.levelWhite = clamp(g_settings.levelWhite, 0.5f, 2.0f);
    g_settings.levelMid = clamp(g_settings.levelMid, 0.2f, 3.0f);
    if (g_settings.toneCurve < 0 || g_settings.toneCurve > 3)
        g_settings.toneCurve = 0;
    g_settings.curveStrength = clamp(g_settings.curveStrength, 0.0f, 1.0f);
    g_settings.clarity = clamp(g_settings.clarity, 0.0f, 1.0f);
    g_settings.clarityRadius = clamp(g_settings.clarityRadius, 1.0f, 8.0f);
    g_settings.debandThreshold = clamp(g_settings.debandThreshold, 0.0f, 0.2f);
    g_settings.debandRadius = clamp(g_settings.debandRadius, 1.0f, 4.0f);

    // Auto-load a configured LUT (data only; textures are created by the renderer).
    if (g_settings.lutPath[0]) {
        char err[512] = { 0 };
        if (filter::LoadLutFromFile(g_settings.lutPath, err, sizeof(err)))
            menu::SetStatus(i18n::Tr(i18n::Key::LutLoaded));
        else {
            char buf[640];
            snprintf(buf, sizeof(buf), "%s%s", i18n::Tr(i18n::Key::LutLoadFailed), err);
            menu::SetStatus(buf);
        }
    }

    // Standalone overlay is a fallback for OptiScaler builds that do not render
    // plugin tabs. OptiPluginInit disables it immediately when the tab
    // registers (without reading the INI under the loader lock); this worker
    // applies the saved override once the INI is safely readable.
    if (GetBool("StandaloneMenu", false)) {
        menu::SetStandaloneEnabled(true);
        logg::Write("menu: standalone overlay forced by StandaloneMenu=1");
    } else if (cfx::opti_menu::Active()) {
        menu::SetStandaloneEnabled(false);
    }
}

void SaveSettingsToIni()
{
    using namespace cfx::settings;
    SetBool("Enable", g_settings.enabled);
    SetFloat("Exposure", g_settings.exposure);
    SetFloat("Temperature", g_settings.temperature);
    SetFloat("Tint", g_settings.tint);
    SetFloat("Brightness", g_settings.brightness);
    SetFloat("Contrast", g_settings.contrast);
    SetFloat("Saturation", g_settings.saturation);
    SetFloat("Gamma", g_settings.gamma);
    SetFloat("SharpenAmount", g_settings.sharpenAmount);
    SetFloat("SharpenRadius", g_settings.sharpenRadius);
    SetFloat("VignetteStrength", g_settings.vignetteStrength);
    SetFloat("VignetteRadius", g_settings.vignetteRadius);
    SetFloat("VignetteR", g_settings.vignetteColor[0]);
    SetFloat("VignetteG", g_settings.vignetteColor[1]);
    SetFloat("VignetteB", g_settings.vignetteColor[2]);
    SetFloat("GrainAmount", g_settings.grainAmount);
    SetBool("BloomEnable", g_settings.bloomEnabled);
    SetFloat("BloomThreshold", g_settings.bloomThreshold);
    SetFloat("BloomIntensity", g_settings.bloomIntensity);
    SetFloat("BloomRadius", g_settings.bloomRadius);
    SetBool("DofEnable", g_settings.dofEnabled);
    SetFloat("DofStrength", g_settings.dofStrength);
    SetFloat("DofFocusX", g_settings.dofFocusX);
    SetFloat("DofFocusY", g_settings.dofFocusY);
    SetFloat("DofFocusRadius", g_settings.dofFocusRadius);
    SetFloat("DofBlurScale", g_settings.dofBlurScale);
    SetFloat("HdrPaperWhite", g_settings.hdrPaperWhite);
    SetFloat("HdrPeakNits", g_settings.hdrPeakNits);
    SetFloat("HdrBlack", g_settings.hdrBlack);
    SetFloat("HdrLocal", g_settings.hdrLocal);
    SetFloat("HdrLocalRadius", g_settings.hdrLocalRadius);
    SetInt("HdrMode", g_settings.hdrMode);
    SetBool("AutoHdr", g_settings.hdrMode == 2); // legacy key
    SetFloat("AutoHdrStrength", g_settings.autoHdrStrength);
    SetFloat("AutoHdrTarget", g_settings.autoHdrTarget);
    SetFloat("GamutMap", g_settings.gamutMap);
    SetBool("HudProtectEnable", g_settings.hudProtectEnabled);
    SetFloat("HudProtect", g_settings.hudProtect);
    SetFloat("HudMargin", g_settings.hudMargin);
    SetBool("HudGradeEdges", g_settings.hudGradeEdges);
    SetBool("HudHalfRes", g_settings.hudHalfRes);
    SetBool("HudDebug", g_settings.hudDebug);
    SetBool("AdvancedColor", g_settings.advancedColor);
    SetFloat("LggLiftR", g_settings.lggLift[0]);
    SetFloat("LggLiftG", g_settings.lggLift[1]);
    SetFloat("LggLiftB", g_settings.lggLift[2]);
    SetFloat("LggGammaR", g_settings.lggGamma[0]);
    SetFloat("LggGammaG", g_settings.lggGamma[1]);
    SetFloat("LggGammaB", g_settings.lggGamma[2]);
    SetFloat("LggGainR", g_settings.lggGain[0]);
    SetFloat("LggGainG", g_settings.lggGain[1]);
    SetFloat("LggGainB", g_settings.lggGain[2]);
    SetFloat("LevelBlack", g_settings.levelBlack);
    SetFloat("LevelWhite", g_settings.levelWhite);
    SetFloat("LevelMid", g_settings.levelMid);
    SetInt("ToneCurve", g_settings.toneCurve);
    SetFloat("CurveStrength", g_settings.curveStrength);
    SetFloat("Clarity", g_settings.clarity);
    SetFloat("ClarityRadius", g_settings.clarityRadius);
    SetBool("DebandEnable", g_settings.debandEnabled);
    SetFloat("DebandThreshold", g_settings.debandThreshold);
    SetFloat("DebandRadius", g_settings.debandRadius);
    SetBool("CasEnable", g_settings.casEnabled);
    SetBool("VibranceMode", g_settings.vibranceMode);
    SetBool("MultiScaleBloom", g_settings.multiScaleBloom);
    SetBool("SrgbInput", g_settings.srgbInput);
    SetBool("FgDedup", g_settings.fgDedup);
    SetBool("GpuTiming", g_settings.gpuTiming);
    SetString("LutPath", g_settings.lutPath);
    SetInt("Language", g_settings.language);
    SetString("CjkFontPath", g_settings.cjkFontPath);
    settings::Save();
}

void ResetToDefaults()
{
    cfx::opti_menu::CancelPresetTransition();
    g_guardTripped = false;
    g_settings = Settings();
    SaveSettingsToIni();
    filter::ClearLut();
    g_settings.lutPath[0] = '\0';
    settings::SetString("LutPath", g_settings.lutPath);
}

bool GuardTripped()
{
    return g_guardTripped;
}

void ClearGuardTripped()
{
    g_guardTripped = false;
}

void NotifyFilteredFrame()
{
    // A completed filtered frame also means the pipeline recovered.
    g_pipelineFailed.store(false, std::memory_order_relaxed);
    g_lastFilteredTick.store(GetTickCount64(), std::memory_order_relaxed);
}

void NotifyPipelineFailed()
{
    g_pipelineFailed.store(true, std::memory_order_relaxed);
}

void ClearPipelineFailed()
{
    g_pipelineFailed.store(false, std::memory_order_relaxed);
}

bool CompareActive()
{
    return g_compareActive.load(std::memory_order_relaxed) != 0;
}

void SetCompareActive(bool active)
{
    g_compareActive.store(active, std::memory_order_relaxed);
}

void SetGpuTimingMs(float ms)
{
    g_gpuTimingMs.store(ms, std::memory_order_relaxed);
}

float GpuTimingMs()
{
    return g_gpuTimingMs.load(std::memory_order_relaxed);
}

void SetGpuTimingSupported(bool supported)
{
    g_gpuTimingSupported.store(supported, std::memory_order_relaxed);
}

bool GpuTimingSupported()
{
    return g_gpuTimingSupported.load(std::memory_order_relaxed);
}

void SaveCustomPreset()
{
    using namespace settings;
    SetFloat("CustomExposure", g_settings.exposure);
    SetFloat("CustomTemperature", g_settings.temperature);
    SetFloat("CustomTint", g_settings.tint);
    SetFloat("CustomBrightness", g_settings.brightness);
    SetFloat("CustomContrast", g_settings.contrast);
    SetFloat("CustomSaturation", g_settings.saturation);
    SetFloat("CustomGamma", g_settings.gamma);
    SetFloat("CustomSharpen", g_settings.sharpenAmount);
    SetFloat("CustomVignette", g_settings.vignetteStrength);
    SetFloat("CustomGrain", g_settings.grainAmount);
    SetBool("CustomSaved", true);
}

bool LoadCustomPreset(Preset& out)
{
    using namespace settings;
    auto clamp = [](float v, float lo, float hi) {
        if (!(v == v))
            return lo;
        return v < lo ? lo : (v > hi ? hi : v);
    };
    out.name = i18n::Key::PresetCustom;
    out.exposure = clamp(GetFloat("CustomExposure", g_settings.exposure), -3.0f, 3.0f);
    out.temperature = clamp(GetFloat("CustomTemperature", g_settings.temperature), -1.0f, 1.0f);
    out.tint = clamp(GetFloat("CustomTint", g_settings.tint), -1.0f, 1.0f);
    out.brightness = clamp(GetFloat("CustomBrightness", g_settings.brightness), -1.0f, 1.0f);
    out.contrast = clamp(GetFloat("CustomContrast", g_settings.contrast), 0.0f, 2.0f);
    out.saturation = clamp(GetFloat("CustomSaturation", g_settings.saturation), 0.0f, 2.0f);
    out.gamma = clamp(GetFloat("CustomGamma", g_settings.gamma), 0.5f, 2.0f);
    out.sharpen = clamp(GetFloat("CustomSharpen", g_settings.sharpenAmount), 0.0f, 5.0f);
    out.vignette = clamp(GetFloat("CustomVignette", g_settings.vignetteStrength), 0.0f, 1.0f);
    out.grain = clamp(GetFloat("CustomGrain", g_settings.grainAmount), 0.0f, 0.5f);
    return GetBool("CustomSaved", false);
}

RuntimeState RuntimeStatus()
{
    if (!g_settings.enabled)
        return RuntimeState::Disabled;
    if (g_compareActive.load(std::memory_order_relaxed))
        return RuntimeState::Comparing;
    if (g_pipelineFailed.load(std::memory_order_relaxed))
        return RuntimeState::PipelineFailed;

    // A recent filtered frame is the strongest signal and works for every
    // backend (Vulkan does not use the DXGI swapchain counter).
    const unsigned long long last = g_lastFilteredTick.load(std::memory_order_relaxed);
    if (last != 0 && GetTickCount64() - last <= 3000)
        return RuntimeState::Running;
    if (hooks::HookedSwapChainCount() <= 0)
        return RuntimeState::WaitingForSwapchain;
    return RuntimeState::WaitingForFirstFrame;
}


} // namespace filter
} // namespace cfx
