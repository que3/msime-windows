#include "ai/ai_assistant_request.h"
#include "ai/ai_assistant_settings.h"
#include "settings/api_credential_test_request.h"
#include "tests/includes/test_framework.h"

#include <nlohmann/json.hpp>
#include <toml++/toml.h>

#include <fstream>
#include <iterator>

namespace
{
AiAssistant::Request MakeRequest(const std::string &provider = "openai",
                                 const std::string &endpoint = "http://192.168.1.10:8000/v1/chat/completions",
                                 const std::string &json_mode = "auto")
{
    AiAssistant::Request request;
    request.pinyin_segments = {"shang", "hai"};
    request.context = "我准备去";
    request.config.enabled = true;
    request.config.provider = provider;
    request.config.model = "example-model";
    request.config.endpoint = endpoint;
    request.config.prompt = "Return the best candidate.";
    request.config.json_mode = json_mode;
    request.config.candidate_limit = 4;
    return request;
}

nlohmann::json Body(const AiAssistant::Request &request)
{
    return nlohmann::json::parse(AiAssistant::detail::BuildRequestBody(request));
}
} // namespace

TEST_CASE(ai_request_is_a_small_plain_chat_request)
{
    const auto request = MakeRequest();
    const auto body = Body(request);
    REQUIRE_EQ(body["model"].get<std::string>(), std::string("example-model"));
    REQUIRE_EQ(body["stream"].get<bool>(), false);
    REQUIRE_EQ(body["messages"].size(), size_t{2});
    REQUIRE_EQ(body["messages"][0]["role"].get<std::string>(), std::string("system"));
    REQUIRE_EQ(body["messages"][0]["content"].get<std::string>(), std::string("Return the best candidate."));
    REQUIRE_EQ(body["messages"][1]["role"].get<std::string>(), std::string("user"));
    // 输出上限给小：候选只有几个短词，模型答得快，跑偏时也不会拖到超时。
    REQUIRE_EQ(body["max_tokens"].get<int>(), AiAssistant::kMaxOutputTokens);
    REQUIRE(AiAssistant::kMaxOutputTokens <= 512);
    // 地址是用户填的，不知道对面是谁：不带任何厂商私有字段，也不带采样参数。
    for (const char *field : {"thinking", "enable_thinking", "reasoning_effort", "temperature", "top_p",
                              "max_completion_tokens", "response_format"})
        REQUIRE(!body.contains(field));
    REQUIRE_EQ(AiAssistant::detail::kRequestTimeoutMs, 8000L);
}

TEST_CASE(ai_request_user_message_carries_pinyin_context_and_limit)
{
    const auto request = MakeRequest();
    const auto input = nlohmann::json::parse(Body(request)["messages"][1]["content"].get<std::string>());
    REQUIRE_EQ(input["segmented_pinyin"].get<std::vector<std::string>>(), request.pinyin_segments);
    REQUIRE_EQ(input["context"].get<std::string>(), std::string("我准备去"));
    REQUIRE_EQ(input["candidate_limit"].get<int>(), 4);
    REQUIRE_EQ(input.size(), size_t{3});

    // 上文在多字节字符中间被截断也不能让请求构造抛异常。
    auto broken = MakeRequest();
    broken.context = std::string("\xE6\x88", 2);
    REQUIRE(Body(broken).is_object());
}

TEST_CASE(ai_request_sends_response_format_only_when_forced)
{
    // 自动档与关闭档都不带：vLLM、LM Studio、Ollama 对这个字段各有各的脾气，地址又是用户自己填的。
    for (const char *mode : {"auto", "off", "", "nonsense"})
    {
        for (const char *endpoint :
             {"http://127.0.0.1:11434/v1/chat/completions", "http://192.168.1.10:8000/v1/chat/completions",
              "https://llm.example.test/v1/chat/completions"})
            REQUIRE(!Body(MakeRequest("openai", endpoint, mode)).contains("response_format"));
    }
    const auto forced = Body(MakeRequest("openai", "http://127.0.0.1:1234/v1/chat/completions", "force"));
    REQUIRE_EQ(forced["response_format"]["type"].get<std::string>(), std::string("json_object"));
    // Claude 的 Messages API 没有 response_format，哪一档都不带。
    for (const char *mode : {"auto", "force", "off"})
        REQUIRE(!Body(MakeRequest("claude", "http://192.168.1.10:8000/v1/messages", mode)).contains("response_format"));

    REQUIRE(AiAssistant::IsValidJsonMode("auto"));
    REQUIRE(AiAssistant::IsValidJsonMode("force"));
    REQUIRE(AiAssistant::IsValidJsonMode("off"));
    REQUIRE(!AiAssistant::IsValidJsonMode(""));
    REQUIRE(!AiAssistant::IsValidJsonMode("Force"));
    REQUIRE_EQ(AiAssistant::NormalizeJsonMode("off"), std::string("off"));
    REQUIRE_EQ(AiAssistant::NormalizeJsonMode("whatever"), std::string("auto"));
}

TEST_CASE(ai_request_follows_the_provider_protocol)
{
    const auto claude = Body(MakeRequest("claude", "http://192.168.1.10:8000/v1/messages"));
    // system 是顶层字段，messages 里只有 user。
    REQUIRE_EQ(claude["system"].get<std::string>(), std::string("Return the best candidate."));
    REQUIRE_EQ(claude["messages"].size(), size_t{1});
    REQUIRE_EQ(claude["messages"][0]["role"].get<std::string>(), std::string("user"));
    REQUIRE_EQ(claude["max_tokens"].get<int>(), AiAssistant::kMaxOutputTokens);
    REQUIRE_EQ(claude["stream"].get<bool>(), false);

    // 旧配置里残留的服务商名按 OpenAI 兼容发，不会走错协议。
    for (const char *legacy : {"deepseek", "jev", "custom", "ollama", ""})
    {
        const auto body = Body(MakeRequest(legacy));
        REQUIRE_EQ(body["messages"].size(), size_t{2});
        REQUIRE(!body.contains("system"));
    }

    // OpenAI 的推理模型只认 max_completion_tokens。
    auto reasoning = MakeRequest();
    reasoning.config.model = "o3-mini";
    const auto reasoning_body = Body(reasoning);
    REQUIRE_EQ(reasoning_body["max_completion_tokens"].get<int>(), AiAssistant::kMaxOutputTokens);
    REQUIRE(!reasoning_body.contains("max_tokens"));
}

TEST_CASE(ai_request_is_never_sent_when_disabled_or_unconfigured)
{
    REQUIRE(AiAssistant::detail::ShouldRequest(MakeRequest()));
    REQUIRE(AiAssistant::detail::ShouldRequest(MakeRequest("claude", "http://192.168.1.10:8000")));
    // Token 是可选的：不鉴权的本机或内网服务。
    auto no_token = MakeRequest();
    no_token.config.token.clear();
    REQUIRE(AiAssistant::detail::ShouldRequest(no_token));

    auto disabled = MakeRequest();
    disabled.config.enabled = false;
    REQUIRE(!AiAssistant::detail::ShouldRequest(disabled));

    // 没有默认地址可以回退：地址空着、不是 http(s) 都不发。
    for (const char *endpoint : {"", "   ", "192.168.1.10:8000/v1", "ftp://192.168.1.10/v1", "localhost"})
    {
        REQUIRE(!AiAssistant::detail::ShouldRequest(MakeRequest("openai", endpoint)));
        REQUIRE(!AiAssistant::detail::ShouldRequest(MakeRequest("claude", endpoint)));
    }

    auto no_model = MakeRequest();
    no_model.config.model.clear();
    REQUIRE(!AiAssistant::detail::ShouldRequest(no_model));

    auto no_pinyin = MakeRequest();
    no_pinyin.pinyin_segments.clear();
    REQUIRE(!AiAssistant::detail::ShouldRequest(no_pinyin));
    // 「能不能用」只看配置，与这一次有没有拼音无关。
    REQUIRE(AiAssistant::detail::IsReady(no_pinyin.config));
    REQUIRE(!AiAssistant::detail::IsReady(disabled.config));
    REQUIRE(!AiAssistant::detail::IsReady(no_model.config));
    REQUIRE(!AiAssistant::detail::IsReady(AiAssistantConfig{}));

    // 结构体的出厂状态：关着，地址和模型都是空的。
    AiAssistant::Request factory;
    factory.pinyin_segments = {"ni"};
    REQUIRE(!factory.config.enabled);
    REQUIRE(factory.config.endpoint.empty());
    REQUIRE(factory.config.model.empty());
    REQUIRE_EQ(factory.config.provider, std::string("openai"));
    for (const auto &[provider, endpoint] : factory.config.endpoints)
        REQUIRE(endpoint.empty());
    for (const auto &[provider, model] : factory.config.models)
        REQUIRE(model.empty());
    REQUIRE(!AiAssistant::detail::ShouldRequest(factory));
    factory.config.enabled = true;
    REQUIRE(!AiAssistant::detail::ShouldRequest(factory));
}

TEST_CASE(ai_default_prompt_is_short_and_keeps_the_json_contract)
{
    const std::string prompt = AiAssistant::kDefaultPrompt;
    // 输出约定是解析侧唯一依赖的东西。
    REQUIRE(prompt.find("{\"candidates\":[{\"text\":") != std::string::npos);
    REQUIRE(prompt.find("candidate_limit") != std::string::npos);
    REQUIRE(prompt.find("segmented_pinyin") != std::string::npos);
    // 短：旧版提示词有 857 字节。输入越短，模型开始作答越快。
    REQUIRE(prompt.size() < 500);
    const AiAssistantConfig factory;
    REQUIRE_EQ(factory.prompt, prompt);

    // 空槽位（或只有空白）用默认提示词，不会发一条空的 system 消息。
    REQUIRE_EQ(AiAssistant::EffectivePrompt(""), prompt);
    REQUIRE_EQ(AiAssistant::EffectivePrompt(" \r\n\t"), prompt);
    REQUIRE_EQ(AiAssistant::EffectivePrompt("my prompt"), std::string("my prompt"));
    auto empty_slot = MakeRequest();
    empty_slot.config.prompt.clear();
    REQUIRE_EQ(Body(empty_slot)["messages"][0]["content"].get<std::string>(), prompt);
}

// 出厂模板里 [ai_assistant].prompt 是「自定义一」的出厂内容，必须与代码里的默认提示词逐字相同：
// 否则设置页显示的是一份，空槽位实际发出去的是另一份。
TEST_CASE(ai_default_prompt_matches_the_shipped_template)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const auto shipped = toml::parse(text);
    const auto &ai = shipped["ai_assistant"];
    REQUIRE_EQ(ai["prompt"].value_or(std::string()), std::string(AiAssistant::kDefaultPrompt));

    // 出厂配置：关闭，openai，所有槽位为空，没有任何内置地址、模型或占位凭据。
    REQUIRE(!ai["enabled"].value_or(true));
    REQUIRE_EQ(ai["provider"].value_or(std::string()), std::string("openai"));
    REQUIRE_EQ(ai["json_mode"].value_or(std::string()), std::string("auto"));
    REQUIRE_EQ(ai["prompt_id"].value_or(std::string()), std::string("custom_1"));
    REQUIRE_EQ(ai["candidate_limit"].value_or(0), AiAssistant::kDefaultCandidateLimit);
    for (const std::string_view provider : AiAssistant::kProviderIds)
    {
        for (const char *field : {"endpoint", "model", "token"})
        {
            const std::string key = AiAssistant::SlotKey(field, provider);
            REQUIRE(ai[key].is_string());
            REQUIRE(ai[key].value_or(std::string("?")).empty());
        }
    }
    // 已删除的键不能留在模板里：留着就会在升级合并时被当成有效配置保留下来。
    for (const char *removed : {"endpoint", "model", "token", "thinking", "generate_provider", "token_deepseek",
                                "endpoint_deepseek", "model_deepseek", "token_jev", "endpoint_ollama"})
        REQUIRE(!ai[removed]);
}

// 探测请求必须就是真实联想请求：同一个构造器，提示词、输出格式策略和输出上限都跟正式使用一致。
TEST_CASE(credential_test_probe_is_the_real_assistant_request)
{
    for (const char *provider : {"openai", "claude"})
    {
        for (const char *json_mode : {"auto", "force", "off"})
        {
            const AiAssistantConfig config = ApiCredentialTest::detail::ChatProbeConfig(
                provider, "http://192.168.1.10:8000", "some-model", "sk-test", json_mode, "Return JSON.", "5");
            REQUIRE(config.enabled);
            REQUIRE_EQ(config.candidate_limit, 5);
            const auto probe = ApiCredentialTest::detail::BuildChatProbeRequest(config);
            // 探测发的是固定样例，不是用户的真实输入。
            REQUIRE_EQ(probe.pinyin_segments, std::vector<std::string>({"shi", "shi"}));
            REQUIRE(!probe.context.empty());
            REQUIRE(AiAssistant::detail::ShouldRequest(probe));

            AiAssistant::Request real;
            real.pinyin_segments = probe.pinyin_segments;
            real.context = probe.context;
            real.config.enabled = true;
            real.config.provider = provider;
            real.config.endpoint = "http://192.168.1.10:8000";
            real.config.model = "some-model";
            real.config.json_mode = json_mode;
            real.config.prompt = "Return JSON.";
            real.config.candidate_limit = 5;
            REQUIRE_EQ(Body(probe), Body(real));
        }
    }
    // 探测要比联想宽容：本机服务第一次被调用时要先载入模型。
    REQUIRE(ApiCredentialTest::detail::kProbeTimeoutMs > AiAssistant::detail::kRequestTimeoutMs);
}

TEST_CASE(credential_test_probe_config_tolerates_missing_and_bad_fields)
{
    // 可选项没传：保持默认值，提示词用默认提示词。
    const AiAssistantConfig bare =
        ApiCredentialTest::detail::ChatProbeConfig("", "http://192.168.1.10:8000", "m", "", "", "", "");
    REQUIRE_EQ(bare.provider, std::string("openai"));
    REQUIRE_EQ(bare.json_mode, std::string("auto"));
    REQUIRE_EQ(bare.candidate_limit, AiAssistant::kDefaultCandidateLimit);
    REQUIRE_EQ(
        Body(ApiCredentialTest::detail::BuildChatProbeRequest(bare))["messages"][0]["content"].get<std::string>(),
        std::string(AiAssistant::kDefaultPrompt));
    // 不认识的服务商、非法的档位和越界的候选数都落回默认值。
    const AiAssistantConfig odd = ApiCredentialTest::detail::ChatProbeConfig("deepseek", "http://192.168.1.10:8000",
                                                                             "m", "", "always", "p", "99");
    REQUIRE_EQ(odd.provider, std::string("openai"));
    REQUIRE_EQ(odd.json_mode, std::string("auto"));
    REQUIRE_EQ(odd.candidate_limit, AiAssistant::kDefaultCandidateLimit);
}

TEST_CASE(credential_test_polish_probe_is_plain_text)
{
    const auto request = ApiCredentialTest::detail::BuildPolishProbeRequest("some-model", "把口语整理成书面语。");
    REQUIRE_EQ(request.model, std::string("some-model"));
    REQUIRE_EQ(request.system, std::string("把口语整理成书面语。"));
    REQUIRE_EQ(request.user, std::string(ApiCredentialTest::detail::kPolishProbeText));
    // 润色的回复是纯文本，不要求 JSON。
    REQUIRE(!request.json_object);
    REQUIRE(request.max_tokens > 0);
    // 页面没传提示词时用一句通用的整理提示，而不是空的 system。
    for (const char *blank : {"", "  \n"})
        REQUIRE_EQ(ApiCredentialTest::detail::BuildPolishProbeRequest("m", blank).system,
                   std::string(ApiCredentialTest::detail::kPolishProbePrompt));

    const auto openai = nlohmann::json::parse(ChatProtocol::BuildBody(ChatProtocol::Kind::OpenAi, request));
    REQUIRE_EQ(openai["messages"].size(), size_t{2});
    REQUIRE(!openai.contains("response_format"));
    const auto claude = nlohmann::json::parse(ChatProtocol::BuildBody(ChatProtocol::Kind::Claude, request));
    REQUIRE_EQ(claude["system"].get<std::string>(), std::string("把口语整理成书面语。"));
    REQUIRE_EQ(claude["messages"].size(), size_t{1});
}

TEST_CASE(ai_legacy_endpoint_adoption_rule)
{
    using AiAssistant::ShouldAdoptLegacyEndpoint;
    const char *url = "https://relay.example.test/v1/chat/completions";
    // 带着真 Token 的地址，或者不是出厂默认值的地址：是用户自己在用的，搬。
    REQUIRE(ShouldAdoptLegacyEndpoint(url, true, true, false));
    REQUIRE(ShouldAdoptLegacyEndpoint(url, true, false, true));
    REQUIRE(ShouldAdoptLegacyEndpoint("http://192.168.1.5:11434", true, false, true));
    // 没填过 Token、地址也没动过的出厂配置：不搬，免得把用户从没填过的公网地址带进新配置。
    REQUIRE(!ShouldAdoptLegacyEndpoint(url, true, false, false));
    // openai 槽位里已经有东西：不覆盖。
    REQUIRE(!ShouldAdoptLegacyEndpoint(url, false, true, true));
    // 旧 endpoint 为空表示「服务商默认地址」，新版没有默认地址；不是 http(s) 的也不搬。
    for (const char *bad : {"", "  ", "relay.example.test/v1", "wss://relay.example.test/v1"})
        REQUIRE(!ShouldAdoptLegacyEndpoint(bad, true, true, true));
}
