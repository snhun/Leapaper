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
constexpr StrEntry kStrings[] = {
    // ---- application / tray (shared) ----
    {"AppName", L"跃然壁纸", L"Leapaper"},                                            // [shared]
    {"SettingsTitle", L"跃然壁纸 · 设置", L"Leapaper · Settings"},                    // [shared]
    {"TrayOpenSettings", L"打开设置…", L"Open Settings…"},                            // [shared]
    {"TrayPause", L"暂停壁纸", L"Pause Wallpaper"},                                   // [shared]
    {"TrayResume", L"恢复播放", L"Resume Wallpaper"},                                 // [shared]
    {"TrayMute", L"静音", L"Mute"},                                                   // [shared]
    {"TrayUnmute", L"取消静音", L"Unmute"},                                           // [shared]
    {"TrayTaskbarMenu", L"任务栏透明", L"Taskbar Transparency"},                      // [shared]
    {"TrayTbOff", L"关闭透明效果", L"Turn Off"},                                    // [shared]
    {"TrayExit", L"退出跃然壁纸", L"Exit Leapaper"},                                  // [shared]

    // ---- status line ----
    {"StatusRunning", L"正在播放视频壁纸", L"Playing video wallpaper"},
    {"StatusPaused", L"已暂停视频壁纸", L"Video wallpaper paused"},
    {"StatusLoading", L"正在载入视频壁纸…", L"Loading video wallpaper…"},
    {"StatusFailed", L"视频无法播放，请检查文件或解码器", L"Cannot play this video. Check the file or codec."},
    {"StatusIdle", L"就绪 · 可导入视频壁纸", L"Ready · Import a video wallpaper"},

    // ---- wallpaper & local library ----
    {"SecWallpaper", L"壁纸与本地库", L"Wallpaper & Local Library"},
    // The container list mirrors the file-picker filter; WMV is accepted there and must stay listed.
    {"NoWallpaper", L"未选择视频壁纸 · 支持 MP4 / MOV / MKV / WebM / WMV", L"No wallpaper selected · MP4 / MOV / MKV / WebM / WMV"},
    {"BtnImport", L"导入视频…", L"Import Video…"},
    {"BtnPause", L"暂停 / 恢复", L"Pause / Resume"},
    {"BtnOpenDir", L"打开目录", L"Open Folder"},
    {"LibraryLabel", L"本地壁纸库（点选即切换）", L"Local library (click to apply)"},
    {"OpenDialogTitle", L"选择视频壁纸", L"Select Video Wallpaper"},

    // ---- taskbar transparency ----
    // Section title, master switch and its effect share one naming family: 任务栏透明 / transparency.
    {"SecTaskbar", L"任务栏透明", L"Taskbar Transparency"},
    {"OptTbEnable", L"启用任务栏透明", L"Enable taskbar transparency"},
    {"TbEffectLabel", L"桌面效果：", L"Desktop effect:"},
    {"OptTbHideLine", L"隐藏顶部分割线", L"Hide top border"},
    {"TbIconStyleLabel", L"图标样式：", L"Icon style:"},
    {"TbIconAuto", L"跟随系统", L"Auto"},
    {"TbIconLight", L"浅色", L"Light"},
    {"TbIconDark", L"深色", L"Dark"},
    {"OptTbMaxEffect", L"最大化时使用其他效果", L"Use another effect when maximized"},
    {"OptTbStartEffect", L"开始菜单使用其他效果", L"Use another effect for the Start menu"},
    // Style names are shared with the tray submenu; keep them short enough for a menu item.
    {"TbStyleNormal", L"系统默认", L"System default"},                                // [shared]
    {"TbStyleClear", L"完全透明", L"Transparent"},                                    // [shared]
    {"TbStyleBlur", L"模糊", L"Blur"},                                                // [shared]
    {"TbStyleAcrylic", L"亚克力", L"Acrylic"},                                        // [shared]

    // ---- audio & power saving ----
    {"SecAudioPerf", L"音频与省电", L"Audio & Power Saving"},
    {"OptMute", L"静音播放", L"Mute playback"},
    {"VolLabel", L"音量：", L"Volume:"},
    {"OptFullscreen", L"全屏应用运行时暂停", L"Pause for fullscreen apps"},
    {"OptMaximized", L"最大化窗口遮挡桌面时暂停", L"Pause behind maximized windows"},
    {"OptBattery", L"电池供电时暂停", L"Pause on battery"},

    // ---- video codecs ----
    {"SecCodec", L"视频解码", L"Video Codecs"},
    {"BtnCheckCodec", L"检测解码器", L"Check Codecs"},
    {"BtnInstallCodec", L"安装缺失解码器", L"Install Missing Codecs"},
    {"CodecHint", L"尚未检测 · 支持 H.264 / HEVC / AV1 / VP9", L"Not checked · Supports H.264 / HEVC / AV1 / VP9"},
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
