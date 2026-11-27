# 水杉输入法（离线优先 fork）

[下载](https://github.com/que3/msime-windows/releases) · [使用说明](docs/user-guide.md) · [功能说明](docs/features.md) · [隐私说明](PRIVACY.md) · [fork 维护说明](docs/fork-notes.md) · [English README](README.en.md) · [上游项目](https://github.com/metasequoiaime/MSIME-Windows)

<!-- badges:start -->
[![Release](https://img.shields.io/github/v/release/que3/msime-windows?label=release)](https://github.com/que3/msime-windows/releases)
[![Downloads](https://img.shields.io/github/downloads/que3/msime-windows/total?label=downloads)](https://github.com/que3/msime-windows/releases)
[![License](https://img.shields.io/github/license/que3/msime-windows)](LICENSE)
<!-- badges:end -->

## 关于本 fork

本仓库（`que3/msime-windows`）是开源输入法[水杉输入法 Windows 版](https://github.com/metasequoiaime/MSIME-Windows)（`metasequoiaime/MSIME-Windows`）的 fork，基于上游 v0.14.1，本 fork 的版本号从 0.15.0 起。输入法本体、词库和绝大部分代码都是上游作者的工作，本 fork 只做了下面这些改动。

**用途**：一个离线优先、能在内网使用的构建。安装后输入法不会自己连接外网；需要联网的功能要么由用户点击触发，要么只连接用户自己填写的地址。

### 与上游的差别

- **去掉的功能**
  - 日语输入：日文输入模式、临时日语（R 模式）、中 / 日 / 英循环切换，以及安装包里的日语词库数据。
  - 候选词翻译和全部在线翻译服务，包括自定义翻译覆盖文件 `custom_translations.txt`。
  - 云候选（Google 云输入）。
  - 安装向导里选择联网功能的那一页。
  - 语音输入的全部云端识别服务商。
  - AI 联想的全部内置服务商和 Jev 模式。
- **联网规则**：安装后不会主动联网。只有下面几种情况会联网，[隐私说明](PRIVACY.md)逐项写了发到哪里、发什么：
  - 在设置里点击下载模型（语音识别模型、会议纪要的说话人模型、整句候选用的模型）。
  - 检查更新：读本仓库的 GitHub Releases。默认只在点击「检查更新」时联网；打开「自动下载更新」后才会在后台定期检查。
  - AI 联想、语音润色和会议纪要总结：默认关闭，只连接你自己填写的接口地址（OpenAI 兼容接口或 Claude 接口，内网地址也可以）。
  - 数据同步：默认关闭，只连接你自己填写的 WebDAV 或 S3 地址。

  「设置 → 高级 → 网络代理」对以上几项都生效。
- **AI 联想**：服务商只有「OpenAI 兼容」和「Claude」两种，接口地址、模型、Token 都由用户填写，没有内置地址。AI 的结果显示在候选窗的第二行，不再插进候选列表；用 `Tab` 切到这一行后按数字或空格选择（默认），或者改成用 `Ctrl + Enter`、`Ctrl + 数字` 选择，也可以用鼠标点。
- **语音输入**：识别只在本机进行，模型按需下载（五个可选，其中一个是体积很小的 Paraformer），模型目录可以更改，可以选择录音设备；录音触发方式六选一，包括单击鼠标中键和按住鼠标中键；新增纠正词；可选的语音润色只连接你自己填写的接口地址。
- **会议纪要**：新功能，默认关闭。同时录下麦克风和电脑播放的声音，在本机识别成文字并保存，可选下载说话人模型区分不同人的发言，可选 AI 总结（只连接你自己填写的接口地址，不打开就没有内容离开本机）。悬浮工具栏上原来的简繁、表情两个按钮换成了会议纪要（「纪」）和语音输入（麦克风）按钮；简繁切换仍可用 `Ctrl + Shift + F`，表情面板仍在托盘菜单里。
- **更新来源**：程序内的「检查更新」读本仓库的 [Releases](https://github.com/que3/msime-windows/releases)，不再访问上游官网的更新清单和下载镜像。

各功能的用法见[功能说明](docs/features.md)。

### 签名情况（装之前请看）

- **加载进应用和游戏的输入法 DLL 是上游官方的原文件。** 安装包里的 `MetasequoiaImeTsf.dll`（32 位和 64 位）取自上游 v0.14.1 官方安装包，带上游的代码签名，一个字节没有改过。原因是本 fork 没有代码签名证书，而游戏和反作弊程序只接受带公网受信任签名的输入法 DLL。本 fork 的所有改动都在后台程序（Server）和设置程序里。
- **本 fork 自己的程序没有签名。** 安装包、后台程序和设置程序都没有代码签名，下载和运行时 SmartScreen 可能拦截或警告。请只从本仓库的 [Releases](https://github.com/que3/msime-windows/releases) 下载，并核对发布页上的 SHA256。
- **候选窗在个别场合显示不出来。** 没有签名的后台程序不能使用 Windows 的 `uiAccess` 权限，所以在以管理员身份运行的窗口和部分系统界面之上，候选窗、悬浮工具栏可能不显示。上游的正式版没有这个限制。

### 上游

- 上游仓库：[metasequoiaime/MSIME-Windows](https://github.com/metasequoiaime/MSIME-Windows)
- 上游官网与用户文档：[msime.app](https://msime.app)、[msime.app/docs](https://msime.app/docs/)。那里讲的是上游版本，包含本 fork 已经去掉的功能。
- 想用日语输入、云候选、候选词翻译或云端语音识别，请使用上游的正式版。

## 下载与安装

- **安装包**：[Releases](https://github.com/que3/msime-windows/releases)，文件名 `MetasequoiaIME_Setup_v<版本号>.exe`
- **安装步骤与常见问题**：[docs/installation.md](docs/installation.md)

安装后用 `Win + 空格` 切换到水杉输入法。如果切换不过去、Server 反复退出或设置窗口一闪即关，多半是缺少 Visual C++ 2015–2022 Redistributable（**x64**），处理办法见安装文档的常见问题。

其他平台只有上游提供：[macOS 与 iOS](https://github.com/metasequoiaime/MSIME-Apple) · [Linux](https://github.com/metasequoiaime/MSIME-Linux)

## 反馈与贡献

- 与本 fork 的改动有关的问题（离线与联网行为、AI 联想第二行、本地语音识别、安装包与更新），在[本仓库的 Issues](https://github.com/que3/msime-windows/issues) 反馈。
- 输入法本身的通用问题和新功能建议，请到[上游仓库](https://github.com/metasequoiaime/MSIME-Windows)反馈；上游的贡献约定见[上游贡献指南](https://github.com/metasequoiaime/.github/blob/main/CONTRIBUTING.md)。设置程序里的「帮助」页「完整使用说明」打开的是本仓库的[使用说明](docs/user-guide.md)（不再有单独的「反馈」页）。
- 请注意不要在 Issue、PR、截图或日志中泄露 Token 等敏感信息。

**要动代码的话，环境要求、从源码构建、打包和提交前检查写在 [CONTRIBUTING.md](CONTRIBUTING.md) 里；本 fork 特有的约束（不能改 `windows/` 和 DLL 与 Server 之间的协议等）写在 [docs/fork-notes.md](docs/fork-notes.md) 里。**

## 文档

- [功能说明](docs/features.md)：功能简介、各功能的用法与软件截图
- [安装说明](docs/installation.md)：环境要求、安装步骤与常见问题
- [隐私说明](PRIVACY.md)：哪些功能会联网、发什么、怎么关
- [fork 维护说明](docs/fork-notes.md)：设计决定、构建打包发布流程、已知限制
- [项目结构](docs/project-structure.md)：目录职责与引擎来源

## 开源协议与致谢

GPL-3.0，与上游相同，许可证全文见 [LICENSE](LICENSE)，第三方组件与数据的声明见 [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt)。

水杉输入法由上游作者与贡献者开发，版权归各自所有；本 fork 的改动同样以 GPL-3.0 发布，完整的改动记录在本仓库的提交历史里。

上游的代码签名策略见 [docs/code-signing-policy.md](docs/code-signing-policy.md)，那份文档讲的是上游自己的发布流程，本 fork 的安装包不经过它。

## 参考

### Windows 开源输入法参考

以下是一些 Windows 的开源输入法的参考项目。

- [Microsoft TSF IME Demo](https://github.com/microsoft/Windows-classic-samples/tree/main/Samples/IME/cpp/SampleIME)
- [weasel](https://github.com/rime/weasel)
- [PIME](https://github.com/EasyIME/PIME)
- [WindInput](https://github.com/huanfeng/WindInput)

### 一些其他输入法相关的资源

- 微软双拼方案来源：<https://www.bilibili.com/opus/550351671882601523>

## 赞赏上游作者

下面是上游作者的赞赏码，与本 fork 无关。如果水杉输入法对您有帮助，欢迎请上游作者吃个烤红薯/烤玉米/烤栗子/烤白果。

<img src="docs/images/sponsor-wechat.jpg" width="300" alt="苏小凡 Channel 的微信赞赏码">
