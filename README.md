# 跃然壁纸 (Leapaper)

面向 Windows 11 x64 的轻量级本地动态壁纸与任务栏美化便携软件。基于原生 C++20、Win32、Media Foundation 与 DirectComposition 构建，零第三方运行库依赖，将 `Leapaper.exe` 与 `LeapaperTaskbarTAP.dll` 放在同一可写目录即可运行。

## 主要功能

- **原生硬件视频壁纸**：支持 MP4、MOV、MKV、WebM、WMV（取决于系统已安装解码器，内置解码器检测与引导安装）。采用无窗口交换链硬件直出、原生分辨率交换链封顶与 DirectComposition 硬件缩放；自动识别并裁切内嵌黑白边；通过零拷贝连续时间线 `IMFMediaSource` 包装器实现首尾帧无缝衔接循环（硬件解码器与合成管线不冲洗、不截断片尾，异常自动回退原生循环）；新视频成功出首帧后才保存为启动壁纸，加载失败时自动回退至上一个可播壁纸。
- **任务栏样式定制**：提供「启用样式：」总开关，关闭后立即还原系统原貌并保留全部已选配置。支持完全透明、模糊、亚克力与系统默认样式，支持单独设定浅色／深色／跟随系统图标样式、隐藏顶部分割线（含系统默认样式），以及按需开启事件驱动的最大化窗口与开始菜单动态样式。
- **智能省电与低占用**：支持全屏、最大化窗口、电池供电自动暂停，锁屏、息屏与系统休眠自动暂停并裁剪闲置显存；原生即时静音切换零卡顿，仅使用任务栏时不加载媒体与 D3D 管线；导入超出桌面分辨率或高于 30 fps 的视频时在独立短命子进程中硬件转码适配（并提供「优化壁纸库」批量优化已有壁纸，原文件保留至 `data/wallpapers/originals/`），文件选择与首次裁边探测同样以短命子进程隔离以防常驻内存膨胀。
- **托盘快捷操作**：左键单击托盘图标直接打开设置；悬停提示显示当前播放状态；右键菜单提供暂停／恢复、静音、切换任务栏样式、开机自启与退出。设置窗口支持 Esc 关闭。
- **绿色便携与异常恢复**：配置、本地壁纸库与日志统一保存在程序同级 `data/` 目录；正常退出、注销或关机时还原 Explorer 任务栏与系统幻灯片设置，意外中断后下次启动自动处理恢复标记与残留临时文件。

---

## English

**Leapaper** is a lightweight, portable Windows 11 x64 live video wallpaper and taskbar customization utility built with native C++20, Win32, Media Foundation, and DirectComposition—with zero third-party runtime dependencies. Keep `Leapaper.exe` and `LeapaperTaskbarTAP.dll` together in a writable folder to run.

### Features

- **Native Hardware Video Wallpaper**: Supports MP4, MOV, MKV, WebM, and WMV (subject to installed system codecs, with built-in codec check and guided installation). Uses a windowless swapchain capped to cropped native video resolution with DirectComposition hardware scaling, automatic black/white border cropping, zero-copy continuous-timeline `IMFMediaSource` seamless looping (no decoder flush or tail-frame truncation, with automatic fallback to native looping), first-frame confirmation before saving startup wallpaper, and automatic fallback to the last playable clip on failure.
- **Taskbar Customization**: Includes an **Enable style:** master switch that cleanly restores the stock taskbar while retaining saved preferences. Supports Transparent, Blur, Acrylic, and System default styles, independent Light / Dark / Auto icon styling, top divider hiding (including on System default), and optional event-driven styles for maximized windows and the Start menu.
- **Power Saving & Low Overhead**: Configurable auto-pause on fullscreen, maximized windows, and battery power, plus lock/display-off/sleep pause with idle VRAM trimming. Instant stutter-free mute toggling, skips initializing media/D3D pipelines in taskbar-only mode, hardware-transcodes oversized or >30 fps imports down to desktop size in a short-lived helper (with an **Optimize Library** action that archives originals to `data/wallpapers/originals/`), and isolates file picking and one-time border probing in short-lived helper subprocesses to keep resident memory low.
- **Tray & Shortcuts**: A single left click opens settings, the hover tooltip reports the current playback state, and the context menu offers pause/resume, mute, taskbar styles, start-with-Windows, and exit. Esc closes the settings page.
- **Portable & Resilient**: Stores settings, local wallpaper library, and logs under `data/` beside the executable. Restores Explorer taskbar appearance and Windows slideshow state on normal exit or session end, and cleans up recovery markers and interrupted imports after an abrupt stop.

---

## 构建 / Build

使用 Visual Studio（C++ 桌面开发工作负载）、Windows 11 SDK 及 CMake 3.24+：

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

构建与发布工作流 **Build & Release** 只能手动触发：在 Actions 页面选择该工作流并填写版本号，即可构建 x64 Release、运行无界面回归检查，并上传包含便携 ZIP 和 `SHA256SUMS.txt` 的构建产物；只有勾选发布选项时才会创建 GitHub Release。推送代码或提交 PR 都不会触发任何工作流。

请以普通用户身份运行（不要以管理员身份启动），以便与 Explorer 保持同一完整性级别。CI 不修改桌面或任务栏；播放、显示器变化和 Explorer 恢复仍需在交互式 Windows 桌面验证。

Run Leapaper as a normal user (not elevated), so it runs at the same integrity level as Explorer. CI checks helper entry points without modifying the desktop or taskbar. Playback, display changes, and Explorer recovery still need interactive Windows testing.

## 许可协议 / License

本项目基于 [MIT License](LICENSE) 开源。
