# 来源与许可

本目录由 `metasequoiaime/MSIME-Engine` 内嵌而来，来源与裁剪范围见 [UPSTREAM.md](UPSTREAM.md)。下述声明保留原样：仓库根 `LICENSE` 不覆盖也不重新授权其中的第三方代码与数据。

- 输入引擎本体：仓库根 `LICENSE`；`googlepinyinime-rev/`、`ngram/kenlm/` 与 `utfcpp/` 各自保留上游许可（见各自目录下的 `LICENSE`）。`ngram/kenlm/` 大部分为 LGPL-2.1-or-later，另有若干 BSD 例外文件，清单见 `ngram/kenlm/LICENSE`，正文见同目录的 `COPYING`。
- 辅助码：[helpcode/NOTICE.md](helpcode/NOTICE.md)。
- 语音：`voice/LICENSE`；`voice/third_party/miniaudio` 保留其上游许可；`voice/third_party/sherpa-onnx/` 是 sherpa-onnx 1.13.8 的 C API 头文件（Apache-2.0，见该目录下的 `LICENSE`）。本目录内嵌的语音模型的来源、版本、许可与 SHA256 见 [voice/assets/models/README.md](voice/assets/models/README.md)：`silero_vad.onnx` 取自 snakers4/silero-vad v6.2（MIT）。
- 本机语音识别用到的 sherpa-onnx 运行库、断句模型和识别模型（X-ASR、SenseVoice-Small、Fun-ASR-Nano、Paraformer）不在本目录、也不随安装包分发，由设置页按需下载；每一项的来源、许可和 SHA256 钉在 `server/src/voice-input/local_asr_catalog.h`，汇总在仓库根 `THIRD_PARTY_NOTICES.txt` 的「Downloaded on request」一节，下载时在模型旁写出 `NOTICE.md`。其中 SenseVoice-Small 与 Paraformer 的许可要求保留模型名与出处。
- 日本语模型（`dict_japanese.dat`）本 fork 不再下载、不再分发。它出自 Mozc 开源词典，谁要重新分发它，必须附带 `mozc_dictionary_oss_README.txt`。
- 词格整句打分用的三元模型 `sc.lm` 来自 libime（© 2022~2026 CSSlayer，LGPL-2.1-or-later）。它不随词库发布下发，也不随安装包分发：由设置页按需从 `metasequoiaime/chinese-ime-lm` 的 release 下载（字节数与 SHA256 钉在 `server/src/settings/lattice_model.cpp`，与 `language-model/lock.json` 一致），下载时在模型旁写出带来源与许可的 `NOTICE.md`。本地评测需要它时，仍可用 `scripts/build-language-model.ps1` 从 `language-model/lock.json` 钉住的上游语料转换出来。

词库数据不在本目录内。它由 `product-lock.json` 钉住的发布产物在构建时下载，其来源与许可随该发布一同分发；whisper.cpp 与本地推理权重已随专门化一并移除。
