#include "window/candidate_view_model.h"
#include "tests/includes/test_framework.h"

TEST_CASE(candidate_view_escapes_text_without_turning_it_into_markup)
{
    CandidateViewItem item;
    item.text = "<&,\"";
    item.annotation = " <AB>";
    item.badge = " pin";
    item.fixed_position = true;
    REQUIRE_EQ(CandidateViewHtml(item),
               std::string("<span style=\"color:#379AD3\">&lt;&amp;,&quot; &lt;AB&gt; pin</span>"));
    REQUIRE_EQ(item.text, std::string("<&,\""));
}

TEST_CASE(candidate_view_keeps_commas_and_private_use_characters)
{
    CandidateViewItem item;
    item.text = "a,\xEF\x80\x80";
    item.annotation = "b,\xEF\x80\x80";
    REQUIRE_EQ(CandidateViewHtml(item), std::string("a,\xEF\x80\x80"
                                                    "b,\xEF\x80\x80"));
}

// 候选的可见内容只有正文、注解和徽标三段：任何一段变了，页签名和帧签名都要跟着变，候选窗才会重画。
TEST_CASE(candidate_view_signatures_follow_every_visible_field)
{
    CandidateViewItem item;
    item.text = "笑";
    const CandidateFramePageState page{2, 1, true, true};
    const auto base_signature = CandidatePageSignature({item});
    const auto base_frame = CandidateFrameSignature(L"xiao", {item}, 10, 20, page);

    CandidateViewItem annotated = item;
    annotated.annotation = " (xX)";
    REQUIRE(CandidatePageSignature({annotated}) != base_signature);
    REQUIRE(CandidateFrameSignature(L"xiao", {annotated}, 10, 20, page) != base_frame);

    CandidateViewItem badged = item;
    badged.badge = AiSuggestionBadge("robot");
    REQUIRE(CandidatePageSignature({badged}) != base_signature);
    REQUIRE(CandidateFrameSignature(L"xiao", {badged}, 10, 20, page) != base_frame);

    REQUIRE_EQ(CandidatePageSignature({item}), base_signature);
    REQUIRE_EQ(CandidateFrameSignature(L"xiao", {item}, 10, 20, page), base_frame);
}

TEST_CASE(candidate_page_signature_distinguishes_comma_split_between_items)
{
    CandidateViewItem ab, c, a, bc;
    ab.text = "a,b";
    c.text = "c";
    a.text = "a";
    bc.text = "b,c";
    REQUIRE(CandidatePageSignature({ab, c}) != CandidatePageSignature({a, bc}));
    REQUIRE_EQ(CandidatePageSignature({ab, c}), CandidatePageSignature({ab, c}));
}

TEST_CASE(candidate_frame_signature_includes_page_state)
{
    CandidateViewItem item;
    item.text = "candidate";
    const std::vector<CandidateViewItem> views{item};
    const CandidateFramePageState page{0, 1, false, true};
    const std::wstring original = CandidateFrameSignature(L"preedit", views, 10, 20, page);

    REQUIRE_EQ(original, CandidateFrameSignature(L"preedit", views, 10, 20, page));
    CandidateFramePageState changed = page;
    changed.page_index = 2;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
    changed = page;
    changed.has_previous_page = true;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
    changed = page;
    changed.has_next_page = false;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
}

TEST_CASE(candidate_frame_signature_keeps_preedit_selection_and_caret)
{
    CandidateViewItem first, second;
    first.text = "first";
    second.text = "second";
    const std::vector<CandidateViewItem> views{first, second};
    const CandidateFramePageState page{0, 1, false, true};
    const std::wstring original = CandidateFrameSignature(L"preedit", views, 10, 20, page);

    CandidateFramePageState changed = page;
    changed.selected_index = 1;
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 20, changed));
    REQUIRE(original != CandidateFrameSignature(L"edited", views, 10, 20, page));
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 11, 20, page));
    REQUIRE(original != CandidateFrameSignature(L"preedit", views, 10, 21, page));
}

TEST_CASE(candidate_frame_signature_keeps_length_prefixed_candidate_identity)
{
    CandidateViewItem ab, c, a, bc;
    ab.text = "a,b";
    c.text = "c";
    a.text = "a";
    bc.text = "b,c";

    const CandidateFramePageState page{0, 0, false, true};
    REQUIRE(CandidateFrameSignature(L"", {ab, c}, 10, 20, page) != CandidateFrameSignature(L"", {a, bc}, 10, 20, page));
}

TEST_CASE(fixed_position_candidates_get_pin_badge_visible_in_both_backends)
{
    CandidateViewItem item;
    item.text = "你好";
    item.badge = " cloud";
    item.fixed_position = true;
    ApplyFixedPositionBadge(item, true, "paperclip");
    // 追加而非覆盖：徽标并存时顺序稳定；候选串里固定词条整体落在蓝色 span 内。
    REQUIRE_EQ(item.badge, std::string(" cloud \xF0\x9F\x93\x8E"));
    REQUIRE_EQ(CandidateViewHtml(item),
               std::string("<span style=\"color:#379AD3\">你好 cloud \xF0\x9F\x93\x8E</span>"));

    // 样式枚举逐个映射，存储的是名字而不是字面 emoji
    CandidateViewItem pinned;
    pinned.text = "钉";
    pinned.fixed_position = true;
    ApplyFixedPositionBadge(pinned, true, "pushpin");
    REQUIRE_EQ(pinned.badge, std::string(" \xF0\x9F\x93\x8C"));
    CandidateViewItem dotted;
    dotted.text = "点";
    dotted.fixed_position = true;
    ApplyFixedPositionBadge(dotted, true, "dot");
    REQUIRE_EQ(dotted.badge, std::string(" \xC2\xB7"));

    // 开关关闭：不加徽标，但整条仍走蓝色 span（固定状态本身还有颜色提示）
    CandidateViewItem hidden;
    hidden.text = "你好";
    hidden.fixed_position = true;
    ApplyFixedPositionBadge(hidden, false, "paperclip");
    REQUIRE(hidden.badge.empty());
    REQUIRE_EQ(CandidateViewHtml(hidden), std::string("<span style=\"color:#379AD3\">你好</span>"));

    // 未列入白名单的样式不加徽标，手改 TOML 写错也不会渲染出畸形标记
    CandidateViewItem bogus;
    bogus.text = "你好";
    bogus.fixed_position = true;
    ApplyFixedPositionBadge(bogus, true, "smiley");
    REQUIRE(bogus.badge.empty());

    // 未固定的词条不加徽标。
    CandidateViewItem plain;
    plain.text = "世界";
    ApplyFixedPositionBadge(plain, true, "paperclip");
    REQUIRE(plain.badge.empty());
    REQUIRE_EQ(CandidateViewHtml(plain), std::string("世界"));
}

TEST_CASE(ai_suggestion_badge_switches_between_robot_and_whale)
{
    // 出厂默认是 🤖：与改动前的硬编码值逐字节一致，升级不改变默认观感。
    REQUIRE_EQ(AiSuggestionBadge("robot"), std::string(" \xF0\x9F\xA4\x96"));
    REQUIRE_EQ(AiSuggestionBadge("whale"), std::string(" \xF0\x9F\x90\xB3"));

    // 映射表同时是配置层白名单：已知样式有各自的字形，未知样式没有。
    REQUIRE(AiSuggestionBadgeGlyph("robot") != nullptr);
    REQUIRE(AiSuggestionBadgeGlyph("whale") != nullptr);
    REQUIRE(AiSuggestionBadgeGlyph("") == nullptr);
    REQUIRE(AiSuggestionBadgeGlyph("smiley") == nullptr);

    // 未列入白名单的样式按出厂默认处理，手改 TOML 写错也不会让 AI 候选失去来源标识。
    REQUIRE_EQ(AiSuggestionBadge(""), AiSuggestionBadge("robot"));
    REQUIRE_EQ(AiSuggestionBadge("smiley"), AiSuggestionBadge("robot"));

    // 徽标经既有 badge 通道渲染进词条文本，两种样式在两个后端都可见。
    CandidateViewItem whale;
    whale.text = "联想";
    whale.badge = AiSuggestionBadge("whale");
    REQUIRE_EQ(whale.badge, std::string(" \xF0\x9F\x90\xB3"));
    REQUIRE_EQ(CandidateViewHtml(whale), std::string("联想 \xF0\x9F\x90\xB3"));

    CandidateViewItem robot;
    robot.text = "联想";
    robot.badge = AiSuggestionBadge("robot");
    REQUIRE_EQ(robot.badge, std::string(" \xF0\x9F\xA4\x96"));
    REQUIRE_EQ(CandidateViewHtml(robot), std::string("联想 \xF0\x9F\xA4\x96"));

    // AI 徽标是覆盖而非追加：同一词条既固定又是 AI 候选时，两个徽标并存且各占一段。
    CandidateViewItem both;
    both.text = "联想";
    both.fixed_position = true;
    both.badge = AiSuggestionBadge("whale");
    ApplyFixedPositionBadge(both, true, "paperclip");
    REQUIRE_EQ(both.badge, std::string(" \xF0\x9F\x90\xB3 \xF0\x9F\x93\x8E"));
}
