#include "local_asr.h"

#include "local_asr_catalog.h"

#include "engine/voice/third_party/sherpa-onnx/c-api.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#pragma comment(lib, "bcrypt.lib")

namespace local_asr
{
namespace
{

namespace fs = std::filesystem;

constexpr int kSampleRate = 16000;
constexpr int32_t kVadWindow = 512;
// 段首往前补（VadSegmentStart）：10 ms 一帧判断能量，最多往前 3 秒，低能量间隙不超过 0.25 秒，找到的起音前再留 0.3 秒。
constexpr long long kOnsetFrame = kSampleRate / 100;
constexpr long long kOnsetLookback = kSampleRate * 3;
constexpr long long kOnsetGap = kSampleRate / 4;
constexpr long long kOnsetPreRoll = kSampleRate * 3 / 10;
// 帧能量高出噪声底 4 倍（12 dB）算作语音；噪声底不低于 -100 dBFS。
constexpr float kOnsetRise = 4.0f;
constexpr float kOnsetFloor = 1e-5f;
// 闲置这么久的模型由后台线程释放；一个模型占几百 MB 到 1 GB 以上。
constexpr auto kIdleRelease = std::chrono::minutes(3);

// ---- runtime ----

#define MSIME_SHERPA_FUNCTIONS(X)                                                                                      \
    X(SherpaOnnxCreateOnlineRecognizer)                                                                                \
    X(SherpaOnnxDestroyOnlineRecognizer)                                                                               \
    X(SherpaOnnxCreateOnlineStream)                                                                                    \
    X(SherpaOnnxDestroyOnlineStream)                                                                                   \
    X(SherpaOnnxOnlineStreamAcceptWaveform)                                                                            \
    X(SherpaOnnxIsOnlineStreamReady)                                                                                   \
    X(SherpaOnnxDecodeOnlineStream)                                                                                    \
    X(SherpaOnnxGetOnlineStreamResult)                                                                                 \
    X(SherpaOnnxDestroyOnlineRecognizerResult)                                                                         \
    X(SherpaOnnxOnlineStreamReset)                                                                                     \
    X(SherpaOnnxOnlineStreamInputFinished)                                                                             \
    X(SherpaOnnxOnlineStreamIsEndpoint)                                                                                \
    X(SherpaOnnxCreateOfflineRecognizer)                                                                               \
    X(SherpaOnnxDestroyOfflineRecognizer)                                                                              \
    X(SherpaOnnxCreateOfflineStream)                                                                                   \
    X(SherpaOnnxDestroyOfflineStream)                                                                                  \
    X(SherpaOnnxAcceptWaveformOffline)                                                                                 \
    X(SherpaOnnxDecodeOfflineStream)                                                                                   \
    X(SherpaOnnxGetOfflineStreamResult)                                                                                \
    X(SherpaOnnxDestroyOfflineRecognizerResult)                                                                        \
    X(SherpaOnnxCreateVoiceActivityDetector)                                                                           \
    X(SherpaOnnxDestroyVoiceActivityDetector)                                                                          \
    X(SherpaOnnxVoiceActivityDetectorAcceptWaveform)                                                                   \
    X(SherpaOnnxVoiceActivityDetectorEmpty)                                                                            \
    X(SherpaOnnxVoiceActivityDetectorDetected)                                                                         \
    X(SherpaOnnxVoiceActivityDetectorPop)                                                                              \
    X(SherpaOnnxVoiceActivityDetectorFront)                                                                            \
    X(SherpaOnnxDestroySpeechSegment)                                                                                  \
    X(SherpaOnnxVoiceActivityDetectorFlush)

// 说话人区分的函数单独一组：运行库里缺了它们只让说话人区分不可用，不影响识别（见 DiarizationAvailable）。
#define MSIME_SHERPA_DIAR_FUNCTIONS(X)                                                                                 \
    X(SherpaOnnxCreateOfflineSpeakerDiarization)                                                                       \
    X(SherpaOnnxDestroyOfflineSpeakerDiarization)                                                                      \
    X(SherpaOnnxOfflineSpeakerDiarizationGetSampleRate)                                                                \
    X(SherpaOnnxOfflineSpeakerDiarizationProcessWithCallback)                                                          \
    X(SherpaOnnxOfflineSpeakerDiarizationProcess)                                                                      \
    X(SherpaOnnxOfflineSpeakerDiarizationResultGetNumSpeakers)                                                         \
    X(SherpaOnnxOfflineSpeakerDiarizationResultGetNumSegments)                                                         \
    X(SherpaOnnxOfflineSpeakerDiarizationResultSortByStartTime)                                                        \
    X(SherpaOnnxOfflineSpeakerDiarizationDestroySegment)                                                               \
    X(SherpaOnnxOfflineSpeakerDiarizationDestroyResult)

struct SherpaApi
{
#define MSIME_SHERPA_POINTER(name) decltype(&::name) name = nullptr;
    MSIME_SHERPA_FUNCTIONS(MSIME_SHERPA_POINTER)
    MSIME_SHERPA_DIAR_FUNCTIONS(MSIME_SHERPA_POINTER)
#undef MSIME_SHERPA_POINTER
};

std::mutex g_runtime_mutex;
SherpaApi g_api;
bool g_runtime_loaded = false;
bool g_diarization_loaded = false;

std::string Sha256Hex(HANDLE file)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return {};
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string hex;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0)
    {
        bool ok = true;
        std::vector<unsigned char> buffer(1 << 20);
        for (;;)
        {
            DWORD read = 0;
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr))
            {
                ok = false;
                break;
            }
            if (read == 0)
                break;
            if (BCryptHashData(hash, buffer.data(), read, 0) != 0)
            {
                ok = false;
                break;
            }
        }
        unsigned char digest[32] = {};
        if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0)
        {
            static constexpr char kDigits[] = "0123456789abcdef";
            for (const unsigned char byte : digest)
            {
                hex.push_back(kDigits[byte >> 4]);
                hex.push_back(kDigits[byte & 0x0f]);
            }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return hex;
}

class HandleGuard
{
  public:
    explicit HandleGuard(HANDLE handle) : handle_(handle)
    {
    }
    ~HandleGuard()
    {
        if (handle_ != INVALID_HANDLE_VALUE)
            CloseHandle(handle_);
    }
    HandleGuard(const HandleGuard &) = delete;
    HandleGuard &operator=(const HandleGuard &) = delete;
    HandleGuard(HandleGuard &&other) noexcept : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE))
    {
    }
    HANDLE get() const
    {
        return handle_;
    }

  private:
    HANDLE handle_;
};

// 这个目录里三个运行库 DLL 都在且大小对得上（载入前的「在不在」判断，SHA256 在载入时再逐个校验）。
bool RuntimeDllsPresent(const fs::path &directory)
{
    for (const RuntimeLibrary &library : RuntimeLibraries())
    {
        if (!detail::FileHasSize(directory / library.name, library.size))
            return false;
    }
    return true;
}

// 失败返回中文原因；成功时 g_api 可用。调用方持有 g_runtime_mutex。directory 是运行库所在目录
// （听写用 RuntimeDirectory()，会议纪要可能传语音输入目录的 runtime/）。运行库只载入一次，谁先载入
// 用谁的目录，之后 directory 参数被忽略（DLL 是按 SHA256 钉死的同一组，谁的都一样）。
std::string LoadRuntimeLocked(const fs::path &directory)
{
    if (g_runtime_loaded)
        return {};
    if (!RuntimeDllsPresent(directory))
        return "本地识别运行库尚未下载，请在设置的“语音输入”里下载模型";
    // 先把每个 DLL 以拒绝写入、删除的方式打开并校验，句柄一直留到全部载入之后：这期间文件换不掉，
    // 载入的就是校验过的那一份。
    std::vector<HandleGuard> locks;
    for (const RuntimeLibrary &library : RuntimeLibraries())
    {
        const fs::path path = directory / library.name;
        HandleGuard file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (file.get() == INVALID_HANDLE_VALUE)
            return std::string("本地识别运行库缺少 ") + library.name + "，请在设置里重新下载";
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.get(), &size) || size.QuadPart != library.size ||
            Sha256Hex(file.get()) != library.sha256)
            return std::string("本地识别运行库 ") + library.name + " 校验失败，请在设置里删除后重新下载";
        locks.push_back(std::move(file));
    }
    HMODULE sherpa = nullptr;
    for (const RuntimeLibrary &library : RuntimeLibraries())
    {
        const fs::path path = (directory / library.name).lexically_normal().make_preferred();
        HMODULE module =
            LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module)
            return std::string("无法载入本地识别运行库 ") + library.name + "（错误 " + std::to_string(GetLastError()) +
                   "）";
        sherpa = module; // 最后一个是 sherpa-onnx-c-api.dll
    }
    SherpaApi api;
#define MSIME_SHERPA_BIND(name)                                                                                        \
    api.name = reinterpret_cast<decltype(api.name)>(GetProcAddress(sherpa, #name));                                    \
    if (!api.name)                                                                                                     \
        return std::string("本地识别运行库缺少接口 ") + #name;
    MSIME_SHERPA_FUNCTIONS(MSIME_SHERPA_BIND)
#undef MSIME_SHERPA_BIND
    // 说话人区分的函数可选绑定：缺了只让说话人区分不可用，不影响识别。
    bool diar_ok = true;
#define MSIME_SHERPA_BIND_DIAR(name)                                                                                   \
    api.name = reinterpret_cast<decltype(api.name)>(GetProcAddress(sherpa, #name));                                    \
    if (!api.name)                                                                                                     \
        diar_ok = false;
    MSIME_SHERPA_DIAR_FUNCTIONS(MSIME_SHERPA_BIND_DIAR)
#undef MSIME_SHERPA_BIND_DIAR
    g_api = api;
    g_runtime_loaded = true;
    g_diarization_loaded = diar_ok;
    return {};
}

const SherpaApi *LoadRuntimeFrom(const fs::path &directory, std::string &error)
{
    std::lock_guard<std::mutex> lock(g_runtime_mutex);
    error = LoadRuntimeLocked(directory);
    return error.empty() ? &g_api : nullptr;
}

const SherpaApi *LoadRuntime(std::string &error)
{
    return LoadRuntimeFrom(RuntimeDirectory(), error);
}

// ---- recognizer cache ----

int ThreadCount()
{
    const unsigned hardware = (std::max)(1u, std::thread::hardware_concurrency());
    return static_cast<int>(std::clamp(hardware / 2u, 1u, 4u));
}

// SenseVoice 自己判断语言，普通话夹英文时这样最好；只有明确选了英文才钉住。
std::string SenseVoiceLanguage(const std::string &language)
{
    std::string value = language;
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value == "en" ? "en" : "auto";
}

struct LoadedRecognizer
{
    const SherpaApi *api = nullptr;
    const ModelEntry *model = nullptr;
    const SherpaOnnxOnlineRecognizer *online = nullptr;
    const SherpaOnnxOfflineRecognizer *offline = nullptr;
    std::string vad_model;
    std::atomic<std::chrono::steady_clock::rep> last_used{std::chrono::steady_clock::now().time_since_epoch().count()};

    ~LoadedRecognizer()
    {
        if (online)
            api->SherpaOnnxDestroyOnlineRecognizer(online);
        if (offline)
            api->SherpaOnnxDestroyOfflineRecognizer(offline);
    }

    void Touch()
    {
        last_used.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    }
};

// 一次识别用到的磁盘位置。模型目录可以在设置里换（local_asr::SetRootOverride），所以先取一份快照：
// 缓存的键和建识别器时读的文件都出自同一份，不会一半来自旧目录、一半来自新目录。
struct ModelPaths
{
    fs::path directory; // 模型文件所在目录
    fs::path vad;       // silero_vad.onnx；流式模型不用
};

ModelPaths ResolvePaths(const ModelEntry &model)
{
    return {ModelDirectory(model), NeedsVad(model) ? VadFile() : fs::path()};
}

std::string FilePath(const ModelEntry &model, const ModelPaths &paths, const char *key)
{
    for (const ModelFileEntry &file : model.files)
    {
        if (std::string_view(file.key) == key)
            return (paths.directory / file.path).u8string();
    }
    return {};
}

bool IsCustomModel(const ModelEntry &model)
{
    return std::string_view(model.id).rfind(local_asr::kCustomIdPrefix, 0) == 0;
}

// 自定义模型加载崩溃护栏。sherpa-onnx C API 文档说错误配置返回 NULL（CreateRecognizer 已处理），但实测
// 某些坏配置（文件损坏、onnx 元数据不符）会让 onnxruntime/sherpa 直接 exit() 掉整个进程——内置模型都
// 经过下载校验、不会这样，自己放进目录的自定义模型则可能。护栏做法：建识别器之前在模型目录写一个
// .load-crashed 标记并刷盘，正常返回（无论成功还是返回 NULL）就删掉它；进程若在建识别器中途被 exit()
// 掉，标记留在盘上，下次 ReadinessError 看到它就拒绝自动加载并提示用户。
fs::path CustomCrashMarker(const ModelEntry &model)
{
    return ModelDirectory(model) / local_asr::kLoadCrashMarker;
}

bool CustomCrashMarkerPresent(const ModelEntry &model)
{
    std::error_code error;
    return IsCustomModel(model) && fs::exists(CustomCrashMarker(model), error) && !error;
}

struct CustomLoadCrashGuard
{
    explicit CustomLoadCrashGuard(const ModelEntry &model) : model_(model), armed_(IsCustomModel(model))
    {
        if (!armed_)
            return;
        const fs::path path = CustomCrashMarker(model_);
        HANDLE file =
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
        {
            FlushFileBuffers(file); // 刷盘，硬退出也留得住
            CloseHandle(file);
        }
    }
    ~CustomLoadCrashGuard()
    {
        if (!armed_)
            return;
        std::error_code error;
        fs::remove(CustomCrashMarker(model_), error);
    }
    CustomLoadCrashGuard(const CustomLoadCrashGuard &) = delete;
    CustomLoadCrashGuard &operator=(const CustomLoadCrashGuard &) = delete;
    const ModelEntry &model_;
    bool armed_;
};

std::shared_ptr<LoadedRecognizer> CreateRecognizer(const SherpaApi &api, const ModelEntry &model,
                                                   const ModelPaths &paths, const std::string &language,
                                                   std::string &error, int threads_override = 0)
{
    // 自定义模型建识别器前后围一道崩溃护栏（内置模型 armed_=false，是空操作）。
    CustomLoadCrashGuard crash_guard(model);
    auto loaded = std::make_shared<LoadedRecognizer>();
    loaded->api = &api;
    loaded->model = &model;
    const int threads = threads_override > 0 ? threads_override : ThreadCount();
    if (model.kind == ModelKind::OnlineTransducer)
    {
        const std::string encoder = FilePath(model, paths, "encoder");
        const std::string decoder = FilePath(model, paths, "decoder");
        const std::string joiner = FilePath(model, paths, "joiner");
        const std::string tokens = FilePath(model, paths, "tokens");
        SherpaOnnxOnlineRecognizerConfig config{};
        config.feat_config.sample_rate = kSampleRate;
        config.feat_config.feature_dim = 80;
        config.model_config.transducer.encoder = encoder.c_str();
        config.model_config.transducer.decoder = decoder.c_str();
        config.model_config.transducer.joiner = joiner.c_str();
        config.model_config.tokens = tokens.c_str();
        config.model_config.num_threads = threads;
        config.model_config.provider = "cpu";
        if (*model.model_type)
            config.model_config.model_type = model.model_type;
        config.decoding_method = "greedy_search";
        config.max_active_paths = 4;
        config.enable_endpoint = 1;
        config.rule1_min_trailing_silence = 2.4f;
        config.rule2_min_trailing_silence = 1.0f;
        config.rule3_min_utterance_length = 20.0f;
        loaded->online = api.SherpaOnnxCreateOnlineRecognizer(&config);
        if (!loaded->online)
        {
            error = "本地语音模型载入失败，模型文件可能已损坏，请删除后重新下载";
            return nullptr;
        }
        return loaded;
    }

    loaded->vad_model = paths.vad.u8string();
    SherpaOnnxOfflineRecognizerConfig config{};
    config.feat_config.sample_rate = kSampleRate;
    config.feat_config.feature_dim = 80;
    config.model_config.num_threads = threads;
    config.model_config.provider = "cpu";
    config.decoding_method = "greedy_search";
    if (*model.model_type)
        config.model_config.model_type = model.model_type;
    std::string tokens, sense_voice, sense_language, adaptor, llm, embedding, tokenizer, encoder, decoder, joiner;
    std::string paraformer;
    if (model.kind == ModelKind::OfflineTransducer)
    {
        encoder = FilePath(model, paths, "encoder");
        decoder = FilePath(model, paths, "decoder");
        joiner = FilePath(model, paths, "joiner");
        tokens = FilePath(model, paths, "tokens");
        config.model_config.transducer.encoder = encoder.c_str();
        config.model_config.transducer.decoder = decoder.c_str();
        config.model_config.transducer.joiner = joiner.c_str();
        config.model_config.tokens = tokens.c_str();
        // 整段解码时 encoder 只跑一遍，beam 的代价只落在 decoder/joiner 上，宽 beam 划算。
        config.decoding_method = "modified_beam_search";
        config.max_active_paths = 16;
    }
    else if (model.kind == ModelKind::OfflineSenseVoice)
    {
        tokens = FilePath(model, paths, "tokens");
        sense_voice = FilePath(model, paths, "model");
        sense_language = SenseVoiceLanguage(language);
        config.model_config.tokens = tokens.c_str();
        config.model_config.sense_voice.model = sense_voice.c_str();
        config.model_config.sense_voice.language = sense_language.c_str();
        config.model_config.sense_voice.use_itn = 1;
    }
    else if (model.kind == ModelKind::OfflineParaformer)
    {
        // 非自回归，一段音频一次出完，解码方式用默认的贪心即可；模型不带标点，也没有 ITN 开关。
        tokens = FilePath(model, paths, "tokens");
        paraformer = FilePath(model, paths, "model");
        config.model_config.tokens = tokens.c_str();
        config.model_config.paraformer.model = paraformer.c_str();
    }
    else
    {
        adaptor = FilePath(model, paths, "encoder_adaptor");
        llm = FilePath(model, paths, "llm");
        embedding = FilePath(model, paths, "embedding");
        tokenizer = FilePath(model, paths, "tokenizer");
        config.model_config.funasr_nano.encoder_adaptor = adaptor.c_str();
        config.model_config.funasr_nano.llm = llm.c_str();
        config.model_config.funasr_nano.embedding = embedding.c_str();
        config.model_config.funasr_nano.tokenizer = tokenizer.c_str();
        config.model_config.funasr_nano.itn = 1;
        config.model_config.funasr_nano.hotwords = "";
    }
    loaded->offline = api.SherpaOnnxCreateOfflineRecognizer(&config);
    if (!loaded->offline)
    {
        error = "本地语音模型载入失败，模型文件可能已损坏，请删除后重新下载";
        return nullptr;
    }
    return loaded;
}

std::mutex g_cache_mutex;
// 键：模型 id、SenseVoice 的语言（建识别器时就定了）、模型文件与 VAD 所在的位置。位置也进键：用户把
// 模型目录换到别处之后，不能继续用从旧目录载入的那份模型，旧的一份照常按「只驻留一个」被换掉。
// 故意不析构：进程退出时 onnxruntime 自己的静态对象可能已经没了，那时再销毁识别器会在死锁上崩溃，
// 内存交给系统回收。
struct CacheKey
{
    std::string model;
    std::string language;
    std::string location;

    bool operator<(const CacheKey &other) const
    {
        return std::tie(model, language, location) < std::tie(other.model, other.language, other.location);
    }
};
std::map<CacheKey, std::shared_ptr<LoadedRecognizer>> &g_cache =
    *new std::map<CacheKey, std::shared_ptr<LoadedRecognizer>>();
std::once_flag g_reaper_started;

void ReleaseIdle()
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto idle = std::chrono::duration_cast<std::chrono::steady_clock::duration>(kIdleRelease).count();
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    for (auto it = g_cache.begin(); it != g_cache.end();)
    {
        if (it->second.use_count() == 1 && now - it->second->last_used.load(std::memory_order_relaxed) >= idle)
            it = g_cache.erase(it);
        else
            ++it;
    }
}

void StartReaper()
{
    std::call_once(g_reaper_started, [] {
        std::thread([] {
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(30));
                ReleaseIdle();
            }
        }).detach();
    });
}

std::shared_ptr<LoadedRecognizer> Acquire(const SherpaApi &api, const ModelEntry &model, const std::string &language,
                                          std::string &error)
{
    const std::string language_key = model.kind == ModelKind::OfflineSenseVoice ? SenseVoiceLanguage(language) : "";
    const ModelPaths paths = ResolvePaths(model);
    const CacheKey key{model.id, language_key, paths.directory.u8string() + "\n" + paths.vad.u8string()};
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    auto found = g_cache.find(key);
    if (found == g_cache.end())
    {
        // 同时只驻留一个模型：两个常驻会让本来就是进程里最大的那块内存翻倍。
        for (auto it = g_cache.begin(); it != g_cache.end();)
        {
            if (it->second.use_count() == 1)
                it = g_cache.erase(it);
            else
                ++it;
        }
        auto created = CreateRecognizer(api, model, paths, language, error);
        if (!created)
            return nullptr;
        found = g_cache.emplace(key, std::move(created)).first;
    }
    found->second->Touch();
    return found->second;
}

// ---- transcript ----

std::vector<std::string> Utf8Characters(std::string_view text)
{
    std::vector<std::string> characters;
    for (std::size_t i = 0; i < text.size();)
    {
        const auto lead = static_cast<unsigned char>(text[i]);
        const std::size_t width = lead < 0x80           ? 1
                                  : (lead >> 5) == 0x6  ? 2
                                  : (lead >> 4) == 0xE  ? 3
                                  : (lead >> 3) == 0x1E ? 4
                                                        : 1;
        characters.emplace_back(text.substr(i, width));
        i += width;
    }
    return characters;
}

bool IsCjkPunctuation(std::string_view character)
{
    static const std::set<std::string_view> marks = {"，", "。", "？", "！", "、", "：", "；", "“",
                                                     "”",  "‘",  "’",  "（", "）", "《", "》", "…"};
    return marks.count(character) > 0;
}

bool IsCjkIdeograph(std::string_view character)
{
    if (character.size() < 3)
        return false;
    const auto byte = [&](std::size_t i) { return static_cast<char32_t>(static_cast<unsigned char>(character[i])); };
    const char32_t code = character.size() == 3 ? ((byte(0) & 0x0F) << 12) | ((byte(1) & 0x3F) << 6) | (byte(2) & 0x3F)
                                                : ((byte(0) & 0x07) << 18) | ((byte(1) & 0x3F) << 12) |
                                                      ((byte(2) & 0x3F) << 6) | (byte(3) & 0x3F);
    return (code >= 0x3400 && code <= 0x9FFF) || (code >= 0xF900 && code <= 0xFAFF) ||
           (code >= 0x20000 && code <= 0x3FFFF);
}

bool IsSingleCapital(const std::vector<std::string> &characters, std::size_t index)
{
    if (index >= characters.size() || characters[index].size() != 1)
        return false;
    if (!std::isupper(static_cast<unsigned char>(characters[index][0])))
        return false;
    const bool left_ok = index == 0 || characters[index - 1] == " " || characters[index - 1].size() > 1;
    const bool right_ok =
        index + 1 >= characters.size() || characters[index + 1] == " " || characters[index + 1].size() > 1;
    return left_ok && right_ok;
}

bool IsAsciiAlnum(char c)
{
    return static_cast<unsigned char>(c) < 0x80 && std::isalnum(static_cast<unsigned char>(c));
}

std::string JoinSegments(const std::vector<std::string> &segments)
{
    std::string joined;
    for (const auto &segment : segments)
    {
        if (segment.empty())
            continue;
        if (!joined.empty() && IsAsciiAlnum(joined.back()) && IsAsciiAlnum(segment.front()))
            joined += ' ';
        joined += segment;
    }
    return joined;
}

std::string ResultText(const SherpaApi &api, const SherpaOnnxOnlineRecognizer *recognizer,
                       const SherpaOnnxOnlineStream *stream)
{
    const auto *result = api.SherpaOnnxGetOnlineStreamResult(recognizer, stream);
    std::string text = result && result->text ? result->text : "";
    if (result)
        api.SherpaOnnxDestroyOnlineRecognizerResult(result);
    return text;
}

// 一路流式解码：音频可以一次送完（批量），也可以录音时分批送（流式），两者结果一致。
class OnlineDecoder
{
  public:
    explicit OnlineDecoder(const LoadedRecognizer &recognizer)
        : api_(*recognizer.api), recognizer_(recognizer.online), stream_(api_.SherpaOnnxCreateOnlineStream(recognizer_))
    {
    }
    ~OnlineDecoder()
    {
        if (stream_)
            api_.SherpaOnnxDestroyOnlineStream(stream_);
    }
    OnlineDecoder(const OnlineDecoder &) = delete;
    OnlineDecoder &operator=(const OnlineDecoder &) = delete;

    bool Valid() const
    {
        return stream_ != nullptr;
    }

    void Accept(const float *samples, std::size_t count)
    {
        // 按音频里的绝对位置每 0.1 秒解码一次、判一次句末：判句末的时机决定了在哪里断句，断句又影响
        // 拼出来的文字。按固定位置判，结果就与音频怎么分块送进来无关，录完一次送入与边录边送完全一致。
        constexpr std::size_t kStep = kSampleRate / 10;
        for (std::size_t offset = 0; offset < count;)
        {
            const std::size_t piece = (std::min)(count - offset, kStep - accepted_ % kStep);
            api_.SherpaOnnxOnlineStreamAcceptWaveform(stream_, kSampleRate, samples + offset,
                                                      static_cast<int32_t>(piece));
            offset += piece;
            accepted_ += piece;
            if (accepted_ % kStep == 0)
                Decode();
        }
    }

    // 到目前为止识别出的全部文字（已断句的段加上正在识别的这一段）。
    std::string Text() const
    {
        std::vector<std::string> all = segments_;
        if (!current_.empty())
            all.push_back(current_);
        return JoinSegments(all);
    }

    // 已经断句定稿、不会再改的前缀（不含正在识别的这一段）。流式模型每 0.1 秒断一次句，这个前缀逐字增长。
    std::string Finalized() const
    {
        return JoinSegments(segments_);
    }

    std::string Finish()
    {
        // 尾部补 1.2 秒静音，让最后一块音频越过 encoder 的前瞻再结束输入；松手即停的按住说话没有句末停顿，
        // 补短了会丢最后一两个字。
        const std::vector<float> tail(kSampleRate * 12 / 10, 0.0f);
        api_.SherpaOnnxOnlineStreamAcceptWaveform(stream_, kSampleRate, tail.data(), static_cast<int32_t>(tail.size()));
        api_.SherpaOnnxOnlineStreamInputFinished(stream_);
        Decode();
        if (!current_.empty())
            segments_.push_back(std::move(current_));
        current_.clear();
        return JoinSegments(segments_);
    }

  private:
    void Decode()
    {
        while (api_.SherpaOnnxIsOnlineStreamReady(recognizer_, stream_))
            api_.SherpaOnnxDecodeOnlineStream(recognizer_, stream_);
        current_ = ResultText(api_, recognizer_, stream_);
        if (api_.SherpaOnnxOnlineStreamIsEndpoint(recognizer_, stream_))
        {
            if (!current_.empty())
                segments_.push_back(current_);
            current_.clear();
            api_.SherpaOnnxOnlineStreamReset(recognizer_, stream_);
        }
    }

    const SherpaApi &api_;
    const SherpaOnnxOnlineRecognizer *recognizer_;
    const SherpaOnnxOnlineStream *stream_;
    std::size_t accepted_ = 0;
    std::vector<std::string> segments_;
    std::string current_;
};

std::string RecognizeOnline(const LoadedRecognizer &recognizer, const std::vector<float> &samples)
{
    OnlineDecoder decoder(recognizer);
    if (!decoder.Valid())
        return {};
    decoder.Accept(samples.data(), samples.size());
    return decoder.Finish();
}

std::string DecodeOfflineSegment(const LoadedRecognizer &recognizer, const float *samples, int32_t count)
{
    const SherpaApi &api = *recognizer.api;
    const SherpaOnnxOfflineStream *stream = api.SherpaOnnxCreateOfflineStream(recognizer.offline);
    if (!stream)
        return {};
    api.SherpaOnnxAcceptWaveformOffline(stream, kSampleRate, samples, count);
    api.SherpaOnnxDecodeOfflineStream(recognizer.offline, stream);
    const auto *result = api.SherpaOnnxGetOfflineStreamResult(stream);
    std::string text = result && result->text ? result->text : "";
    if (result)
        api.SherpaOnnxDestroyOfflineRecognizerResult(result);
    api.SherpaOnnxDestroyOfflineStream(stream);
    return text;
}

// 整句模型的断句识别：VAD 切出一句就解码一句。录完一次送入（批量）与边录边送（伪流式）走同一份代码；
// 批量时整段录音在第一次断句之前就已到齐，结果与只做批量时完全一样。
class OfflineSegmenter
{
  public:
    explicit OfflineSegmenter(const LoadedRecognizer &recognizer) : recognizer_(recognizer), api_(*recognizer.api)
    {
        SherpaOnnxVadModelConfig vad{};
        vad.silero_vad.model = recognizer.vad_model.c_str();
        vad.silero_vad.threshold = 0.5f;
        vad.silero_vad.min_silence_duration = 0.5f;
        vad.silero_vad.min_speech_duration = 0.25f;
        vad.silero_vad.window_size = kVadWindow;
        // Fun-ASR-Nano 的音频与文本共用 512 token 的上下文，超过约 25 秒就什么都不出。
        vad.silero_vad.max_speech_duration = recognizer.model->kind == ModelKind::OfflineFunAsrNano ? 20.0f : 28.0f;
        vad.sample_rate = kSampleRate;
        vad.num_threads = 1;
        vad.provider = "cpu";
        detector_ = api_.SherpaOnnxCreateVoiceActivityDetector(&vad, 60.0f);
    }
    ~OfflineSegmenter()
    {
        if (detector_)
            api_.SherpaOnnxDestroyVoiceActivityDetector(detector_);
    }
    OfflineSegmenter(const OfflineSegmenter &) = delete;
    OfflineSegmenter &operator=(const OfflineSegmenter &) = delete;

    bool Valid() const
    {
        return detector_ != nullptr;
    }

    // 收一批音频，送进 VAD，已经断完的句子立刻解码定稿。不足一窗的尾巴留到下一批或 Finish。
    void Accept(const float *samples, std::size_t count)
    {
        audio_.insert(audio_.end(), samples, samples + count);
        // 检测器按每次调用整体判断，所以一窗一窗地送，长缓冲一次送入会把所有停顿并成一段。
        while (audio_.size() - fed_ >= static_cast<std::size_t>(kVadWindow))
            Feed(kVadWindow);
    }

    // 正在说的这一句的草稿：从这句的起音附近解码到当前为止。离上次草稿不足半秒的新音频就沿用上次的结果，
    // 免得每来一小块都整句重算。不在说话时为空。
    std::string Draft()
    {
        if (speech_from_ < 0)
        {
            draft_.clear();
            return draft_;
        }
        const auto end = static_cast<long long>(audio_.size());
        // 刚开口时音频太短，整句模型会猜出不相干的字；攒到 0.6 秒再出第一版草稿。
        if (end - speech_from_ < kSampleRate * 6 / 10)
            return draft_;
        if (draft_end_ >= speech_from_ && end - draft_end_ < kSampleRate / 2)
            return draft_;
        draft_end_ = end;
        draft_ =
            DecodeOfflineSegment(recognizer_, audio_.data() + speech_from_, static_cast<int32_t>(end - speech_from_));
        // 整句模型每次解码都按一整句收尾，草稿末尾的句号、逗号会随着往下说跳来跳去；句子还没说完，先不显示。
        for (const std::string_view mark : {"。", "，", ".", ","})
        {
            if (draft_.size() >= mark.size() && draft_.compare(draft_.size() - mark.size(), mark.size(), mark) == 0)
            {
                draft_.resize(draft_.size() - mark.size());
                break;
            }
        }
        return draft_;
    }

    // 已定稿的句子加上草稿。
    std::string Text(const std::string &draft) const
    {
        std::vector<std::string> all = segments_;
        if (!draft.empty())
            all.push_back(draft);
        return JoinSegments(all);
    }

    // 已经断句定稿、不会再改的句子（不含草稿）。边说边打字的整句模型只打这一段。
    std::string Finalized() const
    {
        return JoinSegments(segments_);
    }

    std::string Finish()
    {
        if (audio_.size() > fed_)
            Feed(static_cast<int32_t>(audio_.size() - fed_));
        api_.SherpaOnnxVoiceActivityDetectorFlush(detector_);
        Drain();
        return JoinSegments(segments_);
    }

  private:
    void Feed(int32_t window)
    {
        api_.SherpaOnnxVoiceActivityDetectorAcceptWaveform(detector_, audio_.data() + fed_, window);
        fed_ += static_cast<std::size_t>(window);
        Drain();
        // 句子的起点在 VAD 断句之前拿不到：在它刚判定开始说话时记下位置，往前留一秒给起音和判定延迟。
        if (api_.SherpaOnnxVoiceActivityDetectorDetected(detector_))
        {
            if (speech_from_ < 0)
                speech_from_ = (std::max)(decoded_end_, static_cast<long long>(fed_) - kSampleRate);
        }
        else
        {
            speech_from_ = -1;
        }
    }

    void Drain()
    {
        while (!api_.SherpaOnnxVoiceActivityDetectorEmpty(detector_))
        {
            const SherpaOnnxSpeechSegment *segment = api_.SherpaOnnxVoiceActivityDetectorFront(detector_);
            if (segment && segment->n > 0)
            {
                // sherpa 的段首只比概率越过阈值的那一窗早约 26 ms，电平低时句首的字落在段外。录音都在手里，
                // 往前补回起音再解码，但不越过上一段的段尾，免得两段重复同一段音频里的字。
                const long long start = segment->start;
                const long long begin = VadSegmentStart(audio_.data(), audio_.size(), start, decoded_end_);
                decoded_end_ = start + segment->n;
                std::string text;
                if (begin >= start)
                {
                    text = DecodeOfflineSegment(recognizer_, segment->samples, segment->n);
                }
                else
                {
                    padded_.assign(audio_.begin() + static_cast<std::ptrdiff_t>(begin),
                                   audio_.begin() + static_cast<std::ptrdiff_t>(start));
                    padded_.insert(padded_.end(), segment->samples, segment->samples + segment->n);
                    text = DecodeOfflineSegment(recognizer_, padded_.data(), static_cast<int32_t>(padded_.size()));
                }
                if (!text.empty())
                    segments_.push_back(std::move(text));
                // 这句定稿了，草稿作废；下一句的起点由 Feed 重新记。
                speech_from_ = -1;
                draft_.clear();
            }
            if (segment)
                api_.SherpaOnnxDestroySpeechSegment(segment);
            api_.SherpaOnnxVoiceActivityDetectorPop(detector_);
        }
    }

    const LoadedRecognizer &recognizer_;
    const SherpaApi &api_;
    const SherpaOnnxVoiceActivityDetector *detector_ = nullptr;
    std::vector<float> audio_;
    std::size_t fed_ = 0;
    std::vector<std::string> segments_;
    long long decoded_end_ = 0;
    long long speech_from_ = -1;
    long long draft_end_ = -1;
    std::string draft_;
    std::vector<float> padded_;
};

std::string RecognizeOffline(const LoadedRecognizer &recognizer, const std::vector<float> &samples, std::string &error)
{
    OfflineSegmenter segmenter(recognizer);
    if (!segmenter.Valid())
    {
        error = "本地语音的断句模型载入失败，请在设置里删除模型后重新下载";
        return {};
    }
    segmenter.Accept(samples.data(), samples.size());
    return segmenter.Finish();
}

} // namespace

std::string ReadinessError(const std::string &model_id)
{
    const ModelEntry *model = FindModel(model_id);
    if (!model)
        return "请先在设置的“语音输入”里选择一个本地语音模型";
    if (!ModelFilesInstalled(*model))
        return std::string("本地语音模型“") + model->title + "”尚未下载，请在设置的“语音输入”里下载";
    // 上次加载这个自定义模型时进程异常退出：不再自动加载，让用户先查/删模型文件。
    if (CustomCrashMarkerPresent(*model))
        return std::string("自定义模型“") + model->title +
               "”上次加载时导致程序异常退出，已跳过；请检查模型文件是否完整，或删除该目录后重试";
    if (!RuntimeInstalled())
        return "本地识别运行库尚未下载，请在设置的“语音输入”里重新点一次下载";
    if (NeedsVad(*model) && !VadInstalled())
        return "本地语音的断句模型（silero_vad）尚未下载，请在设置的“语音输入”里重新点一次下载";
    return {};
}

RecognitionResult Recognize(const std::vector<float> &samples, const std::string &model_id, const std::string &language)
{
    if (std::string error = ReadinessError(model_id); !error.empty())
        return {{}, error};
    const ModelEntry &model = *FindModel(model_id);
    std::string error;
    const SherpaApi *api = LoadRuntime(error);
    if (!api)
        return {{}, error};
    StartReaper();
    std::shared_ptr<LoadedRecognizer> recognizer;
    try
    {
        recognizer = Acquire(*api, model, language, error);
        if (!recognizer)
            return {{}, error};
        std::string text = model.kind == ModelKind::OnlineTransducer ? RecognizeOnline(*recognizer, samples)
                                                                     : RecognizeOffline(*recognizer, samples, error);
        recognizer->Touch();
        if (!error.empty())
            return {{}, error};
        return {TidyTranscript(text), {}};
    }
    catch (const std::exception &)
    {
        return {{}, "本地语音识别失败"};
    }
}

bool SupportsStreaming(const std::string &model_id)
{
    const ModelEntry *model = FindModel(model_id);
    return model && (model->kind == ModelKind::OnlineTransducer || model->kind == ModelKind::OfflineSenseVoice ||
                     model->kind == ModelKind::OfflineTransducer || model->kind == ModelKind::OfflineParaformer);
}

bool IsTrueStreaming(const std::string &model_id)
{
    const ModelEntry *model = FindModel(model_id);
    return model && model->kind == ModelKind::OnlineTransducer;
}

StreamingSession::StreamingSession(std::string model_id, std::string language, PartialCallback on_partial)
    : model_id_(std::move(model_id)), language_(std::move(language)), on_partial_(std::move(on_partial))
{
}

StreamingSession::~StreamingSession()
{
    Stop(true);
}

bool StreamingSession::Start()
{
    if (!SupportsStreaming(model_id_))
        return false;
    if (std::string error = ReadinessError(model_id_); !error.empty())
    {
        error_ = std::move(error);
        return false;
    }
    worker_ = std::thread(&StreamingSession::Run, this);
    return true;
}

void StreamingSession::PushFloatSamples(const float *samples, std::size_t count)
{
    if (!samples || count == 0)
        return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (finishing_ || canceled_)
            return;
        pending_.insert(pending_.end(), samples, samples + count);
    }
    cv_.notify_one();
}

std::string StreamingSession::Finish()
{
    Stop(false);
    std::lock_guard<std::mutex> lock(mutex_);
    return result_;
}

std::string StreamingSession::LastError() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

void StreamingSession::Cancel()
{
    Stop(true);
}

void StreamingSession::Stop(bool cancel)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        finishing_ = true;
        canceled_ = canceled_ || cancel;
    }
    cv_.notify_one();
    if (worker_.joinable())
        worker_.join();
}

bool StreamingSession::Take(std::vector<float> &chunk, bool &finishing)
{
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this] { return !pending_.empty() || finishing_; });
    if (canceled_)
        return false;
    chunk.clear();
    chunk.swap(pending_);
    // finishing_ 之后不再收音频（PushFloatSamples 拒收），这批就是最后一批。
    finishing = finishing_;
    return true;
}

bool StreamingSession::HasPending() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return !pending_.empty() || finishing_;
}

void StreamingSession::Publish(const std::string &full, const std::string &finalized, std::string &shown)
{
    const std::string tidy = TidyTranscript(full);
    // shown 以 full 为准判断「有没有变」：草稿一变就回调，边说边显示才跟得上。finalized 单独整理后一并
    // 送出，供边说边打字的整句模型只打已定稿的部分。
    if (tidy != shown && !tidy.empty() && on_partial_)
    {
        shown = tidy;
        on_partial_(tidy, TidyTranscript(finalized));
    }
}

void StreamingSession::Run()
{
    const auto fail = [this](std::string error) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = std::move(error);
    };
    std::string error;
    const SherpaApi *api = LoadRuntime(error);
    if (!api)
        return fail(error);
    StartReaper();
    const ModelEntry &model = *FindModel(model_id_);
    std::shared_ptr<LoadedRecognizer> recognizer;
    try
    {
        recognizer = Acquire(*api, model, language_, error);
    }
    catch (const std::exception &)
    {
        error = "本地语音识别失败";
    }
    if (!recognizer)
        return fail(error.empty() ? "本地语音识别失败" : error);

    std::string shown;
    std::vector<float> chunk;
    bool finishing = false;
    if (model.kind == ModelKind::OnlineTransducer)
    {
        OnlineDecoder decoder(*recognizer);
        if (!decoder.Valid())
            return fail("本地语音识别失败");
        while (Take(chunk, finishing))
        {
            if (!chunk.empty())
            {
                decoder.Accept(chunk.data(), chunk.size());
                Publish(decoder.Text(), decoder.Finalized(), shown);
            }
            if (finishing)
            {
                std::string text = TidyTranscript(decoder.Finish());
                std::lock_guard<std::mutex> lock(mutex_);
                result_ = std::move(text);
                break;
            }
        }
    }
    else
    {
        OfflineSegmenter segmenter(*recognizer);
        if (!segmenter.Valid())
            return fail("本地语音的断句模型载入失败，请在设置里删除模型后重新下载");
        while (Take(chunk, finishing))
        {
            if (!chunk.empty())
                segmenter.Accept(chunk.data(), chunk.size());
            if (finishing)
            {
                std::string text = TidyTranscript(segmenter.Finish());
                std::lock_guard<std::mutex> lock(mutex_);
                result_ = std::move(text);
                break;
            }
            // 草稿要整句重算，比定稿贵；后面还有音频排着时先去切句定稿，追上了再算草稿。
            if (!HasPending())
            {
                const std::string finalized = segmenter.Finalized();
                Publish(segmenter.Text(segmenter.Draft()), finalized, shown);
            }
        }
    }
    recognizer->Touch();
}

std::string TidyTranscript(const std::string &text)
{
    const auto characters = Utf8Characters(text);
    std::string out;
    for (std::size_t i = 0; i < characters.size(); ++i)
    {
        const auto &character = characters[i];
        if (character == " ")
        {
            const bool after_mark = i > 0 && IsCjkPunctuation(characters[i - 1]);
            const bool before_mark = i + 1 < characters.size() && IsCjkPunctuation(characters[i + 1]);
            const bool after_cjk = i > 0 && IsCjkIdeograph(characters[i - 1]) && i + 1 < characters.size() &&
                                   IsCjkIdeograph(characters[i + 1]);
            const bool inside_initialism =
                i > 0 && IsSingleCapital(characters, i - 1) && IsSingleCapital(characters, i + 1);
            const bool leading = out.empty();
            const bool repeated = !out.empty() && out.back() == ' ';
            if (after_mark || before_mark || after_cjk || inside_initialism || leading || repeated)
                continue;
        }
        // X-ASR 离线模型在中文后面也会打半角句末标点（「是星期三.」），在英文句子之间不留空格（「monday.Today」）。
        if (character == "." || character == "?" || character == "!" || character == ",")
        {
            if (i > 0 && IsCjkIdeograph(characters[i - 1]))
            {
                out += character == "." ? "。" : character == "?" ? "？" : character == "!" ? "！" : "，";
                continue;
            }
            const bool between_sentences = i > 0 && characters[i - 1].size() == 1 &&
                                           std::islower(static_cast<unsigned char>(characters[i - 1][0])) &&
                                           i + 1 < characters.size() && characters[i + 1].size() == 1 &&
                                           std::isupper(static_cast<unsigned char>(characters[i + 1][0])) &&
                                           character != ",";
            if (between_sentences)
            {
                out += character;
                out += ' ';
                continue;
            }
        }
        out += character;
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

long long VadSegmentStart(const float *audio, std::size_t count, long long vad_start, long long earliest)
{
    const auto audio_end = static_cast<long long>(count);
    const long long lower = (std::max)({earliest, 0LL, vad_start - kOnsetLookback});
    if (lower >= vad_start || vad_start > audio_end)
        return vad_start;
    const auto frame_rms = [&](long long at) {
        double energy = 0.0;
        for (long long i = at; i < at + kOnsetFrame; ++i)
        {
            const double sample = audio[static_cast<std::size_t>(i)];
            energy += sample * sample;
        }
        return static_cast<float>(std::sqrt(energy / static_cast<double>(kOnsetFrame)));
    };
    // 噪声底取整段录音帧能量的第 10 百分位：说话之间的停顿都在里面，比只看段首之前稳。
    std::vector<float> levels;
    levels.reserve(count / static_cast<std::size_t>(kOnsetFrame));
    for (long long at = 0; at + kOnsetFrame <= audio_end; at += kOnsetFrame)
        levels.push_back(frame_rms(at));
    float noise_floor = kOnsetFloor;
    if (!levels.empty())
    {
        const auto nth = levels.begin() + static_cast<std::ptrdiff_t>(levels.size() / 10);
        std::nth_element(levels.begin(), nth, levels.end());
        noise_floor = (std::max)(noise_floor, *nth);
    }
    const float speech = noise_floor * kOnsetRise;
    long long onset = vad_start;
    long long gap = 0;
    for (long long at = vad_start - kOnsetFrame; at >= lower; at -= kOnsetFrame)
    {
        if (frame_rms(at) > speech)
        {
            onset = at;
            gap = 0;
        }
        else if ((gap += kOnsetFrame) > kOnsetGap)
        {
            break;
        }
    }
    return (std::max)(lower, onset - kOnsetPreRoll);
}

// ---- 长录音转写（LongFormModel / LongFormStream）----

struct LongFormModel::Impl
{
    const SherpaApi *api = nullptr;
    std::shared_ptr<LoadedRecognizer> recognizer;
    ModelKind kind = ModelKind::OfflineTransducer;
    // 会议纪要所有模型都走 VAD 断句（流式也按句喂给在线流），所以这里总保存 VAD 路径，不看 NeedsVad。
    std::string vad_model;
    // 两路流共用同一份识别器权重，解码要串行（sherpa 识别器并发解码不保证安全）。
    std::mutex decode_mutex;
};

LongFormModel::LongFormModel(std::unique_ptr<Impl> impl) : impl_(std::move(impl))
{
}
LongFormModel::~LongFormModel() = default;

std::shared_ptr<LongFormModel> LongFormModel::Load(const Options &options, std::string &error)
{
    const ModelEntry *model = FindModel(options.root, options.model_id);
    if (!model)
    {
        error = "请先选择一个本地语音模型";
        return nullptr;
    }
    const SherpaApi *api =
        LoadRuntimeFrom(RuntimeDirectory(options.runtime.empty() ? options.root : options.runtime), error);
    // options.runtime 传的是运行库所在根目录；没传就用模型根。RuntimeDirectory 再接上 runtime/。
    if (!api)
        return nullptr;
    StartReaper();
    if (options.vad.empty())
    {
        error = "本地语音的断句模型（silero_vad）尚未下载";
        return nullptr;
    }
    ModelPaths paths;
    paths.directory = ModelDirectory(options.root, *model);
    paths.vad = options.vad; // 整句模型给 CreateRecognizer 用；流式模型的 VAD 在 LongFormStream 里用
    std::shared_ptr<LoadedRecognizer> recognizer;
    try
    {
        recognizer = CreateRecognizer(*api, *model, paths, options.language, error, options.threads);
    }
    catch (const std::exception &)
    {
        error = "本地语音识别失败";
    }
    if (!recognizer)
        return nullptr;
    auto impl = std::make_unique<Impl>();
    impl->api = api;
    impl->recognizer = std::move(recognizer);
    impl->kind = model->kind;
    impl->vad_model = options.vad.u8string();
    return std::make_shared<LongFormModel>(std::move(impl));
}

struct LongFormStream::Impl
{
    explicit Impl(std::shared_ptr<LongFormModel> m) : model(std::move(m))
    {
        LongFormModel::Impl *mi = model->impl();
        api = mi->api;
        kind = mi->kind;
        if (!mi->vad_model.empty())
        {
            SherpaOnnxVadModelConfig vad{};
            vad.silero_vad.model = mi->vad_model.c_str();
            vad.silero_vad.threshold = 0.5f;
            vad.silero_vad.min_silence_duration = 0.5f;
            vad.silero_vad.min_speech_duration = 0.25f;
            vad.silero_vad.window_size = kVadWindow;
            vad.silero_vad.max_speech_duration = kind == ModelKind::OfflineFunAsrNano ? 20.0f : 28.0f;
            vad.sample_rate = kSampleRate;
            vad.num_threads = 1;
            vad.provider = "cpu";
            detector = api->SherpaOnnxCreateVoiceActivityDetector(&vad, 60.0f);
        }
    }

    ~Impl()
    {
        if (detector)
            api->SherpaOnnxDestroyVoiceActivityDetector(detector);
    }

    // 解码一句（串行；两路共用识别器）。online 模型按句喂给一个新在线流再 InputFinished 取结果，
    // offline 模型直接整段解。返回整理后的文字。
    std::string DecodeSentence(const float *samples, int32_t count)
    {
        LongFormModel::Impl *mi = model->impl();
        std::lock_guard<std::mutex> lock(mi->decode_mutex);
        const LoadedRecognizer &rec = *mi->recognizer;
        std::string text;
        if (kind == ModelKind::OnlineTransducer)
        {
            OnlineDecoder decoder(rec);
            if (!decoder.Valid())
                return {};
            decoder.Accept(samples, static_cast<std::size_t>(count));
            text = decoder.Finish();
        }
        else
        {
            text = DecodeOfflineSegment(rec, samples, count);
        }
        return TidyTranscript(text);
    }

    void Drain(std::vector<TimedSegment> &out)
    {
        if (!detector)
            return;
        while (!api->SherpaOnnxVoiceActivityDetectorEmpty(detector))
        {
            const SherpaOnnxSpeechSegment *segment = api->SherpaOnnxVoiceActivityDetectorFront(detector);
            if (segment && segment->n > 0)
            {
                std::string text = DecodeSentence(segment->samples, segment->n);
                if (!text.empty())
                {
                    TimedSegment ts;
                    ts.start_s = static_cast<double>(segment->start) / kSampleRate;
                    ts.end_s = static_cast<double>(segment->start + segment->n) / kSampleRate;
                    ts.text = std::move(text);
                    out.push_back(std::move(ts));
                }
            }
            if (segment)
                api->SherpaOnnxDestroySpeechSegment(segment);
            api->SherpaOnnxVoiceActivityDetectorPop(detector);
        }
    }

    std::shared_ptr<LongFormModel> model;
    const SherpaApi *api = nullptr;
    ModelKind kind = ModelKind::OfflineTransducer;
    const SherpaOnnxVoiceActivityDetector *detector = nullptr;
    std::vector<float> pending; // 不足一窗的尾巴，内存有界
};

LongFormStream::LongFormStream(std::shared_ptr<LongFormModel> model) : impl_(std::make_unique<Impl>(std::move(model)))
{
}
LongFormStream::~LongFormStream() = default;

void LongFormStream::Push(const float *samples, std::size_t count, std::vector<TimedSegment> &finished)
{
    if (!impl_->detector)
        return; // VAD 没建出来（vad_model 为空或载入失败）：无法断句，静默退出。
    if (samples && count > 0)
        impl_->pending.insert(impl_->pending.end(), samples, samples + count);
    std::size_t fed = 0;
    while (impl_->pending.size() - fed >= static_cast<std::size_t>(kVadWindow))
    {
        impl_->api->SherpaOnnxVoiceActivityDetectorAcceptWaveform(impl_->detector, impl_->pending.data() + fed,
                                                                  kVadWindow);
        fed += static_cast<std::size_t>(kVadWindow);
        impl_->Drain(finished);
    }
    if (fed > 0)
        impl_->pending.erase(impl_->pending.begin(), impl_->pending.begin() + static_cast<std::ptrdiff_t>(fed));
}

void LongFormStream::Finish(std::vector<TimedSegment> &finished)
{
    if (!impl_->detector)
        return;
    if (!impl_->pending.empty())
    {
        impl_->api->SherpaOnnxVoiceActivityDetectorAcceptWaveform(impl_->detector, impl_->pending.data(),
                                                                  static_cast<int32_t>(impl_->pending.size()));
        impl_->pending.clear();
    }
    impl_->api->SherpaOnnxVoiceActivityDetectorFlush(impl_->detector);
    impl_->Drain(finished);
}

std::string LongFormStream::DecodeRange(const float *samples, std::size_t count)
{
    if (!samples || count == 0)
        return {};
    return impl_->DecodeSentence(samples, static_cast<int32_t>(count));
}

// ---- 说话人区分 ----

bool DiarizationAvailable()
{
    std::lock_guard<std::mutex> lock(g_runtime_mutex);
    // 还没载入运行库时乐观地认为可用（1.13.8 都导出了这组函数）；真要用时 Diarize 会据实报错。
    return !g_runtime_loaded || g_diarization_loaded;
}

namespace
{
int DiarizationThreadCount(int requested)
{
    if (requested > 0)
        return requested;
    const unsigned hardware = (std::max)(1u, std::thread::hardware_concurrency());
    return static_cast<int>(std::clamp(hardware / 2u, 1u, 8u));
}

struct DiarProgressState
{
    const std::function<bool(int, int)> *fn = nullptr;
    bool cancelled = false;
};

int32_t DiarProgressThunk(int32_t processed, int32_t total, void *arg)
{
    auto *state = static_cast<DiarProgressState *>(arg);
    if (state && state->fn && *state->fn)
    {
        if (!(*state->fn)(processed, total))
            state->cancelled = true; // 1.13.8 忽略回调返回值，无法真正中止；仅作记录
    }
    return 0;
}
} // namespace

std::vector<DiarizationSegment> Diarize(const std::filesystem::path &runtime_dir,
                                        const std::filesystem::path &segmentation_model,
                                        const std::filesystem::path &embedding_model, const std::vector<float> &samples,
                                        const DiarizationParams &params, std::string &error,
                                        const std::function<bool(int, int)> &progress)
{
    std::vector<DiarizationSegment> result;
    const SherpaApi *api =
        LoadRuntimeFrom(RuntimeDirectory(runtime_dir.empty() ? std::filesystem::path() : runtime_dir), error);
    if (!api)
        return result;
    if (!g_diarization_loaded)
    {
        error = "本地识别运行库不支持说话人区分";
        return result;
    }
    if (samples.empty())
    {
        error = "没有可供区分的音频";
        return result;
    }

    const std::string seg = segmentation_model.u8string();
    const std::string emb = embedding_model.u8string();
    const int threads = DiarizationThreadCount(params.num_threads);
    SherpaOnnxOfflineSpeakerDiarizationConfig config{};
    config.segmentation.pyannote.model = seg.c_str();
    config.segmentation.num_threads = threads;
    config.segmentation.provider = "cpu";
    config.embedding.model = emb.c_str();
    config.embedding.num_threads = threads;
    config.embedding.provider = "cpu";
    config.clustering.num_clusters = -1; // 人数未知，用阈值模式
    config.clustering.threshold = params.threshold;
    config.min_duration_on = params.min_duration_on;
    config.min_duration_off = params.min_duration_off;

    // sherpa 文档说坏配置返回 NULL（已处理）；损坏的 onnx 理论上可能让 onnxruntime 直接退出进程，
    // 这由会话 state.json 的自动整理尝试上限（最多 2 次）兜底，不会反复崩。
    const SherpaOnnxOfflineSpeakerDiarization *sd = nullptr;
    try
    {
        sd = api->SherpaOnnxCreateOfflineSpeakerDiarization(&config);
    }
    catch (const std::exception &)
    {
        sd = nullptr;
    }
    if (!sd)
    {
        error = "说话人模型载入失败，请检查模型文件是否完整";
        return result;
    }

    const int32_t expected_rate = api->SherpaOnnxOfflineSpeakerDiarizationGetSampleRate(sd);
    if (expected_rate != kSampleRate)
    {
        api->SherpaOnnxDestroyOfflineSpeakerDiarization(sd);
        error = "说话人模型的采样率与音频不一致";
        return result;
    }

    DiarProgressState state;
    state.fn = &progress;
    const SherpaOnnxOfflineSpeakerDiarizationResult *diar = nullptr;
    try
    {
        diar = api->SherpaOnnxOfflineSpeakerDiarizationProcessWithCallback(
            sd, samples.data(), static_cast<int32_t>(samples.size()), DiarProgressThunk, &state);
    }
    catch (const std::exception &)
    {
        diar = nullptr;
    }
    if (!diar)
    {
        api->SherpaOnnxDestroyOfflineSpeakerDiarization(sd);
        error = "说话人区分失败";
        return result;
    }

    const int32_t count = api->SherpaOnnxOfflineSpeakerDiarizationResultGetNumSegments(diar);
    const SherpaOnnxOfflineSpeakerDiarizationSegment *segments =
        api->SherpaOnnxOfflineSpeakerDiarizationResultSortByStartTime(diar);
    if (segments)
    {
        result.reserve(static_cast<std::size_t>(count));
        for (int32_t i = 0; i < count; ++i)
        {
            DiarizationSegment ds;
            ds.start_s = segments[i].start;
            ds.end_s = segments[i].end;
            ds.speaker = segments[i].speaker;
            result.push_back(ds);
        }
        api->SherpaOnnxOfflineSpeakerDiarizationDestroySegment(segments);
    }
    api->SherpaOnnxOfflineSpeakerDiarizationDestroyResult(diar);
    api->SherpaOnnxDestroyOfflineSpeakerDiarization(sd);
    return result;
}

} // namespace local_asr
