// 工具栏按钮键的状态、点亮配色的解析与回退，以及所有随包皮肤 × 深浅两套的点亮对比度。
#include "tests/includes/test_framework.h"

#include "skin/candidate_skin_catalog.h"
#include "window/candidate_skin_palette.h"
#include "window/floating_toolbar_skin.h"

#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#ifndef MSIME_REPO_SKINS_DIR
#define MSIME_REPO_SKINS_DIR "."
#endif

namespace
{
std::filesystem::path SkinsRoot()
{
    return std::filesystem::path(MSIME_REPO_SKINS_DIR);
}

// 外部皮肤（skins/<id>）解析出的工具栏配色，含点亮回退，与 presenter 的解析一致。
bool ResolveExternal(const std::string &id, bool light, FloatingToolbarSkin &out)
{
    std::string error;
    std::optional<CandidateSkinCatalog::Package> package = CandidateSkinCatalog::Load(SkinsRoot(), id, &error);
    if (!package)
    {
        return false;
    }
    const std::string base = package->base.empty() ? "fluent" : package->base;
    out = ResolveFloatingToolbarSkin(CandidateSkinCatalog::ResolveBuiltInLook(SkinsRoot(), base), light);
    ApplyFloatingToolbarSkinOverrides(out, *package, light);
    FinalizeToolbarActiveColors(out);
    return true;
}

void CheckContrast(const std::string &name, const FloatingToolbarSkin &skin)
{
    D2D1_COLOR_F bg = skin.fill;
    bg.a = 1.0f; // 亚克力/云母底色以不透明色调呈现。
    const float bgContrast = ToolbarContrastRatio(skin.active, bg);
    const float iconContrast = ToolbarContrastRatio(skin.activeIcon, skin.active);
    if (bgContrast < 3.0f || iconContrast < 3.0f)
    {
        std::printf("  %s: active/bg=%.2f icon/active=%.2f\n", name.c_str(), bgContrast, iconContrast);
    }
    REQUIRE(bgContrast >= 3.0f);
    REQUIRE(iconContrast >= 3.0f);
}
} // namespace

TEST_CASE(toolbar_button_states_include_minutes_and_voice)
{
    const std::vector<std::string> *minutes = CandidateSkinCatalog::ToolbarButtonStates("minutes");
    REQUIRE(minutes != nullptr);
    REQUIRE(minutes->size() == 3);
    REQUIRE_EQ((*minutes)[0], std::string("idle"));
    REQUIRE_EQ((*minutes)[1], std::string("recording"));
    REQUIRE_EQ((*minutes)[2], std::string("processing"));

    const std::vector<std::string> *voice = CandidateSkinCatalog::ToolbarButtonStates("voice");
    REQUIRE(voice != nullptr);
    REQUIRE(voice->size() == 2);
    REQUIRE_EQ((*voice)[0], std::string("idle"));
    REQUIRE_EQ((*voice)[1], std::string("recording"));

    // 旧键仍被解析器接受（旧皮肤写了不报错），只是不再有对应按钮。
    REQUIRE(CandidateSkinCatalog::ToolbarButtonStates("character_set") != nullptr);
    REQUIRE(CandidateSkinCatalog::ToolbarButtonStates("emoji") != nullptr);
    REQUIRE(CandidateSkinCatalog::ToolbarButtonStates("no_such_key") == nullptr);
}

TEST_CASE(toolbar_active_colors_fall_back_to_handle_and_contrast)
{
    // 未显式设置 active：取 handle，activeIcon 取与 active 对比度更高的白或近黑。
    FloatingToolbarSkin skin{};
    skin.fill = CandidateColorFromRgb(0x1A1A1A);
    skin.glyph = CandidateColorFromRgb(0xFFFFFF);
    skin.handle = CandidateColorFromRgb(0x07C160); // 绿色
    skin.activeExplicit = false;
    skin.activeIconExplicit = false;
    FinalizeToolbarActiveColors(skin);
    REQUIRE_EQ(FlattenCandidateColor(skin.active, skin.fill), RGB(7, 193, 96));
    // 绿色底上近黑比白对比更高。
    REQUIRE_EQ(FlattenCandidateColor(skin.activeIcon, skin.active), RGB(26, 26, 26));

    // 显式设置的 active / active_icon 不被回退覆盖。
    FloatingToolbarSkin explicitSkin{};
    explicitSkin.fill = CandidateColorFromRgb(0x1A1A1A);
    explicitSkin.handle = CandidateColorFromRgb(0x07C160);
    explicitSkin.active = CandidateColorFromRgb(0x123456);
    explicitSkin.activeIcon = CandidateColorFromRgb(0xABCDEF);
    explicitSkin.activeExplicit = true;
    explicitSkin.activeIconExplicit = true;
    FinalizeToolbarActiveColors(explicitSkin);
    REQUIRE_EQ(FlattenCandidateColor(explicitSkin.active, explicitSkin.fill), RGB(0x12, 0x34, 0x56));
    REQUIRE_EQ(FlattenCandidateColor(explicitSkin.activeIcon, explicitSkin.active), RGB(0xAB, 0xCD, 0xEF));
}

TEST_CASE(toolbar_builtin_skins_have_explicit_active_colors)
{
    // 出厂皮肤的清单写了 active / active_icon（显式一套），不依赖回退。
    for (const std::string &id : CandidateSkinCatalog::BuiltInIds())
    {
        for (const bool light : {false, true})
        {
            const FloatingToolbarSkin skin = ResolveFloatingToolbarSkin(id, light);
            REQUIRE(skin.activeExplicit);
            REQUIRE(skin.activeIconExplicit);
            CheckContrast(id + (light ? " light" : " dark"), skin);
        }
    }
    const FloatingToolbarSkin canvasDark = ResolveFloatingToolbarSkin("canvas", false);
    REQUIRE(canvasDark.activeExplicit);
}

TEST_CASE(toolbar_bundled_external_skins_pass_active_contrast)
{
    const char *bundled[] = {"acrylic",       "acrylic-glassy", "bigfish",      "bigfish-national-day",
                             "bigfish-peek",  "green_leaf",     "mica",         "mica-glassy",
                             "qq-blue",       "sakura-night",   "shoudao-blue", "sogou",
                             "sogou-classic", "wechat_glass",   "anime-demo",   "niya-demo",
                             "tokisaki"};
    for (const char *id : bundled)
    {
        for (const bool light : {false, true})
        {
            FloatingToolbarSkin skin{};
            if (!ResolveExternal(id, light, skin))
            {
                std::printf("  skipped (load failed): %s\n", id);
                continue;
            }
            REQUIRE(skin.activeExplicit);
            REQUIRE(skin.activeIconExplicit);
            CheckContrast(std::string(id) + (light ? " light" : " dark"), skin);
        }
    }
}
