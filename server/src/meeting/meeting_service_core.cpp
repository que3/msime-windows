// 会议纪要服务编排内核（SPEC3 §6.1、§3.1）。见头文件说明。碰设备 / 网络 / Windows 的东西全走 Hooks，
// 本文件只有状态机与文件处置逻辑，可脱离设备单测。
#include "meeting/meeting_service_core.h"

#include <array>
#include <cstdio>
#include <ctime>
#include <cwchar>
#include <system_error>

namespace MeetingMinutes
{
namespace detail
{
namespace
{
namespace fs = std::filesystem;

// unix 秒 → 本地时间文本 "yyyy-MM-dd HH:mm:ss"。
std::string FormatIso(long long unix_seconds)
{
    std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm local{};
    localtime_s(&local, &t);
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d %02d:%02d:%02d", local.tm_year + 1900, local.tm_mon + 1,
                  local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
    return buffer;
}

// unix 秒 → 工作目录名 "yyyyMMdd_HHmmss"。
std::wstring WorkDirName(long long unix_seconds)
{
    std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm local{};
    localtime_s(&local, &t);
    wchar_t buffer[32];
    std::swprintf(buffer, 32, L"%04d%02d%02d_%02d%02d%02d", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min, local.tm_sec);
    return buffer;
}

void RemoveWorkDir(const fs::path &dir)
{
    std::error_code ec;
    fs::remove_all(dir, ec);
}

} // namespace

std::wstring FormatElapsed(int seconds)
{
    if (seconds < 0)
        seconds = 0;
    const int minutes = seconds / 60;
    const int secs = seconds % 60;
    wchar_t buffer[16];
    std::swprintf(buffer, 16, L"%02d:%02d", minutes, secs);
    return buffer;
}

std::wstring TrayItemText(Phase phase, int elapsed_seconds)
{
    switch (phase)
    {
    case Phase::Idle:
        return L"开始会议纪要";
    case Phase::Recording:
        return L"结束会议纪要（已录 " + FormatElapsed(elapsed_seconds) + L"）";
    case Phase::Processing:
        return L"正在整理会议纪要…";
    }
    return L"开始会议纪要";
}

std::wstring ProgressStageText(const Progress &progress)
{
    switch (progress.stage)
    {
    case Progress::Stage::Transcribing: {
        wchar_t buffer[32];
        std::swprintf(buffer, 32, L"正在识别 %d%%", progress.percent);
        return buffer;
    }
    case Progress::Stage::Diarizing:
        return L"正在区分说话人";
    case Progress::Stage::Writing:
        return L"正在整理原文";
    case Progress::Stage::Summarizing:
        return L"正在生成 AI 总结";
    }
    return L"正在整理会议纪要";
}

ServiceCore::ServiceCore(Hooks hooks) : hooks_(std::move(hooks))
{
}

ServiceCore::~ServiceCore()
{
    // 保险：join 还在的线程（生产单例被 leak 掉、不走析构；这里只覆盖测试对象）。
    if (monitor_.joinable())
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            monitor_stop_ = true;
        }
        monitor_cv_.notify_all();
        monitor_.join();
    }
    if (worker_.joinable())
        worker_.join();
    if (resume_.joinable())
        resume_.join();
}

void ServiceCore::Log(const std::wstring &line) const
{
    if (hooks_.log)
        hooks_.log(line);
}

void ServiceCore::SetPhase(Phase phase)
{
    phase_.store(phase, std::memory_order_relaxed);
    std::function<void(Phase)> listener;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        listener = listener_;
    }
    if (listener)
        listener(phase);
    if (hooks_.notify_phase)
        hooks_.notify_phase(phase);
}

void ServiceCore::Start()
{
    if (running_.exchange(true))
        return;
    shutting_down_.store(false);
    if (hooks_.synchronous_resume)
    {
        ResumeAndCleanup();
    }
    else
    {
        resume_ = std::thread([this] { ResumeAndCleanup(); });
    }
}

void ServiceCore::Stop()
{
    if (!running_.exchange(false))
        return;
    shutting_down_.store(true);

    Phase ph = Phase::Idle;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        monitor_stop_ = true;
        ++monitor_gen_;
        ph = phase_.load(std::memory_order_relaxed);
        if (ph == Phase::Recording)
        {
            // 停采集、落盘收尾（丢掉管线会 flush 两路 wav），工作目录保持 recording 状态供下次恢复。
            StopCaptures();
            pipeline_.reset();
            phase_.store(Phase::Idle, std::memory_order_relaxed);
        }
        else if (ph == Phase::Processing)
        {
            // 说话人区分无法中途取消：请求取消（转写循环会停），整理线程 detach，不阻塞退出。
            cancel_.store(true);
            if (pipeline_)
                pipeline_->Cancel();
        }
    }
    monitor_cv_.notify_all();
    if (monitor_.joinable())
        monitor_.detach();

    if (ph == Phase::Processing && !hooks_.join_worker_on_stop)
    {
        if (worker_.joinable())
            worker_.detach();
    }
    else if (worker_.joinable())
    {
        worker_.join();
    }

    if (resume_.joinable())
    {
        if (hooks_.join_worker_on_stop)
            resume_.join();
        else
            resume_.detach();
    }
}

void ServiceCore::Toggle()
{
    if (!running_.load())
        return;

    std::unique_lock<std::mutex> lock(mutex_);
    const Phase phase = phase_.load(std::memory_order_relaxed);
    if (phase == Phase::Idle)
    {
        lock.unlock();
        BeginRecording();
    }
    else if (phase == Phase::Recording)
    {
        lock.unlock();
        StopAndProcess(false);
    }
    else // Processing：不改变状态，只提示当前进度。
    {
        lock.unlock();
        std::wstring progress = ProgressText();
        Bubble bubble;
        bubble.text = progress.empty() ? L"正在整理会议纪要，请稍候…" : progress + L"，请稍候…";
        bubble.duration_ms = 3000;
        if (hooks_.show_bubble)
            hooks_.show_bubble(bubble);
    }
}

void ServiceCore::BeginRecording()
{
    StartPlan plan = hooks_.plan_start ? hooks_.plan_start() : StartPlan{};
    if (!plan.ok)
    {
        Bubble bubble;
        bubble.text = plan.error.empty() ? L"无法开始会议纪要" : plan.error;
        if (plan.offer_settings)
        {
            bubble.link_text = L"打开设置";
            bubble.link_target = L"settings:--meeting-minutes";
        }
        if (hooks_.show_bubble)
            hooks_.show_bubble(bubble);
        Log(L"meeting: start aborted: " + bubble.text);
        return;
    }

    const long long start_unix =
        plan.start_unix != 0 ? plan.start_unix : (hooks_.wall_now_unix ? hooks_.wall_now_unix() : 0);
    const fs::path root = hooks_.work_root ? hooks_.work_root() : fs::path();
    const std::wstring dir_name = plan.work_dir_name.empty() ? WorkDirName(start_unix) : plan.work_dir_name;
    const fs::path work_dir = root / dir_name;
    std::error_code ec;
    fs::create_directories(work_dir, ec);
    if (ec)
    {
        Bubble bubble;
        bubble.text = L"无法创建会议纪要的工作目录，请检查磁盘";
        if (hooks_.show_bubble)
            hooks_.show_bubble(bubble);
        Log(L"meeting: cannot create work dir");
        return;
    }

    // 磁盘空间（SPEC3 §3.1 第 3 条）：开始时不足 1 GB 只提醒，照常开始。
    if (hooks_.free_bytes)
    {
        const long long free = hooks_.free_bytes(work_dir);
        if (free >= 0 && free < kLowDiskWarnBytes)
        {
            Bubble bubble;
            bubble.text = L"磁盘剩余空间不足 1 GB，会议纪要仍会开始，请留意剩余空间";
            bubble.duration_ms = 5000;
            if (hooks_.show_bubble)
                hooks_.show_bubble(bubble);
        }
    }

    plan.options.start_time = static_cast<std::time_t>(start_unix);
    std::shared_ptr<IPipeline> pipeline = hooks_.make_pipeline(work_dir, plan.options);
    if (!pipeline)
    {
        RemoveWorkDir(work_dir);
        Bubble bubble;
        bubble.text = L"无法初始化会议纪要，请稍后再试";
        if (hooks_.show_bubble)
            hooks_.show_bubble(bubble);
        Log(L"meeting: pipeline creation failed");
        return;
    }

    // 开采集。两路都要时某一路打不开，另一路照常录，结束气泡里不单独说明（原文头已记录）；一路都打不开则不开始。
    std::vector<std::unique_ptr<ICapture>> captures;
    bool any_open = false;
    bool mic_fallback = false;
    for (const CaptureSpec &spec : plan.captures)
    {
        std::unique_ptr<ICapture> capture = hooks_.make_capture(spec);
        if (!capture)
            continue;
        const CaptureRole role = spec.role;
        std::shared_ptr<IPipeline> pipe = pipeline; // 回调里持有，保证采集回调期间管线存活
        auto now = hooks_.steady_now;
        ICapture::Callback callback = [pipe, role, now](const float *samples, std::size_t count) {
            const auto arrived = now ? now() : std::chrono::steady_clock::now();
            if (role == CaptureRole::Mic)
                pipe->PushMic(samples, count, arrived);
            else
                pipe->PushSystem(samples, count, arrived);
        };
        if (!capture->Start(std::move(callback)))
            continue;
        if (role == CaptureRole::Mic && capture->UsedDefaultFallback())
            mic_fallback = true;
        any_open = true;
        captures.push_back(std::move(capture));
    }

    if (!any_open)
    {
        pipeline.reset();
        RemoveWorkDir(work_dir);
        Bubble bubble;
        bubble.text = L"无法打开录音设备，会议纪要未开始";
        if (hooks_.show_bubble)
            hooks_.show_bubble(bubble);
        Log(L"meeting: no capture opened");
        return;
    }

    // 写 state.json（recording）。
    MeetingSession::State state;
    state.start_time_iso = plan.start_time_iso.empty() ? FormatIso(start_unix) : plan.start_time_iso;
    state.start_unix = start_unix;
    state.phase = MeetingSession::Phase::Recording;
    state.attempts = 0;
    state.params = plan.params;
    MeetingSession::Save(work_dir, state);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        captures_ = std::move(captures);
        pipeline_ = std::move(pipeline);
        work_dir_ = work_dir;
        options_ = plan.options;
        summary_pending_ = plan.summary_pending;
        session_state_ = state;
        record_start_ = hooks_.steady_now ? hooks_.steady_now() : std::chrono::steady_clock::now();
        monitor_stop_ = false;
        ++monitor_gen_;
        const int gen = monitor_gen_;
        if (hooks_.spawn_monitor_thread)
        {
            if (monitor_.joinable())
                monitor_.detach();
            monitor_ = std::thread([this, gen] {
                MonitorLoop();
                (void)gen;
            });
        }
    }

    SetPhase(Phase::Recording);
    Log(mic_fallback ? L"meeting: recording started (mic fell back to default device)" : L"meeting: recording started");
}

void ServiceCore::StopCaptures()
{
    // mutex_ 已持有或在 Stop 内调用。停每一路采集（等回调结束），再清空。
    for (auto &capture : captures_)
    {
        if (capture)
            capture->Stop();
    }
    captures_.clear();
}

void ServiceCore::StopAndProcess(bool auto_stop)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_.load(std::memory_order_relaxed) != Phase::Recording)
            return;
        StopCaptures();
        monitor_stop_ = true;
        ++monitor_gen_;
        if (monitor_.joinable())
            monitor_.detach(); // 可能就是当前线程（低磁盘 / 上限触发），不能 join
        session_state_.phase = MeetingSession::Phase::Processing;
        MeetingSession::Save(work_dir_, session_state_);
        {
            std::lock_guard<std::mutex> plock(progress_mutex_);
            progress_text_ = L"正在识别 0%";
        }
        cancel_.store(false);
        phase_.store(Phase::Processing, std::memory_order_relaxed);
        if (worker_.joinable())
            worker_.detach();
        worker_ = std::thread([this] { ProcessingWorker(); });
    }
    SetPhase(Phase::Processing);
    Log(auto_stop ? L"meeting: recording stopped (auto), processing" : L"meeting: recording stopped, processing");
}

void ServiceCore::MonitorLoop()
{
    int my_gen;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        my_gen = monitor_gen_;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    while (true)
    {
        if (monitor_cv_.wait_for(lock, hooks_.monitor_interval,
                                 [this, my_gen] { return monitor_stop_ || monitor_gen_ != my_gen; }))
            return; // 被要求停止或换代。
        if (phase_.load(std::memory_order_relaxed) != Phase::Recording || monitor_gen_ != my_gen)
            return;
        lock.unlock();
        TickMonitor();
        lock.lock();
    }
}

void ServiceCore::TickMonitor()
{
    bool stop = false;
    std::wstring reason;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_.load(std::memory_order_relaxed) != Phase::Recording)
            return;
        const auto now = hooks_.steady_now ? hooks_.steady_now() : std::chrono::steady_clock::now();
        if (now - record_start_ >= kMaxRecordingDuration)
        {
            stop = true;
            reason = L"meeting: 4h cap reached";
        }
        else if (hooks_.free_bytes)
        {
            const long long free = hooks_.free_bytes(work_dir_);
            if (free >= 0 && free < kLowDiskStopBytes)
            {
                stop = true;
                reason = L"meeting: low disk, auto-stop";
            }
        }
    }
    if (stop)
    {
        Log(reason);
        StopAndProcess(true);
    }
}

void ServiceCore::ProcessingWorker()
{
    std::shared_ptr<IPipeline> pipeline;
    fs::path work_dir;
    bool summary_pending = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pipeline = pipeline_;
        work_dir = work_dir_;
        summary_pending = summary_pending_;
    }
    if (!pipeline)
        return;

    auto on_progress = [this](const Progress &progress) {
        std::lock_guard<std::mutex> plock(progress_mutex_);
        progress_text_ = ProgressStageText(progress);
    };
    auto on_saved = [this, summary_pending](const std::wstring &path) {
        if (!summary_pending || shutting_down_.load())
            return;
        Bubble bubble;
        bubble.text = L"原文已保存，正在生成 AI 总结…";
        bubble.link_text = path;
        bubble.link_target = path;
        bubble.duration_ms = 3000;
        if (hooks_.show_bubble)
            hooks_.show_bubble(bubble);
    };

    Outcome outcome = pipeline->Finish(on_progress, on_saved);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        pipeline_.reset();
        work_dir_.clear();
        options_ = PipelineOptions{};
    }
    {
        std::lock_guard<std::mutex> plock(progress_mutex_);
        progress_text_.clear();
    }
    SetPhase(Phase::Idle);
    FinishOutcome(outcome, work_dir, summary_pending, false);
}

void ServiceCore::FinishOutcome(const Outcome &outcome, const fs::path &work_dir, bool summary_pending, bool resumed)
{
    (void)summary_pending;
    Bubble bubble;
    bubble.duration_ms = 5000;
    if (outcome.no_speech)
    {
        bubble.text = L"这次没有识别到说话内容";
        RemoveWorkDir(work_dir);
        Log(L"meeting: no speech");
    }
    else if (!outcome.ok)
    {
        bubble.text =
            L"整理失败（" + (outcome.error.empty() ? std::wstring(L"未知原因") : outcome.error) + L"），录音保留在：";
        bubble.link_text = work_dir.wstring();
        bubble.link_target = work_dir.wstring();
        // 标记失败，工作目录保留（7 天后清理）。
        auto state = MeetingSession::Load(work_dir);
        MeetingSession::State failed = state ? *state : MeetingSession::State{};
        failed.phase = MeetingSession::Phase::Failed;
        MeetingSession::Save(work_dir, failed);
        Log(L"meeting: processing failed: " + outcome.error);
    }
    else
    {
        if (!outcome.summary_path.empty())
        {
            bubble.text = L"AI 总结已保存到：";
            bubble.link_text = outcome.summary_path;
            bubble.link_target = outcome.summary_path;
        }
        else if (!outcome.summary_error.empty())
        {
            bubble.text = L"AI 总结没有成功（" + outcome.summary_error + L"），原文已保存到：";
            bubble.link_text = outcome.transcript_path;
            bubble.link_target = outcome.transcript_path;
        }
        else
        {
            bubble.text = L"会议原文已保存到：";
            bubble.link_text = outcome.transcript_path;
            bubble.link_target = outcome.transcript_path;
        }
        RemoveWorkDir(work_dir); // 整理成功：删工作目录（keep_audio 时录音已由管线复制到保存位置）。
        Log(resumed ? L"meeting: resumed session processed" : L"meeting: processing done");
    }

    if (!shutting_down_.load() && hooks_.show_bubble)
        hooks_.show_bubble(bubble);
}

void ServiceCore::ResumeAndCleanup()
{
    const fs::path root = hooks_.work_root ? hooks_.work_root() : fs::path();
    if (root.empty())
        return;
    std::error_code ec;
    if (!fs::exists(root, ec))
        return;

    const long long now_unix = hooks_.wall_now_unix ? hooks_.wall_now_unix() : 0;
    const long long retention = static_cast<long long>(kLeftoverRetentionDays) * 24 * 60 * 60;

    std::vector<fs::path> dirs;
    for (const auto &entry : fs::directory_iterator(root, ec))
    {
        if (entry.is_directory(ec))
            dirs.push_back(entry.path());
    }

    for (const fs::path &dir : dirs)
    {
        if (!running_.load() && shutting_down_.load())
            return;
        auto state = MeetingSession::Load(dir);
        if (!state)
        {
            // 无 state.json 的游离目录：按文件时间很旧才删（best-effort）。
            std::error_code age_ec;
            const auto ftime = fs::last_write_time(dir, age_ec);
            if (!age_ec)
            {
                const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                    ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                const long long mtime =
                    std::chrono::duration_cast<std::chrono::seconds>(sctp.time_since_epoch()).count();
                if (now_unix > 0 && now_unix - mtime > retention)
                    RemoveWorkDir(dir);
            }
            continue;
        }

        if (state->phase == MeetingSession::Phase::Done)
        {
            RemoveWorkDir(dir);
            continue;
        }

        const bool interrupted =
            state->phase == MeetingSession::Phase::Recording || state->phase == MeetingSession::Phase::Processing;
        const bool exhausted = state->attempts >= MeetingSession::kMaxAutoAttempts;

        if (interrupted && !exhausted)
        {
            // 自动整理一次。
            state->attempts += 1;
            state->phase = MeetingSession::Phase::Processing;
            MeetingSession::Save(dir, *state);

            StartPlan plan = hooks_.plan_start ? hooks_.plan_start() : StartPlan{};
            if (!plan.ok)
            {
                state->phase = MeetingSession::Phase::Failed;
                MeetingSession::Save(dir, *state);
                Log(L"meeting: cannot resume (no usable model); keeping work dir");
                continue;
            }
            PipelineOptions options = plan.options;
            if (state->start_unix > 0)
                options.start_time = static_cast<std::time_t>(state->start_unix);
            Log(L"meeting: resuming interrupted session");
            Outcome outcome = hooks_.process_recorded ? hooks_.process_recorded(dir, options, &cancel_) : Outcome{};
            FinishOutcome(outcome, dir, plan.summary_pending, true);
        }
        else
        {
            // 已用尽尝试或已标失败：保留 7 天后删。
            if (now_unix > 0 && state->start_unix > 0 && now_unix - state->start_unix > retention)
                RemoveWorkDir(dir);
        }
    }
}

Phase ServiceCore::CurrentPhase() const
{
    return phase_.load(std::memory_order_relaxed);
}

int ServiceCore::RecordingElapsedSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_.load(std::memory_order_relaxed) != Phase::Recording)
        return 0;
    const auto now = hooks_.steady_now ? hooks_.steady_now() : std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - record_start_).count();
    return elapsed < 0 ? 0 : static_cast<int>(elapsed);
}

std::wstring ServiceCore::ProgressText() const
{
    if (phase_.load(std::memory_order_relaxed) != Phase::Processing)
        return {};
    std::lock_guard<std::mutex> plock(progress_mutex_);
    return progress_text_;
}

void ServiceCore::SetPhaseListener(std::function<void(Phase)> listener)
{
    std::lock_guard<std::mutex> lock(mutex_);
    listener_ = std::move(listener);
}

void ServiceCore::JoinForTest()
{
    if (worker_.joinable())
        worker_.join();
    if (resume_.joinable())
        resume_.join();
}

} // namespace detail
} // namespace MeetingMinutes
