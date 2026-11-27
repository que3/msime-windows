# Privacy

This document describes the fork `que3/msime-windows` of Metasequoia IME for Windows. The upstream product behaves differently; its notice is in the upstream repository.

The input method converts keystrokes, composition text and candidates locally, using the C++ engine and the SQLite dictionaries installed under `%LOCALAPPDATA%\metasequoiaime\` (or the data directory chosen at install time). Local conversion never contacts the network.

**After installation, nothing connects to the network on its own.** A fresh install makes no network request until you click something that needs one. Every code path that can connect is listed below, with what triggers it, where it connects and what it sends.

Every claim below is checkable against this repository. Where a default matters, the file and key that set it are named. The defaults quoted are those in the shipped `installer/default_config/config.default.toml`.

## What never leaves the machine

- **Recorded audio.** Speech recognition runs on this computer with a model stored on its disk. There is no cloud recognition code path in the product.
- **What you type**, unless you turn on AI suggestions or voice polishing, and then only to the endpoint you typed in yourself (see below).
- **Dictionaries, learned word frequencies, input statistics, clipboard history and logs**, unless you configure data sync to your own storage (see below), which uploads settings, user words and statistics.

## What connects, and when

| Feature | Default | What triggers a connection | Where it connects |
| --- | --- | --- | --- |
| Model downloads | nothing downloaded | You click 下载 (Download) on a model in Settings | The model's fixed download address, listed below |
| Update check | manual only | You click 检查更新; or, only if you enabled 自动下载更新, a background check every six hours | `api.github.com` and `github.com`, for this repository's releases |
| AI suggestions | off | Typing, once the feature is on and an endpoint and model are filled in | The endpoint you typed in |
| Voice polishing | off | Finishing a recording, once polishing is on and an endpoint and model are filled in | The endpoint you typed in |
| Meeting-minutes summarization | off | Finishing one meeting, once AI 纪要总结 is on and an endpoint and model are filled in | The endpoint you typed in |
| Connection test, model list | — | You click 测试连接 or 查询模型 on the AI 联想 or AI 服务 page | The endpoint you typed in |
| Data sync | off | You click 测试连接, 立即上传, 刷新设备 or 恢复 on the sync page | The WebDAV or S3 address you typed in |

All of them use the proxy configured in 设置 → 高级 → 网络代理 (`[network] proxy_mode`: follow the system proxy, no proxy, or a custom HTTP proxy).

The installer itself makes no network request. If the Visual C++ runtime is missing or too old it asks whether to open Microsoft's download link in your browser; the browser is opened only if you answer yes.

Links in the Settings window (website, wiki, FAQ, issue tracker, licence, this notice, and the 浏览器下载 links beside downloadable models) open in your browser when you click them. The input method itself does not fetch them.

### Model downloads

Models are not shipped in the installer, apart from the small sentence model that needs no download. A model is fetched only when you click its download button, over HTTPS with a plain `GET`; the request carries no identifier beyond your IP address and a `User-Agent` naming the program. You can also download the file in a browser and use 导入 (Import), in which case the input method makes no request at all.

- **Speech-recognition models, the sherpa-onnx runtime and the voice-activity model** (设置 → 语音输入): release assets of `k2-fsa/sherpa-onnx` on `github.com`. Each file's size and SHA-256 are pinned in `server/src/voice-input/local_asr_catalog.h`; a file that does not match is rejected.
- **The speaker model for meeting minutes** (设置 → 会议纪要, about 35 MB: a pyannote segmentation model and a 3D-Speaker voiceprint model): release assets of `k2-fsa/sherpa-onnx` on `github.com`, pinned by size and SHA-256 in the same file. It is optional; without it, meeting minutes still separate you (microphone) from the other side (system audio).
- **Trigram model `sc.lm` and the "effect first" neural sentence model** (设置 → 输入 → 整句候选): release assets of `metasequoiaime/chinese-ime-lm` on `github.com`, pinned by size and SHA-256 in `server/src/settings/lattice_model.cpp` and `neural_model.cpp`.
- **octagram grammar models** (same section): 万象 LTS from `cnb.cool` first and from `amzxyz/rime-wanxiang-data` on `github.com` as the fallback; 八股文 from `lotem/rime-octagram-data` on `github.com`; 白霜 from `gaboolic/rime-frost` on `raw.githubusercontent.com`. These are checked for a valid file format before they are installed but are not pinned to a hash, because their publishers retrain them (`server/src/settings/collocation_model.cpp`).

GitHub serves release assets through a redirect to its content-delivery host. Opening Settings does not check whether a newer version of a downloaded model exists.

### Update check

设置 → 关于 → 检查更新 requests the latest release of this fork from the GitHub Releases API (`https://api.github.com/repos/que3/msime-windows/releases/latest`) and compares the version. When a newer release exists and GitHub publishes a SHA-256 for its installer, the same click downloads that installer from the release on `github.com`, verifies the SHA-256 and opens it; nothing is installed without the Windows elevation prompt and the setup wizard. If the release has no installer with a SHA-256, the program only tells you a new version exists and offers to open the release page.

There is no background or scheduled update check unless you enable 自动下载更新 (`appearance.auto_download_update`, `false` by default). With it on, the Server repeats the same request two minutes after it starts and then every six hours, and downloads and verifies a newer installer into `<DataDir>\updates\`; it never starts the installer by itself.

The request carries no identifier beyond the IP address and a `User-Agent` naming the program. No other host is contacted for updates: the upstream manifest at `msime.app/update.json` and its download mirror are not used.

### AI suggestions

`[ai_assistant] enabled` ships as `false`, and the shipped configuration contains no endpoint, model or token: there is no built-in provider address anywhere in the code. The feature speaks two protocols — OpenAI-compatible Chat Completions (`provider = "openai"`) and the Anthropic Messages API (`provider = "claude"`) — and sends requests only to the URL stored in `endpoint_openai` / `endpoint_claude`, which may be a machine on your own network. While that URL is empty or is not an `http://` / `https://` address, or the model name is empty, nothing is sent even if the switch is on (`AiAssistant::detail::ShouldRequest` in `server/src/ai/ai_assistant_request.cpp`).

Once configured, a request is made while you type a complete pinyin string in full pinyin or double pinyin. Each request carries the segmented pinyin, recent committed text from the current focus session (up to 1024 UTF-8 bytes, from which runs of ASCII characters that look like credentials are then removed; Chinese text is sent as it is) and the candidate limit, plus the token if you entered one. Requests are not made in fields the host reports as sensitive, such as password boxes, and text committed there does not enter the context. Whoever operates that endpoint receives this data, so only enter a service you trust. Set `enabled = false`, or turn off 启用 AI 联想, to stop these requests.

### Voice input

`[voice_input] voice_input` ships as `false`. **Recognition is local**: the microphone audio is processed by a sherpa-onnx model on this computer and is not written to a network connection anywhere in the code. Nothing is recorded unless you press the recording trigger you chose.

**Voice polishing is optional and off by default** (`[voice_input] polish_text = false`). When it is on and both an endpoint and a model are filled in, the recognized text — not the audio — is sent to the OpenAI-compatible or Claude endpoint you typed in. The endpoint, model and token live in the shared `[ai_service]` section (`endpoint_openai` / `endpoint_claude`, set on the 「AI 服务」 settings page, shared with meeting-minutes summarization); the polishing prompt stays in `[voice_input]`. The request carries the polishing prompt and the token if you entered one. There is no built-in address. If the request fails or takes longer than eight seconds, the recognized text is committed unchanged.

Correction words are applied locally from `<DataDir>\voice_corrections.txt`.

### Meeting minutes

`[meeting_minutes]` records nothing until you start a meeting from the toolbar 「纪」 button, the hotkey, or the tray menu. When you do, it records two audio streams — your **microphone** (the device chosen on the 语音输入 page) and the **sound your computer is playing** (system-audio loopback) — and recognizes them into text **entirely on this computer**, with the same local sherpa-onnx models as voice input. Which streams are recorded (both, microphone only, or system only) is set on the 会议纪要 page.

- **Where the audio lives, and for how long.** While a meeting is being recorded and processed, both streams are written as WAV files under `<DataDir>\meeting\<timestamp>\` — inside the data directory, deliberately not in your Documents folder, so a cloud-sync client does not pick them up. After a meeting is processed successfully these working files are **deleted**, unless you turn on 保留录音文件 (keep recordings), in which case the two WAV files are moved next to the transcript. A meeting that was interrupted or failed keeps its working folder so the Server can finish it on next start; such folders are cleaned up after seven days. Recorded audio is never written to a network connection anywhere in the code.
- **Where the text lives.** The transcript file, and the AI summary file when you enable it, are saved to `文档\水杉会议纪要` by default (you can change the folder), as UTF-8 `.txt` or `.md`.
- **When text leaves the machine — only with AI summarization on.** `[meeting_minutes] ai_summary` ships as `false`. With it off, nothing from a meeting leaves this computer. With it on, and only when the 「AI 服务」 page has an endpoint and model filled in, the **recognized meeting text — not the audio** — is sent to the OpenAI-compatible or Claude endpoint you typed in (shared with voice polishing, in `[ai_service]`), together with the summary prompt and your token if you entered one. A single request times out after 300 seconds; a very long transcript is split into chunks and sent as several requests. The transcript is always written before any summary request, so it is never lost if summarization fails.

### Data sync

`[sync] enabled` ships as `false`. When you configure it, a snapshot of your settings, user dictionary, input statistics and skins (and downloaded models, only if you tick that option) is uploaded as a ZIP archive to the WebDAV or S3-compatible address you entered, and device listings and snapshots are read back from it. Tokens and passwords are stripped from the uploaded `config.toml`. Uploads happen when you click the button; there is no background upload. The archive is not encrypted by the input method, so choose storage you trust. Details are in [docs/user-data-sync.md](docs/user-data-sync.md).

## Removed from this fork

These upstream features, and the network requests they made, do not exist in this fork: cloud candidates (Google's input-tools service), candidate translation and all of its online providers, every cloud speech-recognition provider, the built-in AI provider addresses and the Jev mode, and the installer page that asked about online features. Their configuration keys are dropped from the template, and values left over from an upstream installation are ignored.

## No telemetry

There is no analytics, telemetry, crash reporting, or usage measurement that leaves this machine. The input method does not record, store or transmit what you type: the only records it can keep are the optional local counters described below, and those cover character classes, activity time and candidate-choice counts, never text. No third-party SDK for those purposes is linked, and there is no endpoint that receives usage data. This is verifiable: a case-insensitive search of the `server/`, `windows/`, `ui/` and `installer/` trees for `telemetry`, `analytics`, `matomo`, `posthog`, `mixpanel`, `crashpad` and `breakpad` returns nothing. (`sentry` and `amplitude` do match, but only inside the Windows type name `PROCESSENTRY32W` and in variables that hold the loudness of the recording waveform.)

## Local input statistics (built-in, off by default)

The input method can show a local typing summary in 设置 → 统计. This is a built-in capability, not a separately distributed tool: `statistics.enabled` is `false` in the shipped `installer/default_config/config.default.toml`, so a fresh install records nothing, and 设置 → 统计 lets you turn recording on.

While enabled, the input method records only counters in a local SQLite database: per-day and per-hour counts of five character classes (Chinese, Latin, digits, punctuation, other), the time counted as actively typed, and two further counters of candidate choices — how many commits were made from the Chinese candidate list and how many of those selected the first candidate of the first page. Those two counters power the "first-word hit rate" card and let you measure ranking quality locally; they carry no text and no way to reconstruct any wording. The counts come from text the input method commits to the document and from printable keystrokes it leaves for the application to insert; the second half is a keystroke-level approximation and can slightly over-count (for example an input field that rejects or truncates the character). No text, spelling, candidates, application name or window title is stored, and the counters are carried to the Server process over a session-scoped local named pipe only. The database is `<DataDir>\stats.db`, where `<DataDir>` is the data directory chosen at install time (default `%LOCALAPPDATA%\metasequoiaime`); it makes no network requests and is uploaded only if you configure data sync.

Turning the switch off stops new recordings; existing counters are kept until they are deleted. To remove them, use the controls in 设置 → 统计: the automatic retention policy (keep the last 30 / 90 / 180 / 365 days) deletes expired days on the next write after midnight, and the "clear all statistics" button immediately wipes every record, including today's. `statistics.retention` in `config.toml` stores the policy and defaults to `forever`, which never deletes automatically; an invalid value falls back to `forever` so a broken config cannot delete data. Deleting `stats.db` works too.

## Local data

Settings live in `config.toml` in the data directory (default `%LOCALAPPDATA%\metasequoiaime\config.toml`). Learned word frequencies and user-created words are stored in `msime_user.db` in the same directory. Voice correction words are in `voice_corrections.txt`, and downloaded models are under `models\` (or the voice model folder you chose). Diagnostic logs are off by default; when you turn them on in 设置 → 高级 they are written to the `logs` folder of the data directory and record state, timings and error codes, not keystrokes, composition text or candidates. Clipboard history is disabled by default (`clipboard_history = false`); when enabled it records copied text locally and is cleared as soon as it is switched off.

**Tokens and passwords in `config.toml` are encrypted for the current Windows account.** The AI and polishing tokens, the WebDAV password and the S3 secret key are stored with DPAPI in the current-user scope (values beginning with `dpapi:`; see `server/src/config/credential_protection.h`), and a plain-text value typed into the file by hand is replaced with its encrypted form the next time the configuration is loaded. Another Windows account or another computer cannot decrypt them, so they do not survive copying the file elsewhere. This protects the file at rest; it does not protect against software running under your own account, which can ask Windows to decrypt them. The S3 access key is an identifier, not a secret, and is stored as plain text.

All of these files sit in the current user's profile, or in the data directory you chose, and are protected only by that account's permissions.

## Uninstall and upgrade

Uninstalling deletes the data directory (default `%LOCALAPPDATA%\metasequoiaime`) and `%PROGRAMDATA%\metasequoiaime` in full, including the user dictionary, settings, downloaded models and any installed skins. Back up `msime_user.db` first if you want to keep learned words.

An in-place upgrade behaves differently: it preserves `msime_user.db`, `stats.db`, `config.toml`, `config.base.toml`, `sync_state.json`, a `custom_translations.txt` left by an upstream version, and the `skins`, `shuangpin`, `models` and `helpcodes\custom` directories, and replaces everything else in a data directory that belongs wholly to the input method. **`voice_corrections.txt` is not on that list at present**, so export your correction words (设置 → 语音输入 → 纠正词 → 导出…) before upgrading and import them again afterwards.

## General

This fork does not sell or share personal data, and installing or using it does not create an account. If a future release adds another network-backed feature, this notice must be updated before that feature ships.

Report problems with this fork in its [issue tracker](https://github.com/que3/msime-windows/issues); do not include tokens or other secrets. Security concerns about the upstream code, including the signed TSF DLL that this fork ships unmodified, should be reported to upstream as described in its [SECURITY.md](https://github.com/metasequoiaime/.github/blob/main/SECURITY.md).
