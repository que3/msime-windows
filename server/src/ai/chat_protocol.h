#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

// 对话接口的线上形状。本项目只支持两种，地址都由用户填写，没有任何内置的公网默认地址：
//   openai  OpenAI 兼容的 Chat Completions（vLLM、Ollama、LM Studio、one-api 等网关都讲这个）
//   claude  Anthropic Messages API
// AI 联想、语音润色、设置页的「测试连接」与「查询模型」共用这里的地址规范化、请求头、请求体和
// 回复解析，不要在别处再写一份。全部是纯函数，不联网，可以直接单测。
namespace ChatProtocol
{
enum class Kind
{
    OpenAi,
    Claude,
};

inline constexpr char kProviderOpenAi[] = "openai";
inline constexpr char kProviderClaude[] = "claude";
inline constexpr char kAnthropicVersion[] = "2023-06-01";

// 单个联网功能（AI 联想、语音润色）各自的网络代理选择，和 [network] 全局代理分开。地址常是内网或本机，
// 被系统代理挡住就连不上，所以默认直连。模型下载、检查更新、数据同步不受它影响，只看全局设置。
//   none   ：不使用代理、直连（默认）；libcurl 里用显式空代理串，连环境变量和系统代理一并屏蔽。
//   global ：跟随「高级 → 网络代理」的全局设置。
inline constexpr char kProxyModeNone[] = "none";
inline constexpr char kProxyModeGlobal[] = "global";
inline bool IsValidProxyMode(std::string_view mode)
{
    return mode == kProxyModeNone || mode == kProxyModeGlobal;
}
// 非法值（含空串、旧配置残留）一律当默认的 none。
inline std::string NormalizeProxyMode(std::string_view mode)
{
    return IsValidProxyMode(mode) ? std::string(mode) : std::string(kProxyModeNone);
}
// 这次请求要不要强制直连：只有明确选了 global 才跟随全局代理，其余（含默认 none、非法值）都直连。
inline bool ProxyModeForcesDirect(std::string_view mode)
{
    return mode != kProxyModeGlobal;
}
// Messages API 的 max_tokens 是必填项，调用方没给上限时用它。
inline constexpr int kClaudeDefaultMaxTokens = 1024;

bool IsKnownProvider(std::string_view provider);
// 不认识的 id 一律按 OpenAI 兼容处理：旧配置里残留的服务商名不会让请求走错协议。
Kind KindOfProvider(std::string_view provider);
const char *ProviderOfKind(Kind kind);
// 配置里的服务商 id 规范化成 openai / claude 之一。
std::string NormalizeProvider(std::string_view provider);

// 用户填的地址原样使用，只补明显缺的部分：路径为空或只有 "/" 时补 /v1/chat/completions（claude 补
// /v1/messages），路径以 /v1 结尾时补 /chat/completions（claude 补 /messages）。带查询串的地址不动。
// 首尾空白会去掉；不是 http:// 或 https:// 开头的返回空串，调用方据此不发请求。
std::string NormalizeEndpoint(Kind kind, std::string_view endpoint);

// 「查询模型」用：从对话地址推出模型列表地址（把末尾的 /chat/completions 或 /messages 换成 /models）。
// 推不出来返回空串。
std::string ModelsEndpoint(Kind kind, std::string_view endpoint);

// 去掉首尾空白后的 Token。空串和出厂模板里的占位符（<YOUR_...>、FAKESECRET_...）都不是凭据，返回空串：
// 旧配置里残留的占位符不能被当成 Bearer 发给用户填的地址。
std::string UsableToken(std::string_view token);

// 鉴权与协议版本请求头，每项是完整的 "Name: value"，不含 Content-Type。Token 为空（或是占位符）时
// 不带鉴权头（本机或内网不鉴权的服务），而不是发一个空的凭据。
std::vector<std::string> RequestHeaders(Kind kind, std::string_view token);

struct Request
{
    std::string model;
    std::string system; // 可为空
    std::string user;
    int max_tokens = 0;       // 0 表示不限制；claude 必填，0 时用 kClaudeDefaultMaxTokens
    bool json_object = false; // 仅 openai：带 response_format={"type":"json_object"}
};

// 请求体（UTF-8 JSON）。一律 stream=false。文本里的非法 UTF-8 会被替换成 U+FFFD，不抛异常。
std::string BuildBody(Kind kind, const Request &request);

// 从 2xx 响应体取回复文本。形状不对时返回 nullopt，error 里是给用户看的原因（优先服务端的
// error.message）。输出上限用完还没有正文（openai 的 finish_reason=length、claude 的
// stop_reason=max_tokens）和 claude 的 stop_reason=refusal 也返回 nullopt 并说明原因。
// 其余情况取到的文本可能为空串，由调用方决定怎么处理。
std::optional<std::string> ParseReply(Kind kind, std::string_view body, std::string *error = nullptr);

// 非 2xx 响应体里服务端自己给的说明：{"error":{"message"}}、{"error":"..."}、{"message"} 或 {"detail"}。
// 取不到（不是 JSON、没有这些字段）返回空串。
std::string ParseErrorMessage(std::string_view body);

// 模型列表响应里的模型 id。两种接口都是 {"data":[{"id":"..."}]}；Ollama 原生的 {"models":[{"name"}]}
// 也认。解析不了返回空。
std::vector<std::string> ParseModelIds(std::string_view body);

// 去掉回复里的 <think>…</think> 推理段。没闭合的 <think> 说明输出被截断，从它开始全部丢弃。
std::string StripReasoning(std::string_view text);
} // namespace ChatProtocol
