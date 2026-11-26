#pragma once

#include "ai/ai_assistant_request.h"
#include "ai/ai_assistant_settings.h"
#include "ai/chat_protocol.h"

#include <cstdlib>
#include <string>

// 「测试连接」发出去的请求。只放纯函数，不联网，方便单测对着真实请求比对。
namespace ApiCredentialTest::detail
{
// 探测的整体超时，比联想请求（AiAssistant::detail::kRequestTimeoutMs）宽：本机服务第一次被调用时
// 要先把模型载入显存，这几秒不该让「测试连接」把一个能用的配置判成超时。
inline constexpr long kProbeTimeoutMs = 15000;

// 探测发出去的必须是真实联想请求，而不是另一个「看起来差不多」的请求体：同一个构造器，提示词、
// 输出格式策略和输出上限都跟正式使用一致，测通了正式使用就不会再因为请求形状出问题。
// 拼音与上文用固定样例：探测要的是一次可复现的联想，不是用户的真实输入。
inline AiAssistant::Request BuildChatProbeRequest(const AiAssistantConfig &config)
{
    AiAssistant::Request request;
    request.pinyin_segments = {"shi", "shi"};
    request.context = "方案已经通过，明天开始";
    request.config = config;
    return request;
}

// 把页面传上来的字段拼成一份联想配置。没传的可选项保持结构体默认值。
inline AiAssistantConfig ChatProbeConfig(const std::string &provider, const std::string &endpoint,
                                         const std::string &model, const std::string &token,
                                         const std::string &json_mode, const std::string &prompt,
                                         const std::string &candidate_limit)
{
    AiAssistantConfig config;
    config.enabled = true;
    config.provider = ChatProtocol::NormalizeProvider(provider);
    config.endpoint = endpoint;
    config.model = model;
    config.token = token;
    config.json_mode = AiAssistant::NormalizeJsonMode(json_mode);
    config.prompt = prompt;
    const int limit = std::atoi(candidate_limit.c_str());
    if (limit >= AiAssistant::kMinCandidateLimit && limit <= AiAssistant::kMaxCandidateLimit)
        config.candidate_limit = limit;
    return config;
}

// 润色探测发出去的一句话和缺省提示词。真实润色发的是用户的转录文本和用户选的提示词，探测只需要
// 一次能看出「模型按 system 提示词回了纯文本」的往返。
inline constexpr char kPolishProbeText[] = "今天天气不错，我们去公园走走吧。";
inline constexpr char kPolishProbePrompt[] = "把用户的口语整理成通顺的书面语，只输出整理后的文字。";
inline constexpr int kPolishProbeMaxTokens = 200;

// 润色的请求只有 system 与 user 两条消息，不带 response_format，回复按纯文本验收。
inline ChatProtocol::Request BuildPolishProbeRequest(const std::string &model, const std::string &prompt)
{
    ChatProtocol::Request request;
    request.model = model;
    request.system =
        prompt.find_first_not_of(" \t\r\n") == std::string::npos ? std::string(kPolishProbePrompt) : prompt;
    request.user = kPolishProbeText;
    request.max_tokens = kPolishProbeMaxTokens;
    return request;
}
} // namespace ApiCredentialTest::detail
