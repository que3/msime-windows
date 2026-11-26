// 设置页「测试连接」与「查询模型」的宿主实现。网络只到回环上的假服务（local_chat_server.h），
// 不发任何外网请求。
#include "tests/includes/local_chat_server.h"

#include "settings/api_credential_test.h"
#include "tests/includes/test_framework.h"

#include <string>
#include <vector>

namespace
{
using namespace std::chrono_literals;

ApiCredentialTest::Request MakeRequest(const std::string &service, const std::string &provider,
                                       const std::string &endpoint, const std::string &model = "test-model",
                                       const std::string &token = "")
{
    ApiCredentialTest::Request request;
    request.service = service;
    request.config = {{"provider", provider}, {"endpoint", endpoint}, {"model", model}, {"token", token}};
    return request;
}
} // namespace

TEST_CASE(credential_test_supports_only_the_two_chat_services)
{
    LocalChatServer server;
    // 云端语音识别和翻译的探测已经删除，连同别的任何名字一起拒绝，而且不联网。
    for (const char *service : {"voice.asr", "translation.ai", "translation.tencent", "translation.custom", "", "ai"})
    {
        const auto result = ApiCredentialTest::Run(MakeRequest(service, "openai", server.Endpoint()));
        REQUIRE(!result.ok);
        REQUIRE_EQ(result.message, std::string("不支持的配置测试类型。"));
        const auto models = ApiCredentialTest::FetchModels(MakeRequest(service, "openai", server.Endpoint()));
        REQUIRE(!models.ok);
        REQUIRE(models.models.empty());
    }
    REQUIRE(!server.WaitForRequests(1, 200ms));
}

TEST_CASE(credential_test_needs_an_endpoint_and_a_model_before_touching_the_network)
{
    LocalChatServer server;
    for (const char *service : {"ai.assistant", "voice.polish"})
    {
        for (const char *provider : {"openai", "claude"})
        {
            // 没有内置地址可以回退：地址空着、不是 http(s) 都直接提示，不发请求。
            for (const char *endpoint : {"", "   ", "192.168.1.10:8000/v1", "ftp://192.168.1.10/v1"})
            {
                const auto result = ApiCredentialTest::Run(MakeRequest(service, provider, endpoint));
                REQUIRE(!result.ok);
                REQUIRE(result.message.find("接口地址") != std::string::npos);
                const auto models = ApiCredentialTest::FetchModels(MakeRequest(service, provider, endpoint));
                REQUIRE(!models.ok);
                REQUIRE(models.message.find("接口地址") != std::string::npos);
            }
            const auto no_model = ApiCredentialTest::Run(MakeRequest(service, provider, server.Base(), "  "));
            REQUIRE(!no_model.ok);
            REQUIRE(no_model.message.find("模型") != std::string::npos);
        }
    }
    REQUIRE(!server.WaitForRequests(1, 200ms));
}

TEST_CASE(credential_test_assistant_probe_round_trips_for_both_protocols)
{
    for (const char *provider : {"openai", "claude"})
    {
        LocalChatServer server;
        server.SetReplyText(R"({"candidates":[{"text":"实施"},{"text":"事实"}]})");
        // 只填到主机，Token 留空：地址自动补全，请求里不带鉴权头。
        auto request = MakeRequest("ai.assistant", provider, server.Base());
        request.config["prompt"] = "custom system prompt";
        request.config["candidate_limit"] = "2";
        const auto result = ApiCredentialTest::Run(request);
        REQUIRE(result.ok);
        // 成功提示里带上模型给的第一个候选，用户一眼能看出模型在正常作答。
        REQUIRE(result.message.find("实施") != std::string::npos);

        const auto requests = server.Requests();
        REQUIRE_EQ(requests.size(), size_t{1});
        const bool claude = std::string(provider) == "claude";
        REQUIRE(requests[0].rfind(claude ? "POST /v1/messages " : "POST /v1/chat/completions ", 0) == 0);
        REQUIRE(requests[0].find("Authorization:") == std::string::npos);
        REQUIRE(requests[0].find("x-api-key") == std::string::npos);
        REQUIRE((requests[0].find("anthropic-version: 2023-06-01") != std::string::npos) == claude);
        // 发的是真实的联想请求：自定义提示词、固定样例拼音和候选数都在请求体里。
        REQUIRE(requests[0].find("custom system prompt") != std::string::npos);
        REQUIRE(requests[0].find("segmented_pinyin") != std::string::npos);
        REQUIRE(requests[0].find("candidate_limit\\\":2") != std::string::npos);
        REQUIRE(requests[0].find("\"test-model\"") != std::string::npos);
    }
}

TEST_CASE(credential_test_sends_the_token_in_the_right_header)
{
    LocalChatServer server;
    REQUIRE(ApiCredentialTest::Run(MakeRequest("ai.assistant", "openai", server.Endpoint(), "m", " sk-test ")).ok);
    REQUIRE(ApiCredentialTest::Run(MakeRequest("ai.assistant", "claude", server.Base() + "/v1", "m", "sk-ant")).ok);
    const auto requests = server.Requests();
    REQUIRE_EQ(requests.size(), size_t{2});
    REQUIRE(requests[0].find("Authorization: Bearer sk-test\r\n") != std::string::npos);
    REQUIRE(requests[0].find("x-api-key") == std::string::npos);
    REQUIRE(requests[1].find("x-api-key: sk-ant\r\n") != std::string::npos);
    REQUIRE(requests[1].find("Authorization:") == std::string::npos);
}

TEST_CASE(credential_test_reports_replies_that_hold_no_candidates)
{
    LocalChatServer server;
    // 连得上，但模型答的不是候选：正式使用同样出不了候选，探测要提前暴露出来。
    server.SetReplyText("好的，我来帮你想想这个词应该怎么写。");
    const auto prose = ApiCredentialTest::Run(MakeRequest("ai.assistant", "openai", server.Endpoint()));
    REQUIRE(!prose.ok);
    REQUIRE(prose.message.find("回复格式不对") != std::string::npos);

    server.SetReplyText("<think>只有思考");
    const auto thinking = ApiCredentialTest::Run(MakeRequest("ai.assistant", "claude", server.Base()));
    REQUIRE(!thinking.ok);
    REQUIRE(thinking.message.find("思考") != std::string::npos);

    // 关着的端口：失败原因要带上网络层的说法。
    const auto refused = ApiCredentialTest::Run(MakeRequest("ai.assistant", "openai", "http://127.0.0.1:1"));
    REQUIRE(!refused.ok);
    REQUIRE(refused.message.find("测试失败") != std::string::npos);
}

TEST_CASE(credential_test_polish_probe_accepts_plain_text)
{
    for (const char *provider : {"openai", "claude"})
    {
        LocalChatServer server;
        server.SetReplyText("今天天气不错，我们去公园散步吧。");
        auto request = MakeRequest("voice.polish", provider, server.Base(), "polish-model", "sk-polish");
        request.config["prompt"] = "把口语整理成书面语。";
        const auto result = ApiCredentialTest::Run(request);
        REQUIRE(result.ok);

        const auto requests = server.Requests();
        REQUIRE_EQ(requests.size(), size_t{1});
        const bool claude = std::string(provider) == "claude";
        REQUIRE(requests[0].rfind(claude ? "POST /v1/messages " : "POST /v1/chat/completions ", 0) == 0);
        REQUIRE(requests[0].find(claude ? "x-api-key: sk-polish" : "Authorization: Bearer sk-polish") !=
                std::string::npos);
        REQUIRE(requests[0].find("把口语整理成书面语。") != std::string::npos);
        REQUIRE(requests[0].find("\"polish-model\"") != std::string::npos);
        // 润色不要求 JSON，也不带联想的输入。
        REQUIRE(requests[0].find("response_format") == std::string::npos);
        REQUIRE(requests[0].find("segmented_pinyin") == std::string::npos);
    }
    // 回复只有思考段：不算可用的润色文本。
    LocalChatServer server;
    server.SetReplyText("<think>还没想完");
    REQUIRE(!ApiCredentialTest::Run(MakeRequest("voice.polish", "openai", server.Endpoint())).ok);
}

TEST_CASE(model_list_queries_the_models_endpoint_with_provider_headers)
{
    for (const char *service : {"ai.assistant", "voice.polish"})
    {
        LocalChatServer openai;
        auto result = ApiCredentialTest::FetchModels(
            MakeRequest(service, "openai", openai.Base() + "/v1/chat/completions", "", "sk-test"));
        REQUIRE(result.ok);
        // 排好序、去重。
        REQUIRE_EQ(result.models, std::vector<std::string>({"model-a", "model-b"}));
        auto requests = openai.Requests();
        REQUIRE_EQ(requests.size(), size_t{1});
        REQUIRE(requests[0].rfind("GET /v1/models ", 0) == 0);
        REQUIRE(requests[0].find("Authorization: Bearer sk-test") != std::string::npos);

        LocalChatServer claude;
        claude.SetModelsReply(
            200,
            R"({"data":[{"type":"model","id":"claude-b"},{"type":"model","id":"claude-a"},{"id":"claude-a"}],"has_more":false})");
        result = ApiCredentialTest::FetchModels(MakeRequest(service, "claude", claude.Base(), "", "sk-ant"));
        REQUIRE(result.ok);
        REQUIRE_EQ(result.models, std::vector<std::string>({"claude-a", "claude-b"}));
        requests = claude.Requests();
        REQUIRE_EQ(requests.size(), size_t{1});
        // Anthropic 的清单是分页的，先要一大页。
        REQUIRE(requests[0].rfind("GET /v1/models?limit=1000 ", 0) == 0);
        REQUIRE(requests[0].find("x-api-key: sk-ant") != std::string::npos);
        REQUIRE(requests[0].find("anthropic-version: 2023-06-01") != std::string::npos);
        REQUIRE(requests[0].find("Authorization:") == std::string::npos);
    }
}

TEST_CASE(model_list_failures_tell_the_user_to_type_the_model_name)
{
    const std::string hint = "请直接填写模型名";
    {
        // 服务端拒绝：带上状态码和它自己的说法。
        LocalChatServer server;
        server.SetModelsReply(401, R"({"error":{"message":"invalid api key"}})");
        const auto result = ApiCredentialTest::FetchModels(MakeRequest("ai.assistant", "openai", server.Base()));
        REQUIRE(!result.ok);
        REQUIRE(result.models.empty());
        REQUIRE(result.message.find("HTTP 401") != std::string::npos);
        REQUIRE(result.message.find("invalid api key") != std::string::npos);
        REQUIRE(result.message.find(hint) != std::string::npos);
    }
    {
        // 200 但不是模型清单。
        LocalChatServer server;
        server.SetModelsReply(200, R"({"object":"list","data":[]})");
        const auto result = ApiCredentialTest::FetchModels(MakeRequest("ai.assistant", "openai", server.Base()));
        REQUIRE(!result.ok);
        REQUIRE(result.message.find(hint) != std::string::npos);
    }
    {
        // Claude 的鉴权失败不重试：重试只留给「不认 limit 参数」的兼容网关。
        LocalChatServer server;
        server.SetModelsReply(403, R"({"type":"error","error":{"type":"permission_error","message":"forbidden"}})");
        const auto result = ApiCredentialTest::FetchModels(MakeRequest("voice.polish", "claude", server.Base()));
        REQUIRE(!result.ok);
        REQUIRE(result.message.find("forbidden") != std::string::npos);
        REQUIRE(result.message.find(hint) != std::string::npos);
        REQUIRE_EQ(server.Requests().size(), size_t{1});
    }
    {
        // 不认 limit 参数的兼容网关回 400：按不带参数的地址再要一次。
        LocalChatServer server;
        server.SetModelsReply(400, R"({"error":{"message":"unknown parameter: limit"}})");
        const auto result = ApiCredentialTest::FetchModels(MakeRequest("ai.assistant", "claude", server.Base()));
        REQUIRE(!result.ok);
        const auto requests = server.Requests();
        REQUIRE_EQ(requests.size(), size_t{2});
        REQUIRE(requests[0].rfind("GET /v1/models?limit=1000 ", 0) == 0);
        REQUIRE(requests[1].rfind("GET /v1/models ", 0) == 0);
    }
    {
        // 连不上。
        const auto result = ApiCredentialTest::FetchModels(MakeRequest("ai.assistant", "openai", "http://127.0.0.1:1"));
        REQUIRE(!result.ok);
        REQUIRE(result.message.find(hint) != std::string::npos);
    }
    {
        // 地址的末段不是标准的对话接口，或者带着查询串：推不出清单地址，不联网。
        LocalChatServer server;
        for (const std::string &endpoint : {server.Base() + "/custom/path", server.Base() + "/v1/chat/completions?k=v"})
        {
            const auto result = ApiCredentialTest::FetchModels(MakeRequest("ai.assistant", "openai", endpoint));
            REQUIRE(!result.ok);
            REQUIRE(result.message.find(hint) != std::string::npos);
        }
        REQUIRE(!server.WaitForRequests(1, 200ms));
    }
}
