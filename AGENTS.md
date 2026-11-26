# AGENTS.md — 水杉输入法 Windows 端

> **本仓库是 fork（`que3/msime-windows`），基于上游 `metasequoiaime/MSIME-Windows` 的 tag `v0.14.1`。** 目标是离线优先：安装后不主动联网，AI 相关功能只连用户自己填写的地址。动手之前先读下面的[「本 fork 的硬约束」](#本-fork-的硬约束)和 [docs/fork-notes.md](docs/fork-notes.md)。本文件里讲上游 CI、dev-build / nightly workflow、SignPath、`develop` 与 `main` 分支模型的段落描述的是上游，本 fork 没有运行那些流程，各段开头都有标注。

组织级边界与跨平台规则见上游的 [组织 AGENTS.md](https://github.com/metasequoiaime/.github/blob/main/AGENTS.md)。本文件规定本仓的目录职责、组件之间的边界，以及产品级的构建与发布约定。

（上游）上游仓库的默认分支是 `develop`，日常改动从 `develop` 切分支并合回 `develop`；`main` 是发布分支，只在发版时由维护者从 `develop` 合入，`release.yml` 也只监听 `main`。特性分支直接提到 `main` 会被 `Branch guard` 拦下。规则见[组织 AGENTS.md 的分支模型](https://github.com/metasequoiaime/.github/blob/main/AGENTS.md#分支模型)。本 fork 的改造在 `feat/offline-local-first` 分支上进行，不走这条发布链。

## 本 fork 的硬约束

- **不许改 `windows/`，不许改 DLL↔Server 的线上协议。** 安装包里的 TSF DLL 是上游官方 v0.14.1 已签名的原文件（游戏反作弊只认公网受信任签名，本 fork 没有证书），本地改了 `windows/` 也进不了安装包，改了协议则官方 DLL 会和新 Server 对不上。具体到文件：
  - `windows/` 下任何文件都不改。
  - `engine/contracts/` 里 DLL 也在用的头文件不改线格式：`windows_ipc.h`、`ipc_negotiation.h`、`ipc_protocol_limits.h`、`temporary_japanese_input.h`、`trilingual_input.h`、`voice_composition_pipe.h`、`key_chord.h`、`input_state_shortcuts.h`、`mid_sentence_helpcode.h`、`direct_helpcode.h`、`v_mode_input.h`、`uiless_page.h`、`preedit_caret_map.h`、`candidate_digit_key.h`、`date_time_input.h`、`enumeration_comma.h`、`dictionary_lookup_keys.h`、`punctuation/` 等。opcode 编号、能力位、结构体布局、payload 语义都保持原样。
  - Server 可以不再「启用」某个功能，但必须继续按旧协议对 DLL 说话（例如日语模式的 `InputModeChanged` 恒发 `"0"`，握手里不再声明 `TrilingualCycle` / `TemporaryJapaneseLongVowel` 能力位）。
  - `engine/contracts/webview/`（设置窗口内部的消息契约，DLL 不用）可以改，改了用 `python engine/contracts/webview/generate.py` 重新生成并同步 `fixtures.json`。
- **官方 DLL 会绕过 Server 直接读 `config.toml` 里的少数键**（见 `windows/src/Utils/FanyUtils.cpp`）：`[input] default_ime_mode`、`punctuation_lock`、`[input] mode`、`[language_bar] *`、`[keybindings] *`、`[general] candidate_translations`、`vim_mode_apps`。删掉一个功能时，不仅要从模板删键，Server 加载配置时还要把用户配置里残留的值改写掉（`input.mode = "japanese"`、`keybindings.trilingual_cycle = true`），保证 DLL 和 Server 对状态的认识一致。`[general] candidate_translations` 是 Server 内部维护的开关（决定 DLL 是否把 `Ctrl + Enter` / `Ctrl + 数字` 转给 Server，供 AI 第二行的 `ctrl` 选择方式使用），不进设置页，不要手改。
- **不许新增自动联网。** 安装后除了「用户点击下载模型」和「检查更新」之外不主动连任何外网；AI 联想和语音文本润色只连用户填写的地址；语音识别只在本机。会联网的代码路径清单在 [docs/fork-notes.md](docs/fork-notes.md#联网规则)，新增或改动任何网络请求都要同步那份清单和 [PRIVACY.md](PRIVACY.md)，并且走 `server/src/utils/network_proxy.*`。
- **不引入新的第三方依赖**，不改 `.github/` 和 `vendor/`。
- 本 fork 已移除日语输入、候选词翻译、云候选、云端语音识别、内置 AI 服务商与 Jev。设置页、候选窗、悬浮工具栏、托盘菜单里不能残留它们的文字、开关、下拉项、搜索关键词或入口。

Windows 端的全部一方源码在本仓。**合仓改变的是仓库数量，不是运行时结构**：DLL 与 Server 仍是两个进程、隔着版本化的命名管道；`ui/` 仍是不依赖输入法业务的通用 GUI 库。不要因为它们现在在同一棵树里，就在组件之间直接互相 include 或共享全局状态。

## 仓库地图

| 目录 | 职责 | 本目录的规则 |
|---|---|---|
| `windows/` | TSF 文本服务 DLL：按键预判、焦点、edit session、管道客户端。**本 fork 只读**：内容与上游 v0.14.1 一致，安装包用的是上游官方已签名的 DLL，不从这里编译 | [windows/AGENTS.md](windows/AGENTS.md)（上游文档，作为读懂 DLL 行为的参考） |
| `server/` | 常驻后端：候选状态、配置、词库、管道服务，以及候选窗、悬浮工具栏、托盘菜单和设置窗口（均由 `msimeui` 以 Direct2D 绘制） | [server/AGENTS.md](server/AGENTS.md) |
| `engine/` | 输入引擎：输入会话、候选查询、辅助码、跨进程契约、语音模块 | [engine/AGENTS.md](engine/AGENTS.md) |
| `ui/` | 通用 Win32 / Direct2D / DirectWrite 控件库 `msimeui` | [ui/AGENTS.md](ui/AGENTS.md) |
| `installer/` | 收集产物、Inno Setup 打包（本 fork 的发布包不签名） | [installer/README.md](installer/README.md) |
| `log/` | 日志采集库 | — |
| `skins/` | 外部皮肤合集，每个子目录一个 `skin.toml` 皮肤包；除素材授权未核实的外随安装包装到数据目录，同名且改过的旧版改名 `.bak` 保留 | [skins/README.md](skins/README.md) |
| `examples/skin-examples/` | 外部皮肤制作样例、字段说明、预览页与安装脚本；本目录单独采用 MIT 授权 | [examples/skin-examples/README.md](examples/skin-examples/README.md) |
| `experiments/tsf-edit-control/` | TSF 编辑控件实验工程，不参与产品构建 | — |
| `vendor/` | submodule：`opencc`、`cpp-pinyin` | 上游仓库 |
| `scripts/`、`tests/`、`docs/` | 产品级构建与发布脚本、组合验证、产品文档 | 本文件 |

改一个组件之前先确认它有没有自己的 AGENTS.md，那份比本文件更具体。

## 组件之间的边界

- **协议的唯一来源是 `engine/contracts/`**。IPC 线格式、opcode、语音分帧和设置窗口的消息定义（`engine/contracts/webview/`，名字是历史遗留）都在那里，`windows/` 和 `server/` 各自引用同一份头文件。不要在任何一侧重新定义或复制一份。在本 fork 里，DLL 用到的那部分契约是冻结的（见上面的硬约束）：已发布的官方 DLL 是按 v0.14.1 的头文件编出来的，改头文件只会让 Server 单方面走样。
- **`ui/` 不许反向依赖产品**。它不读 Server 配置、IPC、引擎、词库或全局输入状态；业务通过数据和回调接入。`ui/scripts/check-boundary.py` 在 CI 里检查已知的反向依赖，新增依赖会红。
- **界面只有 Direct2D 一套**。候选窗、悬浮工具栏、托盘菜单的 HWND、尺寸、位置、DPI、Z-order 和绘制在 `server/src/window/`（presenter 用 `ui/` 的 `msimeui` 控件）；设置窗口是独立进程 `server/src/settings/`，界面在 `server/src/settings/native/`，用到的图片资源在 `server/assets/settings/`，安装到数据目录的 `assets\settings\`。WebView2 与 `ui-html/` 已移除，不要再引入浏览器内核或网页前端。
- **候选与输入状态的权威在 Server 和引擎**，界面只负责展示和发出用户动作，不要在 presenter 或设置窗口里复制状态机。
- **新增配置项必须同时写进出厂模板 `installer/default_config/config.default.toml`。** 这个文件是安装包真正打进去的那一份，Server 升级时用 `MergeConfigIntoTemplate` 以它为骨架重建用户配置：**模板里没有的键会被丢弃**。只在 `ime_config.cpp` 里加读取和默认值，代码本身能跑，但用户在设置页改过的值会在下次升级时静默消失，而且没有任何编译期或运行期报错。同一个提交里要一并更新的还有 `server/assets/config/config.toml`（开发和 CI 测试用的工作配置），以及设置页的配置读写映射——服务端进程内已不再内嵌设置宿主，读写映射只剩独立设置进程 `server/src/settings/settings_app.cpp` 一处，其中 `BuildConfigMessage` 里 `configSnapshot` 的字段列表和 `ApplyConfigUpdate` 里 `path == "..."` 的分发两边都要加，漏掉任一边的表现是「设置页能点，重开就回退」。
- **`engine/` 是本仓的一等代码，不是 vendored 第三方。** 需要为 Windows 改引擎就直接改，和改 `server/` 一样评审和测试，不用绕上游。唯一例外是 `engine/` 下的 `ngram/kenlm/`、`ngram/octagram/darts.h`、`utfcpp/` 和 `voice/third_party/`，那几个是上游副本，保留原格式与许可；`darts.h` 按精确路径单独排除，同目录的 `octagram_gram.{h,cpp}` 是我们的代码，仍受格式门禁管。`googlepinyinime-rev/` 已与上游解绑，可以直接改，但保留它原有的格式与许可，本地改动记在 UPSTREAM.md。来源与裁剪清单见 [engine/UPSTREAM.md](engine/UPSTREAM.md)。

Server 当前仍使用引擎的兼容 `InputSession`，尚未迁移公共 `Session` facade。
辅助码筛选与候选提示都按会话配置，禁止用全局默认码表驱动活动会话。
`RuntimePaths::legacy()` 在适配器创建时捕获现有安装布局；完整资源包和用户数据代际切换仍待接入。

## 构建

**本 fork 的本地构建。** 日常只编 `server/`（设置程序、Watchdog、各面板和引擎随它一起编出来），不编 `windows/`。仓库里的 CMake preset 写的是 Visual Studio 2026；用 Visual Studio 2022（验证过 Build Tools 17.4 + Windows SDK 10.0.26100 + vcpkg）时不要用 preset、也不要改 preset 文件，显式指定生成器：

```powershell
$toolchain = ($env:VCPKG_ROOT -replace '\\', '/') + '/scripts/buildsystems/vcpkg.cmake'
cmake -S server -B server/build-release -G "Visual Studio 17 2022" -A x64 "-DCMAKE_TOOLCHAIN_FILE=$toolchain" -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build server/build-release --config Release --target MetasequoiaImeServer --parallel        # 打包用的全部可执行文件
cmake --build server/build-release --config Release --target MetasequoiaImeServerTests --parallel   # 单元测试
```

configure 前要设好 `VCPKG_ROOT` 和 `BOOST_ROOT`（Boost 用 vcpkg 的 `x64-windows-static-md` triplet 装，原因见 [server/AGENTS.md](server/AGENTS.md) 的 Boost 一节）。编译输出很长，重定向到日志文件再搜 `error C|error LNK|fatal error`。完整的打包与发布步骤见 [docs/fork-notes.md](docs/fork-notes.md#构建打包与发布)。下面两段讲的 dev-build workflow 和三条签名通道是上游的，本 fork 没有运行。

（上游）**用户想编译验证但没装工具链时，优先用 dev-build workflow 而不是让用户装 vcpkg**：特性分支 push 自动触发，PR 会自动跑一次，或 `gh workflow run dev-build.yml --ref <分支> -f component=all` 手动触发，然后 `gh run watch` 等它，`gh run download <runId> -n dev-installer` 拿安装包与证书，安装步骤见 [CONTRIBUTING.md](CONTRIBUTING.md#没有本地工具链时dev-build-workflow)。develop 和 main 不触发；版本号带 `-dev.<日期>.<commit>`，与正式发布隔离。推送 `win7*` 分支不触发，win7有[专门的仓库](https://github.com/metasequoiaime/msime-win7)。

（上游）**三条对外通道的签名方式完全不同，改签名相关代码前先看清是哪一条。** 正式发布用真实证书或 SignPath；`nightly.yml` 每周一、三、六从 `develop` 出包，用仓库 secret 里那张固定自签名证书，公钥是提交在仓库里的 `installer/nightly-signing.cer`；`dev-build.yml` 每次运行现场生成证书。三个 subject 互不相同，`import-dev-trust.ps1` 和 `import-nightly-trust.ps1` 各自按自己的 subject 清理，不要把它们混成一份。详见 [installer/README.md](installer/README.md#三个通道怎么选)。

每个组件是独立的 CMake 工程，各自带 `vcpkg.json` 和 preset，从仓库根目录指定 `-S`：

```powershell
cmake -S windows -B windows/build -A x64 ...      # TSF DLL
cmake -S server  -B server/build-release -A x64 ... # Server
cmake -S ui      -B ui/build -A x64                # GUI 框架
```

没有顶层聚合的 `CMakeLists.txt`，这是有意的：Windows tip 用静态 CRT、Server 用动态 CRT，两者的 vcpkg manifest 和编译选项互不兼容，合成一个 build tree 会互相污染。`server/` 通过 `add_subdirectory` 把 `../ui` 的 `msimeui` 和 `../engine` 拉进自己的构建，这是仅有的跨组件构建引用。

引擎不需要任何初始化步骤，普通 clone 即可；`vendor/` 下的 opencc 和 cpp-pinyin 仍是 submodule，构建 `windows/` 或 `server/` 前先 `git submodule update --init --recursive`。

引擎头文件的引用方式两侧不同：**Server** 按 `engine/...` 前缀引用（`#include "engine/core/input_session.h"`），因为 `server/CMakeLists.txt` 把仓库根放进了 include path，不要用相对路径回跳，那会把调用方绑死在自己的目录深度上；**TSF DLL（windows/）没有仓库根**（include path 只有 `./src/*` 平铺项），契约头用相对路径 `../../../engine/contracts/...` 引用——在 windows/ 里写 `engine/...` 前缀编不过。

`scripts/format.sh` 覆盖 `server/`、`windows/`、`ui/`、`log/` 和 `engine/`（排除引擎里的第三方副本和生成的头文件），CI 用 `--check` 卡格式。

**格式化会卡 CI，提交前务必自查，注意两个坑：**

- **版本必须是 clang-format `18.1.8`**。`format.sh` 把版本钉死在这个值并从 PyPI 装，不同版本的默认排版不一致，用系统自带的 clang-format 本地过了、CI 仍可能红。`quality.yml` 的 `Check formatting` 步骤只跑 C++（`server`/`windows`/`ui`/`log`/`engine`）。**PATH 上的 `clang-format` 几乎肯定不是这个版本**，它会报一堆不存在的排版问题。
- **`format.sh` 在 Windows 上跑不起来**：它假设 venv 是 Unix 布局（`bin/pip`、`bin/clang-format`），而 Windows 的 `python -m venv` 生成的是 `Scripts/`，脚本会以 `No such file or directory` 退出。用同一个钉版工具的 PowerShell 入口：

  ```powershell
  .\scripts\format.ps1 <改动的 .cpp/.h 文件...>        # 等价于 CI 的 --check
  .\scripts\format.ps1 -Write <改动的 .cpp/.h 文件...>  # 就地修复
  ```

  `--style=file` 会就近找每个子树自己的 `.clang-format`（`server/`、`engine/voice/` 等各有一份，列宽等规则不同），别用固定 `--style` 覆盖。

## 本 fork（que3/msime-windows）的发布约定

这一节的几条和上游不同，改打包、更新或清单相关的代码前先读：

- **TSF DLL 不在本地编译，安装包原样带上游官方已签名的那两份。** 游戏反作弊和 Trusted Mode 宿主只加载带公网受信任签名的输入法 DLL，本 fork 没有这样的证书。`scripts/fetch-official-tsf.py` 按 `scripts/official-tsf.lock.json` 下载官方安装包、从 Inno Setup 的固实流里切出两个 DLL 并核对 SHA256，输出到仓根的 `official-tsf/`；`installer/Prepare-PackageFiles.ps1` 从那里取，摘要或签名对不上就拒绝打包。因此 **`windows/` 和 DLL↔Server 的线上协议不许改**（DLL 换不了），任何签名脚本也不许碰 `installer/tsf_dll/`。换官方 DLL 版本就是改那份锁文件，要当成一次评审过的变更。
- **Server 默认不带 `uiAccess`。** 没有受信任签名的 `uiAccess` 程序 Windows 不让启动，见 [server/AGENTS.md](server/AGENTS.md) 的 uiAccess 一节。
- **更新检查读本 fork 的 GitHub Releases**（`releases/latest`），仓库只写在 `server/src/settings/update_channel.h` 的 `kReleaseRepositorySlug` 一处；没有官网清单和下载镜像。发版时 tag 用 `v<版本>`，安装包资产名用 `MetasequoiaIME_Setup_v<版本>.exe`，自动下载靠 GitHub 给资产算的 SHA256 `digest`。
- **版本号真源仍是根目录的 `version.txt`**，Server 侧的二进制在 configure 时读它；安装包版本由 `Compile-Installer.ps1 -TargetVersion` 传入。`scripts/apply_version.py` 只改 `windows/` 的版本资源，本 fork 不跑它。
- **安装器不联网**，向导里也没有「联网功能」页。
- **发版是手工的**：本地构建、打包、核对，然后把安装包上传到 `que3/msime-windows` 的 GitHub Release（非草稿、非 pre-release、是 Latest）。命令序列和发布后的核对项见 [docs/fork-notes.md](docs/fork-notes.md#构建打包与发布)。
- 下面「正式发布（CI）」一节和 `.github/workflows/` 描述的是上游的发布流水线（编译并签名自己的 TSF DLL），本 fork 没有照它改过，不能直接用。

## 产品输入清单

`product-lock.json` 只记录仍来自仓外的东西，现在只剩一项：词库 Release 的 tag、source commit 和每个产物的 SHA256。**引擎、Server、GUI 框架和安装器都不在清单里**——它们是本仓的目录，本仓的一个 commit 就已经把它们钉住了。辅助码在 `engine/helpcode/`，同理。词库仍取上游 `metasequoiaime/MSIME-Engine` 的 `dict-*` release，但只锁三个数据库、清单和校验和：日语整句模型 `dict_japanese.dat` 与 Mozc 声明随日语输入一起移除，不再下载也不再打包。`fetch-dictionaries` 直接从 release 的公开资产地址走 HTTPS 下载再按锁核对，不需要登录 `gh`。另一份仓外输入是上面说的官方 TSF DLL，由 `scripts/official-tsf.lock.json` 钉住。

- 引擎没有 `repositories` 条目，这是有意的。它不再有 gitlink，锁里写一个上游 commit 就等于声称这棵树仍等于上游——第一个 Windows 专门化的改动落地时这句话就假了，而且没有任何 CI 能发现。来源改记在 [engine/UPSTREAM.md](engine/UPSTREAM.md)。
- `refresh` 不解析任何浮动源码引用，词库取自指定 tag。词库清单里记录了构建它的 commit 和当时工作树是否干净，`verify-assets` 一并校验——摘要只能证明字节是评审过的字节，证明不了它来自一个能重建的源。
- 发布门禁 `verify-published` 要求清单里每个提交都能从各自仓库默认分支到达，只在发布路径执行，不进 CI。理由见 [docs/product-release.md](docs/product-release.md)。

## 正式发布（CI）

> 这一节到文末「提交」之前讲的是上游的发布流水线，本 fork 没有运行它，保留原文是为了读懂 `scripts/ci/` 下那些脚本的来历（其中 `embed-server-manifest.ps1`、`install-inno-language.ps1` 本 fork 的本地打包也在用）。

本地测试打包见 [windows/AGENTS.md](windows/AGENTS.md) 的构建与验证。对外发布走 `.github/workflows/release.yml`，产出的就是历来挂在本仓 Release 上的 `MetasequoiaIME_Setup_v<版本>.exe`。

版本号由 release-please 管理，真源是根目录的 `version.txt`。**从 `main` 往后是全自动的**：把 `develop` 合进 `main`，只要这批提交里有 `fix:` 或 `feat:`，最后就会有一个签好名的安装包挂在 Release 上，中间没有任何一步等人。发版的决定点因此是那次提升本身——合进 `develop` 不产生版本号，也不消耗签名额度。

这一整条链跑在那次 push 触发的同一个 run 里：

1. release-please 先用 `RELEASE_PLEASE_TOKEN` 补建已有合并版本的元数据，再用该凭据把这次 push 的提交刷进 release PR，触发正常的 PR 检查。
2. `land-release-pr.sh` 等待该 PR 精确 head 的 `pull_request` CI，绿了就用 `GITHUB_TOKEN` 合并它。不能以手动派发检查替代 PR 检查：后者才会进入 PR 的检查汇总并满足门禁。
3. release-please 再跑一次，用 `RELEASE_PLEASE_TOKEN` 只创建 draft release 和 tag（`skip-github-pull-request: true`）。维护 PR 的调用只写版本分支（`skip-github-release: true`）。
4. 构建、签名、把 exe 挂上去、draft 转正式。

合并用的是 `GITHUB_TOKEN`，而用该 token 推的提交不会触发 workflow —— 这是设计依赖的性质，不是要绕开的限制：它保证一次 push 只有一个 Release run，不会再冒出第二个卡在 concurrency 上。手工点 merge 那个 PR 也能得到同样结果，只是提前了一个 run。

**每次可发布的合并都花掉一次签名额度**，这正是之前的手动设计要避免的事。取舍的理由记在 [docs/product-release.md](docs/product-release.md)。

`workflow_dispatch` 保留下来，它同时是修复通道和发布频道的入口：run 在建出 draft 之后失败时，拿那个 tag 重跑即可。同一个 tag 重复触发会被 `validate-draft-release.sh` 挡下——发布之后它就不是 draft 了，不会重复发布同一个版本。

**两个频道由触发方式决定，`publish-release.sh` 据此选状态**（[#167](https://github.com/metasequoiaime/MSIME-Windows/issues/167)）：

| 频道 | 触发 | 发布状态 | 标题 |
|---|---|---|---|
| 自动构建 | push | `--prerelease` | `v<版本>-beta（自动构建）`，说明里带提示；稳定 tag 保留为 draft |
| 发布 | `workflow_dispatch` | `--prerelease=false --latest` | `v<版本>` |

GitHub 没有自定义频道，只有 Latest / Pre-release / Draft 三种状态，所以这里用 `prerelease` 标志承载「自动、未经挑选」，而不是承载「内测」。产品仍在内测这件事写在 release 说明和 [docs/installation.md](docs/installation.md) 里——那才是该做稳定性声明的地方，而这个标志同时还得用来分隔频道，兼不了两份职责。

`windows/src/IME/MetasequoiaIME.rc` 的 `FILEVERSION` / `PRODUCTVERSION` 不由 release-please 直接改（它是逗号和点号两种写法），而是由 `scripts/apply_version.py` 从 `version.txt` 注入，release 构建在 configure 之前执行：

```powershell
python .\scripts\apply_version.py           # 从 version.txt 写入版本资源
python .\scripts\apply_version.py --check   # 只检查是否与 version.txt 一致
```

（`scripts/apply_version.py` 在仓根，改的是 `windows/` 下的版本资源。）

release workflow 里的每一段 shell 都抽在 `scripts/ci/` 下，workflow 本身只负责编排和传参：

| 脚本 | 用途 |
|---|---|
| `validate-draft-release.sh` | 手动触发时校验 tag 是未发布 draft、指向不可变 commit、且与 `version.txt` 一致 |
| `land-release-pr.sh` | 给 release PR 挂上一次通过的 CI，绿了就合并，并等合并提交在 `main` 上可见 |
| `resolve-auto-release.sh` | 从两次 release-please 调用里选出本次要构建的 release，并做和手动路径同样的不可变性校验 |
| `verify-commit-on-main.sh` | 拒绝构建不在 main 历史里的 commit |
| `install-boost.ps1` | 装 Server 链接但未声明的 Boost，triplet 必须是 static-md |
| `check-server-binaries.ps1` | 提前拦住 Server 产物缺文件 |
| `embed-server-manifest.ps1` | 在打包和签名之前把清单注入 Server PE，并读回验证。默认是不带 `uiAccess` 的那份（未签名的 Server 带了它起不来），`-UiAccess` 才注入 `uiAccess=true` |
| `check-tsf-dll.ps1` | 确认 TSF DLL 产出 |
| `download-dictionaries.sh` | 从产品锁指定仓库的 `dict-*` release 拉词库并校验 SHA256 |
| `detect-release-signing.ps1` | 判定签名模式（`WINDOWS_SIGNING_PROVIDER=signpath` 走 SignPath，未设置走证书），决定产物后缀 |
| `sign-binaries.ps1` | 用仓库 secret 里的真证书签名 uiAccess Server 和最终安装包 |
| `signpath-files.ps1` | SignPath 路径用：只把本项目自己的 EXE/DLL 暂存成签名请求的 artifact，签完校验签名后放回；清单与 `installer/signpath/` 下的 artifact configuration 保持一致 |
| `install-inno-language.ps1` | 补 runner 上缺失的 `ChineseSimplified.isl`，按 commit + SHA256 固定。装到真正的 Inno Setup 安装目录，不是 Chocolatey shim 旁边；加 `-Destination <路径>` 则只下载校验到指定位置，不动 Inno Setup 的安装目录，配合 `Compile-Installer.ps1 -ChineseLanguageFile` 使用 |
| `check-inno-language.ps1` | CI 用：编译一个只含 `[Languages]` 的探针脚本，让 ISCC 自己回答语言文件放对没有 |
| `name-installer-asset.ps1` | 定最终产物名、算校验和、写 step summary |
| `revalidate-draft-release.sh` | 发布前复查 draft 仍指向被构建的那个 commit |
| `publish-release.sh` | 上传产物、追加说明、发布 |

合仓之前 CI 要把五个仓 checkout 到历史目录名下，`Prepare-PackageFiles.ps1` 才能不改一行地跑。现在源目录名由 workflow 显式传参（`-TsfDirectory windows -ServerDirectory server -NoticesDirectory . -HelpCodeDirectory engine/helpcode`），只有词库还落在仓根的 `MetasequoiaImeDict/`，用的是那个参数的默认值。改动这些脚本里的产物路径时，要连同 release workflow 一起核对。

词库不在 CI 里现建，从产品锁指定仓库的 `dict-*` release 下载并校验 SHA256。**建库流水线不在本仓**——它随引擎的专门化一并裁掉了（见 [engine/UPSTREAM.md](engine/UPSTREAM.md)），现有 MSIME-Dict release 作为不可变旧产物保留；换发布源要在 `product_lock.py` 里明确评审，不是改个 tag 就能悄悄完成的事。词库改了要先在上游把新词库发布出来，再发 Windows 版本；通过 `scripts/product_lock.py refresh --dictionary-tag <tag>` 更新产品锁并评审摘要变更；发布构建不能临时覆盖词库版本。

签名沿用「有证书就签、没有就发未签名版」的策略：配置了 `WINDOWS_SIGNING_CERTIFICATE_BASE64` 和 `WINDOWS_SIGNING_CERTIFICATE_PASSWORD` 两个 secret，或 runner 用户证书存储中配置的 thumbprint 可用时，用 `signtool` 签 uiAccess Server 和最终安装包；没配置时产物名带 `-unsigned` 后缀，并在 release 说明里写明 `uiAccess` 不会生效。Server 的 `uiAccess=true` manifest 必须在上传和签名之前由 `scripts/ci/embed-server-manifest.ps1` 注入并验证；`Sign-PackageBinaries-Local.ps1` 使用本机自签名证书，只用于本地验证，CI 不会调用它。

改走 SignPath 要把仓库变量 `WINDOWS_SIGNING_PROVIDER` 设为 `signpath`，并配齐 `SIGNPATH_ORGANIZATION_ID`、`SIGNPATH_PROJECT_SLUG`（`msime-windows`）、`SIGNPATH_SIGNING_POLICY_SLUG` 三个变量和组织 secret `SIGNPATH_TOKEN`，缺任何一项 `detect-release-signing.ps1` 都会让发布失败，不会退回证书或未签名。SignPath 项目里还要有 slug 为 `payload` 和 `installer` 的两个 artifact configuration，内容照抄 `installer/signpath/` 下的同名 XML，那两份文件是评审过的副本，SignPath 只读它自己后台里的那份。SignPath 的开源计划只接受「签名请求之前的每个 job 都跑在 GitHub 托管 runner 上」的请求，所以设为 `signpath` 时 `tsf`、`server`、`package` 三个 job 从自托管的发布机换到 `windows-2025`，依赖和编译缓存沿用 `ci.yml` 的做法（同一个 vcpkg 缓存 scope，Server 走 Ninja Multi-Config 加 sccache）；证书路径仍跑在发布机上，那里才有证书。

## 提交

提交信息用 `type(scope): 摘要`，scope 用目录名（`windows`、`server`、`engine`、`ui`、`installer`）。不要添加 `Co-Authored-By`、`Generated with` 或其他 AI 生成标记。
