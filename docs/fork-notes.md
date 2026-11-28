# fork 维护说明

写给维护本 fork（`que3/msime-windows`）的人：为什么这样设计、哪些东西不能动、怎么构建打包发布、哪些事还没有在真机上验证过。面向用户的说明在 [README](../README.md)、[使用说明](user-guide.md)、[功能说明](features.md) 和[隐私说明](../PRIVACY.md)。

## 概况

- 基于上游 `metasequoiaime/MSIME-Windows` 的 tag `v0.14.1`（commit `c9fae224`）。本 fork 的版本号从 `0.15.0` 起，真源是仓库根的 `version.txt`。
- 目标是「离线优先」：安装后除了「用户点击下载模型」和「检查更新」之外不主动连任何外网；AI 相关功能只连用户自己填写的地址（可以是内网）。
- 相比上游去掉了日语输入、候选词翻译、云候选、云端语音识别、内置 AI 服务商与 Jev 模式；重做了 AI 联想（结果显示在候选窗第二行）和语音输入（只在本机识别）；更新来源改成本仓库的 GitHub Releases。清单见 [README](../README.md#与上游的差别)。
- 所有改动都在 Server 进程和设置进程里（`server/`、`engine/`、`ui/`、`installer/`、`scripts/`）。`windows/`、`.github/`、`vendor/` 与上游 v0.14.1 完全一致。

## 为什么复用官方 DLL

输入法由两部分组成：被加载进每个应用进程的 TSF DLL（`MetasequoiaImeTsf.dll`），和常驻后台的 Server。游戏和反作弊程序只接受带公网受信任代码签名的进程内 DLL，没有签名的输入法 DLL 在这类程序里根本加载不了。本 fork 没有代码签名证书，所以**安装包里的 TSF DLL 直接用上游官方 v0.14.1 已签名的原文件**，一个字节不改；本 fork 想做的事全部放在不需要被别的进程加载的 Server 和设置程序里。

做法：

- `scripts/official-tsf.lock.json` 钉住官方安装包 `MetasequoiaIME_Setup_v0.14.1.exe` 的下载地址、大小和 SHA256，两个 DLL（32 位、64 位）各自的大小、SHA256 和文件版本（`0.14.1.0`），以及签名证书的 Subject 与指纹。锁里的摘要是在 Authenticode 状态为 `Valid` 的文件上算的，摘要一致就说明签名原样保留。
- `scripts/fetch-official-tsf.py` 按锁下载官方安装包（或用 `--installer` 指定本地副本，不联网），从 Inno Setup 的固实压缩流里切出两个 DLL，只接受摘要与锁逐字节一致的结果。
- `installer/Prepare-PackageFiles.ps1` 取用时再核对一遍摘要、Authenticode 状态和签名证书指纹，对不上就拒绝打包。任何签名脚本都不碰 `installer/tsf_dll/`。

这个决定带来四条约束，改代码前必须知道：

1. **`windows/` 不许改。** 改了也进不了安装包。
2. **DLL 与 Server 之间的线上协议不许改。** 官方 DLL 是按 v0.14.1 的 `engine/contracts/` 头文件编出来的。`windows_ipc.h`、`ipc_negotiation.h`、`ipc_protocol_limits.h`、`temporary_japanese_input.h`、`trilingual_input.h`、`voice_composition_pipe.h`、`key_chord.h`、`input_state_shortcuts.h`、`mid_sentence_helpcode.h`、`direct_helpcode.h`、`v_mode_input.h`、`uiless_page.h`、`preedit_caret_map.h`、`candidate_digit_key.h`、`date_time_input.h`、`enumeration_comma.h`、`dictionary_lookup_keys.h`、`punctuation/` 等 DLL 也在用的头文件，opcode 编号、能力位、结构体布局、payload 语义都保持原样。Server 可以不再启用某个功能，但必须继续按旧协议对 DLL 说话：日语输入移除后，`InputModeChanged` 恒发 `"0"`，握手里不再声明 `TrilingualCycle` / `TemporaryJapaneseLongVowel` 能力位。只有 `engine/contracts/webview/`（设置窗口内部的消息契约，DLL 不用）可以改。
3. **官方 DLL 会绕过 Server 直接读 `config.toml` 里的少数键**（`windows/src/Utils/FanyUtils.cpp`）：`[input] default_ime_mode`、`punctuation_lock`、`[input] mode`、`[language_bar] *`、`[keybindings] *`、`[general] candidate_translations`、`vim_mode_apps`。所以删功能不能只从模板里删键：Server 每次加载配置时还要把用户配置里残留的值改写掉（`input.mode = "japanese"`、`keybindings.trilingual_cycle = true`），否则 DLL 会自己进入日语按键模式，和 Server 的认识对不上。
4. **Server 不带 `uiAccess`。** 见下文[已知限制](#已知限制)。

顺带的两个现象：TSF DLL 装在 `System32\IME\MetasequoiaIME\msime_v<本 fork 版本>` 下，目录名用的是本 fork 的版本，DLL 自己的版本资源却是 `0.14.1.0`，这是预期的，没有任何地方比较这两个版本；`scripts/apply_version.py` 只改 `windows/` 的版本资源，本 fork 不跑它。

### 以后怎么换到更新的上游版本

这个流程还没有实际走过，下面是按现有脚本的行为推出来的步骤。换 DLL 版本要当成一次需要评审的变更。

1. **拿到新的官方安装包和两个 DLL 的摘要。** `fetch-official-tsf.py` 只会核对、不会替你算出新摘要。在一台测试机上安装上游官方新版本，对 `System32\IME\MetasequoiaIME\msime_v<版本>\MetasequoiaImeTsf.dll` 和 `SysWOW64\...` 下的那一份分别运行 `Get-FileHash -Algorithm SHA256`、`Get-AuthenticodeSignature`（状态必须是 `Valid`，记下签名证书的 Subject 和 Thumbprint）并读 `VersionInfo.FileVersion` 和文件大小；安装包本身也算一次 SHA256 和大小。上游的签名证书可能更换（上游文档说以后改用 SignPath），以实际文件为准。
2. **更新 `scripts/official-tsf.lock.json`**：`version`、`installer`（`name` / `url` / `size` / `sha256`）、`signer`（`subject` / `thumbprint`）、`files` 下两项的 `file_version` / `size` / `sha256`。然后跑 `python scripts/fetch-official-tsf.py --force`，它能按新锁切出两个 DLL 就说明锁是对的；`python -m unittest discover -s tests -p "test_fetch_official_tsf.py"` 也要过。
3. **把 Server 侧的改动搬到新的上游 tag 上**，例如 `git rebase --onto v<新版本> v0.14.1 <分支>`，或者把上游 tag 合并进来。冲突主要会出现在本 fork 删过功能的地方：上游在日语、翻译、云候选、云端语音上的后续修改一律不要，Server 里对应的协议应答保持「恒发关闭值」。
4. **核对线上协议和 DLL 的行为有没有变。** 至少比较这几处在两个上游 tag 之间的差异：

   ```powershell
   git diff v0.14.1 v<新版本> -- engine/contracts/ ':!engine/contracts/webview'
   git diff v0.14.1 v<新版本> -- windows/src/Utils/FanyUtils.cpp
   git diff v0.14.1 v<新版本> -- windows/src/Composition/CompositionProcessorEngine_KeyClassify.cpp
   ```

   第一条是线格式、opcode 和能力位；第二条是 DLL 直接读哪些配置键；第三条是 DLL 把哪些按键交给 Server（AI 第二行的 Tab 和 Ctrl 两种选择方式都依赖它）。上游新增了能力位或 opcode 时，Server 要么实现它，要么确认「不声明这个能力位」时新 DLL 的行为是可接受的。
5. **重新确认被删功能的中和逻辑仍然成立。** 新 DLL 如果开始读新的配置键、或者对旧键有了新的解释，`server/src/config/ime_config_template.cpp` 里改写残留值的逻辑要跟着补。
6. 改 `version.txt`，按下文重新构建、打包、核对，并在真机上把[已知限制](#已知限制)里列的手工验证项全部过一遍。

## 联网规则

规则只有一句：**安装后不会自己联网**。能联网的代码路径只有下面这些，每一条要么由用户点击触发，要么只连用户自己填写的地址。全部经过 `server/src/utils/network_proxy.*`（设置 → 高级 → 网络代理）。

| 什么时候 | 代码 | 连到哪里 |
|---|---|---|
| 在语音输入页点模型的「下载」 | `server/src/settings/local_asr_download.cpp`，地址与摘要在 `server/src/voice-input/local_asr_catalog.h` | `github.com` 上 `k2-fsa/sherpa-onnx` 的 release 资产（运行库、断句模型、识别模型），按固定大小和 SHA256 校验 |
| 在会议纪要页点「说话人模型」的「下载」 | `server/src/settings/local_asr_download.cpp` 的 `StartSpeakerDownload`，地址与摘要在 `server/src/voice-input/local_asr_catalog.h` | `github.com` 上 `k2-fsa/sherpa-onnx` 的 release 资产（pyannote 分段模型、3D-Speaker 声纹模型），按固定大小和 SHA256 校验 |
| 会议纪要结束后的 AI 总结，**仅当**「AI 纪要总结」已开且「AI 服务」页地址和模型都已填写 | `server/src/meeting/meeting_summary.*`（分块与请求组装）→ 阶段 B 接 `server/src/ai/chat_completions.cpp` | 用户在「AI 服务」页填写的接口地址 |
| 在输入页「整句候选」点 Trigram 模型或神经网络模型（效果优先）的「下载」 | `server/src/settings/model_download.cpp`，规格在 `lattice_model.cpp`、`neural_model.cpp` | `github.com` 上 `metasequoiaime/chinese-ime-lm` 的 release 资产，按固定大小和 SHA256 校验 |
| 在同一处点 octagram 语法模型的「下载」 | `server/src/settings/collocation_model.cpp` | 万象 LTS：首次下载先试镜像 `cnb.cool`，再试 `github.com` 上的 `amzxyz/rime-wanxiang-data`；八股文：`github.com` 上的 `lotem/rime-octagram-data`；白霜：`raw.githubusercontent.com` 上的 `gaboolic/rime-frost`。只做格式校验，没有钉哈希 |
| 在关于页点「检查更新」 | `server/src/settings/native/native_page_about.cpp` → `native_settings_update_download.cpp` | `api.github.com` 的 `repos/que3/msime-windows/releases/latest`；有新版本且资产带 SHA256 时接着从 `github.com` 下载安装包 |
| 后台检查更新，**仅当**用户打开了「自动下载更新」（`appearance.auto_download_update`，默认关） | Server 里的 `server/src/settings/update_check.cpp`：启动 2 分钟后一次，之后每 6 小时一次 | 同上 |
| 打字时的 AI 联想，**仅当**总开关已开且接口地址和模型都已填写 | `server/src/ai/ai_assistant*.cpp` → `chat_completions.cpp` | 用户填写的接口地址 |
| 录音结束后的语音润色，**仅当**润色已开且接口地址和模型都已填写 | `server/src/voice-input/voice_input_service.cpp` → `server/src/ai/chat_completions.cpp` | 用户填写的接口地址 |
| 在 AI 联想页或 AI 服务页点「测试连接」「查询模型」 | `server/src/settings/api_credential_test.cpp`（宿主服务名 `ai.assistant` / `ai.service`） | 用户填写的接口地址 |
| 在数据同步页点「测试连接」「立即上传」「刷新设备」「恢复…」 | `server/src/settings/sync_service.cpp` → `remote_store_*.cpp` | 用户填写的 WebDAV 或 S3 地址 |

不在表里的几件事：

- 语音识别不联网，音频不会被写进任何网络连接。Server 只链接引擎语音库的麦克风采集目标 `MetasequoiaIme::VoiceCapture`，库里的云端转写与润色类（`MetasequoiaIme::Voice`）源码还在 `engine/voice/`，但产品的可执行文件不链接它。
- 设置窗口里的链接（帮助页的「完整使用说明」指向本仓库的 `docs/user-guide.md`、关于页的许可与隐私、各模型旁的「浏览器下载」）只是让系统浏览器打开网址，输入法自己不请求。
- 安装器不联网。缺 VC 运行库时它会问要不要用浏览器打开微软的下载地址。
- `collocation::CheckForUpdates`（打开设置窗口时探测 octagram 模型有没有新版本）的代码还在，但调用点已经去掉，见 `server/src/settings/settings_app.cpp` 里的注释。不要把它接回「自动」触发。
- TSF DLL 不联网。

改动网络相关代码后的自查办法：在产品源码里搜真正发请求的网络 API。

```powershell
git grep -l -E "WinHttp|curl_easy|InternetOpen|URLDownloadToFile|WSAStartup" -- server/src engine ui log installer windows/src ':!*/tests/*'
```

写本文时的结果是下面这些文件，多出一个就说明有了新的联网点：

- `server/src/ai/chat_completions.cpp`（AI 联想、语音润色与会议纪要总结的传输层）
- `server/src/settings/api_credential_test.cpp`
- `server/src/settings/model_download.cpp`、`collocation_model.cpp`、`collocation_model.h`、`local_asr_download.cpp`（含会议纪要的说话人模型下载）
- `server/src/meeting/meeting_summary.cpp`（会议纪要 AI 总结的请求组装与分块；传输层由阶段 B 接 `chat_completions.cpp`，本文件自己不发请求）
- `server/src/settings/native/native_settings_update_download.cpp`（手动检查和后台检查共用）
- `server/src/settings/remote_store_common.cpp`
- `server/src/utils/network_proxy.cpp`、`network_proxy.h`（代理设置本身）
- `engine/voice/src/cloud_stt_worker.cpp`、`http_client.cpp`、`text_polisher.cpp`（不进产品，见上）

新增任何一条联网路径，都要同时更新上面的表、这份清单和 [PRIVACY.md](../PRIVACY.md)。

**HTTPS 的证书校验。** 走 libcurl 的请求（AI 联想、语音润色、会议纪要总结、测试连接、查询模型、数据同步）照常校验证书链和主机名；证书的吊销信息（CRL / OCSP）取不到时不因此判失败（`NetworkProxy::ApplyToCurl` 里的 `CURLSSLOPT_REVOKE_BEST_EFFORT`）。Windows 的 Schannel 默认是「吊销检查不成功就握手失败」，而内网和受限网络里那些吊销服务器正好访问不到，结果是接口明明可达、HTTPS 却连不上。吊销信息取得到时照常生效。

构建和打包时的下载（官方安装包、词库、随包的神经模型、Inno Setup 语言文件、vcpkg 依赖）是维护者机器上的事，与上面这条针对最终用户的规则无关。

## 与上游的同步

本 fork 基于上游 tag `v0.14.1`，不合并上游分支：上游之后的提交有相当一部分落在 `windows/`（DLL，本 fork 不能改）、线上协议，或者本 fork 已经移除的功能（翻译、云候选、内置 AI 服务商）上。上游的修复按条评估，适用的摘取或手工移植，提交说明里写明上游的提交号。

已移植（截至上游 `develop` 的 `9b0f5689`，2026-11-26）：

| 上游提交 | 内容 | 说明 |
|---|---|---|
| `410060bc`（#1575） | 词表外字符不再参与神经重排打分 | 原样摘取 |
| `8e826a28`（#1581） | 证书吊销服务器不可达时不让 HTTPS 整体失败 | 只取这一项；另两项针对已移除的 SiliconFlow 与 Jev |
| `e2c2540b`（#1310） | 提交键校验候选页归属，避免首字被空格或标点吞掉 | 只取后台部分；DLL 部分（自绘候选的宿主里首键后主动向后台要候选页）不能取 |

评估后没有移植的修复：`8fdf5530`（语言栏图标，纯 DLL）；`3a8ad32e`（五笔候选排序与五笔调频，和 98 / 新世纪码表捆在一起，需要上游还没发布的新词库）；`5ebf9acd`、`ec3dd6ca`、`d5af8233`（修的是上游在 v0.14.1 之后才加的功能）。

## 其他设计决定

- **AI 联想只有两种协议，地址全部手填。** 服务商 id 只有 `openai`（OpenAI 兼容的 Chat Completions）和 `claude`（Anthropic Messages）。代码里没有任何内置的公网地址；地址、模型、Token 按服务商分槽保存（`endpoint_openai` / `model_openai` / `token_openai` 与 `*_claude`）。协议层集中在 `server/src/ai/chat_protocol.{h,cpp}`：地址规范化（只有路径为空、`/` 或以 `/v1` 结尾时才补全）、请求头和请求体、回复解析。AI 联想、语音润色、测试连接、查询模型都用它，不要各写一份。
- **AI 结果放在候选窗第二行，不进候选列表。** 原因是异步返回的结果插进候选列表会把用户正要选的词挤走。候选列表只有本地候选，位置不因 AI 返回而变化；结果到达且输入未变时才在下方多画一行。选择方式由 `[ai_assistant] row_select_mode` 决定：`tab`（默认）用 `Tab` 切到第二行后按数字或空格；`ctrl` 用 `Ctrl + Enter` / `Ctrl + 数字`；鼠标点击两种方式下都可以。两条按键通路都受官方 DLL 的行为约束：有候选时 DLL 本来就把 Tab、数字、空格交给 Server 决定，所以 `tab` 方式不需要 DLL 配合；`Ctrl + Enter` / `Ctrl + 数字` 只有在 `config.toml` 的 `[general] candidate_translations = true` 时 DLL 才转给 Server，所以这个键变成 Server 自己维护的内部开关（AI 联想已开启、地址已填且 `row_select_mode = "ctrl"` 时写 `true`，其余情况写 `false`），不进设置页，模板里注明勿手改。UI-less 宿主（游戏自绘候选）不显示第二行。写本文时这一项还在实现中，细节以代码为准。
- **语音识别只走本机。** 用按需下载的 sherpa-onnx 运行库和模型（`server/src/voice-input/local_asr.*`）；模型是否已安装每次看磁盘上的实际文件，不看标记文件；模型目录可配置（`[voice_input] local_asr_model_dir`）。录音触发方式是单选的 `hotkey_mode`，鼠标中键的两种方式靠 `WH_MOUSE_LL` 低级钩子实现，钩子过程只看中键的按下和抬起。纠正词在 `<数据目录>\voice_corrections.txt`，由 `server/src/voice-input/voice_corrections.{h,cpp}` 读写，Server 和设置进程共用。
- **更新检查读 GitHub Releases API。** 仓库只写在 `server/src/settings/update_channel.h` 的 `kReleaseRepositorySlug` 一处。本 fork 的包没有受信任签名，所以 `kReleasesAreSigned = false`：不做 Authenticode 强制校验，完整性只靠 Release 资产的 SHA256 `digest`，摘要不符仍然拒绝安装；资产没有 digest 时不自动下载，只提示有新版本。以后有了证书，把那个常量改成 `true`。
- **旧配置的迁移。** 从上游版本升级上来的 `config.toml` 在第一次加载时迁移一次并写回：语音的四个旧快捷键开关（`hotkey_ralt` 等）按 ralt > ctrl_f9 > ctrl_win > rctrl_ralt 的顺序折成 `hotkey_mode`；旧的 `polish_endpoint` / `polish_model` 在新的 OpenAI 槽位为空时搬进去；已移除功能的键和整节（各翻译服务、云端语音的凭据等）在按模板合并时丢弃。
- **新增或删除配置键要四处同步**：`server/src/config/ime_config*.{h,cpp}`、`installer/default_config/config.default.toml`、`server/assets/config/config.toml`、`server/src/settings/settings_app.cpp`（`BuildConfigMessage` 的快照字段和 `ApplyConfigUpdate` 的分发）。升级合并以模板为骨架，模板里没有的键会被丢弃。

## 构建、打包与发布

### 环境

- Windows 10 / 11，PowerShell 7（`pwsh`；Windows PowerShell 5.1 不行，脚本用到 `utf8NoBOM`）。
- Visual Studio 2022 Build Tools 17.4（MSVC 14.34）+ Windows SDK 10.0.26100，生成器用 `"Visual Studio 17 2022"`。这是本 fork 实际验证过的组合。仓库里的 CMake preset 写的是 Visual Studio 2026：不要用 preset，也不要改 preset 文件，`server\scripts\lcompile*.ps1` 因为内部用 preset 同样不适用。
- vcpkg（设 `VCPKG_ROOT`），以及用 vcpkg 的 `x64-windows-static-md` triplet 装好的 Boost（`boost-locale`、`boost-json`，设 `BOOST_ROOT`，原因见 [server/AGENTS.md](../server/AGENTS.md) 的 Boost 一节）。
- Python 3.10+，Inno Setup 6.6+。
- 不需要代码签名证书，也不需要 `windows/` 的构建环境。

### 版本号从哪里来

| 对象 | 来源 | 要传的参数 |
|---|---|---|
| Server、设置程序、Watchdog、各面板、DictionaryBuild 的版本资源，关于页显示的版本，更新检查用的「本机版本」 | CMake configure 时读仓库根的 `version.txt` | 不用传。`version.txt` 变了会自动重新 configure。只有构建目录以前用 `-DMSIME_PRODUCT_VERSION_OVERRIDE=<别的版本>` 配置过（值留在 CMakeCache 里）时，才需要补一句 `"-DMSIME_PRODUCT_VERSION_OVERRIDE="` 清掉它 |
| 安装包的 AppVersion、文件名、VersionInfo，以及 TSF DLL 的版本目录名 `msime_v<版本>` | `Compile-Installer.ps1 -TargetVersion` | **必须传**，不传就是 `.iss` 里的默认值 `0.0.1` |
| `Prepare-PackageFiles.ps1 -TargetVersion` | 只做提前校验 | 传同一个值 |
| TSF DLL 自己的版本资源 | 官方二进制，固定是 `0.14.1.0` | 不跑 `scripts/apply_version.py` |

### 命令序列

下面的序列全程不签名、不安装、不注册 DLL、不改注册表。开头几个路径按本机情况改；构建目录和打包临时区放在仓库外，路径尽量短。带点号的 `-D` 参数必须整体加引号（例如 `"-DCMAKE_SYSTEM_VERSION=10.0.26100.0"`），否则 PowerShell 会把它拆成两个参数，cmake 只报一句 `Ignoring extra path`。

```powershell
$Repo  = 'D:\src\msime-windows'       # 仓库检出目录
$Build = 'D:\b\rel'                   # Server 的构建目录（仓库外，路径要短）
$Pkg   = 'D:\b\rel-pkg'               # 打包用的临时区
$Stage = 'D:\b\staging'               # 仓外输入的暂存区（词库、神经模型、语言文件）
$Iscc  = 'C:\Program Files (x86)\Inno Setup 6\ISCC.exe'   # 按本机 Inno Setup 的实际位置填
# 需要已设置环境变量 VCPKG_ROOT 和 BOOST_ROOT

$ErrorActionPreference = 'Stop'
$env:VCPKG_DISABLE_METRICS = '1'
$Version = (Get-Content "$Repo\version.txt" -Raw).Trim()
$Logs = "$Pkg\logs"
New-Item -ItemType Directory -Force -Path $Pkg, $Logs, $Stage | Out-Null

# 0. 子模块（vendor/opencc、vendor/cpp-pinyin）
git -C $Repo submodule update --init --recursive

# 1. 编译 Server（同时编出设置程序、Watchdog、三个面板、DictionaryBuild / DictionaryReplay）
$toolchain = ($env:VCPKG_ROOT -replace '\\', '/') + '/scripts/buildsystems/vcpkg.cmake'
cmake -S "$Repo\server" -B $Build -G "Visual Studio 17 2022" -A x64 `
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain" "-DVCPKG_TARGET_TRIPLET=x64-windows" `
    "-DCMAKE_SYSTEM_VERSION=10.0.26100.0" *> "$Logs\configure.log"
if ($LASTEXITCODE) { throw 'configure failed' }
cmake --build $Build --config Release --target MetasequoiaImeServer --parallel *> "$Logs\build.log"
if ($LASTEXITCODE) { throw 'build failed' }
# 看错误：Select-String -Path "$Logs\build.log" -Pattern 'error C|error LNK|fatal error'

# 2. 官方已签名的 TSF DLL（按 scripts\official-tsf.lock.json 核对安装包和两个 DLL 的 SHA256）
#    这样写会从 GitHub 下载官方安装包；手头已有时加 --installer <路径> 就不联网。
python -I "$Repo\scripts\fetch-official-tsf.py" --output "$Pkg\official-tsf"
if ($LASTEXITCODE) { throw 'fetch-official-tsf failed' }

# 3. 词库：按 product-lock.json 下载并核对（走 HTTPS，不需要 gh）
python "$Repo\scripts\product_lock.py" fetch-dictionaries --staging-root $Stage
if ($LASTEXITCODE) { throw 'fetch-dictionaries failed' }
#    暂存区里已经有词库时，只核对：
#    python "$Repo\scripts\product_lock.py" verify-dictionaries "$Stage\MetasequoiaImeDict\out"

# 4. 随包的神经整句模型（按 neural-model\lock.json 核对）；已就绪时直接返回
New-Item -ItemType Directory -Force -Path "$Stage\neural-model" | Out-Null
Copy-Item "$Repo\neural-model\lock.json", "$Repo\neural-model\NOTICE.md" "$Stage\neural-model" -Force
& "$Repo\scripts\download-neural-model.ps1" -RepoRoot $Stage

# 5. Inno Setup 的简体中文语言文件（URL 与 SHA256 钉在脚本里），不往 Inno Setup 的安装目录里写
pwsh -NoProfile -File "$Repo\scripts\ci\install-inno-language.ps1" -Destination "$Stage\inno\ChineseSimplified.isl"
if ($LASTEXITCODE) { throw 'install-inno-language failed' }

# 6. 给 Server 嵌入不带 uiAccess 的清单并读回验证
#    每次重新链接 Server 之后都要重跑，且必须在第 7 步之前
& "$Repo\scripts\ci\embed-server-manifest.ps1" -BuildDir "$Build\bin\Release"

# 7. 收集安装文件。脚本把暂存目录写在自己所在的目录里，所以把 installer\ 整个复制到临时区再跑
Remove-Item "$Pkg\installer" -Recurse -Force -ErrorAction SilentlyContinue
Copy-Item "$Repo\installer" "$Pkg\installer" -Recurse
& "$Pkg\installer\Prepare-PackageFiles.ps1" -RepoRoot $Repo -TargetVersion $Version `
    -ServerBinaryDirectory "$Build\bin\Release" `
    -OfficialTsfDirectory "$Pkg\official-tsf" `
    -DictionaryDirectory "$Stage\MetasequoiaImeDict" `
    -NeuralModelDirectory "$Stage\neural-model"

# 8. 编译安装包（没有任何签名步骤）
& "$Pkg\installer\Compile-Installer.ps1" -TargetVersion $Version -IsccPath $Iscc `
    -ChineseLanguageFile "$Stage\inno\ChineseSimplified.isl" *> "$Logs\iscc.log"
$Installer = "$Pkg\installer\Output\MetasequoiaIME_Setup_v$Version.exe"
if (-not (Test-Path -LiteralPath $Installer)) { throw "installer not produced: $Installer" }

# 9. 核对：包里的 TSF DLL 确实是官方那两份，Server 侧的版本号正确，并算出安装包的 SHA256
$lock = Get-Content "$Repo\scripts\official-tsf.lock.json" -Raw | ConvertFrom-Json
foreach ($arch in '32', '64') {
    $dll = "$Pkg\installer\tsf_dll\$arch\MetasequoiaImeTsf.dll"
    $hash = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash.ToLower()
    $signature = Get-AuthenticodeSignature -LiteralPath $dll
    if ($hash -ne $lock.files."$arch/MetasequoiaImeTsf.dll".sha256 -or $signature.Status -ne 'Valid') {
        throw "staged TSF DLL is not the official one: $dll"
    }
    "tsf_dll\$arch  $hash  $($signature.Status)  file version $((Get-Item $dll).VersionInfo.FileVersion)"
}
foreach ($exe in 'MetasequoiaImeServer.exe', 'MetasequoiaImeSettings.exe') {
    "$exe  product version $((Get-Item "$Pkg\installer\server_exe\$exe").VersionInfo.ProductVersion)"
}
$item = Get-Item -LiteralPath $Installer
"$($item.Name)  $($item.Length) bytes  version $($item.VersionInfo.ProductVersion.Trim())"
"SHA256 $((Get-FileHash -LiteralPath $Installer -Algorithm SHA256).Hash.ToLower())"
```

做发布包时**不要跑**这些脚本：`Sign-PackageBinaries-Local.ps1`、`Sign-Installer-Local.ps1`（会建测试证书并写受信任存储）、`Install.ps1`、`test*.ps1`、`package-simplysign*.ps1`。

这条序列在改造期间干跑通过，当时另外确认过：用同一个提取脚本对自己打出的安装包再切一遍，切出的两个 DLL 的 SHA256 与锁一致、Authenticode 状态 `Valid`；暂存的词库源只有 `msime` / `english` / `others` 三个库，`app_data\` 里没有 `dict_japanese.dat` 和 Mozc 声明；嵌了默认清单的 Server 用 `CreateProcess` 和 `ShellExecuteEx` 都能启动，换成 `uiAccess` 清单后（未签名）两种方式都起不来。这些是在合并前的分支上做的，每次发版仍要按第 9 步重新核对。

上游流水线会生成并随包安装的 `product-manifest.json`（记录发布提交与锁定输入）只在上游的 `release.yml` 里生成，本地打包不产生它。

### 跑测试

```powershell
# Server 单元测试（需要真实词库，数据根放在临时目录里，不要指向已安装的输入法）
cmake --build $Build --config Release --target MetasequoiaImeServerTests --parallel *> "$Logs\build-tests.log"
$Local = 'D:\b\rel-test\user-local'
$Data  = "$Local\metasequoiaime"
New-Item -ItemType Directory -Force -Path "$Data\radical" | Out-Null
Copy-Item "$Stage\MetasequoiaImeDict\out\*" $Data -Force
Copy-Item "$Repo\engine\helpcode\helpcodes" $Data -Recurse -Force
Copy-Item "$Repo\engine\radical\decomposition.txt" "$Data\radical" -Force
Copy-Item "$Repo\server\assets\tables\*" $Data -Force
Copy-Item "$Repo\server\assets\config\config.toml" $Data -Force
$env:LOCALAPPDATA = $Local
$env:METASEQUOIA_IME_DATA_DIR = $Data
& "$Build\bin\Release\MetasequoiaImeServerTests.exe" *> "$Logs\servertests.log"; $LASTEXITCODE

# Python 与安装器测试（都不需要管理员；后三个要用 ISCC，把它所在目录临时加进 PATH）
Set-Location $Repo
$env:PYTHONUTF8 = '1'
python -m unittest discover -s tests
python engine\contracts\test_product_lock.py
Push-Location engine\contracts\dictionary; python -m unittest test_product; Pop-Location
python engine\contracts\assets\generate.py --check
python scripts\check-dictionary-contract.py; python scripts\check-product-lock-contract.py
python installer\tests\test_config_migration.py
pwsh installer\tests\package-files.ps1
pwsh installer\tests\preserve-user-data.ps1
pwsh installer\tests\build-failures.ps1
$env:PATH += ';' + (Split-Path $Iscc)
pwsh installer\tests\config-migration.ps1
pwsh installer\tests\bundled-skins.ps1
pwsh installer\tests\retired-models.ps1
```

`tests\test_release_pr_ci.py` 的两个用例在 Windows 上本来就跑不了（要 bash 和一个假的 `gh`）。自动化测试不许打开麦克风，也不许发真实的网络请求；测试覆盖不到的东西见[已知限制](#已知限制)。

### 发布到 GitHub

程序内的「检查更新」匿名读 `https://api.github.com/repos/que3/msime-windows/releases/latest`，按下面的规则找安装包。发布时要让它找得到：

1. **tag**：`v<版本>`，例如 `v0.15.0`。三段数字，不带 `-beta` 之类的后缀（带预发布标签的版本不被当成更新）。
2. **Release 必须是正式发布**：不是草稿、不勾 pre-release，并且是仓库的 Latest。`releases/latest` 只返回这样的 Release。
3. **资产名**：`MetasequoiaIME_Setup_v<版本>.exe`，就是上面第 8 步产出的文件名，直接上传，不要改名。
4. **SHA256 不用手填**：GitHub 会给上传的资产算 `digest`（`sha256:<hex>`），程序读它来校验下载。资产没有 digest 时程序不会自动下载，只提示有新版本并引导去发布页。
5. **仓库必须是公开的**（程序匿名访问 API）。
6. 发布说明里写清：安装包没有代码签名、SmartScreen 可能拦截；安装包的 SHA256（第 9 步打印的那个）；包内的 TSF DLL 是上游官方 v0.14.1 的原文件。

上传后核对一次：

```powershell
curl -s https://api.github.com/repos/que3/msime-windows/releases/latest
```

返回里 `tag_name`、`assets[].name`、`assets[].digest` 三项都在，且 `digest` 等于第 9 步打印的 SHA256。然后在一台装着旧版本的机器上点一次「检查更新」。

### 上游的 CI 不适用

`.github/workflows/` 是从上游原样继承的，本 fork 没有改过它们，也**不能直接用**：

- `release.yml`、`nightly.yml`、`dev-build.yml` 编译并签名自己的 TSF DLL、给 Server 嵌 `uiAccess` 清单，与本 fork「DLL 用官方二进制、Server 不带 uiAccess、发布包不签名」的做法相反；`release.yml` 的 release-please、SignPath、自托管发布机也都是上游的基础设施。
- `ci.yml` 的安装器测试仍然调用 `installer/tests/test_cloud_choice.py` 和 `installer/tests/cloud-choice.ps1`，这两个文件在本 fork 里已经改名为 `test_config_migration.py` 和 `config-migration.ps1`，那一步会直接失败。
- 这些 workflow 的触发条件还在：`ci.yml` 监听 `develop` / `main` 的 push 和所有 PR，`dev-build.yml` 监听其余分支的 push，`nightly.yml` 和 `codeql.yml` 有定时触发。仓库启用了 GitHub Actions 的话，它们可能自己跑起来：有的会失败，有的会产出与本 fork 做法不符的包，结果都不能当作本 fork 的验证或发布物。

所以本 fork 的验证只有本地这一条路：上面的构建、测试和打包核对。要给本 fork 配 CI，需要另写 workflow，不要在这几份上小修小补（`.github/` 目前约定不改）。

## 已知限制

- **没有 `uiAccess`。** Windows 只允许带受信任签名、且装在受信任位置的程序使用 `uiAccess`；没有签名的程序如果清单里写了 `uiAccess="true"`，系统直接拒绝启动。所以本 fork 的 Server 默认嵌 `uiAccess="false"` 的清单（`server/MetasequoiaImeServer.asinvoker.manifest`）。代价是浮层进不了只有 `uiAccess` 才有的置顶层：在以管理员身份运行的窗口和部分系统界面之上，候选窗、悬浮工具栏和托盘菜单可能不显示；Server 向这类窗口发的窗口消息和模拟输入（语音的 SendInput、Ctrl+V 上屏）也会被 UIPI 拦下。Server 与 DLL、设置进程之间走命名管道，不受影响。细节见 [server/AGENTS.md](../server/AGENTS.md) 的 uiAccess 一节。
- **自己的程序没有签名。** 安装包、Server、设置程序都没有代码签名，SmartScreen 和杀毒软件可能拦截，见[杀毒软件误报](antivirus-false-positives.md)。程序内更新靠 SHA256 而不是签名来确认安装包没被换过。
- **语音纠正词在升级时不保留。** `<数据目录>\voice_corrections.txt` 不在安装器的保留名单（`installer/msime_setup.iss` 的 `IsPreservedAppDataItem`）里，也不在换数据目录时搬运的文件列表里：数据目录整个归输入法时，覆盖安装会把它清掉。它也不在「导出用户数据」和数据同步的归档里。修好之前，用户文档里提醒了升级前先导出。
- **octagram 语法模型没有钉哈希**，只做格式校验（上游会重新训练，钉死摘要等于钉死每次重训）；万象 LTS 首次下载优先走 `cnb.cool` 镜像。这两点与「模型都从 GitHub release 下载并校验哈希」的直觉不同，隐私说明里如实写了。
- **帮助页的「完整使用说明」指向本仓库的 [`docs/user-guide.md`](user-guide.md)**（原来指向上游 Wiki，并带有「遇到问题…」和 FAQ 链接，现已去掉）。关于页去掉了「官网」一栏，整个「反馈」页已删除。设置程序里不再有指向上游 Wiki / FAQ / 反馈的入口。
- **截图是上游旧版本的。** `docs/images/` 下的截图没有重拍，其中两张还带着云候选和旧版 AI 候选，功能说明里已不再引用。

### 只经过测试、没有在真机上验证过的东西

改造期间的验证全部来自单元测试、合成事件和打包干跑：构建机上没有安装过这个输入法，没有注册过 TSF，没有打开过麦克风，也没有连过真实的模型接口。下面这些必须在装好安装包的真机上手工验证，测试通过不能代替：

- **安装、升级、卸载**：全新安装；覆盖安装在上游 v0.14.1 之上（配置迁移、被删功能的残留配置、旧版日语词库文件的清理）；本 fork 版本之间的升级；卸载。
- **官方 DLL 与本 fork Server 的配合**：在普通应用、浏览器、以及至少一个带反作弊的游戏里确认输入法能加载、能打字。「游戏接受官方签名的 DLL」是整个设计的前提，但没有在真实游戏里验证过。
- **低级钩子**：语音的六种录音触发方式（尤其是 `WH_MOUSE_LL` 的两种鼠标中键方式：吞键是否干净、对其他程序的中键有没有影响、输入法失活时的行为）、空格锁定、`Esc` 取消；DR Dict 的 `Ctrl + Alt + Enter` 键盘钩子。
- **麦克风采集与本地识别**：五个模型各自的下载、导入、删除、换模型目录；运行库 DLL 的加载；真实语音下的识别效果、边说边显示、三种上屏方式；录音时静音其他声音。
- **真实的接口**：AI 联想和语音润色分别连 OpenAI 兼容服务和 Claude 接口（包括内网地址、需要和不需要 Token 的情况、经代理访问）；「测试连接」和「查询模型」。
- **AI 第二行**：横排与竖排、各内置皮肤的深浅色、不同 DPI 下的绘制和展开动画；`tab` 与 `ctrl` 两种选择方式和鼠标点击；与翻页键 `Tab` 的配合；UI-less 宿主里不显示。
- **更新检查**：发布第一个正式 Release 之后，手动检查、自动下载、SHA256 校验、拉起安装程序的整条链路。在那之前 `releases/latest` 没有内容。
- **数据同步**：真实的 WebDAV 和 S3 服务端（上游文档也说明这部分没有自动化测试）。
- **没有 `uiAccess` 时的实际表现**：管理员窗口里候选窗到底显示成什么样，哪些系统界面受影响。
