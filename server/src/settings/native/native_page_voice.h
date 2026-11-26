#pragma once

#include "settings/native/native_settings_pages.h"

#include <functional>
#include <string>
#include <vector>

// 语音输入页（native_page_voice.cpp）里随「页面此刻是不是显示着」变化的行为。
// 窗口用默认值；测试没有可见的窗口，靠这里把判断换掉、把间隔调短。
namespace native_settings
{
struct VoicePageOptions
{
    // 页面此刻是否在屏幕上。为空时用默认判断：设置窗口可见、没有最小化，而且当前显示的就是这一页。
    std::function<bool()> onScreen;
    // 页面在屏幕上时，每隔这么久向宿主要一次本地模型的磁盘状态。
    unsigned statusPollMs = 2000;
    // 模型行「?」图标的悬停延时。
    unsigned tipHoverDelayMs = 300;
};

VisualPtr BuildVoicePage(PageContext &context, VoicePageOptions options);

// 纠正词列表：每行「识别成 → 改为」加一个删除按钮。一张表最多 5000 条，所以只画看得见的行，不给每行
// 建控件；超过六行时在列表内部滚动，滚到头再把滚轮让给页面。
class VoiceCorrectionList : public msimeui::Visual
{
  public:
    struct Entry
    {
        std::wstring from;
        std::wstring to;
    };

    static constexpr float kRow = 34.0f;
    static constexpr float kVisibleRows = 6.0f;
    static constexpr float kDeleteWidth = 48.0f;

    void SetEntries(std::vector<Entry> entries);
    const std::vector<Entry> &Entries() const;
    void SetOnDelete(std::function<void(const Entry &entry)> handler);
    // 第 i 行与它的删除按钮在窗口里的位置（滚出可见范围的行也给出，调用方自己判断）。
    RectF RowRect(size_t i) const;
    RectF DeleteRect(size_t i) const;
    float GetScrollOffset() const;

    SizeF Measure(const SizeF &availableSize) override;
    void Arrange(const RectF &finalRect) override;
    void Render(msimeui::DeviceResources &dr) override;
    bool OnMouseMove(const POINT &point, WPARAM keyState) override;
    void OnMouseLeave() override;
    bool OnMouseDown(const POINT &point, WPARAM keyState) override;
    bool OnMouseUp(const POINT &point, WPARAM keyState) override;
    bool OnMouseWheel(const POINT &point, short delta, WPARAM keyState) override;
    HCURSOR GetCursor() const override;

  private:
    size_t HitRow(const PointF &point) const;
    void LayoutScrollbar();

    std::vector<Entry> entries_;
    size_t hovered_ = static_cast<size_t>(-1);
    size_t pressed_ = static_cast<size_t>(-1);
    bool deleteHot_ = false;
    CompactMenuScrollbar scrollbar_;
    std::function<void(const Entry &entry)> onDelete_;
};
} // namespace native_settings
