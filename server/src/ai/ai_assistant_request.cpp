#include "ai_assistant_request.h"
#include "ai_assistant_settings.h"

#include <nlohmann/json.hpp>

namespace AiAssistant::detail
{
bool IsReady(const AiAssistantConfig &config)
{
    if (!config.enabled || config.model.empty())
        return false;
    return !ChatProtocol::NormalizeEndpoint(ChatProtocol::KindOfProvider(config.provider), config.endpoint).empty();
}

bool ShouldRequest(const Request &request)
{
    return IsReady(request.config) && !request.pinyin_segments.empty();
}

ChatProtocol::Request BuildChatRequest(const Request &request)
{
    const auto &config = request.config;
    const nlohmann::json input = {{"segmented_pinyin", request.pinyin_segments},
                                  {"context", request.context},
                                  {"candidate_limit", config.candidate_limit}};
    ChatProtocol::Request chat;
    chat.model = config.model;
    chat.system = EffectivePrompt(config.prompt);
    // context 是用户刚上屏的文本，可能在多字节字符中间被截断；非法 UTF-8 替换掉而不是抛异常。
    chat.user = input.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    chat.max_tokens = kMaxOutputTokens;
    chat.json_object = UsesJsonObject(ChatProtocol::KindOfProvider(config.provider), config.json_mode);
    return chat;
}

std::string BuildRequestBody(const Request &request)
{
    return ChatProtocol::BuildBody(ChatProtocol::KindOfProvider(request.config.provider), BuildChatRequest(request));
}
} // namespace AiAssistant::detail
