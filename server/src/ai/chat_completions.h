#pragma once

#include "chat_protocol.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

// 对话接口的传输层：发一次请求并取回复文本。接口形状（OpenAI 兼容 / Claude）由 ChatProtocol 决定。
namespace ChatCompletions
{
constexpr long kConnectTimeoutMs = 2500;
// 非思考模式的整体超时。推理类模型（默认开思考的 Qwen3 等）几秒内答不完，5 秒会让请求整批落空。
constexpr long kDefaultTimeoutMs = 8000;

// 一次请求失败的原因。原来所有失败都折成 nullopt，用户只能看到「服务未返回有效译文」，
// 分不清是连不上本机服务、地址写错、被服务端拒绝还是答得太慢。
enum class Failure
{
    None,
    Request,      // 本地就失败了：地址没填或不是 http(s)、curl 初始化
    Network,      // 连接被拒、DNS、代理、TLS 等，响应体为空
    Status,       // 服务端返回了非 2xx
    Timeout,      // 超过整体超时或连接超时
    Cancelled,    // 调用方取消了请求
    TooLarge,     // 响应超过 1 MiB，已中止读取
    InvalidJson,  // 响应不是合法 JSON
    NoContent,    // JSON 合法但没有 choices[0].message.content
    EmptyContent, // 有 content 但内容为空或全是思考
};

struct Result
{
    std::optional<std::string> content;
    Failure failure = Failure::None;
    // curl 的详细错误、HTTP 状态码或服务端返回的 error.message，已脱敏。可直接展示给用户。
    std::string detail;
};

// POST 一次请求并按 kind 取回复文本。endpoint 原样使用（调用方先用 ChatProtocol::NormalizeEndpoint 规范化），
// payload 是 ChatProtocol::BuildBody 的结果。失败时 Result::failure 说明原因，detail 带上足够定位的信息。
// token 为空时不带鉴权头（不鉴权的本机或内网服务）。force_direct 为真时这次请求强制直连，不走 [network]
// 代理（AI 联想 / 语音润色选了「不使用代理（直连）」时用）。
Result FetchContent(ChatProtocol::Kind kind, const std::string &endpoint, const std::string &token,
                    const std::string &payload, long timeout_ms, const std::function<bool()> &cancelled = {},
                    bool force_direct = false);

// OpenAI 兼容接口的简写。
Result FetchContent(const std::string &endpoint, const std::string &token, const std::string &payload, long timeout_ms,
                    const std::function<bool()> &cancelled = {}, bool force_direct = false);

// 一步到位的对话请求：provider 是配置里的服务商 id（openai / claude，不认识的按 openai），endpoint 是
// 用户填的地址。这里负责规范化地址、构造请求体、发送，并去掉回复里的 <think> 推理段；Result::content
// 有值时一定非空。地址为空或不是 http(s) 时不联网，直接返回 Failure::Request。
// AI 联想、语音润色和设置页的「测试连接」都走这一个入口，三处的请求形状因此不会各自跑偏。
Result Send(std::string_view provider, std::string_view endpoint, std::string_view token,
            const ChatProtocol::Request &request, long timeout_ms, const std::function<bool()> &cancelled = {},
            bool force_direct = false);

// 把失败原因格式化成一句中文。detail 非空时附在后面。
std::string DescribeFailure(Failure failure, const std::string &detail);
} // namespace ChatCompletions
