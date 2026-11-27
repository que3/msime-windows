#pragma once

// 本地（离线）语音识别：经 sherpa-onnx 的 C API 在本机识别，不联网。实现移植自 ../msime 的
// shared/voice/LocalAsr.cpp（没有热词）。流式模型录音时边收边解码，识别中的文字经 StreamingSession
// 的回调实时送出；整句模型录完才整段识别。
//
// 运行库不链接：第一次识别时从模型目录（local_asr::Root()，默认 <DataDir>/models/voice-asr）的 runtime/
// 用 LoadLibraryEx 载入，载入前
// 按 local_asr_catalog.h 钉死的大小与 SHA256 逐个校验，校验期间以拒绝写入/删除的共享方式占住文件，
// 校验与载入之间换不掉。数据目录对用户可写，而 Server 带 uiAccess，不能载入来路不明的 DLL。
// 运行库一旦载入就不再卸载（缓存的识别器指向它，onnxruntime 也不支持卸载）：用户之后把模型目录换到
// 别处，进程里用的仍是已经载入的那一份。
//
// 模型载入后留给下一次听写复用，闲置几分钟后由后台线程释放；同一时刻只驻留一个模型。缓存按模型所在
// 位置区分，换了模型目录之后不会继续用从旧目录载入的模型。

#include "streaming_asr.h"

#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace local_asr
{

struct RecognitionResult
{
    std::string text;
    std::string error; // 非空表示失败，是给用户与诊断日志看的中文原因
};

// 不载入任何东西，只看磁盘：所选模型及其依赖是否都已下载。返回空串表示就绪。
std::string ReadinessError(const std::string &model_id);

// 所选模型能否边录边出字。流式模型逐字出；SenseVoice、中英整句与 Paraformer 是伪流式：VAD 断出一句就
// 识别定稿一句，正在说的这句每半秒重算一次草稿。Fun-ASR-Nano 解码太慢，反复重算会拖住整机，仍录完再识别。
// 只看目录，不载入。
bool SupportsStreaming(const std::string &model_id);

// 是否真正的流式模型（逐字出、可逐字上屏）。只有 OnlineTransducer 为真；SenseVoice / Paraformer /
// 中英整句这些是 VAD 伪流式（整句模型），草稿会大改，边说边打字只打它们「已定稿」的句子。
// 只看目录，不载入。
bool IsTrueStreaming(const std::string &model_id);

// 边录边出字的一次听写（SupportsStreaming 的模型）。Start 立即返回：运行库与模型在工作线程上载入，
// 载入期间送来的音频先排队，载入后补上，所以冷启动只会让第一段文字晚一点出来，不会丢音频。
// 识别中的文字（已整理过）每变一次就在工作线程上回调一次。
class StreamingSession : public StreamingAsr
{
  public:
    // full 是「已定稿的句子 + 正在说的这句草稿」（提示条、逐字上屏用的），finalized 只是「已经定稿、不会
    // 再改的前缀」（边说边打字的整句模型只打这一段，正在说的草稿不打）。真正的流式模型逐字出，full 与
    // finalized 的差别只是最后还没断句的那点尾巴。
    using PartialCallback = std::function<void(const std::string &full, const std::string &finalized)>;

    // language 取 voice_input.language，只有 SenseVoice 用得上。
    StreamingSession(std::string model_id, std::string language, PartialCallback on_partial);
    ~StreamingSession() override;

    StreamingSession(const StreamingSession &) = delete;
    StreamingSession &operator=(const StreamingSession &) = delete;

    bool Start() override;
    void PushFloatSamples(const float *samples, std::size_t count) override;
    std::string Finish() override;
    std::string LastError() const override;
    void Cancel() override;

  private:
    void Run();
    // 取走排队的音频；返回 false 表示已取消。finishing 为真表示这是最后一批。
    bool Take(std::vector<float> &chunk, bool &finishing);
    bool HasPending() const;
    void Publish(const std::string &full, const std::string &finalized, std::string &shown);
    void Stop(bool cancel);

    std::string model_id_;
    std::string language_;
    PartialCallback on_partial_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<float> pending_;
    bool finishing_ = false;
    bool canceled_ = false;
    std::thread worker_;
    std::string result_;
    std::string error_;
};

// 识别一整段录音：单声道 16 kHz float PCM。language 取 voice_input.language（zh-cn | en | auto）。
// 阻塞，须在工作线程调用。
RecognitionResult Recognize(const std::vector<float> &samples, const std::string &model_id,
                            const std::string &language);

// ---- 长录音转写（会议纪要用）----
//
// 不占用听写的单模型缓存：一场会议独占一份识别器（Load 建、析构释放），两路音频共用同一份模型权重。
// 所有模型类型统一成「VAD 断句 → 一句一解码」：整句模型直接解；流式 Transducer 也按句喂给一个新的在线
// 流、InputFinished 后取结果，这样两类模型的时间戳口径一致（时间戳按样本数算，相对这一路音频的起点）。
// 逐句解码，已解码的音频不留，内存不随时长增长。

struct TimedSegment
{
    double start_s = 0;
    double end_s = 0;
    std::string text;
};

class LongFormModel
{
  public:
    struct Options
    {
        std::filesystem::path root;    // 模型文件所在根目录
        std::filesystem::path runtime; // 运行库所在根目录（含 runtime/；可能回退到语音输入目录）
        std::filesystem::path vad;     // silero_vad.onnx 的完整路径（整句模型要）
        std::string model_id;
        std::string language; // 同 voice_input.language
        int threads = 0;      // 0 = 默认（硬件并发的一半，夹到 1..4）
    };

    // 载入失败时返回 nullptr 并把中文原因写进 error。运行库载入一次即不卸载（和听写共用）。
    static std::shared_ptr<LongFormModel> Load(const Options &options, std::string &error);

    ~LongFormModel();
    LongFormModel(const LongFormModel &) = delete;
    LongFormModel &operator=(const LongFormModel &) = delete;

    // 实现细节（LoadedRecognizer）对外不可见。
    struct Impl;
    explicit LongFormModel(std::unique_ptr<Impl> impl);
    Impl *impl() const
    {
        return impl_.get();
    }

  private:
    std::unique_ptr<Impl> impl_;
};

// 一路音频的转写流：自带 VAD 状态，按到达顺序喂单声道 16 kHz float，随时取走已经定稿的句子。
class LongFormStream
{
  public:
    explicit LongFormStream(std::shared_ptr<LongFormModel> model);
    ~LongFormStream();
    LongFormStream(const LongFormStream &) = delete;
    LongFormStream &operator=(const LongFormStream &) = delete;

    // 阻塞解码，在调用线程上。断出的句子追加进 finished。
    void Push(const float *samples, std::size_t count, std::vector<TimedSegment> &finished);
    // 收尾：把最后不足一句的尾巴也断出来。
    void Finish(std::vector<TimedSegment> &finished);
    // 重新解码任意一小段（说话人边界切分用）。返回整理后的文字。
    std::string DecodeRange(const float *samples, std::size_t count);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- 说话人区分（会议纪要用；运行库绑定在 local_asr.cpp）----

struct DiarizationSegment
{
    double start_s = 0;
    double end_s = 0;
    int speaker = 0; // sherpa 的聚类号
};

struct DiarizationParams
{
    float threshold = 0.8f;
    float min_duration_on = 0.3f;
    float min_duration_off = 0.5f;
    int num_threads = 0; // 0 = 默认（min(8, 逻辑核/2)，至少 1）
};

// 运行库是否导出了说话人区分需要的函数（钉死的 1.13.8 都有；绑不到就让说话人区分不可用，不影响识别）。
bool DiarizationAvailable();

// 对一路音频做离线说话人区分。失败返回空表并把原因写进 error。progress(processed, total) 返回 false
// 表示希望中止（能否真正中止取决于运行库，见实现注释）。samples 是单声道 16 kHz float。
std::vector<DiarizationSegment> Diarize(const std::filesystem::path &runtime_dir,
                                        const std::filesystem::path &segmentation_model,
                                        const std::filesystem::path &embedding_model, const std::vector<float> &samples,
                                        const DiarizationParams &params, std::string &error,
                                        const std::function<bool(int processed, int total)> &progress = {});

// 去掉 sherpa 输出里多余的空格、把中文后的半角句末标点换成全角。纯函数，供测试。
std::string TidyTranscript(const std::string &text);

// VAD 段首往前补回起音的位置（见 local_asr.cpp）。纯函数，供测试。
long long VadSegmentStart(const float *audio, std::size_t count, long long vad_start, long long earliest);

} // namespace local_asr
