// 会议纪要服务编排内核（meeting/meeting_service_core）的单测：用替身（采集、时钟、管线、气泡、磁盘探针、
// process_recorded）驱动 Idle→Recording→Processing→Idle、4 小时上限、低磁盘自动结束、整理中再按、失败 / 无语音 /
// 成功的气泡与工作目录处置、启动时恢复被打断的会话与尝试上限、跳过听写静音的判定、纯文案。
// 不打开任何设备、不连网络；工作目录用临时目录。
#include "meeting/meeting_service_core.h"
#include "tests/includes/test_framework.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

using namespace MeetingMinutes;
using namespace MeetingMinutes::detail;
namespace fs = std::filesystem;

namespace
{
fs::path FreshRoot()
{
    static std::mt19937_64 rng{std::random_device{}()};
    const fs::path dir = fs::temp_directory_path() / ("mm_core_" + std::to_string(rng()));
    fs::create_directories(dir);
    return dir;
}

// ---- 替身 ----
class FakeCapture : public ICapture
{
  public:
    FakeCapture(bool open_ok, bool fallback) : open_ok_(open_ok), fallback_(fallback)
    {
    }
    bool Start(Callback callback) override
    {
        callback_ = std::move(callback);
        started_ = open_ok_;
        return open_ok_;
    }
    void Stop() override
    {
        stopped_ = true;
    }
    bool UsedDefaultFallback() const override
    {
        return fallback_;
    }
    void Emit(const std::vector<float> &samples)
    {
        if (callback_)
            callback_(samples.data(), samples.size());
    }
    bool started_ = false;
    bool stopped_ = false;

  private:
    bool open_ok_;
    bool fallback_;
    Callback callback_;
};

class FakePipeline : public IPipeline
{
  public:
    void PushMic(const float *, std::size_t count, std::chrono::steady_clock::time_point) override
    {
        mic_pushes_ += 1;
        mic_samples_ += count;
    }
    void PushSystem(const float *, std::size_t count, std::chrono::steady_clock::time_point) override
    {
        system_pushes_ += 1;
        system_samples_ += count;
    }
    Outcome Finish(ProgressCallback on_progress, TranscriptSavedCallback on_saved) override
    {
        if (on_progress)
            on_progress(Progress{Progress::Stage::Transcribing, 50});
        if (on_saved && !outcome_.transcript_path.empty())
            on_saved(outcome_.transcript_path);
        if (block_finish_)
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return released_; });
        }
        return outcome_;
    }
    void Cancel() override
    {
        cancelled_ = true;
    }
    void Release()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
        }
        cv_.notify_all();
    }

    Outcome outcome_;
    bool block_finish_ = false;
    std::atomic<int> mic_pushes_{0};
    std::atomic<int> system_pushes_{0};
    std::atomic<std::size_t> mic_samples_{0};
    std::atomic<std::size_t> system_samples_{0};
    std::atomic<bool> cancelled_{false};

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool released_ = false;
};

// 共享测试状态 + 构造 Hooks。
struct Harness
{
    fs::path root = FreshRoot();
    std::atomic<long long> steady_ms{0};
    std::atomic<long long> wall_unix{1767340000};
    std::atomic<long long> free_bytes{10LL * 1024 * 1024 * 1024}; // 10 GB
    StartPlan plan;
    bool plan_ok = true;

    std::vector<std::shared_ptr<FakeCapture>> captures;
    bool capture_opens = true;
    bool capture_fallback = false;

    std::shared_ptr<FakePipeline> pipeline;
    bool pipeline_block = false;
    Outcome pipeline_outcome;

    Outcome process_recorded_outcome;
    std::atomic<int> process_recorded_calls{0};

    std::vector<Bubble> bubbles;
    std::mutex bubble_mutex;
    std::vector<Phase> phases;
    std::mutex phase_mutex;

    Harness()
    {
        // 默认成功 Outcome。
        pipeline_outcome.ok = true;
        pipeline_outcome.transcript_path = (root / L"会议纪要_原文.txt").wstring();
        process_recorded_outcome.ok = true;
        process_recorded_outcome.transcript_path = (root / L"会议纪要_原文.txt").wstring();

        plan.ok = true;
        plan.captures = {{CaptureRole::Mic, "mic-dev"}, {CaptureRole::System, ""}};
        plan.summary_pending = false;
        plan.start_unix = 1767340000;
        plan.params = {{"capture_sources", "both"}};
    }

    Hooks MakeHooks()
    {
        Hooks h;
        h.steady_now = [this] {
            return std::chrono::steady_clock::time_point(std::chrono::milliseconds(steady_ms.load()));
        };
        h.wall_now_unix = [this] { return wall_unix.load(); };
        h.plan_start = [this] {
            StartPlan p = plan;
            p.ok = plan_ok;
            if (!plan_ok)
            {
                p.error = L"没有可用模型";
                p.offer_settings = true;
            }
            return p;
        };
        h.make_capture = [this](const CaptureSpec &) {
            auto c = std::make_shared<FakeCapture>(capture_opens, capture_fallback);
            captures.push_back(c);
            return std::unique_ptr<ICapture>(new Forward(c));
        };
        h.make_pipeline = [this](const fs::path &, const PipelineOptions &) {
            pipeline = std::make_shared<FakePipeline>();
            pipeline->block_finish_ = pipeline_block;
            pipeline->outcome_ = pipeline_outcome;
            return std::shared_ptr<IPipeline>(pipeline);
        };
        h.process_recorded = [this](const fs::path &, const PipelineOptions &, const std::atomic<bool> *) {
            process_recorded_calls += 1;
            return process_recorded_outcome;
        };
        h.show_bubble = [this](const Bubble &b) {
            std::lock_guard<std::mutex> lock(bubble_mutex);
            bubbles.push_back(b);
        };
        h.free_bytes = [this](const fs::path &) { return free_bytes.load(); };
        h.work_root = [this] { return root; };
        h.log = [](const std::wstring &) {};
        h.notify_phase = nullptr;
        h.spawn_monitor_thread = false; // 测试手动 TickMonitor
        h.synchronous_resume = true;
        h.join_worker_on_stop = true;
        return h;
    }

    // make_capture 要返回 unique_ptr<ICapture>，但测试要留住 shared_ptr 以便 Emit / 断言：用一个转发壳。
    class Forward : public ICapture
    {
      public:
        explicit Forward(std::shared_ptr<FakeCapture> inner) : inner_(std::move(inner))
        {
        }
        bool Start(Callback cb) override
        {
            return inner_->Start(std::move(cb));
        }
        void Stop() override
        {
            inner_->Stop();
        }
        bool UsedDefaultFallback() const override
        {
            return inner_->UsedDefaultFallback();
        }

      private:
        std::shared_ptr<FakeCapture> inner_;
    };

    void Advance(long long ms)
    {
        steady_ms += ms;
    }

    std::size_t BubbleCount()
    {
        std::lock_guard<std::mutex> lock(bubble_mutex);
        return bubbles.size();
    }
    Bubble LastBubble()
    {
        std::lock_guard<std::mutex> lock(bubble_mutex);
        return bubbles.back();
    }
};

bool Contains(const std::wstring &haystack, const std::wstring &needle)
{
    return haystack.find(needle) != std::wstring::npos;
}
} // namespace

// ---- 纯文案 ----
TEST_CASE(core_text_helpers)
{
    REQUIRE_EQ(FormatElapsed(0), std::wstring(L"00:00"));
    REQUIRE_EQ(FormatElapsed(65), std::wstring(L"01:05"));
    REQUIRE_EQ(FormatElapsed(3725), std::wstring(L"62:05"));

    REQUIRE_EQ(TrayItemText(Phase::Idle, 0), std::wstring(L"开始会议纪要"));
    REQUIRE(Contains(TrayItemText(Phase::Recording, 65), L"结束会议纪要"));
    REQUIRE(Contains(TrayItemText(Phase::Recording, 65), L"01:05"));
    REQUIRE_EQ(TrayItemText(Phase::Processing, 0), std::wstring(L"正在整理会议纪要…"));

    REQUIRE(Contains(ProgressStageText(Progress{Progress::Stage::Transcribing, 63}), L"63%"));
    REQUIRE(Contains(ProgressStageText(Progress{Progress::Stage::Diarizing, 0}), L"说话人"));
    REQUIRE(Contains(ProgressStageText(Progress{Progress::Stage::Summarizing, 0}), L"AI 总结"));
}

TEST_CASE(core_mute_skip_predicate)
{
    REQUIRE(IsDictationMuteSkipped(Phase::Idle) == false);
    REQUIRE(IsDictationMuteSkipped(Phase::Recording) == true);
    REQUIRE(IsDictationMuteSkipped(Phase::Processing) == true);
}

// ---- 状态机：Idle → Recording → Processing → Idle（成功）----
TEST_CASE(core_full_cycle_success)
{
    Harness h;
    ServiceCore core(h.MakeHooks());
    std::vector<Phase> seen;
    std::mutex m;
    core.SetPhaseListener([&](Phase p) {
        std::lock_guard<std::mutex> lock(m);
        seen.push_back(p);
    });
    core.Start();
    REQUIRE(core.CurrentPhase() == Phase::Idle);

    core.Toggle(); // Idle → Recording
    REQUIRE(core.CurrentPhase() == Phase::Recording);
    REQUIRE_EQ(h.captures.size(), static_cast<std::size_t>(2));
    REQUIRE(h.captures[0]->started_);

    // 采集回调把数据交给管线。
    h.captures[0]->Emit(std::vector<float>(160, 0.1f));
    REQUIRE(h.pipeline->mic_pushes_.load() >= 1);

    core.Toggle(); // Recording → Processing
    REQUIRE(core.CurrentPhase() == Phase::Processing);
    core.JoinForTest(); // 等整理线程完成
    REQUIRE(core.CurrentPhase() == Phase::Idle);
    REQUIRE(h.captures[0]->stopped_);

    // 成功气泡：会议原文已保存到 …，链接指向原文文件。
    REQUIRE(h.BubbleCount() >= 1);
    const Bubble last = h.LastBubble();
    REQUIRE(Contains(last.text, L"会议原文已保存"));
    REQUIRE(Contains(last.link_target, L"原文"));

    // 成功后工作目录被删（root 下不应留下时间戳子目录）。
    int subdirs = 0;
    for (const auto &e : fs::directory_iterator(h.root))
        if (e.is_directory())
            subdirs += 1;
    REQUIRE_EQ(subdirs, 0);
}

// ---- 开始失败：没有可用模型 → 气泡 + 打开设置，状态不变 ----
TEST_CASE(core_start_no_model)
{
    Harness h;
    h.plan_ok = false;
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    REQUIRE(core.CurrentPhase() == Phase::Idle);
    REQUIRE(h.BubbleCount() == 1);
    REQUIRE(Contains(h.LastBubble().link_target, L"settings:--meeting-minutes"));
}

// ---- 采集打不开：不开始 ----
TEST_CASE(core_capture_fails)
{
    Harness h;
    h.capture_opens = false;
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    REQUIRE(core.CurrentPhase() == Phase::Idle);
    REQUIRE(Contains(h.LastBubble().text, L"无法打开录音设备"));
}

// ---- 开始时磁盘不足 1 GB：提醒但照常开始 ----
TEST_CASE(core_low_disk_warn_on_start)
{
    Harness h;
    h.free_bytes = 512LL * 1024 * 1024; // 512 MB < 1 GB
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    REQUIRE(core.CurrentPhase() == Phase::Recording);
    REQUIRE(Contains(h.LastBubble().text, L"磁盘剩余空间不足"));
}

// ---- 4 小时上限：TickMonitor 自动结束 ----
TEST_CASE(core_four_hour_cap)
{
    Harness h;
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    REQUIRE(core.CurrentPhase() == Phase::Recording);
    h.Advance(3 * 60 * 60 * 1000); // 3 小时：不触发
    core.TickMonitor();
    REQUIRE(core.CurrentPhase() == Phase::Recording);
    h.Advance(2 * 60 * 60 * 1000); // 共 5 小时：触发
    core.TickMonitor();
    REQUIRE(core.CurrentPhase() == Phase::Processing);
    core.JoinForTest();
    REQUIRE(core.CurrentPhase() == Phase::Idle);
}

// ---- 录制中磁盘降到 200 MB 以下：自动结束 ----
TEST_CASE(core_low_disk_auto_stop)
{
    Harness h;
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    core.TickMonitor();
    REQUIRE(core.CurrentPhase() == Phase::Recording);
    h.free_bytes = 100LL * 1024 * 1024; // 100 MB < 200 MB
    core.TickMonitor();
    REQUIRE(core.CurrentPhase() == Phase::Processing);
    core.JoinForTest();
    REQUIRE(core.CurrentPhase() == Phase::Idle);
}

// ---- 整理中再按一次：不改变状态，弹进度气泡 ----
TEST_CASE(core_toggle_during_processing)
{
    Harness h;
    h.pipeline_block = true; // Finish 阻塞到 Release
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle(); // Recording
    core.Toggle(); // Processing（worker 卡在 Finish）
    REQUIRE(core.CurrentPhase() == Phase::Processing);
    const std::size_t before = h.BubbleCount();
    core.Toggle(); // 整理中再按
    REQUIRE(core.CurrentPhase() == Phase::Processing);
    REQUIRE(h.BubbleCount() == before + 1);
    REQUIRE(Contains(h.LastBubble().text, L"正在"));
    h.pipeline->Release();
    core.JoinForTest();
    REQUIRE(core.CurrentPhase() == Phase::Idle);
}

// ---- 没识别到文字：气泡「没有识别到说话内容」，删工作目录 ----
TEST_CASE(core_no_speech)
{
    Harness h;
    h.pipeline_outcome = Outcome{};
    h.pipeline_outcome.no_speech = true;
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    core.Toggle();
    core.JoinForTest();
    REQUIRE(Contains(h.LastBubble().text, L"没有识别到说话内容"));
    int subdirs = 0;
    for (const auto &e : fs::directory_iterator(h.root))
        if (e.is_directory())
            subdirs += 1;
    REQUIRE_EQ(subdirs, 0);
}

// ---- 整理失败：气泡带工作目录链接，目录保留并标记 failed ----
TEST_CASE(core_processing_failed)
{
    Harness h;
    h.pipeline_outcome = Outcome{};
    h.pipeline_outcome.ok = false;
    h.pipeline_outcome.error = L"识别运行库载入失败";
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    core.Toggle();
    core.JoinForTest();
    REQUIRE(Contains(h.LastBubble().text, L"整理失败"));

    // 工作目录保留，state.json 标记 failed。
    fs::path work;
    for (const auto &e : fs::directory_iterator(h.root))
        if (e.is_directory())
            work = e.path();
    REQUIRE(!work.empty());
    const auto state = MeetingSession::Load(work);
    REQUIRE(state.has_value());
    REQUIRE(state->phase == MeetingSession::Phase::Failed);
}

// ---- AI 总结开启：原文写完先出中间气泡，再出最终气泡 ----
TEST_CASE(core_summary_interim_bubble)
{
    Harness h;
    h.plan.summary_pending = true;
    h.pipeline_outcome = Outcome{};
    h.pipeline_outcome.ok = true;
    h.pipeline_outcome.transcript_path = (h.root / L"原文.txt").wstring();
    h.pipeline_outcome.summary_path = (h.root / L"总结.txt").wstring();
    ServiceCore core(h.MakeHooks());
    core.Start();
    core.Toggle();
    core.Toggle();
    core.JoinForTest();
    // 至少两条气泡：中间「正在生成 AI 总结…」+ 最终「AI 总结已保存…」。
    REQUIRE(h.BubbleCount() >= 2);
    REQUIRE(Contains(h.LastBubble().text, L"AI 总结已保存"));
    REQUIRE(Contains(h.LastBubble().link_target, L"总结"));
}

// ---- 启动恢复：被打断的会话自动整理；尝试次数达上限不再重试 ----
TEST_CASE(core_resume_interrupted)
{
    Harness h;
    // attempts=0 的被打断会话：应自动整理并（成功后）删目录。
    const fs::path d1 = h.root / L"20260102_090000";
    fs::create_directories(d1);
    {
        MeetingSession::State s;
        s.phase = MeetingSession::Phase::Recording;
        s.attempts = 0;
        s.start_unix = h.wall_unix.load();
        MeetingSession::Save(d1, s);
    }
    // attempts 已达上限：不再自动整理（目录保留，因未过期）。
    const fs::path d2 = h.root / L"20260102_100000";
    fs::create_directories(d2);
    {
        MeetingSession::State s;
        s.phase = MeetingSession::Phase::Processing;
        s.attempts = MeetingSession::kMaxAutoAttempts;
        s.start_unix = h.wall_unix.load();
        MeetingSession::Save(d2, s);
    }

    ServiceCore core(h.MakeHooks()); // synchronous_resume = true
    core.Start();

    REQUIRE_EQ(h.process_recorded_calls.load(), 1); // 只整理了 d1
    REQUIRE(!fs::exists(d1));                       // 成功 → 删除
    REQUIRE(fs::exists(d2));                        // 达上限 → 保留
}

// ---- 启动清理：失败且已过 7 天的工作目录删除 ----
TEST_CASE(core_cleanup_expired)
{
    Harness h;
    const long long now = h.wall_unix.load();
    const fs::path old = h.root / L"20250101_090000";
    fs::create_directories(old);
    {
        MeetingSession::State s;
        s.phase = MeetingSession::Phase::Failed;
        s.attempts = MeetingSession::kMaxAutoAttempts;
        s.start_unix = now - 8LL * 24 * 60 * 60; // 8 天前
        MeetingSession::Save(old, s);
    }
    const fs::path recent = h.root / L"20260102_090000";
    fs::create_directories(recent);
    {
        MeetingSession::State s;
        s.phase = MeetingSession::Phase::Failed;
        s.attempts = MeetingSession::kMaxAutoAttempts;
        s.start_unix = now - 1LL * 24 * 60 * 60; // 1 天前
        MeetingSession::Save(recent, s);
    }

    ServiceCore core(h.MakeHooks());
    core.Start();
    REQUIRE(!fs::exists(old));   // 过期 → 删
    REQUIRE(fs::exists(recent)); // 未过期 → 留
}

// ---- 已录时长 ----
TEST_CASE(core_elapsed_seconds)
{
    Harness h;
    ServiceCore core(h.MakeHooks());
    core.Start();
    REQUIRE_EQ(core.RecordingElapsedSeconds(), 0);
    core.Toggle();
    h.Advance(65000); // 65 秒
    REQUIRE_EQ(core.RecordingElapsedSeconds(), 65);
    core.Toggle();
    core.JoinForTest();
    REQUIRE_EQ(core.RecordingElapsedSeconds(), 0); // 非录制回 0
}
