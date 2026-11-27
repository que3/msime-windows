// 会议纪要服务的桩实现（A4）。不录音、不碰任何设备，只驱动阶段状态机、呼吸/点亮演示与气泡，
// 让工具栏按钮三态与气泡能独立验证。阶段 B 会整个替换本文件为真实实现，接口（头文件）保持不变。
#include "meeting/meeting_minutes_service.h"

#include "utils/common_utils.h"
#include "window/toolbar_bubble.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>

namespace MeetingMinutes
{
namespace
{
std::mutex g_mutex;
std::atomic<Phase> g_phase{Phase::Idle};
std::function<void(Phase)> g_listener;

// 整理阶段的定时线程：进入 Processing 后约 2 秒回到 Idle，并弹出占位气泡。
std::thread g_worker;
std::condition_variable g_cv;
bool g_running = false;
// 本次整理的截止时间；为 nullopt 时线程只是等待下一次事件。
std::optional<std::chrono::steady_clock::time_point> g_deadline;
std::uint64_t g_generation = 0;

constexpr auto kProcessingDuration = std::chrono::milliseconds(2000);

void NotifyPhase(Phase phase)
{
    std::function<void(Phase)> listener;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        listener = g_listener;
    }
    if (listener)
    {
        listener(phase);
    }
}

void SetPhase(Phase phase)
{
    g_phase.store(phase, std::memory_order_relaxed);
    NotifyPhase(phase);
}

// 占位气泡：阶段 B 会换成真实的「纪要已保存到 …」内容。这里指向数据目录下的一个占位文件，
// 以便演示气泡的链接点击（打开文件）这条路径。
void ShowPlaceholderBubble()
{
    std::filesystem::path path;
    try
    {
        path = std::filesystem::path(CommonUtils::get_ime_data_path_w()) / L"meeting-minutes";
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
        path /= L"会议纪要（占位）.txt";
        if (!std::filesystem::exists(path, ec))
        {
            std::ofstream out(path, std::ios::binary);
            out << "会议纪要占位文本（桩实现）。";
        }
    }
    catch (const std::exception &)
    {
    }
    ToolbarBubble::Content content;
    content.text = L"会议纪要（占位）已保存到：";
    content.link_text = path.wstring();
    content.link_target = path.wstring();
    ToolbarBubble::Show(ToolbarBubble::Anchor::MinutesButton, content);
}

void WorkerLoop()
{
    std::unique_lock<std::mutex> lock(g_mutex);
    while (g_running)
    {
        if (g_deadline)
        {
            const std::uint64_t generation = g_generation;
            if (g_cv.wait_until(lock, *g_deadline) == std::cv_status::timeout)
            {
                // 仍是同一次整理且没有被打断：回到 Idle 并弹气泡。
                if (g_running && g_deadline && g_generation == generation)
                {
                    g_deadline.reset();
                    lock.unlock();
                    SetPhase(Phase::Idle);
                    ShowPlaceholderBubble();
                    lock.lock();
                }
            }
        }
        else
        {
            g_cv.wait(lock);
        }
    }
}
} // namespace

void Initialize()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_running)
    {
        return;
    }
    g_running = true;
    g_phase.store(Phase::Idle, std::memory_order_relaxed);
    g_worker = std::thread(WorkerLoop);
}

void Shutdown()
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_running)
        {
            return;
        }
        g_running = false;
        g_deadline.reset();
        ++g_generation;
        worker = std::move(g_worker);
    }
    g_cv.notify_all();
    if (worker.joinable())
    {
        worker.join();
    }
    g_phase.store(Phase::Idle, std::memory_order_relaxed);
}

Phase CurrentPhase()
{
    return g_phase.load(std::memory_order_relaxed);
}

void Toggle()
{
    Phase next = Phase::Idle;
    bool changed = false;
    bool processing_hint = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_running)
        {
            return;
        }
        switch (g_phase.load(std::memory_order_relaxed))
        {
        case Phase::Idle:
            next = Phase::Recording;
            changed = true;
            break;
        case Phase::Recording:
            next = Phase::Processing;
            changed = true;
            ++g_generation;
            g_deadline = std::chrono::steady_clock::now() + kProcessingDuration;
            break;
        case Phase::Processing:
            processing_hint = true;
            break;
        }
    }
    if (changed)
    {
        SetPhase(next);
        g_cv.notify_all();
    }
    else if (processing_hint)
    {
        ToolbarBubble::Content content;
        content.text = L"正在整理会议纪要，请稍候…";
        content.duration_ms = 3000;
        ToolbarBubble::Show(ToolbarBubble::Anchor::MinutesButton, content);
    }
}

void SetPhaseListener(std::function<void(Phase)> listener)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_listener = std::move(listener);
}
} // namespace MeetingMinutes
