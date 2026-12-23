# 交接提示词：把 AudioShare 2.4.1 发布到微软商店

> 这段话是给接手的 AI 助手或同事看的，直接整段复制粘贴即可。上一版在旁边：`PARTNER-CENTER-UPLOAD-2.3.2.md`。

---

## 任务

把 AudioShare 2.4.1 更新包上传到微软商店的 Partner Center。商店一览里的"此版本的新增功能"已经改好并保存，**只剩上传包这一步**。
**最后一步"提交以进行认证"的按钮必须留给我（用户）自己点，不要代劳。**

## 项目背景

AudioShare 是一个 Flutter 桌面应用，把 Windows / macOS 的系统音频通过 ADB（USB 或 Wi-Fi）传到安卓手机。
仓库在 `D:\AudioShare`，GitHub 是 `ysbing/AudioShare`，主分支 `main`。
Partner Center 产品页：<https://partner.microsoft.com/zh-cn/dashboard/products/9MX0W331FVWF/overview>

## 已经做完的部分（不用重做）

**1. 版本号与代码**

- `client/pubspec.yaml` 版本是 `2.4.1+1`（MSIX 包版本是 `2.4.1.0`，高于商店里现有的 2.3.2.0，Partner Center 按这个判断新旧）
- 商店里现在还是 2.3.2，这次一口气跨过两个版本：
  - `7aef120 Release v2.4.0`——手机端改用低延迟 AAudio 输出，新增抖动缓冲和流式传输协议
  - `f2ca5ee Release v2.4.1`——修复电脑输出为 96 kHz 时部分手机没有声音的问题（先把 AudioTrack 缓冲填满，再等待播放头）
- 这两个提交连同标签 `v2.4.0`、`v2.4.1` 都已经在 GitHub 上（`main` 与 `origin/main` 同步），本轮不需要再动 GitHub

**2. MSIX 包已构建并校验完毕**

文件在 `dist/audioshare-2.4.1.msix`（21.3 MB，22,292,062 字节）。

| 项 | 值 |
| --- | --- |
| 包版本 | `2.4.1.0` |
| Identity Name | `ysbing.AudioShare` |
| Publisher | `CN=928CDDD4-FB48-4610-8DFF-FD7336ABEB2F` |
| 架构 | `x64`（TargetDeviceFamily `Windows.Desktop`，MinVersion `10.0.17763.0`） |
| 资源语言 | 28 个 `<Resource Language="...">`，已写进 AppxManifest.xml |
| SHA256 | `ee45c44b798db4babe009a287bb57c5d0e5b6cc5ed6be9a9a23e557790c08037`（与 `client/build/windows/x64/runner/Release/audioshare.msix` 同哈希，dist 是它的拷贝） |
| 运行时文件 | `audioshare.exe`、`flutter_windows.dll`、`audio_capture.dll`、`window_manager_plugin.dll`、`screen_retriever_windows_plugin.dll`、`adb.exe`、`AdbWinApi.dll`、`AdbWinUsbApi.dll`、`server` 全部在包里，另有包配套的 VC 运行时（msvcp140/vcruntime140 等），共 119 个条目 |
| exe 版本戳 | `2.4.1+1`（跟 pubspec 一致；商店看的是 MSIX Identity 里的 `2.4.1.0`） |

**包故意不签名** —— 商店在认证阶段自己签，这是正常的，不要去签它。

> 校验脚本的一个坑，别再踩：插件 DLL 的实际文件名是 **`window_manager_plugin.dll`**。
> 校验时要么用准确文件名，要么直接用 `[System.IO.Compression.ZipFile]::OpenRead()` 读包内全部条目清单来核对。

如果要重新构建：

```powershell
cd D:\AudioShare
powershell -ExecutionPolicy Bypass -File tools\package_store.ps1
```

这个脚本会构建、跑 `msix:create`，然后校验包的身份和必需文件是否齐全。它只产出 `client\build\windows\x64\runner\Release\audioshare.msix`，构建完记得自己拷到 `dist\audioshare-2.4.1.msix`。

**3. Partner Center 里已经做好的**

- 在产品页点了"开始更新"，新建了 **提交 5**（submission id `1152921505702810402`），各模块状态如下：
  - 定价和可用性、属性、提交选项：未更改（继承上一版；定价页打开确认过，保存按钮是灰的）
  - 年龄分级：完成
  - Store 一览：已更新——6 个列表语言的"此版本的新增功能"都已替换并逐一读回核对过（文案见下）
  - 包：**未更改**，列表里还是 `audioshare-2.3.2.msix`（v2.3.2.0）
- 这次实际有 **6 个**列表语言，比 2.3.2 文档里写的 5 个多了 `zh-tw`（繁体）。列表页 URL 模板：
  `.../submissions/1152921505702810402/listings?languageid=<id>&languagecode=<code>`，其中 en-us=4、zh-cn=5、fr-fr=19、ja-jp=17、es-es=15、zh-tw=88
- 已保存到商店一览的"此版本的新增功能"：

**zh-cn**

```
音频传到手机的延迟大幅降低；新增抖动缓冲和流式传输协议，网络繁忙时播放更平滑。修复了电脑输出为 96 kHz 时部分手机没有声音的问题。
```

**zh-tw**

```
音訊傳到手機的延遲大幅降低；新增抖動緩衝與串流通訊協定，網路繁忙時播放更順暢。修正了電腦輸出為 96 kHz 時部分手機沒有聲音的問題。
```

**en-us**

```
Audio now reaches your phone with much lower delay, and playback stays smooth on busy networks thanks to a new jitter buffer and streaming protocol. Fixed a bug that left some phones silent when the computer's output ran at 96 kHz.
```

**fr-fr**

```
Le son arrive désormais sur votre téléphone avec une latence nettement réduite, et la lecture reste fluide même sur un réseau chargé grâce à un nouveau tampon de gigue et à un protocole de diffusion. Correction d'un bug qui laissait certains téléphones muets lorsque la sortie de l'ordinateur était réglée sur 96 kHz.
```

**es-es**

```
El audio llega a tu teléfono con mucha menos latencia y la reproducción se mantiene fluida incluso en redes congestionadas gracias a un nuevo búfer de jitter y a un protocolo de streaming. Se corrigió un error que dejaba algunos teléfonos sin sonido cuando la salida del equipo estaba a 96 kHz.
```

**ja-jp**

```
スマホへの音声伝送の遅延が大幅に短縮され、新しいジッターバッファとストリーミングプロトコルにより、ネットワークが混雑していても再生がスムーズになりました。パソコンの出力が 96 kHz の場合に一部のスマホで音が出なくなる問題を修正しました。
```

## 还要做的

### 第一步：上传包

1. 打开 <https://partner.microsoft.com/zh-cn/dashboard/products/9MX0W331FVWF/submissions/1152921505702810402/packages>
   （或者从产品页进 **提交 5 → 程序包**）
2. 把 `D:\AudioShare\dist\audioshare-2.4.1.msix` 拖进页面上方的上传区，或者点 **browse your files.** 选这个文件
3. 等它上传并校验完，页面下方 **Windows 10 packages** 表里应出现 `audioshare-2.4.1.msix` / `v2.4.1.0` / `X64`
4. 拉到页面底部点 **Save**。不点的话刷新页面包就没了
5. 回到概述页确认 **程序包** 一行显示 2.4.1.0，没有校验错误

如果报身份不匹配，包里的 `Identity` 必须和产品页 **Identity** 页完全一致 —— 现在的值是 `ysbing.AudioShare` / `CN=928CDDD4-FB48-4610-8DFF-FD7336ABEB2F`。
旧的 2.3.2.0 包留在列表里没有问题（商店按最高版本分发给用户），不必删除。"Make this update mandatory" 不用勾。

> **给浏览器自动化工具的提示**：这一步卡在"选文件"上。通过 Chrome 的 ChatGPT 扩展上传文件，需要先在 `chrome://extensions` → ChatGPT 扩展 → 详情 里打开"允许访问文件网址"，否则 `filechooser.setFiles` 会直接报错；Codex 内置浏览器可以绕开这个限制，但需要先在里面登录 Partner Center。两者都要用户亲手操作。实在不行，由用户把文件拖进上传区，其余步骤自动化工具都能做。

### 第二步：停在这里

**不要点"提交以进行认证"**（Submit for certification）。这一步留给用户。

## 注意事项

- **列表文案是 AI 写的**，没有母语者校对过，上线前最好过一遍
- **GitHub 那边不用动**：`v2.4.0`、`v2.4.1` 标签已经在远端，本轮不建 Release
- 提交代码按仓库风格：短英文标题 + 说明"为什么"的正文
- 包故意不签名，不要去签
- 2.3.2 文档里说列表语言是 5 个，实际 Partner Center 上有 6 个（含 `zh-tw`），以后更新 What's new 别漏了繁体
- 浏览器自动化工具如果不听话，Partner Center 的点击操作只能由用户完成，把步骤照抄给用户即可

## 完成后的自检

- **程序包** 页面显示 `audioshare-2.4.1.msix` / v2.4.1.0，状态"待发布"（Validated），没有校验错误，并且已经点过 Save
- 概述页 **程序包** 一行显示 2.4.1.0
- 6 个语言的 What's new 都显示 2.4.1 的更新说明
- **没有**点提交认证