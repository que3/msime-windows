// 在线服务配置：语音输入（本地模型、录音触发方式、润色槽位）、AI 联想，和这些服务共用的网络代理。
#include "config/ime_config_internal.h"
#include <algorithm>
#include <cctype>
#include <mutex>
#include <shared_mutex>
#include <string>
#include "ai/ai_assistant_settings.h"
#include "ai/chat_protocol.h"
#include "voice-input/local_asr_catalog.h"
#include "voice-input/voice_hotkey_chord.h"
#include "voice-input/voice_providers.h"

using namespace ime_config_detail;

VoiceInputConfig GetConfiguredVoiceInput()
{
    return SnapshotVoiceInput();
}

bool SetConfiguredVoiceInputString(const std::string &key, const std::string &value)
{
    if (key == "hotkey_mode" && !VoiceInput::IsValidHotkeyMode(value))
        return false;
    // 自定义快捷键串：空串（清空 / 还没设）允许；非空必须能解析成合法组合键（语法层面）。能不能用作语音
    // 快捷键（有没有带修饰键、有没有冲突）由设置页在录入时判断，这里只挡住写不回来的畸形串。
    if (key == "hotkey_custom" && !value.empty() && !VoiceHotkeyChord::Parse(value).has_value())
        return false;
    if (key == "language" && value != "zh-cn" && value != "en" && value != "auto")
        return false;
    if (key == "commit_mode" && value != "tsf" && value != "sendinput" && value != "ctrl_v" && value != "live")
        return false;
    if (key == "polish_prompt_id" && !VoiceInput::IsValidPolishPromptId(value))
        return false;

    if (key == "local_asr_model_dir")
    {
        // 空串 = 回到默认目录；否则必须是绝对路径。只换「去哪里找」，不搬运已有模型。
        const std::string directory = NormalizeVoiceModelDirectory(value);
        if (directory.empty() && value.find_first_not_of(" \t\r\n") != std::string::npos)
            return false;
        if (!WriteConfiguredValue("voice_input", key, EscapeTomlBasicString(directory)))
            return false;
        local_asr::SetRootOverride(VoiceModelDirectoryPath(directory));
        std::unique_lock<std::shared_mutex> lock(g_voice_input_mutex);
        g_voice_input.local_asr_model_dir = directory;
        return true;
    }

    std::string VoiceInputConfig::*target = nullptr;
    if (key == "hotkey_mode")
        target = &VoiceInputConfig::hotkey_mode;
    else if (key == "hotkey_custom")
        target = &VoiceInputConfig::hotkey_custom;
    else if (key == "local_asr_model")
        target = &VoiceInputConfig::local_asr_model;
    else if (key == "polish_prompt_id")
        target = &VoiceInputConfig::polish_prompt_id;
    else if (key == "polish_prompt")
        target = &VoiceInputConfig::polish_prompt;
    else if (key == "polish_prompt_custom_1")
        target = &VoiceInputConfig::polish_prompt_custom_1;
    else if (key == "polish_prompt_custom_2")
        target = &VoiceInputConfig::polish_prompt_custom_2;
    else if (key == "polish_prompt_custom_3")
        target = &VoiceInputConfig::polish_prompt_custom_3;
    else if (key == "language")
        target = &VoiceInputConfig::language;
    else if (key == "commit_mode")
        target = &VoiceInputConfig::commit_mode;
    else if (key == "input_device_id")
        target = &VoiceInputConfig::input_device_id;
    else if (key == "input_device_name")
        target = &VoiceInputConfig::input_device_name;
    if (!target || !WriteConfiguredValue("voice_input", key, EscapeTomlBasicString(value)))
        return false;
    {
        std::unique_lock<std::shared_mutex> lock(g_voice_input_mutex);
        g_voice_input.*target = value;
    }
    if (key == "polish_prompt_custom_1")
    {
        WriteConfiguredValue("voice_input", "polish_prompt", EscapeTomlBasicString(""));
        std::unique_lock<std::shared_mutex> lock(g_voice_input_mutex);
        g_voice_input.polish_prompt.clear();
    }
    return true;
}

bool SetConfiguredVoiceInputBool(const std::string &key, bool value)
{
    bool VoiceInputConfig::*target = nullptr;
    if (key == "voice_input")
        target = &VoiceInputConfig::enabled;
    else if (key == "hotkey_hold_space_lock")
        target = &VoiceInputConfig::hotkey_hold_space_lock;
    else if (key == "start_sound")
        target = &VoiceInputConfig::start_sound;
    else if (key == "end_sound")
        target = &VoiceInputConfig::end_sound;
    else if (key == "mute_system_audio")
        target = &VoiceInputConfig::mute_system_audio;
    else if (key == "notification_sound")
    {
        // Accept settings pages from older installations during a rolling update.
        if (!WriteConfiguredValue("voice_input", key, value ? "true" : "false"))
            return false;
        std::unique_lock<std::shared_mutex> lock(g_voice_input_mutex);
        g_voice_input.start_sound = value;
        g_voice_input.end_sound = value;
        return true;
    }
    else if (key == "polish_text")
        target = &VoiceInputConfig::polish_text;
    else if (key == "stream_inline_preedit")
        target = &VoiceInputConfig::stream_inline_preedit;
    if (!target || !WriteConfiguredValue("voice_input", key, value ? "true" : "false"))
        return false;
    std::unique_lock<std::shared_mutex> lock(g_voice_input_mutex);
    g_voice_input.*target = value;
    return true;
}

const AiAssistantConfig &GetConfiguredAiAssistant()
{
    return g_ai_assistant;
}

AiServiceConfig GetConfiguredAiService()
{
    return SnapshotAiService();
}

namespace
{
std::string TrimAiServiceValue(const std::string &value)
{
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    return value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
}

// 写一个服务商槽位（endpoint_<id> / model_<id> / token_<id>）。值按用户填的原样落盘，没有默认值可回退；
// 文件写成功后再更新内存快照。WriteConfiguredValue 会做文件 I/O 和跨进程等待，绝不能握着写锁跑。
bool WriteAiServiceSlot(const std::string &provider, const std::string &field, const std::string &value)
{
    if (!ChatProtocol::IsKnownProvider(provider) || (field != "endpoint" && field != "model" && field != "token"))
        return false;
    const std::string id = ChatProtocol::NormalizeProvider(provider);
    const std::string stored = TrimAiServiceValue(value);
    if (!WriteConfiguredValue("ai_service", AiAssistant::SlotKey(field, id), EscapeTomlBasicString(stored)))
        return false;
    std::unique_lock<std::shared_mutex> lock(g_ai_service_mutex);
    auto *slots = field == "endpoint" ? &g_ai_service.endpoints
                  : field == "model"  ? &g_ai_service.models
                                      : &g_ai_service.tokens;
    (*slots)[id] = field == "token" ? ChatProtocol::UsableToken(stored) : stored;
    return true;
}
} // namespace

bool SetConfiguredAiServiceString(const std::string &key, const std::string &value)
{
    if (key == "provider")
    {
        if (!ChatProtocol::IsKnownProvider(value))
            return false;
        const std::string provider = ChatProtocol::NormalizeProvider(value);
        if (!WriteConfiguredValue("ai_service", key, EscapeTomlBasicString(provider)))
            return false;
        std::unique_lock<std::shared_mutex> lock(g_ai_service_mutex);
        g_ai_service.provider = provider;
        return true;
    }
    if (key == "proxy_mode")
    {
        if (!ChatProtocol::IsValidProxyMode(value) ||
            !WriteConfiguredValue("ai_service", key, EscapeTomlBasicString(value)))
            return false;
        std::unique_lock<std::shared_mutex> lock(g_ai_service_mutex);
        g_ai_service.proxy_mode = value;
        return true;
    }
    // 不带服务商后缀的 endpoint / model / token 写当前服务商的槽位。
    if (key == "endpoint" || key == "model" || key == "token")
    {
        std::string current;
        {
            std::shared_lock<std::shared_mutex> lock(g_ai_service_mutex);
            current = g_ai_service.provider;
        }
        return WriteAiServiceSlot(current, key, value);
    }
    for (const char *field : {"endpoint", "model", "token"})
    {
        const std::string prefix = std::string(field) + "_";
        if (key.rfind(prefix, 0) == 0)
            return WriteAiServiceSlot(key.substr(prefix.size()), field, value);
    }
    return false;
}

bool SetConfiguredAiServiceProviderValue(std::string_view provider, std::string_view field, const std::string &value)
{
    return WriteAiServiceSlot(std::string(provider), std::string(field), value);
}

std::string NormalizeNetworkProxyServer(const std::string &value)
{
    const auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    const auto begin = std::find_if(value.begin(), value.end(), not_space);
    const auto end = std::find_if(value.rbegin(), value.rend(), not_space).base();
    std::string text = begin < end ? std::string(begin, end) : std::string();
    std::string lowered = text;
    for (char &ch : lowered)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (lowered.rfind("http://", 0) == 0)
        text.erase(0, std::string("http://").size());
    else if (lowered.find("://") != std::string::npos)
        return {};
    while (!text.empty() && text.back() == '/')
        text.pop_back();

    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == text.size())
        return {};
    const std::string host = text.substr(0, colon);
    const std::string port = text.substr(colon + 1);
    if (port.size() > 5 || !std::all_of(port.begin(), port.end(), [](unsigned char ch) { return std::isdigit(ch); }))
        return {};
    const int port_number = std::stoi(port);
    if (port_number < 1 || port_number > 65535)
        return {};
    // 方括号 IPv6 字面量或主机名/IPv4；不收用户名密码（WinHTTP 的命名代理不认 user:pass@）。
    const bool bracketed = host.size() > 2 && host.front() == '[' && host.back() == ']' &&
                           std::all_of(host.begin() + 1, host.end() - 1,
                                       [](unsigned char ch) { return std::isxdigit(ch) || ch == ':' || ch == '.'; });
    const bool plain = std::all_of(host.begin(), host.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '.' || ch == '-' || ch == '_';
    });
    if (!bracketed && !plain)
        return {};
    return host + ":" + std::to_string(port_number);
}

NetworkProxyConfig GetConfiguredNetworkProxy()
{
    std::lock_guard<std::mutex> lock(g_network_proxy_mutex);
    return g_network_proxy;
}

bool SetConfiguredNetworkString(const std::string &key, const std::string &value)
{
    std::string stored;
    if (key == "proxy_mode")
    {
        if (value != "system" && value != "none" && value != "custom")
            return false;
        stored = value;
    }
    else if (key == "proxy_server")
    {
        // 留空是合法的「未填写」；非空但解析不出 host:port 的一律拒绝，不把坏值写进配置。
        const bool blank = value.find_first_not_of(" \t") == std::string::npos;
        stored = blank ? std::string() : NormalizeNetworkProxyServer(value);
        if (!blank && stored.empty())
            return false;
    }
    else
    {
        return false;
    }
    if (!WriteConfiguredValue("network", key, EscapeTomlBasicString(stored)))
        return false;
    std::lock_guard<std::mutex> lock(g_network_proxy_mutex);
    (key == "proxy_mode" ? g_network_proxy.mode : g_network_proxy.server) = stored;
    return true;
}

namespace ime_config_detail
{
bool SyncCandidateRowCommitChords()
{
    const bool wanted =
        AiAssistant::WantsRowCommitChords(AiAssistant::IsUsable(g_ai_assistant.enabled, g_ai_assistant.provider,
                                                                g_ai_assistant.endpoint, g_ai_assistant.model),
                                          g_ai_assistant.row_select_mode);
    if (wanted == g_candidate_row_commit_chords)
        return true;
    if (!WriteConfiguredValue("general", "candidate_translations", wanted ? "true" : "false"))
        return false;
    g_candidate_row_commit_chords = wanted;
    return true;
}
} // namespace ime_config_detail

namespace
{
std::string TrimAiValue(const std::string &value)
{
    const size_t begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    return value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
}

// 写一个服务商槽位（endpoint_<id> / model_<id> / token_<id>）。值按用户填的原样落盘，没有默认值可回退：
// 清空就是清空，地址空着的服务商不会发请求。
bool WriteAiAssistantSlot(const std::string &provider, const std::string &field, const std::string &value)
{
    auto *slots = field == "endpoint" ? &g_ai_assistant.endpoints
                  : field == "model"  ? &g_ai_assistant.models
                  : field == "token"  ? &g_ai_assistant.tokens
                                      : nullptr;
    if (!slots || !ChatProtocol::IsKnownProvider(provider))
        return false;
    const std::string id = ChatProtocol::NormalizeProvider(provider);
    const std::string stored = TrimAiValue(value);
    if (!WriteConfiguredValue("ai_assistant", AiAssistant::SlotKey(field, id), EscapeTomlBasicString(stored)))
        return false;
    (*slots)[id] = field == "token" ? ChatProtocol::UsableToken(stored) : stored;
    ResolveAiAssistantActiveSlots();
    SyncCandidateRowCommitChords();
    return true;
}

bool ApplyAiAssistantString(const std::string &key, const std::string &value)
{
    if (key == "provider")
    {
        // 只接受现有的两个 id。旧配置里别的服务商名在加载时归一，不能再从这里写回去。
        if (!ChatProtocol::IsKnownProvider(value))
            return false;
        const std::string provider = ChatProtocol::NormalizeProvider(value);
        if (!WriteConfiguredValue("ai_assistant", key, EscapeTomlBasicString(provider)))
            return false;
        g_ai_assistant.provider = provider;
        ResolveAiAssistantActiveSlots();
        SyncCandidateRowCommitChords();
        return true;
    }
    if (key == "row_select_mode")
    {
        if (!AiAssistant::IsValidRowSelectMode(value) ||
            !WriteConfiguredValue("ai_assistant", key, EscapeTomlBasicString(value)))
            return false;
        g_ai_assistant.row_select_mode = value;
        SyncCandidateRowCommitChords();
        return true;
    }
    if (key == "proxy_mode")
    {
        // AI 联想自己的代理选择：none 直连 | global 跟随全局，与 DLL 的 candidate_translations 无关。
        if (!ChatProtocol::IsValidProxyMode(value) ||
            !WriteConfiguredValue("ai_assistant", key, EscapeTomlBasicString(value)))
            return false;
        g_ai_assistant.proxy_mode = value;
        return true;
    }
    // 不带服务商后缀的 endpoint / model / token 写当前服务商的槽位。
    if (key == "endpoint" || key == "model" || key == "token")
        return WriteAiAssistantSlot(g_ai_assistant.provider, key, value);
    for (const char *field : {"endpoint", "model", "token"})
    {
        const std::string prefix = std::string(field) + "_";
        if (key.rfind(prefix, 0) == 0)
            return WriteAiAssistantSlot(key.substr(prefix.size()), field, value);
    }

    if (key == "json_mode" && !AiAssistant::IsValidJsonMode(value))
        return false;
    if (key == "prompt_id" && !AiAssistant::IsValidPromptId(value))
        return false;
    std::string *target = nullptr;
    if (key == "json_mode")
        target = &g_ai_assistant.json_mode;
    else if (key == "prompt_id")
        target = &g_ai_assistant.prompt_id;
    else if (key == "prompt_custom_1" || key == "prompt")
        target = &g_ai_assistant.prompt_custom_1;
    else if (key == "prompt_custom_2")
        target = &g_ai_assistant.prompt_custom_2;
    else if (key == "prompt_custom_3")
        target = &g_ai_assistant.prompt_custom_3;
    if (!target || !WriteConfiguredValue("ai_assistant", key, EscapeTomlBasicString(value)))
        return false;
    *target = value;
    // prompt 键只是「自定义一」的出厂内容。用户改过自定义一之后把它清空，否则清空自定义一时
    // 出厂内容会在下次加载时又冒出来。
    if (key == "prompt_custom_1")
        WriteConfiguredValue("ai_assistant", "prompt", EscapeTomlBasicString(""));
    ResolveAiAssistantPrompt();
    return true;
}
} // namespace

bool SetConfiguredAiAssistantString(const std::string &key, const std::string &value)
{
    return ApplyAiAssistantString(key, value);
}

bool SetConfiguredAiAssistantProviderValue(std::string_view provider, std::string_view field, const std::string &value)
{
    return WriteAiAssistantSlot(std::string(provider), std::string(field), value);
}

bool SetConfiguredAiAssistantBool(const std::string &key, bool value)
{
    if (key != "enabled" || !WriteConfiguredValue("ai_assistant", key, value ? "true" : "false"))
        return false;
    g_ai_assistant.enabled = value;
    SyncCandidateRowCommitChords();
    return true;
}

bool SetConfiguredAiAssistantInt(const std::string &key, int value)
{
    if (key != "candidate_limit" || value < AiAssistant::kMinCandidateLimit ||
        value > AiAssistant::kMaxCandidateLimit || !WriteConfiguredValue("ai_assistant", key, std::to_string(value)))
        return false;
    g_ai_assistant.candidate_limit = value;
    return true;
}
