// 对话协议层的纯函数：地址规范化、请求头、请求体、回复与模型列表解析。全部不联网。
#include "ai/chat_protocol.h"
#include "tests/includes/test_framework.h"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using ChatProtocol::Kind;

TEST_CASE(chat_protocol_knows_exactly_two_providers)
{
    REQUIRE(ChatProtocol::IsKnownProvider("openai"));
    REQUIRE(ChatProtocol::IsKnownProvider("claude"));
    REQUIRE(ChatProtocol::IsKnownProvider(" OpenAI "));
    REQUIRE(ChatProtocol::IsKnownProvider("Claude"));
    for (const char *removed : {"", "deepseek", "siliconflow", "groq", "custom", "minimax", "moonshot", "zhipu",
                                "dashscope", "volcengine", "openrouter", "ollama", "jev", "anthropic", "my-relay"})
    {
        REQUIRE(!ChatProtocol::IsKnownProvider(removed));
        // 旧配置里残留的服务商名一律按 OpenAI 兼容处理。
        REQUIRE(ChatProtocol::KindOfProvider(removed) == Kind::OpenAi);
        REQUIRE_EQ(ChatProtocol::NormalizeProvider(removed), std::string("openai"));
    }
    REQUIRE(ChatProtocol::KindOfProvider("claude") == Kind::Claude);
    REQUIRE(ChatProtocol::KindOfProvider(" CLAUDE\n") == Kind::Claude);
    REQUIRE_EQ(ChatProtocol::NormalizeProvider("Claude"), std::string("claude"));
    REQUIRE_EQ(std::string(ChatProtocol::ProviderOfKind(Kind::OpenAi)), std::string("openai"));
    REQUIRE_EQ(std::string(ChatProtocol::ProviderOfKind(Kind::Claude)), std::string("claude"));
}

TEST_CASE(chat_protocol_completes_a_bare_host)
{
    for (const char *host : {"http://192.168.1.10:8000", "http://192.168.1.10:8000/", "http://192.168.1.10:8000///"})
    {
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, host),
                   std::string("http://192.168.1.10:8000/v1/chat/completions"));
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::Claude, host),
                   std::string("http://192.168.1.10:8000/v1/messages"));
    }
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, "https://llm.example.internal"),
               std::string("https://llm.example.internal/v1/chat/completions"));
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::Claude, "http://[::1]:8080"),
               std::string("http://[::1]:8080/v1/messages"));
}

TEST_CASE(chat_protocol_completes_a_v1_base)
{
    for (const char *base : {"http://localhost:11434/v1", "http://localhost:11434/v1/", "http://localhost:11434/V1"})
    {
        const std::string trimmed = std::string(base).substr(0, std::string(base).find_last_not_of('/') + 1);
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, base), trimmed + "/chat/completions");
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::Claude, base), trimmed + "/messages");
    }
    // 路径中间的 /v1 也算：网关常把它挂在前缀后面。
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, "https://gw.example.test/openai/v1"),
               std::string("https://gw.example.test/openai/v1/chat/completions"));
    // 只是以 v1 结尾的路径段不是 /v1。
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, "https://gw.example.test/apiv1"),
               std::string("https://gw.example.test/apiv1"));
}

TEST_CASE(chat_protocol_leaves_a_full_path_alone)
{
    for (const char *full :
         {"http://192.168.1.10:8000/v1/chat/completions", "https://gw.example.test/api/v3/chat/completions",
          "https://gw.example.test/api/paas/v4/chat/completions", "http://127.0.0.1:1234/custom/path"})
    {
        // 用户填了完整路径就原样用，哪怕服务商选的是另一种协议。
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, full), std::string(full));
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::Claude, full), std::string(full));
    }
    // 末尾多余的斜杠去掉。
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::Claude, "http://192.168.1.10:8000/v1/messages/"),
               std::string("http://192.168.1.10:8000/v1/messages"));
    // 首尾空白去掉，大小写不同的 scheme 也认。
    REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, "  HTTP://Host.Example/v1/chat/completions \n"),
               std::string("HTTP://Host.Example/v1/chat/completions"));
}

TEST_CASE(chat_protocol_never_guesses_around_a_query_string)
{
    // 带查询串的地址是用户刻意写的（Azure 的 api-version 等），一个字符都不动。
    for (const char *url :
         {"https://res.example.test/openai/deployments/d/chat/completions?api-version=2024-06-01",
          "http://192.168.1.10:8000/v1?key=abc", "http://192.168.1.10:8000?x=1", "http://192.168.1.10:8000/v1/#frag"})
    {
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, url), std::string(url));
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(Kind::Claude, url), std::string(url));
        // 也推不出模型列表地址。
        REQUIRE(ChatProtocol::ModelsEndpoint(Kind::OpenAi, url).empty());
    }
}

TEST_CASE(chat_protocol_rejects_anything_that_is_not_http)
{
    for (const char *bad : {"", "   ", "192.168.1.10:8000", "192.168.1.10:8000/v1/chat/completions", "localhost",
                            "ftp://192.168.1.10/v1", "ws://192.168.1.10:8000/v1", "file:///C:/models", "http://",
                            "https://", "http:/192.168.1.10", "javascript:alert(1)", "/v1/chat/completions"})
    {
        // 空串表示「不要发请求」。
        REQUIRE(ChatProtocol::NormalizeEndpoint(Kind::OpenAi, bad).empty());
        REQUIRE(ChatProtocol::NormalizeEndpoint(Kind::Claude, bad).empty());
        REQUIRE(ChatProtocol::ModelsEndpoint(Kind::OpenAi, bad).empty());
        REQUIRE(ChatProtocol::ModelsEndpoint(Kind::Claude, bad).empty());
    }
}

TEST_CASE(chat_protocol_derives_the_models_endpoint)
{
    REQUIRE_EQ(ChatProtocol::ModelsEndpoint(Kind::OpenAi, "http://192.168.1.10:8000"),
               std::string("http://192.168.1.10:8000/v1/models"));
    REQUIRE_EQ(ChatProtocol::ModelsEndpoint(Kind::OpenAi, "http://192.168.1.10:8000/v1/"),
               std::string("http://192.168.1.10:8000/v1/models"));
    REQUIRE_EQ(ChatProtocol::ModelsEndpoint(Kind::OpenAi, "https://gw.example.test/api/v3/chat/completions"),
               std::string("https://gw.example.test/api/v3/models"));
    REQUIRE_EQ(ChatProtocol::ModelsEndpoint(Kind::Claude, "http://192.168.1.10:8000"),
               std::string("http://192.168.1.10:8000/v1/models"));
    REQUIRE_EQ(ChatProtocol::ModelsEndpoint(Kind::Claude, "https://claude.example.internal/v1/messages"),
               std::string("https://claude.example.internal/v1/models"));
    // 大小写不同的末段也认，其余部分保持原样。
    REQUIRE_EQ(ChatProtocol::ModelsEndpoint(Kind::OpenAi, "http://Host:1/V1/Chat/Completions"),
               std::string("http://Host:1/V1/models"));
    // 末段不是已知的对话接口，推不出来。
    REQUIRE(ChatProtocol::ModelsEndpoint(Kind::OpenAi, "http://127.0.0.1:1234/custom/path").empty());
}

TEST_CASE(chat_protocol_recognises_placeholder_tokens)
{
    for (const char *placeholder : {"", "   ", "<YOUR_AI_TOKEN_OPENAI>", "  <YOUR_OWN_DEEPSEEK_TOKEN>\n", "<>",
                                    "FAKESECRET_e1f2g3h4i5j6k7l8m9n0", " FAKESECRET_x "})
    {
        REQUIRE(ChatProtocol::UsableToken(placeholder).empty());
    }
    REQUIRE_EQ(ChatProtocol::UsableToken("  sk-real-token \r\n"), std::string("sk-real-token"));
    REQUIRE_EQ(ChatProtocol::UsableToken("dpapi:AAAA"), std::string("dpapi:AAAA"));
    // 只有一头像占位符的不算。
    REQUIRE_EQ(ChatProtocol::UsableToken("<half"), std::string("<half"));
    REQUIRE_EQ(ChatProtocol::UsableToken("xFAKESECRET_"), std::string("xFAKESECRET_"));
}

TEST_CASE(chat_protocol_builds_openai_headers)
{
    REQUIRE_EQ(ChatProtocol::RequestHeaders(Kind::OpenAi, "sk-test"),
               std::vector<std::string>({"Authorization: Bearer sk-test"}));
    REQUIRE_EQ(ChatProtocol::RequestHeaders(Kind::OpenAi, "  sk-test \n"),
               std::vector<std::string>({"Authorization: Bearer sk-test"}));
    // 没有 Token 就不带鉴权头，而不是发一个空的 Bearer。占位符同样不发。
    REQUIRE(ChatProtocol::RequestHeaders(Kind::OpenAi, "").empty());
    REQUIRE(ChatProtocol::RequestHeaders(Kind::OpenAi, "   ").empty());
    REQUIRE(ChatProtocol::RequestHeaders(Kind::OpenAi, "<YOUR_AI_TOKEN_OPENAI>").empty());
    REQUIRE(ChatProtocol::RequestHeaders(Kind::OpenAi, "FAKESECRET_e1f2g3h4i5j6k7l8m9n0").empty());
}

TEST_CASE(chat_protocol_builds_claude_headers)
{
    REQUIRE_EQ(ChatProtocol::RequestHeaders(Kind::Claude, "sk-ant-test"),
               std::vector<std::string>({"x-api-key: sk-ant-test", "anthropic-version: 2023-06-01"}));
    // 协议版本头始终要带；没有 Token 时只是不带 x-api-key。
    REQUIRE_EQ(ChatProtocol::RequestHeaders(Kind::Claude, ""),
               std::vector<std::string>({"anthropic-version: 2023-06-01"}));
    REQUIRE_EQ(ChatProtocol::RequestHeaders(Kind::Claude, "<YOUR_AI_TOKEN_CLAUDE>"),
               std::vector<std::string>({"anthropic-version: 2023-06-01"}));
    for (const auto &header : ChatProtocol::RequestHeaders(Kind::Claude, "sk-ant-test"))
        REQUIRE(header.find("Bearer") == std::string::npos);
}

TEST_CASE(chat_protocol_builds_an_openai_body)
{
    ChatProtocol::Request request;
    request.model = "qwen2.5:7b";
    request.system = "只输出 JSON";
    request.user = "{\"segmented_pinyin\":[\"ni\",\"hao\"]}";
    request.max_tokens = 200;
    const auto body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::OpenAi, request));
    REQUIRE_EQ(body["model"].get<std::string>(), std::string("qwen2.5:7b"));
    REQUIRE_EQ(body["stream"].get<bool>(), false);
    REQUIRE_EQ(body["messages"].size(), size_t{2});
    REQUIRE_EQ(body["messages"][0]["role"].get<std::string>(), std::string("system"));
    REQUIRE_EQ(body["messages"][0]["content"].get<std::string>(), std::string("只输出 JSON"));
    REQUIRE_EQ(body["messages"][1]["role"].get<std::string>(), std::string("user"));
    REQUIRE_EQ(body["messages"][1]["content"].get<std::string>(), request.user);
    REQUIRE_EQ(body["max_tokens"].get<int>(), 200);
    REQUIRE(!body.contains("max_completion_tokens"));
    // 没要求就不带 response_format，也不带任何厂商私有字段。
    REQUIRE(!body.contains("response_format"));
    REQUIRE(!body.contains("thinking"));
    REQUIRE(!body.contains("enable_thinking"));
    REQUIRE(!body.contains("reasoning_effort"));
    REQUIRE(!body.contains("temperature"));
    REQUIRE(!body.contains("system"));
}

TEST_CASE(chat_protocol_openai_body_options)
{
    ChatProtocol::Request request;
    request.model = "local-model";
    request.user = "hello";

    // 空 system 不发一条空消息；max_tokens 为 0 表示不限制，两个上限字段都不带。
    auto body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::OpenAi, request));
    REQUIRE_EQ(body["messages"].size(), size_t{1});
    REQUIRE_EQ(body["messages"][0]["role"].get<std::string>(), std::string("user"));
    REQUIRE(!body.contains("max_tokens"));
    REQUIRE(!body.contains("max_completion_tokens"));

    request.json_object = true;
    body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::OpenAi, request));
    REQUIRE_EQ(body["response_format"]["type"].get<std::string>(), std::string("json_object"));

    // o 系列与 GPT-5 之后的推理模型只认 max_completion_tokens。
    request.max_tokens = 200;
    for (const char *model : {"o1", "o3-mini", "O4-mini", "gpt-5", "gpt-5.6-luna", "GPT-5-mini", "gpt-6"})
    {
        request.model = model;
        body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::OpenAi, request));
        REQUIRE_EQ(body["max_completion_tokens"].get<int>(), 200);
        REQUIRE(!body.contains("max_tokens"));
    }
    for (const char *model : {"gpt-4o-mini", "gpt-50", "omni-model", "o", "ollama/qwen", "deepseek-chat"})
    {
        request.model = model;
        body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::OpenAi, request));
        REQUIRE_EQ(body["max_tokens"].get<int>(), 200);
        REQUIRE(!body.contains("max_completion_tokens"));
    }
}

TEST_CASE(chat_protocol_builds_a_claude_body)
{
    ChatProtocol::Request request;
    request.model = "claude-test-model";
    request.system = "只输出 JSON";
    request.user = "hello";
    request.max_tokens = 200;
    // response_format 是 OpenAI 的字段，Claude 请求里不能出现。
    request.json_object = true;
    auto body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::Claude, request));
    REQUIRE_EQ(body["model"].get<std::string>(), std::string("claude-test-model"));
    REQUIRE_EQ(body["stream"].get<bool>(), false);
    REQUIRE_EQ(body["max_tokens"].get<int>(), 200);
    // system 是顶层字段，不是一条 role=system 的消息。
    REQUIRE_EQ(body["system"].get<std::string>(), std::string("只输出 JSON"));
    REQUIRE_EQ(body["messages"].size(), size_t{1});
    REQUIRE_EQ(body["messages"][0]["role"].get<std::string>(), std::string("user"));
    REQUIRE_EQ(body["messages"][0]["content"].get<std::string>(), std::string("hello"));
    REQUIRE(!body.contains("response_format"));
    REQUIRE(!body.contains("max_completion_tokens"));
    REQUIRE(!body.contains("temperature"));
    REQUIRE(!body.contains("thinking"));

    // max_tokens 在 Messages API 里是必填项：没给上限时用默认值。空 system 不带这个字段。
    request.max_tokens = 0;
    request.system.clear();
    body = nlohmann::json::parse(ChatProtocol::BuildBody(Kind::Claude, request));
    REQUIRE_EQ(body["max_tokens"].get<int>(), ChatProtocol::kClaudeDefaultMaxTokens);
    REQUIRE(!body.contains("system"));
}

TEST_CASE(chat_protocol_body_survives_invalid_utf8)
{
    // 上文可能在多字节字符中间被截断；请求体在没有 try 的工作线程里构造，不能抛。
    ChatProtocol::Request request;
    request.model = "m";
    request.system = std::string("\xFF", 1);
    request.user = std::string("\xE6\x88", 2);
    for (const Kind kind : {Kind::OpenAi, Kind::Claude})
    {
        const std::string body = ChatProtocol::BuildBody(kind, request);
        REQUIRE(!body.empty());
        REQUIRE(nlohmann::json::parse(body).is_object());
    }
}

TEST_CASE(chat_protocol_parses_an_openai_reply)
{
    REQUIRE_EQ(
        ChatProtocol::ParseReply(Kind::OpenAi, R"({"choices":[{"message":{"role":"assistant","content":"你好"}}]})")
            .value_or("?"),
        std::string("你好"));
    // content 也可能是分段数组；只取 text 段。
    REQUIRE_EQ(
        ChatProtocol::ParseReply(
            Kind::OpenAi,
            R"({"choices":[{"message":{"content":[{"type":"text","text":"你"},{"type":"image_url","image_url":{}},{"type":"text","text":"好"}]}}]})")
            .value_or("?"),
        std::string("你好"));
    // 空串是合法的回复，由调用方决定怎么处理。
    std::string error = "untouched";
    const auto empty = ChatProtocol::ParseReply(Kind::OpenAi, R"({"choices":[{"message":{"content":""}}]})", &error);
    REQUIRE(empty.has_value());
    REQUIRE(empty->empty());
    REQUIRE_EQ(error, std::string("untouched"));
}

TEST_CASE(chat_protocol_parses_a_claude_reply)
{
    REQUIRE_EQ(
        ChatProtocol::ParseReply(
            Kind::Claude,
            R"({"type":"message","role":"assistant","content":[{"type":"text","text":"你好"}],"stop_reason":"end_turn"})")
            .value_or("?"),
        std::string("你好"));
    // 思考段和工具调用不是正文；多个 text 段按顺序拼接。
    REQUIRE_EQ(
        ChatProtocol::ParseReply(
            Kind::Claude,
            R"({"content":[{"type":"thinking","thinking":"想一下","signature":"s"},{"type":"text","text":"你"},{"type":"tool_use","id":"t","name":"n","input":{}},{"type":"text","text":"好"}]})")
            .value_or("?"),
        std::string("你好"));
    // 一种协议的响应不能被另一种协议的解析器当成功。
    REQUIRE(!ChatProtocol::ParseReply(Kind::Claude, R"({"choices":[{"message":{"content":"你好"}}]})").has_value());
    REQUIRE(!ChatProtocol::ParseReply(Kind::OpenAi, R"({"content":[{"type":"text","text":"你好"}]})").has_value());
}

TEST_CASE(chat_protocol_reports_error_bodies)
{
    std::string error;
    // OpenAI 的 {"error":{"message"}}。
    REQUIRE(!ChatProtocol::ParseReply(Kind::OpenAi, R"({"error":{"message":"model not found","type":"x"}})", &error)
                 .has_value());
    REQUIRE_EQ(error, std::string("model not found"));
    // Ollama / LM Studio 的 {"error":"msg"}。
    REQUIRE(!ChatProtocol::ParseReply(Kind::OpenAi, R"({"error":"model 'x' not found"})", &error).has_value());
    REQUIRE_EQ(error, std::string("model 'x' not found"));
    // Anthropic 的 {"type":"error","error":{"type","message"}}。
    REQUIRE(!ChatProtocol::ParseReply(
                 Kind::Claude,
                 R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})", &error)
                 .has_value());
    REQUIRE_EQ(error, std::string("invalid x-api-key"));
    // FastAPI 风格的 {"detail":"..."}。
    REQUIRE(!ChatProtocol::ParseReply(Kind::OpenAi, R"({"detail":"Not Found"})", &error).has_value());
    REQUIRE_EQ(error, std::string("Not Found"));

    REQUIRE_EQ(ChatProtocol::ParseErrorMessage(R"({"error":{"message":"bad key"}})"), std::string("bad key"));
    REQUIRE_EQ(ChatProtocol::ParseErrorMessage(R"({"message":"nope"})"), std::string("nope"));
    REQUIRE(ChatProtocol::ParseErrorMessage("<html>502 Bad Gateway</html>").empty());
    REQUIRE(ChatProtocol::ParseErrorMessage(R"({"data":[]})").empty());
    REQUIRE(ChatProtocol::ParseErrorMessage("").empty());
}

TEST_CASE(chat_protocol_reports_malformed_replies)
{
    for (const Kind kind : {Kind::OpenAi, Kind::Claude})
    {
        for (const char *body :
             {"", "not json", "<html>502 Bad Gateway</html>", "[1,2,3]", "\"text\"", "42", "{}", R"({"choices":[]})",
              R"({"choices":[{}]})", R"({"choices":[{"message":{}}]})", R"({"choices":[{"message":{"content":null}}]})",
              R"({"content":[]})", R"({"content":"plain"}x)", R"({"content":[{"type":"thinking","thinking":"only"}]})"})
        {
            std::string error;
            REQUIRE(!ChatProtocol::ParseReply(kind, body, &error).has_value());
            REQUIRE(!error.empty());
        }
        // error 指针可以不传。
        REQUIRE(!ChatProtocol::ParseReply(kind, "not json").has_value());
    }
}

TEST_CASE(chat_protocol_explains_truncated_and_refused_replies)
{
    // 输出上限用完还没有正文：推理模型把额度花在了思考上。两种接口都要说清楚，而不是只说「没有内容」。
    std::string claude_error;
    REQUIRE(!ChatProtocol::ParseReply(Kind::Claude,
                                      R"({"content":[{"type":"thinking","thinking":"想"}],"stop_reason":"max_tokens"})",
                                      &claude_error)
                 .has_value());
    REQUIRE(claude_error.find("输出上限") != std::string::npos);

    for (const char *body :
         {R"({"choices":[{"message":{"content":""},"finish_reason":"length"}]})",
          R"({"choices":[{"message":{"content":null,"reasoning_content":"想"},"finish_reason":"length"}]})"})
    {
        std::string error;
        REQUIRE(!ChatProtocol::ParseReply(Kind::OpenAi, body, &error).has_value());
        REQUIRE_EQ(error, claude_error);
    }
    // 截断但已经有正文：照常返回，由调用方去解析这半截。
    REQUIRE_EQ(ChatProtocol::ParseReply(Kind::OpenAi,
                                        R"({"choices":[{"message":{"content":"半截"},"finish_reason":"length"}]})")
                   .value_or("?"),
               std::string("半截"));
    REQUIRE_EQ(ChatProtocol::ParseReply(Kind::Claude,
                                        R"({"content":[{"type":"text","text":"半截"}],"stop_reason":"max_tokens"})")
                   .value_or("?"),
               std::string("半截"));

    std::string refusal;
    REQUIRE(!ChatProtocol::ParseReply(Kind::Claude, R"({"content":[],"stop_reason":"refusal"})", &refusal).has_value());
    REQUIRE(refusal.find("拒绝") != std::string::npos);
}

TEST_CASE(chat_protocol_parses_model_ids)
{
    // OpenAI 与 Anthropic 都是 {"data":[{"id"}]}。
    REQUIRE_EQ(ChatProtocol::ParseModelIds(R"({"object":"list","data":[{"id":"b","object":"model"},{"id":"a"}]})"),
               std::vector<std::string>({"b", "a"}));
    REQUIRE_EQ(ChatProtocol::ParseModelIds(
                   R"({"data":[{"type":"model","id":"claude-x","display_name":"Claude X"}],"has_more":false})"),
               std::vector<std::string>({"claude-x"}));
    // Ollama 原生的 {"models":[{"name"}]}。
    REQUIRE_EQ(ChatProtocol::ParseModelIds(R"({"models":[{"name":"qwen2.5:7b"},{"name":"llama3"}]})"),
               std::vector<std::string>({"qwen2.5:7b", "llama3"}));
    // 裸数组，元素是对象或字符串。
    REQUIRE_EQ(ChatProtocol::ParseModelIds(R"([{"id":"a"},"b"])"), std::vector<std::string>({"a", "b"}));
    // 没有 id 的条目跳过。
    REQUIRE_EQ(ChatProtocol::ParseModelIds(R"({"data":[{"name":"no-id"},{"id":7},{"id":"ok"}]})"),
               std::vector<std::string>({"ok"}));
    for (const char *body : {"", "not json", "{}", R"({"data":"x"})", R"({"error":{"message":"unauthorized"}})", "42"})
        REQUIRE(ChatProtocol::ParseModelIds(body).empty());
}

TEST_CASE(chat_protocol_strips_reasoning)
{
    REQUIRE_EQ(ChatProtocol::StripReasoning("<think>先想一下</think>\n{\"candidates\":[]}"),
               std::string("{\"candidates\":[]}"));
    REQUIRE_EQ(ChatProtocol::StripReasoning("前<think>一</think>中<think>二</think>后"), std::string("前中后"));
    REQUIRE_EQ(ChatProtocol::StripReasoning("  正文  \n"), std::string("正文"));
    // 没闭合的 <think> 说明输出被截断，从它开始全部丢弃。
    REQUIRE_EQ(ChatProtocol::StripReasoning("答案<think>没想完"), std::string("答案"));
    REQUIRE(ChatProtocol::StripReasoning("<think>只有思考").empty());
    REQUIRE(ChatProtocol::StripReasoning("<think>完整的思考</think>").empty());
    REQUIRE(ChatProtocol::StripReasoning("").empty());
    // 孤立的闭合标签不是思考段，原样保留。
    REQUIRE_EQ(ChatProtocol::StripReasoning("a</think>b"), std::string("a</think>b"));
}
