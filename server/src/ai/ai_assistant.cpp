#include "ai_assistant.h"
#include "ai_assistant_cache.h"
#include "ai_assistant_cache_key.h"
#include "ai_assistant_reply.h"
#include "ai_assistant_request.h"
#include "chat_completions.h"

#include <curl/curl.h>
#include <Windows.h>
#include <fmt/format.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <spdlog/spdlog.h>
#include <thread>

namespace
{
constexpr auto kIdleDelay = std::chrono::milliseconds(650);
std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_worker;
std::atomic<bool> g_running{false};
std::atomic<uint64_t> g_generation{0};
AiAssistant::Request g_latest;
std::chrono::steady_clock::time_point g_last_input;
AiAssistant::ApplyCallback g_callback;
AiAssistant::detail::SuggestionCache g_candidate_cache;
#if defined(MSIME_AI_ASSISTANT_TEST)
// Tests set this hook before Start and clear it after Stop.
std::function<void(const std::string &)> g_after_fetch_hook;
#endif

// 写进日志的地址不带查询串：有的网关把 key 放在 ?api-key= 里。
std::string LoggableEndpoint(const std::string &endpoint)
{
    return endpoint.substr(0, endpoint.find_first_of("?#"));
}

std::vector<std::string> Fetch(const AiAssistant::Request &request, uint64_t generation)
{
    const auto &config = request.config;
    // 没开总开关、地址或模型没填时不联网，见 ShouldRequest。
    if (!AiAssistant::detail::ShouldRequest(request) || !g_running || g_generation.load() != generation)
        return {};

    const auto fetched = ChatCompletions::Send(
        config.provider, config.endpoint, config.token, AiAssistant::detail::BuildChatRequest(request),
        AiAssistant::detail::kRequestTimeoutMs,
        [generation] { return !g_running || g_generation.load() != generation; },
        ChatProtocol::ProxyModeForcesDirect(config.proxy_mode));
    if (!g_running || g_generation.load() != generation || fetched.failure == ChatCompletions::Failure::Cancelled)
        return {};
    if (!fetched.content)
    {
        // 联想失败不弹窗，但一定要留下可查的日志：用户反馈「不出候选」时这一行就是全部线索。
        // 内容里不含 Token 和请求体。
        spdlog::warn("AI 联想请求失败 provider={} model={} endpoint={} {}", config.provider, config.model,
                     LoggableEndpoint(config.endpoint),
                     ChatCompletions::DescribeFailure(fetched.failure, fetched.detail));
        return {};
    }

    auto reply = AiAssistant::detail::ParseSuggestion(*fetched.content);
    if (reply.candidate.empty())
    {
        // 回复格式不对和网络失败是两回事，前者要改提示词或换模型，后者要查地址和网络。
        spdlog::warn("AI 联想回复无法解析 model={} {}", config.model, AiAssistant::detail::DescribeReplyFailure(reply));
        return {};
    }
    if (!g_running || g_generation.load() != generation)
        return {};
    // 解析侧最多留 kMaxReplyCandidates 条；这里再按用户设的候选数量截断，多给的不显示也不进缓存。
    const std::size_t limit = static_cast<std::size_t>(
        std::clamp(config.candidate_limit, AiAssistant::kMinCandidateLimit, AiAssistant::kMaxCandidateLimit));
    if (reply.candidates.size() > limit)
        reply.candidates.resize(limit);
    return std::move(reply.candidates);
}

// observed 从 Start 时的代数开始：上一轮 Stop 之前留下的输入不属于这个 Worker。
void WorkerLoop(uint64_t observed)
{
    while (g_running)
    {
        std::unique_lock lock(g_mutex);
        g_cv.wait(lock, [&] { return !g_running || g_generation.load() != observed; });
        if (!g_running)
            break;
        observed = g_generation.load();
        auto request = g_latest;
        const auto cached = g_candidate_cache.Find(AiAssistant::detail::BuildSuggestionCacheKey(request));
        if (!request.identity.empty() && cached.has_value())
        {
            const uint64_t cached_generation = observed;
            lock.unlock();
            (void)0;
            if (g_running && g_generation.load() == cached_generation && g_callback)
                g_callback(*cached, request.identity, cached_generation);
            continue;
        }
        auto target = g_last_input + kIdleDelay;
        while (g_running &&
               g_cv.wait_until(lock, target, [&] { return !g_running || g_generation.load() != observed; }))
        {
            if (!g_running)
                return;
            observed = g_generation.load();
            request = g_latest;
            target = g_last_input + kIdleDelay;
        }
        lock.unlock();
        if (request.identity.empty())
            continue;
        const std::vector<std::string> candidates = Fetch(request, observed);
#if defined(MSIME_AI_ASSISTANT_TEST)
        if (g_after_fetch_hook)
            g_after_fetch_hook(candidates.empty() ? std::string() : candidates.front());
#endif
        if (!candidates.empty() && g_callback)
        {
            {
                // 过期的结果不进缓存。回调之后代数仍可能变化，消费方按 observed 自行过滤。
                std::lock_guard cache_lock(g_mutex);
                if (!g_running || g_generation.load() != observed)
                    continue;
                g_candidate_cache.Store(AiAssistant::detail::BuildSuggestionCacheKey(request), candidates);
            }
            (void)0;
            g_callback(candidates, request.identity, observed);
        }
    }
}
} // namespace

namespace AiAssistant
{
void Start(ApplyCallback callback)
{
    if (g_running)
        return;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_callback = std::move(callback);
    g_running = true;
    g_worker = std::thread(WorkerLoop, g_generation.load());
}
void Stop()
{
    if (!g_running)
        return;
    g_running = false;
    g_cv.notify_all();
    if (g_worker.joinable())
        g_worker.join();
    {
        std::lock_guard lock(g_mutex);
        g_latest = {};
        g_candidate_cache.Clear();
    }
    curl_global_cleanup();
}
void OnInputChanged(Request request)
{
    {
        std::lock_guard lock(g_mutex);
        g_latest = std::move(request);
        g_last_input = std::chrono::steady_clock::now();
        ++g_generation;
        (void)0;
    }
    g_cv.notify_one();
}
void Clear()
{
    OnInputChanged({});
}
#if defined(MSIME_AI_ASSISTANT_TEST)
namespace testing
{
void SetAfterFetchHook(std::function<void(const std::string &)> hook)
{
    g_after_fetch_hook = std::move(hook);
}
} // namespace testing
#endif
} // namespace AiAssistant
