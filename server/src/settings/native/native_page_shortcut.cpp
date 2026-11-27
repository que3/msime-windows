#include "settings/native/native_settings_pages.h"

#include "voice-input/voice_hotkey_chord.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Window.h"

#include <algorithm>
#include <map>
#include <optional>
#include <regex>

// partials/shortcut.html + modules/shortcut.ts + modules/shortcut-recorder.ts +
// styles/modules/shortcut.css
namespace native_settings
{
namespace
{
TextStyle Font(float size, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL, float lineHeight = 0.0f,
               bool wrap = false)
{
    TextStyle style;
    style.size = size;
    style.weight = weight;
    style.lineHeight = lineHeight;
    style.wrap = wrap;
    return style;
}

// `.section.shortcut-section { padding: 0; overflow: hidden }`: the card without the
// standard 20px 24px padding; rows draw edge to edge.
class FlatSection : public msimeui::Container
{
  public:
    explicit FlatSection(VisualPtr child) : msimeui::Container(std::move(child))
    {
        SetMargin({0.0f, 0.0f, 0.0f, 18.0f});
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        const float border = CssBorder();
        padding_ = {border, border, border, border};
        return msimeui::Container::Measure(availableSize);
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        constexpr float kRadius = 8.0f;
        msimeui::ShadowPass passes[2] = {};
        for (int i = 0; i < p.cardShadowCount; ++i)
            passes[i] = {p.cardShadow[i].sigma, p.cardShadow[i].alpha, 0.0f, p.cardShadow[i].offsetY};
        shadow_.Render(dr.GetRenderTarget(), bounds_, kRadius, passes, static_cast<size_t>(p.cardShadowCount));
        FillRounded(dr, bounds_, kRadius, Over(p.cardBg, p.chromeBg));
        msimeui::Container::Render(dr);
        // The border paints over the rows' top borders at the card edge.
        StrokeRounded(dr, bounds_, kRadius, p.border, 1.0f);
    }

  private:
    msimeui::ShadowCache shadow_;
};

// A block with a 1px top border in --border-color (`.shortcut-list`, `.shortcut-row + .shortcut-row`).
class TopRule : public msimeui::Container
{
  public:
    explicit TopRule(VisualPtr child, bool rule = true) : msimeui::Container(std::move(child)), rule_(rule)
    {
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        padding_ = {0.0f, rule_ ? CssBorder() : 0.0f, 0.0f, 0.0f};
        return msimeui::Container::Measure(availableSize);
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        if (rule_)
            FillRect(dr, {bounds_.x, bounds_.y, bounds_.width, CssBorder()}, CurrentPalette().border);
        msimeui::Container::Render(dr);
    }

  private:
    bool rule_ = true;
};

// `.shortcut-row`: label on the left, keys or an editor on the right, `gap: 24px`,
// `padding: 10px 22px`, `min-height: 56px`. Both sides start at their max-content
// width and shrink in proportion to it when they do not fit (flex-shrink: 1); the
// editor does not shrink (`flex-shrink: 0`).
class ShortcutRow : public msimeui::Panel
{
  public:
    ShortcutRow(VisualPtr left, VisualPtr right, bool rightShrinks)
        : left_(left), right_(right), rightShrinks_(rightShrinks)
    {
        AddChild(left_);
        AddChild(right_);
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        const float inner = std::max(availableSize.width - 44.0f, 0.0f);
        const float leftMax = left_->MeasureInLayout({inner, availableSize.height}).width;
        const float rightMax = right_->MeasureInLayout({inner, availableSize.height}).width;
        float leftWidth = leftMax;
        float rightWidth = rightMax;
        const float overflow = leftMax + rightMax + kGap - inner;
        if (overflow > 0.0f)
        {
            if (rightShrinks_ && leftMax + rightMax > 0.0f)
            {
                leftWidth = leftMax - overflow * leftMax / (leftMax + rightMax);
                rightWidth = rightMax - overflow * rightMax / (leftMax + rightMax);
            }
            else
            {
                leftWidth = std::max(inner - rightMax - kGap, 0.0f);
            }
        }
        leftSize_ = left_->MeasureInLayout({std::max(leftWidth, 0.0f), availableSize.height});
        rightSize_ = right_->MeasureInLayout({std::max(rightWidth, 0.0f), availableSize.height});
        leftSize_.width = std::max(leftWidth, 0.0f);
        rightSize_.width = std::max(rightWidth, 0.0f);
        // min-height: 56px is the border box, which includes the 1px top border the row
        // gets after the first one (TopRule draws it outside this visual).
        const float minHeight = 56.0f - (topBorder_ ? CssBorder() : 0.0f);
        return {availableSize.width, std::max(minHeight, std::max(leftSize_.height, rightSize_.height) + 20.0f)};
    }

    void SetTopBorder(bool topBorder)
    {
        topBorder_ = topBorder;
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
        const float centerY = finalRect.y + finalRect.height * 0.5f;
        left_->ArrangeInLayout(
            {finalRect.x + 22.0f, centerY - leftSize_.height * 0.5f, leftSize_.width, leftSize_.height});
        right_->ArrangeInLayout({finalRect.x + finalRect.width - 22.0f - rightSize_.width,
                                 centerY - rightSize_.height * 0.5f, rightSize_.width, rightSize_.height});
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        left_->Render(dr);
        right_->Render(dr);
    }

  private:
    static constexpr float kGap = 24.0f;
    VisualPtr left_;
    VisualPtr right_;
    bool rightShrinks_ = true;
    bool topBorder_ = false;
    SizeF leftSize_ = {};
    SizeF rightSize_ = {};
};

// A `.shortcut-row` in a list; rows after the first carry the 1px top border.
VisualPtr RuledRow(VisualPtr left, VisualPtr right, bool rightShrinks, bool rule)
{
    auto row = std::make_shared<ShortcutRow>(std::move(left), std::move(right), rightShrinks);
    row->SetTopBorder(rule);
    return std::make_shared<TopRule>(row, rule);
}

// <kbd> in `.shortcut-keys`: 12px/1.25 Segoe UI Variable, padding 4px 8px, 1px border
// with a darker bottom, 5px radius, `box-shadow: 0 1px 0 var(--kbd-shadow)`.
class Kbd : public msimeui::Visual
{
  public:
    explicit Kbd(std::wstring text) : text_(std::move(text))
    {
    }

    SizeF Measure(const SizeF &) override
    {
        const float border = CssBorder();
        return {std::max(28.0f, MeasureTextWidth(text_, Style()) + 16.0f + border * 2.0f),
                15.0f + 8.0f + border * 2.0f};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        const float border = CssBorder();
        const RectF box = bounds_;
        FillRounded(dr, {box.x, box.y + 1.0f, box.width, box.height}, 5.0f, p.kbdShadow);
        FillRounded(dr, box, 5.0f, p.kbdBorderBottom);
        FillRounded(dr, {box.x, box.y, box.width, box.height - border}, 5.0f, p.kbdBorder);
        FillRounded(dr, {box.x + border, box.y + border, box.width - border * 2.0f, box.height - border * 2.0f},
                    5.0f - border, p.kbdBg);
        DrawTextInRect(dr, text_, Style(), box, p.kbdText, true);
    }

  private:
    static TextStyle Style()
    {
        static const std::wstring family = IsFontInstalled(L"Segoe UI Variable")        ? L"Segoe UI Variable"
                                           : IsFontInstalled(L"Segoe UI Variable Text") ? L"Segoe UI Variable Text"
                                                                                        : L"Segoe UI";
        TextStyle style = Font(12.0f, DWRITE_FONT_WEIGHT_NORMAL, 1.25f);
        style.family = family;
        return style;
    }

    std::wstring text_;
};

// `.shortcut-keys`: caps and separators, `gap: 5px`, right-aligned, wrapping. Tokens
// starting with '|' are <i> separators, with '~' <em> ones (3px side margins, muted).
VisualPtr Keys(std::initializer_list<const wchar_t *> tokens)
{
    auto row = std::make_shared<Row>(5.0f);
    row->SetWrap(true, 5.0f);
    row->SetJustify(Row::Justify::End);
    for (const wchar_t *token : tokens)
    {
        if (token[0] == L'|' || token[0] == L'~')
        {
            const bool em = token[0] == L'~';
            auto label = std::make_shared<Label>(token + 1, Font(11.0f), em ? TextRole::Muted : TextRole::Subtle);
            if (em)
                label->SetMargin({3.0f, 0.0f, 3.0f, 0.0f});
            row->Add(label);
        }
        else
        {
            row->Add(std::make_shared<Kbd>(token));
        }
    }
    return row;
}

// A shortcut's name; indexed for search like MakeTitle.
std::shared_ptr<Label> RowLabel(std::wstring text, TextRole role = TextRole::Primary)
{
    auto label = std::make_shared<Label>(text, Font(kFontBody, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true), role);
    IndexSettingTitle(label, std::move(text));
    return label;
}

// `.shortcut-section-heading`: title + description, optional badge, `padding: 18px 22px`.
VisualPtr Heading(std::wstring title, std::wstring description, VisualPtr badge = nullptr)
{
    auto row = std::make_shared<Row>(16.0f);
    row->SetPadding({22.0f, 18.0f, 22.0f, 18.0f});
    row->SetJustify(Row::Justify::SpaceBetween);
    auto text = std::make_shared<Column>(0.0f);
    if (!title.empty())
        text->Add(MakeTitle(title, description));
    if (!description.empty())
    {
        auto desc = MakeDescription(std::move(description));
        if (text->GetBounds().width == 0.0f && title.empty())
            desc->SetMargin({0.0f, 4.0f, 0.0f, 0.0f});
        text->Add(desc);
    }
    row->Add(text, 1.0f);
    if (badge)
        row->Add(badge);
    return row;
}

// `.shortcut-badge`
class Badge : public msimeui::Visual
{
  public:
    explicit Badge(std::wstring text) : text_(std::move(text))
    {
    }

    SizeF Measure(const SizeF &) override
    {
        const float border = CssBorder();
        return {MeasureTextWidth(text_, Font(11.0f)) + 18.0f + border * 2.0f,
                LineHeight(Font(11.0f)) + 6.0f + border * 2.0f};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        FillRounded(dr, bounds_, bounds_.height * 0.5f, p.accentSoft);
        StrokeRounded(dr, bounds_, bounds_.height * 0.5f, p.accentSoftBorder, 1.0f);
        DrawTextInRect(dr, text_, Font(11.0f), bounds_, p.accentStrong, true);
    }

  private:
    std::wstring text_;
};

// `.shortcut-section .content-page-option`: margin-top 8px, padding 0 24px 4px.
VisualPtr Options(const std::vector<VisualPtr> &checks)
{
    auto column = std::make_shared<Column>(0.0f);
    column->SetPadding({24.0f, 0.0f, 24.0f, 4.0f});
    column->SetMargin({0.0f, 8.0f, 0.0f, 0.0f});
    for (size_t i = 0; i < checks.size(); ++i)
    {
        if (i > 0)
            column->Add(std::make_shared<Divider>(Divider::Kind::Option));
        column->Add(checks[i]);
    }
    return column;
}

// `.shortcut-system-guide`: an ordered list of steps in a subtle box.
class SystemGuide : public msimeui::Container
{
  public:
    SystemGuide()
    {
        auto column = std::make_shared<Column>(0.0f);
        auto title = std::make_shared<Label>(L"修改或关闭 Ctrl+Space（系统）",
                                             Font(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1.7f, true));
        title->SetMargin({0.0f, 0.0f, 0.0f, 4.0f});
        IndexSettingTitle(title, L"修改或关闭 Ctrl+Space（系统）");
        column->Add(title);
        column->Add(std::make_shared<Label>(L"请前往 Windows 系统设置修改“输入法 / 非输入法切换”的按键顺序：", Body(),
                                            TextRole::Secondary));
        const wchar_t *steps[] = {L"打开“设置”，进入“时间和语言” → “输入”。", L"选择“高级键盘设置” → “输入语言热键”。",
                                  L"选中“中文（简体）输入法 - 输入法 / 非输入法切换”，点击“更改按键顺序”。",
                                  L"关闭该按键顺序，或将 Ctrl+Space 改为其他不常用组合。"};
        auto list = std::make_shared<Column>(0.0f);
        // ol { margin: 9px 0 8px; padding-left: 22px }, li + li { margin-top: 3px }
        list->SetMargin({0.0f, 9.0f, 0.0f, 8.0f});
        for (size_t i = 0; i < std::size(steps); ++i)
        {
            auto item = std::make_shared<ListItem>(static_cast<int>(i + 1), steps[i]);
            if (i > 0)
                item->SetMargin({0.0f, 3.0f, 0.0f, 0.0f});
            list->Add(item);
        }
        column->Add(list);
        column->Add(std::make_shared<Label>(
            L"不同 Windows 版本的选项名称可能略有差异；修改后如未立即生效，请重新登录或重启电脑。", Body(),
            TextRole::Muted));
        SetChild(column);
        // margin: 16px 22px 20px
        SetMargin({22.0f, 16.0f, 22.0f, 20.0f});
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        // padding: 16px 18px inside the 1px border
        const float border = CssBorder();
        padding_ = {18.0f + border, 16.0f + border, 18.0f + border, 16.0f + border};
        return msimeui::Container::Measure(availableSize);
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        FillRounded(dr, bounds_, 8.0f, p.surfaceSubtle);
        StrokeRounded(dr, bounds_, 8.0f, p.border, 1.0f);
        msimeui::Container::Render(dr);
    }

  private:
    static TextStyle Body()
    {
        return Font(12.0f, DWRITE_FONT_WEIGHT_NORMAL, 1.7f, true);
    }

    // <li> with its "N." marker hanging in the list's 22px left padding.
    class ListItem : public msimeui::Visual
    {
      public:
        ListItem(int number, std::wstring text) : marker_(std::to_wstring(number) + L".")
        {
            text_.Set(std::move(text), Body());
        }

        SizeF Measure(const SizeF &availableSize) override
        {
            const SizeF text = text_.Measure(std::max(availableSize.width - 22.0f, 1.0f));
            return {availableSize.width, text.height};
        }

        void Arrange(const RectF &finalRect) override
        {
            bounds_ = finalRect;
        }

        void Render(msimeui::DeviceResources &dr) override
        {
            const D2D1_COLOR_F color = CurrentPalette().textSecondary;
            const float textX = bounds_.x + 22.0f;
            // The marker ends a space before the text.
            TextStyle marker = Body();
            marker.wrap = false;
            const float markerWidth = MeasureTextWidth(marker_ + L" ", marker);
            TextLayout layout;
            layout.Set(marker_, marker);
            layout.Draw(dr, {textX - markerWidth, bounds_.y}, color, 1000.0f);
            text_.Draw(dr, {textX, bounds_.y}, color, bounds_.width - 22.0f);
        }

      private:
        std::wstring marker_;
        TextLayout text_;
    };
};

// ---------------------------------------------------------------------------------
// Input-state shortcut editors (shortcut-recorder.ts)
// ---------------------------------------------------------------------------------
struct ShortcutAction
{
    std::string key;
    std::wstring label;
    std::string editor;
    std::string defaultBinding;
    std::string binding;
    std::wstring problem;
};

struct ShortcutRule
{
    std::string binding;
    std::wstring label;
};

struct ShortcutKey
{
    std::string code;
    int vk = 0;
    std::wstring label;
};

struct ShortcutMetadata
{
    std::vector<ShortcutAction> actions;
    std::vector<ShortcutRule> reserved;
    std::vector<ShortcutRule> warnings;
    std::vector<ShortcutKey> keys;
    std::string raw;
};

class ShortcutEditor;

struct RecorderState
{
    SettingsModel *model = nullptr;
    bool hasMetadata = false;
    ShortcutMetadata metadata;
    std::vector<ShortcutEditor *> editors;
    ShortcutEditor *active = nullptr;
    bool saving = false;
    UINT_PTR timer = 0;

    const ShortcutAction *Action(const std::string &key) const
    {
        for (const auto &action : metadata.actions)
        {
            if (action.key == key)
                return &action;
        }
        return nullptr;
    }

    std::wstring Format(const std::string &binding) const
    {
        if (binding.empty())
            return L"未绑定";
        std::wstring result;
        size_t start = 0;
        while (start <= binding.size())
        {
            const size_t plus = binding.find('+', start);
            std::string part = binding.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
            std::wstring label;
            for (const auto &key : metadata.keys)
            {
                if (key.code == part)
                {
                    label = key.label;
                    break;
                }
            }
            if (label.empty())
            {
                if (part.rfind("Key", 0) == 0)
                    part = part.substr(3);
                else if (part.rfind("Digit", 0) == 0)
                    part = part.substr(5);
                label = Widen(part);
            }
            if (!result.empty())
                result += L" + ";
            result += label;
            if (plus == std::string::npos)
                break;
            start = plus + 1;
        }
        return result;
    }

    std::wstring Conflict(const ShortcutAction &action, const std::string &binding) const
    {
        if (binding.empty())
            return {};
        for (const auto &rule : metadata.reserved)
        {
            if (rule.binding == binding)
                return rule.label;
        }
        for (const auto &other : metadata.actions)
        {
            if (other.key != action.key && other.binding == binding)
                return other.label;
        }
        return {};
    }

    void EndSaving();
    void RenderAll();
};

RecorderState &Recorder()
{
    static RecorderState state;
    return state;
}

void CALLBACK SaveTimeout(HWND, UINT, UINT_PTR id, DWORD);

// `.shortcut-actions button`: padding 6px 10px, 1px border, 6px radius, --control-bg,
// 12px text inherited from `.shortcut-editor` (`font: inherit`, page font).
class ActionButton : public msimeui::Visual
{
  public:
    explicit ActionButton(std::wstring text) : text_(std::move(text))
    {
    }

    void SetText(std::wstring text)
    {
        if (text == text_)
            return;
        text_ = std::move(text);
        InvalidateMeasure();
        InvalidateVisual();
    }

    void SetDisabled(bool disabled)
    {
        disabled_ = disabled;
    }

    void SetOnClick(std::function<void()> handler)
    {
        onClick_ = std::move(handler);
    }

    SizeF Measure(const SizeF &) override
    {
        const float border = CssBorder();
        return {MeasureTextWidth(text_, Style()) + 20.0f + border * 2.0f, LineHeight(Style()) + 12.0f + border * 2.0f};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        FillRounded(dr, bounds_, 6.0f, p.controlBg);
        StrokeRounded(dr, bounds_, 6.0f, p.border, 1.0f);
        DrawTextInRect(dr, text_, Style(), bounds_, p.text, true);
    }

    bool IsFocusable() const override
    {
        return !disabled_;
    }

    bool OnMouseDown(const POINT &point, WPARAM) override
    {
        pressed_ = !disabled_ && window_ && HitTest(window_->ClientPixelsToDips(point));
        return pressed_;
    }

    bool OnMouseUp(const POINT &point, WPARAM) override
    {
        const bool clicked = pressed_ && window_ && HitTest(window_->ClientPixelsToDips(point));
        pressed_ = false;
        if (clicked && onClick_ && !disabled_)
        {
            // A handler may tear down the visual that owns onClick_ while it runs.
            const auto handler = onClick_;
            handler();
        }
        return true;
    }

    HCURSOR GetCursor() const override
    {
        return LoadCursor(nullptr, disabled_ ? IDC_ARROW : IDC_HAND);
    }

    static TextStyle Style()
    {
        return Font(kFontCaption);
    }

  protected:
    std::wstring text_;
    bool disabled_ = false;
    bool pressed_ = false;
    std::function<void()> onClick_;
};

// The binding button: click to record, then press the chord.
class RecordButton : public ActionButton
{
  public:
    explicit RecordButton(std::wstring text) : ActionButton(std::move(text))
    {
    }

    void SetOnKey(std::function<bool(WPARAM, LPARAM)> handler)
    {
        onKey_ = std::move(handler);
    }

    void SetOnBlur(std::function<void()> handler)
    {
        onBlur_ = std::move(handler);
    }

    bool OnKeyDown(WPARAM key, LPARAM lParam) override
    {
        if (!onKey_)
            return false;
        // The handler may rebuild the editor list and destroy this button.
        const auto handler = onKey_;
        return handler(key, lParam);
    }

    void OnFocusChanged(bool focused) override
    {
        if (!focused && onBlur_)
        {
            const auto handler = onBlur_;
            handler();
        }
    }

  private:
    std::function<bool(WPARAM, LPARAM)> onKey_;
    std::function<void()> onBlur_;
};

// `.shortcut-editor`: the three buttons, the status line and the confirmation buttons.
class ShortcutEditor : public msimeui::Container
{
  public:
    ShortcutEditor(std::string editorId, std::wstring initialBinding) : editorId_(std::move(editorId))
    {
        record_ = std::make_shared<RecordButton>(std::move(initialBinding));
        clear_ = std::make_shared<ActionButton>(L"清空");
        reset_ = std::make_shared<ActionButton>(L"恢复默认");
        confirm_ = std::make_shared<ActionButton>(L"仍然绑定");
        cancel_ = std::make_shared<ActionButton>(L"取消");
        for (ActionButton *button : {static_cast<ActionButton *>(record_.get()), clear_.get(), reset_.get()})
            button->SetDisabled(true);

        auto actions = std::make_shared<Row>(6.0f);
        actions->SetWrap(true, 6.0f);
        actions->SetAlign(Row::Align::Start);
        actions->Add(record_);
        actions->Add(clear_);
        actions->Add(reset_);
        status_ =
            std::make_shared<Label>(L"", Font(kFontCaption, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true), TextRole::Muted);
        statusBox_ = std::make_shared<Hideable>(status_, false);
        auto confirmation = std::make_shared<Row>(6.0f);
        confirmation->SetWrap(true, 6.0f);
        confirmation->SetAlign(Row::Align::Start);
        confirmation->Add(confirm_);
        confirmation->Add(cancel_);
        confirmationBox_ = std::make_shared<Hideable>(confirmation, false);
        auto column = std::make_shared<Column>(0.0f);
        column->Add(actions);
        column->Add(statusBox_);
        column->Add(confirmationBox_);
        actions_ = actions;
        SetChild(column);

        record_->SetOnClick([this]() { OnRecordClick(); });
        record_->SetOnBlur([this]() {
            if (recording_)
                Finish();
        });
        record_->SetOnKey([this](WPARAM key, LPARAM lParam) { return OnKey(key, lParam); });
        confirm_->SetOnClick([this]() {
            if (pending_)
                Save(*pending_, true);
        });
        cancel_->SetOnClick([this]() { Finish(); });
        clear_->SetOnClick([this]() { Save(std::string()); });
        reset_->SetOnClick([this]() {
            if (const ShortcutAction *action = Action())
                Save(action->defaultBinding);
        });
    }

    const std::string &EditorId() const
    {
        return editorId_;
    }

    // max-content: the buttons or the status text, whichever is wider (flex-shrink: 0).
    SizeF Measure(const SizeF &availableSize) override
    {
        const SizeF buttons = actions_->MeasureInLayout({100000.0f, availableSize.height});
        float width = buttons.width;
        if (statusBox_->IsVisible())
            width = std::max(width, MeasureTextWidth(status_->GetText(), Font(kFontCaption)));
        width = std::min(width, availableSize.width);
        const SizeF size = GetChildSize(width, availableSize.height);
        return {width, size.height};
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        msimeui::Container::Render(dr);
    }

    void Finish(const std::wstring &message = {})
    {
        RecorderState &state = Recorder();
        pending_.reset();
        if (state.active == this)
            state.active = nullptr;
        confirmationBox_->SetVisible(false);
        recording_ = false;
        Render();
        SetStatus(message);
    }

    void Render()
    {
        RecorderState &state = Recorder();
        if (const ShortcutAction *action = Action(); action && !recording_)
            record_->SetText(state.Format(action->binding));
        const bool disabled = state.saving || !state.hasMetadata;
        for (ActionButton *button : {static_cast<ActionButton *>(record_.get()), clear_.get(), reset_.get()})
            button->SetDisabled(disabled);
        InvalidateVisual();
    }

  private:
    SizeF GetChildSize(float width, float height)
    {
        return child_ ? child_->MeasureInLayout({width, height}) : SizeF{};
    }

    const ShortcutAction *Action() const
    {
        const RecorderState &state = Recorder();
        for (const auto &action : state.metadata.actions)
        {
            if (action.editor == editorId_)
                return &action;
        }
        return nullptr;
    }

    void SetStatus(const std::wstring &message)
    {
        status_->SetText(message);
        statusBox_->SetVisible(!message.empty());
        InvalidateMeasure();
    }

    void OnRecordClick()
    {
        RecorderState &state = Recorder();
        if (state.saving || !state.hasMetadata)
            return;
        if (recording_)
        {
            Finish();
            return;
        }
        if (state.active && state.active != this)
            state.active->Finish();
        Finish();
        state.active = this;
        recording_ = true;
        record_->SetText(L"请按下快捷键");
        SetStatus(L"Ctrl + 字母、数字、F1–F12、标点、Space，可加 Shift；Esc 取消，Tab 离开。");
    }

    // KeyboardEvent.code for the key, like eventCode(): '' for keys that never bind.
    std::string Code(WPARAM vk, LPARAM lParam) const
    {
        const bool extended = (lParam & (1 << 24)) != 0;
        if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN)
            return "Modifier";
        if (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE)
            return {};
        if (vk == VK_RETURN && extended)
            return {};
        if (vk >= 'A' && vk <= 'Z')
            return std::string("Key") + static_cast<char>(vk);
        if (vk >= '0' && vk <= '9')
            return std::string("Digit") + static_cast<char>(vk);
        if (vk >= VK_F1 && vk <= VK_F12)
            return "F" + std::to_string(vk - VK_F1 + 1);
        for (const auto &key : Recorder().metadata.keys)
        {
            if (key.vk == static_cast<int>(vk))
                return key.code;
        }
        if (vk == VK_TAB)
            return "Tab";
        if (vk == VK_ESCAPE)
            return "Escape";
        return {};
    }

    bool OnKey(WPARAM vk, LPARAM lParam)
    {
        const std::string code = Code(vk, lParam);
        if (pending_ && code == "Escape")
        {
            Finish();
            return true;
        }
        if (!recording_)
            return false;
        if (code == "Tab")
        {
            // Tab leaves the button, which ends the recording.
            Finish();
            return false;
        }
        if (code == "Escape")
        {
            Finish();
            return true;
        }
        const bool repeat = (lParam & (1 << 30)) != 0;
        if (repeat || code == "Modifier")
            return true;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        const bool meta = (GetKeyState(VK_LWIN) & 0x8000) != 0 || (GetKeyState(VK_RWIN) & 0x8000) != 0;
        static const std::regex simple("^(Key[A-Z]|Digit[0-9]|F([1-9]|1[0-2]))$");
        bool named = false;
        for (const auto &key : Recorder().metadata.keys)
            named = named || key.code == code;
        if (meta || !ctrl || alt || code.empty() || (!std::regex_match(code, simple) && !named))
        {
            SetStatus(L"请选择 Ctrl + 字母、数字、F1–F12、标点、Space，可加 Shift。");
            return true;
        }
        Save(std::string("Ctrl+") + (shift ? "Shift+" : "") + code);
        return true;
    }

    void Save(const std::string &binding, bool confirmed = false)
    {
        RecorderState &state = Recorder();
        if (state.saving)
            return;
        const ShortcutAction *action = Action();
        if (!action)
            return;
        if (state.active && state.active != this)
            state.active->Finish();
        const std::wstring owner = state.Conflict(*action, binding);
        if (!owner.empty())
        {
            pending_.reset();
            confirmationBox_->SetVisible(false);
            SetStatus(state.Format(binding) + L" 用于" + owner + L"。");
            return;
        }
        std::wstring warning;
        for (const auto &rule : state.metadata.warnings)
        {
            if (rule.binding == binding)
                warning = rule.label;
        }
        if (!warning.empty() && !confirmed)
        {
            Finish(state.Format(binding) + L" 与常用的“" + warning +
                   L"”快捷键冲突，绑定后会覆盖当前软件的这项操作。仍要绑定吗？");
            pending_ = binding;
            state.active = this;
            confirmationBox_->SetVisible(true);
            return;
        }
        const std::string key = action->key;
        Finish(L"正在保存…");
        state.saving = true;
        // The host echoes a snapshot after every write; without one, give the editors back.
        state.timer = SetTimer(nullptr, 0, 5000, &SaveTimeout);
        state.RenderAll();
        // Not SettingsModel::Update: its local write would echo straight back as if it
        // were the host's snapshot and end the save at once.
        state.model->Post("configUpdate", Json{{"path", "keybindings." + key}, {"value", binding}});
    }

    std::string editorId_;
    std::shared_ptr<RecordButton> record_;
    std::shared_ptr<ActionButton> clear_;
    std::shared_ptr<ActionButton> reset_;
    std::shared_ptr<ActionButton> confirm_;
    std::shared_ptr<ActionButton> cancel_;
    std::shared_ptr<Row> actions_;
    std::shared_ptr<Label> status_;
    std::shared_ptr<Hideable> statusBox_;
    std::shared_ptr<Hideable> confirmationBox_;
    std::optional<std::string> pending_;
    bool recording_ = false;
};

void RecorderState::EndSaving()
{
    saving = false;
    if (timer)
        KillTimer(nullptr, timer);
    timer = 0;
}

void RecorderState::RenderAll()
{
    for (ShortcutEditor *editor : editors)
        editor->Render();
}

void CALLBACK SaveTimeout(HWND, UINT, UINT_PTR id, DWORD)
{
    KillTimer(nullptr, id);
    RecorderState &state = Recorder();
    if (state.timer != id)
        return;
    state.timer = 0;
    state.EndSaving();
    state.RenderAll();
    for (ShortcutEditor *editor : state.editors)
    {
        // finish() in the page runs on the editor that saved; only it shows a status.
        (void)editor;
    }
    if (state.active)
        state.active->Finish(L"保存未完成，请重试。");
}

std::wstring Problem(const ShortcutAction &action)
{
    return L"此快捷键已停用：" + action.problem + L"。请重新绑定。";
}

bool ParseMetadata(const Json &value, ShortcutMetadata &out)
{
    if (!value.is_object())
        return false;
    auto str = [](const Json &object, const char *key) {
        return object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : std::string();
    };
    out = {};
    out.raw = value.dump();
    if (value.contains("actions") && value["actions"].is_array())
    {
        for (const Json &item : value["actions"])
        {
            out.actions.push_back({str(item, "key"), Widen(str(item, "label")), str(item, "editor"),
                                   str(item, "defaultBinding"), str(item, "binding"), Widen(str(item, "problem"))});
        }
    }
    for (const char *list : {"reserved", "warnings"})
    {
        if (!value.contains(list) || !value[list].is_array())
            continue;
        for (const Json &item : value[list])
            (std::string(list) == "reserved" ? out.reserved : out.warnings)
                .push_back({str(item, "binding"), Widen(str(item, "label"))});
    }
    if (value.contains("keys") && value["keys"].is_array())
    {
        for (const Json &item : value["keys"])
        {
            out.keys.push_back({str(item, "code"),
                                item.contains("vk") && item["vk"].is_number() ? item["vk"].get<int>() : 0,
                                Widen(str(item, "label"))});
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------
// 语音输入分区（从语音页挪过来的「录音快捷键」整块 + 两种自定义触发方式与录键框）
// ---------------------------------------------------------------------------------

// 触发方式，顺序与 VoiceInput::HotkeyModeIds() 一致。
struct VoiceHotkeyChoice
{
    const char *id;
    const wchar_t *label;
};
constexpr VoiceHotkeyChoice kVoiceHotkeyChoices[] = {
    {"ralt", L"长按右 Alt，松开结束"},
    {"ctrl_f9", L"按 Ctrl + F9 开始，再按一次结束"},
    {"ctrl_win", L"长按 Ctrl + Win，松开结束"},
    {"rctrl_ralt", L"长按右 Ctrl + 右 Alt，松开结束"},
    {"mouse_middle_toggle", L"单击鼠标中键开始，再单击结束"},
    {"mouse_middle_hold", L"按住鼠标中键，松开结束"},
    {"custom_toggle", L"按一下自定义快捷键开始，再按一下结束"},
    {"custom_hold", L"按住自定义快捷键录音，松开结束"},
};

bool IsCustomVoiceMode(const std::string &mode)
{
    return mode == "custom_toggle" || mode == "custom_hold";
}

bool IsModifierVk(WPARAM vk)
{
    switch (vk)
    {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
        return true;
    default:
        return false;
    }
}

// 语音分区的状态单例（与 RecorderState 同一套做法：页面重建时清零）。
struct VoiceHotkeyState
{
    PageContext *context = nullptr;
    RadioGroup modeGroup;
    std::shared_ptr<Hideable> recorderBox; // 只有自定义方式才显示录键框
    std::shared_ptr<RecordButton> record;
    std::shared_ptr<ActionButton> clear;
    std::shared_ptr<Label> status;
    std::shared_ptr<Hideable> statusBox;
    std::shared_ptr<Label> unsetWarn;
    std::shared_ptr<Hideable> unsetBox;
    std::string mode = "mouse_middle_toggle";
    std::string chord; // 当前 voice_input.hotkey_custom
    std::vector<VoiceHotkeyChord::Reserved> reserved;
    bool recording = false;
    int localWrites = 0;
};

VoiceHotkeyState &VoiceHotkey()
{
    static VoiceHotkeyState state;
    return state;
}

void VoiceHotkeyWrite(const std::string &path, Json value)
{
    VoiceHotkeyState &s = VoiceHotkey();
    ++s.localWrites;
    s.context->model.Update(path, std::move(value));
    --s.localWrites;
}

void VoiceHotkeySetStatus(const std::wstring &message)
{
    VoiceHotkeyState &s = VoiceHotkey();
    s.status->SetText(message);
    s.statusBox->SetVisible(!message.empty());
    s.status->InvalidateMeasure();
}

// 录键框上显示的文字：录制中 / 已设 / 未设。
void VoiceHotkeyRefreshButton()
{
    VoiceHotkeyState &s = VoiceHotkey();
    if (s.recording)
    {
        s.record->SetText(L"请按下快捷键…");
        return;
    }
    const std::wstring label = VoiceHotkeyChord::DisplayLabel(s.chord);
    s.record->SetText(label.empty() ? L"点此录制快捷键" : label);
}

// 自定义方式选中、却还没录快捷键时，明确提示「还没有设置快捷键」。
void VoiceHotkeyRefreshUnset()
{
    VoiceHotkeyState &s = VoiceHotkey();
    const bool show = IsCustomVoiceMode(s.mode) && s.chord.empty() && !s.recording;
    s.unsetBox->SetVisible(show);
}

void VoiceHotkeyFinishRecording(const std::wstring &message = {})
{
    VoiceHotkeyState &s = VoiceHotkey();
    s.recording = false;
    VoiceHotkeyRefreshButton();
    VoiceHotkeySetStatus(message);
    VoiceHotkeyRefreshUnset();
}

void VoiceHotkeySaveChord(const std::string &canonical)
{
    VoiceHotkeyState &s = VoiceHotkey();
    s.chord = canonical;
    VoiceHotkeyWrite("voice_input.hotkey_custom", canonical);
}

bool VoiceHotkeyOnKey(WPARAM vk, LPARAM lparam)
{
    VoiceHotkeyState &s = VoiceHotkey();
    if (!s.recording)
        return false;
    if (vk == VK_TAB)
    {
        // Tab 离开录键框，结束录制（不改已有快捷键）。
        VoiceHotkeyFinishRecording();
        return false;
    }
    if (vk == VK_ESCAPE)
    {
        VoiceHotkeyFinishRecording();
        return true;
    }
    if (IsModifierVk(vk))
        return true; // 还在按修饰键，等主键
    if ((lparam & (1 << 30)) != 0)
        return true; // 自动重复
    unsigned mods = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000)
        mods |= VoiceHotkeyChord::Ctrl;
    if (GetKeyState(VK_MENU) & 0x8000)
        mods |= VoiceHotkeyChord::Alt;
    if (GetKeyState(VK_SHIFT) & 0x8000)
        mods |= VoiceHotkeyChord::Shift;
    if (((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0)
        mods |= VoiceHotkeyChord::Win;
    const std::string code = VoiceHotkeyChord::CodeOf(static_cast<unsigned>(vk));
    if (code.empty())
    {
        VoiceHotkeySetStatus(L"这个键不能作为快捷键，换一个试试。");
        return true;
    }
    const std::optional<VoiceHotkeyChord::Chord> chord = VoiceHotkeyChord::FromCode(code, mods);
    if (!chord)
    {
        VoiceHotkeySetStatus(L"这个键不能作为快捷键，换一个试试。");
        return true;
    }
    const std::string canonical = VoiceHotkeyChord::Format(*chord);
    const VoiceHotkeyChord::Validation validation = VoiceHotkeyChord::Validate(canonical, s.reserved);
    if (!validation.ok)
    {
        // 继续处于录制状态，让用户直接再按一个别的组合。
        VoiceHotkeySetStatus(validation.reason);
        return true;
    }
    VoiceHotkeySaveChord(canonical);
    VoiceHotkeyFinishRecording(L"已设为 " + VoiceHotkeyChord::DisplayLabel(canonical) + L"。");
    return true;
}

void VoiceHotkeyStartRecording()
{
    VoiceHotkeyState &s = VoiceHotkey();
    if (s.recording)
    {
        VoiceHotkeyFinishRecording();
        return;
    }
    s.recording = true;
    VoiceHotkeyRefreshButton();
    VoiceHotkeySetStatus(L"按下要用的组合键：Ctrl / Alt / Shift / Win 加一个键，或单独的 F1–F24；Esc 取消，Tab 离开。");
    VoiceHotkeyRefreshUnset();
}

// 规范化并加进冲突名单（空串 / 不能解析的跳过）。
void AddCanonicalChord(std::vector<VoiceHotkeyChord::Reserved> &reserved, const std::string &binding,
                       const std::wstring &label)
{
    if (const std::optional<VoiceHotkeyChord::Chord> chord = VoiceHotkeyChord::Parse(binding); chord && !chord->empty())
        reserved.push_back({VoiceHotkeyChord::Format(*chord), label});
}

// 输入法自己已占用的快捷键（输入状态切换里用户可改的那几条 + 语音预设 + 固定的全局快捷键），语音自定义
// 快捷键和会议纪要快捷键两处录键都拿它当冲突基线。
void CollectImeReserved(const SettingsModel &model, std::vector<VoiceHotkeyChord::Reserved> &reserved)
{
    const auto addCode = [&reserved](const char *code, unsigned mods, const wchar_t *label) {
        if (const std::optional<VoiceHotkeyChord::Chord> chord = VoiceHotkeyChord::FromCode(code, mods))
            reserved.push_back({VoiceHotkeyChord::Format(*chord), label});
    };
    if (const Json *value = model.Find("keybindings.input_state_shortcuts"); value)
    {
        ShortcutMetadata metadata;
        if (ParseMetadata(*value, metadata))
        {
            for (const ShortcutRule &rule : metadata.reserved)
                AddCanonicalChord(reserved, rule.binding, rule.label.empty() ? L"系统快捷键" : rule.label);
            for (const ShortcutAction &action : metadata.actions)
                AddCanonicalChord(reserved, action.binding, action.label.empty() ? L"输入法快捷键" : action.label);
        }
    }
    using namespace VoiceHotkeyChord;
    addCode("F9", Ctrl, L"语音录音（预设）");
    addCode("KeyE", Ctrl | Shift, L"切换英文候选模式");
    addCode("KeyF", Ctrl | Shift, L"简繁切换");
    addCode("Period", Ctrl, L"中英文标点切换");
    addCode("KeyK", Ctrl | Shift | Win, L"打开屏幕键盘");
    addCode("KeyC", Ctrl | Shift | Alt, L"清除引擎缓存");
    addCode("KeyR", Ctrl | Shift | Alt, L"重启输入法服务");
    addCode("KeyT", Ctrl | Shift | Alt, L"退出输入法服务");
    for (char digit = '1'; digit <= '8'; ++digit)
    {
        const std::string code = std::string("Digit") + digit;
        addCode(code.c_str(), Ctrl | Shift | Alt, L"删除候选项");
    }
}

// 按当前快照刷新：单选值、录键框是否显示、已录的快捷键、冲突名单。
void VoiceHotkeySync()
{
    VoiceHotkeyState &s = VoiceHotkey();
    if (s.localWrites > 0)
        return;
    const SettingsModel &model = s.context->model;
    s.mode = model.GetString("voice_input.hotkey_mode", "mouse_middle_toggle");
    s.chord = model.GetString("voice_input.hotkey_custom");
    s.modeGroup.SetValue(s.mode);
    s.recorderBox->SetVisible(IsCustomVoiceMode(s.mode));
    if (!s.recording)
        VoiceHotkeyRefreshButton();

    // 冲突名单：输入法已占用的快捷键 + 会议纪要快捷键（语音自定义不能和纪要撞）。
    s.reserved.clear();
    CollectImeReserved(model, s.reserved);
    AddCanonicalChord(s.reserved, model.GetString("meeting_minutes.hotkey"), L"会议纪要");
    VoiceHotkeyRefreshUnset();
}

VisualPtr BuildVoiceHotkeySection(PageContext &context)
{
    VoiceHotkeyState &state = VoiceHotkey();
    state = VoiceHotkeyState{};
    state.context = &context;

    auto column = std::make_shared<Column>(0.0f);
    column->Add(Heading(L"语音输入", L"录音触发方式、空格锁定、自定义快捷键", std::make_shared<Badge>(L"语音")));

    // 单选触发方式。
    auto options = std::make_shared<Column>(0.0f);
    options->SetPadding({24.0f, 0.0f, 24.0f, 4.0f});
    options->SetMargin({0.0f, 2.0f, 0.0f, 0.0f});
    for (size_t i = 0; i < std::size(kVoiceHotkeyChoices); ++i)
    {
        if (i > 0)
            options->Add(std::make_shared<Divider>(Divider::Kind::Option));
        auto option = state.modeGroup.Add(kVoiceHotkeyChoices[i].label, kVoiceHotkeyChoices[i].id);
        option->SetInnerPadding({0.0f, 6.0f, 0.0f, 6.0f});
        IndexSettingTitle(std::make_shared<Label>(kVoiceHotkeyChoices[i].label, Font(kFontBody)),
                          kVoiceHotkeyChoices[i].label);
        options->Add(option);
    }
    state.modeGroup.SetValue("mouse_middle_toggle");
    state.modeGroup.SetOnChanged([&context](const std::string &value) {
        VoiceHotkeyState &s = VoiceHotkey();
        s.mode = value;
        VoiceHotkeyWrite("voice_input.hotkey_mode", value);
        s.recorderBox->SetVisible(IsCustomVoiceMode(value));
        if (s.recording)
            VoiceHotkeyFinishRecording();
        VoiceHotkeyRefreshUnset();
    });
    column->Add(options);

    // 录键框（只在自定义方式下显示）。
    state.record = std::make_shared<RecordButton>(L"点此录制快捷键");
    state.record->SetOnClick([]() { VoiceHotkeyStartRecording(); });
    state.record->SetOnKey([](WPARAM key, LPARAM lParam) { return VoiceHotkeyOnKey(key, lParam); });
    state.record->SetOnBlur([]() {
        if (VoiceHotkey().recording)
            VoiceHotkeyFinishRecording();
    });
    state.clear = std::make_shared<ActionButton>(L"清空");
    state.clear->SetOnClick([]() {
        VoiceHotkeySaveChord("");
        VoiceHotkeyFinishRecording();
    });
    auto recorderButtons = std::make_shared<Row>(6.0f);
    recorderButtons->SetWrap(true, 6.0f);
    recorderButtons->SetAlign(Row::Align::Start);
    recorderButtons->Add(state.record);
    recorderButtons->Add(state.clear);
    state.status =
        std::make_shared<Label>(L"", Font(kFontCaption, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true), TextRole::Muted);
    state.statusBox = std::make_shared<Hideable>(state.status, false);
    state.statusBox->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
    state.unsetWarn =
        std::make_shared<Label>(L"还没有设置快捷键：请点上面的「录制」录入一个，否则这种方式不会生效。",
                                Font(kFontCaption, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true), TextRole::Danger);
    state.unsetBox = std::make_shared<Hideable>(state.unsetWarn, false);
    state.unsetBox->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
    auto recorder = std::make_shared<Column>(0.0f);
    recorder->SetPadding({24.0f, 10.0f, 24.0f, 0.0f});
    recorder->Add(std::make_shared<Label>(L"自定义快捷键", Font(kFontCaption, DWRITE_FONT_WEIGHT_SEMI_BOLD),
                                          TextRole::Secondary));
    auto recorderHint =
        MakeDescription(L"至少一个修饰键（Ctrl / Alt / Shift / Win）加一个主键，或者单独的功能键 F1–F24；"
                        L"不能用单独的字母、数字、空格、回车、退格、Tab、Esc，也不能和输入法已有的快捷键冲突。");
    recorderHint->SetMargin({0.0f, 2.0f, 0.0f, 8.0f});
    recorder->Add(recorderHint);
    recorder->Add(recorderButtons);
    recorder->Add(state.statusBox);
    recorder->Add(state.unsetBox);
    state.recorderBox = std::make_shared<Hideable>(recorder, false);
    column->Add(state.recorderBox);

    // 空格锁定 + Esc 说明。
    auto divider = std::make_shared<Divider>(Divider::Kind::Option);
    divider->SetMargin({0.0f, 8.0f, 0.0f, 4.0f});
    column->Add(divider);
    auto lockRow = std::make_shared<Column>(0.0f);
    lockRow->SetPadding({24.0f, 0.0f, 24.0f, 4.0f});
    lockRow->Add(BindCheck(context, L"录音时按空格锁定", "voice_input.hotkey_hold_space_lock"));
    column->Add(lockRow);
    auto lockNote = MakeDescription(L"只对「长按」「按住」类方式有效（含自定义的按住方式）："
                                    L"锁定后松手不会停止，再按一次快捷键才结束。");
    lockNote->SetMargin({24.0f, -2.0f, 24.0f, 0.0f});
    column->Add(lockNote);
    auto escapeNote = MakeDescription(L"录音中按 Esc 取消本次录音。");
    escapeNote->SetMargin({24.0f, 8.0f, 24.0f, 2.0f});
    column->Add(escapeNote);

    context.OnConfig([]() { VoiceHotkeySync(); });
    return std::make_shared<FlatSection>(column);
}

// ---------------------------------------------------------------------------------
// 会议纪要分区：一项「开始 / 结束会议纪要」，录键框复用语音那套；可清除，默认未设置。
// ---------------------------------------------------------------------------------
struct MeetingHotkeyState
{
    PageContext *context = nullptr;
    std::shared_ptr<RecordButton> record;
    std::shared_ptr<ActionButton> clear;
    std::shared_ptr<Label> status;
    std::shared_ptr<Hideable> statusBox;
    std::string chord; // 当前 meeting_minutes.hotkey
    std::vector<VoiceHotkeyChord::Reserved> reserved;
    bool recording = false;
    int localWrites = 0;
};

MeetingHotkeyState &MeetingHotkey()
{
    static MeetingHotkeyState state;
    return state;
}

void MeetingHotkeyWrite(const std::string &path, Json value)
{
    MeetingHotkeyState &s = MeetingHotkey();
    ++s.localWrites;
    s.context->model.Update(path, std::move(value));
    --s.localWrites;
}

void MeetingHotkeySetStatus(const std::wstring &message)
{
    MeetingHotkeyState &s = MeetingHotkey();
    s.status->SetText(message);
    s.statusBox->SetVisible(!message.empty());
    s.status->InvalidateMeasure();
}

void MeetingHotkeyRefreshButton()
{
    MeetingHotkeyState &s = MeetingHotkey();
    if (s.recording)
    {
        s.record->SetText(L"请按下快捷键…");
        return;
    }
    const std::wstring label = VoiceHotkeyChord::DisplayLabel(s.chord);
    s.record->SetText(label.empty() ? L"点此录制快捷键" : label);
}

void MeetingHotkeyFinishRecording(const std::wstring &message = {})
{
    MeetingHotkeyState &s = MeetingHotkey();
    s.recording = false;
    MeetingHotkeyRefreshButton();
    MeetingHotkeySetStatus(message);
}

void MeetingHotkeySaveChord(const std::string &canonical)
{
    MeetingHotkeyState &s = MeetingHotkey();
    s.chord = canonical;
    MeetingHotkeyWrite("meeting_minutes.hotkey", canonical);
}

bool MeetingHotkeyOnKey(WPARAM vk, LPARAM lparam)
{
    MeetingHotkeyState &s = MeetingHotkey();
    if (!s.recording)
        return false;
    if (vk == VK_TAB)
    {
        MeetingHotkeyFinishRecording();
        return false;
    }
    if (vk == VK_ESCAPE)
    {
        MeetingHotkeyFinishRecording();
        return true;
    }
    if (IsModifierVk(vk))
        return true;
    if ((lparam & (1 << 30)) != 0)
        return true;
    unsigned mods = 0;
    if (GetKeyState(VK_CONTROL) & 0x8000)
        mods |= VoiceHotkeyChord::Ctrl;
    if (GetKeyState(VK_MENU) & 0x8000)
        mods |= VoiceHotkeyChord::Alt;
    if (GetKeyState(VK_SHIFT) & 0x8000)
        mods |= VoiceHotkeyChord::Shift;
    if (((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0)
        mods |= VoiceHotkeyChord::Win;
    const std::string code = VoiceHotkeyChord::CodeOf(static_cast<unsigned>(vk));
    if (code.empty())
    {
        MeetingHotkeySetStatus(L"这个键不能作为快捷键，换一个试试。");
        return true;
    }
    const std::optional<VoiceHotkeyChord::Chord> chord = VoiceHotkeyChord::FromCode(code, mods);
    if (!chord)
    {
        MeetingHotkeySetStatus(L"这个键不能作为快捷键，换一个试试。");
        return true;
    }
    const std::string canonical = VoiceHotkeyChord::Format(*chord);
    const VoiceHotkeyChord::Validation validation = VoiceHotkeyChord::Validate(canonical, s.reserved);
    if (!validation.ok)
    {
        MeetingHotkeySetStatus(validation.reason);
        return true;
    }
    MeetingHotkeySaveChord(canonical);
    MeetingHotkeyFinishRecording(L"已设为 " + VoiceHotkeyChord::DisplayLabel(canonical) + L"。");
    return true;
}

void MeetingHotkeyStartRecording()
{
    MeetingHotkeyState &s = MeetingHotkey();
    if (s.recording)
    {
        MeetingHotkeyFinishRecording();
        return;
    }
    s.recording = true;
    MeetingHotkeyRefreshButton();
    MeetingHotkeySetStatus(
        L"按下要用的组合键：Ctrl / Alt / Shift / Win 加一个键，或者单独的 F1–F24；Esc 取消，Tab 离开。");
}

void MeetingHotkeySync()
{
    MeetingHotkeyState &s = MeetingHotkey();
    if (s.localWrites > 0)
        return;
    const SettingsModel &model = s.context->model;
    s.chord = model.GetString("meeting_minutes.hotkey");
    if (!s.recording)
        MeetingHotkeyRefreshButton();
    // 冲突名单：输入法已占用的快捷键 + 语音自定义快捷键（纪要不能和语音撞）。
    s.reserved.clear();
    CollectImeReserved(model, s.reserved);
    AddCanonicalChord(s.reserved, model.GetString("voice_input.hotkey_custom"), L"语音录音（自定义）");
}

VisualPtr BuildMeetingHotkeySection(PageContext &context)
{
    MeetingHotkeyState &state = MeetingHotkey();
    state = MeetingHotkeyState{};
    state.context = &context;

    auto column = std::make_shared<Column>(0.0f);
    column->Add(Heading(L"会议纪要", L"开始 / 结束会议纪要的快捷键", std::make_shared<Badge>(L"纪要")));

    auto recorder = std::make_shared<Column>(0.0f);
    recorder->SetPadding({24.0f, 2.0f, 24.0f, 4.0f});
    auto label = std::make_shared<Label>(L"开始 / 结束会议纪要", Font(kFontBody));
    IndexSettingTitle(label, L"开始 / 结束会议纪要", L"会议纪要快捷键");
    recorder->Add(label);
    auto hint = MakeDescription(L"按一次开始，再按一次结束。用 Ctrl / Alt / Shift / Win 里的一个或多个加一个主键，"
                                L"或者单独的功能键 F1–F24；不能和语音输入或输入法已有的快捷键冲突。");
    hint->SetMargin({0.0f, 2.0f, 0.0f, 8.0f});
    recorder->Add(hint);

    state.record = std::make_shared<RecordButton>(L"点此录制快捷键");
    state.record->SetOnClick([]() { MeetingHotkeyStartRecording(); });
    state.record->SetOnKey([](WPARAM key, LPARAM lParam) { return MeetingHotkeyOnKey(key, lParam); });
    state.record->SetOnBlur([]() {
        if (MeetingHotkey().recording)
            MeetingHotkeyFinishRecording();
    });
    state.clear = std::make_shared<ActionButton>(L"清空");
    state.clear->SetOnClick([]() {
        MeetingHotkeySaveChord("");
        MeetingHotkeyFinishRecording();
    });
    auto buttons = std::make_shared<Row>(6.0f);
    buttons->SetWrap(true, 6.0f);
    buttons->SetAlign(Row::Align::Start);
    buttons->Add(state.record);
    buttons->Add(state.clear);
    recorder->Add(buttons);
    state.status =
        std::make_shared<Label>(L"", Font(kFontCaption, DWRITE_FONT_WEIGHT_NORMAL, 0.0f, true), TextRole::Muted);
    state.statusBox = std::make_shared<Hideable>(state.status, false);
    state.statusBox->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
    recorder->Add(state.statusBox);
    column->Add(recorder);

    context.OnConfig([]() { MeetingHotkeySync(); });
    return std::make_shared<FlatSection>(column);
}
} // namespace

VisualPtr BuildShortcutPage(PageContext &context)
{
    PageBuilder page(L"快捷键");
    SettingsModel *model = &context.model;

    // .shortcut-intro: 13px / 1.6, muted, margin -4px 8px 18px
    auto intro = std::make_shared<Label>(L"各快捷键的生效范围见下方说明。",
                                         Font(13.0f, DWRITE_FONT_WEIGHT_NORMAL, 1.6f, true), TextRole::Muted);
    page.AddRaw(intro, 18.0f);
    intro->SetMargin({8.0f, -4.0f, 8.0f, 18.0f});

    // 简繁切换
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"简繁切换", L"仅在中文输入状态生效，切换时保留正在输入的内容"));
        column->Add(
            Options({BindCheck(context, L"Ctrl + Shift + F", "keybindings.toggle_character_set_ctrl_shift_f")}));
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);
    }

    // 中英文切换
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"中英文切换", L"勾选启用对应快捷键；Ctrl+Space 由 Windows 系统管理，此处不控制"));
        column->Add(Options({BindCheck(context, L"Shift", "keybindings.switch_language_shift"),
                             BindCheck(context, L"Ctrl", "keybindings.switch_language_ctrl"),
                             BindCheck(context, L"Ctrl + Alt + Space", "keybindings.switch_language_ctrl_alt_space")}));
        auto guide = std::make_shared<TopRule>(std::make_shared<SystemGuide>());
        guide->SetMargin({0.0f, 12.0f, 0.0f, 0.0f});
        column->Add(guide);
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);
    }

    // 输入状态切换
    {
        RecorderState &state = Recorder();
        state = RecorderState{};
        state.model = model;
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"输入状态切换",
                            L"支持 Ctrl 或 Ctrl+Shift 组合。英文候选模式仅在中文输入状态生效，再按一次回到拼音输入"));
        auto list = std::make_shared<Column>(0.0f);
        const std::pair<const char *, const wchar_t *> rows[] = {{"englishCandidatesHotkey", L"切换英文候选模式"},
                                                                 {"fullWidthHotkey", L"全角 / 半角切换"},
                                                                 {"punctuationHotkey", L"中文 / 英文标点切换"}};
        const wchar_t *defaults[] = {L"Ctrl + Shift + E", L"Ctrl + Shift + Space", L"Ctrl + ."};
        for (size_t i = 0; i < std::size(rows); ++i)
        {
            auto editor = std::make_shared<ShortcutEditor>(rows[i].first, defaults[i]);
            state.editors.push_back(editor.get());
            list->Add(RuledRow(RowLabel(rows[i].second), editor, false, i > 0));
        }
        column->Add(std::make_shared<TopRule>(list));
        column->Add(MakeDescription(L"全半角和标点快捷键在中英文状态下均生效。绑定后会占用当前软件的同名快捷键；"
                                    L"标点模式锁定时，仍接收标点快捷键，标点模式保持锁定。"));
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);

        // applyInputStateShortcuts()
        context.OnConfig([model]() {
            RecorderState &state = Recorder();
            const Json *value = model->Find("keybindings.input_state_shortcuts");
            ShortcutMetadata metadata;
            if (!value || !ParseMetadata(*value, metadata))
                return;
            const bool changed = !state.hasMetadata || state.metadata.raw != metadata.raw;
            state.metadata = std::move(metadata);
            state.hasMetadata = true;
            state.EndSaving();
            if (changed && state.active)
                state.active->Finish();
            for (ShortcutEditor *editor : state.editors)
            {
                const ShortcutAction *action = nullptr;
                for (const auto &item : state.metadata.actions)
                {
                    if (item.editor == editor->EditorId())
                        action = &item;
                }
                if (!action)
                    continue;
                if (!action->problem.empty())
                    editor->Finish(Problem(*action));
                else if (changed || !state.active)
                    editor->Finish();
                else
                    editor->Render();
            }
        });
    }

    // 语音输入（从语音页挪过来的录音快捷键整块 + 自定义快捷键）
    page.AddRaw(BuildVoiceHotkeySection(context), 18.0f);

    // 会议纪要（开始 / 结束快捷键）
    page.AddRaw(BuildMeetingHotkeySection(context), 18.0f);

    // 提交
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"提交", L"双拼方案下，Enter 提交原始输入，Shift + Enter 提交转换后的全拼。"
                                     L"敲大写字母时 Shift 常常没松开就按了回车，容易误触，可在此关闭"));
        column->Add(
            Options({BindCheck(context, L"Shift + Enter 提交转换后的全拼", "keybindings.commit_pinyin_shift_enter")}));
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);
    }

    // 翻页方式
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"翻页方式", L"勾选启用对应的候选翻页键。左 / 右只在候选窗为横排时生效：光标在拼音末尾时"
                                         L"右键移动高亮，左键回到第一个候选后再按才移动光标。滚轮翻页依赖系统设置"
                                         L"「当我悬停在非活动窗口上方时滚动它们」，该项关闭时滚轮不会到达候选窗口"));
        column->Add(Options(
            {BindCheck(context, L"- / =", "general.paging_minus_equal"),
             BindCheck(context, L", / .", "general.paging_comma_period"),
             BindCheck(context, L"[ / ]", "general.paging_brackets"),
             BindCheck(context, L"Shift+Tab / Tab", "general.paging_tab"),
             BindCheck(context, L"PageUp / PageDown", "general.paging_page_up_down"),
             BindCheck(context, L"上 / 下（移动候选项）", "general.candidate_arrow_navigation"),
             BindCheck(context, L"左 / 右（横排时移动候选项）", "general.candidate_horizontal_arrow_navigation"),
             BindCheck(context, L"鼠标滚轮", "general.paging_mouse_wheel")}));
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);
    }

    // 候选操作
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"候选操作", L"输入和选取候选词时使用"));
        auto list = std::make_shared<Column>(0.0f);
        struct Entry
        {
            const wchar_t *label;
            VisualPtr keys;
        };
        const std::vector<Entry> entries = {
            {L"选择候选（小键盘数字同样可用）", Keys({L"Space", L"~或", L"1", L"|–", L"9"})},
            {L"向前 / 向后翻页", Keys({L"-", L"|/", L"="})},
            {L"向前 / 向后翻页", Keys({L",", L"|/", L"."})},
            {L"向前 / 向后翻页", Keys({L"Shift", L"|+", L"Tab", L"|/", L"Tab"})},
            {L"向前 / 向后翻页", Keys({L"Page Up", L"|/", L"Page Down"})},
            {L"移动候选项", Keys({L"↑", L"|/", L"↓"})},
            {L"编辑输入串", Keys({L"←", L"|/", L"→", L"~、", L"Backspace"})},
            {L"按音节删除 / 按音节移动光标",
             Keys({L"Ctrl", L"|+", L"Backspace", L"~、", L"Ctrl", L"|+", L"←", L"|/", L"→"})},
            {L"删除光标后的字母", Keys({L"Delete"})},
            {L"手动分隔拼音（如 xi'an）", Keys({L"'"})},
            {L"以词定字：上屏高亮候选的首字 / 末字（可在“输入”中改为 - / =）", Keys({L"[", L"|/", L"]"})},
            {L"提交原始输入 / 取消输入", Keys({L"Enter", L"|/", L"Esc"})},
            {L"提交拼音（双拼方案下提交转换后的全拼，可在上方关闭）", Keys({L"Shift", L"|+", L"Enter"})},
        };
        for (size_t i = 0; i < entries.size(); ++i)
            list->Add(RuledRow(RowLabel(entries[i].label), entries[i].keys, true, i > 0));
        column->Add(std::make_shared<TopRule>(list));
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);
    }

    // 全局快捷键
    {
        auto column = std::make_shared<Column>(0.0f);
        column->Add(Heading(L"全局快捷键", L"程序运行时全局生效；重启、退出和清缓存主要用于维护与调试",
                            std::make_shared<Badge>(L"高级")));
        auto list = std::make_shared<Column>(0.0f);
        struct Entry
        {
            const wchar_t *label;
            VisualPtr keys;
            bool danger;
        };
        const std::vector<Entry> entries = {
            {L"打开屏幕键盘", Keys({L"Ctrl", L"|+", L"Shift", L"|+", L"Win", L"|+", L"K"}), false},
            {L"删除当前候选窗口中的第 1–8 项", Keys({L"Ctrl", L"|+", L"Shift", L"|+", L"Alt", L"|+", L"1–8"}), false},
            {L"清除输入法引擎缓存", Keys({L"Ctrl", L"|+", L"Shift", L"|+", L"Alt", L"|+", L"C"}), false},
            {L"重启输入法服务", Keys({L"Ctrl", L"|+", L"Shift", L"|+", L"Alt", L"|+", L"R"}), false},
            {L"立即退出输入法服务", Keys({L"Ctrl", L"|+", L"Shift", L"|+", L"Alt", L"|+", L"T"}), true},
        };
        for (size_t i = 0; i < entries.size(); ++i)
            list->Add(RuledRow(RowLabel(entries[i].label, entries[i].danger ? TextRole::Danger : TextRole::Primary),
                               entries[i].keys, true, i > 0));
        column->Add(std::make_shared<TopRule>(list));
        page.AddRaw(std::make_shared<FlatSection>(column), 18.0f);
    }

    VisualPtr content = page.Build();
    // .shortcut-settings { padding-bottom: 24px }
    content->SetPadding({12.0f, 14.0f, 12.0f, 24.0f});
    return content;
}
} // namespace native_settings
