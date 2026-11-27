#pragma once

#include <d2d1.h>
#include <string>

// Colors and corner radii of the D2D floating toolbar, one set per built-in
// skin and theme. Radii are in DIPs before the user scale.
struct FloatingToolbarSkin
{
    D2D1_COLOR_F fill;
    D2D1_COLOR_F border;
    D2D1_COLOR_F glyph;
    D2D1_COLOR_F hover;
    D2D1_COLOR_F divider;
    D2D1_COLOR_F handle;
    // 按钮点亮状态（会议纪要 / 语音输入）：active 是点亮底色，activeIcon 是点亮时的图标/文字色。
    // 皮肤没写时由 FinalizeToolbarActiveColors 回退：active 取 handle，activeIcon 按 active 的亮度取白或近黑。
    D2D1_COLOR_F active;
    D2D1_COLOR_F activeIcon;
    float radius;
    float iconRadius;
    // 内部记账：皮肤是否显式写了 active / active_icon。回退逻辑据此判断。
    bool activeExplicit = false;
    bool activeIconExplicit = false;
};

// WCAG 相对亮度（0–1），只看 RGB（工具栏底色按不透明处理）。
float ToolbarColorLuminance(const D2D1_COLOR_F &color);
// WCAG 对比度（1–21）。
float ToolbarContrastRatio(const D2D1_COLOR_F &a, const D2D1_COLOR_F &b);
// 把所有图层叠完后调用：未显式设置 active 时取 handle，未显式设置 activeIcon 时按 active 亮度取白或近黑
// （与 active 对比度更高的那个）。
void FinalizeToolbarActiveColors(FloatingToolbarSkin &skin);

namespace CandidateSkinCatalog
{
struct Package;
}

// The toolbar of a base skin's look (CandidateSkinCatalog::ResolveBuiltInLook): its [toolbar]
// colors and radii. External skins pass their base skin's look and then layer their own
// [toolbar] overrides with ApplyFloatingToolbarSkinOverrides.
FloatingToolbarSkin ResolveFloatingToolbarSkin(const CandidateSkinCatalog::Package &baseLook, bool light);

// Same, from the factory look of skinId (no data directory involved).
FloatingToolbarSkin ResolveFloatingToolbarSkin(const std::string &skinId, bool light);

// Applies an external skin's [toolbar] colors and corner radii for the given
// theme. Unset or unparsable values keep what the base skin resolved.
void ApplyFloatingToolbarSkinOverrides(FloatingToolbarSkin &skin, const CandidateSkinCatalog::Package &package,
                                       bool light);
