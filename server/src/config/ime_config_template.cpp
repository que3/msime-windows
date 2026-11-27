// 升级时以安装包出厂模板为骨架重建用户配置：模板合并、凭证兜底重放、损坏配置的留证与抢救，
// 以及旧 ACP 乱码目录的配置找回。
#include "config/ime_config_internal.h"
#include <fmt/xchar.h>
#include <Windows.h>
#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include "ai/ai_assistant_settings.h"
#include "ai/chat_protocol.h"
#include "voice-input/voice_providers.h"

using namespace ime_config_detail;

namespace
{
// 剥掉单行 TOML 字符串两侧的引号。凭证值从不跨行，够用了。
std::string UnquoteTomlScalar(const std::string &value)
{
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
    {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

// 用户是否真的填过这个凭证：区别于出厂占位符（<YOUR_...> / FAKESECRET_ / 空）。assignment_id 为
// MakeTomlAssignmentId 生成的 "section\x01key"。
bool AssignmentHoldsRealCredential(const std::string &assignment_id, const std::string &raw_value)
{
    const size_t separator = assignment_id.find('\x01');
    const std::string key = separator == std::string::npos ? assignment_id : assignment_id.substr(separator + 1);
    if (!IsCredentialKey(key))
    {
        return false;
    }
    return !VoiceInput::IsPlaceholderToken(UnquoteTomlScalar(raw_value));
}

// 已移除的在线翻译服务各自的配置分节。里面的凭证不再有任何功能读取，升级合并时随整节一起丢弃，
// 不靠下面的凭证兜底重放回新配置。
bool IsRemovedServiceSection(const std::string &section)
{
    static const std::set<std::string> kSections = {"tencent_tmt", "aliyun_mt", "niutrans", "custom_translation"};
    return kSections.count(section) != 0;
}

// 把用户填过真值的凭证逐条重放到 text 上：有键改值，无键则在其分节里插入。幂等——重放已经等于
// 目标值的凭证不改变结果。既给正常合并兜底（新模板漏掉某个凭证键的模板漂移），也给损坏配置的抢救
// 路径兜底（整体合并失败、只能回退到出厂模板时，仍保住 token）。
std::string ReapplyRealCredentials(std::string text, const std::map<std::string, std::string> &user_values)
{
    for (const auto &entry : user_values)
    {
        if (!AssignmentHoldsRealCredential(entry.first, entry.second))
        {
            continue;
        }
        const size_t separator = entry.first.find('\x01');
        const std::string section = separator == std::string::npos ? std::string() : entry.first.substr(0, separator);
        if (IsRemovedServiceSection(section))
        {
            continue;
        }
        const std::string key = separator == std::string::npos ? entry.first : entry.first.substr(separator + 1);
        if (!ReplaceTomlValuePreservingFormatting(text, section, key, entry.second))
        {
            InsertTomlValuePreservingFormatting(text, section, key, entry.second);
        }
    }
    return text;
}

// AI 联想的服务商只剩 openai / claude，旧版那组不分服务商的 endpoint / model / token 已经不在模板里，
// 合并时会随旧键一起丢掉。满足 AiAssistant::ShouldAdoptLegacyEndpoint 时先把它们整组搬进 openai 槽位；
// 已经不存在的服务商 id 不带过来，让模板里的 openai 生效。旧 token 键本身仍按凭证兜底原样留在文件里。
void MigrateLegacyAiAssistant(std::map<std::string, std::string> &user_values,
                              const std::map<std::string, std::string> &baseline_values)
{
    const auto id = [](const std::string &key) { return MakeTomlAssignmentId("ai_assistant", key); };
    const auto text = [&](const std::string &key) {
        const auto found = user_values.find(id(key));
        return found == user_values.end() ? std::string() : UnquoteTomlScalar(found->second);
    };
    const auto provider = user_values.find(id("provider"));
    if (provider != user_values.end() && !ChatProtocol::IsKnownProvider(UnquoteTomlScalar(provider->second)))
        user_values.erase(provider);

    const auto legacy_endpoint = user_values.find(id("endpoint"));
    if (legacy_endpoint == user_values.end())
        return;
    const bool openai_slots_empty = text("endpoint_openai").empty() && text("model_openai").empty() &&
                                    ChatProtocol::UsableToken(text("token_openai")).empty();
    const auto legacy_token = user_values.find(id("token"));
    const bool token_is_real =
        legacy_token != user_values.end() && AssignmentHoldsRealCredential(id("token"), legacy_token->second);
    // 没有基线就分不清地址是不是出厂默认值，按「没改过」算。
    const auto baseline_endpoint = baseline_values.find(id("endpoint"));
    const bool differs_from_factory_default =
        baseline_endpoint != baseline_values.end() && baseline_endpoint->second != legacy_endpoint->second;
    if (!AiAssistant::ShouldAdoptLegacyEndpoint(UnquoteTomlScalar(legacy_endpoint->second), openai_slots_empty,
                                                token_is_real, differs_from_factory_default))
        return;
    user_values[id("endpoint_openai")] = legacy_endpoint->second;
    if (const auto legacy_model = user_values.find(id("model")); legacy_model != user_values.end())
        user_values[id("model_openai")] = legacy_model->second;
    if (token_is_real)
        user_values[id("token_openai")] = legacy_token->second;
}

// 语音润色的接口配置从 [voice_input] 的 polish_* 搬到了新段 [ai_service]（与会议纪要总结共用）。排在
// LegacyVoiceInputMigration 之后：上游旧格式先被折算成 polish_*_openai，这里再把 polish_* 搬进 ai_service。
// 旧键有值就原样搬（Token 的密文/明文字面量原样搬，不在这里解密），然后从 user_values 里删掉旧键——
// 它们已不在新模板里，留着会让凭证重放把 Token 又插回 [voice_input]。用户已有的值一个都不丢。
void MigrateLegacyAiService(std::map<std::string, std::string> &user_values)
{
    const auto voice_id = [](const std::string &key) { return MakeTomlAssignmentId("voice_input", key); };
    const auto ai_id = [](const std::string &key) { return MakeTomlAssignmentId("ai_service", key); };
    const auto adopt = [&](const std::string &ai_key, const std::string &voice_key) {
        const auto src = user_values.find(voice_id(voice_key));
        if (src == user_values.end())
            return;
        const std::string literal = src->second;
        user_values.erase(src);
        // ai_service 槽位已有非空值时以新段为准（用户在新页填过），其余情况采纳旧值。
        const auto dst = user_values.find(ai_id(ai_key));
        const bool dst_empty = dst == user_values.end() || UnquoteTomlScalar(dst->second).empty();
        if (dst_empty)
            user_values[ai_id(ai_key)] = literal;
    };
    adopt("provider", "polish_provider");
    adopt("proxy_mode", "polish_proxy_mode");
    for (const std::string_view provider : AiAssistant::kProviderIds)
    {
        const std::string id(provider);
        adopt("endpoint_" + id, "polish_endpoint_" + id);
        adopt("model_" + id, "polish_model_" + id);
        adopt("token_" + id, "polish_token_" + id);
    }
}

// 以新模板为骨架（注释、分节顺序、新增项都来自新版），只把用户改过的值填回去。
std::string MergeTomlIntoTemplate(const std::string &template_text, std::map<std::string, std::string> user_values,
                                  const std::map<std::string, std::string> &baseline_values)
{
    const auto fallback_id = MakeTomlAssignmentId("appearance", "fallback_fonts");
    if (!user_values.empty() && user_values.find(fallback_id) == user_values.end())
    {
        const auto font = user_values.find(MakeTomlAssignmentId("appearance", "font"));
        const auto default_font = user_values.find(MakeTomlAssignmentId("appearance", "default_font"));
        user_values[fallback_id] = "[" + (font == user_values.end() ? "\"Noto Sans SC\"" : font->second) + ", " +
                                   (default_font == user_values.end() ? "\"Microsoft YaHei\"" : default_font->second) +
                                   "]";
    }
    // 语音输入的旧键（四个独立的快捷键开关、单槽润色地址与旧服务商 Token）已不在模板里，会被丢弃：
    // 先折算成新键。退役的凭证（云端识别 Token 等）从用户值里拿掉，免得被下面的凭证重放插回新配置。
    {
        const LegacyVoiceMigration voice = LegacyVoiceInputMigration(user_values);
        for (const auto &update : voice.updates)
        {
            user_values[update.first] = update.second;
        }
        for (const std::string &retired : voice.retired_credentials)
        {
            user_values.erase(retired);
        }
        // 折算完上游旧格式后，把 [voice_input] 的 polish_* 接口配置搬进 [ai_service]。
        MigrateLegacyAiService(user_values);
    }
    // Shift+U 由 Unicode 码位输入改成了部件拆字反查，开关从 utility.unicode_mode 改名为
    // utility.radical_mode。旧键已不在模板里、会被丢弃：关掉过它的用户（Shift+U 直接打大写 U）
    // 升级后不能被悄悄重新打开。
    const auto radical_mode_id = MakeTomlAssignmentId("utility", "radical_mode");
    const auto unicode_mode = user_values.find(MakeTomlAssignmentId("utility", "unicode_mode"));
    if (unicode_mode != user_values.end() && user_values.find(radical_mode_id) == user_values.end())
    {
        user_values[radical_mode_id] = unicode_mode->second;
    }
    // [general] candidate_translations 现在是 Server 内部维护的键（见 NeutralizeRemovedFeatureConfig），
    // 用户旧配置里的值不带进新配置，跟模板走。
    user_values.erase(MakeTomlAssignmentId("general", "candidate_translations"));
    // 顿号自定义加 / 时，老配置里没有这个键：升级用户保持原来只有 \ 出顿号，/ 默认开只给新装用户。
    const auto enumeration_comma_slash_id = MakeTomlAssignmentId("input", "enumeration_comma_slash");
    if (!user_values.empty() && user_values.find(enumeration_comma_slash_id) == user_values.end())
    {
        user_values[enumeration_comma_slash_id] = "false";
    }
    MigrateLegacyAiAssistant(user_values, baseline_values);
    struct ValuePatch
    {
        size_t begin;
        size_t end;
        std::string value;
    };
    std::vector<ValuePatch> patches;

    ForEachTomlAssignment(
        template_text, [&](const std::string &section, const std::string &key, size_t value_begin, size_t value_end) {
            const std::string id = MakeTomlAssignmentId(section, key);
            const auto user = user_values.find(id);
            if (user == user_values.end())
            {
                // 新版新增的键：用户配置里没有，保留模板里的新默认值。
                return;
            }
            // 凭据键的占位值不算「用户设过的值」：用户从没填过这个 Token（文件里还是 <YOUR_...> /
            // FAKESECRET_ / 空），就跟随新模板，不把旧占位符粘住。真凭据照常保留（这里保留，下面的
            // ReapplyRealCredentials 也会兜底），模板漂移漏了某个凭据键时仍不会丢。
            if (IsCredentialKey(key) && !AssignmentHoldsRealCredential(id, user->second))
            {
                return;
            }
            // 其余键：升级不改用户已有的设置（SPEC2 §5）——用户配置里已有、新版也还有的键，值原样保留，
            // 不管它是不是等于旧版默认值，也不因为新版默认值变了而跟着变。失效的取值（选项被删）由加载时的
            // 校验回退到新默认，不在这里翻写文件。sunset 的键（模板里已没有）在上面随旧键一起丢弃或折算成新键。
            patches.push_back({value_begin, value_end, user->second});
        });

    std::string merged = template_text;
    for (auto patch = patches.rbegin(); patch != patches.rend(); ++patch)
    {
        merged.replace(patch->begin, patch->end - patch->begin, patch->value);
    }
    return ReapplyRealCredentials(std::move(merged), user_values);
}

std::filesystem::path AcpDecodedUtf8Path(const std::filesystem::path &wide_path)
{
    try
    {
        return std::filesystem::path(wide_path.u8string());
    }
    catch (...)
    {
        return {};
    }
}

// 把一份解析不过的 config.toml 原样留证到 config.toml.corrupt-<时间戳>，方便事后排查到底是什么
// 字符破坏了 TOML，也给用户一个手工找回的机会。备份失败不影响后续流程。
void BackupCorruptConfig(const std::string &corrupt_text)
{
    SYSTEMTIME now{};
    GetLocalTime(&now);
    const std::wstring name = fmt::format(L"config.toml.corrupt-{:04}{:02}{:02}-{:02}{:02}{:02}", now.wYear, now.wMonth,
                                          now.wDay, now.wHour, now.wMinute, now.wSecond);
    WriteFileBytes(g_config_path.parent_path() / name, corrupt_text);
}
} // namespace

namespace
{
// TOML 字面量解成字符串 / 布尔；类型不对或解析不了返回 nullopt。
std::optional<std::string> TomlStringLiteral(const std::string &literal)
{
    try
    {
        const toml::table parsed = toml::parse("v = " + literal);
        return parsed["v"].value<std::string>();
    }
    catch (const toml::parse_error &)
    {
        return std::nullopt;
    }
}

std::optional<bool> TomlBoolLiteral(const std::string &literal)
{
    try
    {
        const toml::table parsed = toml::parse("v = " + literal);
        return parsed["v"].value<bool>();
    }
    catch (const toml::parse_error &)
    {
        return std::nullopt;
    }
}

std::string TrimAsciiSpace(std::string value)
{
    const size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

std::string AsciiLower(std::string value)
{
    for (char &ch : value)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return value;
}

// 旧版各润色服务商在 polish_model 留空时实际请求的模型。只在迁移时用一次：旧配置里模型留空是
// 「跟随该服务商的默认」，搬进新槽位时必须把它写实，否则原本好用的润色会因为模型为空而不再发请求。
std::string LegacyPolishDefaultModel(const std::string &provider)
{
    static const std::map<std::string, std::string> kModels = {
        {"siliconflow", "Qwen/Qwen3-8B"},
        {"openai", "gpt-4o-mini"},
        {"deepseek", "deepseek-v4-flash"},
        {"groq", "llama-3.3-70b-versatile"},
        {"minimax", "MiniMax-M3.1-Flash-Preview"},
        {"moonshot", "kimi-k2-0905-preview"},
        {"zhipu", "glm-4-flash"},
        {"dashscope", "qwen-plus"},
        {"volcengine", "doubao-seed-1.6-flash"},
        {"openrouter", "openrouter/auto"},
    };
    const auto found = kModels.find(provider);
    return found == kModels.end() ? std::string() : found->second;
}

// 已经退役的 [voice_input] 凭证键：云端识别的 App Key / Token，以及旧润色服务商（openai / claude 以外）的
// Token 槽位。polish_token_openai / polish_token_claude 由 MigrateLegacyAiService 搬进 [ai_service]，不在这里退役。
bool IsRetiredVoiceCredentialKey(const std::string &key)
{
    if (key == "asr_app_key" || key == "asr_token" || key == "polish_token" || key.rfind("asr_token_", 0) == 0)
        return true;
    const std::string prefix = "polish_token_";
    return key.rfind(prefix, 0) == 0 && !ChatProtocol::IsKnownProvider(key.substr(prefix.size()));
}
} // namespace

namespace ime_config_detail
{
LegacyVoiceMigration LegacyVoiceInputMigration(const std::map<std::string, std::string> &values)
{
    LegacyVoiceMigration migration;
    const std::string section = "voice_input";
    const auto literal_of = [&](const std::string &key) -> const std::string * {
        const auto found = values.find(MakeTomlAssignmentId(section, key));
        return found == values.end() ? nullptr : &found->second;
    };
    const auto string_of = [&](const std::string &key) {
        const std::string *literal = literal_of(key);
        return literal ? TrimAsciiSpace(TomlStringLiteral(*literal).value_or(std::string())) : std::string();
    };
    const auto set = [&](const std::string &key, const std::string &literal) {
        migration.updates[MakeTomlAssignmentId(section, key)] = literal;
    };

    // 快捷键：旧版是四个可以同时打开的开关，新版只能选一种。按 ralt > ctrl_f9 > ctrl_win > rctrl_ralt
    // 取第一个打开的；缺的键按旧版默认值算。四个全关的旧配置没有对应的新取值，落到默认的 ralt。
    if (!literal_of("hotkey_mode"))
    {
        struct LegacyHotkey
        {
            const char *key;
            const char *mode;
            bool default_on;
        };
        static const LegacyHotkey kLegacyHotkeys[] = {
            {"hotkey_ralt", "ralt", true},
            {"hotkey_ctrl_f9", "ctrl_f9", true},
            {"hotkey_ctrl_win", "ctrl_win", false},
            {"hotkey_rctrl_ralt", "rctrl_ralt", false},
        };
        bool any_present = false;
        std::string chosen;
        for (const LegacyHotkey &hotkey : kLegacyHotkeys)
        {
            const std::string *literal = literal_of(hotkey.key);
            any_present = any_present || literal != nullptr;
            const bool on = literal ? TomlBoolLiteral(*literal).value_or(hotkey.default_on) : hotkey.default_on;
            if (on && chosen.empty())
                chosen = hotkey.mode;
        }
        // 四个全关的旧配置没有对应的新取值：不写 hotkey_mode，让模板默认（新出厂的鼠标中键单击）补上，
        // 与「完全没有这些旧键」的全新配置一致，不再凭空落到 ralt。
        if (any_present && !chosen.empty())
            set("hotkey_mode", EscapeTomlBasicString(chosen));
    }

    // 润色：旧版只有一个 polish_endpoint / polish_model，Token 按旧服务商分槽。非空的 polish_endpoint
    // 就是「这是一份旧配置」的标志，迁移后把它清空，所以这段只会生效一次——用户之后在设置页清掉
    // 新槽位的地址，不会在下次启动时被旧值填回来。
    const std::string legacy_endpoint = string_of("polish_endpoint");
    if (!legacy_endpoint.empty())
    {
        std::string legacy_provider = AsciiLower(string_of("polish_provider"));
        if (legacy_provider.empty())
            legacy_provider = "siliconflow";
        const std::string *token_literal = nullptr;
        for (const std::string &key : {"polish_token_" + legacy_provider, std::string("polish_token")})
        {
            const std::string *literal = literal_of(key);
            if (literal && !VoiceInput::IsPlaceholderToken(TomlStringLiteral(*literal).value_or(std::string())))
            {
                token_literal = literal;
                break;
            }
        }
        if (string_of("polish_endpoint_openai").empty())
        {
            if (token_literal)
            {
                // 旧版没有 Token 就不发润色请求，所以「当前服务商填过 Token」等于「润色真的在用」。
                // 只有这种配置才把地址搬进 OpenAI 兼容槽位；出厂默认地址原封未动、从没填过 Token 的
                // 配置不搬，新配置里不留任何用户没亲手确认过的公网地址。
                std::string model = string_of("polish_model");
                if (model.empty())
                    model = LegacyPolishDefaultModel(legacy_provider);
                set("polish_endpoint_openai", EscapeTomlBasicString(legacy_endpoint));
                set("polish_model_openai", EscapeTomlBasicString(model));
                // 字面量原样搬：已经加密的保持密文，不在这里解密。
                set("polish_token_openai", *token_literal);
            }
            else
            {
                // 旧出厂模板的 polish_text 默认是 true，但没有 Token 时它从未生效；新版不留一个开着却没填地址的开关。
                set("polish_text", "false");
            }
        }
        set("polish_endpoint", EscapeTomlBasicString(""));
    }
    if (const std::string *literal = literal_of("polish_provider"))
    {
        const std::string provider = AsciiLower(TrimAsciiSpace(TomlStringLiteral(*literal).value_or(std::string())));
        if (!ChatProtocol::IsKnownProvider(provider))
            set("polish_provider", EscapeTomlBasicString(ChatProtocol::kProviderOpenAi));
    }

    for (const auto &entry : values)
    {
        const size_t separator = entry.first.find('\x01');
        if (separator == std::string::npos || entry.first.compare(0, separator, section) != 0)
            continue;
        if (IsRetiredVoiceCredentialKey(entry.first.substr(separator + 1)))
            migration.retired_credentials.push_back(entry.first);
    }
    return migration;
}

// 加载前在没有模板可合并的路径（开发环境、从别处拷来的配置）上，把 [voice_input] 的 polish_* 接口配置
// 就地搬进 [ai_service] 并写回文件。有模板时这步由 SyncConfigWithInstalledTemplate 的合并完成，这里是幂等的
// 兜底：搬过的旧键被清空后不会再被搬第二次。排在 MigrateLegacyVoiceInputKeys 之后，先有 polish_*_openai 再搬。
void MigrateLegacyAiServiceKeys()
{
    const std::string text = ReadFileText(g_config_path);
    if (!TomlTextIsParseable(text))
        return;
    const std::map<std::string, std::string> before = ParseTomlAssignments(text);
    std::map<std::string, std::string> after = before;
    MigrateLegacyAiService(after);
    const auto section_of = [](const std::string &id) {
        const size_t sep = id.find('\x01');
        return sep == std::string::npos ? std::string() : id.substr(0, sep);
    };
    const auto key_of = [](const std::string &id) {
        const size_t sep = id.find('\x01');
        return sep == std::string::npos ? id : id.substr(sep + 1);
    };
    std::vector<ConfigValueUpdate> updates;
    // 搬进 [ai_service] 的新值（原来没有或为空的槽位）写入。
    for (const auto &entry : after)
    {
        if (section_of(entry.first) != "ai_service")
            continue;
        const auto prev = before.find(entry.first);
        if (prev == before.end() || prev->second != entry.second)
            updates.push_back({"ai_service", key_of(entry.first), entry.second});
    }
    // 被搬走的 [voice_input] polish 接口键清成空串（键本身留到下次模板合并时随模板丢弃）。
    for (const auto &entry : before)
    {
        if (section_of(entry.first) != "voice_input" || after.count(entry.first) != 0)
            continue;
        const std::optional<std::string> value = TomlStringLiteral(entry.second);
        if (value && !value->empty())
            updates.push_back({"voice_input", key_of(entry.first), EscapeTomlBasicString("")});
    }
    if (!updates.empty())
        WriteConfiguredValues(updates);
}

void MigrateLegacyVoiceInputKeys()
{
    const std::string text = ReadFileText(g_config_path);
    if (!TomlTextIsParseable(text))
        return;
    const std::map<std::string, std::string> values = ParseTomlAssignments(text);
    const LegacyVoiceMigration migration = LegacyVoiceInputMigration(values);
    std::vector<ConfigValueUpdate> updates;
    const auto key_of = [](const std::string &id) { return id.substr(id.find('\x01') + 1); };
    for (const auto &update : migration.updates)
    {
        updates.push_back({"voice_input", key_of(update.first), update.second});
    }
    // 退役的凭证不再有任何用处，清成空串；键本身留到下一次模板合并时随模板一起消失。
    for (const std::string &retired : migration.retired_credentials)
    {
        if (migration.updates.count(retired) != 0)
            continue;
        const std::string value = TomlStringLiteral(values.at(retired)).value_or(std::string());
        if (!value.empty())
            updates.push_back({"voice_input", key_of(retired), EscapeTomlBasicString("")});
    }
    if (!updates.empty())
        WriteConfiguredValues(updates);
}
} // namespace ime_config_detail

namespace ime_config_detail
{
void RecoverLegacyAcpMangledConfig()
{
    const std::filesystem::path data_dir = g_config_path.parent_path();
    const std::filesystem::path mangled_dir = AcpDecodedUtf8Path(data_dir);
    if (mangled_dir.empty() || mangled_dir == data_dir)
    {
        return;
    }

    const std::filesystem::path mangled_config = mangled_dir / L"config.toml";
    std::error_code error;
    if (!std::filesystem::is_regular_file(mangled_config, error))
    {
        return;
    }

    const std::string mangled_text = ReadFileText(mangled_config);
    if (!TomlTextIsParseable(mangled_text))
    {
        return;
    }

    ConfigFileLock lock;
    if (!lock)
    {
        return;
    }

    const std::string real_text = ReadFileText(g_config_path);
    const std::string template_text = ReadFileText(data_dir / kConfigTemplateFileName);
    const bool real_unusable = !TomlTextIsParseable(real_text);
    const bool real_is_stock = !template_text.empty() && real_text == template_text;
    const bool real_never_saved = !std::filesystem::is_regular_file(data_dir / kConfigBaselineFileName, error);
    if (!real_unusable && !real_is_stock && !real_never_saved)
    {
        return;
    }

    if (!WriteFileTextAtomically(g_config_path, mangled_text))
    {
        return;
    }

    const std::filesystem::path mangled_baseline = mangled_dir / kConfigBaselineFileName;
    if (std::filesystem::is_regular_file(mangled_baseline, error))
    {
        const std::string baseline_text = ReadFileText(mangled_baseline);
        if (!baseline_text.empty())
        {
            WriteFileTextAtomically(data_dir / kConfigBaselineFileName, baseline_text);
        }
    }
}

void SyncConfigWithInstalledTemplate()
{
    const std::filesystem::path data_dir = g_config_path.parent_path();
    const std::filesystem::path template_path = data_dir / kConfigTemplateFileName;
    const std::string template_text = ReadFileText(template_path);
    if (template_text.empty())
    {
        return;
    }

    ConfigFileLock lock;
    if (!lock)
    {
        return;
    }

    const std::filesystem::path baseline_path = data_dir / kConfigBaselineFileName;
    std::error_code exists_error;
    const bool config_exists = std::filesystem::is_regular_file(g_config_path, exists_error);
    const auto config_size =
        config_exists ? std::filesystem::file_size(g_config_path, exists_error) : std::uintmax_t{0};
    const std::string user_text = ReadFileText(g_config_path);
    if (!TomlTextIsParseable(user_text))
    {
        if (config_exists && config_size > 0 && user_text.empty())
        {
            // 文件在、非空，却读出空串：多半是读取失败而非真的空，绝不能拿模板覆盖。
            return;
        }
        // 走到这里：config.toml 存在、非空，但解析不过（上次写入被打断留下半截文件，或某个值里混入了
        // 破坏 TOML 的字符）。旧逻辑直接拿模板覆盖，等于把用户全部配置——尤其是 API token——清零，
        // 这正是「更新后 token 又要重填」的根因。改为：先备份坏文件留证，再逐行抢救出可识别的赋值重放
        // 到新模板上；即便整体抢救结果仍解析不过，也只回退到「模板 + 重放凭证」，保住最难重填的 token。
        if (config_exists && config_size > 0)
        {
            BackupCorruptConfig(user_text);
            const std::map<std::string, std::string> salvaged_values = ParseTomlAssignments(user_text);
            const std::string salvaged = MergeTomlIntoTemplate(template_text, salvaged_values, {});
            if (TomlTextIsParseable(salvaged))
            {
                if (WriteFileTextAtomically(g_config_path, salvaged))
                {
                    WriteFileTextAtomically(baseline_path, template_text);
                }
                return;
            }
            const std::string fallback = ReapplyRealCredentials(template_text, salvaged_values);
            if (TomlTextIsParseable(fallback) && WriteFileTextAtomically(g_config_path, fallback))
            {
                WriteFileTextAtomically(baseline_path, template_text);
                return;
            }
        }
        if (WriteFileTextAtomically(g_config_path, template_text))
        {
            WriteFileTextAtomically(baseline_path, template_text);
        }
        return;
    }

    const std::string baseline_text = ReadFileText(baseline_path);
    if (baseline_text == template_text)
    {
        return;
    }

    const std::string merged =
        MergeTomlIntoTemplate(template_text, ParseTomlAssignments(user_text), ParseTomlAssignments(baseline_text));
    if (!TomlTextIsParseable(merged))
    {
        return;
    }

    if (WriteFileTextAtomically(g_config_path, merged))
    {
        WriteFileTextAtomically(baseline_path, template_text);
    }
}
} // namespace ime_config_detail

std::string MergeConfigIntoTemplate(const std::string &template_text, const std::string &user_text,
                                    const std::string &baseline_text)
{
    return MergeTomlIntoTemplate(template_text, ParseTomlAssignments(user_text), ParseTomlAssignments(baseline_text));
}

namespace
{
// [general] candidate_translations 的应有取值，只看这一份配置自己的内容：AI 联想可用（总开关、当前服务商的
// 地址与模型）且 AI 行的选择方式是 ctrl。候选词翻译移除后这个键只剩一个读者——官方 TSF DLL 在它为 true 时
// 把候选窗显示期间的 Ctrl+Enter / Ctrl+数字交给 Server，Server 用它们上屏 AI 行里的建议。
bool WantsCandidateRowCommitChords(const toml::table &tbl)
{
    const auto trimmed = [](const std::string &value) {
        const size_t begin = value.find_first_not_of(" \t\r\n");
        if (begin == std::string::npos)
            return std::string();
        return value.substr(begin, value.find_last_not_of(" \t\r\n") - begin + 1);
    };
    const std::string provider =
        ChatProtocol::NormalizeProvider(tbl["ai_assistant"]["provider"].value_or(std::string()));
    const auto slot = [&](const char *field) {
        return trimmed(tbl["ai_assistant"][AiAssistant::SlotKey(field, provider)].value_or(std::string()));
    };
    const bool usable = AiAssistant::IsUsable(tbl["ai_assistant"]["enabled"].value_or(false), provider,
                                              slot("endpoint"), slot("model"));
    return AiAssistant::WantsRowCommitChords(usable, tbl["ai_assistant"]["row_select_mode"].value_or(std::string()));
}
} // namespace

std::string NeutralizeRemovedFeatureConfig(const std::string &text)
{
    toml::table tbl;
    try
    {
        tbl = toml::parse(text);
    }
    catch (const toml::parse_error &)
    {
        return text;
    }

    std::string result = text;
    // DLL 把值转成小写再比，这里照做：mode = "Japanese" 在它眼里同样是日语模式。
    std::string mode = tbl["input"]["mode"].value_or(std::string());
    std::transform(mode.begin(), mode.end(), mode.begin(),
                   [](unsigned char ch) { return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch); });
    if (mode == "japanese")
    {
        ReplaceTomlValuePreservingFormatting(result, "input", "mode", "\"chinese\"");
    }
    if (tbl["keybindings"]["trilingual_cycle"].value_or(false))
    {
        ReplaceTomlValuePreservingFormatting(result, "keybindings", "trilingual_cycle", "false");
    }
    // 键不存在时 DLL 当作 false：该为 false 时不往没有这个键的配置里插，该为 true 时补进去。
    const bool wants_chords = WantsCandidateRowCommitChords(tbl);
    const auto chords = tbl["general"]["candidate_translations"].value<bool>();
    if (chords ? *chords != wants_chords : wants_chords)
    {
        const char *literal = wants_chords ? "true" : "false";
        if (!ReplaceTomlValuePreservingFormatting(result, "general", "candidate_translations", literal))
            InsertTomlValuePreservingFormatting(result, "general", "candidate_translations", literal);
    }
    return result != text && TomlTextIsParseable(result) ? result : text;
}
