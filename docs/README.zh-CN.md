# AudioShare

[![CI](https://github.com/ysbing/AudioShare/actions/workflows/build.yml/badge.svg)](https://github.com/ysbing/AudioShare/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/ysbing/AudioShare)](https://github.com/ysbing/AudioShare/releases)
[![License: LGPL-3.0-or-later](https://img.shields.io/badge/license-LGPL--3.0--or--later-blue)](../LICENSE)

[English](../README.md) | [简体中文](README.zh-CN.md)

AudioShare 通过 ADB 将 Windows 或 macOS 的系统音频传输到 Android 设备。它支持 USB 和 ADB over Wi-Fi，无需额外硬件，可通过手机扬声器或耳机播放电脑声音。

![AudioShare 通过 USB 自动识别手机，等待连接](store-shots/zh-01-connect.png)

## 功能

- Windows 使用 WASAPI loopback 捕获系统音频（48 kHz、立体声、PCM16）。
- macOS 使用 ScreenCaptureKit 捕获系统音频，需要 macOS 13 或更高版本。
- 使用 ADB reverse tunnel 传输，支持 USB 与 ADB over Wi-Fi。
- 可自动连接上一次使用的设备。
- 客户端内置 ADB 和 Android 服务端，无需单独安装手机应用。

## 运行截图

| 等待连接 | 正在播放 |
| --- | --- |
| ![AudioShare 等待设备连接](store-shots/src/zh-connect.png) | ![AudioShare 已连接并播放](store-shots/src/zh-disconnect.png) |

窗口中列出检测到的设备及其 Android 版本，只需一个按钮即可开始或停止播放；右上角的语言菜单用于切换界面语言，底部的复选框用于设置下次启动时自动连接。

## 快速开始

1. 从 [Releases](https://github.com/ysbing/AudioShare/releases) 下载对应平台的安装包或压缩包并解压。
2. 在 Android 设备上开启 USB 调试，再通过 USB 连接电脑，或完成 ADB over Wi-Fi 配对。
3. 启动 AudioShare；设备出现后点击“连接”。

macOS 首次使用时，请在系统提示中允许“屏幕与系统音频录制”。如需稍后授权，可前往“系统设置 > 隐私与安全性 > 屏幕与系统音频录制”，授权后退出并重新打开 AudioShare，再重新连接。

## 运行要求

| 平台 | 运行要求 | 构建要求 |
| --- | --- | --- |
| Windows | Windows 10/11 x64、可用的 ADB 驱动 | Flutter 3.x、Visual Studio 2022+（Desktop C++ 工作负载） |
| macOS | macOS 13+ | Flutter 3.x、Xcode 14+ |
| Android 设备 | 已开启 USB 调试，或已配置 ADB over Wi-Fi | Android Studio 或 JDK（仅构建服务端时需要） |

可使用右上角语言菜单切换界面语言。第一项"跟随系统"会使用操作系统所报告的语言。应用提供英语、简体中文、繁体中文、西班牙语、葡萄牙语、俄语、日语、韩语、德语、法语、意大利语、印地语、阿拉伯语、土耳其语、越南语、印尼语、波兰语、泰语、荷兰语、瑞典语、捷克语、希伯来语、乌克兰语、罗马尼亚语、希腊语、匈牙利语、丹麦语和芬兰语翻译。勾选窗口底部选项后，应用会在后续启动时自动连接上次使用的设备。

## 从源码构建

```bash
cd client
flutter pub get
flutter gen-l10n
flutter analyze
flutter test
```

构建 Windows 客户端：

```powershell
cd client
flutter build windows --release
```

产物：`client/build/windows/x64/runner/Release/audioshare.exe`。AudioShare 运行时会从该目录加载 `adb.exe`、`AdbWinApi.dll`、`AdbWinUsbApi.dll`、`audio_capture.dll` 以及 `server` 资源文件，因此必须发布整个 `Release` 目录；只包含 `audioshare.exe` 的包会一直卡在"连接中"。

使用 `./tools/package_windows.ps1 [-Version <版本号>]` 打包，脚本会校验上述文件并生成 `dist/audioshare-<版本号>-win.7z`：

```powershell
./tools/package_windows.ps1
```

构建 macOS 客户端：

```bash
cd client
flutter build macos --release
```

产物：`client/build/macos/Build/Products/Release/AudioShare.app`

使用 `./tools/package_macos.sh [--version <版本号>]` 打包，脚本会校验运行所需文件、对应用进行 ad-hoc 签名，并生成 `dist/audioshare-<版本号>-macos.zip`：

```bash
./tools/package_macos.sh
```

构建 Android 服务端，产物会复制到 `client/assets/server`：

```bash
./gradlew :server:assembleRelease
```

## 持续集成

[`.github/workflows/build.yml`](../.github/workflows/build.yml) 会在每次推送和拉取请求时构建 Android 服务端以及两个桌面客户端，并以构建产物形式上传 `audioshare-<版本号>-win.7z` 和 `audioshare-<版本号>-macos.zip`；推送 `v*` 标签时还会把这两个包附加到 GitHub Release。

macOS 任务没有 Apple 开发者证书，只对应用做 ad-hoc 签名，因此产物未经公证。

## 项目结构

```text
AudioShare/
├── client/                  Flutter 桌面客户端
│   ├── lib/                 界面、设备状态、ADB 与 FFI 绑定
│   ├── native/              Windows 与 macOS 音频捕获实现
│   ├── assets/              内置 ADB 二进制与 Android 服务端
│   ├── windows/             Windows runner 与 CMake 配置
│   └── macos/               macOS runner 与 Xcode 配置
├── server/                  Android 音频播放服务端
└── tools/                   仓库工具与品牌资源
```

## 许可证

本项目采用 [LGPL-3.0-or-later](../LICENSE) 许可证。
