// [voice_input] 的配置：两份模板的键、旧键迁移（模板合并与加载前的就地迁移两条路）、setter，以及
// 模型目录与 local_asr::Root() 的联动。配置和数据目录都指到临时目录，不碰真实的用户配置。
#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"

#include "ai/ai_service_settings.h"
#include "config/ime_config.h"
#include "voice-input/local_asr_catalog.h"
#include "voice-input/voice_providers.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <system_error>

namespace
{
namespace fs = std::filesystem;

// 经 CRT 设置环境变量：引擎的 data_directory() 用 _wdupenv_s 读 CRT 自己的那份环境，只调
// SetEnvironmentVariableW 它看不到；_wputenv_s 两边都会更新。
class ScopedEnv
{
  public:
    ScopedEnv(const wchar_t *name, const std::wstring &value) : name_(name)
    {
        wchar_t buffer[32768];
        const DWORD length = GetEnvironmentVariableW(name, buffer, 32768);
        had_previous_ = length != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        previous_.assign(buffer, length);
        _wputenv_s(name, value.c_str());
    }
    ~ScopedEnv()
    {
        // 空串 = 删除这个变量。
        _wputenv_s(name_.c_str(), had_previous_ ? previous_.c_str() : L"");
    }

    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;

  private:
    std::wstring name_;
    std::wstring previous_;
    bool had_previous_ = false;
};

// 一个独立的配置与数据目录（路径里带中文和空格）。析构时把模型目录的覆盖清掉并删除目录：
// local_asr::Root() 的覆盖是进程级的，不能漏给同一个测试进程里后面的用例。
class VoiceConfigSandbox
{
  public:
    explicit VoiceConfigSandbox(const wchar_t *name)
        : root_(test::TempRoot() /
                (std::wstring(L"msime-语音配置测试-") + name + L"-" + std::to_wstring(GetCurrentProcessId()))),
          data_dir_((Prepare(root_), root_ / L"本地 数据" / L"metasequoiaime")),
          local_app_data_(L"LOCALAPPDATA", (root_ / L"本地 数据").wstring()),
          config_env_(L"METASEQUOIA_IME_CONFIG_DIR", data_dir_.wstring()),
          data_env_(L"METASEQUOIA_IME_DATA_DIR", data_dir_.wstring())
    {
        fs::create_directories(data_dir_);
    }
    ~VoiceConfigSandbox()
    {
        local_asr::SetRootOverride({});
        std::error_code error;
        fs::remove_all(root_, error);
    }

    const fs::path &data_dir() const
    {
        return data_dir_;
    }
    fs::path config_path() const
    {
        return data_dir_ / L"config.toml";
    }
    void Write(const std::string &text) const
    {
        std::ofstream output(config_path(), std::ios::binary | std::ios::trunc);
        REQUIRE(static_cast<bool>(output));
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    std::string Read() const
    {
        std::ifstream input(config_path(), std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    }
    toml::table Parse() const
    {
        return toml::parse(Read());
    }

  private:
    static void Prepare(const fs::path &root)
    {
        std::error_code error;
        fs::remove_all(root, error);
    }

    fs::path root_;
    fs::path data_dir_;
    ScopedEnv local_app_data_;
    ScopedEnv config_env_;
    ScopedEnv data_env_;
};

std::string ReadFile(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

std::string ShippedTemplate()
{
    return ReadFile(MSIME_DEFAULT_CONFIG_PATH);
}

// 开发与 CI 用的工作配置，和出厂模板在同一个仓库里。
std::string DevelopmentConfig()
{
    const fs::path repository = fs::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path();
    return ReadFile(repository / "server" / "assets" / "config" / "config.toml");
}

std::set<std::string> VoiceKeys(const toml::table &config)
{
    std::set<std::string> keys;
    const toml::table *voice = config["voice_input"].as_table();
    REQUIRE(voice != nullptr);
    for (const auto &entry : *voice)
        keys.insert(std::string(entry.first.str()));
    return keys;
}

std::string VoiceString(const toml::table &config, const char *key)
{
    return config["voice_input"][key].value_or(std::string("<missing>"));
}

bool HasVoiceKey(const toml::table &config, const char *key)
{
    const toml::table *voice = config["voice_input"].as_table();
    return voice != nullptr && voice->contains(key);
}

// 润色的接口配置搬到了 [ai_service] 段（与会议纪要总结共用），这几个 helper 读那一节。
std::string AiServiceString(const toml::table &config, const char *key)
{
    return config["ai_service"][key].value_or(std::string("<missing>"));
}

std::set<std::string> AiServiceKeys(const toml::table &config)
{
    std::set<std::string> keys;
    const toml::table *service = config["ai_service"].as_table();
    REQUIRE(service != nullptr);
    for (const auto &entry : *service)
        keys.insert(std::string(entry.first.str()));
    return keys;
}

// 0.14.1 出厂模板里与这次迁移有关的那部分 [voice_input]。
const char *const kLegacyFactoryVoice = "[voice_input]\n"
                                        "voice_input = false\n"
                                        "hotkey_ralt = true\n"
                                        "hotkey_ctrl_f9 = true\n"
                                        "hotkey_ctrl_win = false\n"
                                        "hotkey_rctrl_ralt = false\n"
                                        "hotkey_hold_space_lock = true\n"
                                        "asr_provider = \"local\"\n"
                                        "local_asr_model = \"x-asr-zh-en-streaming\"\n"
                                        "asr_app_key = \"<YOUR_ASR_APP_KEY>\"\n"
                                        "asr_token = \"FAKESECRET_k4l5m6n7o8p9q0r1s2t3\"\n"
                                        "asr_token_doubao = \"<YOUR_ASR_TOKEN_DOUBAO>\"\n"
                                        "polish_provider = \"deepseek\"\n"
                                        "polish_token = \"FAKESECRET_q2r3s4t5u6v7w8x9y0z1\"\n"
                                        "polish_token_deepseek = \"<YOUR_POLISH_TOKEN_DEEPSEEK>\"\n"
                                        "polish_token_openai = \"<YOUR_POLISH_TOKEN_OPENAI>\"\n"
                                        "polish_endpoint = \"https://api.deepseek.com/chat/completions\"\n"
                                        "polish_model = \"deepseek-v4-flash\"\n"
                                        "polish_thinking = \"disabled\"\n"
                                        "polish_text = true\n"
                                        "language = \"zh-cn\"\n";

std::string Replaced(std::string text, const std::string &from, const std::string &to)
{
    const std::size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    return text;
}
} // namespace

// 两份模板的 [voice_input] 键完全一致，只剩开关、快捷键、本地模型、润色开关与提示词；润色的接口配置搬到
// 了 [ai_service] 段。没有任何云端识别或旧润色的键，也没有任何地址。
TEST_CASE(voice_config_templates_ship_only_the_new_keys)
{
    const toml::table shipped = toml::parse(ShippedTemplate());
    const toml::table development = toml::parse(DevelopmentConfig());
    const std::set<std::string> expected = {
        "voice_input",
        "hotkey_mode",
        "hotkey_custom",
        "hotkey_hold_space_lock",
        "input_device_id",
        "input_device_name",
        "local_asr_model",
        "local_asr_model_dir",
        "polish_text",
        "polish_prompt_id",
        "polish_prompt",
        "polish_prompt_custom_1",
        "polish_prompt_custom_2",
        "polish_prompt_custom_3",
        "language",
        "start_sound",
        "end_sound",
        "mute_system_audio",
        "stream_inline_preedit",
        "commit_mode",
    };
    const std::set<std::string> service_expected = {
        "provider",        "endpoint_openai", "model_openai", "token_openai",
        "endpoint_claude", "model_claude",    "token_claude", "proxy_mode",
    };
    REQUIRE(VoiceKeys(shipped) == expected);
    REQUIRE(VoiceKeys(development) == expected);
    REQUIRE(AiServiceKeys(shipped) == service_expected);
    REQUIRE(AiServiceKeys(development) == service_expected);

    for (const toml::table *config : {&shipped, &development})
    {
        REQUIRE_EQ(VoiceString(*config, "hotkey_mode"), std::string("mouse_middle_toggle"));
        REQUIRE_EQ(VoiceString(*config, "local_asr_model"), std::string("x-asr-zh-en-streaming"));
        REQUIRE_EQ(VoiceString(*config, "local_asr_model_dir"), std::string());
        REQUIRE(!(*config)["voice_input"]["polish_text"].value_or(true));
        REQUIRE_EQ(AiServiceString(*config, "provider"), std::string("openai"));
        REQUIRE_EQ(AiServiceString(*config, "proxy_mode"), std::string("none"));
        // 没有内置地址：两个服务商的槽位出厂都是空的。
        for (const char *id : {"openai", "claude"})
        {
            REQUIRE_EQ(AiServiceString(*config, (std::string("endpoint_") + id).c_str()), std::string());
            REQUIRE_EQ(AiServiceString(*config, (std::string("model_") + id).c_str()), std::string());
            REQUIRE_EQ(AiServiceString(*config, (std::string("token_") + id).c_str()), std::string());
        }
    }
    // 出厂默认关闭语音输入。
    REQUIRE(!shipped["voice_input"]["voice_input"].value_or(true));
}

// 四个独立的快捷键开关合并成单选：按 ralt > ctrl_f9 > ctrl_win > rctrl_ralt 取第一个打开的。
TEST_CASE(voice_config_merge_folds_legacy_hotkeys_into_one_mode)
{
    const std::string installed = ShippedTemplate();
    const auto mode_after = [&](const std::string &user) {
        return VoiceString(toml::parse(MergeConfigIntoTemplate(installed, user, std::string())), "hotkey_mode");
    };
    const auto legacy = [](bool ralt, bool ctrl_f9, bool ctrl_win, bool rctrl_ralt) {
        const auto literal = [](bool value) { return value ? "true" : "false"; };
        return std::string("[voice_input]\nhotkey_ralt = ") + literal(ralt) + "\nhotkey_ctrl_f9 = " + literal(ctrl_f9) +
               "\nhotkey_ctrl_win = " + literal(ctrl_win) + "\nhotkey_rctrl_ralt = " + literal(rctrl_ralt) + "\n";
    };

    REQUIRE_EQ(mode_after(legacy(true, true, false, false)), std::string("ralt")); // 旧出厂默认
    REQUIRE_EQ(mode_after(legacy(true, true, true, true)), std::string("ralt"));
    REQUIRE_EQ(mode_after(legacy(false, true, true, true)), std::string("ctrl_f9"));
    REQUIRE_EQ(mode_after(legacy(false, false, true, true)), std::string("ctrl_win"));
    REQUIRE_EQ(mode_after(legacy(false, false, false, true)), std::string("rctrl_ralt"));
    // 四个全关的旧配置没有对应的新取值：不再凭空折算成 ralt，而是跟随新出厂默认（鼠标中键单击），
    // 与「完全没有这些旧键」的全新配置一致。
    REQUIRE_EQ(mode_after(legacy(false, false, false, false)), std::string("mouse_middle_toggle"));
    // 缺的键按旧版默认值算：只写了 hotkey_ralt = false 的配置，Ctrl+F9 当时是开着的。
    REQUIRE_EQ(mode_after("[voice_input]\nhotkey_ralt = false\n"), std::string("ctrl_f9"));
    // 已经有 hotkey_mode 的配置不再看旧键。
    REQUIRE_EQ(mode_after("[voice_input]\nhotkey_mode = \"mouse_middle_hold\"\nhotkey_ralt = true\n"),
               std::string("mouse_middle_hold"));
    // 没有任何旧键：跟随模板默认（鼠标中键单击）。
    REQUIRE_EQ(mode_after("[voice_input]\nlanguage = \"en\"\n"), std::string("mouse_middle_toggle"));

    // 旧键本身不会留在新配置里。
    const toml::table merged = toml::parse(MergeConfigIntoTemplate(installed, legacy(false, true, false, false), ""));
    for (const char *key : {"hotkey_ralt", "hotkey_ctrl_f9", "hotkey_ctrl_win", "hotkey_rctrl_ralt"})
        REQUIRE(!HasVoiceKey(merged, key));
}

// 旧版真的在用润色（当前服务商填了 Token）的配置：地址、模型、Token 搬进 OpenAI 兼容槽位，开关保持打开。
TEST_CASE(voice_config_merge_moves_a_working_legacy_polish_slot)
{
    const std::string installed = ShippedTemplate();
    std::string user = Replaced(kLegacyFactoryVoice, "polish_token_deepseek = \"<YOUR_POLISH_TOKEN_DEEPSEEK>\"",
                                "polish_token_deepseek = \"dpapi:REAL-DEEPSEEK\"");
    // 模型留空 = 旧版跟随该服务商的默认模型；搬过去时要写实。
    user = Replaced(user, "polish_model = \"deepseek-v4-flash\"", "polish_model = \"\"");
    // 旧的 OpenAI 槽位里另有一个 Token，它不是当前服务商的，不能被当成新槽位的 Token。
    user = Replaced(user, "polish_token_openai = \"<YOUR_POLISH_TOKEN_OPENAI>\"",
                    "polish_token_openai = \"dpapi:OLD-OPENAI\"");
    user = Replaced(user, "asr_token_doubao = \"<YOUR_ASR_TOKEN_DOUBAO>\"", "asr_token_doubao = \"dpapi:DOUBAO\"");

    // 有基线（正常升级）和没有基线（很老的版本）两种情况结果一样。
    for (const std::string &baseline : {std::string(kLegacyFactoryVoice), std::string()})
    {
        const std::string merged_text = MergeConfigIntoTemplate(installed, user, baseline);
        const toml::table merged = toml::parse(merged_text);
        // 润色的接口配置落在 [ai_service]（上游旧格式 → polish_*_openai → ai_service 一步升级走通）。
        REQUIRE_EQ(AiServiceString(merged, "provider"), std::string("openai"));
        REQUIRE_EQ(AiServiceString(merged, "endpoint_openai"),
                   std::string("https://api.deepseek.com/chat/completions"));
        REQUIRE_EQ(AiServiceString(merged, "model_openai"), std::string("deepseek-v4-flash"));
        // 密文原样搬，不在合并时解密。
        REQUIRE_EQ(AiServiceString(merged, "token_openai"), std::string("dpapi:REAL-DEEPSEEK"));
        REQUIRE_EQ(AiServiceString(merged, "endpoint_claude"), std::string());
        REQUIRE(merged["voice_input"]["polish_text"].value_or(false));
        REQUIRE_EQ(VoiceString(merged, "hotkey_mode"), std::string("ralt"));
        // [voice_input] 里不再有任何润色接口键，退役的凭证也不留。
        for (const char *key :
             {"polish_endpoint", "polish_model", "polish_thinking", "polish_token", "polish_token_deepseek",
              "polish_provider", "polish_proxy_mode", "polish_endpoint_openai", "polish_model_openai",
              "polish_token_openai", "asr_provider", "asr_token", "asr_token_doubao", "asr_app_key"})
            REQUIRE(!HasVoiceKey(merged, key));
        // 云端识别的 Token 和被覆盖掉的旧 OpenAI Token 不会出现在任何地方。
        REQUIRE(merged_text.find("DOUBAO") == std::string::npos);
        REQUIRE(merged_text.find("OLD-OPENAI") == std::string::npos);

        // 再合并一次（下一次升级）结果不变：迁移只发生一次。
        REQUIRE_EQ(MergeConfigIntoTemplate(installed, merged_text, installed), merged_text);
    }
}

// 旧出厂默认原封未动的配置（默认地址、占位 Token）：不搬任何地址，润色开关落到关。
TEST_CASE(voice_config_merge_leaves_an_unused_legacy_polish_slot_behind)
{
    const std::string installed = ShippedTemplate();
    for (const std::string &baseline : {std::string(kLegacyFactoryVoice), std::string()})
    {
        const std::string merged_text = MergeConfigIntoTemplate(installed, kLegacyFactoryVoice, baseline);
        const toml::table merged = toml::parse(merged_text);
        REQUIRE_EQ(AiServiceString(merged, "provider"), std::string("openai"));
        REQUIRE_EQ(AiServiceString(merged, "endpoint_openai"), std::string());
        REQUIRE_EQ(AiServiceString(merged, "model_openai"), std::string());
        REQUIRE(!merged["voice_input"]["polish_text"].value_or(true));
        // 新配置里不出现任何用户没亲手确认过的公网地址。
        REQUIRE(merged_text.find("deepseek") == std::string::npos);
        REQUIRE(merged_text.find("siliconflow") == std::string::npos);
        REQUIRE_EQ(AiServiceString(merged, "endpoint_claude"), std::string());
    }

    // 填了 Token 但服务商不是当前这个：地址不搬，润色开关落到关。
    const std::string other_provider =
        Replaced(kLegacyFactoryVoice, "polish_token_openai = \"<YOUR_POLISH_TOKEN_OPENAI>\"",
                 "polish_token_openai = \"sk-openai\"");
    const toml::table merged =
        toml::parse(MergeConfigIntoTemplate(installed, other_provider, std::string(kLegacyFactoryVoice)));
    REQUIRE_EQ(AiServiceString(merged, "endpoint_openai"), std::string());
    REQUIRE(!merged["voice_input"]["polish_text"].value_or(true));
    // 那个真 Token 搬进了 [ai_service] 的 openai 槽位；没有地址它哪儿也发不出去。
    REQUIRE_EQ(AiServiceString(merged, "token_openai"), std::string("sk-openai"));
    REQUIRE(!HasVoiceKey(merged, "polish_token_openai"));
}

// 从 v0.15.1 那种「polish_* 在 [voice_input]」的配置升级：接口配置搬进 [ai_service]，开关和提示词留在
// [voice_input]，其余选择原样保留。
TEST_CASE(voice_config_merge_keeps_new_format_settings)
{
    const std::string installed = ShippedTemplate();
    const std::string user = "[voice_input]\nvoice_input = true\nhotkey_mode = \"mouse_middle_toggle\"\n"
                             "local_asr_model = \"paraformer-zh-small\"\n"
                             "local_asr_model_dir = \"D:\\\\语音 模型\"\n"
                             "polish_text = true\npolish_provider = \"claude\"\npolish_proxy_mode = \"global\"\n"
                             "polish_endpoint_claude = \"http://10.0.0.8:8080/v1/messages\"\n"
                             "polish_model_claude = \"my-model\"\npolish_token_claude = \"sk-claude\"\n";
    for (const std::string &baseline : {installed, std::string()})
    {
        const toml::table merged = toml::parse(MergeConfigIntoTemplate(installed, user, baseline));
        REQUIRE(merged["voice_input"]["voice_input"].value_or(false));
        REQUIRE_EQ(VoiceString(merged, "hotkey_mode"), std::string("mouse_middle_toggle"));
        REQUIRE_EQ(VoiceString(merged, "local_asr_model"), std::string("paraformer-zh-small"));
        REQUIRE_EQ(VoiceString(merged, "local_asr_model_dir"), std::string("D:\\语音 模型"));
        REQUIRE(merged["voice_input"]["polish_text"].value_or(false));
        REQUIRE_EQ(AiServiceString(merged, "provider"), std::string("claude"));
        REQUIRE_EQ(AiServiceString(merged, "proxy_mode"), std::string("global"));
        REQUIRE_EQ(AiServiceString(merged, "endpoint_claude"), std::string("http://10.0.0.8:8080/v1/messages"));
        REQUIRE_EQ(AiServiceString(merged, "model_claude"), std::string("my-model"));
        REQUIRE_EQ(AiServiceString(merged, "token_claude"), std::string("sk-claude"));
        REQUIRE_EQ(AiServiceString(merged, "endpoint_openai"), std::string());
        // 接口键已不在 [voice_input]。
        REQUIRE(!HasVoiceKey(merged, "polish_provider"));
        REQUIRE(!HasVoiceKey(merged, "polish_endpoint_claude"));
    }
}

// 没有模板可合并时（开发环境、从别处拷来的配置），加载前就地迁移一次并写回文件。
TEST_CASE(voice_config_load_migrates_a_legacy_file_once)
{
    VoiceConfigSandbox sandbox(L"迁移");
    std::string legacy = Replaced(kLegacyFactoryVoice, "hotkey_ralt = true", "hotkey_ralt = false");
    legacy = Replaced(legacy, "hotkey_ctrl_f9 = true", "hotkey_ctrl_f9 = false");
    legacy = Replaced(legacy, "hotkey_ctrl_win = false", "hotkey_ctrl_win = true");
    legacy = Replaced(legacy, "polish_provider = \"deepseek\"", "polish_provider = \"siliconflow\"");
    legacy =
        Replaced(legacy, "polish_token = \"FAKESECRET_q2r3s4t5u6v7w8x9y0z1\"", "polish_token = \"sk-siliconflow\"");
    legacy = Replaced(legacy, "polish_endpoint = \"https://api.deepseek.com/chat/completions\"",
                      "polish_endpoint = \"https://relay.example.test/v1/chat/completions\"");
    legacy = Replaced(legacy, "polish_model = \"deepseek-v4-flash\"", "polish_model = \"my-polish-model\"");
    legacy = Replaced(legacy, "asr_token = \"FAKESECRET_k4l5m6n7o8p9q0r1s2t3\"", "asr_token = \"cloud-asr-token\"");
    sandbox.Write(legacy);

    InitImeConfig();
    VoiceInputConfig voice = GetConfiguredVoiceInput();
    AiServiceConfig service = GetConfiguredAiService();
    REQUIRE_EQ(voice.hotkey_mode, std::string("ctrl_win"));
    REQUIRE_EQ(service.provider, std::string("openai"));
    REQUIRE_EQ(service.endpoints["openai"], std::string("https://relay.example.test/v1/chat/completions"));
    REQUIRE_EQ(service.models["openai"], std::string("my-polish-model"));
    // 旧的单槽 polish_token 是当前服务商的 Token（旧版没有 polish_token_siliconflow 时的回退）。
    REQUIRE_EQ(service.tokens["openai"], std::string("sk-siliconflow"));
    REQUIRE(voice.polish_text);

    const toml::table migrated = sandbox.Parse();
    REQUIRE_EQ(VoiceString(migrated, "hotkey_mode"), std::string("ctrl_win"));
    // 润色接口配置搬进 [ai_service]。
    REQUIRE_EQ(AiServiceString(migrated, "provider"), std::string("openai"));
    REQUIRE_EQ(AiServiceString(migrated, "endpoint_openai"),
               std::string("https://relay.example.test/v1/chat/completions"));
    // 旧地址清空：它是「这是一份旧配置」的标志，清掉之后迁移不会再跑第二次。
    REQUIRE_EQ(VoiceString(migrated, "polish_endpoint"), std::string());
    // 退役的凭证清成空串；搬进 [ai_service] 的 Token 落盘时已经加密。
    REQUIRE_EQ(VoiceString(migrated, "asr_token"), std::string());
    REQUIRE_EQ(VoiceString(migrated, "polish_token"), std::string());
    const std::string after_first = sandbox.Read();
    REQUIRE(after_first.find("cloud-asr-token") == std::string::npos);
    REQUIRE(after_first.find("sk-siliconflow") == std::string::npos);

    // 再启动一次：文件不再变化。
    InitImeConfig();
    REQUIRE_EQ(sandbox.Read(), after_first);

    // 用户之后在设置页清掉新槽位的地址：下次启动不会被旧值填回来。
    REQUIRE(SetConfiguredAiServiceString("endpoint_openai", ""));
    InitImeConfig();
    service = GetConfiguredAiService();
    REQUIRE(service.endpoints["openai"].empty());
    REQUIRE_EQ(GetConfiguredVoiceInput().hotkey_mode, std::string("ctrl_win"));
}

TEST_CASE(voice_config_load_defaults_and_rejects_bad_values)
{
    VoiceConfigSandbox sandbox(L"默认");
    sandbox.Write("[general]\npage_size = 5\n");
    InitImeConfig();
    VoiceInputConfig voice = GetConfiguredVoiceInput();
    REQUIRE(!voice.enabled);
    REQUIRE_EQ(voice.hotkey_mode, std::string("mouse_middle_toggle"));
    REQUIRE(voice.hotkey_hold_space_lock);
    REQUIRE_EQ(voice.local_asr_model, std::string("x-asr-zh-en-streaming"));
    REQUIRE(voice.local_asr_model_dir.empty());
    REQUIRE(!voice.polish_text);
    AiServiceConfig service = GetConfiguredAiService();
    REQUIRE_EQ(service.provider, std::string("openai"));
    REQUIRE(service.endpoints["openai"].empty() && service.endpoints["claude"].empty());
    REQUIRE(!AiService::Resolve(service).Usable());
    REQUIRE(local_asr::Root() == local_asr::DefaultRoot());

    // 手写的坏值回退到默认；占位 Token 当空；相对路径的模型目录当没填。[ai_service] 的坏服务商名归一成 openai。
    sandbox.Write(
        "[voice_input]\nvoice_input = true\nhotkey_mode = \"double_click\"\n"
        "polish_prompt_id = \"nonsense\"\ncommit_mode = \"telepathy\"\nlocal_asr_model_dir = \"models\\\\here\"\n"
        "[ai_service]\nprovider = \"DeepSeek\"\nproxy_mode = \"system\"\n"
        "token_openai = \"<YOUR_POLISH_TOKEN_OPENAI>\"\n");
    InitImeConfig();
    voice = GetConfiguredVoiceInput();
    service = GetConfiguredAiService();
    REQUIRE(voice.enabled);
    // 坏值 "double_click" 回退到模板默认（鼠标中键单击）。
    REQUIRE_EQ(voice.hotkey_mode, std::string("mouse_middle_toggle"));
    REQUIRE_EQ(service.provider, std::string("openai"));
    REQUIRE_EQ(service.proxy_mode, std::string("none"));
    REQUIRE_EQ(voice.polish_prompt_id, std::string("cleanup"));
    REQUIRE_EQ(voice.commit_mode, std::string("tsf"));
    REQUIRE(service.tokens["openai"].empty());
    REQUIRE(voice.local_asr_model_dir.empty());
    REQUIRE(local_asr::Root() == local_asr::DefaultRoot());
}

TEST_CASE(voice_config_setters_accept_only_the_new_keys)
{
    VoiceConfigSandbox sandbox(L"写入");
    sandbox.Write(ShippedTemplate());
    InitImeConfig();

    for (const std::string_view mode : VoiceInput::HotkeyModeIds())
    {
        REQUIRE(SetConfiguredVoiceInputString("hotkey_mode", std::string(mode)));
        REQUIRE_EQ(GetConfiguredVoiceInput().hotkey_mode, std::string(mode));
        InitImeConfig();
        REQUIRE_EQ(GetConfiguredVoiceInput().hotkey_mode, std::string(mode));
    }
    const std::string before_invalid = sandbox.Read();
    REQUIRE(!SetConfiguredVoiceInputString("hotkey_mode", "ralt_and_ctrl_f9"));
    REQUIRE(!SetConfiguredVoiceInputString("polish_prompt_id", "custom"));
    REQUIRE(!SetConfiguredVoiceInputString("language", "klingon"));
    REQUIRE(!SetConfiguredVoiceInputString("commit_mode", "telepathy"));
    // 润色接口配置搬去了 [ai_service]：这些键不再由语音 setter 收。
    for (const char *moved : {"polish_provider", "polish_proxy_mode", "polish_endpoint_openai", "polish_model_openai",
                              "polish_token_openai", "polish_endpoint_deepseek"})
        REQUIRE(!SetConfiguredVoiceInputString(moved, "x"));
    // [ai_service] setter 也挡住坏值。
    REQUIRE(!SetConfiguredAiServiceString("provider", "deepseek"));
    REQUIRE(!SetConfiguredAiServiceString("proxy_mode", "system"));
    REQUIRE(!SetConfiguredAiServiceString("endpoint_deepseek", "http://127.0.0.1:1/v1"));
    // 已删除的键一律不收：旧设置页或手写脚本不能把它们写回配置。
    for (const char *retired :
         {"asr_provider", "asr_token", "asr_token_doubao", "asr_endpoint", "asr_model", "asr_app_key",
          "asr_resource_id", "doubao_auth_mode", "doubao_boosting_table_id", "polish_token", "polish_token_deepseek",
          "polish_endpoint", "polish_model", "polish_thinking"})
        REQUIRE(!SetConfiguredVoiceInputString(retired, "x"));
    for (const char *retired : {"hotkey_ralt", "hotkey_ctrl_f9", "hotkey_ctrl_win", "hotkey_rctrl_ralt",
                                "doubao_enable_itn", "doubao_enable_punc", "doubao_enable_ddc"})
        REQUIRE(!SetConfiguredVoiceInputBool(retired, true));
    REQUIRE_EQ(sandbox.Read(), before_invalid);

    REQUIRE(SetConfiguredVoiceInputBool("polish_text", true));
    REQUIRE(SetConfiguredVoiceInputBool("hotkey_hold_space_lock", false));
    // 接口配置按服务商分槽，互不覆盖；Token 落盘加密，占位写法在内存里当空。写进 [ai_service]。
    REQUIRE(SetConfiguredAiServiceString("provider", "claude"));
    REQUIRE(SetConfiguredAiServiceProviderValue("openai", "endpoint", "http://192.168.1.10:8000/v1"));
    REQUIRE(SetConfiguredAiServiceProviderValue("openai", "model", "qwen3"));
    REQUIRE(SetConfiguredAiServiceProviderValue("openai", "token", "sk-openai-secret"));
    REQUIRE(SetConfiguredAiServiceProviderValue("claude", "endpoint", "http://10.0.0.8:8080"));
    REQUIRE(SetConfiguredAiServiceProviderValue("claude", "model", "claude-model"));
    REQUIRE(SetConfiguredAiServiceProviderValue("claude", "token", "<YOUR_POLISH_TOKEN_CLAUDE>"));
    REQUIRE(sandbox.Read().find("sk-openai-secret") == std::string::npos);
    for (int pass = 0; pass < 2; ++pass)
    {
        const VoiceInputConfig voice = GetConfiguredVoiceInput();
        const AiServiceConfig service = GetConfiguredAiService();
        REQUIRE(voice.polish_text);
        REQUIRE(!voice.hotkey_hold_space_lock);
        REQUIRE_EQ(service.provider, std::string("claude"));
        REQUIRE_EQ(service.endpoints.at("openai"), std::string("http://192.168.1.10:8000/v1"));
        REQUIRE_EQ(service.models.at("openai"), std::string("qwen3"));
        REQUIRE_EQ(service.tokens.at("openai"), std::string("sk-openai-secret"));
        REQUIRE_EQ(service.endpoints.at("claude"), std::string("http://10.0.0.8:8080"));
        REQUIRE_EQ(service.models.at("claude"), std::string("claude-model"));
        REQUIRE(service.tokens.at("claude").empty());
        const AiService::Resolved resolved = AiService::Resolve(service);
        REQUIRE(resolved.kind == ChatProtocol::Kind::Claude);
        REQUIRE_EQ(ChatProtocol::NormalizeEndpoint(resolved.kind, resolved.endpoint),
                   std::string("http://10.0.0.8:8080/v1/messages"));
        // 第二轮：重新加载之后读到的是同一份。
        InitImeConfig();
    }
}

// [ai_service] 的每功能代理键 proxy_mode：出厂默认 none（直连），只收 none / global，round-trip 过一次重载。
TEST_CASE(ai_service_proxy_mode_defaults_to_none_and_round_trips)
{
    VoiceConfigSandbox sandbox(L"代理");
    sandbox.Write(ShippedTemplate());
    InitImeConfig();
    // 出厂模板里就是 none，加载后也是 none。
    REQUIRE_EQ(AiServiceString(sandbox.Parse(), "proxy_mode"), std::string("none"));
    REQUIRE_EQ(GetConfiguredAiService().proxy_mode, std::string("none"));

    // 只收 none / global，别的值拒绝、不落盘。
    REQUIRE(!SetConfiguredAiServiceString("proxy_mode", "system"));
    REQUIRE(!SetConfiguredAiServiceString("proxy_mode", "custom"));
    REQUIRE_EQ(GetConfiguredAiService().proxy_mode, std::string("none"));

    for (const char *mode : {"global", "none"})
    {
        REQUIRE(SetConfiguredAiServiceString("proxy_mode", mode));
        REQUIRE_EQ(GetConfiguredAiService().proxy_mode, std::string(mode));
        InitImeConfig();
        REQUIRE_EQ(GetConfiguredAiService().proxy_mode, std::string(mode));
    }

    // 文件里存了个非法值：加载时回退到默认 none。
    REQUIRE(SetConfiguredAiServiceString("proxy_mode", "global"));
    std::string text = sandbox.Read();
    const std::size_t at = text.find("proxy_mode = \"global\"");
    REQUIRE(at != std::string::npos);
    text.replace(at, std::string("proxy_mode = \"global\"").size(), "proxy_mode = \"bogus\"");
    sandbox.Write(text);
    InitImeConfig();
    REQUIRE_EQ(GetConfiguredAiService().proxy_mode, std::string("none"));
}

// 模型目录：写入后立刻切换 local_asr::Root()，重新加载后仍然生效，清空回到默认目录。
TEST_CASE(voice_config_model_directory_drives_the_asr_root)
{
    VoiceConfigSandbox sandbox(L"目录");
    sandbox.Write(ShippedTemplate());
    InitImeConfig();
    const fs::path default_root = sandbox.data_dir() / "models" / "voice-asr";
    REQUIRE(local_asr::DefaultRoot() == default_root);
    REQUIRE(local_asr::Root() == default_root);

    const fs::path custom = sandbox.data_dir() / L"别处 的模型";
    const std::string custom_utf8 = metasequoia::path_to_utf8(custom);
    REQUIRE(SetConfiguredVoiceInputString("local_asr_model_dir", custom_utf8));
    REQUIRE_EQ(GetConfiguredVoiceInput().local_asr_model_dir, custom_utf8);
    REQUIRE(local_asr::Root() == custom);
    REQUIRE(local_asr::RuntimeDirectory() == custom / "runtime");
    // 只换「去哪里找」：不创建目录，也不搬运任何东西。
    REQUIRE(!fs::exists(custom));

    // 相对路径不收，原来的目录不变。
    const std::string before_invalid = sandbox.Read();
    REQUIRE(!SetConfiguredVoiceInputString("local_asr_model_dir", "models\\elsewhere"));
    REQUIRE_EQ(sandbox.Read(), before_invalid);
    REQUIRE(local_asr::Root() == custom);

    // 进程重启（这里是重新加载配置）之后仍然是配置的目录。
    local_asr::SetRootOverride({});
    InitImeConfig();
    REQUIRE_EQ(GetConfiguredVoiceInput().local_asr_model_dir, custom_utf8);
    REQUIRE(local_asr::Root() == custom);

    // 清空（设置页的「恢复默认」）回到默认目录；首尾空白不算路径的一部分。
    REQUIRE(SetConfiguredVoiceInputString("local_asr_model_dir", "  "));
    REQUIRE(GetConfiguredVoiceInput().local_asr_model_dir.empty());
    REQUIRE(local_asr::Root() == default_root);
    InitImeConfig();
    REQUIRE(local_asr::Root() == default_root);
}
