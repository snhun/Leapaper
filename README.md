# 跃然壁纸 (Leapaper)

## 功能

**跃然壁纸（Leapaper）**是面向 Windows 11 x64 的便携软件，支持本地视频动态壁纸和任务栏透明。使用 C++20、Win32、Media Foundation 与 DirectComposition，无需安装 .NET 或第三方运行库。将程序和配套 DLL 放在同一可写文件夹内即可使用。

- **视频壁纸**：支持 MP4、MOV、MKV、WebM 和 WMV，实际可播格式取决于系统解码器。等比铺满桌面，识别到内嵌黑白边时自动裁边。循环时在片尾前最多约 100 毫秒跳回开头；不足 1 秒的视频或错过跳转点时使用系统原生循环。新视频出首帧后才保存为启动壁纸，读取失败时优先回到本次运行中上一个已成功播放的视频。
- **任务栏样式**：「启用样式：」是总开关，紧跟桌面默认样式选择；关闭时清除全部任务栏效果并保留所选配置，重新启用即恢复。支持完全透明、模糊、亚克力和系统默认，可另设图标样式、隐藏分割线及最大化／开始菜单切换样式。
- **暂停策略**：全屏、最大化窗口、电池供电可分别设置为自动暂停；锁屏和休眠也暂停。仅使用任务栏时不会初始化视频解码或 D3D 播放管线。
- **退出与恢复**：正常退出、注销或系统关机时尝试还原 Explorer 任务栏和 Windows 幻灯片。强制结束、系统崩溃或突然断电时无法执行退出代码；下次从同一便携目录启动时会检查恢复标记和未完成的导入，不覆盖现有壁纸文件。
- **便携数据**：配置、壁纸库和日志在程序旁的 `data/` 目录。移动便携目录时请一起保留；不用为设置升级删除旧 INI。

## English

Leapaper is a portable Windows 11 x64 live wallpaper and taskbar transparency app built with C++20, Win32, Media Foundation and DirectComposition. Keep the app and its companion DLL together in a writable folder.

- Local videos use a windowless swapchain and automatic border detection. Playback seeks to the beginning up to about 100 ms before the end, with native looping as a fallback. A new startup selection is saved only after a decoded frame, and a failed switch can fall back to the last playable wallpaper in the current run.
- **Enable style:** acts as the master switch for all taskbar customizations, restoring stock appearance when turned off while keeping saved preferences. Transparent, blur, acrylic and system defaults are available, along with icon style, divider visibility, and optional maximized-window / Start menu styles. The video pipeline is not initialized for taskbar-only use.
- Explorer appearance and slideshow settings are restored on normal exit or session end when possible. After an abrupt stop, the next launch from the same folder processes recovery markers and partially imported files.

## Build & Release

Build with Visual Studio (C++ desktop workload), a Windows 11 SDK and CMake 3.24 or later:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
```

The **Build & Release** workflow can also be run manually in GitHub Actions to build the portable ZIP and optionally publish a versioned release with SHA-256 checksums.

## Windows regression checklist / Windows 回归清单

1. 确认首次启动能打开竖版设置窗口（壁纸库默认显示 5 项，超出可滚动）；关闭「启用样式：」时子选项变灰并彻底还原任务栏、重新开启时恢复原值。切换中英文；在 125%–200% DPI 和较小工作区测试滚动与 Tab 焦点。
2. 连续播放两个编码或分辨率不同的本地视频，各观察至少三次片尾到片头。换片、暂停至少 10 秒后恢复、加载损坏视频，检查回退。设置 `LEAPAPER_TRACE_LOOP=1` 可临时记录 Media Engine 循环事件；记录诊断时不要用于性能对比。
3. 连续切换「完全透明 → 模糊 → 亚克力 → 系统默认」和「浅色 → 深色 → 浅色 → 跟随系统」，然后关闭、重开总开关。分别用最大化窗口、开始菜单触发动态效果，关闭后应返回原效果。再检查双屏、Explorer 重启和会话恢复。升级时请同时替换 EXE 与 DLL。
4. 系统设置为幻灯片时检查正常退出／注销是否还原。在测试虚拟机或单独测试用户会话中，模拟进程强制结束，再从同一目录启动验证恢复。不要在真实设备上通过拔电测试。
5. 对比性能时，在相同硬件、电源方案、视频、分辨率和任务栏样式下进行多次冷启动和切换，记录首帧时间、CPU/GPU、专用显存和进程专用内存；不要只比较被清空的工作集。
