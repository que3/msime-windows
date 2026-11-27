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
    CustomToggle, // custom_toggle：按一下自定义快捷键开始，再按一下结束（chord 存在 hotkey_custom）
    CustomHold, // custom_hold：按住自定义快捷键录音，松开结束
};

// 出厂默认：单击鼠标中键开始、再单击结束。只影响新安装；已有用户的值按升级规则原样保留。
inline constexpr std::string_view kDefaultHotkeyMode = "mouse_middle_toggle";

// 八个取值，顺序即设置页单选组的顺序。
const std::vector<std::string_view> &HotkeyModeIds();
bool IsValidHotkeyMode(std::string_view id);
// 不认识的取值按默认的 ralt 处理。
HotkeyMode ParseHotkeyMode(std::string_view id);
std::string_view HotkeyModeId(HotkeyMode mode);
// 长按类方式（ralt / ctrl_win / rctrl_ralt / mouse_middle_hold / custom_hold）：空格锁定只对它们有效。
bool IsHoldHotkeyMode(HotkeyMode mode);
// 两种鼠标中键方式：要装 WH_MOUSE_LL。
bool IsMouseHotkeyMode(HotkeyMode mode);
// 两种自定义快捷键方式：快捷键本身存在 voice_input.hotkey_custom（voice_hotkey_chord.h）。
bool IsCustomHotkeyMode(HotkeyMode mode);

// ---- 文本润色 ----
// 润色的接口配置（服务商、地址、模型、Token、代理）在 [ai_service] 段，解析见 ai/ai_service_settings.h
// 的 AiService::Resolve。这里只剩提示词与请求体构造——提示词仍存在 [voice_input]。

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
// 包过的识别文本。线上形状按 kind 由 ChatProtocol::BuildBody 决定；model 来自 [ai_service] 的解析结果。
std::string BuildPolishRequestBody(ChatProtocol::Kind kind, const std::string &model, const VoiceInputConfig &config,
                                   const std::string &asr_text);
} // namespace VoiceInput
