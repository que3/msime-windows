// 本地语音识别（voice-input/local_asr.*）的独立测试：目录一致性、磁盘就绪判断、转写整理与 VAD 段首补偿。
// 不联网、不开麦、不载入运行库。
//
// 可选的真机识别：设置 MSIME_LOCAL_ASR_TEST_DATA_DIR（已装好运行库与模型的数据目录）、
// MSIME_LOCAL_ASR_TEST_MODEL（模型 id）与 MSIME_LOCAL_ASR_TEST_WAV（16 kHz 单声道 16 位 PCM WAV），
// 会载入真实的 sherpa-onnx 识别这段录音并打印结果。CI 不设这些变量，这一段跳过。
#include "voice-input/local_asr.h"
#include "voice-input/local_asr_catalog.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
#define CHECK(expr)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(expr))                                                                                                   \
            throw std::runtime_error("CHECK failed: " #expr);                                                          \
    } while (false)

std::size_t CodePoints(const std::string &text)
{
    std::size_t count = 0;
    for (const char c : text)
    {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++count;
    }
    return count;
}

bool IsLowerHex64(const std::string &value)
{
    if (value.size() != 64)
        return false;
    for (const char c : value)
    {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

void TestCatalog()
{
    std::set<std::string> ids;
    for (const local_asr::ModelEntry &model : local_asr::Catalog())
    {
        CHECK(ids.insert(model.id).second);
        CHECK(IsLowerHex64(model.archive.sha256));
        CHECK(model.archive.size > 0);
        CHECK(!model.files.empty());
        CHECK(std::string(model.archive.name).rfind(model.root, 0) == 0);
        CHECK(local_asr::SourceUrl(model.archive).rfind("https://github.com/", 0) == 0);
        CHECK(local_asr::FindModel(model.id) == &model);
    }
    CHECK(ids.size() == 5);
    for (const local_asr::ModelEntry &model : local_asr::Catalog())
    {
        // 设置页「?」提示里的一句话：给普通人看，不超过 30 个字。
        CHECK(CodePoints(model.advantage) > 0);
        CHECK(CodePoints(model.advantage) <= 30);
        CHECK(*model.size_hint && *model.memory_hint && *model.license && *model.notice);
    }
    // 轻量模型：压缩包与成员文件名是实际下载核对过的。
    const local_asr::ModelEntry &paraformer = *local_asr::FindModel("paraformer-zh-small");
    CHECK(paraformer.kind == local_asr::ModelKind::OfflineParaformer);
    CHECK(std::string(paraformer.model_type) == "paraformer");
    CHECK(std::string(paraformer.archive.name) == "sherpa-onnx-paraformer-zh-small-2024-03-09.tar.bz2");
    CHECK(std::string(paraformer.root) == "sherpa-onnx-paraformer-zh-small-2024-03-09");
    CHECK(paraformer.archive.size == 77920048);
    CHECK(std::string(paraformer.archive.sha256) == "da92b3db5218c5be53aad53e57d1b6e63e7fc98a0e054fbdd6dbe18e9c6b1450");
    CHECK(local_asr::SourceUrl(paraformer.archive) ==
          "https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/"
          "sherpa-onnx-paraformer-zh-small-2024-03-09.tar.bz2");
    CHECK(paraformer.files.size() == 2);
    CHECK(std::string(paraformer.files[0].key) == "model" &&
          std::string(paraformer.files[0].path) == "model.int8.onnx");
    CHECK(std::string(paraformer.files[1].key) == "tokens" && std::string(paraformer.files[1].path) == "tokens.txt");
    CHECK(local_asr::NeedsVad(paraformer));
    CHECK(!local_asr::NeedsVad(*local_asr::FindModel("x-asr-zh-en-streaming")));
    CHECK(local_asr::NeedsVad(*local_asr::FindModel("sense-voice-small")));
    CHECK(local_asr::FindModel("missing") == nullptr);
    CHECK(IsLowerHex64(local_asr::RuntimeArchive().sha256));
    CHECK(IsLowerHex64(local_asr::VadModel().sha256));
    // sherpa-onnx-c-api.dll 必须最后载入：它的导入表要解析到前面已载入的 onnxruntime。
    CHECK(std::string(local_asr::RuntimeLibraries().back().name) == "sherpa-onnx-c-api.dll");
    for (const local_asr::RuntimeLibrary &library : local_asr::RuntimeLibraries())
    {
        CHECK(IsLowerHex64(library.sha256));
        CHECK(library.size > 0);
    }
}

struct DataDir
{
    explicit DataDir(const std::filesystem::path &path) : path(path)
    {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
        _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", path.c_str());
    }
    ~DataDir()
    {
        _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", L"");
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::filesystem::path path;
};

// 造一个指定大小的文件（内容全零）。运行库 DLL 有十几 MB，用 resize_file 不必真的写那么多字节。
void MakeFile(const std::filesystem::path &path, std::uintmax_t size)
{
    std::filesystem::create_directories(path.parent_path());
    {
        std::ofstream create(path, std::ios::binary | std::ios::trunc);
    }
    std::filesystem::resize_file(path, size);
}

// 按目录的磁盘布局摆出「装好了」的样子：文件名和大小对，内容是假的。
void FakeRuntime()
{
    for (const local_asr::RuntimeLibrary &library : local_asr::RuntimeLibraries())
        MakeFile(local_asr::RuntimeDirectory() / library.name, static_cast<std::uintmax_t>(library.size));
}

void FakeVad()
{
    MakeFile(local_asr::VadFile(), static_cast<std::uintmax_t>(local_asr::VadModel().size));
}

void FakeModel(const local_asr::ModelEntry &model)
{
    for (const local_asr::ModelFileEntry &file : model.files)
    {
        const std::filesystem::path path = local_asr::ModelDirectory(model) / file.path;
        if (std::string(file.key) == "tokenizer")
            std::filesystem::create_directories(path);
        else
            MakeFile(path, 16);
    }
}

void TestReadiness()
{
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    DataDir data(std::filesystem::path(temp) / L"msime-local-asr-test");
    CHECK(local_asr::Root() == data.path / "models" / "voice-asr");
    CHECK(local_asr::DefaultRoot() == local_asr::Root());
    CHECK(!local_asr::ReadinessError("").empty());
    CHECK(!local_asr::ReadinessError("sense-voice-small").empty());

    const local_asr::ModelEntry &streaming = *local_asr::FindModel("x-asr-zh-en-streaming");
    const local_asr::ModelEntry &sense = *local_asr::FindModel("sense-voice-small");
    const local_asr::ModelEntry &nano = *local_asr::FindModel("fun-asr-nano");

    // 只有 .installed 标记不算装好：判断依据是磁盘上的实际文件。
    std::filesystem::create_directories(local_asr::ModelDirectory(streaming));
    std::ofstream(local_asr::ModelDirectory(streaming) / local_asr::kInstalledMarker) << "x\n";
    std::filesystem::create_directories(local_asr::RuntimeDirectory());
    std::ofstream(local_asr::RuntimeDirectory() / local_asr::kInstalledMarker) << "x\n";
    CHECK(!local_asr::ModelFilesInstalled(streaming));
    CHECK(!local_asr::RuntimeInstalled());

    // 手动拷进去的文件（没有标记）能被认出来。
    std::filesystem::remove_all(local_asr::ModelDirectory(streaming));
    std::filesystem::remove_all(local_asr::RuntimeDirectory());
    FakeModel(streaming);
    CHECK(local_asr::ModelFilesInstalled(streaming));
    CHECK(!local_asr::ReadinessError(streaming.id).empty()); // 缺运行库
    FakeRuntime();
    CHECK(local_asr::RuntimeInstalled());
    CHECK(local_asr::ReadinessError(streaming.id).empty()); // 流式模型不需要 VAD
    CHECK(local_asr::ModelReady(streaming));

    FakeModel(sense);
    CHECK(!local_asr::ReadinessError(sense.id).empty()); // 整句模型缺 VAD
    FakeVad();
    CHECK(local_asr::VadInstalled());
    CHECK(local_asr::ReadinessError(sense.id).empty());

    // 目录项（Fun-ASR-Nano 的 tokenizer）存在即可；少一项就不算装好。
    FakeModel(nano);
    CHECK(local_asr::ModelFilesInstalled(nano));
    std::filesystem::remove_all(local_asr::ModelDirectory(nano) / "Qwen3-0.6B");
    CHECK(!local_asr::ModelFilesInstalled(nano));

    // 文件被删掉、被清空、大小不对，都立刻回到「未安装」。
    std::filesystem::remove(local_asr::ModelDirectory(sense) / "tokens.txt");
    CHECK(!local_asr::ModelFilesInstalled(sense));
    CHECK(!local_asr::ReadinessError(sense.id).empty());
    MakeFile(local_asr::ModelDirectory(sense) / "tokens.txt", 0);
    CHECK(!local_asr::ModelFilesInstalled(sense));
    MakeFile(local_asr::ModelDirectory(sense) / "tokens.txt", 16);
    CHECK(local_asr::ModelFilesInstalled(sense));
    MakeFile(local_asr::VadFile(), static_cast<std::uintmax_t>(local_asr::VadModel().size) - 1);
    CHECK(!local_asr::VadInstalled());
    FakeVad();
    MakeFile(local_asr::RuntimeDirectory() / "onnxruntime.dll", 4096);
    CHECK(!local_asr::RuntimeInstalled());
    FakeRuntime();
    CHECK(local_asr::ReadinessError(sense.id).empty());

    // 运行库的文件名和大小都对、内容不对：识别要报错，而不是载入来路不明的文件。
    const local_asr::RecognitionResult result =
        local_asr::Recognize(std::vector<float>(16000, 0.0f), sense.id, "zh-cn");
    CHECK(result.text.empty());
    CHECK(!result.error.empty());
}

// 模型目录可以换：覆盖之后所有路径和安装状态都跟着走，取消覆盖回到默认目录，原目录里的文件不动。
void TestRootOverride()
{
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    DataDir data(std::filesystem::path(temp) / L"msime-local-asr-root-test");
    const std::filesystem::path custom = data.path / L"自定义 模型目录";
    const local_asr::ModelEntry &paraformer = *local_asr::FindModel("paraformer-zh-small");

    FakeModel(paraformer);
    CHECK(local_asr::ModelFilesInstalled(paraformer));

    local_asr::SetRootOverride(custom);
    CHECK(local_asr::RootOverride() == custom);
    CHECK(local_asr::Root() == custom);
    CHECK(local_asr::DefaultRoot() == data.path / "models" / "voice-asr");
    CHECK(local_asr::RuntimeDirectory() == custom / "runtime");
    CHECK(local_asr::VadFile() == custom / "vad" / "silero_vad.onnx");
    CHECK(local_asr::ModelDirectory(paraformer) == custom / "paraformer-zh-small");
    // 新目录里没有这个模型：按未安装处理，默认目录里的那份原封不动。
    CHECK(!local_asr::ModelFilesInstalled(paraformer));
    CHECK(!local_asr::ReadinessError(paraformer.id).empty());
    CHECK(std::filesystem::exists(data.path / "models" / "voice-asr" / "paraformer-zh-small" / "model.int8.onnx"));
    FakeModel(paraformer);
    FakeRuntime();
    FakeVad();
    CHECK(local_asr::ModelReady(paraformer));

    // 相对路径在两个进程里会解析到不同的地方，不接受。
    local_asr::SetRootOverride(L"relative\\models");
    CHECK(local_asr::RootOverride().empty());
    CHECK(local_asr::Root() == local_asr::DefaultRoot());

    local_asr::SetRootOverride(custom);
    CHECK(local_asr::Root() == custom);
    local_asr::SetRootOverride({});
    CHECK(local_asr::Root() == local_asr::DefaultRoot());
    CHECK(local_asr::ModelFilesInstalled(paraformer));
    CHECK(!local_asr::ModelReady(paraformer)); // 默认目录里没有运行库和 VAD
}

// 流式会话：只有流式模型能开；没下载就不开；运行库载不进来时 Finish 报错而不是挂住或崩溃。
void TestStreamingSession()
{
    CHECK(local_asr::SupportsStreaming("x-asr-zh-en-streaming"));
    // 整句模型里解码快的几个做伪流式（逐句定稿 + 草稿），Fun-ASR-Nano 太慢不做。
    CHECK(local_asr::SupportsStreaming("x-asr-zh-en-offline"));
    CHECK(local_asr::SupportsStreaming("sense-voice-small"));
    CHECK(local_asr::SupportsStreaming("paraformer-zh-small"));
    CHECK(!local_asr::SupportsStreaming("fun-asr-nano"));
    CHECK(!local_asr::SupportsStreaming(""));

    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    DataDir data(std::filesystem::path(temp) / L"msime-local-asr-stream-test");
    {
        local_asr::StreamingSession session("x-asr-zh-en-streaming", "zh-cn", {});
        CHECK(!session.Start());
        CHECK(!session.LastError().empty());
    }
    {
        local_asr::StreamingSession session("sense-voice-small", "zh-cn", {});
        CHECK(!session.Start());
    }

    FakeModel(*local_asr::FindModel("x-asr-zh-en-streaming"));
    FakeRuntime(); // 文件名和大小对、内容不对：载入前的 SHA256 校验会拒绝
    bool partial = false;
    local_asr::StreamingSession session("x-asr-zh-en-streaming", "zh-cn",
                                        [&](const std::string &, const std::string &) { partial = true; });
    CHECK(session.Start());
    const std::vector<float> audio(1600, 0.1f);
    for (int i = 0; i < 5; ++i)
        session.PushFloatSamples(audio.data(), audio.size());
    CHECK(session.Finish().empty());
    CHECK(!session.LastError().empty());
    CHECK(!partial);
    // 取消已经结束的会话、再次 Finish 都不出事。
    session.Cancel();
    CHECK(session.Finish().empty());
}

void TestTidy()
{
    CHECK(local_asr::TidyTranscript("今天 是 星期三.") == "今天是星期三。");
    CHECK(local_asr::TidyTranscript("你好 ， 世界") == "你好，世界");
    CHECK(local_asr::TidyTranscript("hello world") == "hello world");
    CHECK(local_asr::TidyTranscript("it is monday.Today") == "it is monday. Today");
    CHECK(local_asr::TidyTranscript("用 A I 写代码") == "用 AI 写代码");
    CHECK(local_asr::TidyTranscript("  spaced  out  ") == "spaced out");
    CHECK(local_asr::TidyTranscript("").empty());
}

void TestVadSegmentStart()
{
    constexpr int rate = 16000;
    // 2 秒近乎静音，再 1 秒较响的音频：VAD 报的段首比真实起音晚 0.4 秒。
    std::vector<float> audio(rate * 3, 0.0005f);
    for (int i = rate * 2; i < rate * 3; ++i)
        audio[i] = 0.2f * std::sin(static_cast<float>(i) * 0.05f);
    const long long vad_start = rate * 2 + rate * 4 / 10;
    const long long begin = local_asr::VadSegmentStart(audio.data(), audio.size(), vad_start, 0);
    // 补回到起音之前（起音 2.0 秒，再留 0.3 秒）。
    CHECK(begin <= rate * 2);
    CHECK(begin >= rate * 2 - rate * 4 / 10);
    // 不越过上一段的段尾。
    CHECK(local_asr::VadSegmentStart(audio.data(), audio.size(), vad_start, rate * 2 + rate / 10) >=
          rate * 2 + rate / 10);
    // 段首之前全是静音时不往前补。
    std::vector<float> silent(rate * 3, 0.0005f);
    CHECK(local_asr::VadSegmentStart(silent.data(), silent.size(), rate * 2, 0) >= rate * 2 - rate * 3 / 10);
}

std::vector<float> ReadWav16(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    // 找 "data" 块。
    for (size_t i = 12; i + 8 <= bytes.size();)
    {
        const std::string id(bytes.data() + i, 4);
        const uint32_t size = *reinterpret_cast<const uint32_t *>(bytes.data() + i + 4);
        if (id == "data")
        {
            std::vector<float> samples;
            const size_t count = (std::min<size_t>)(size, bytes.size() - i - 8) / 2;
            for (size_t n = 0; n < count; ++n)
                samples.push_back(*reinterpret_cast<const int16_t *>(bytes.data() + i + 8 + n * 2) / 32768.0f);
            return samples;
        }
        i += 8 + size + (size & 1);
    }
    return {};
}

// 按 Unicode 字符算的 1 - 编辑距离 / 较长一方的长度。
double Similarity(const std::string &a, const std::string &b)
{
    const auto split = [](const std::string &text) {
        std::vector<std::string> characters;
        for (std::size_t i = 0; i < text.size();)
        {
            const auto lead = static_cast<unsigned char>(text[i]);
            const std::size_t width = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : 4;
            characters.push_back(text.substr(i, width));
            i += width;
        }
        return characters;
    };
    const std::vector<std::string> x = split(a), y = split(b);
    if (x.empty() && y.empty())
        return 1.0;
    std::vector<std::size_t> row(y.size() + 1);
    for (std::size_t j = 0; j <= y.size(); ++j)
        row[j] = j;
    for (std::size_t i = 1; i <= x.size(); ++i)
    {
        std::size_t diagonal = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= y.size(); ++j)
        {
            const std::size_t above = row[j];
            row[j] = (std::min)({row[j] + 1, row[j - 1] + 1, diagonal + (x[i - 1] == y[j - 1] ? 0 : 1)});
            diagonal = above;
        }
    }
    return 1.0 - static_cast<double>(row[y.size()]) / static_cast<double>((std::max)(x.size(), y.size()));
}

int TestRealModel()
{
    // 宽字符读取：路径可能含中文，窄 getenv 会按 ANSI 代码页丢字。
    const wchar_t *data = _wgetenv(L"MSIME_LOCAL_ASR_TEST_DATA_DIR");
    const char *model = std::getenv("MSIME_LOCAL_ASR_TEST_MODEL");
    const wchar_t *wav = _wgetenv(L"MSIME_LOCAL_ASR_TEST_WAV");
    if (!data || !model || !wav || !*data || !*model || !*wav)
        return 0;
    _wputenv_s(L"METASEQUOIA_IME_DATA_DIR", data);
    const std::vector<float> samples = ReadWav16(std::filesystem::path(wav));
    CHECK(!samples.empty());
    const auto started = GetTickCount64();
    const local_asr::RecognitionResult first = local_asr::Recognize(samples, model, "zh-cn");
    const auto loaded = GetTickCount64();
    const local_asr::RecognitionResult second = local_asr::Recognize(samples, model, "zh-cn");
    const auto finished = GetTickCount64();
    std::cout << "model " << model << ": error=\"" << first.error << "\" text=\"" << first.text << "\" (cold "
              << loaded - started << " ms, warm " << finished - loaded << " ms)\n";
    CHECK(first.error.empty());
    CHECK(!first.text.empty());
    CHECK(second.text == first.text);
    // 纯静音不出字，也不报错。
    const local_asr::RecognitionResult silence =
        local_asr::Recognize(std::vector<float>(16000 * 2, 0.0f), model, "zh-cn");
    CHECK(silence.error.empty());
    CHECK(silence.text.empty());

    if (local_asr::SupportsStreaming(model))
    {
        // 按录音的节奏 100 ms 一块送：识别中的文字要陆续出来，最终结果与整段识别一致（伪流式见下）。
        std::vector<std::string> partials;
        std::vector<std::string> finals;
        std::mutex partials_mutex;
        local_asr::StreamingSession session(model, "zh-cn", [&](const std::string &text, const std::string &finalized) {
            std::lock_guard<std::mutex> lock(partials_mutex);
            partials.push_back(text);
            finals.push_back(finalized);
            // 已定稿的前缀必须是「完整识别文字」的前缀：边说边打字的整句模型只打它，绝不能超出已识别内容。
            CHECK(text.rfind(finalized, 0) == 0);
        });
        CHECK(session.Start());
        const auto stream_started = GetTickCount64();
        constexpr std::size_t kChunk = 1600;
        for (std::size_t at = 0; at < samples.size(); at += kChunk)
        {
            session.PushFloatSamples(samples.data() + at, (std::min)(kChunk, samples.size() - at));
            Sleep(100);
        }
        const auto released = GetTickCount64();
        const std::string streamed = session.Finish();
        const auto done = GetTickCount64();
        std::lock_guard<std::mutex> lock(partials_mutex);
        std::cout << "streaming: " << partials.size() << " partial updates, final=\"" << streamed
                  << "\", finish after release " << done - released << " ms (recording " << released - stream_started
                  << " ms)\n";
        for (const std::string &text : partials)
            std::cout << "  partial: " << text << "\n";
        CHECK(session.LastError().empty());
        CHECK(partials.size() >= 2);
        if (local_asr::FindModel(model)->kind == local_asr::ModelKind::OnlineTransducer)
        {
            CHECK(streamed == first.text);
        }
        else
        {
            // 伪流式边录边断句，句首补偿只能参考到当时为止的录音，个别字可能与整段识别不同；整体应当一致。
            const double similarity = Similarity(streamed, first.text);
            std::cout << "streamed vs whole-clip similarity " << similarity << "\n";
            CHECK(similarity >= 0.9);
        }
    }
    return 1;
}
} // namespace

// 自定义模型类型推断（纯函数，不碰磁盘）。
void TestInferCustomModel()
{
    using local_asr::InferCustomModel;
    using local_asr::ModelKind;

    // transducer：encoder/decoder/joiner + tokens.txt；目录名含 streaming -> 流式。
    auto streaming = InferCustomModel("my-streaming-zipformer",
                                      {"encoder.int8.onnx", "decoder.onnx", "joiner.int8.onnx", "tokens.txt"});
    CHECK(streaming.recognized);
    CHECK(streaming.kind == ModelKind::OnlineTransducer);
    // 同一角色多个文件优先 int8。
    auto with_dup = InferCustomModel(
        "my-transducer", {"encoder.onnx", "encoder.int8.onnx", "decoder.onnx", "joiner.onnx", "tokens.txt"});
    CHECK(with_dup.recognized);
    CHECK(with_dup.kind == ModelKind::OfflineTransducer); // 不含 streaming -> 整句
    CHECK(with_dup.files[0].first == "encoder");
    CHECK(with_dup.files[0].second == "encoder.int8.onnx");

    // model + tokens：目录名含 paraformer/sense-voice 才认。
    auto para = InferCustomModel("some-paraformer-zh", {"model.int8.onnx", "tokens.txt"});
    CHECK(para.recognized);
    CHECK(para.kind == ModelKind::OfflineParaformer);
    CHECK(para.model_type == "paraformer");
    auto sense = InferCustomModel("sherpa-onnx-sense-voice-xyz", {"model.onnx", "tokens.txt"});
    CHECK(sense.recognized);
    CHECK(sense.kind == ModelKind::OfflineSenseVoice);
    auto sense2 = InferCustomModel("mySenseVoiceModel", {"model.int8.onnx", "tokens.txt"});
    CHECK(sense2.recognized && sense2.kind == ModelKind::OfflineSenseVoice);

    // 推断不出来：model + tokens 但目录名没有可识别关键词；没有 tokens；空。
    CHECK(!InferCustomModel("mystery-model", {"model.onnx", "tokens.txt"}).recognized);
    CHECK(!InferCustomModel("my-paraformer", {"model.int8.onnx"}).recognized); // 缺 tokens
    CHECK(!InferCustomModel("whatever", {"readme.txt"}).recognized);
    CHECK(!InferCustomModel("x", {}).recognized);
}

// 三种摆法、自定义模型发现、崩溃护栏（走磁盘，不载入运行库）。
void TestModelLayoutsAndCustom()
{
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    DataDir data(std::filesystem::path(temp) / L"msime-local-asr-layout-test");

    const local_asr::ModelEntry &sense = *local_asr::FindModel("sense-voice-small");
    const std::filesystem::path root = local_asr::Root();

    // 摆法二：解压出的压缩包原名目录（model.root）里放齐文件 -> 认成已安装，ModelDirectory 指向它。
    const std::filesystem::path archive_dir = root / sense.root;
    for (const local_asr::ModelFileEntry &file : sense.files)
        MakeFile(archive_dir / file.path, 16);
    CHECK(local_asr::ModelFilesInstalled(sense));
    CHECK(local_asr::ModelDirectory(sense) == archive_dir);

    // 摆法一优先：id 目录也放齐 -> ModelDirectory 回到 id 目录。
    for (const local_asr::ModelFileEntry &file : sense.files)
        MakeFile(root / sense.id / file.path, 16);
    CHECK(local_asr::ModelDirectory(sense) == root / sense.id);

    // 摆法三：没解压的压缩包放在模型目录里（大小对） -> 认出压缩包、但 ModelFilesInstalled 另算。
    const local_asr::ModelEntry &nano = *local_asr::FindModel("fun-asr-nano");
    MakeFile(root / nano.archive.name, static_cast<std::uintmax_t>(nano.archive.size));
    CHECK(!local_asr::InstalledModelArchiveFile(nano).empty());
    CHECK(!local_asr::ModelFilesInstalled(nano));

    // VAD 直接丢在模型目录根下也认。
    MakeFile(root / local_asr::VadModel().name, static_cast<std::uintmax_t>(local_asr::VadModel().size));
    CHECK(local_asr::VadInstalled());

    // 自定义模型：Root 下一个带 paraformer 文件集 + 目录名的子目录 -> 被发现、可 FindModel。
    MakeFile(root / "my-paraformer-voice" / "model.int8.onnx", 16);
    MakeFile(root / "my-paraformer-voice" / "tokens.txt", 16);
    MakeFile(root / "random-stuff" / "note.txt", 16); // 推断不出来的目录不列出
    std::vector<std::string> discovered;
    for (const local_asr::ModelEntry *entry : local_asr::DiscoverCustomModels())
        discovered.emplace_back(entry->id);
    CHECK(std::find(discovered.begin(), discovered.end(), "custom:my-paraformer-voice") != discovered.end());
    CHECK(std::find(discovered.begin(), discovered.end(), "custom:random-stuff") == discovered.end());
    // 内置模型的目录不会被当成自定义。
    CHECK(std::find(discovered.begin(), discovered.end(), std::string("custom:") + sense.id) == discovered.end());

    const local_asr::ModelEntry *custom = local_asr::FindModel("custom:my-paraformer-voice");
    CHECK(custom != nullptr);
    CHECK(custom->kind == local_asr::ModelKind::OfflineParaformer);
    CHECK(local_asr::ModelDirectory(*custom) == root / "my-paraformer-voice");
    CHECK(local_asr::ModelFilesInstalled(*custom));

    // 崩溃护栏：写下 .load-crashed 标记后，ReadinessError 拒绝自动加载这个自定义模型。
    FakeRuntime();
    FakeVad();
    CHECK(local_asr::ReadinessError("custom:my-paraformer-voice").empty()); // 没标记时就绪
    std::ofstream(local_asr::ModelDirectory(*custom) / ".load-crashed") << "x";
    CHECK(!local_asr::ReadinessError("custom:my-paraformer-voice").empty()); // 有标记时拒绝

    // 删掉文件就回到「未安装」：状态看磁盘，发现列表里也不再有它（崩溃标记连同目录一起没了）。
    std::filesystem::remove_all(root / "my-paraformer-voice");
    CHECK(!local_asr::ModelFilesInstalled(*custom)); // 指针仍有效（按目录名缓存），但磁盘上没文件了
    CHECK(!local_asr::ReadinessError("custom:my-paraformer-voice").empty());
    std::vector<std::string> after;
    for (const local_asr::ModelEntry *entry : local_asr::DiscoverCustomModels())
        after.emplace_back(entry->id);
    CHECK(std::find(after.begin(), after.end(), "custom:my-paraformer-voice") == after.end());
}

int main()
{
    SetConsoleOutputCP(CP_UTF8);
    try
    {
        TestCatalog();
        TestReadiness();
        TestRootOverride();
        TestStreamingSession();
        TestInferCustomModel();
        TestModelLayoutsAndCustom();
        TestTidy();
        TestVadSegmentStart();
        if (TestRealModel())
            std::cout << "real model recognition passed\n";
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << "\n";
        return 1;
    }
    std::cout << "local_asr tests passed\n";
    return 0;
}
