# 交接提示词：把 AudioShare 2.3.2 发布到微软商店

> 这段话是给接手的 AI 助手或同事看的，直接整段复制粘贴即可。上一版在旁边：`PARTNER-CENTER-UPLOAD-2.3.1.md`。

---

## 任务

把 AudioShare 2.3.2 更新包上传到微软商店的 Partner Center（包必须上传，What's new 可选更新）。
**最后一步"提交以进行认证"的按钮必须留给我（用户）自己点，不要代劳。**

## 项目背景

AudioShare 是一个 Flutter 桌面应用，把 Windows / macOS 的系统音频通过 ADB（USB 或 Wi-Fi）传到安卓手机。
仓库在 `D:\AudioShare`，GitHub 是 `ysbing/AudioShare`，主分支 `main`。
Partner Center 产品页：<https://partner.microsoft.com/zh-cn/dashboard/products/9MX0W331FVWF/overview>

## 已经做完的部分（不用重做）

**1. 版本号与代码**

- `client/pubspec.yaml` 版本是 `2.3.2+1`（MSIX 包版本会是 `2.3.2.0`，高于已提交的 2.3.1.0、2.3.0.0 和 2.2.2.0，Partner Center 按这个判断新旧）
- 本轮的提交都还只在本地，没有推送：
  - `0dd6f04 Guide the user to USB debugging when no device is found`——空状态的应用内引导
  - `Release v2.3.2`——版本号从 `2.3.1+1` 提到 `2.3.2+1`
  - 本文件所在的提交——2.3.2 的上传交接
- 2.3.2 的内容：连不上手机时，空状态不再只显示一句"未找到设备"，而是给出一段应用内引导——一个 USB 图标、三步开启 USB 调试的说明（打开开发者选项 → 开启 USB 调试 → 连接并授权）、一个"重新检测"按钮；28 个语言都有这套文案
- GitHub 方面沿用上一轮的做法：**不打标签、不建 Release**，也没有推送

**2. MSIX 包已构建并校验完毕**

文件在 `dist/audioshare-2.3.2.msix`（20.8 MB，21,804,104 字节）。

| 项 | 值 |
| --- | --- |
| 包版本 | `2.3.2.0` |
| Identity Name | `ysbing.AudioShare` |
| Publisher | `CN=928CDDD4-FB48-4610-8DFF-FD7336ABEB2F` |
| 架构 | `x64`（TargetDeviceFamily `Windows.Desktop`，MinVersion `10.0.17763.0`） |
| 资源语言 | 28 个 `<Resource Language="...">`，已写进 AppxManifest.xml |
| SHA256 | `6ff3d69ef329f02573f00af427c26fb0c9b25ee9c76a5cc7d25ae31b45a0430f`（与 `client/build/windows/x64/runner/Release/audioshare.msix` 同哈希，dist 是它的拷贝） |
| 运行时文件 | `audioshare.exe`、`flutter_windows.dll`、`audio_capture.dll`、`window_manager_plugin.dll`、`screen_retriever_windows_plugin.dll`、`adb.exe`、`AdbWinApi.dll`、`AdbWinUsbApi.dll`、`server` 全部在包里，另有包配套的 VC 运行时（msvcp140/vcruntime140 等） |
| exe 版本戳 | `2.3.2+1`（跟 pubspec 一致；商店看的是 MSIX Identity 里的 `2.3.2.0`） |

**包故意不签名** —— 商店在认证阶段自己签，这是正常的，不要去签它。

> 校验脚本的一个坑，别再踩：插件 DLL 的实际文件名是 **`window_manager_plugin.dll`**。
> 前一轮校验误写成 `window_manager.dll`，得到"包里缺 DLL"的错误结论，白白怀疑了一轮打包流程。
> 校验时要么用准确文件名，要么对照包内全部条目清单（`System.IO.Compression.ZipFile::OpenRead`）。

如果要重新构建：

```powershell
cd D:\AudioShare
powershell -ExecutionPolicy Bypass -File tools/package_store.ps1
```

这个脚本会构建、跑 `msix:create`、然后校验包的身份和必需文件是否齐全。构建完记得把产物拷到 `dist\audioshare-2.3.2.msix`。

**3. 商店列表文案**

沿用 2.3.0 的提交：5 个语言（`en-us`、`zh-cn`、`fr-fr`、`ja-jp`、`es-es`），描述、截图、隐私政策均已就位，**本轮不需要改动**。`docs/store-listing/<locale>.md` 里的 What's new 还是 2.3.0 的内容，若要更新见下面的草稿。

## 还要做的

### 第一步：上传包

1. 打开 <https://partner.microsoft.com/zh-cn/dashboard/products/9MX0W331FVWF/overview>
2. 进 **包**（Packages）页面 → **上传新的包**（Upload a new package）
3. 传 `dist\audioshare-2.3.2.msix`
4. 等它校验完，变成"待发布"（pending）状态
5. 如果报身份不匹配，包里的 `Identity` 必须和产品页 **Identity** 页完全一致 —— 现在的值是 `ysbing.AudioShare` / `CN=928CDDD4-FB48-4610-8DFF-FD7336ABEB2F`

旧的 2.3.1.0 包留在列表里没有问题（商店按最高版本分发给用户），不必删除。

### 第二步（可选）：更新各语言的 What's new

在现有 5 个语言的商店列表里把"更新说明 / What's new"替换为下面的一句译稿。

**zh-cn**

```
连不上手机时，窗口里新增了操作引导，一步步教你打开开发者选项里的 USB 调试。
```

**zh-tw**（不在已发布的 5 个列表语言里；若加入繁中列表可直接粘贴）

```
連不上手機時，視窗裡新增了操作引導，逐步教你開啟開發者選項裡的 USB 偵錯。
```

**en-us**

```
The window now shows a guide when no phone is connected, walking you through enabling USB debugging.
```

**fr-fr**

```
Lorsqu'aucun téléphone n'est connecté, la fenêtre affiche un guide qui explique étape par étape comment activer le débogage USB.
```

**es-es**

```
Cuando no hay ningún teléfono conectado, la ventana muestra una guía que explica paso a paso cómo activar la depuración USB.
```

**ja-jp**

```
スマホが接続されていないときに、ウィンドウに手順ガイドが表示され、USB デバッグの有効化を順番に案内します。
```

### 第三步：停在这里

**不要点"提交以进行认证"**（Submit for certification）。这一步留给用户。

## 注意事项

- **列表文案是 AI 写的**，没有母语者校对过，上线前最好过一遍
- **GitHub 那边先别动**：不打 v2.3.2 标签、不建 Release、不推送，沿用上一轮用户的要求
- 提交代码按仓库风格：短英文标题 + 说明"为什么"的正文，直推 main
- 2.3.2 只有引导这一处改动，上一版 What's new 里"界面布局随窗口缩放"那条说的是布局随当前窗口缩放，和固定 360×540 的窗口不冲突，继续保留
- 浏览器自动化工具如果不可用（此前会话出现过），Partner Center 的点击操作只能由用户完成，把步骤照抄给用户即可

## 完成后的自检

- 包在 **包** 页面显示为 2.3.2.0，状态"待发布"，没有校验错误
- （可选）5 个语言的 What's new 都显示 2.3.2 的更新说明
- **没有**点提交认证

## 如果需要重跑 App 验证

```bash
cd D:\AudioShare\client
flutter pub get
flutter gen-l10n
flutter analyze --no-fatal-infos
flutter test
```

`flutter test` 有 21 个测试，覆盖翻译完整性、locale 解析（含简繁分支）、28 个语言逐一渲染、RTL 方向、语言对话框搜索，以及连接引导（步骤文案、跟随界面语言、点击重新检测、检测中显示转圈）。
