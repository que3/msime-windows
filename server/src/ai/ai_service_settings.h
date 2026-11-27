#pragma once

#include "ai/chat_protocol.h"
#include "config/ime_config.h"

#include <string>
#include <string_view>

// 「AI 服务」段（[ai_service]）的公共解析：语音润色和会议纪要总结共用的一套对话接口配置（服务商、各服务商
// 分槽的地址/模型/Token、每功能网络代理）。AI 联想不用这里——联想要又小又快的模型，和润色/总结的取舍不同，
// 自己维护 [ai_assistant]。全部是不联网的纯函数，只依赖 ChatProtocol 与 AiServiceConfig，可直接单测。
namespace AiService
{
// 当前服务商槽位解析出来、可以直接发请求的那一份。
struct Resolved
{
    ChatProtocol::Kind kind = ChatProtocol::Kind::OpenAi;
    // 用户填写的接口地址原文（去首尾空白）；规范化（补 /v1/chat/completions 等）仍由 ChatProtocol 做。
    std::string endpoint;
    std::string model;
    // 占位 Token 已当空；空 = 不带鉴权头（本机或内网不鉴权的服务）。
    std::string token;
    // proxy_mode != global：这次请求强制直连，不走系统/环境变量里的代理。
    bool force_direct = true;

    // 地址（规范化后非空）与模型都齐了才发得出请求；Token 可以为空。
    bool Usable() const
    {
        return !model.empty() && !ChatProtocol::NormalizeEndpoint(kind, endpoint).empty();
    }
};

namespace detail
{
inline std::string Trimmed(std::string_view value)
{
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos)
        return {};
    return std::string(value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1));
}

inline std::string Slot(const std::map<std::string, std::string> &values, const std::string &provider)
{
    const auto found = values.find(provider);
    return found == values.end() ? std::string() : Trimmed(found->second);
}
} // namespace detail

// model_override 非空时替换模型（会议纪要总结可以单独指定一个模型，与语音润色用的不同）。
inline Resolved Resolve(const AiServiceConfig &config, const std::string &model_override = {})
{
    Resolved resolved;
    const std::string provider = ChatProtocol::NormalizeProvider(config.provider);
    resolved.kind = ChatProtocol::KindOfProvider(provider);
    resolved.endpoint = detail::Slot(config.endpoints, provider);
    const std::string override_model = detail::Trimmed(model_override);
    resolved.model = override_model.empty() ? detail::Slot(config.models, provider) : override_model;
    // 占位写法（<YOUR_...>、FAKESECRET_...）当空，和加载时同一口径。
    resolved.token = ChatProtocol::UsableToken(detail::Slot(config.tokens, provider));
    resolved.force_direct = ChatProtocol::ProxyModeForcesDirect(config.proxy_mode);
    return resolved;
}
} // namespace AiService
