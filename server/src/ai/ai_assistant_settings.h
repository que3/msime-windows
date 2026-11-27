#pragma once

#include "chat_protocol.h"

#include <array>
#include <string>
#include <string_view>

// AI 联想的配置规则：服务商槽位、输出格式策略、默认提示词和旧配置的迁移判定。配置层、请求构造和
// 设置宿主读同一份；全部是不联网的纯函数，只依赖 ChatProtocol。
namespace AiAssistant
{
// 服务商只有这两个，地址、模型、Token 都由用户填写并按服务商分槽保存：
// endpoint_<id> / model_<id> / token_<id>。没有任何内置的地址或模型。
inline constexpr std::array<std::string_view, 2> kProviderIds{ChatProtocol::kProviderOpenAi,
                                                              ChatProtocol::kProviderClaude};

inline std::string SlotKey(std::string_view field, std::string_view provider)
{
    return std::string(field) + "_" + std::string(provider);
}

inline constexpr int kMinCandidateLimit = 1;
inline constexpr int kMaxCandidateLimit = 10;
inline constexpr int kDefaultCandidateLimit = 3;

// 联想只要几个短候选，正文几十个 token 就够。上限留到 512 是给默认带思考的模型（内网常见的 Qwen3、
// DeepSeek-R1 一类）留出思考段的余量：上限只是封顶，不思考的模型照样几十个 token 就答完，不会变慢；
// 而上限太小时这类模型会在出正文之前把额度用完，表现成「怎么都不出候选」。跑偏时仍有超时兜底。
inline constexpr int kMaxOutputTokens = 512;

inline bool IsValidJsonMode(std::string_view mode)
{
    return mode == "auto" || mode == "force" || mode == "off";
}

inline std::string NormalizeJsonMode(std::string_view mode)
{
    return IsValidJsonMode(mode) ? std::string(mode) : std::string("auto");
}

// 请求里要不要带 response_format={"type":"json_object"}。它是 OpenAI 的扩展字段，不在兼容层的公共
// 子集里：LM Studio 只认 json_schema、vLLM 在不支持时回 400、Ollama 的 /v1 收下但不生效。地址是
// 用户填的，猜不出对面是哪一种，所以 auto 与 off 一样不带，只有用户明确选了 force 才带；Claude 的
// Messages API 没有这个字段，任何档位都不带。
inline bool UsesJsonObject(ChatProtocol::Kind kind, std::string_view json_mode)
{
    return kind == ChatProtocol::Kind::OpenAi && json_mode == "force";
}

// 联想此刻能不能用：总开关开着，当前服务商的地址能规范化成 http(s) 地址，模型已填。地址是用户填的，
// 没有可以回退的默认地址，所以三条缺一条都不联网。配置层（维护 DLL 读的那个内部开关）和请求侧共用。
inline bool IsUsable(bool enabled, std::string_view provider, std::string_view endpoint, std::string_view model)
{
    if (!enabled || model.empty())
        return false;
    return !ChatProtocol::NormalizeEndpoint(ChatProtocol::KindOfProvider(provider), endpoint).empty();
}

// 候选窗「AI 行」的选择方式（ai_assistant.row_select_mode）：
//   tab  ：AI 行可见时按 Tab 把焦点切到 AI 行，数字键、空格选 AI 行里的建议，再按 Tab 回到候选行；
//   ctrl ：Ctrl+Enter 上屏第一条，Ctrl+数字上屏第 N 条。
// 鼠标点击在两种方式下都能上屏。
inline constexpr char kRowSelectTab[] = "tab";
inline constexpr char kRowSelectCtrl[] = "ctrl";

inline bool IsValidRowSelectMode(std::string_view mode)
{
    return mode == kRowSelectTab || mode == kRowSelectCtrl;
}

inline std::string NormalizeRowSelectMode(std::string_view mode)
{
    return IsValidRowSelectMode(mode) ? std::string(mode) : std::string(kRowSelectTab);
}

// config.toml 的 [general] candidate_translations 该写成什么。官方 TSF DLL 自己读这个键：为 true 时它在候选窗
// 显示期间把 Ctrl+Enter / Ctrl+数字吃掉、当作候选键发给 Server。只有 ctrl 方式用得上这两组按键，而且联想
// 没法用时也没有 AI 行可选，所以其余情况一律 false，按键原样留给应用。
inline bool WantsRowCommitChords(bool usable, std::string_view row_select_mode)
{
    return usable && row_select_mode == kRowSelectCtrl;
}

inline bool IsValidPromptId(std::string_view id)
{
    return id == "custom_1" || id == "custom_2" || id == "custom_3";
}

// 默认提示词。只要模型意会到要做什么、尽快答出来就行，所以写得很短；输出约定
// {"candidates":[{"text":...}]} 是解析侧唯一依赖的东西。两份出厂模板的 [ai_assistant].prompt 与
// 这里逐字相同，tests/src/test_ai_assistant_request.cpp 钉住这一点。
inline constexpr char kDefaultPrompt[] =
    "你是拼音输入法的联想引擎。输入是 JSON：segmented_pinyin 是切分好的拼音，context 是上文，"
    "candidate_limit 是候选上限。\n"
    "结合上文猜用户想打的词句：每段拼音对应一个汉字；拼音明显是英文单词或术语时可给英文。\n"
    "只输出 JSON，不要解释：{\"candidates\":[{\"text\":\"候选一\"},{\"text\":\"候选二\"}]}\n"
    "按可能性从高到低，最多 candidate_limit 个；没把握就输出 {\"candidates\":[]}。";

// 实际发给模型的 system 提示词：当前槽位里的文本，空着（或只有空白）时用默认提示词。空槽位不能
// 变成一条空的 system 消息，否则模型只看到一段 JSON 输入，不知道要回什么。
inline std::string EffectivePrompt(std::string_view slot_text)
{
    return slot_text.find_first_not_of(" \t\r\n") == std::string_view::npos ? std::string(kDefaultPrompt)
                                                                            : std::string(slot_text);
}

// 旧版（上游）配置只有一组不分服务商的 endpoint / model / token，跟着当时选中的服务商走。升级后这组
// 值只在同时满足下面三条时整组搬进 openai 槽位，其余情况直接丢弃：
//   1. openai 槽位（地址、模型、Token）全空，用户在新版里填过的东西不被覆盖；
//   2. 旧 endpoint 是一个明确的 http(s) 地址；空串在旧版里表示「服务商默认地址」，新版没有默认地址；
//   3. 看得出这个地址是用户自己在用的：旧 Token 是真凭据，或者地址不是旧版出厂模板里的默认值。
//      没填过 Token、地址也没动过的出厂配置不搬，免得把一个用户从没填过的公网地址带进新配置。
inline bool ShouldAdoptLegacyEndpoint(std::string_view legacy_endpoint, bool openai_slots_empty,
                                      bool legacy_token_is_real, bool endpoint_differs_from_factory_default)
{
    if (!openai_slots_empty)
        return false;
    if (ChatProtocol::NormalizeEndpoint(ChatProtocol::Kind::OpenAi, legacy_endpoint).empty())
        return false;
    return legacy_token_is_real || endpoint_differs_from_factory_default;
}
} // namespace AiAssistant
