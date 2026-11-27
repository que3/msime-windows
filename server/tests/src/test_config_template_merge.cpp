#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "config/ime_config.h"
#include "tests/includes/test_framework.h"
#include <type_traits>
#include <fstream>
#include <iterator>

TEST_CASE(font_fallback_upgrade_preserves_legacy_fonts_and_order)
{
    const std::string next = "[appearance]\nfallback_fonts = [\"Noto Sans SC\", \"Microsoft YaHei\"]\n";
    const std::string old = "[appearance]\nfont = \"SimSun\"\ndefault_font = \"DengXian\"\n";
    const auto migrated = MergeConfigIntoTemplate(next, old, old);
    REQUIRE(migrated.find("[\"SimSun\", \"DengXian\"]") != std::string::npos);
    const std::string custom = "[appearance]\nfallback_fonts = [\n \"Font#1\", # comment\n \"Font]2\"\n]\n";
    REQUIRE(MergeConfigIntoTemplate(next, custom, next).find("Font]2") != std::string::npos);
    REQUIRE(MergeConfigIntoTemplate(next, "[appearance]\nfallback_fonts = []\n", next).find("fallback_fonts = []") !=
            std::string::npos);
}

TEST_CASE(radical_mode_upgrade_inherits_renamed_unicode_mode_switch)
{
    const std::string next = "[utility]\nradical_mode = true\n";
    const std::string old_template = "[utility]\nunicode_mode = true\n";
    // 关掉过旧开关的用户，升级后新开关也是关的；改名不能把 Shift+U 悄悄重新打开。
    REQUIRE(
        MergeConfigIntoTemplate(next, "[utility]\nunicode_mode = false\n", old_template).find("radical_mode = false") !=
        std::string::npos);
    REQUIRE(MergeConfigIntoTemplate(next, old_template, old_template).find("radical_mode = true") != std::string::npos);
    // 已经有新键时以新键为准，残留的旧键不再起作用。
    REQUIRE(MergeConfigIntoTemplate(next, "[utility]\nunicode_mode = false\nradical_mode = true\n", next)
                .find("radical_mode = true") != std::string::npos);
}

TEST_CASE(enumeration_comma_slash_defaults_on_only_for_new_installs)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    // 新装：没有旧配置，出厂模板里 \ 和 / 都开。
    const auto fresh = toml::parse(MergeConfigIntoTemplate(installed, "", ""));
    REQUIRE(fresh["input"]["enumeration_comma_backslash"].value_or(false));
    REQUIRE(fresh["input"]["enumeration_comma_slash"].value_or(false));
    // 升级：旧配置没有这两个键，保持原来只有 \ 出顿号。
    const std::string legacy = "[input]\npaired_punctuation = true\n";
    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, legacy, legacy));
    REQUIRE(upgraded["input"]["enumeration_comma_backslash"].value_or(false));
    REQUIRE(!upgraded["input"]["enumeration_comma_slash"].value_or(true));
    // 已经有这个键（新装后的下一次升级，或用户在设置页改过）时以用户的值为准。
    const std::string chosen = legacy + "enumeration_comma_slash = true\n";
    REQUIRE(
        toml::parse(MergeConfigIntoTemplate(installed, chosen, installed))["input"]["enumeration_comma_slash"].value_or(
            false));
    const auto again = MergeConfigIntoTemplate(installed, installed, installed);
    REQUIRE(toml::parse(again)["input"]["enumeration_comma_slash"].value_or(false));
}

TEST_CASE(shortcut_config_upgrade_preserves_word_selection_and_adds_defaults)
{
    const std::string old_config =
        "[input]\nword_to_character = true\n\n[keybindings]\nswitch_language_shift = false\n";
    const std::string new_template =
        "[input]\nword_to_character = false\nword_to_character_keys = \"brackets\"\n\n"
        "[keybindings]\nswitch_language_shift = true\ntoggle_character_set_ctrl_shift_f = true\n";
    const auto merged = MergeConfigIntoTemplate(new_template, old_config, "");
    REQUIRE(merged.find("word_to_character = true") != std::string::npos);
    REQUIRE(merged.find("word_to_character_keys = \"brackets\"") != std::string::npos);
    REQUIRE(merged.find("switch_language_shift = false") != std::string::npos);
    REQUIRE(merged.find("toggle_character_set_ctrl_shift_f = true") != std::string::npos);
}

TEST_CASE(commit_pinyin_shortcut_upgrade_adds_default_and_preserves_choice)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string legacy = "[keybindings]\nswitch_language_shift = true\n";
    // 升级：旧配置没有这个键，出厂模板补上默认值，否则模板缺键会让它每次升级都被丢掉。
    const auto added = toml::parse(MergeConfigIntoTemplate(installed, legacy, legacy));
    REQUIRE(added["keybindings"]["commit_pinyin_shift_enter"].value_or(false));
    // 用户在设置页关掉过，升级后必须还是关的。
    const std::string disabled = legacy + "commit_pinyin_shift_enter = false\n";
    const auto merged = toml::parse(MergeConfigIntoTemplate(installed, disabled, legacy));
    REQUIRE(!merged["keybindings"]["commit_pinyin_shift_enter"].value_or(true));
    REQUIRE(merged["keybindings"]["switch_language_shift"].value_or(false));
}

TEST_CASE(input_state_shortcut_upgrade_preserves_custom_and_disabled_bindings)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string legacy = "[keybindings]\nswitch_language_shift = true\n";
    const auto added = toml::parse(MergeConfigIntoTemplate(installed, legacy, legacy));
    for (const auto &definition : FanyImeInputStateShortcuts::Definitions)
    {
        REQUIRE_EQ(added["keybindings"][definition.key].value_or(std::string()),
                   std::string(definition.defaultBinding));
        for (const std::string binding : {"Ctrl+Shift+KeyG", ""})
        {
            const std::string configured = legacy + std::string(definition.key) + " = \"" + binding + "\"\n";
            const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, legacy));
            REQUIRE_EQ(merged["keybindings"][definition.key].value_or(std::string("missing")), binding);
            REQUIRE(merged["keybindings"]["switch_language_shift"].value_or(false));
        }
    }
}

TEST_CASE(config_merge_adds_default_caret_state_indicator)
{
    const std::string template_text = "[general]\nfloating_toolbar = true\ncaret_state_indicator = "
                                      "false\ncaret_state_indicator_position = \"top-left\"\n";
    const std::string old_config = "[general]\nfloating_toolbar = false\n";
    const std::string baseline = "[general]\nfloating_toolbar = true\n";
    const auto merged = MergeConfigIntoTemplate(template_text, old_config, baseline);
    REQUIRE(merged.find("floating_toolbar = false") != std::string::npos);
    REQUIRE(merged.find("caret_state_indicator = false") != std::string::npos);
    REQUIRE(merged.find("caret_state_indicator_position = \"top-left\"") != std::string::npos);
}

TEST_CASE(shipped_caret_indicator_defaults_and_upgrade_behavior)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    REQUIRE(!toml::parse(installed)["general"]["caret_state_indicator"].value_or(true));
    REQUIRE(!toml::parse(working)["general"]["caret_state_indicator"].value_or(true));
    // value_or(true) also fails when a template omits the key: an upgrade
    // would then drop a user's choice (MergeConfigIntoTemplate keeps only
    // keys the shipped template has).
    REQUIRE(!toml::parse(installed)["general"]["caret_state_indicator_on_focus"].value_or(true));
    REQUIRE(!toml::parse(working)["general"]["caret_state_indicator_on_focus"].value_or(true));
    const std::string focus_opt_in = "[general]\nfloating_toolbar = true\ncaret_state_indicator_on_focus = true\n";
    const std::string focus_baseline = "[general]\nfloating_toolbar = true\ncaret_state_indicator_on_focus = false\n";
    REQUIRE(toml::parse(MergeConfigIntoTemplate(installed, focus_opt_in,
                                                focus_baseline))["general"]["caret_state_indicator_on_focus"]
                .value_or(false));

    const std::string old_template = "[general]\nfloating_toolbar = true\n";
    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, old_template, old_template));
    REQUIRE(!upgraded["general"]["caret_state_indicator"].value_or(true));

    const std::string enabled = "[general]\nfloating_toolbar = true\ncaret_state_indicator = true\n";
    const auto preserved = toml::parse(MergeConfigIntoTemplate(installed, enabled, old_template));
    REQUIRE(preserved["general"]["caret_state_indicator"].value_or(false));

    // SPEC2 §5：用户文件里有这个键就原样保留，哪怕它和上一版基线相同（以前这种情况被当成「没动过」而跟
    // 随新默认，现在不再这样）——升级不改用户已有的设置。
    const auto changed = toml::parse(MergeConfigIntoTemplate(installed, enabled, enabled));
    REQUIRE(changed["general"]["caret_state_indicator"].value_or(false));
    const std::string previous_off = "[general]\nfloating_toolbar = true\ncaret_state_indicator = false\n";
    const auto opted_in = toml::parse(MergeConfigIntoTemplate(installed, enabled, previous_off));
    REQUIRE(opted_in["general"]["caret_state_indicator"].value_or(false));
}

TEST_CASE(shipped_english_first_page_count_defaults_and_upgrade_preserve_user_choice)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});
    REQUIRE_EQ(toml::parse(installed)["general"]["cn_en_mixed_input_first_page_count"].value_or(0), 1);
    REQUIRE_EQ(toml::parse(working)["general"]["cn_en_mixed_input_first_page_count"].value_or(0), 1);

    const std::string old_template = "[general]\ncn_en_mixed_input = true\n";
    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, old_template, old_template));
    REQUIRE_EQ(upgraded["general"]["cn_en_mixed_input_first_page_count"].value_or(0), 1);
    for (const int count : {1, 2, 3})
    {
        const auto configured = old_template + "cn_en_mixed_input_first_page_count = " + std::to_string(count) + "\n";
        for (const auto &baseline : {std::string(), old_template, installed})
        {
            const auto preserved = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
            REQUIRE_EQ(preserved["general"]["cn_en_mixed_input_first_page_count"].value_or(0), count);
        }
    }
}

TEST_CASE(shipped_tsf_diagnostic_log_survives_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string configured = "[general]\ntsf_diagnostic_log = true\n";
    const std::string legacy_template = "[general]\ndiagnostic_log = false\n";

    for (const auto &baseline : {std::string(), legacy_template, installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        REQUIRE(merged["general"]["tsf_diagnostic_log"].value_or(false));
    }
    REQUIRE(!toml::parse(installed)["general"]["tsf_diagnostic_log"].value_or(true));
}

TEST_CASE(shipped_shuangpin_helpcode_triggers_default_and_survive_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto fresh = toml::parse(installed);
    REQUIRE(fresh["helpcode"]["shuangpin_helpcode_direct"].value_or(false));
    REQUIRE(!fresh["helpcode"]["shuangpin_helpcode_trigger_backtick"].value_or(true));
    REQUIRE(fresh["helpcode"]["shuangpin_helpcode_trigger_semicolon"].value_or(false));
    REQUIRE(!fresh["helpcode"]["shuangpin_helpcode_trigger_uppercase"].value_or(true));

    const std::string configured = "[helpcode]\nshuangpin_helpcode_direct = false\n"
                                   "shuangpin_helpcode_trigger_backtick = true\n"
                                   "shuangpin_helpcode_trigger_semicolon = false\n"
                                   "shuangpin_helpcode_trigger_uppercase = true\n";
    for (const auto &baseline : {std::string(), installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        REQUIRE(!merged["helpcode"]["shuangpin_helpcode_direct"].value_or(true));
        REQUIRE(merged["helpcode"]["shuangpin_helpcode_trigger_backtick"].value_or(false));
        REQUIRE(!merged["helpcode"]["shuangpin_helpcode_trigger_semicolon"].value_or(true));
        REQUIRE(merged["helpcode"]["shuangpin_helpcode_trigger_uppercase"].value_or(false));
    }
}

TEST_CASE(shipped_vim_mode_apps_survive_template_upgrade)
{
    // Only the TSF DLL reads this list; the template is what keeps it across upgrades.
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto shipped_config = toml::parse(installed);
    const auto *shipped = shipped_config["input"]["vim_mode_apps"].as_array();
    REQUIRE(shipped != nullptr && shipped->empty());

    const std::string configured = "[input]\nvim_mode_apps = [\n  \"Code.exe\", # VS Code\n  \"gvim.exe\",\n]\n";
    for (const auto &baseline : {std::string(), installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        const auto *apps = merged["input"]["vim_mode_apps"].as_array();
        REQUIRE(apps != nullptr && apps->size() == 2);
        REQUIRE((*apps)[0].value_or(std::string()) == "Code.exe");
        REQUIRE((*apps)[1].value_or(std::string()) == "gvim.exe");
    }
}

TEST_CASE(candidate_key_config_rejects_invalid_groups_without_changing_state)
{
    const auto keys = GetConfiguredWordToCharacterKeys();
    const bool enabled = GetConfiguredWordToCharacterEnabled();
    const bool brackets = GetConfiguredPagingBracketsEnabled();
    const bool minus = GetConfiguredPagingMinusEqualEnabled();
    REQUIRE(!SetConfiguredWordToCharacterKeys("unsupported"));
    REQUIRE_EQ(GetConfiguredWordToCharacterKeys(), keys);
    REQUIRE_EQ(GetConfiguredWordToCharacterEnabled(), enabled);
    REQUIRE_EQ(GetConfiguredPagingBracketsEnabled(), brackets);
    REQUIRE_EQ(GetConfiguredPagingMinusEqualEnabled(), minus);
}

TEST_CASE(config_merge_keeps_customized_values_and_adds_new_keys)
{
    const std::string template_text = "[general]\n"
                                      "# 悬浮工具栏\n"
                                      "floating_toolbar = true\n"
                                      "cn_en_mixed_input = true\n"
                                      "\n"
                                      "[input]\n"
                                      "schema = \"shuangpin\" # 可选：quanpin/shuangpin\n";
    const std::string user_text = "[general]\n"
                                  "floating_toolbar = false\n"
                                  "\n"
                                  "[input]\n"
                                  "schema = \"quanpin\"\n";
    const std::string baseline_text = "[general]\n"
                                      "floating_toolbar = true\n"
                                      "\n"
                                      "[input]\n"
                                      "schema = \"shuangpin\"\n";

    const std::string expected = "[general]\n"
                                 "# 悬浮工具栏\n"
                                 "floating_toolbar = false\n"
                                 "cn_en_mixed_input = true\n"
                                 "\n"
                                 "[input]\n"
                                 "schema = \"quanpin\" # 可选：quanpin/shuangpin\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text), expected);
}

// SPEC2 §5：升级不改用户已有的设置。用户配置里已有、新版也还有的键，值原样保留——哪怕它仍等于旧版
// 默认值，也不因为新版默认值变了而跟着变。只有新版新增的键才取新默认值。
TEST_CASE(config_merge_keeps_existing_user_values_even_when_new_default_changed)
{
    const std::string template_text = "[appearance]\npage_size = 9\nfont_size = 18\nnew_key = \"fresh\"\n";
    // 用户从没动过 page_size（仍是旧默认 8），改过 font_size。
    const std::string user_text = "[appearance]\npage_size = 8\nfont_size = 20\n";
    const std::string baseline_text = "[appearance]\npage_size = 8\nfont_size = 16\n";

    // page_size 仍等于旧默认，但用户文件里有这个键 -> 原样保留 8，不因为新默认变成 9 而跟着变；
    // font_size 被用户改过 -> 保留 20；new_key 是新增键，用户没有 -> 取新默认。
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text),
               "[appearance]\npage_size = 8\nfont_size = 20\nnew_key = \"fresh\"\n");
    // 有没有基线都一样：基线不再影响「保留还是跟随新默认」的判断，只有键在不在用户文件里才算数。
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()),
               "[appearance]\npage_size = 8\nfont_size = 20\nnew_key = \"fresh\"\n");
}

// SPEC2 §5：拿真实的 v0.15.0 出厂模板（= 基线提交 6c587f6f）构造「用户改过若干项」的配置，升级合并到本版
// 模板后逐键断言：用户改过的键保留改后的值，没改过的键保留 v0.15.0 的值（不被新默认翻掉），每功能代理键
// （ai_assistant.proxy_mode 与本轮新增的 ai_service.proxy_mode）取新默认 none。
TEST_CASE(upgrade_from_v0_15_0_keeps_user_values_and_adds_per_feature_proxy_keys)
{
    std::ifstream old_in(MSIME_V0_15_0_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(old_in));
    const std::string v0150((std::istreambuf_iterator<char>(old_in)), {});
    std::ifstream new_in(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(new_in));
    const std::string installed((std::istreambuf_iterator<char>(new_in)), {});

    // v0.15.0 出厂模板里没有 ai_assistant.proxy_mode，也没有 [ai_service] 段；新版模板里有。
    const auto v0150_tbl = toml::parse(v0150);
    REQUIRE(!v0150_tbl["ai_assistant"].as_table()->contains("proxy_mode"));
    REQUIRE(!v0150_tbl.contains("ai_service"));
    const auto installed_tbl = toml::parse(installed);
    REQUIRE_EQ(installed_tbl["ai_assistant"]["proxy_mode"].value_or(std::string()), std::string("none"));
    REQUIRE_EQ(installed_tbl["ai_service"]["proxy_mode"].value_or(std::string()), std::string("none"));

    // 用户在 v0.15.0 上改过若干项（锚点字符串在模板里唯一）。
    const std::pair<std::string, std::string> edits[] = {
        {"candidate_skin = \"fluent\"", "candidate_skin = \"willow_green\""},
        {"candidate_window_layout = \"horizontal\"", "candidate_window_layout = \"vertical\""},
        {"local_asr_model = \"x-asr-zh-en-streaming\"", "local_asr_model = \"sense-voice-small\""},
        {"polish_text = false", "polish_text = true"},
        {"row_select_mode = \"tab\"", "row_select_mode = \"ctrl\""},
        {"candidate_limit = 3", "candidate_limit = 7"},
        {"mute_system_audio = true", "mute_system_audio = false"},
    };
    std::string user = v0150;
    for (const auto &edit : edits)
    {
        const size_t at = user.find(edit.first);
        REQUIRE(at != std::string::npos);
        user.replace(at, edit.first.size(), edit.second);
    }

    const std::string merged_text = MergeConfigIntoTemplate(installed, user, v0150);
    const auto merged = toml::parse(merged_text);

    // 用户改过的键：保留改后的值。
    REQUIRE_EQ(merged["appearance"]["candidate_skin"].value_or(std::string()), std::string("willow_green"));
    REQUIRE_EQ(merged["appearance"]["candidate_window_layout"].value_or(std::string()), std::string("vertical"));
    REQUIRE_EQ(merged["voice_input"]["local_asr_model"].value_or(std::string()), std::string("sense-voice-small"));
    REQUIRE(merged["voice_input"]["polish_text"].value_or(false));
    REQUIRE_EQ(merged["ai_assistant"]["row_select_mode"].value_or(std::string()), std::string("ctrl"));
    REQUIRE_EQ(merged["ai_assistant"]["candidate_limit"].value_or(0), 7);
    REQUIRE(!merged["voice_input"]["mute_system_audio"].value_or(true));

    // 没改过的键：逐键对回 v0.15.0 的值，不被新版默认翻掉。
    const std::pair<const char *, const char *> unchanged[] = {
        {"voice_input", "hotkey_mode"}, {"voice_input", "language"},   {"voice_input", "hotkey_hold_space_lock"},
        {"ai_assistant", "provider"},   {"ai_assistant", "json_mode"}, {"network", "proxy_mode"},
    };
    for (const auto &key : unchanged)
    {
        const auto &before = v0150_tbl[key.first][key.second];
        const auto &after = merged[key.first][key.second];
        if (before.is_string())
            REQUIRE_EQ(after.value_or(std::string("<x>")), before.value_or(std::string("<y>")));
        else if (before.is_boolean())
            REQUIRE_EQ(after.value_or(false), before.value_or(true));
    }

    // 每功能代理键：取新默认 none（ai_assistant.proxy_mode 旧轮已加；ai_service.proxy_mode 本轮新增）。
    REQUIRE_EQ(merged["ai_assistant"]["proxy_mode"].value_or(std::string()), std::string("none"));
    REQUIRE_EQ(merged["ai_service"]["proxy_mode"].value_or(std::string()), std::string("none"));
}

// 0.10.0 把这些键的出厂值改成了新装用户的默认。从 0.9.5 升级上来、一直用着旧默认值的用户，升级后
// 必须还是原来的行为：辅助码不能被关掉，横竖排和皮肤不能被换掉。
TEST_CASE(shipped_fresh_install_defaults_do_not_flip_upgraded_users)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const std::string previous_defaults = "[general]\nemoji_mixed_input = true\ncandidate_translations = true\n"
                                          "floating_toolbar_font_size = 24\nsymbol_mixed_input = false\n"
                                          "[association]\nsentence_wordlattice = true\n"
                                          "[input]\ndefault_ime_mode = \"english\"\n"
                                          "[appearance]\ncandidate_window_layout = \"vertical\"\n"
                                          "candidate_skin = \"willow_green\"\n"
                                          "[helpcode]\nshuangpin_helpcode = true\nquanpin_helpcode = true\n"
                                          "[utility]\nemoji_mode = true # Shift+E\nkaomoji_mode = true\n"
                                          "quick_phrase_candidates = false\ndate_time_candidates = false\n"
                                          "date_time_menu = true\n"
                                          "[voice_input]\nvoice_input = true\n"
                                          "[ai_assistant]\nenabled = true\n";

    const auto upgraded = toml::parse(MergeConfigIntoTemplate(installed, previous_defaults, previous_defaults));
    REQUIRE(upgraded["general"]["emoji_mixed_input"].value_or(false));
    // 这个键现在是 Server 内部维护的，老用户开过翻译留下的 true 不带进新配置。
    REQUIRE(!upgraded["general"]["candidate_translations"].value_or(true));
    REQUIRE_EQ(upgraded["general"]["floating_toolbar_font_size"].value_or(0), 24);
    // 0.14.0 新装默认混入符号、快捷短语、日期时间并去掉「📅日期」入口；老用户的候选保持原样。
    REQUIRE(!upgraded["general"]["symbol_mixed_input"].value_or(true));
    REQUIRE(!upgraded["utility"]["quick_phrase_candidates"].value_or(true));
    REQUIRE(!upgraded["utility"]["date_time_candidates"].value_or(true));
    REQUIRE(upgraded["utility"]["date_time_menu"].value_or(false));
    // 0.12.0 起 sc.lm 改为按需下载，新装默认关；升级用户的模型由安装器挪进 models\language-model\，开关保持原样。
    REQUIRE(upgraded["association"]["sentence_wordlattice"].value_or(false));
    REQUIRE_EQ(upgraded["input"]["default_ime_mode"].value_or(std::string()), std::string("english"));
    REQUIRE_EQ(upgraded["appearance"]["candidate_window_layout"].value_or(std::string()), std::string("vertical"));
    REQUIRE_EQ(upgraded["appearance"]["candidate_skin"].value_or(std::string()), std::string("willow_green"));
    REQUIRE(upgraded["helpcode"]["shuangpin_helpcode"].value_or(false));
    REQUIRE(upgraded["helpcode"]["quanpin_helpcode"].value_or(false));
    REQUIRE(upgraded["utility"]["emoji_mode"].value_or(false));
    REQUIRE(upgraded["utility"]["kaomoji_mode"].value_or(false));
    REQUIRE(upgraded["voice_input"]["voice_input"].value_or(false));
    REQUIRE(upgraded["ai_assistant"]["enabled"].value_or(false));

    // 新装用户拿到的是模板本身。
    const auto fresh = toml::parse(installed);
    REQUIRE_EQ(fresh["appearance"]["candidate_window_layout"].value_or(std::string()), std::string("horizontal"));
    REQUIRE(!fresh["helpcode"]["shuangpin_helpcode"].value_or(true));
    REQUIRE(!fresh["association"]["sentence_wordlattice"].value_or(true));
    REQUIRE(!fresh["general"]["candidate_translations"].value_or(true));
    REQUIRE_EQ(fresh["voice_input"]["local_asr_model"].value_or(std::string()), std::string("x-asr-zh-en-streaming"));
    REQUIRE(fresh["general"]["symbol_mixed_input"].value_or(false));
    REQUIRE(fresh["utility"]["quick_phrase_candidates"].value_or(false));
    REQUIRE(fresh["utility"]["date_time_candidates"].value_or(false));
    REQUIRE(!fresh["utility"]["date_time_menu"].value_or(true));
}

TEST_CASE(config_merge_drops_keys_and_sections_absent_from_template)
{
    const std::string template_text = "[general]\nkept = true\n";
    const std::string user_text = "[general]\nkept = false\nretired = 1\n\n[gone]\nvalue = \"x\"\n";

    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()), "[general]\nkept = false\n");
}

TEST_CASE(config_merge_keeps_all_user_values_without_a_baseline)
{
    // 从没有 config.base.toml 的旧版本升级时，无法区分「用户改的」和「旧默认值」。接口凭证现在在 [ai_service]。
    const std::string template_text =
        "[ai_service]\ntoken_openai = \"<YOUR_POLISH_TOKEN_OPENAI>\"\nmodel_openai = \"\"\n";
    const std::string user_text = "[ai_service]\ntoken_openai = \"sk-real-token\"\nmodel_openai = \"qwen3\"\n";

    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()),
               "[ai_service]\ntoken_openai = \"sk-real-token\"\nmodel_openai = \"qwen3\"\n");
}

TEST_CASE(config_merge_handles_multiline_string_values)
{
    const std::string template_text = "[ai_assistant]\n"
                                      "prompt = \"\"\"new\ndefault prompt\"\"\"\n"
                                      "model = \"v2\"\n";
    const std::string user_text = "[ai_assistant]\n"
                                  "prompt = \"\"\"my\nown prompt\"\"\"\n"
                                  "model = \"v1\"\n";
    const std::string baseline_text = "[ai_assistant]\n"
                                      "prompt = \"\"\"old\ndefault prompt\"\"\"\n"
                                      "model = \"v1\"\n";

    // SPEC2 §5：model 用户文件里有、仍等于旧默认，也原样保留 v1（不再跟随新默认 v2）。
    const std::string expected = "[ai_assistant]\n"
                                 "prompt = \"\"\"my\nown prompt\"\"\"\n"
                                 "model = \"v1\"\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text), expected);
}

TEST_CASE(config_merge_ignores_assignments_inside_multiline_strings)
{
    const std::string template_text = "[ai_assistant]\n"
                                      "prompt = \"\"\"say hi\"\"\"\n"
                                      "model = \"v2\"\n";
    // prompt 正文里的 model = ... 只是提示词内容，不能被当成一个键。
    const std::string user_text = "[ai_assistant]\n"
                                  "prompt = \"\"\"say hi\nmodel = \"hijacked\"\n\"\"\"\n";

    const std::string expected = "[ai_assistant]\n"
                                 "prompt = \"\"\"say hi\nmodel = \"hijacked\"\n\"\"\"\n"
                                 "model = \"v2\"\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()), expected);
}

TEST_CASE(config_merge_ignores_commented_out_keys)
{
    const std::string template_text = "[input]\n# schema = \"wubi\"\nschema = \"shuangpin\"\n";
    const std::string user_text = "[input]\n# schema = \"quanpin\"\nschema = \"wubi\"\n";

    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, std::string()),
               "[input]\n# schema = \"wubi\"\nschema = \"wubi\"\n");
}

TEST_CASE(configured_voice_input_is_handed_out_as_a_snapshot)
{
    // LoadImeConfig rewrites the whole voice config on the IPC worker thread while the voice control thread and the
    // low-level keyboard hook read it. Handing out a reference lets those readers walk strings that are being
    // rewritten, so this accessor must return a snapshot by value.
    REQUIRE(!std::is_reference_v<decltype(GetConfiguredVoiceInput())>);
    REQUIRE((std::is_same_v<decltype(GetConfiguredVoiceInput()), VoiceInputConfig>));

    const VoiceInputConfig snapshot = GetConfiguredVoiceInput();
    REQUIRE_EQ(snapshot.commit_mode, VoiceInputConfig().commit_mode);
}

// 候选词翻译和各家在线翻译服务已经移除。读取安装器真正分发的模板：旧配置里这些分节（连同填过的真凭证）
// 升级后整节不再出现——凭证兜底重放不能把它们带回来；[general] candidate_translations 这个键还在，
// 但那是 Server 内部维护的，取模板的 false。两份模板里都不能再有翻译相关的键。
TEST_CASE(shipped_template_drops_removed_translation_settings_on_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});
    const auto working_path =
        std::filesystem::path(MSIME_DEFAULT_CONFIG_PATH).parent_path().parent_path().parent_path() /
        "server/assets/config/config.toml";
    std::ifstream development(working_path, std::ios::binary);
    REQUIRE(static_cast<bool>(development));
    const std::string working((std::istreambuf_iterator<char>(development)), {});

    const char *const removed_sections[] = {"tencent_tmt",        "aliyun_mt",   "niutrans",
                                            "custom_translation", "translation", "bilibili_translate"};
    for (const std::string *text : {&installed, &working})
    {
        const auto shipped = toml::parse(*text);
        for (const char *section : removed_sections)
            REQUIRE(!shipped.contains(section));
        REQUIRE(!shipped["general"]["candidate_translations"].value_or(true));
        REQUIRE(!shipped["general"].as_table()->contains("candidate_translation_show_pos"));
        REQUIRE(!shipped["general"].as_table()->contains("candidate_translation_single_sense"));
    }

    const std::string configured =
        "[general]\ncandidate_translations = true\ncandidate_translation_show_pos = false\n"
        "[translation]\nprovider = \"custom\"\n"
        "[custom_translation]\nenabled = true\nendpoint = \"https://translation.example/translate\"\n"
        "api_key = \"real-api-key\"\n"
        "[tencent_tmt]\nsecret_id = \"real-secret-id\"\nsecret_key = \"real-secret-key\"\ntarget_language = \"ja\"\n"
        "[aliyun_mt]\nsecret_id = \"real-aliyun-id\"\nsecret_key = \"real-aliyun-key\"\n"
        "[niutrans]\napp_id = \"real-app-id\"\napikey = \"real-apikey\"\n"
        "[bilibili_translate]\nmodel = \"Index-Translate-9B\"\n";
    const std::string legacy_template = "[general]\ncandidate_translations = false\n[tencent_tmt]\nenabled = true\n";
    for (const auto &baseline : {std::string(), legacy_template, installed})
    {
        const std::string merged_text = MergeConfigIntoTemplate(installed, configured, baseline);
        const auto merged = toml::parse(merged_text);
        for (const char *section : removed_sections)
            REQUIRE(!merged.contains(section));
        REQUIRE(merged_text.find("real-") == std::string::npos);
        REQUIRE(!merged["general"]["candidate_translations"].value_or(true));
        REQUIRE(!merged["general"].as_table()->contains("candidate_translation_show_pos"));
    }
}

// [ai_service] 迁移：从 v0.15.1 那种「polish_* 在 [voice_input]」的配置升级，接口配置逐项搬进 [ai_service]，
// 旧键在 [voice_input] 消失；Token 的明文与密文两种形态都原样搬（密文不在合并时解密）；全新安装得到模板默认。
TEST_CASE(config_merge_moves_voice_polish_interface_into_ai_service)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});

    // v0.15.1 风格：provider、每服务商的地址 / 模型 / Token（claude 用密文、openai 用明文）、每功能代理，
    // 全在 [voice_input]，并保留润色开关和提示词。
    const std::string user =
        "[voice_input]\nvoice_input = true\npolish_text = true\npolish_prompt_id = \"faithful\"\n"
        "polish_provider = \"claude\"\npolish_proxy_mode = \"global\"\n"
        "polish_endpoint_openai = \"http://192.168.1.10:8000/v1\"\npolish_model_openai = \"qwen3\"\n"
        "polish_token_openai = \"sk-openai-plain\"\n"
        "polish_endpoint_claude = \"http://10.0.0.8:8080/v1/messages\"\npolish_model_claude = \"claude-model\"\n"
        "polish_token_claude = \"dpapi:CIPHERTEXT\"\n";
    for (const auto &baseline : {std::string(), user, installed})
    {
        const std::string merged_text = MergeConfigIntoTemplate(installed, user, baseline);
        const auto merged = toml::parse(merged_text);
        // 逐项搬到 [ai_service]。
        REQUIRE_EQ(merged["ai_service"]["provider"].value_or(std::string()), std::string("claude"));
        REQUIRE_EQ(merged["ai_service"]["proxy_mode"].value_or(std::string()), std::string("global"));
        REQUIRE_EQ(merged["ai_service"]["endpoint_openai"].value_or(std::string()),
                   std::string("http://192.168.1.10:8000/v1"));
        REQUIRE_EQ(merged["ai_service"]["model_openai"].value_or(std::string()), std::string("qwen3"));
        REQUIRE_EQ(merged["ai_service"]["token_openai"].value_or(std::string()), std::string("sk-openai-plain"));
        REQUIRE_EQ(merged["ai_service"]["endpoint_claude"].value_or(std::string()),
                   std::string("http://10.0.0.8:8080/v1/messages"));
        REQUIRE_EQ(merged["ai_service"]["model_claude"].value_or(std::string()), std::string("claude-model"));
        // 密文原样搬，不在合并时解密。
        REQUIRE_EQ(merged["ai_service"]["token_claude"].value_or(std::string()), std::string("dpapi:CIPHERTEXT"));
        // 开关和提示词留在 [voice_input]；接口键在 [voice_input] 消失。
        REQUIRE(merged["voice_input"]["polish_text"].value_or(false));
        REQUIRE_EQ(merged["voice_input"]["polish_prompt_id"].value_or(std::string()), std::string("faithful"));
        for (const char *gone :
             {"polish_provider", "polish_proxy_mode", "polish_endpoint_openai", "polish_model_openai",
              "polish_token_openai", "polish_endpoint_claude", "polish_model_claude", "polish_token_claude"})
            REQUIRE(!merged["voice_input"].as_table()->contains(gone));
    }

    // 全新安装（没有旧配置）：[ai_service] 就是模板默认（provider openai、各槽空、proxy none）。
    const auto fresh = toml::parse(MergeConfigIntoTemplate(installed, "", ""));
    REQUIRE_EQ(fresh["ai_service"]["provider"].value_or(std::string()), std::string("openai"));
    REQUIRE_EQ(fresh["ai_service"]["proxy_mode"].value_or(std::string()), std::string("none"));
    REQUIRE_EQ(fresh["ai_service"]["endpoint_openai"].value_or(std::string("x")), std::string());
    REQUIRE_EQ(fresh["ai_service"]["token_claude"].value_or(std::string("x")), std::string());
}

// 模板漂移：新模板意外漏掉了某个 token 键。用户填过的真 token 不能因此被丢弃，
// 必须被重新写回它所属的分节。
TEST_CASE(config_merge_reappends_real_credentials_absent_from_template)
{
    const std::string template_text = "[ai_assistant]\nprovider = \"deepseek\"\nmodel = \"v2\"\n";
    const std::string user_text =
        "[ai_assistant]\nprovider = \"deepseek\"\ntoken = \"sk-real-secret\"\ntoken_openai = \"sk-openai-real\"\n";
    const auto merged = toml::parse(MergeConfigIntoTemplate(template_text, user_text, std::string()));
    REQUIRE_EQ(merged["ai_assistant"]["token"].value_or(std::string()), std::string("sk-real-secret"));
    REQUIRE_EQ(merged["ai_assistant"]["token_openai"].value_or(std::string()), std::string("sk-openai-real"));
}

// 用户从没填过这个 token（文件里还是占位符）：占位符不是用户设过的凭据，升级跟随新模板的默认占位符，
// 不把旧占位符粘住。只有真凭据（见其它用例）才原样保留。
TEST_CASE(config_merge_keeps_new_placeholder_for_untouched_credential)
{
    const std::string template_text = "[ai_assistant]\ntoken = \"<YOUR_AI_TOKEN_DEEPSEEK>\"\n";
    const std::string user_text = "[ai_assistant]\ntoken = \"<YOUR_OLD_TOKEN>\"\n";
    const std::string baseline_text = "[ai_assistant]\ntoken = \"<YOUR_OLD_TOKEN>\"\n";
    REQUIRE_EQ(MergeConfigIntoTemplate(template_text, user_text, baseline_text),
               "[ai_assistant]\ntoken = \"<YOUR_AI_TOKEN_DEEPSEEK>\"\n");
}

// 抢救路径的核心：一份解析不过的 config.toml（这里结尾留了半行）仍能逐行捞回前面的真 token，
// 重放到新模板上。SyncConfigWithInstalledTemplate 的 unparseable 分支走的正是这条 Merge。
TEST_CASE(config_salvage_recovers_credentials_from_unparseable_config)
{
    const std::string corrupt = "[ai_assistant]\ntoken = \"sk-real-secret\"\nmodel = \"v1\"\nbroken = \n";
    bool corrupt_parses = true;
    try
    {
        (void)toml::parse(corrupt);
    }
    catch (const toml::parse_error &)
    {
        corrupt_parses = false;
    }
    REQUIRE(!corrupt_parses);

    const std::string template_text = "[ai_assistant]\ntoken = \"<YOUR_AI_TOKEN_DEEPSEEK>\"\nmodel = \"v2\"\n";
    const auto salvaged = toml::parse(MergeConfigIntoTemplate(template_text, corrupt, std::string()));
    REQUIRE_EQ(salvaged["ai_assistant"]["token"].value_or(std::string()), std::string("sk-real-secret"));
}

// 读取安装器真正分发的模板，逐个分节确认所有凭证类键都能挺过升级——无论有没有基线。
TEST_CASE(shipped_credentials_survive_template_upgrade)
{
    std::ifstream input(MSIME_DEFAULT_CONFIG_PATH, std::ios::binary);
    REQUIRE(static_cast<bool>(input));
    const std::string installed((std::istreambuf_iterator<char>(input)), {});

    // v0.15.1 风格的用户配置：润色 Token 在 [voice_input] 的 polish_token_*，升级后搬进 [ai_service]。
    const std::string configured = "[voice_input]\npolish_token_openai = \"real-polish-openai\"\n"
                                   "polish_token_claude = \"real-polish-claude\"\n"
                                   // 云端识别与旧润色服务商的凭证已经退役：不再随升级带过去。
                                   "asr_token = \"real-asr\"\nasr_token_doubao = \"real-doubao\"\n"
                                   "polish_token_deepseek = \"real-polish\"\n"
                                   "[ai_assistant]\ntoken = \"real-ai\"\ntoken_openai = \"real-ai-openai\"\n";

    for (const auto &baseline : {std::string(), installed})
    {
        const auto merged = toml::parse(MergeConfigIntoTemplate(installed, configured, baseline));
        // 润色 Token 搬进 [ai_service]，不再留在 [voice_input]。
        REQUIRE_EQ(merged["ai_service"]["token_openai"].value_or(std::string()), std::string("real-polish-openai"));
        REQUIRE_EQ(merged["ai_service"]["token_claude"].value_or(std::string()), std::string("real-polish-claude"));
        for (const char *retired :
             {"asr_token", "asr_token_doubao", "polish_token_deepseek", "polish_token_openai", "polish_token_claude"})
            REQUIRE(!merged["voice_input"].as_table()->contains(retired));
        REQUIRE_EQ(merged["ai_assistant"]["token"].value_or(std::string()), std::string("real-ai"));
        REQUIRE_EQ(merged["ai_assistant"]["token_openai"].value_or(std::string()), std::string("real-ai-openai"));
    }
}
