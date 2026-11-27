#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "ai/ai_service_settings.h"
#include "ai/chat_protocol.h"
#include "config/ime_config.h"
#include "tests/includes/test_framework.h"

#include <string>

// [ai_service] 的公共解析 AiService::Resolve：当前服务商的槽位、代理、以及 Usable 判定。纯函数，不联网。

// 出厂空配置：没有任何内置地址，解析出来的槽位是空的，发不出请求。
TEST_CASE(ai_service_resolve_is_empty_by_default)
{
    const AiServiceConfig config;
    const AiService::Resolved resolved = AiService::Resolve(config);
    REQUIRE(resolved.kind == ChatProtocol::Kind::OpenAi);
    REQUIRE(resolved.endpoint.empty());
    REQUIRE(resolved.model.empty());
    REQUIRE(resolved.token.empty());
    // 默认 proxy_mode = none → 强制直连。
    REQUIRE(resolved.force_direct);
    REQUIRE(!resolved.Usable());
}

TEST_CASE(ai_service_resolve_follows_the_selected_provider)
{
    AiServiceConfig config;
    config.endpoints["openai"] = "  http://192.168.1.10:8000/v1  ";
    config.models["openai"] = " qwen3 ";
    config.tokens["openai"] = "sk-openai";
    config.endpoints["claude"] = "http://10.0.0.8:8080";
    config.models["claude"] = "claude-model";
    config.tokens["claude"] = "<YOUR_POLISH_TOKEN_CLAUDE>";

    config.provider = "openai";
    AiService::Resolved resolved = AiService::Resolve(config);
    REQUIRE(resolved.kind == ChatProtocol::Kind::OpenAi);
    // endpoint 是用户原文（去首尾空白），规范化由 ChatProtocol 做；Usable 用规范化后的地址判定。
    REQUIRE_EQ(resolved.endpoint, std::string("http://192.168.1.10:8000/v1"));
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(resolved.kind, resolved.endpoint),
               std::string("http://192.168.1.10:8000/v1/chat/completions"));
    REQUIRE_EQ(resolved.model, std::string("qwen3"));
    REQUIRE_EQ(resolved.token, std::string("sk-openai"));
    REQUIRE(resolved.Usable());

    config.provider = "claude";
    resolved = AiService::Resolve(config);
    REQUIRE(resolved.kind == ChatProtocol::Kind::Claude);
    REQUIRE_EQ(resolved.endpoint, std::string("http://10.0.0.8:8080"));
    REQUIRE_EQ(resolved.model, std::string("claude-model"));
    // 占位 Token 当空；Token 为空的槽位照样可用（不鉴权的本机或内网服务）。
    REQUIRE(resolved.token.empty());
    REQUIRE(resolved.Usable());
}

TEST_CASE(ai_service_resolve_usable_needs_address_and_model)
{
    AiServiceConfig config;
    config.provider = "claude";
    // 不是 http(s) 地址：不可用。
    config.endpoints["claude"] = "10.0.0.8:8080";
    config.models["claude"] = "m";
    REQUIRE(!AiService::Resolve(config).Usable());
    // http(s) 地址但模型只有空白：不可用。
    config.endpoints["claude"] = "http://10.0.0.8:8080";
    config.models["claude"] = "   ";
    REQUIRE(!AiService::Resolve(config).Usable());
    // 地址与模型齐了：可用。
    config.models["claude"] = "claude-model";
    REQUIRE(AiService::Resolve(config).Usable());
}

TEST_CASE(ai_service_resolve_unknown_provider_falls_back_to_openai)
{
    AiServiceConfig config;
    config.provider = "deepseek"; // 旧配置里残留的服务商名一律按 OpenAI 兼容处理
    config.endpoints["openai"] = "http://127.0.0.1:8000/v1";
    config.models["openai"] = "qwen3";
    const AiService::Resolved resolved = AiService::Resolve(config);
    REQUIRE(resolved.kind == ChatProtocol::Kind::OpenAi);
    REQUIRE_EQ(resolved.model, std::string("qwen3"));
    REQUIRE(resolved.Usable());
}

TEST_CASE(ai_service_resolve_model_override_replaces_slot_model)
{
    AiServiceConfig config;
    config.provider = "openai";
    config.endpoints["openai"] = "http://127.0.0.1:8000/v1";
    config.models["openai"] = "small-fast";
    // 会议纪要总结可以单独指定模型，不动槽位里的那一个。
    const AiService::Resolved resolved = AiService::Resolve(config, "  big-careful  ");
    REQUIRE_EQ(resolved.model, std::string("big-careful"));
    REQUIRE(resolved.Usable());
    // 空的 override 回到槽位里的模型。
    REQUIRE_EQ(AiService::Resolve(config, "   ").model, std::string("small-fast"));
}

TEST_CASE(ai_service_resolve_proxy_mode_forces_direct_unless_global)
{
    AiServiceConfig config;
    REQUIRE(AiService::Resolve(config).force_direct); // none（默认）
    config.proxy_mode = "global";
    REQUIRE(!AiService::Resolve(config).force_direct);
    config.proxy_mode = "bogus"; // 非法值按默认 none
    REQUIRE(AiService::Resolve(config).force_direct);
}
