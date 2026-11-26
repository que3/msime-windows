# 安装水杉输入法（离线优先 fork）

> 本文描述本 fork（`que3/msime-windows`）的安装流程。具体版本号、下载链接与该版本的已知问题一律以 [Releases](https://github.com/que3/msime-windows/releases) 页面为准——这里不写死版本号，避免文档落后于实际发布。上游版本的安装说明见[上游仓库](https://github.com/metasequoiaime/MSIME-Windows)。

## 目录

- [环境要求](#环境要求)
- [下载](#下载)
- [安装与注意事项](#安装与注意事项)
- [在Windows中启用水杉](#在Windows中启用水杉)
- [常见问题](#常见问题)

## 环境要求

| 项目 | 要求 |
|---|---|
| 操作系统 | Windows 10 / Windows 11 |
| 处理器架构 | 64 位 Windows。安装包同时带 64 位与 32 位的输入法 DLL，所以 64 位系统上的 32 位应用里也能用 |
| 磁盘空间 | 以 Releases 页面上安装包的实际大小为准；另外按需下载的语音模型每个约 78 MB～842 MB，整句候选模型另计 |
| 网络 | 安装和日常输入都不需要联网。只有点击下载模型、检查更新，以及自己配置了接口地址的 AI 联想、语音文本润色和数据同步才会联网，详见[隐私说明](../PRIVACY.md) |
| 其他 | 使用手写识别需先在 Windows 中安装「中文手写包」 |
| Visual C++ 运行库 | **需要 x64 版**。TSF DLL 采用静态 CRT 构建，被加载进宿主进程时不依赖 MSVCP140 / VCRUNTIME140；但 Server 与设置程序是动态 CRT 的 64 位程序，缺少运行库时会表现为服务反复退出、设置窗口一闪即关。详见下文[常见问题](#常见问题) |

## 下载

只从本仓库的 GitHub Releases 下载：

1. 打开 [Releases 页面](https://github.com/que3/msime-windows/releases)。
2. 下载带 **Latest** 标记的那个版本里的 `MetasequoiaIME_Setup_v<版本号>.exe`。
3. 核对 SHA256：在 PowerShell 里运行 `Get-FileHash .\MetasequoiaIME_Setup_v<版本号>.exe -Algorithm SHA256`，与发布页上该文件的 SHA256 一致才安装。

**安装包没有代码签名。** 本 fork 没有代码签名证书，下载或运行安装包时浏览器和 Windows SmartScreen 可能拦截或警告，所以上面第 3 步的校验不要省。原因和影响见 [README 的「签名情况」](../README.md#签名情况装之前请看)。

本 fork 只有这一个发布渠道，没有上游的 nightly、dev build 和官网下载页，也不使用上游的更新清单。

## 安装与注意事项

双击安装包，按安装向导提示完成安装。

- 程序默认装在 `C:\Program Files\metasequoiaime`
- 向导里可以更改数据目录（词库、配置、用户词库、皮肤、下载的模型都在那里），默认 `%LOCALAPPDATA%\metasequoiaime`
- 向导里没有选择联网功能的页面，安装过程不联网
- 安装程序会把水杉输入法加入输入法列表，无须手动添加
- 安装完成后自动启动 `MetasequoiaImeServer`
- 可以直接覆盖安装在上游版本之上：用户词库和配置会保留，但上游版本里已被本 fork 移除的功能（日语输入、云候选、候选词翻译、云端语音识别、内置 AI 服务商）的配置会被丢弃，旧版留下的日语词库文件会被清掉

升级本 fork 的新版本时同样直接覆盖安装。升级前请先在「设置 → 语音输入 → 纠正词」里点「导出…」备份纠正词，原因见[功能说明](features.md#纠正词)。

## 在Windows中启用水杉

使用 `Win + 空格` 在已安装的输入法之间切换，或用 `Ctrl + Shift` 切换。

## 常见问题

### 安装后无法切换到水杉，或设置窗口一闪即关

绝大多数情况是缺少 **Visual C++ 2015–2022 Redistributable（x64）**，或者装的版本太旧。

TSF DLL 被加载进宿主程序进程，采用静态 CRT 构建，不依赖运行库；但 Server 和设置程序是独立的 64 位程序，采用动态 CRT，缺少运行库时进程会在启动阶段直接退出。典型表现有三种：切换不到水杉输入法、Server 反复退出、设置窗口打开后立即消失。

到[微软官方下载页](https://learn.microsoft.com/zh-cn/cpp/windows/latest-supported-vc-redist?view=msvc-170)下载 `vc_redist.x64.exe` 安装，然后重启 Windows。

**注意 x86 与 x64 是两套独立的运行库。** 即使机器上已经装了较新的 x86 版本，也不能替代这里需要的 x64 版本。Windows 事件查看器里如果记录了 `MetasequoiaImeServer.exe` 或 `MetasequoiaImeSettings.exe` 因 `MSVCP140.dll` 或 `VCRUNTIME140.dll` 无法启动，就是这个原因。

### 候选窗始终不出现

候选窗由 Server 用 Direct2D 绘制，不依赖 WebView2 Runtime。先按上一节确认 x64 运行库已安装，再在任务管理器里确认 `MetasequoiaImeServer.exe` 正在运行。在独占全屏的游戏里，候选窗会被有意隐藏，以免把游戏切出全屏。

### 在以管理员身份运行的窗口里候选窗不出现

这是本 fork 的已知限制。上游正式版的 Server 带 Windows 的 `uiAccess` 权限，候选窗可以浮在高权限窗口之上；这个权限只发给带受信任代码签名的程序，本 fork 的 Server 没有签名，所以不带它。结果是在以管理员身份运行的程序（管理员终端、以管理员打开的记事本等）和部分系统界面之上，候选窗、悬浮工具栏可能不显示。普通权限的程序不受影响。

### SmartScreen 或杀毒软件拦截

安装包和后台程序没有代码签名，是新出现的未知文件，被拦截或警告属于预期情况。先按[下载](#下载)一节核对 SHA256，确认文件就是发布页上的那一份，再决定是否放行。自查和加白的办法见[杀毒软件误报](antivirus-false-positives.md)。

### 手写识别没有候选结果

需要先在 Windows 中安装「中文手写包」：设置 → 时间和语言 → 语言和区域 → 中文（简体，中国）→ 语言选项 → 手写。

### 语音输入按了快捷键没有反应

语音识别用的是下载到本机的模型。先在「设置 → 语音输入 → 本地模型」里下载并选中一个模型，再打开「启用语音输入」；模型没装好时按快捷键只会提示去设置页下载。

### 其他问题

与本 fork 的改动有关的问题在[本仓库的 Issues](https://github.com/que3/msime-windows/issues) 中反馈；输入法本身的通用问题请到[上游的 Issues](https://github.com/metasequoiaime/MSIME-Windows/issues) 反馈。为便于定位，请附上：输入法版本号、Windows 版本（`Win + R` 输入 `winver`）、出问题的宿主程序、以及最小复现步骤。

与按键、候选窗相关的问题，可以在设置 → 高级里打开“Server 端日志”或“TSF 端日志”，复现一次后在数据目录的 `logs` 文件夹取最近生成的那份文件附上。也可以直接改数据目录下的 `config.toml`（默认 `%LOCALAPPDATA%\metasequoiaime\config.toml`，安装时若选了别的位置就在那里）的 `[general]` 段，设 `diagnostic_log = true` 或 `tsf_diagnostic_log = true`。文件名带生成时间，Server 与 TSF 各写一个文件，最多保留最近 10 个。日志只记录状态、耗时和错误码，不含按键、预输入或候选文本。
