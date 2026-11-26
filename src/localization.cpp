#include "localization.h"
#include <windows.h>
#include <string_view>
#include <unordered_map>

namespace leapaper {

namespace {

struct StrEntry {
    const char* key;
    const wchar_t* zh;
    const wchar_t* en;
};

constexpr StrEntry kStrings[] = {
    {"AppName", L"跃然壁纸", L"Leapaper"},
    {"SettingsTitle", L"跃然壁纸 · 设置", L"Leapaper · Settings"},
    {"TrayOpenSettings", L"打开设置...", L"Open Settings..."},
    {"TrayPause", L"暂停壁纸", L"Pause Wallpaper"},
    {"TrayResume", L"恢复播放", L"Resume Wallpaper"},
    {"TrayMute", L"静音", L"Mute"},
    {"TrayUnmute", L"取消静音", L"Unmute"},
    {"TrayTaskbarMenu", L"任务栏透明", L"Taskbar Transparency"},
    {"TrayTbOff", L"系统默认", L"Windows Default"},
    {"TrayTbClear", L"完全透明", L"Clear"},
    {"TrayTbBlur", L"模糊", L"Blur"},
    {"TrayTbAcrylic", L"亚克力", L"Acrylic"},
    {"TrayTbOpaque", L"不透明", L"Opaque"},
    {"TrayAutoStart", L"开机自启", L"Start with Windows"},
    {"TrayExit", L"退出跃然壁纸", L"Exit Leapaper"},
    {"StatusRunning", L"运行中 · 硬件直出", L"Running · Hardware Accelerated"},
    {"StatusPaused", L"已暂停 · 低功耗待机", L"Paused · Low-Power Standby"},
    {"StatusIdle", L"就绪 · 请导入本地视频壁纸", L"Ready · Import a local video wallpaper"},
    {"SecWallpaper", L"当前壁纸与本地库", L"Active Wallpaper & Local Library"},
    {"NoWallpaper", L"尚未选择视频壁纸（支持 MP4 / MOV / MKV / WebM）", L"No video selected (MP4 / MOV / MKV / WebM)"},
    {"BtnImport", L"导入视频并设为壁纸", L"Import Video as Wallpaper"},
    {"BtnPause", L"暂停 / 恢复", L"Pause / Resume"},
    {"BtnOpenDir", L"打开目录", L"Open Folder"},
    {"LibraryLabel", L"本地壁纸库（单击即切换）：", L"Local Library (Click to Apply):"},
    {"SecAudioPerf", L"音频与省电熔断", L"Audio & Power Guard"},
    {"OptMute", L"静音播放", L"Mute playback"},
    {"VolLabel", L"音量：", L"Volume:"},
    {"SecTaskbar", L"任务栏与透明", L"Taskbar & Transparency"},
    {"OptTbEnable", L"启用任务栏透明", L"Enable transparency"},
    {"TbDesktopLabel", L"桌面样式：", L"Desktop:"},
    {"TbMaxLabel", L"最大化样式：", L"Maximized:"},
    {"OptTbStart", L"开始菜单样式：", L"Start menu:"},
    {"OptTbHideLine", L"隐藏顶部分割线", L"Hide border line"},
    {"TbIconStyleLabel", L"任务栏图标样式：", L"Taskbar Icons:"},
    {"TbIconAuto", L"跟随系统", L"System Default"},
    {"TbIconLight", L"淡色（白色）", L"Light (White)"},
    {"TbIconDark", L"深色（黑色）", L"Dark (Black)"},
    {"TbStyleNormal", L"系统默认", L"Normal"},
    {"TbStyleClear", L"完全透明", L"Clear"},
    {"TbStyleBlur", L"模糊", L"Blur"},
    {"TbStyleAcrylic", L"亚克力", L"Acrylic"},
    {"TbStyleOpaque", L"不透明", L"Opaque"},
    {"OptFullscreen", L"全屏或无边框全屏应用运行时自动暂停", L"Auto-pause on exclusive or borderless fullscreen apps"},
    {"OptMaximized", L"最大化窗口遮挡桌面时暂停", L"Auto-pause when maximized"},
    {"OptBattery", L"笔记本电池供电时暂停", L"Auto-pause on battery"},
    {"SecCodec", L"视频解码依赖", L"Video Codecs"},
    {"SecGeneral", L"常规设置", L"General"},
    {"BtnCheckCodec", L"检测视频格式依赖", L"Check Video Codecs"},
    {"BtnInstallCodec", L"一键安装缺失依赖", L"Install Missing Codecs"},
    {"CodecHint", L"检测 H.264 / HEVC / AV1 / VP9 系统解码器状态", L"Check H.264 / HEVC / AV1 / VP9 system decoder status"},
    {"CodecAllOk", L"全部主流格式解码器已就绪（H.264 / HEVC / AV1 / VP9）", L"All common video decoders installed (H.264 / HEVC / AV1 / VP9)"},
    {"CodecMissingPrefix", L"检测到缺失解码扩展：", L"Missing codec extensions: "},
    {"CodecInstalling", L"正在调用 winget / Microsoft Store 安装缺失扩展...", L"Launching winget / Microsoft Store to install missing extensions..."},
    {"OptAutoStart", L"开机自启", L"Start with Windows"},
    {"LangLabel", L"语言：", L"Lang:"},
    {"LangSystem", L"自动", L"Auto"},
    {"LangZh", L"简体中文", L"简体中文"},
    {"LangEn", L"English", L"English"},
    {"OpenDialogTitle", L"选择视频壁纸", L"Select Video Wallpaper"},
};

} // namespace

bool IsChineseUi(const std::wstring& langPref) {
    if (langPref == L"zh-CN") return true;
    if (langPref == L"en-US") return false;
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
}

const wchar_t* Tr(const char* key, const std::wstring& langPref) {
    if (!key) return L"";
    static const std::unordered_map<std::string_view, size_t> kIndex = []() {
        std::unordered_map<std::string_view, size_t> m;
        m.reserve(std::size(kStrings));
        for (size_t i = 0; i < std::size(kStrings); ++i) {
            m.emplace(kStrings[i].key, i);
        }
        return m;
    }();
    auto it = kIndex.find(key);
    if (it == kIndex.end()) return L"";
    const auto& entry = kStrings[it->second];
    return IsChineseUi(langPref) ? entry.zh : entry.en;
}

} // namespace leapaper
