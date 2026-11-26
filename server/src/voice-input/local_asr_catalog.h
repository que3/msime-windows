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

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace local_asr
{

inline constexpr char kInstalledMarker[] = ".installed";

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
        },
    };
    return catalog;
}

inline const ModelEntry *FindModel(const std::string &id)
{
    for (const ModelEntry &entry : Catalog())
    {
        if (id == entry.id)
            return &entry;
    }
    return nullptr;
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

inline std::filesystem::path RuntimeDirectory()
{
    return Root() / "runtime";
}

inline std::filesystem::path VadDirectory()
{
    return Root() / "vad";
}

inline std::filesystem::path VadFile()
{
    return VadDirectory() / VadModel().name;
}

inline std::filesystem::path ModelDirectory(const ModelEntry &model)
{
    return Root() / model.id;
}

// ---- 安装状态：每次都看磁盘 ----

// 三个 DLL 都在，且大小等于钉死值。内容是否被换过由 Server 载入前的 SHA256 校验把关。
inline bool RuntimeInstalled()
{
    const std::filesystem::path directory = RuntimeDirectory();
    for (const RuntimeLibrary &library : RuntimeLibraries())
    {
        if (!detail::FileHasSize(directory / library.name, library.size))
            return false;
    }
    return true;
}

inline bool VadInstalled()
{
    return detail::FileHasSize(VadFile(), VadModel().size);
}

// files 列出的每一项都在：文件非空，目录项（Fun-ASR-Nano 的 tokenizer）存在。
inline bool ModelFilesInstalled(const ModelEntry &model)
{
    const std::filesystem::path directory = ModelDirectory(model);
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
    return !model.files.empty();
}

// 识别所需的全部组件都在：模型、运行库，整句模型还要 VAD。
inline bool ModelReady(const ModelEntry &model)
{
    return ModelFilesInstalled(model) && RuntimeInstalled() && (!NeedsVad(model) || VadInstalled());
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

} // namespace local_asr
