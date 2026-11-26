# Metasequoia IME for Windows (offline-first fork)

[中文 README](README.md) · [Download](https://github.com/que3/msime-windows/releases) · [Privacy](PRIVACY.md) · [Fork notes (Chinese)](docs/fork-notes.md) · [Upstream project](https://github.com/metasequoiaime/MSIME-Windows)

<!-- badges:start -->
[![Release](https://img.shields.io/github/v/release/que3/msime-windows?label=release)](https://github.com/que3/msime-windows/releases)
[![Downloads](https://img.shields.io/github/downloads/que3/msime-windows/total?label=downloads)](https://github.com/que3/msime-windows/releases)
[![License](https://img.shields.io/github/license/que3/msime-windows)](LICENSE)
<!-- badges:end -->

## About this fork

This repository (`que3/msime-windows`) is a fork of [Metasequoia IME for Windows](https://github.com/metasequoiaime/MSIME-Windows) (`metasequoiaime/MSIME-Windows`), a free and open-source Chinese input method for Windows 10 and 11 built on TSF. It is based on upstream v0.14.1 and its own version numbers start at 0.15.0. The input method, the dictionaries and almost all of the code are the work of the upstream authors; the fork only makes the changes listed here.

**Purpose:** an offline-first build that can be used on an isolated or internal network. After installation the input method does not contact the Internet on its own. Anything that needs the network is either started by a click or talks only to an address you typed in.

### Differences from upstream

- **Removed**
  - Japanese input: the Japanese mode, the temporary Japanese mode (R mode), the Chinese / Japanese / English cycle, and the Japanese dictionary data in the installer.
  - Candidate translation and every online translation provider, including the `custom_translations.txt` override file.
  - Cloud candidates (Google cloud input).
  - The installer page that asked which online features to enable.
  - Every cloud speech-recognition provider.
  - Every built-in AI provider, and the Jev mode.
- **Network rule.** Nothing connects on its own after installation. Only these do, and [PRIVACY.md](PRIVACY.md) states for each one where it connects and what it sends:
  - Model downloads you click in Settings (speech-recognition models and the models used for sentence candidates).
  - The update check, which reads this repository's GitHub Releases. By default it runs only when you click 检查更新 (Check for updates); a periodic background check happens only after you turn on 自动下载更新 (Download updates automatically).
  - AI suggestions and voice text polishing: off by default, and they talk only to the endpoint you typed in (an OpenAI-compatible or Claude endpoint; an address on your own network works).
  - Data sync: off by default, and it talks only to the WebDAV or S3 address you typed in.

  The network proxy setting (设置 → 高级 → 网络代理) applies to all of them.
- **AI suggestions.** Two provider kinds, OpenAI-compatible and Claude. Endpoint, model and token are typed by the user; there is no built-in address. Results appear as a second row of the candidate window instead of being inserted among the candidates. Pick from that row with `Tab` followed by a digit or `Space` (the default), or switch to `Ctrl + Enter` / `Ctrl + digit`, or click with the mouse.
- **Voice input.** Recognition runs on the local machine only. Models are downloaded on demand (five to choose from, one of them a small Paraformer model) and the model folder can be changed. There are six mutually exclusive recording triggers, including clicking and holding the middle mouse button. Correction words are new. Optional text polishing talks only to the endpoint you typed in.
- **Update source.** The in-app update check reads this repository's [Releases](https://github.com/que3/msime-windows/releases). The upstream website's update manifest and download mirror are no longer contacted.

### Signing (read before installing)

- **The DLL loaded into applications and games is the unmodified upstream binary.** `MetasequoiaImeTsf.dll` (32-bit and 64-bit) in the installer is taken from the official upstream v0.14.1 installer and carries upstream's code signature, byte for byte. The fork has no code-signing certificate, and games and anti-cheat software only accept an input-method DLL with a publicly trusted signature. All of the fork's changes live in the background Server process and the Settings program.
- **The fork's own executables are not signed.** The installer, the Server and the Settings program carry no code signature, so SmartScreen may block or warn about them. Download only from this repository's [Releases](https://github.com/que3/msime-windows/releases) and compare the SHA256 shown there.
- **The candidate window cannot appear everywhere.** An unsigned Server cannot use the Windows `uiAccess` privilege, so the candidate window and the floating toolbar may not show above windows running as administrator and some system surfaces. Signed upstream releases do not have this limitation.

### Upstream

- Upstream repository: [metasequoiaime/MSIME-Windows](https://github.com/metasequoiaime/MSIME-Windows)
- Upstream website and user documentation: [msime.app](https://msime.app), [msime.app/docs](https://msime.app/docs/). They describe the upstream product, including the features this fork removed.
- If you want Japanese input, cloud candidates, candidate translation or cloud speech recognition, use an official upstream release.

## Install

Download `MetasequoiaIME_Setup_v<version>.exe` from [Releases](https://github.com/que3/msime-windows/releases), run it, then switch with `Win + Space`. Steps and troubleshooting are in [docs/installation.md](docs/installation.md) (Chinese).

You need the **Microsoft Visual C++ 2015–2022 Redistributable (x64)**. The Server and Settings programs are 64-bit; the x86 redistributable is a separate package and does not substitute for it. If you cannot switch to the IME, the Server keeps exiting, or the Settings window closes immediately, install that first.

## What it does

- Chinese input: full pinyin, double pinyin (Xiaohe / Ziranma / Shoudao / Microsoft / Sogou / Ziguang / Zhineng ABC / Guobiao / Pinyin Jiajia), Wubi 86
- Helpcode (形码) filtering on pinyin schemes: six tables, single- and double-code
- Sentence candidates generated locally, with optional models downloaded on demand
- Optional AI suggestions through your own OpenAI-compatible or Claude endpoint, shown as a second row of the candidate window
- Mixed Chinese-English input, emoji and kaomoji, symbols, a dedicated English candidate mode
- Local input statistics (off by default): character counts and active time stay on this machine; view and clean them under Settings → Statistics
- Voice input recognized on the local machine, with correction words and optional text polishing through your own endpoint
- Handwriting, on-screen keyboard, floating toolbar, clipboard history
- User dictionary management, candidate frequency tuning, skins with light and dark variants
- Optional sync of settings and user words to your own WebDAV or S3-compatible storage

Details are in [docs/features.md](docs/features.md) (Chinese).

## Privacy

An input method sees every keystroke, so the boundaries are stated explicitly in [PRIVACY.md](PRIVACY.md): which features reach the network, what each one sends, what the defaults are, and how to turn each off.

In short: a fresh install makes no network request until you click something that needs one. Recorded audio never leaves the machine. Typed text leaves it only if you enable AI suggestions or voice text polishing, and then only to the endpoint you configured. There is no telemetry, analytics or crash reporting of any kind.

## Building and contributing

[CONTRIBUTING.md](CONTRIBUTING.md) has the environment, the build order and what to run before proposing a change; [docs/fork-notes.md](docs/fork-notes.md) records the fork-specific rules (for example that `windows/` and the DLL-to-Server wire contract must not change) and the release procedure. Both are in Chinese, as are most code comments.

Report problems with the fork's own changes in [this repository's issues](https://github.com/que3/msime-windows/issues). General input-method bugs and feature requests belong upstream.

## Licence and credit

GPL-3.0, the same as upstream. See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).

Metasequoia IME is developed by the upstream authors and contributors, who keep their copyright. The fork's changes are released under the same licence and are recorded in this repository's commit history.

[docs/code-signing-policy.md](docs/code-signing-policy.md) is upstream's code signing policy. It describes upstream's own release process; this fork's installer does not go through it.

## Support the upstream author

The code below belongs to the upstream author and is unrelated to this fork. If Metasequoia IME helps you, feel free to buy the upstream author a roasted sweet potato, roasted corn, roasted chestnuts or roasted ginkgo nuts.

<img src="docs/images/sponsor-wechat.jpg" width="300" alt="WeChat appreciation code for 苏小凡 Channel">
