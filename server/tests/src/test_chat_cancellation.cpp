#include "tests/includes/local_chat_server.h"

#include "ai/ai_assistant.h"
#include "ai/chat_completions.h"
#include "tests/includes/test_framework.h"

#include <curl/curl.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace std::chrono_literals;

struct CurlScope
{
    CurlScope()
    {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    }
    ~CurlScope()
    {
        curl_global_cleanup();
    }
};

struct AssistantScope
{
    ~AssistantScope()
    {
        AiAssistant::Stop();
    }
};

struct AfterFetchHookScope
{
    ~AfterFetchHookScope()
    {
        AiAssistant::testing::SetAfterFetchHook({});
    }
};
} // namespace

TEST_CASE(chat_request_without_cancellation_receives_content)
{
    CurlScope curl;
    LocalChatServer server;
    const auto result = ChatCompletions::FetchContent(server.Endpoint(), "", "{}", 5000);
    REQUIRE(result.failure == ChatCompletions::Failure::None);
    REQUIRE(result.content.has_value());
    REQUIRE(result.content->find("new") != std::string::npos);
}

TEST_CASE(chat_request_cancelled_before_transfer_skips_network)
{
    CurlScope curl;
    LocalChatServer server;
    const auto result = ChatCompletions::FetchContent(server.Endpoint(), "", "{}", 5000, [] { return true; });
    REQUIRE(result.failure == ChatCompletions::Failure::Cancelled);
    REQUIRE(!result.content.has_value());
    REQUIRE(!server.WaitForRequests(1, 200ms));
}

TEST_CASE(chat_request_cancelled_during_transfer_stops_before_timeout)
{
    CurlScope curl;
    LocalChatServer server(true);
    std::atomic<bool> cancelled{false};
    auto pending = std::async(std::launch::async, [&] {
        return ChatCompletions::FetchContent(server.Endpoint(), "", "{}", 8000, [&] { return cancelled.load(); });
    });
    const bool started = server.WaitForRequests(1);
    cancelled = true;
    const bool stopped = pending.wait_for(3s) == std::future_status::ready;
    server.ReleaseFirst();
    const auto result = pending.get();
    REQUIRE(started);
    REQUIRE(stopped);
    REQUIRE(result.failure == ChatCompletions::Failure::Cancelled);
    REQUIRE(!result.content.has_value());
    REQUIRE(ChatCompletions::DescribeFailure(result.failure, result.detail) !=
            ChatCompletions::DescribeFailure(ChatCompletions::Failure::Timeout, result.detail));
}

TEST_CASE(chat_request_timeout_remains_distinct_from_cancellation)
{
    CurlScope curl;
    LocalChatServer server(true);
    const auto result = ChatCompletions::FetchContent(server.Endpoint(), "", "{}", 250, [] { return false; });
    server.ReleaseFirst();
    REQUIRE(result.failure == ChatCompletions::Failure::Timeout);
    REQUIRE(!result.content.has_value());
}

TEST_CASE(chat_send_normalizes_the_endpoint_and_speaks_openai)
{
    CurlScope curl;
    LocalChatServer server;
    ChatProtocol::Request request;
    request.model = "test-model";
    request.system = "system prompt";
    request.user = "hello";
    request.max_tokens = 200;
    // 只填到主机：补成 /v1/chat/completions。
    const auto result = ChatCompletions::Send("openai", server.Base(), "sk-test", request, 5000);
    REQUIRE(result.failure == ChatCompletions::Failure::None);
    REQUIRE(result.content.has_value());
    const auto requests = server.Requests();
    REQUIRE_EQ(requests.size(), size_t{1});
    REQUIRE(requests[0].rfind("POST /v1/chat/completions ", 0) == 0);
    REQUIRE(requests[0].find("Authorization: Bearer sk-test") != std::string::npos);
    REQUIRE(requests[0].find("x-api-key") == std::string::npos);
    REQUIRE(requests[0].find("\"max_tokens\":200") != std::string::npos);
    REQUIRE(requests[0].find("\"stream\":false") != std::string::npos);
}

TEST_CASE(chat_send_speaks_the_claude_messages_api)
{
    CurlScope curl;
    LocalChatServer server;
    ChatProtocol::Request request;
    request.model = "test-claude";
    request.system = "system prompt";
    request.user = "hello";
    request.max_tokens = 200;
    // /v1 结尾：claude 补 /messages。
    const auto result = ChatCompletions::Send("claude", server.Base() + "/v1", "sk-ant-test", request, 5000);
    REQUIRE(result.failure == ChatCompletions::Failure::None);
    REQUIRE(result.content.has_value());
    REQUIRE(result.content->find("new") != std::string::npos);
    const auto requests = server.Requests();
    REQUIRE_EQ(requests.size(), size_t{1});
    REQUIRE(requests[0].rfind("POST /v1/messages ", 0) == 0);
    REQUIRE(requests[0].find("x-api-key: sk-ant-test") != std::string::npos);
    REQUIRE(requests[0].find("anthropic-version: 2023-06-01") != std::string::npos);
    REQUIRE(requests[0].find("Authorization:") == std::string::npos);
    REQUIRE(requests[0].find("\"system\":\"system prompt\"") != std::string::npos);
    REQUIRE(requests[0].find("\"max_tokens\":200") != std::string::npos);
}

TEST_CASE(chat_send_omits_credentials_for_an_empty_or_placeholder_token)
{
    CurlScope curl;
    LocalChatServer server;
    ChatProtocol::Request request;
    request.model = "test-model";
    request.user = "hello";
    for (const char *token : {"", "  ", "<YOUR_AI_TOKEN_OPENAI>", "FAKESECRET_e1f2g3h4i5j6k7l8m9n0"})
    {
        REQUIRE(ChatCompletions::Send("openai", server.Endpoint(), token, request, 5000).content.has_value());
        REQUIRE(ChatCompletions::Send("claude", server.Base(), token, request, 5000).content.has_value());
    }
    for (const std::string &raw : server.Requests())
    {
        REQUIRE(raw.find("Authorization:") == std::string::npos);
        REQUIRE(raw.find("x-api-key") == std::string::npos);
    }
}

TEST_CASE(chat_send_without_a_usable_endpoint_never_touches_the_network)
{
    CurlScope curl;
    LocalChatServer server;
    ChatProtocol::Request request;
    request.model = "test-model";
    request.user = "hello";
    for (const char *endpoint : {"", "   ", "127.0.0.1:8000/v1", "ftp://127.0.0.1/v1", "not a url"})
    {
        for (const char *provider : {"openai", "claude"})
        {
            const auto result = ChatCompletions::Send(provider, endpoint, "sk-test", request, 5000);
            REQUIRE(!result.content.has_value());
            REQUIRE(result.failure == ChatCompletions::Failure::Request);
            REQUIRE(!result.detail.empty());
        }
    }
    REQUIRE(!server.WaitForRequests(1, 200ms));
}

TEST_CASE(chat_send_strips_reasoning_and_reports_thinking_only_replies)
{
    CurlScope curl;
    LocalChatServer server;
    ChatProtocol::Request request;
    request.model = "test-model";
    request.user = "hello";
    server.SetReplyText("<think>想一下</think>正文");
    const auto stripped = ChatCompletions::Send("openai", server.Endpoint(), "", request, 5000);
    REQUIRE(stripped.content.has_value());
    REQUIRE_EQ(*stripped.content, std::string("正文"));

    server.SetReplyText("<think>没闭合的思考");
    const auto thinking_only = ChatCompletions::Send("claude", server.Base(), "", request, 5000);
    REQUIRE(!thinking_only.content.has_value());
    REQUIRE(thinking_only.failure == ChatCompletions::Failure::EmptyContent);
}

namespace
{
// 一份能发请求的联想输入：总开关开着，地址指向回环上的假服务。
AiAssistant::Request UsableAssistantRequest(const LocalChatServer &server, const std::string &identity)
{
    AiAssistant::Request request;
    request.identity = identity;
    request.pinyin_segments = {"ni"};
    request.config.enabled = true;
    request.config.provider = "openai";
    request.config.endpoint = server.Endpoint();
    request.config.model = "test-model";
    return request;
}
} // namespace

// 没开总开关、地址没填、地址不是 http(s)、模型没填：worker 等过防抖之后一个请求都不发。
TEST_CASE(ai_assistant_sends_nothing_when_disabled_or_unconfigured)
{
    LocalChatServer server;
    std::atomic<int> callbacks{0};
    AiAssistant::Start([&](const std::vector<std::string> &, const std::string &, uint64_t) { ++callbacks; });
    AssistantScope assistant;

    auto disabled = UsableAssistantRequest(server, "disabled");
    disabled.config.enabled = false;
    AiAssistant::OnInputChanged(disabled);
    REQUIRE(!server.WaitForRequests(1, 1200ms));

    auto no_endpoint = UsableAssistantRequest(server, "no-endpoint");
    no_endpoint.config.endpoint.clear();
    AiAssistant::OnInputChanged(no_endpoint);
    REQUIRE(!server.WaitForRequests(1, 1200ms));

    auto bad_endpoint = UsableAssistantRequest(server, "bad-endpoint");
    bad_endpoint.config.endpoint = server.Endpoint().substr(7); // 去掉 http://
    AiAssistant::OnInputChanged(bad_endpoint);
    REQUIRE(!server.WaitForRequests(1, 1200ms));

    auto no_model = UsableAssistantRequest(server, "no-model");
    no_model.config.model.clear();
    AiAssistant::OnInputChanged(no_model);
    REQUIRE(!server.WaitForRequests(1, 1200ms));
    REQUIRE(callbacks == 0);

    // 同一个 worker，配置齐了就发。
    AiAssistant::OnInputChanged(UsableAssistantRequest(server, "usable"));
    REQUIRE(server.WaitForRequests(1));
}

// Token 是可选的：不鉴权的本机或内网服务照样能出候选，请求里不带鉴权头。
TEST_CASE(ai_assistant_works_without_a_token_and_with_claude)
{
    for (const char *provider : {"openai", "claude"})
    {
        LocalChatServer server;
        std::mutex mutex;
        std::condition_variable cv;
        std::vector<std::string> callbacks;
        AiAssistant::Start([&](const std::vector<std::string> &candidates, const std::string &, uint64_t) {
            {
                std::lock_guard lock(mutex);
                callbacks.push_back(candidates.empty() ? std::string() : candidates.front());
            }
            cv.notify_all();
        });
        AssistantScope assistant;
        auto request = UsableAssistantRequest(server, provider);
        request.config.provider = provider;
        request.config.endpoint = server.Base();
        AiAssistant::OnInputChanged(request);
        std::unique_lock lock(mutex);
        REQUIRE(cv.wait_for(lock, 5s, [&] { return !callbacks.empty(); }));
        REQUIRE_EQ(callbacks.front(), std::string("new"));
        lock.unlock();
        const auto requests = server.Requests();
        REQUIRE_EQ(requests.size(), size_t{1});
        REQUIRE(requests[0].rfind(std::string("POST ") +
                                      (std::string(provider) == "claude" ? "/v1/messages " : "/v1/chat/completions "),
                                  0) == 0);
        REQUIRE(requests[0].find("Authorization:") == std::string::npos);
        REQUIRE(requests[0].find("x-api-key") == std::string::npos);
        REQUIRE(requests[0].find("segmented_pinyin") != std::string::npos);
    }
}

// 候选窗的 AI 行要整组建议：回调带回这次回复的全部候选，多于 candidate_limit 的截掉。
TEST_CASE(ai_assistant_delivers_every_candidate_up_to_the_limit)
{
    LocalChatServer server;
    server.SetReplyText(
        R"({"candidates":[{"text":"alpha"},{"text":"beta"},{"text":"beta"},{"text":"gamma"},{"text":"delta"}]})");
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::vector<std::string>> callbacks;
    AiAssistant::Start([&](const std::vector<std::string> &candidates, const std::string &, uint64_t) {
        {
            std::lock_guard lock(mutex);
            callbacks.push_back(candidates);
        }
        cv.notify_all();
    });
    AssistantScope assistant;
    auto request = UsableAssistantRequest(server, "several-candidates");
    request.config.candidate_limit = 3;
    AiAssistant::OnInputChanged(request);
    std::unique_lock lock(mutex);
    REQUIRE(cv.wait_for(lock, 5s, [&] { return !callbacks.empty(); }));
    // 重复项在解析时就去掉了，截断在去重之后。
    REQUIRE(callbacks.front() == (std::vector<std::string>{"alpha", "beta", "gamma"}));
}

TEST_CASE(ai_assistant_discards_stale_transfer_and_retries_same_request)
{
    LocalChatServer server(true);
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> callbacks;
    AiAssistant::Start([&](const std::vector<std::string> &candidates, const std::string &, uint64_t) {
        {
            std::lock_guard lock(mutex);
            callbacks.push_back(candidates.empty() ? std::string() : candidates.front());
        }
        cv.notify_all();
    });
    AssistantScope assistant;
    AiAssistant::Request request;
    request.identity = "test";
    request.pinyin_segments = {"ni"};
    request.config.enabled = true;
    request.config.provider = "openai";
    request.config.token = "test-token";
    request.config.endpoint = server.Endpoint();
    request.config.model = "test-model";
    request.config.prompt = "test";
    AiAssistant::OnInputChanged(request);
    const bool first_started = server.WaitForRequests(1);
    AiAssistant::Clear();
    const auto next_input_at = std::chrono::steady_clock::now();
    AiAssistant::OnInputChanged(request);
    const bool second_started = server.WaitForRequests(2);
    server.ReleaseFirst();
    std::unique_lock lock(mutex);
    const bool received = cv.wait_for(lock, 5s, [&] { return !callbacks.empty(); });
    REQUIRE(first_started);
    REQUIRE(second_started);
    REQUIRE(server.SecondRequestAt() - next_input_at >= 500ms);
    REQUIRE(received);
    REQUIRE(callbacks.size() == 1);
    REQUIRE(callbacks.front() == "new");
}

TEST_CASE(ai_assistant_discards_completed_reply_after_generation_changes)
{
    LocalChatServer server(true);
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool old_fetched = false;
    bool resume_worker = false;
    AiAssistant::testing::SetAfterFetchHook([&](const std::string &candidate) {
        if (candidate != "old")
            return;
        std::unique_lock lock(gate_mutex);
        old_fetched = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&] { return resume_worker; });
    });
    AfterFetchHookScope hook;

    std::mutex callback_mutex;
    std::condition_variable callback_cv;
    std::vector<std::string> callbacks;
    AiAssistant::Start([&](const std::vector<std::string> &candidates, const std::string &, uint64_t) {
        {
            std::lock_guard lock(callback_mutex);
            callbacks.push_back(candidates.empty() ? std::string() : candidates.front());
        }
        callback_cv.notify_all();
    });
    AssistantScope assistant;
    AiAssistant::Request request;
    request.identity = "same-cache-key";
    request.pinyin_segments = {"ni"};
    request.config.enabled = true;
    request.config.provider = "openai";
    request.config.token = "test-token";
    request.config.endpoint = server.Endpoint();
    request.config.model = "test-model";
    request.config.prompt = "test";
    AiAssistant::OnInputChanged(request);
    const bool first_started = server.WaitForRequests(1);
    server.ReleaseFirst();
    bool old_completed;
    {
        std::unique_lock lock(gate_mutex);
        old_completed = gate_cv.wait_for(lock, 5s, [&] { return old_fetched; });
    }
    // The old HTTP result is complete. Change the generation before cache insertion.
    AiAssistant::OnInputChanged(request);
    {
        std::lock_guard lock(gate_mutex);
        resume_worker = true;
    }
    gate_cv.notify_all();

    const bool second_started = server.WaitForRequests(2);
    std::unique_lock lock(callback_mutex);
    const bool received = callback_cv.wait_for(lock, 5s, [&] { return !callbacks.empty(); });
    REQUIRE(first_started);
    REQUIRE(old_completed);
    REQUIRE(second_started);
    REQUIRE(received);
    REQUIRE(callbacks.size() == 1);
    REQUIRE(callbacks.front() == "new");
}

TEST_CASE(ai_assistant_restart_ignores_input_from_before_stop)
{
    LocalChatServer server;
    std::atomic<int> callbacks{0};
    AiAssistant::Request request;
    request.identity = "before-stop";
    request.pinyin_segments = {"ni"};
    request.config.enabled = true;
    request.config.provider = "openai";
    request.config.token = "test-token";
    request.config.endpoint = server.Endpoint();
    request.config.model = "test-model";
    // Stop while the worker is still inside the idle debounce, so the request never reaches the network.
    AiAssistant::Start([&](const std::vector<std::string> &, const std::string &, uint64_t) { ++callbacks; });
    AiAssistant::OnInputChanged(request);
    AiAssistant::Stop();
    // A restarted worker must not pick up the input that belonged to the previous run.
    AiAssistant::Start([&](const std::vector<std::string> &, const std::string &, uint64_t) { ++callbacks; });
    AssistantScope assistant;
    REQUIRE(!server.WaitForRequests(1, 1500ms));
    REQUIRE(callbacks == 0);
}

TEST_CASE(ai_assistant_stop_cancels_active_transfer)
{
    LocalChatServer server(true);
    std::atomic<int> callbacks{0};
    AiAssistant::Start([&](const std::vector<std::string> &, const std::string &, uint64_t) { ++callbacks; });
    AssistantScope assistant;
    AiAssistant::Request request;
    request.identity = "test";
    request.pinyin_segments = {"ni"};
    request.config.enabled = true;
    request.config.provider = "openai";
    request.config.token = "test-token";
    request.config.endpoint = server.Endpoint();
    request.config.model = "test-model";
    AiAssistant::OnInputChanged(request);
    const bool started = server.WaitForRequests(1);
    auto stopping = std::async(std::launch::async, [] { AiAssistant::Stop(); });
    const bool stopped = stopping.wait_for(3s) == std::future_status::ready;
    server.ReleaseFirst();
    stopping.get();
    REQUIRE(started);
    REQUIRE(stopped);
    REQUIRE(callbacks == 0);
}
