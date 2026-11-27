#include "window/floating_toolbar_skin.h"

#include "skin/candidate_skin_catalog.h"
#include "window/candidate_skin_palette.h"

#include <algorithm>
#include <cmath>

namespace
{
void ApplyToolbarLayer(FloatingToolbarSkin &skin, const CandidateSkinCatalog::Package &layer, bool light)
{
    const CandidateSkinCatalog::ToolbarColors &colors = light ? layer.toolbarLight : layer.toolbarDark;
    skin.fill = ParseCandidateCssColor(colors.background, skin.fill);
    skin.border = ParseCandidateCssColor(colors.border, skin.border);
    skin.handle = ParseCandidateCssColor(colors.handle, skin.handle);
    skin.divider = ParseCandidateCssColor(colors.divider, skin.divider);
    skin.glyph = ParseCandidateCssColor(colors.icon, skin.glyph);
    skin.hover = ParseCandidateCssColor(colors.hover, skin.hover);
    if (!colors.active.empty())
    {
        skin.active = ParseCandidateCssColor(colors.active, skin.active);
        skin.activeExplicit = true;
    }
    if (!colors.activeIcon.empty())
    {
        skin.activeIcon = ParseCandidateCssColor(colors.activeIcon, skin.activeIcon);
        skin.activeIconExplicit = true;
    }
    if (layer.toolbarCornerRadiusDip)
    {
        skin.radius = static_cast<float>(*layer.toolbarCornerRadiusDip);
    }
    if (layer.toolbarIconCornerRadiusDip)
    {
        skin.iconRadius = static_cast<float>(*layer.toolbarIconCornerRadiusDip);
    }
}

float LinearizeChannel(float channel)
{
    return channel <= 0.03928f ? channel / 12.92f : std::pow((channel + 0.055f) / 1.055f, 2.4f);
}
} // namespace

float ToolbarColorLuminance(const D2D1_COLOR_F &color)
{
    return 0.2126f * LinearizeChannel(color.r) + 0.7152f * LinearizeChannel(color.g) +
           0.0722f * LinearizeChannel(color.b);
}

float ToolbarContrastRatio(const D2D1_COLOR_F &a, const D2D1_COLOR_F &b)
{
    const float la = ToolbarColorLuminance(a);
    const float lb = ToolbarColorLuminance(b);
    const float lighter = (std::max)(la, lb);
    const float darker = (std::min)(la, lb);
    return (lighter + 0.05f) / (darker + 0.05f);
}

void FinalizeToolbarActiveColors(FloatingToolbarSkin &skin)
{
    if (!skin.activeExplicit)
    {
        // 拖动条颜色就是各皮肤的强调色，拿它作点亮底色。
        skin.active = skin.handle;
        skin.active.a = 1.0f;
    }
    if (!skin.activeIconExplicit)
    {
        // 与点亮底色对比度更高的一方（近白或近黑）。
        const D2D1_COLOR_F white = D2D1::ColorF(0xFFFFFF);
        const D2D1_COLOR_F black = D2D1::ColorF(0x1A1A1A);
        skin.activeIcon =
            ToolbarContrastRatio(white, skin.active) >= ToolbarContrastRatio(black, skin.active) ? white : black;
    }
}

FloatingToolbarSkin ResolveFloatingToolbarSkin(const CandidateSkinCatalog::Package &baseLook, bool light)
{
    // 配色与圆角都来自基底清单的 [toolbar]；清单没写的项（不该发生）退回不透明的中性色。
    FloatingToolbarSkin skin{CandidateColorFromRgb(light ? 0xFFFFFF : 0x1A1A1A),
                             light ? D2D1::ColorF(0, 0.12f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f),
                             CandidateColorFromRgb(light ? 0x1A1A1A : 0xFFFFFF),
                             light ? D2D1::ColorF(0, 0.08f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.10f),
                             light ? D2D1::ColorF(0, 0.12f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.15f),
                             CandidateColorFromRgb(0x6B69D6),
                             CandidateColorFromRgb(0x6B69D6),
                             CandidateColorFromRgb(0xFFFFFF),
                             8.0f,
                             6.0f};
    ApplyToolbarLayer(skin, baseLook, light);
    return skin;
}

FloatingToolbarSkin ResolveFloatingToolbarSkin(const std::string &skinId, bool light)
{
    // 单次完整解析（测试与独立调用用）：没有外部覆盖层，这里直接把点亮配色回退补齐。
    FloatingToolbarSkin skin = ResolveFloatingToolbarSkin(CandidateSkinCatalog::FactoryLook(skinId), light);
    FinalizeToolbarActiveColors(skin);
    return skin;
}

void ApplyFloatingToolbarSkinOverrides(FloatingToolbarSkin &skin, const CandidateSkinCatalog::Package &package,
                                       bool light)
{
    ApplyToolbarLayer(skin, package, light);
}
