#pragma once

// 本地语音识别（离线 ASR）的内置目录与磁盘布局。设置进程按它下载、校验、解压，Server 按它找文件
// 加载模型，两边共用这一份，不另设清单文件。条目与 ../msime 的 resources/local-asr-models.json、
// 运行库与 resources/voice-runtime.lock.json 对齐（sherpa-onnx 1.13.8）。
//
// 全部按需下载，安装包里一样都不带。Root() 默认是 <DataDir>/models/voice-asr，用户可以在设置页
// 换到别的目录（voice_input.local_asr_model_dir，经 SetRootOverride 生效）：
//   <Root>/runtime/  sherpa-onnx C API 与 onnxruntime 三个 DLL（各模型共用）
//   <Root>/vad/      silero_vad.onnx（整句模型切段用，各模型共用）
//   <Root>/<id>/     模型文件，去掉压缩包顶层目录
//
// 「装没装好」每次都看磁盘上的实际文件（RuntimeInstalled / VadInstalled / ModelFilesInstalled）：
// 用户手动把模型拷进目录能被认出来，删掉文件就回到「未安装」。安装器照旧在每个组件目录里写
// kInstalledMarker（内容是来源压缩包的 SHA256），但它只是留痕，不再是判断依据。运行库 DLL 是要被
// 载入进程的代码，所以 Server 载入前还会逐个校验大小与 SHA256（local_asr.cpp），这里的大小检查
// 只回答「文件在不在」。
// 默认目录所在的 models/ 整目录在安装器里是「升级保留、卸载删除」。

#include "engine/core/data_path.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace local_asr
{

inline constexpr char kInstalledMarker[] = ".installed";

// 自定义模型（用户自己放进目录的 sherpa-onnx 模型）的 id 前缀：custom:<目录名>。
inline constexpr char kCustomIdPrefix[] = "custom:";

// 自定义模型加载崩溃标记：上次加载它时进程异常退出（见 local_asr.cpp 的护栏）。
// 它留在模型目录里，设置页据此提示用户，删掉它（或删掉目录）就清除。
inline constexpr char kLoadCrashMarker[] = ".load-crashed";

// 一份钉死的远端文件。host/path 是 HTTPS 直链（GitHub release 资产经 302 跳到 CDN）。
struct RemoteFile
{
    const char *name; // 文件名，用于导入时提示与 NOTICE
    const wchar_t *host;
    const wchar_t *path;
    long long size;
    const char *sha256;
};

enum class ModelKind
{
    OnlineTransducer,  // 流式 zipformer transducer
    OfflineTransducer, // 整段 zipformer transducer，经 VAD 切段
    OfflineSenseVoice, // SenseVoice，经 VAD 切段
    OfflineFunAsrNano, // Fun-ASR-Nano（LLM 解码），经 VAD 切段
    OfflineParaformer, // Paraformer（非自回归），经 VAD 切段
};

// 模型目录里的一项：sherpa 配置的键与相对路径。tokenizer 是目录，其余是文件。
struct ModelFileEntry
{
    const char *key;
    const char *path;
};

struct ModelEntry
{
    const char *id;
    const char *title;
    const char *description;
    // 一句给普通人看的优点（不超过 30 个汉字，不用术语），设置页模型行的「?」提示用。
    const char *advantage;
    ModelKind kind;
    const char *model_type; // 交给 sherpa 的 model_type，可为空串
    RemoteFile archive;     // tar.bz2
    const char *root;       // 压缩包顶层目录
    std::vector<ModelFileEntry> files;
    const char *size_hint;   // 下载大小
    const char *memory_hint; // 识别时大约占用的内存
    const char *license;
    const char *notice;
    // ---- 会议纪要相关（见 SPEC3 §3.6 的实测准入表）----
    // 能否用于会议纪要：只有扛得住一小时录音的模型为 true，设置页的纪要模型列表只列为 true 的。
    bool meeting_eligible = false;
    // 跟随语音输入失效（语音输入选的模型不合格或没装）时的推荐顺序，数字小优先；0 = 不参与推荐。
    int meeting_rank = 0;
    // 纪要页「?」里关于「长会议是否合适」的一句（处理一小时录音大约多久）；不合格模型为空。
    const char *meeting_long_hint = "";
};

struct RuntimeLibrary
{
    const char *name;
    long long size;
    const char *sha256;
};

// 每个整句模型都要 VAD；流式模型不用。
inline bool NeedsVad(const ModelEntry &model)
{
    return model.kind != ModelKind::OnlineTransducer;
}

inline const RemoteFile &RuntimeArchive()
{
    static const RemoteFile archive{
        "sherpa-onnx-v1.13.8-win-x64-shared-MD-Release-no-tts-lib.tar.bz2",
        L"github.com",
        L"/k2-fsa/sherpa-onnx/releases/download/v1.13.8/"
        L"sherpa-onnx-v1.13.8-win-x64-shared-MD-Release-no-tts-lib.tar.bz2",
        6907798,
        "b90992b888710715d613a4fedcd75d5b4db294ef64f3194e4f77ea0a8b387441",
    };
    return archive;
}

// 压缩包内 DLL 所在目录（解压时整段剥掉）。
inline constexpr char kRuntimeArchiveLibDirectory[] = "sherpa-onnx-v1.13.8-win-x64-shared-MD-Release-no-tts-lib/lib";

// 解压后逐个钉死：Server 加载前再按这里校验一遍，数据目录里的 DLL 被换掉就拒绝加载。
// 顺序即加载顺序：先载依赖，sherpa-onnx-c-api.dll 的导入表就直接解析到这里载入的 onnxruntime。
inline const std::vector<RuntimeLibrary> &RuntimeLibraries()
{
    static const std::vector<RuntimeLibrary> libraries{
        {"onnxruntime_providers_shared.dll", 10752, "0190137dee4933261c065c5d030c3568a68c7aa43cad942b4726a07011738bc2"},
        {"onnxruntime.dll", 17136128, "422d776ab0e3218260f7f628fcb84606aaa5c21116f720c8619a6da5e0b2e0f9"},
        {"sherpa-onnx-c-api.dll", 2882048, "5616605dc07ffbcf1cd6a001c2c76e826b9e1710e0fe17dfc3412de3a28df6a5"},
    };
    return libraries;
}

inline const RemoteFile &VadModel()
{
    static const RemoteFile vad{
        "silero_vad.onnx",
        L"github.com",
        L"/k2-fsa/sherpa-onnx/releases/download/asr-models/silero_vad.onnx",
        643854,
        "9e2449e1087496d8d4caba907f23e0bd3f78d91fa552479bb9c23ac09cbb1fd6",
    };
    return vad;
}

// ---- 说话人区分模型（会议纪要用的附加组件，不是 ASR 模型）----
//
// 装了它，会议纪要才能把一路声音里不同的人分开标注；不装也能把「我（麦克风）」和「对方（系统声音）」
// 分开。两个文件合计约 35 MB，都是 GitHub Releases 资产，哈希按 SPEC3 §3.6 钉死（两次独立下载核对一致）。
// 安装布局：<Root>/speaker/segmentation/model.onnx（+ LICENSE）、
//           <Root>/speaker/embedding/3dspeaker_speech_campplus_sv_zh-cn_16k-common.onnx
// 识别模型目录可换（SetRootOverride），所以这些函数都有带 root 参数的版本。

inline constexpr char kSpeakerModelId[] = "speaker-diarization";

// 分段模型：pyannote segmentation-3.0，压缩包里取 sherpa-onnx-pyannote-segmentation-3-0/model.onnx。
inline const RemoteFile &SpeakerSegmentationArchive()
{
    static const RemoteFile archive{
        "sherpa-onnx-pyannote-segmentation-3-0.tar.bz2",
        L"github.com",
        L"/k2-fsa/sherpa-onnx/releases/download/speaker-segmentation-models/"
        L"sherpa-onnx-pyannote-segmentation-3-0.tar.bz2",
        6958444,
        "24615ee884c897d9d2ba09bb4d30da6bb1b15e685065962db5b02e76e4996488",
    };
    return archive;
}

// 压缩包顶层目录（解压时整段剥掉），和压缩包里需要留下的两个成员。
inline constexpr char kSpeakerSegmentationArchiveRoot[] = "sherpa-onnx-pyannote-segmentation-3-0";
inline constexpr char kSpeakerSegmentationModelName[] = "model.onnx";
inline constexpr long long kSpeakerSegmentationModelSize = 5992913;

// 声纹嵌入模型：3D-Speaker CAM++（中文），直链 onnx（像 silero_vad.onnx 那样整文件下载）。
inline const RemoteFile &SpeakerEmbeddingModel()
{
    static const RemoteFile model{
        "3dspeaker_speech_campplus_sv_zh-cn_16k-common.onnx",
        L"github.com",
        // tag 名里的 recongition 是上游原样拼写。
        L"/k2-fsa/sherpa-onnx/releases/download/speaker-recongition-models/"
        L"3dspeaker_speech_campplus_sv_zh-cn_16k-common.onnx",
        28281139,
        "e6af4d4c444f3dab01d991bb9b7d5af98eb979e329f6c8880a19d5553561ed25",
    };
    return model;
}

// 聚类参数与嵌入模型（CAM++）绑定，人数未知，用阈值模式。写在这里而不是散落在 diarizer 里，换嵌入模型时
// 一并改。合适的阈值随这一路的发言总时长变化——实测（同一组 4 人中文对话拼成不同长度）：
//   发言 31 / 67 / 100 秒（录音 1–3 分钟）：0.80 正好分出 4 人，0.85 会把两个人并成一个；
//   发言 166 秒（5 分钟）：0.80、0.85 都是 4 人；
//   发言 327 秒（10 分钟）：0.80 把一个人拆成两个（5 人），0.85、0.90 正好 4 人；
//   发言 965 秒（30 分钟）：0.85、0.90 都是 4 人；
//   发言 1926 秒（60 分钟）：0.85 又把一个人拆成两个（5 人），0.90 正好 4 人。
// 也就是录得越长，阈值要越高才不会把同一个人拆开。所以按发言时长分三档，分界取在两边都对的区间里。
// 这组数据来自同一段素材，换一批真实会议录音时应当再标定一次。
inline constexpr float kSpeakerClusteringThresholdShort = 0.80f;  // 发言不足 200 秒
inline constexpr float kSpeakerClusteringThresholdMedium = 0.85f; // 200 – 1400 秒
inline constexpr float kSpeakerClusteringThresholdLong = 0.90f;   // 1400 秒以上
inline constexpr double kSpeakerMediumSpeechSeconds = 200.0;
inline constexpr double kSpeakerLongSpeechSeconds = 1400.0;
inline float SpeakerClusteringThreshold(double speech_seconds)
{
    if (speech_seconds < kSpeakerMediumSpeechSeconds)
        return kSpeakerClusteringThresholdShort;
    return speech_seconds < kSpeakerLongSpeechSeconds ? kSpeakerClusteringThresholdMedium
                                                      : kSpeakerClusteringThresholdLong;
}
inline constexpr float kSpeakerMinDurationOn = 0.3f;
inline constexpr float kSpeakerMinDurationOff = 0.5f;

inline const std::vector<ModelEntry> &Catalog()
{
    static const std::vector<ModelEntry> catalog{
        {
            "x-asr-zh-en-streaming",
            "中英流式（X-ASR）",
            "边说边出字，自带标点，中英夹杂识别好；内存占用最小",
            "边说边出字，中英文混着说也准，占内存最少",
            ModelKind::OnlineTransducer,
            "zipformer2",
            {"sherpa-onnx-x-asr-480ms-streaming-zipformer-transducer-zh-en-punct-int8-2026-06-05.tar.bz2",
             L"github.com",
             L"/k2-fsa/sherpa-onnx/releases/download/asr-models/"
             L"sherpa-onnx-x-asr-480ms-streaming-zipformer-transducer-zh-en-punct-int8-2026-06-05.tar.bz2",
             133895136, "fa5f63d618e5a01526e275a358bb7772e403f84808a4769fba52cffd8160bf74"},
            "sherpa-onnx-x-asr-480ms-streaming-zipformer-transducer-zh-en-punct-int8-2026-06-05",
            {{"encoder", "encoder.int8.onnx"},
             {"decoder", "decoder.onnx"},
             {"joiner", "joiner.int8.onnx"},
             {"tokens", "tokens.txt"}},
            "约 134 MB",
            "约 0.5 GB",
            "Apache-2.0",
            "X-ASR (https://github.com/Gilgamesh-J/X-ASR), Apache License 2.0. Converted to ONNX by the "
            "k2-fsa/sherpa-onnx project.",
            true,
            4,
            "一小时的会议大约 3 分钟识别完；准确度不如整句模型。",
        },
        {
            "x-asr-zh-en-offline",
            "中英整句（X-ASR）",
            "逐句识别：说完一句出一句，正在说的这句先显示草稿；比中英流式更准，自带标点，中英夹杂",
            "说完一句出一句，比边说边出字的更准，自带标点",
            ModelKind::OfflineTransducer,
            "transducer",
            {"sherpa-onnx-x-asr-zipformer-transducer-zh-en-punct-int8-2026-06-03.tar.bz2", L"github.com",
             L"/k2-fsa/sherpa-onnx/releases/download/asr-models/"
             L"sherpa-onnx-x-asr-zipformer-transducer-zh-en-punct-int8-2026-06-03.tar.bz2",
             136396739, "5d02c36d7b44e886b7c8f0d8e051f8713acab96c264bb6ef9e718be39a6a2224"},
            "sherpa-onnx-x-asr-zipformer-transducer-zh-en-punct-int8-2026-06-03",
            {{"encoder", "encoder-epoch-99-avg-1.int8.onnx"},
             {"decoder", "decoder-epoch-99-avg-1.onnx"},
             {"joiner", "joiner-epoch-99-avg-1.int8.onnx"},
             {"tokens", "tokens.txt"}},
            "约 137 MB",
            "约 0.6 GB",
            "Apache-2.0",
            "X-ASR (https://github.com/Gilgamesh-J/X-ASR), Apache License 2.0. Converted to ONNX by the "
            "k2-fsa/sherpa-onnx project.",
            true,
            1,
            "一小时的会议大约 2 分钟识别完，带标点，适合做纪要。",
        },
        {
            "sense-voice-small",
            "快速整句（SenseVoice）",
            "逐句识别：说完一句出一句，正在说的这句先显示草稿；速度最快，支持中、英、日、韩、粤语",
            "出字最快，还能听懂日语、韩语和粤语",
            ModelKind::OfflineSenseVoice,
            "",
            {"sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17.tar.bz2", L"github.com",
             L"/k2-fsa/sherpa-onnx/releases/download/asr-models/"
             L"sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17.tar.bz2",
             163002883, "7d1efa2138a65b0b488df37f8b89e3d91a60676e416f515b952358d83dfd347e"},
            "sherpa-onnx-sense-voice-zh-en-ja-ko-yue-int8-2024-07-17",
            {{"model", "model.int8.onnx"}, {"tokens", "tokens.txt"}},
            "约 163 MB",
            "约 0.9 GB",
            "FunASR Model License 1.1",
            "SenseVoice-Small by Alibaba Tongyi Lab (FunAudioLLM), used under the FunASR Model License v1.1 "
            "(https://github.com/modelscope/FunASR/blob/main/MODEL_LICENSE). Converted to ONNX by the "
            "k2-fsa/sherpa-onnx project. The model name and this attribution must be kept; it is downloaded on "
            "request and not shipped with MetasequoiaIME.",
            true,
            2,
            "一小时的会议大约 1 分钟识别完。",
        },
        {
            "fun-asr-nano",
            "高精度（Fun-ASR-Nano）",
            "大模型解码，专有名词与中英夹杂最准，速度较慢，说完后才整段出字，建议 16 GB 内存以上的电脑使用",
            "最准，人名、术语和中英混说都好，但慢且吃内存",
            ModelKind::OfflineFunAsrNano,
            "",
            {"sherpa-onnx-funasr-nano-int8-2025-12-30.tar.bz2", L"github.com",
             L"/k2-fsa/sherpa-onnx/releases/download/asr-models/sherpa-onnx-funasr-nano-int8-2025-12-30.tar.bz2",
             841730611, "eb43d7ccc2e86b243f6a03b7df361033dda66db9523d1a92bf6aca2b50c9476b"},
            "sherpa-onnx-funasr-nano-int8-2025-12-30",
            {{"encoder_adaptor", "encoder_adaptor.int8.onnx"},
             {"llm", "llm.int8.onnx"},
             {"embedding", "embedding.int8.onnx"},
             {"tokenizer", "Qwen3-0.6B"}},
            "约 842 MB",
            "约 1.5 GB",
            "Apache-2.0",
            "Fun-ASR-Nano-2512 by Alibaba Tongyi Lab (FunAudioLLM), Apache License 2.0; its decoder is Qwen3-0.6B "
            "(Apache-2.0). Converted to ONNX by the k2-fsa/sherpa-onnx project.",
            false,
            0,
            "",
        },
        {
            "paraformer-zh-small",
            "轻量（Paraformer）",
            "逐句识别：说完一句出一句，正在说的这句先显示草稿；体积最小、下载最快，支持中文和夹杂的英文，不带标点",
            "体积最小、下载最快，适合老电脑；不带标点",
            ModelKind::OfflineParaformer,
            "paraformer",
            {"sherpa-onnx-paraformer-zh-small-2024-03-09.tar.bz2", L"github.com",
             L"/k2-fsa/sherpa-onnx/releases/download/asr-models/sherpa-onnx-paraformer-zh-small-2024-03-09.tar.bz2",
             77920048, "da92b3db5218c5be53aad53e57d1b6e63e7fc98a0e054fbdd6dbe18e9c6b1450"},
            "sherpa-onnx-paraformer-zh-small-2024-03-09",
            {{"model", "model.int8.onnx"}, {"tokens", "tokens.txt"}},
            "约 78 MB",
            "约 0.2 GB",
            "Apache-2.0（FunASR 模型许可要求保留模型名与出处）",
            "Paraformer (speech_paraformer_asr_nat-zh-cn-16k-common-vocab8358) by Alibaba DAMO Academy / FunASR "
            "(阿里巴巴达摩院), Apache License 2.0; the FunASR model license requires that the model name and this "
            "attribution be kept. ONNX export as published at https://www.modelscope.cn/models/crazyant/"
            "speech_paraformer_asr_nat-zh-cn-16k-common-vocab8358-onnx, packaged by the k2-fsa/sherpa-onnx project. "
            "Downloaded on request and not shipped with MetasequoiaIME.",
            true,
            3,
            "一小时的会议不到 1 分钟识别完，最省资源；不带标点。",
        },
    };
    return catalog;
}

// 自定义模型（custom:<目录名>）在文件后半部分定义；内置找不到时回退到它。
inline const ModelEntry *FindCustomModel(const std::string &id);

inline const ModelEntry *FindModel(const std::string &id)
{
    for (const ModelEntry &entry : Catalog())
    {
        if (id == entry.id)
            return &entry;
    }
    return FindCustomModel(id);
}

// ---- 磁盘布局 ----

namespace detail
{
// 进程内只有一份（inline 函数里的 static 在各翻译单元间共享）。
inline std::mutex &RootOverrideMutex()
{
    static std::mutex mutex;
    return mutex;
}

inline std::filesystem::path &RootOverrideStorage()
{
    static std::filesystem::path root;
    return root;
}

// 普通文件且大小正好是 size。
inline bool FileHasSize(const std::filesystem::path &path, long long size)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || error)
        return false;
    const std::uintmax_t actual = std::filesystem::file_size(path, error);
    return !error && size >= 0 && actual == static_cast<std::uintmax_t>(size);
}
} // namespace detail

// 没有覆盖时的模型根目录。
inline std::filesystem::path DefaultRoot()
{
    return metasequoia::data_directory() / "models" / "voice-asr";
}

// 把模型根目录换到 root；空路径（或不是绝对路径）= 回到 DefaultRoot()。线程安全。
// 配置加载与设置页改 voice_input.local_asr_model_dir 时由 ime_config 调用，Server 和设置进程各自生效。
// 只换「去哪里找」，不搬运、不删除任何已有文件。
inline void SetRootOverride(std::filesystem::path root)
{
    if (!root.is_absolute())
        root.clear();
    else
        root = root.lexically_normal();
    std::lock_guard<std::mutex> lock(detail::RootOverrideMutex());
    detail::RootOverrideStorage() = std::move(root);
}

// 当前的覆盖目录；空 = 没有覆盖。
inline std::filesystem::path RootOverride()
{
    std::lock_guard<std::mutex> lock(detail::RootOverrideMutex());
    return detail::RootOverrideStorage();
}

inline std::filesystem::path Root()
{
    std::filesystem::path root = RootOverride();
    return root.empty() ? DefaultRoot() : root;
}

// 以下布局/状态函数都有「显式指定根目录」的重载（会议纪要可以用和语音输入不同的目录）。无参版本用
// 进程级的 Root()，现有调用方行为不变。
inline std::filesystem::path RuntimeDirectory(const std::filesystem::path &root)
{
    return root / "runtime";
}
inline std::filesystem::path RuntimeDirectory()
{
    return RuntimeDirectory(Root());
}

inline std::filesystem::path VadDirectory(const std::filesystem::path &root)
{
    return root / "vad";
}
inline std::filesystem::path VadDirectory()
{
    return VadDirectory(Root());
}

// 整句模型用的 silero_vad.onnx：优先 <Root>/vad/ 下的那份；用户直接把它丢在 <Root> 里的也认。
inline std::filesystem::path VadFile(const std::filesystem::path &root)
{
    const std::filesystem::path in_dir = VadDirectory(root) / VadModel().name;
    if (detail::FileHasSize(in_dir, VadModel().size))
        return in_dir;
    const std::filesystem::path in_root = root / VadModel().name;
    if (detail::FileHasSize(in_root, VadModel().size))
        return in_root;
    return in_dir; // 默认（未安装）位置
}
inline std::filesystem::path VadFile()
{
    return VadFile(Root());
}

// 一个目录里 model.files 列的每一项都在（文件非空；目录项存在）。
inline bool DirectoryHasModelFiles(const std::filesystem::path &directory, const ModelEntry &model)
{
    if (model.files.empty())
        return false;
    for (const ModelFileEntry &file : model.files)
    {
        const std::filesystem::path path = directory / file.path;
        std::error_code error;
        const std::filesystem::file_status status = std::filesystem::status(path, error);
        if (error)
            return false;
        if (std::filesystem::is_directory(status))
            continue;
        if (!std::filesystem::is_regular_file(status))
            return false;
        const std::uintmax_t size = std::filesystem::file_size(path, error);
        if (error || size == 0)
            return false;
    }
    return true;
}

// 内置模型文件所在目录，支持三种摆法里的前两种：
//   <Root>/<id>/                （现状）
//   <Root>/<压缩包原名目录>/     （用户把官方 tar.bz2 原样解压出来的目录，即目录项里的 root）
// 哪个有齐文件就用哪个；都没有则返回默认的 <id> 目录（未安装时状态显示在这里）。
inline std::filesystem::path ModelDirectory(const std::filesystem::path &root, const ModelEntry &model)
{
    // 自定义模型：id 是 custom:<目录名>，文件就在用户命名的 <Root>/<目录名>/ 下。
    const std::string_view id_view(model.id);
    if (id_view.rfind(kCustomIdPrefix, 0) == 0)
        return root / std::string(id_view.substr(sizeof(kCustomIdPrefix) - 1));
    const std::filesystem::path id_dir = root / model.id;
    if (DirectoryHasModelFiles(id_dir, model))
        return id_dir;
    if (model.root && *model.root)
    {
        const std::filesystem::path root_dir = root / model.root;
        if (root_dir != id_dir && DirectoryHasModelFiles(root_dir, model))
            return root_dir;
    }
    return id_dir;
}
inline std::filesystem::path ModelDirectory(const ModelEntry &model)
{
    return ModelDirectory(Root(), model);
}

// 第三种摆法：没解压的压缩包直接放在模型目录里（<Root>/<压缩包文件名>）。返回它的路径，没有则空。
// 大小对得上才算（只是「在不在」，内容由导入流程的 SHA256 把关）。给设置页显示「已找到压缩包」+安装用。
inline std::filesystem::path InstalledArchiveFile(const std::filesystem::path &root, const RemoteFile &archive)
{
    const std::filesystem::path path = root / archive.name;
    return detail::FileHasSize(path, archive.size) ? path : std::filesystem::path();
}
inline std::filesystem::path InstalledArchiveFile(const RemoteFile &archive)
{
    return InstalledArchiveFile(Root(), archive);
}

inline std::filesystem::path InstalledModelArchiveFile(const std::filesystem::path &root, const ModelEntry &model)
{
    return InstalledArchiveFile(root, model.archive);
}
inline std::filesystem::path InstalledModelArchiveFile(const ModelEntry &model)
{
    return InstalledArchiveFile(model.archive);
}

// ---- 说话人区分模型的磁盘布局与状态 ----

inline std::filesystem::path SpeakerDirectory(const std::filesystem::path &root)
{
    return root / "speaker";
}

// 分段模型 model.onnx：优先 <Root>/speaker/segmentation/model.onnx；也认用户把压缩包原样解压出的
// <Root>/sherpa-onnx-pyannote-segmentation-3-0/model.onnx，以及直接丢在 <Root>/speaker/ 或 <Root>/ 下的。
inline std::filesystem::path SpeakerSegmentationFile(const std::filesystem::path &root)
{
    const std::filesystem::path canonical = SpeakerDirectory(root) / "segmentation" / kSpeakerSegmentationModelName;
    if (detail::FileHasSize(canonical, kSpeakerSegmentationModelSize))
        return canonical;
    const std::filesystem::path alternates[] = {
        root / kSpeakerSegmentationArchiveRoot / kSpeakerSegmentationModelName,
        SpeakerDirectory(root) / kSpeakerSegmentationModelName,
    };
    for (const std::filesystem::path &alt : alternates)
        if (detail::FileHasSize(alt, kSpeakerSegmentationModelSize))
            return alt;
    return canonical; // 默认（未安装）位置
}

// 声纹嵌入 onnx：优先 <Root>/speaker/embedding/<name>；也认 <Root>/speaker/ 或 <Root>/ 下直接摆的那份。
inline std::filesystem::path SpeakerEmbeddingFile(const std::filesystem::path &root)
{
    const char *name = SpeakerEmbeddingModel().name;
    const long long size = SpeakerEmbeddingModel().size;
    const std::filesystem::path canonical = SpeakerDirectory(root) / "embedding" / name;
    if (detail::FileHasSize(canonical, size))
        return canonical;
    const std::filesystem::path alternates[] = {SpeakerDirectory(root) / name, root / name};
    for (const std::filesystem::path &alt : alternates)
        if (detail::FileHasSize(alt, size))
            return alt;
    return canonical; // 默认（未安装）位置
}

// 分段与声纹两个文件都在（大小等于钉死值）。
inline bool SpeakerModelInstalled(const std::filesystem::path &root)
{
    return detail::FileHasSize(SpeakerSegmentationFile(root), kSpeakerSegmentationModelSize) &&
           detail::FileHasSize(SpeakerEmbeddingFile(root), SpeakerEmbeddingModel().size);
}
inline bool SpeakerModelInstalled()
{
    return SpeakerModelInstalled(Root());
}

// ---- 安装状态：每次都看磁盘 ----

// 三个 DLL 都在，且大小等于钉死值。内容是否被换过由 Server 载入前的 SHA256 校验把关。
inline bool RuntimeInstalled(const std::filesystem::path &root)
{
    const std::filesystem::path directory = RuntimeDirectory(root);
    for (const RuntimeLibrary &library : RuntimeLibraries())
    {
        if (!detail::FileHasSize(directory / library.name, library.size))
            return false;
    }
    return true;
}
inline bool RuntimeInstalled()
{
    return RuntimeInstalled(Root());
}

inline bool VadInstalled(const std::filesystem::path &root)
{
    return detail::FileHasSize(VadFile(root), VadModel().size);
}
inline bool VadInstalled()
{
    return VadInstalled(Root());
}

// files 列出的每一项都在（文件非空，目录项如 Fun-ASR-Nano 的 tokenizer 存在）：id 目录或压缩包原名
// 目录任一摆好都算已安装（ModelDirectory 已在两者间择优）。
inline bool ModelFilesInstalled(const std::filesystem::path &root, const ModelEntry &model)
{
    return DirectoryHasModelFiles(ModelDirectory(root, model), model);
}
inline bool ModelFilesInstalled(const ModelEntry &model)
{
    return ModelFilesInstalled(Root(), model);
}

// 识别所需的全部组件都在：模型、运行库，整句模型还要 VAD。
inline bool ModelReady(const std::filesystem::path &root, const ModelEntry &model)
{
    return ModelFilesInstalled(root, model) && RuntimeInstalled(root) && (!NeedsVad(model) || VadInstalled(root));
}
inline bool ModelReady(const ModelEntry &model)
{
    return ModelReady(Root(), model);
}

inline std::string SourceUrl(const RemoteFile &file)
{
    std::string url = "https://";
    for (const wchar_t *p = file.host; *p; ++p)
        url.push_back(static_cast<char>(*p));
    for (const wchar_t *p = file.path; *p; ++p)
        url.push_back(static_cast<char>(*p));
    return url;
}

inline bool IsCustomId(std::string_view id)
{
    return id.rfind(kCustomIdPrefix, 0) == 0;
}

// 上次加载这个自定义模型时进程异常退出：目录里留着 kLoadCrashMarker。内置模型不设这个标记。
inline bool HasLoadCrashMarker(const std::filesystem::path &root, const ModelEntry &model)
{
    if (!IsCustomId(model.id))
        return false;
    std::error_code error;
    const std::filesystem::path marker = ModelDirectory(root, model) / kLoadCrashMarker;
    return std::filesystem::exists(marker, error) && !error;
}
inline bool HasLoadCrashMarker(const ModelEntry &model)
{
    return HasLoadCrashMarker(Root(), model);
}

// 模型文件在磁盘上占的字节数（files 列出的那些；目录项如 tokenizer 递归求和）。供设置页显示自定义模型大小。
inline long long ModelFilesDiskSize(const std::filesystem::path &root, const ModelEntry &model)
{
    const std::filesystem::path directory = ModelDirectory(root, model);
    long long total = 0;
    std::error_code error;
    for (const ModelFileEntry &file : model.files)
    {
        const std::filesystem::path path = directory / file.path;
        const std::filesystem::file_status status = std::filesystem::status(path, error);
        if (error)
            continue;
        if (std::filesystem::is_directory(status))
        {
            for (std::filesystem::recursive_directory_iterator it(path, error), end; !error && it != end;
                 it.increment(error))
            {
                std::error_code size_error;
                if (it->is_regular_file(size_error) && !size_error)
                {
                    const std::uintmax_t size = std::filesystem::file_size(it->path(), size_error);
                    if (!size_error)
                        total += static_cast<long long>(size);
                }
            }
        }
        else if (std::filesystem::is_regular_file(status))
        {
            const std::uintmax_t size = std::filesystem::file_size(path, error);
            if (!error)
                total += static_cast<long long>(size);
        }
    }
    return total;
}
inline long long ModelFilesDiskSize(const ModelEntry &model)
{
    return ModelFilesDiskSize(Root(), model);
}

// 推断出的类型给普通人看的说法：「流式 / 整句 · 家族名」。
inline std::string HumanModelType(ModelKind kind)
{
    switch (kind)
    {
    case ModelKind::OnlineTransducer:
        return "流式 · Transducer";
    case ModelKind::OfflineTransducer:
        return "整句 · Transducer";
    case ModelKind::OfflineSenseVoice:
        return "整句 · SenseVoice";
    case ModelKind::OfflineFunAsrNano:
        return "整句 · Fun-ASR";
    case ModelKind::OfflineParaformer:
        return "整句 · Paraformer";
    }
    return "整句";
}

// ---- 自己放进目录的 sherpa-onnx 模型（自定义模型）----
//
// id 用 "custom:<目录名>"。类型按文件构成 + 目录名推断（SPEC2 §2）：
//   encoder* + decoder* + joiner* + tokens.txt -> transducer；目录名含 "streaming" 按流式，否则整句；
//   model* + tokens.txt：目录名含 "sense-voice"/"sensevoice" -> SenseVoice，含 "paraformer" -> Paraformer；
//   同一角色有多个文件时优先 int8；其余推断不出来的不列出。
// 推断是纯函数（输入文件名清单 + 目录名），便于单测；真正扫目录在 DiscoverCustomModels。

struct InferredCustomModel
{
    bool recognized = false;
    ModelKind kind = ModelKind::OfflineTransducer;
    std::string model_type;                                 // 交给 sherpa 的 model_type（可空）
    std::vector<std::pair<std::string, std::string>> files; // 有序的 {角色, 文件名}
};

namespace detail
{
inline std::string Lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

inline bool Contains(const std::string &haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string::npos;
}

inline bool EndsWith(const std::string &text, std::string_view suffix)
{
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// 名字（小写）以 prefix 开头、以 .onnx 结尾的文件里挑一个，优先 int8。返回原始（未转小写）文件名。
inline std::string PickOnnx(const std::vector<std::string> &files, std::string_view prefix)
{
    std::string best;
    bool best_int8 = false;
    for (const std::string &file : files)
    {
        const std::string lower = Lower(file);
        if (lower.rfind(std::string(prefix), 0) != 0 || !EndsWith(lower, ".onnx"))
            continue;
        const bool int8 = Contains(lower, "int8");
        if (best.empty() || (int8 && !best_int8))
        {
            best = file;
            best_int8 = int8;
        }
    }
    return best;
}

inline bool HasTokens(const std::vector<std::string> &files)
{
    for (const std::string &file : files)
        if (Lower(file) == "tokens.txt")
            return true;
    return false;
}
} // namespace detail

inline InferredCustomModel InferCustomModel(const std::string &directory_name, const std::vector<std::string> &files)
{
    InferredCustomModel inferred;
    if (!detail::HasTokens(files))
        return inferred;
    const std::string dir_lower = detail::Lower(directory_name);

    const std::string encoder = detail::PickOnnx(files, "encoder");
    const std::string decoder = detail::PickOnnx(files, "decoder");
    const std::string joiner = detail::PickOnnx(files, "joiner");
    if (!encoder.empty() && !decoder.empty() && !joiner.empty())
    {
        inferred.recognized = true;
        // 目录名含 streaming 按流式（OnlineTransducer），否则整句（OfflineTransducer）。model_type 留空，
        // 让 sherpa 从 onnx 元数据自判（zipformer/zipformer2 等）；判不出来由加载失败护栏兜底。
        inferred.kind =
            detail::Contains(dir_lower, "streaming") ? ModelKind::OnlineTransducer : ModelKind::OfflineTransducer;
        inferred.files = {{"encoder", encoder}, {"decoder", decoder}, {"joiner", joiner}, {"tokens", "tokens.txt"}};
        return inferred;
    }

    const std::string model = detail::PickOnnx(files, "model");
    if (!model.empty())
    {
        if (detail::Contains(dir_lower, "sense-voice") || detail::Contains(dir_lower, "sensevoice"))
        {
            inferred.recognized = true;
            inferred.kind = ModelKind::OfflineSenseVoice;
            inferred.files = {{"model", model}, {"tokens", "tokens.txt"}};
            return inferred;
        }
        if (detail::Contains(dir_lower, "paraformer"))
        {
            inferred.recognized = true;
            inferred.kind = ModelKind::OfflineParaformer;
            inferred.model_type = "paraformer";
            inferred.files = {{"model", model}, {"tokens", "tokens.txt"}};
            return inferred;
        }
    }
    return inferred;
}

namespace detail
{
// 自定义模型的拥有式存储：ModelEntry 全是 const char*，这里拿 std::string 兜住、再给出一个指向它们的
// ModelEntry 视图。登记后不删除（设置页不再列的也只是不显示），指针保持有效。
struct OwnedCustomModel
{
    std::string root_key; // 规范化后的根目录；同名目录在不同根下是不同的登记项，类型不能串
    std::string id, title, model_type;
    std::vector<std::string> file_paths; // files[i].path 指向这里
    std::vector<ModelFileEntry> files;
    ModelEntry entry{};
};

// 根目录的登记键：规范化成一个稳定字符串，大小写差异不归一（Windows 不区分大小写，但同一路径
// 前后调用用的是同一个字符串，够用）。
inline std::string RootKey(const std::filesystem::path &root)
{
    return root.lexically_normal().u8string();
}

inline std::mutex &CustomRegistryMutex()
{
    static std::mutex mutex;
    return mutex;
}

inline std::deque<std::unique_ptr<OwnedCustomModel>> &CustomRegistry()
{
    static std::deque<std::unique_ptr<OwnedCustomModel>> registry;
    return registry;
}

// 从推断结果造一个拥有式 ModelEntry 并登记，返回其 entry 指针。调用方持有 CustomRegistryMutex。
inline const ModelEntry *RegisterCustomLocked(const std::filesystem::path &root, const std::string &directory_name,
                                              const InferredCustomModel &inferred)
{
    const std::string id = std::string(kCustomIdPrefix) + directory_name;
    const std::string root_key = RootKey(root);
    for (const auto &owned : CustomRegistry())
    {
        // 身份是「根目录 + 目录名」：两个根目录下同名的自定义模型是两项，推断出的类型不会串。
        if (owned->root_key == root_key && owned->id == id)
            return &owned->entry;
    }
    auto owned = std::make_unique<OwnedCustomModel>();
    owned->root_key = root_key;
    owned->id = id;
    owned->title = directory_name;
    owned->model_type = inferred.model_type;
    owned->file_paths.reserve(inferred.files.size());
    for (const auto &role_file : inferred.files)
        owned->file_paths.push_back(role_file.second);
    // files[i].key 用稳定的字面量（角色固定几种），path 指向 file_paths。
    static const char *const kKeys[] = {"encoder", "decoder", "joiner", "tokens", "model"};
    const auto key_literal = [](const std::string &role) -> const char * {
        for (const char *key : kKeys)
            if (role == key)
                return key;
        return "model";
    };
    for (std::size_t i = 0; i < inferred.files.size(); ++i)
        owned->files.push_back(ModelFileEntry{key_literal(inferred.files[i].first), owned->file_paths[i].c_str()});
    ModelEntry &entry = owned->entry;
    entry.id = owned->id.c_str();
    entry.title = owned->title.c_str();
    entry.description = "你自己放进模型目录的模型";
    entry.advantage = "你自己放进模型目录的模型，按目录名和文件推断类型";
    entry.kind = inferred.kind;
    entry.model_type = owned->model_type.c_str();
    entry.archive = RemoteFile{"", L"", L"", 0, ""}; // 自定义模型没有下载来源
    entry.root = "";
    entry.files = owned->files;
    entry.size_hint = "";
    entry.memory_hint = "";
    entry.license = "";
    entry.notice = "";
    const ModelEntry *result = &entry;
    CustomRegistry().push_back(std::move(owned));
    return result;
}
} // namespace detail

// 自定义模型文件就在 <Root>/<目录名>/ 下（不走压缩包原名/id 两套，它本身就是用户命名的目录）。
inline std::filesystem::path CustomModelDirectory(const std::filesystem::path &root, const std::string &directory_name)
{
    return root / directory_name;
}
inline std::filesystem::path CustomModelDirectory(const std::string &directory_name)
{
    return CustomModelDirectory(Root(), directory_name);
}

// 列出一个目录里的文件名（仅文件，不递归；tokenizer 这类子目录对自定义推断用不到）。
inline std::vector<std::string> ListDirectoryFileNames(const std::filesystem::path &directory)
{
    std::vector<std::string> names;
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    {
        std::error_code status_error;
        if (it->is_regular_file(status_error) && !status_error)
            names.push_back(it->path().filename().u8string());
    }
    return names;
}

// 这个目录名是不是内置用途（内置模型 id、压缩包原名目录、runtime、vad）？是就不当自定义模型。
inline bool IsReservedDirectoryName(const std::string &name)
{
    if (name == "runtime" || name == "vad")
        return true;
    for (const ModelEntry &entry : Catalog())
    {
        if (name == entry.id || (entry.root && *entry.root && name == entry.root))
            return true;
    }
    return false;
}

// 扫模型目录，返回所有能推断出类型的自定义模型（登记进 registry，返回其 entry 指针）。每次看磁盘。
inline std::vector<const ModelEntry *> DiscoverCustomModels(const std::filesystem::path &root)
{
    std::vector<const ModelEntry *> models;
    std::error_code error;
    std::lock_guard<std::mutex> lock(detail::CustomRegistryMutex());
    for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
    {
        std::error_code is_dir_error;
        if (!it->is_directory(is_dir_error) || is_dir_error)
            continue;
        const std::string name = it->path().filename().u8string();
        if (IsReservedDirectoryName(name))
            continue;
        const InferredCustomModel inferred = InferCustomModel(name, ListDirectoryFileNames(it->path()));
        if (!inferred.recognized)
            continue;
        models.push_back(detail::RegisterCustomLocked(root, name, inferred));
    }
    return models;
}
inline std::vector<const ModelEntry *> DiscoverCustomModels()
{
    return DiscoverCustomModels(Root());
}

// 按 custom:<目录名> 找自定义模型：先查已登记的（同一根目录下），再扫这个目录重新推断。找不到返回 nullptr。
inline const ModelEntry *FindCustomModel(const std::filesystem::path &root, const std::string &id)
{
    if (id.rfind(kCustomIdPrefix, 0) != 0)
        return nullptr;
    const std::string name = id.substr(sizeof(kCustomIdPrefix) - 1);
    if (name.empty())
        return nullptr;
    const std::string root_key = detail::RootKey(root);
    std::lock_guard<std::mutex> lock(detail::CustomRegistryMutex());
    for (const auto &owned : detail::CustomRegistry())
        if (owned->root_key == root_key && owned->id == id)
            return &owned->entry;
    const InferredCustomModel inferred =
        InferCustomModel(name, ListDirectoryFileNames(CustomModelDirectory(root, name)));
    if (!inferred.recognized)
        return nullptr;
    return detail::RegisterCustomLocked(root, name, inferred);
}
inline const ModelEntry *FindCustomModel(const std::string &id)
{
    return FindCustomModel(Root(), id);
}

// 按 id 找模型（内置优先，再自定义）。带 root 的版本在指定目录下找自定义模型。
inline const ModelEntry *FindModel(const std::filesystem::path &root, const std::string &id)
{
    for (const ModelEntry &entry : Catalog())
    {
        if (id == entry.id)
            return &entry;
    }
    return FindCustomModel(root, id);
}

// ---- 会议纪要准入（见 SPEC3 §3.6）----

// 自定义模型能否用于会议纪要：整句类（整句 Transducer、SenseVoice、Paraformer）和流式 Transducer 允许；
// 推断不出类型的本来就不进目录列表。
inline bool CustomModelMeetingEligible(const ModelEntry &model)
{
    switch (model.kind)
    {
    case ModelKind::OfflineTransducer:
    case ModelKind::OfflineSenseVoice:
    case ModelKind::OfflineParaformer:
    case ModelKind::OnlineTransducer:
        return true;
    case ModelKind::OfflineFunAsrNano:
        return false;
    }
    return false;
}

// 一个模型能否用于会议纪要：内置看 meeting_eligible，自定义按类型。
inline bool MeetingEligible(const ModelEntry &model)
{
    return IsCustomId(model.id) ? CustomModelMeetingEligible(model) : model.meeting_eligible;
}

// 说话人模型行的「?」统一说法（SPEC3 §3.6）。
inline const char *SpeakerModelHelp()
{
    return "约 35 MB。根据声音特征把不同人的发言分开标注（对方 1、对方 2…），AI 总结时能分清是谁说的。"
           "只在本机运行。不下载也能用：纪要仍会把你（麦克风）和对方（电脑播放的声音）分开。";
}

// 每个纪要模型行「?」里关于「是否支持区分说话人」的统一说法（SPEC3 §3.6）。
inline const char *MeetingSpeakerSentence()
{
    return "这个模型本身不区分说话人；下载下面的「说话人模型」后，纪要会把不同人的发言分开标注。";
}

// 纪要模型行「?」的整段文案：一句话特点 + 长会议是否合适 + 是否支持区分说话人。
inline std::string MeetingModelHelp(const ModelEntry &model)
{
    std::string text = model.advantage && *model.advantage ? std::string(model.advantage) : std::string();
    const char *long_hint =
        IsCustomId(model.id) ? "自定义模型的处理速度取决于模型大小，长会议请先用一小段试试。" : model.meeting_long_hint;
    if (long_hint && *long_hint)
    {
        if (!text.empty())
            text += " ";
        text += long_hint;
    }
    if (!text.empty())
        text += " ";
    text += MeetingSpeakerSentence();
    return text;
}

} // namespace local_asr
