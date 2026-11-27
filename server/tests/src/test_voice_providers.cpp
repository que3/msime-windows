#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "voice-input/voice_providers.h"
#include "tests/includes/test_framework.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>
#include <string>

// 录音触发方式是单选：六个取值一一对应，认不出的值落到默认的 ralt。
TEST_CASE(voice_hotkey_modes_round_trip)
{
    const auto &ids = VoiceInput::HotkeyModeIds();
    REQUIRE_EQ(ids.size(), std::size_t{8});
    std::set<VoiceInput::HotkeyMode> seen;
    for (const std::string_view id : ids)
    {
        REQUIRE(VoiceInput::IsValidHotkeyMode(id));
        const VoiceInput::HotkeyMode mode = VoiceInput::ParseHotkeyMode(id);
        REQUIRE(seen.insert(mode).second);
        REQUIRE_EQ(VoiceInput::HotkeyModeId(mode), id);
    }
    // 出厂默认（鼠标中键单击）必须是一个合法且在列表里的取值；它在列表中的位置不作约定。
    REQUIRE(VoiceInput::IsValidHotkeyMode(VoiceInput::kDefaultHotkeyMode));
    REQUIRE(std::find(ids.begin(), ids.end(), VoiceInput::kDefaultHotkeyMode) != ids.end());
    REQUIRE_EQ(std::string(VoiceInput::kDefaultHotkeyMode), std::string("mouse_middle_toggle"));
    REQUIRE_EQ(VoiceInputConfig().hotkey_mode, std::string(VoiceInput::kDefaultHotkeyMode));

    for (const char *unknown : {"", "RALT", "hotkey_ralt", "mouse_middle", "ctrl_f10"})
    {
        REQUIRE(!VoiceInput::IsValidHotkeyMode(unknown));
        REQUIRE(VoiceInput::ParseHotkeyMode(unknown) == VoiceInput::HotkeyMode::RAlt);
    }
}

TEST_CASE(voice_hotkey_modes_classify_hold_and_mouse)
{
    using VoiceInput::HotkeyMode;
    // 长按类：空格锁定只对它们有效。
    REQUIRE(VoiceInput::IsHoldHotkeyMode(HotkeyMode::RAlt));
    REQUIRE(VoiceInput::IsHoldHotkeyMode(HotkeyMode::CtrlWin));
    REQUIRE(VoiceInput::IsHoldHotkeyMode(HotkeyMode::RCtrlRAlt));
    REQUIRE(VoiceInput::IsHoldHotkeyMode(HotkeyMode::MouseMiddleHold));
    REQUIRE(VoiceInput::IsHoldHotkeyMode(HotkeyMode::CustomHold));
    REQUIRE(!VoiceInput::IsHoldHotkeyMode(HotkeyMode::CtrlF9));
    REQUIRE(!VoiceInput::IsHoldHotkeyMode(HotkeyMode::MouseMiddleToggle));
    REQUIRE(!VoiceInput::IsHoldHotkeyMode(HotkeyMode::CustomToggle));
    // 鼠标类：只有它们需要低级鼠标钩子。
    REQUIRE(VoiceInput::IsMouseHotkeyMode(HotkeyMode::MouseMiddleToggle));
    REQUIRE(VoiceInput::IsMouseHotkeyMode(HotkeyMode::MouseMiddleHold));
    for (const HotkeyMode mode : {HotkeyMode::RAlt, HotkeyMode::CtrlF9, HotkeyMode::CtrlWin, HotkeyMode::RCtrlRAlt,
                                  HotkeyMode::CustomToggle, HotkeyMode::CustomHold})
        REQUIRE(!VoiceInput::IsMouseHotkeyMode(mode));
    // 自定义类：两种自定义方式用 hotkey_custom 里的快捷键。
    REQUIRE(VoiceInput::IsCustomHotkeyMode(HotkeyMode::CustomToggle));
    REQUIRE(VoiceInput::IsCustomHotkeyMode(HotkeyMode::CustomHold));
    for (const HotkeyMode mode : {HotkeyMode::RAlt, HotkeyMode::CtrlF9, HotkeyMode::CtrlWin, HotkeyMode::RCtrlRAlt,
                                  HotkeyMode::MouseMiddleToggle, HotkeyMode::MouseMiddleHold})
        REQUIRE(!VoiceInput::IsCustomHotkeyMode(mode));
}

TEST_CASE(voice_placeholder_tokens_read_as_empty)
{
    REQUIRE(VoiceInput::IsPlaceholderToken(""));
    REQUIRE(VoiceInput::IsPlaceholderToken("<YOUR_POLISH_TOKEN_OPENAI>"));
    REQUIRE(VoiceInput::IsPlaceholderToken("FAKESECRET_q2r3s4t5u6v7w8x9y0z1"));
    REQUIRE(!VoiceInput::IsPlaceholderToken("sk-a-real-looking-token"));
    REQUIRE_EQ(VoiceInput::UsableToken("<YOUR_POLISH_TOKEN_OPENAI>"), std::string());
    REQUIRE_EQ(VoiceInput::UsableToken("sk-a-real-looking-token"), std::string("sk-a-real-looking-token"));
}

// 两种接口的请求体：system 是当前提示词，user 是包过的识别文本，不流式，max_tokens 随口述长度变化。
// kind 与 model 来自 [ai_service] 的解析（AiService::Resolve），提示词仍来自 [voice_input]。
TEST_CASE(voice_polish_request_body_per_protocol)
{
    VoiceInputConfig config;
    config.polish_prompt_id = "faithful";
    const std::string text = "明天下午三点开会";
    const std::string prompt = VoiceInput::ResolvePolishSystemPrompt(config);
    const int max_tokens = VoiceInput::PolishMaxTokens(text);

    const nlohmann::json openai =
        nlohmann::json::parse(VoiceInput::BuildPolishRequestBody(ChatProtocol::Kind::OpenAi, "qwen3", config, text));
    REQUIRE_EQ(openai.at("model").get<std::string>(), std::string("qwen3"));
    REQUIRE_EQ(openai.at("stream").get<bool>(), false);
    REQUIRE_EQ(openai.at("max_tokens").get<int>(), max_tokens);
    REQUIRE_EQ(openai.at("messages").size(), std::size_t{2});
    REQUIRE_EQ(openai.at("messages").at(0).at("role").get<std::string>(), std::string("system"));
    REQUIRE_EQ(openai.at("messages").at(0).at("content").get<std::string>(), prompt);
    REQUIRE_EQ(openai.at("messages").at(1).at("role").get<std::string>(), std::string("user"));
    REQUIRE_EQ(openai.at("messages").at(1).at("content").get<std::string>(),
               std::string("<asr_text>\n明天下午三点开会\n</asr_text>"));
    // 润色回复是纯文本，不要 JSON 模式；也没有任何厂商专属字段。
    REQUIRE(!openai.contains("response_format"));
    REQUIRE(!openai.contains("thinking"));
    REQUIRE(!openai.contains("enable_thinking"));
    REQUIRE(!openai.contains("system"));

    const nlohmann::json claude = nlohmann::json::parse(
        VoiceInput::BuildPolishRequestBody(ChatProtocol::Kind::Claude, "claude-model", config, text));
    REQUIRE_EQ(claude.at("model").get<std::string>(), std::string("claude-model"));
    REQUIRE_EQ(claude.at("stream").get<bool>(), false);
    REQUIRE_EQ(claude.at("max_tokens").get<int>(), max_tokens);
    REQUIRE_EQ(claude.at("system").get<std::string>(), prompt);
    REQUIRE_EQ(claude.at("messages").size(), std::size_t{1});
    REQUIRE_EQ(claude.at("messages").at(0).at("role").get<std::string>(), std::string("user"));
    REQUIRE_EQ(claude.at("messages").at(0).at("content").get<std::string>(),
               std::string("<asr_text>\n明天下午三点开会\n</asr_text>"));
}

TEST_CASE(voice_polish_max_tokens_scales_with_dictation_length)
{
    const int short_budget = VoiceInput::PolishMaxTokens("好");
    const int long_budget = VoiceInput::PolishMaxTokens(std::string(600, 'a'));
    // 留出推理模型先思考的余量：再短的口述也不会只给几个 token。
    REQUIRE(VoiceInput::PolishMaxTokens("") >= 512);
    REQUIRE(short_budget >= 512);
    REQUIRE(long_budget > short_budget);
    // 按字符算，不按字节算：一个汉字和一个字母占同样的预算。
    REQUIRE_EQ(VoiceInput::PolishMaxTokens("汉字"), VoiceInput::PolishMaxTokens("ab"));
    // 有上限：一段超长的口述不会要来一个天文数字的回复。
    REQUIRE(VoiceInput::PolishMaxTokens(std::string(1000000, 'a')) <= 8192);
}

TEST_CASE(voice_providers_use_builtin_prompt_until_overridden)
{
    VoiceInputConfig config;
    config.polish_prompt_id = "faithful";
    const std::string faithful = VoiceInput::ResolvePolishSystemPrompt(config);
    REQUIRE(faithful.find("校对") != std::string::npos);
    REQUIRE(faithful.find("<asr_text>") != std::string::npos);

    config.polish_prompt = "只用这一句。";
    REQUIRE_EQ(VoiceInput::ResolvePolishSystemPrompt(config), "只用这一句。");

    REQUIRE_EQ(VoiceInput::WrapAsrUserMessage("明天开会"), "<asr_text>\n明天开会\n</asr_text>");
}

TEST_CASE(voice_providers_empty_custom_falls_back_to_cleanup)
{
    VoiceInputConfig config;
    config.polish_prompt_id = "custom_2";
    config.polish_prompt.clear();
    config.polish_prompt_custom_2 = "第二个自定义提示词";
    REQUIRE_EQ(VoiceInput::ResolvePolishSystemPrompt(config), "第二个自定义提示词");
    config.polish_prompt_custom_2.clear();
    const std::string prompt = VoiceInput::ResolvePolishSystemPrompt(config);
    REQUIRE(prompt.find("整理助手") != std::string::npos);
}

TEST_CASE(voice_polish_prompt_ids)
{
    for (const char *id : {"cleanup", "faithful", "zh2en", "casual", "custom_1", "custom_2", "custom_3"})
        REQUIRE(VoiceInput::IsValidPolishPromptId(id));
    for (const char *id : {"", "custom", "custom_4", "Cleanup"})
        REQUIRE(!VoiceInput::IsValidPolishPromptId(id));
    REQUIRE_EQ(VoiceInput::BuiltinPolishPromptPresets().size(), std::size_t{4});
}
