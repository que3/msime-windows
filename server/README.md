# Metasequoia IME Server(水杉输入法 Server 端)

This is the server end of [MSIME-Windows](https://github.com/metasequoiaime/MSIME-Windows). In the fork `que3/msime-windows` every functional change lives here; see [`AGENTS.md`](AGENTS.md) and [`../docs/fork-notes.md`](../docs/fork-notes.md) first.

## How to build

### Prerequisites

- Visual Studio 2026 (what the CMake presets and the `scripts\l*.ps1` helpers below expect), or Visual Studio 2022 with the generator passed explicitly as shown in [`../docs/fork-notes.md`](../docs/fork-notes.md)
- CMake
- vcpkg
- Python3.10+
- Boost

The steps below assume vcpkg and Boost were installed by **Scoop**; otherwise set `VCPKG_ROOT` and `BOOST_ROOT`.

### Build steps(For Dev)

Clone the product and provision the reviewed dictionary release from its root:

```powershell
git clone --recursive https://github.com/que3/msime-windows.git
cd msime-windows
python scripts/product_lock.py fetch-dictionaries --staging-root .
if ($LASTEXITCODE -ne 0) { throw 'Dictionary verification failed' }
$devLocalData = Join-Path $PWD 'build/dev-local'
$devData = Join-Path $devLocalData 'metasequoiaime'
New-Item -ItemType Directory -Force $devData | Out-Null
Copy-Item MetasequoiaImeDict/out/* $devData -Force
Copy-Item engine/helpcode/helpcodes $devData -Recurse -Force
Copy-Item server/assets/tables/* $devData -Force
Copy-Item server/assets/config/config.toml $devData -Force
$devAssets = Join-Path $devData 'assets'
New-Item -ItemType Directory -Force $devAssets | Out-Null
Copy-Item server/assets/settings $devAssets -Recurse -Force
python server/scripts/prepare_env.py
if ($LASTEXITCODE -ne 0) { throw 'Server environment setup failed' }
$env:LOCALAPPDATA = $devLocalData
$env:METASEQUOIA_IME_DATA_DIR = $devData
cd server
```

Use a dedicated PowerShell terminal. These steps stage the same locked data as CI
and the settings window assets in a separate development directory. Both
`LOCALAPPDATA` (Windows config/assets) and `METASEQUOIA_IME_DATA_DIR` (Engine data)
are set for that terminal; setting only the latter would still use installed
Windows configuration and assets. Close the terminal after development.
Dictionary source changes belong in Engine's `dictionary/`; use its root `build_profile.py`
to build data instead of calling internal stages in the archived Dict repository.

Then, build and run,

```powershell
.\scripts\lcompile.ps1
.\scripts\lrun.ps1
```

If you want to build and run in **one step**, run the following command,

```powershell
.\scripts\llaunch.ps1
```

## Watchdog

`MetasequoiaImeWatchdog.exe` is built next to the server. Starting the server directly also starts the watchdog,
which monitors the server from the same directory and restarts it after an unexpected exit. Repeated early crashes use
an exponential restart delay (up to 30 seconds) to avoid a restart storm.

The developer terminate shortcut stops both processes. The restart shortcut asks the watchdog to start a fresh server
after the current process exits.

## English prefix candidates

Place `english.db` next to `msime.db` in `%LOCALAPPDATA%\metasequoiaime`. Set
`general.cn_en_mixed_input = true` in `config.toml` to enable asynchronous English prefix candidates for Quanpin and
Shuangpin. The master switch `utility.mixed_candidates` must also be on; English, emoji, kaomoji and date/time mixed
candidates are queried together on the single `MixedCandidates` worker thread (`src/mixed/`).

## Developer Shortcuts

The server process includes a few built-in global shortcuts that are useful during development:

- `Ctrl + Shift + Alt + T`
  - terminate `MetasequoiaImeServer` immediately
- `Ctrl + Shift + Alt + R`
  - restart `MetasequoiaImeServer`
  - Settings exposes the same restart under 外观 → 重启输入法进程; it reaches the
    server over the Aux pipe because Settings runs in its own process
- `Ctrl + Shift + Alt + C`
  - clear IME engine cache
- `Ctrl + Shift + Alt + 1` to `Ctrl + Shift + Alt + 8`
  - delete candidate `1` to `8` from the current candidate window
  - this only works while the candidate window is visible

## Screenshots

![](https://i.postimg.cc/c402J3KR/image.png)

![](https://i.postimg.cc/v8Bpx6Gf/image.png)

![](https://i.postimg.cc/ssBgtM5M/image.png)

![](https://i.postimg.cc/ryDqXH0B/image.png)

![](https://i.postimg.cc/2m9WJTgR/image.png)

![](https://i.postimg.cc/L96qQZT8/image.png)

![](https://i.postimg.cc/FNcz9QTv/image.png)

## Voice input

In this fork the server links only the engine's `VoiceCapture` target for microphone capture; the cloud transcription and polishing classes of the shared voice library are not linked into the product. Recognition runs on the local machine (`src/voice-input/local_asr.*`, with a sherpa-onnx runtime and models downloaded on request). Optional text polishing sends the recognized text through `src/ai/chat_protocol.*` to an OpenAI-compatible or Claude endpoint the user typed in; a failed, empty or timed-out polish response keeps the original transcript.

本地 Release 构建脚本可通过 `-ManifestTool <mt.exe 路径>` 使用其他 Windows SDK；未指定时沿用现有 SDK 路径。配置、编译或 manifest 嵌入失败都会中止，避免安装器收集旧产物。
