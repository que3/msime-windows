# Input engine (engine/)

[中文 README](README.md) · [Upstream website](https://msime.app)

The C++ conversion engine behind Metasequoia IME for Windows: input sessions, candidate lookup, helpcodes, the shared contracts and the voice module.

This directory used to be a submodule of `metasequoiaime/MSIME-Engine`. It is now a component of this repository, a sibling of `server/`, `ui/`, `windows/` and `installer/`. Its upstream commit, and exactly what the Windows specialization removed, are recorded in [UPSTREAM.md](UPSTREAM.md). **Treat it as first-party code**: reviewed, formatted and tested like anything else here, no longer merged from upstream.

> **Two rules of this fork (`que3/msime-windows`).** Japanese input, cloud candidates and candidate translation have been removed from the engine (`japanese/`, the romaji scheme and the Japanese candidate provider are gone). The headers under `contracts/` that the TSF DLL also uses must keep their wire format, including `temporary_japanese_input.h` and `trilingual_input.h`, which are still there: the installer ships the unmodified, officially signed upstream v0.14.1 DLL, which cannot be rebuilt. See the [root AGENTS.md](../AGENTS.md).

| Directory | Purpose |
| --- | --- |
| `core/`, `quanpin/`, `shuangpin/`, `english/` | Input sessions and candidate lookup |
| `contracts/` | The authoritative IPC wire format, dictionary format, punctuation policy and settings-window message schema |
| `helpcode/` | Helpcode (形码) tables and generators |
| `local_modes/`, `providers/`, `user_dictionary/` | Local modes, candidate providers (pinyin, Wubi), the user dictionary |
| `voice/` | The shared voice library; builds independently. The product only uses its microphone capture (see below) |
| `googlepinyinime-rev/`, `ngram/kenlm/`, `utfcpp/`, `voice/third_party/` | Vendored third-party code, kept in its upstream formatting and licence |

Integration is through `<metasequoia/session.h>`. See [runtime architecture](docs/runtime-architecture.md).

## Build

The product build does not build this directory on its own: `server/CMakeLists.txt` pulls it in with `add_subdirectory`, so the engine is compiled and exercised through the server. After changing something here, run the server's build and tests.

Building it standalone still works and is much faster while working on the engine. Dependencies are CMake 3.25+, a C++17 compiler, Boost, fmt, spdlog and SQLite3.

```powershell
vcpkg install --triplet x64-windows-static
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_INSTALLATION_ROOT/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --timeout 20
```

`ctest` runs every engine target registered in the root `CMakeLists.txt`: the segmentation, IPC and punctuation contracts, the platform API, data paths, runtime isolation, dictionary state and the per-mode session tests. `tests/` additionally holds a separate Windows-only project that is **not** part of that build — add new tests to the registered targets so they actually run.

Formatting is driven from the repository root by `scripts/format.sh`, using the `.clang-format` in this directory (`voice/` has its own with a wider column limit). The vendored third-party trees and the generated headers are excluded.

## Contract rules

The IPC wire format, opcodes, voice framing and settings-window message definitions live in `contracts/` and are the single source of truth. Consumers include the same headers; do not restate them on either side. Dictionary naming is defined by `contracts/dictionary/format.json`, shared with the repository root's `scripts/dictionary_product.py`.

## Data and licensing

The dictionaries are neither stored nor built here. They arrive as a release pinned by tag and digest in `product-lock.json` and are downloaded at build time; the pipeline that produced them left with the specialization. Per-source licensing is tracked in [NOTICE.md](NOTICE.md) — read it before redistributing the built databases. That release is published by upstream and still contains data this fork no longer uses: the Japanese word table in `msime.db` and the gloss tables in `english.db` stay in the databases but are not queried, and the Japanese sentence model `dict_japanese.dat` with its Mozc notice is neither downloaded nor packaged.

In this fork the product uses only the microphone capture target of the voice library (`MetasequoiaIme::VoiceCapture`). Speech recognition runs on the local machine and lives in `server/src/voice-input/local_asr.*`: a sherpa-onnx runtime and models downloaded on request and loaded by the Server with `LoadLibrary`; only its C API header is vendored here, in `voice/third_party/sherpa-onnx/`. The cloud transcription and polishing classes of the library (the `MetasequoiaIme::Voice` target) are still in the tree but are no longer linked into the product's executables, only into the Server's test targets. Local Whisper inference was removed earlier. The only committed model is `voice/assets/models/silero_vad.onnx`, loaded solely by the standalone Windows host that is off by default.

## Licence

GPL-3.0. Vendored `googlepinyinime-rev`, `ngram/kenlm` (LGPL-2.1-or-later), `utfcpp`, `voice/third_party/miniaudio` and the `voice/third_party/sherpa-onnx` C API header (Apache-2.0) keep their upstream licences.
