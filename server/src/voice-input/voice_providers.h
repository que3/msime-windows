#pragma once

// 语音输入里与「服务商」有关的纯函数：占位 Token 判断、录音触发方式、润色槽位与提示词。
// 语音识别只在本机做（local_asr.*），这里没有任何识别服务商，也没有任何内置的公网地址；
// 润色只连用户自己填的地址，线上形状由 ai/chat_protocol.h 决定。

#include "ai/chat_protocol.h"
#include "config/ime_config.h"

#include <string>
#include <string_view>
#include <vector>

namespace VoiceInput
{
// ---- 占位 Token ----

// 出厂模板里的占位写法（<YOUR_...>、FAKESECRET_...）和空串都算「没填」。
bool IsPlaceholderToken(std::string_view token);
// 占位 Token 当空串，其余原样返回。
std::string UsableToken(std::string_view token);

// ---- 录音触发方式（voice_input.hotkey_mode，单选） ----

enum class HotkeyMode
{
    RAlt,              // ralt：长按右 Alt
    CtrlF9,            // ctrl_f9：按 Ctrl+F9 开始，再按结束
    CtrlWin,           // ctrl_win：长按 Ctrl+Win
    RCtrlRAlt,         // rctrl_ralt：长按右 Ctrl+右 Alt
    MouseMiddleToggle, // mouse_middle_toggle：单击鼠标中键开始，再单击结束
    MouseMiddleHold,   // mouse_middle_hold：按住鼠标中键录音，松开结束
};

inline constexpr std::string_view kDefaultHotkeyMode = "ralt";

// 六个取值，顺序即设置页单选组的顺序。
const std::vector<std::string_view> &HotkeyModeIds();
bool IsValidHotkeyMode(std::string_view id);
// 不认识的取值按默认的 ralt 处理。
HotkeyMode ParseHotkeyMode(std::string_view id);
std::string_view HotkeyModeId(HotkeyMode mode);
// 长按类方式（ralt / ctrl_win / rctrl_ralt / mouse_middle_hold）：hotkey_hold_space_lock 只对它们有效。
bool IsHoldHotkeyMode(HotkeyMode mode);
// 两种鼠标中键方式：要装 WH_MOUSE_LL。
bool IsMouseHotkeyMode(HotkeyMode mode);

// ---- 文本润色 ----

// 润色服务商 id：openai（OpenAI 兼容）、claude（Anthropic Messages）。顺序即设置页下拉的顺序。
const std::vector<std::string_view> &PolishProviders();
// 规范化成 openai / claude 之一；旧配置里残留的服务商名一律按 openai。
std::string NormalizePolishProvider(std::string_view provider);
// 各槽位在 [voice_input] 里的键名：polish_endpoint_<id> / polish_model_<id> / polish_token_<id>。
// 不是 openai / claude 时返回空串。
std::string PolishEndpointKey(std::string_view provider);
std::string PolishModelKey(std::string_view provider);
std::string PolishTokenKey(std::string_view provider);

// 当前润色服务商的槽位，已经是可以直接发请求的形态。
struct PolishSlot
{
    ChatProtocol::Kind kind = ChatProtocol::Kind::OpenAi;
    std::string provider; // openai | claude
    std::string endpoint; // ChatProtocol::NormalizeEndpoint 之后的地址；没填或不是 http(s) 地址时为空
    std::string model;    // 去掉首尾空白
    std::string token;    // 占位 Token 已当空；空 = 不带鉴权头（本机或内网不鉴权的服务）
};

PolishSlot ResolvePolishSlot(const VoiceInputConfig &config);
// 地址与模型都填了才发得出请求；Token 可以为空。
bool IsPolishSlotUsable(const PolishSlot &slot);

struct PolishPromptPreset
{
    std::string_view id;
    std::string_view name;
    std::string_view prompt;
};

const std::vector<PolishPromptPreset> &BuiltinPolishPromptPresets();
bool IsValidPolishPromptId(std::string_view id);
std::string ResolvePolishSystemPrompt(const VoiceInputConfig &config);
std::string WrapAsrUserMessage(const std::string &asr_text);

// 润色回复的 max_tokens 上限，随口述长度变化：润色后的文字和原文差不多长（中译英按 token 算也不会更长），
// 另留出推理模型先「思考」再作答的余量。上限太小会把回复截在思考里，剥完为空就只能回退原文。
int PolishMaxTokens(std::string_view asr_text);
// 一次润色请求的请求体（UTF-8 JSON，stream=false）：system 是当前提示词，user 是 WrapAsrUserMessage
// 包过的识别文本。线上形状按 slot.kind 由 ChatProtocol::BuildBody 决定。
std::string BuildPolishRequestBody(const PolishSlot &slot, const VoiceInputConfig &config, const std::string &asr_text);

// ---------------------------------------------------------------------------------------------
// 待 AI 改造合并后删除。
// 下面这些不是语音功能的一部分：server/src/ai/、server/src/cloud/ 和 settings/api_credential_test*
// 目前还引用它们（厂商探测、DeepSeek 思考强度、旧润色探测）。那几处正由别的改动去掉这层依赖，
// 这里原样留着只为让工作树能编过；语音这边没有任何调用点。
// ---------------------------------------------------------------------------------------------

std::string NormalizeProviderId(std::string_view provider);
// DeepSeek thinking levels: disabled | low | high | max (the latter three are sent as reasoning_effort).
bool IsValidThinkingLevel(std::string_view level);
// True only for DeepSeek with a level other than disabled; every other case keeps thinking off.
bool UsesDeepSeekThinking(std::string_view provider, std::string_view level);

// Which service actually answers at an endpoint. Vendor-specific request fields (DeepSeek's
// thinking.type, SiliconFlow's enable_thinking) have to key off this rather than off the provider
// label chosen in the settings UI: a slot can hold any OpenAI-compatible endpoint, and sending
// thinking.type to a service that does not accept it makes it reject the whole request - MiniMax
// answers "model requires adaptive thinking" and the suggestion never comes back.
enum class ChatVendor
{
    Other,
    DeepSeek,
    SiliconFlow,
    Groq,
    OpenAI
};

ChatVendor VendorFromChatEndpoint(std::string_view endpoint);

// The vendor that owns the endpoint, or ChatVendor::Other when the label says something the
// endpoint does not. Used to keep DeepSeek/SiliconFlow fields off foreign endpoints.
ChatVendor VendorForRequest(std::string_view provider, std::string_view endpoint);

// Same question as UsesDeepSeekThinking, but resolved from the endpoint that will really be
// called, so a mislabelled slot cannot turn thinking on (or off) for the wrong service.
bool UsesDeepSeekThinking(std::string_view provider, std::string_view endpoint, std::string_view level);

// 旧润色探测（api_credential_test.cpp）用：原样返回 VoiceInputConfig::polish_model 这个临时字段。
std::string ResolvePolishModel(const VoiceInputConfig &config);
} // namespace VoiceInput
