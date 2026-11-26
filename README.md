# 跃然壁纸 (Leapaper)

## 中文简介

**跃然壁纸 (Leapaper)** 是一款面向 Windows 11 的轻量、绿色免安装本地视频动态壁纸与任务栏透明软件。采用纯 C++20 / Win32、Windows 原生 Media Foundation（`IMFMediaEngineEx`）与 **DirectComposition 无窗口交换链直出**架构，无 .NET 或第三方运行库依赖。

- **低开销硬件直出与可靠恢复**：采用 `EnableWindowlessSwapchainMode` + `WS_EX_NOREDIRECTIONBITMAP` + 低 GPU 线程优先级（`SetGPUThreadPriority(-5)`、`SetMaximumFrameLatency(1)`），播放期自动无损探测并裁剪视频自带黑边/白边以等比全屏铺满，自动暂停系统壁纸幻灯片防止切图闪烁（退出或关机自动恢复），兼容 Windows 11 24H2+ Raised Desktop 层级守护、片尾预跳转无缝循环、D3D11 设备丢失自恢复以及 Explorer 重启后的自动重试挂载与合成目标重建。
- **Windows 11 原生 XAML TAP 任务栏透明引擎**：
  - **纯 Windows SDK 编译 `LeapaperTaskbarTAP.dll`**：参考 TranslucentTB 通过 `ICompositor2::CreateBackdropBrush` 与高斯模糊合成管线持久复用合成画刷，支持系统默认 / 完全透明 / 模糊 / 亚克力、隐藏顶部分割线及独立切换跟随系统 / 浅色 / 深色任务栏图标；空闲零唤醒，退出时通过还原确认握手即时释放 IPC 映射，异常崩溃亦可自动还原。
  - **按需动态切换**：支持按显示器独立追踪的事件驱动最大化窗口样式与开始菜单样式（默认关闭、开启时事件驱动）。
- **绿色免安装**：所有配置（`data/config/settings.ini`，原子写入）、本地壁纸库（`data/wallpapers/`，相对路径保存）与日志均存于软件同目录。
- **省电熔断与显存裁剪**：支持独占/无边框全屏、最大化遮挡、电池供电与锁屏自动暂停；暂停 10 秒或锁屏自动调用 `IDXGIDevice3::Trim()` 释放空闲显存。
- **解码依赖检测与一键安装**：内置 H.264 / HEVC / AV1 / VP9 系统解码器检测，缺失时一键调用 `winget` 或 Microsoft Store 安装官方扩展。

## English Introduction

**Leapaper (跃然壁纸)** is a lightweight, zero-install portable live video wallpaper and taskbar transparency app for Windows 11. Built purely in C++20 / Win32 with Windows Media Foundation (`IMFMediaEngineEx`) and **DirectComposition windowless swapchain**, it requires no .NET or third-party runtimes.

- **Low-Overhead Hardware Scanout & Recovery**: Uses DirectComposition windowless swapchain with low GPU thread priority (`SetGPUThreadPriority(-5)`, `SetMaximumFrameLatency(1)`), primary-monitor DXGI adapter binding, automatic letterbox/pillarbox border cropping with aspect-preserving center fill, automatic Windows Slideshow suspension (restored on exit/shutdown), Raised Desktop Z-order guard, pre-EOS timeline-marker looping, D3D11 device-lost recovery, and automatic retry + DirectComposition target recovery after Explorer restarts.
- **Native Windows 11 XAML TAP Taskbar Transparency**:
  - **Pure Windows SDK `LeapaperTaskbarTAP.dll`**: Uses `ICompositor2::CreateBackdropBrush` with cached composition brushes (Normal / Clear / Blur / Acrylic + hide top border line + System Default / Light / Dark taskbar icons), zero idle wakeups, clean restore-ack handshake on exit (zero lingering IPC mapping), and automatic stock restoration on crash.
  - **On-Demand Dynamic Modes**: Event-driven per-monitor Maximized Window and Start Menu styles.
- **Portable Storage & Power Guard**: Stores config (atomic writes), wallpapers, and logs beside the executable; auto-pauses on fullscreen, maximized windows, battery, or lock screen with `IDXGIDevice3::Trim()` after 10 seconds idle or on lock.

## Build & Release (GitHub Actions)

Run **Actions → Build & Release** manually (`workflow_dispatch`) to compile the x64 portable ZIP (`Leapaper.exe` + `LeapaperTaskbarTAP.dll`) and optionally publish a GitHub Release with `SHA256SUMS.txt`.
