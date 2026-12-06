#include "localization.h"
#include <windows.h>
#include <string_view>

namespace leapaper {

namespace {

struct StrEntry {
    std::string_view key;
    const wchar_t* zh;
    const wchar_t* en;
};

// UI text table.
//
// Conventions (keep both languages equally specific — never add a claim to one language only):
//  * Chinese uses full-width punctuation (：、·、…）；English uses ASCII punctuation.
//  * Buttons, section titles and menu commands are Title Case in English; checkboxes, labels and
//    status lines are sentence case.
//  * A trailing ASCII space is kept only where the text is concatenated with a dynamic value
//    (CodecMissingPrefix) — everything else has no trailing space.
//  * Keys marked [shared] are also used by main.cpp (tray menu / window title); do not rename them.
//  * Checkbox and status lines stay single-line: the settings layout reserves one line each and
//    ellipsizes anything longer, so avoid turning a short label into a sentence.
//  * A row label that introduces the picker on its right ends with a colon (：/ :); the field that
//    follows is a framed box, and the colon is what keeps the label attached to it when read.
constexpr StrEntry kStrings[] = {
    // ---- application / tray (shared) ----
    {"AppName", L"跃然壁纸", L"Leapaper"},                                            // [shared]
    {"SettingsTitle", L"跃然壁纸 · 设置", L"Leapaper · Settings"},
    {"TrayOpenSettings", L"打开设置…", L"Open Settings…"},                            // [shared]
    {"TrayPause", L"暂停壁纸", L"Pause Wallpaper"},                                   // [shared]
    {"TrayResume", L"恢复播放", L"Resume Wallpaper"},                                 // [shared]
    {"TrayMute", L"静音", L"Mute"},                                                   // [shared]
    {"TrayUnmute", L"取消静音", L"Unmute"},                                           // [shared]
    {"TrayTaskbarMenu", L"任务栏样式", L"Taskbar Style"},                              // [shared]
    {"TrayTbOff", L"关闭样式", L"Turn Off"},                                          // [shared]
    {"TrayExit", L"退出跃然壁纸", L"Exit Leapaper"},                                  // [shared]

    // ---- status line ----
    {"StatusRunning", L"正在播放", L"Playing"},                                        // [shared]
    {"StatusPaused", L"已暂停", L"Paused"},                                            // [shared]
    {"StatusLoading", L"正在载入…", L"Loading…"},                                      // [shared]
    {"StatusFailed", L"视频无法播放，请检查文件或解码器", L"Cannot play this video. Check the file or codec."}, // [shared]
    {"StatusIdle", L"未播放", L"Not playing"},                                         // [shared]

    // ---- wallpaper & local library ----
    {"SecWallpaper", L"视频壁纸", L"Video Wallpaper"},
    // The container list mirrors the file-picker filter; WMV is accepted there and must stay listed.
    {"NoWallpaper", L"未选择视频 · MP4 / MOV / MKV / WebM / WMV", L"No video selected · MP4 / MOV / MKV / WebM / WMV"},
    {"BtnImport", L"导入视频…", L"Import Video…"},
    {"BtnPause", L"暂停 / 恢复", L"Pause / Resume"},
    {"BtnOpenDir", L"打开目录", L"Open Folder"},
    // Re-encodes library videos down to the desktop size and 30 fps; originals go to originals/.
    {"BtnOptimizeLib", L"优化壁纸库", L"Optimize Library"},
    {"BtnOptimizing", L"正在优化…", L"Optimizing…"},
    {"LibraryLabel", L"本地壁纸库", L"Local library"},
    {"OpenDialogTitle", L"选择视频壁纸", L"Select Video Wallpaper"},

    // ---- taskbar style ----
    // Section title, tray submenu and every row label share one naming family: 任务栏样式 /
    // taskbar style. The master switch names the picker it enables, so it ends with a colon too.
    {"SecTaskbar", L"任务栏样式", L"Taskbar Style"},
    {"OptTbEnable", L"启用样式：", L"Enable style:"},
    {"OptTbHideLine", L"隐藏分割线", L"Hide divider"},
    {"TbIconStyleLabel", L"图标样式：", L"Icon style:"},
    {"TbIconAuto", L"跟随系统", L"Auto"},
    {"TbIconLight", L"浅色", L"Light"},
    {"TbIconDark", L"深色", L"Dark"},
    {"OptTbMaxEffect", L"最大化时样式：", L"Style when maximized:"},
    {"OptTbStartEffect", L"打开菜单时样式：", L"Style when menu opens:"},
    // Style names are shared with the tray submenu; keep them short enough for a menu item.
    {"TbStyleNormal", L"系统默认", L"System default"},                               // [shared]
    {"TbStyleClear", L"完全透明", L"Transparent"},                                    // [shared]
    {"TbStyleBlur", L"模糊", L"Blur"},                                                // [shared]
    {"TbStyleAcrylic", L"亚克力", L"Acrylic"},                                        // [shared]

    // ---- audio & power saving ----
    {"SecAudioPerf", L"音频与省电", L"Audio and Power Saving"},
    // One switch names the state it holds: the slider row reads 静音 when muted and 音量 when not,
    // so the row label doubles as the state readout and needs no separate caption.
    {"OptMute", L"静音", L"Mute"},
    {"OptVolume", L"音量", L"Volume"},
    {"OptFullscreen", L"全屏时暂停", L"Pause on fullscreen"},
    {"OptMaximized", L"最大化时暂停", L"Pause when maximized"},
    {"OptBattery", L"电池供电时暂停", L"Pause on battery"},

    // ---- video codecs ----
    {"SecCodec", L"视频解码", L"Video Codecs"},
    {"BtnCheckCodec", L"检测解码器", L"Check Codecs"},
    {"BtnInstallCodec", L"安装缺失解码器", L"Install Missing Codecs"},
    {"CodecHint", L"待检测：H.264 / HEVC / AV1 / VP9", L"Not checked: H.264 / HEVC / AV1 / VP9"},
    {"CodecUnavailable", L"无法检测解码器：媒体组件不可用", L"Cannot check codecs: media services unavailable"},
    {"CodecAllOk", L"解码器已就绪（H.264 / HEVC / AV1 / VP9）", L"Decoders ready (H.264 / HEVC / AV1 / VP9)"},
    {"CodecMissingPrefix", L"缺少解码扩展：", L"Missing codec extensions: "},
    {"CodecInstalling", L"正在通过 winget 或 Microsoft Store 安装…", L"Installing via winget or Microsoft Store…"},

    // ---- general / language ----
    {"SecGeneral", L"常规", L"General"},
    {"OptAutoStart", L"开机自启", L"Start with Windows"},                              // [shared]
    {"LangLabel", L"语言：", L"Language:"},
    {"LangSystem", L"跟随系统", L"System"},
    {"LangZh", L"简体中文", L"简体中文"},
    {"LangEn", L"English", L"English"},
};

} // namespace

bool IsChineseUi(const std::wstring& langPref) {
    if (langPref == L"zh-CN") return true;
    if (langPref == L"en-US") return false;
    static const bool s_sysZh = (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE);
    return s_sysZh;
}

const wchar_t* Tr(const char* key, const std::wstring& langPref) {
    if (!key || !*key) return L"";
    const std::string_view target(key);
    for (const auto& entry : kStrings) {
        if (entry.key == target) {
            return IsChineseUi(langPref) ? entry.zh : entry.en;
        }
    }
#ifndef NDEBUG
    // A missing key would silently blank a control; surface it while debugging instead.
    OutputDebugStringA("[Leapaper] missing localization key: ");
    OutputDebugStringA(key);
    OutputDebugStringA("\n");
#endif
    return L"";
}

} // namespace leapaper
