# 跃然壁纸 (Leapaper)

## 中文简介

**跃然壁纸 (Leapaper)** 是一款面向 Windows 10/11 的极致轻量、绿色免安装本地视频动态壁纸软件。采用纯 C++20 / Win32、Windows 原生 Media Foundation（[`IMFMediaEngineEx`](https://learn.microsoft.com/en-us/windows/win32/api/mfmediaengine/nn-mfmediaengine-imfmediaengineex)）与 **DirectComposition 零拷贝硬件直出**架构，零 .NET 与第三方运行库依赖。

- **系统流畅优先与零拷贝直出**：采用 `EnableWindowlessSwapchainMode` + `WS_EX_NOREDIRECTIONBITMAP` + 低 GPU 线程优先级（`SetGPUThreadPriority(-5)`、`SetMaximumFrameLatency(1)`）直连主屏 DXGI 显卡，自动暂停系统幻灯片放映防止切图闪烁（退出或关机自动恢复），兼容 Windows 11 24H2+ Raised Desktop 层级守护与片尾预跳转无缝循环。
- **双管线任务栏透明引擎**：
  - **Windows 11 22H2–26H2 (XAML 任务栏)**：通过纯 Windows SDK 编译的 `LeapaperTaskbarTAP.dll` 持久复用合成画刷，支持系统默认 / 完全透明 / 模糊 / 亚克力 / 不透明与隐藏顶部分割线；常驻共享内存映射、空闲零唤醒、退出或异常崩溃自动还原。
  - **Windows 10 / 经典任务栏**：自动回退 `SetWindowCompositionAttribute`。
  - **按需动态切换**：支持最大化窗口样式与开始菜单样式（默认关闭、开启时纯事件驱动零轮询）。
- **绿色免安装**：所有配置（`data/config/settings.ini`）、本地壁纸库（`data/wallpapers/`，相对路径保存）与日志均存于软件同目录。
- **省电熔断与显存裁剪**：支持独占/无边框全屏、最大化遮挡、电池供电与锁屏自动暂停；连续待机 30 秒或锁屏自动调用 `IDXGIDevice3::Trim()` 释放空闲显存。
- **解码依赖检测与一键安装**：内置 H.264 / HEVC / AV1 / VP9 系统解码器检测，缺失时一键调用 `winget` 或 Microsoft Store 安装官方扩展。

## English Introduction

**Leapaper (跃然壁纸)** is an ultra-lightweight, zero-install portable live video wallpaper app for Windows 10/11. Built purely in C++20 / Win32 with Windows Media Foundation (`IMFMediaEngineEx`) and **DirectComposition zero-copy windowless swapchain**, it requires zero .NET or third-party runtimes.

- **System-Smoothness First**: Zero-copy DirectComposition scanout with low GPU thread priority (`SetGPUThreadPriority(-5)`, `SetMaximumFrameLatency(1)`), primary-monitor DXGI adapter binding, automatic Windows Slideshow suspension (restored cleanly on exit/shutdown), Raised Desktop Z-order guard, and smooth pre-EOS timeline-marker looping.
- **Dual-Pipeline Taskbar Transparency**:
  - **Windows 11 22H2–26H2 (XAML)**: Pure Windows SDK `LeapaperTaskbarTAP.dll` with persistent cached composition brushes (Normal / Clear / Blur / Acrylic / Opaque + hide top border line), zero idle wakeups, and automatic stock restoration on exit or crash.
  - **Windows 10 / Classic**: Seamless `SetWindowCompositionAttribute` fallback.
  - **On-Demand Dynamic Modes**: Event-driven Maximized Window and Start Menu styles with zero polling.
- **True Portable Mode & Power Guard**: Keeps all config, wallpapers, and logs beside the executable; auto-pauses on fullscreen, maximized windows, battery, or lock screen with `IDXGIDevice3::Trim()` GPU memory trimming.

## Build & Release (GitHub Actions)

Run **Actions → Build & Release** manually (`workflow_dispatch`) to compile x64/ARM64 portable ZIPs (`Leapaper.exe` + `LeapaperTaskbarTAP.dll`) and optionally publish a GitHub Release with `SHA256SUMS.txt`.
