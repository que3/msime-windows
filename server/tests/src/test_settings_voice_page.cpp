#include "tests/includes/voice_page_scene.h"

#include "voice-input/voice_providers.h"

#include <string>
#include <vector>

// 语音输入页的其余分区：录音快捷键的六选一、纠正词面板（添加、删除、批量导入、导出）和文本润色
// （按服务商分槽、测试连接、查询模型）。
namespace
{
using namespace voice_page_test;
using native_settings::CheckOption;
using native_settings::Dropdown;
using native_settings::RadioOption;
using native_settings::VoiceCorrectionList;
using native_settings::voice_fields::InputBox;

Json CorrectionsResponse(const Json &request, bool ok, const std::string &message,
                         const std::vector<std::pair<std::string, std::string>> &entries)
{
    Json list = Json::array();
    for (const auto &[from, to] : entries)
        list.push_back(Json{{"from", from}, {"to", to}});
    return Json{{"type", "voiceCorrectionsResponse"},
                {"requestId", request.value("requestId", std::string())},
                {"action", request.value("action", std::string())},
                {"ok", ok},
                {"message", message},
                {"cancelled", false},
                {"entries", list}};
}

VoiceCorrectionList *List(VoicePageScene &scene)
{
    const auto lists = scene.Visible<VoiceCorrectionList>();
    REQUIRE(lists.size() == 1);
    return lists.front();
}

Dropdown *DropdownWithValue(VoicePageScene &scene, const std::string &value)
{
    for (auto *dropdown : scene.Visible<Dropdown>())
        if (dropdown->GetValue() == value)
            return dropdown;
    return nullptr;
}
} // namespace

// 录音快捷键整块已挪到「快捷键」页：语音页只剩一行指引，不再有触发方式单选、也不写 hotkey_mode。
TEST_CASE(voice_page_points_recording_hotkey_to_shortcut_page)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());

    REQUIRE(scene.LabelContaining(L"挪到「快捷键」页"));
    // 语音页不再写录音快捷键或空格锁定。
    for (const std::string &path : scene.ConfigPathsWritten())
    {
        REQUIRE(path != "voice_input.hotkey_mode");
        REQUIRE(path != "voice_input.hotkey_hold_space_lock");
    }
    scene.onScreen = false;
}

TEST_CASE(voice_page_corrections_add_and_delete)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    REQUIRE(scene.LabelContaining(L"识别成 A 时自动改成 B"));

    // 页面显示时问来的表。
    const Json listRequest = scene.LastCorrectionsRequest("list");
    scene.Receive(CorrectionsResponse(listRequest, true, "", {{"剪权", "鉴权"}, {"奥特曼", "Altman"}}));
    VoiceCorrectionList *list = List(scene);
    REQUIRE(list->Entries().size() == 2);
    REQUIRE(list->Entries()[0].from == L"剪权");
    REQUIRE(list->Entries()[1].to == L"Altman");
    REQUIRE(scene.LabelVisible(L"共 2 条"));

    // 「识别成」「改为」两个输入框加「添加」。
    const auto inputs = scene.Visible<InputBox>();
    REQUIRE(inputs.size() >= 2);
    REQUIRE(scene.LabelVisible(L"识别成"));
    REQUIRE(scene.LabelVisible(L"改为"));
    auto *add = scene.FindPlainButton(L"添加");
    REQUIRE(add != nullptr);

    // 没填「识别成」：页面自己拦下，不打扰宿主。
    scene.sent.clear();
    scene.Click(add);
    REQUIRE(scene.Sent("voiceCorrectionsRequest").empty());
    REQUIRE(scene.LabelVisible(L"请填写「识别成」。"));

    scene.TypeInto(inputs[0], L"token");
    scene.TypeInto(inputs[1], L"Token");
    scene.Click(add);
    const Json addRequest = scene.LastCorrectionsRequest("add");
    REQUIRE(addRequest.is_object());
    REQUIRE(addRequest["from"] == "token");
    REQUIRE(addRequest["to"] == "Token");
    REQUIRE(add->IsDisabled());

    // 宿主拒收（比如两边一样）：原因显示出来，输入框里的字留着改。
    scene.Receive(Json{{"type", "voiceCorrectionsResponse"},
                       {"requestId", addRequest["requestId"]},
                       {"action", "add"},
                       {"ok", false},
                       {"message", "两边不能一样。"},
                       {"cancelled", false}});
    REQUIRE(scene.LabelVisible(L"两边不能一样。"));
    REQUIRE(!add->IsDisabled());
    REQUIRE(inputs[0]->GetText() == L"token");
    REQUIRE(list->Entries().size() == 2);

    // 再点一次，这回成功：列表换成宿主给的新表，输入框清空。
    scene.Click(add);
    const Json secondAdd = scene.LastCorrectionsRequest("add");
    REQUIRE(secondAdd["requestId"] != addRequest["requestId"]);
    scene.Receive(
        CorrectionsResponse(secondAdd, true, "已添加。", {{"剪权", "鉴权"}, {"奥特曼", "Altman"}, {"token", "Token"}}));
    REQUIRE(list->Entries().size() == 3);
    REQUIRE(scene.LabelVisible(L"共 3 条"));
    REQUIRE(scene.LabelVisible(L"已添加。"));
    REQUIRE(inputs[0]->GetText().empty());
    REQUIRE(inputs[1]->GetText().empty());

    // 逐条删除：点第二行的「删除」，带着那一行的「识别成」去问宿主。
    scene.sent.clear();
    const auto remove = list->DeleteRect(1);
    scene.harness.Click(remove.x + remove.width * 0.5f, remove.y + remove.height * 0.5f);
    const Json deleteRequest = scene.LastCorrectionsRequest("delete");
    REQUIRE(deleteRequest.is_object());
    REQUIRE(deleteRequest["from"] == "奥特曼");
    // 点在行的文字上不删。
    const auto row = list->RowRect(0);
    scene.harness.Click(row.x + 40.0f, row.y + row.height * 0.5f);
    REQUIRE(scene.Sent("voiceCorrectionsRequest").size() == 1);
    scene.Receive(CorrectionsResponse(deleteRequest, true, "已删除。", {{"剪权", "鉴权"}, {"token", "Token"}}));
    REQUIRE(list->Entries().size() == 2);
    REQUIRE(list->Entries()[1].from == L"token");
    REQUIRE(scene.LabelVisible(L"共 2 条"));

    // 导出交给宿主弹「另存为」。
    scene.sent.clear();
    scene.Click(scene.FindButton(L"导出…"));
    REQUIRE(scene.LastCorrectionsRequest("export").is_object());
    scene.onScreen = false;
}

// 列表最多显示六行，再多在列表里面滚；滚到头把滚轮还给页面。
TEST_CASE(voice_page_corrections_list_scrolls_inside)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    std::vector<std::pair<std::string, std::string>> entries;
    for (int i = 0; i < 40; ++i)
        entries.emplace_back("错词" + std::to_string(i), "正词" + std::to_string(i));
    scene.Receive(CorrectionsResponse(scene.LastCorrectionsRequest("list"), true, "", entries));
    VoiceCorrectionList *list = List(scene);
    const auto bounds = list->GetBounds();
    REQUIRE(bounds.height < VoiceCorrectionList::kRow * 6.5f);
    REQUIRE(bounds.height >= VoiceCorrectionList::kRow * 6.0f);
    REQUIRE(list->GetScrollOffset() == 0.0f);

    const float x = bounds.x + 60.0f;
    const float y = bounds.y + bounds.height * 0.5f;
    scene.harness.Wheel(x, y, -WHEEL_DELTA);
    REQUIRE(list->GetScrollOffset() > 0.0f);
    // 滚动之后点到的是滚上来的那一行。
    const size_t firstVisible = static_cast<size_t>(list->GetScrollOffset() / VoiceCorrectionList::kRow) + 1;
    const auto remove = list->DeleteRect(firstVisible);
    REQUIRE(remove.y >= bounds.y && remove.y + remove.height <= bounds.y + bounds.height);
    scene.sent.clear();
    scene.harness.Click(remove.x + remove.width * 0.5f, remove.y + remove.height * 0.5f);
    REQUIRE(scene.LastCorrectionsRequest("delete")["from"] == "错词" + std::to_string(firstVisible));
    scene.onScreen = false;
}

TEST_CASE(voice_page_corrections_import_panel)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    scene.Receive(CorrectionsResponse(scene.LastCorrectionsRequest("list"), true, "", {{"剪权", "鉴权"}}));

    // 面板默认收着，点「批量导入…」展开。录音快捷键已挪到「快捷键」页，语音页上只有 3 个模型单选。
    REQUIRE(scene.FindButton(L"导入") == nullptr);
    REQUIRE(scene.Visible<RadioOption>().size() == 3);
    scene.Click(scene.FindButton(L"批量导入…"));
    auto *run = scene.FindButton(L"导入");
    REQUIRE(run != nullptr);
    REQUIRE(scene.LabelContaining(L"每行一条，写成「错词 -> 正词」"));
    REQUIRE(scene.FindPlainButton(L"从文件读取…") != nullptr);
    auto radios = scene.Visible<RadioOption>();
    REQUIRE(radios.size() == 3 + 2);
    RadioOption *append = radios[radios.size() - 2];
    RadioOption *replace = radios[radios.size() - 1];
    REQUIRE(append->GetText() == L"新增（保留已有，同名的以新的为准）");
    REQUIRE(replace->GetText() == L"覆盖（清空后导入）");
    REQUIRE(append->IsChecked());
    REQUIRE(!replace->IsChecked());

    // 什么都没填就点导入：提示先填内容。
    scene.sent.clear();
    scene.Click(run);
    REQUIRE(scene.Sent("voiceCorrectionsRequest").empty());
    REQUIRE(scene.LabelContaining(L"先把要导入的内容粘贴进来"));

    // 导入框是纠正词两个输入框之后的第三个。
    const auto inputs = scene.Visible<InputBox>();
    REQUIRE(inputs.size() >= 3);
    InputBox *text = inputs[2];
    text->SetText(L"token -> Token\n坏行\n奥特曼 = Altman");

    // 默认是「新增」。
    scene.Click(run);
    Json request = scene.LastCorrectionsRequest("import");
    REQUIRE(request.is_object());
    REQUIRE(request["mode"] == "append");
    REQUIRE(request["text"] == "token -> Token\n坏行\n奥特曼 = Altman");
    REQUIRE(run->IsDisabled());
    Json response = CorrectionsResponse(request, true, "已导入 2 条，拒收 1 条；现在共 3 条。",
                                        {{"剪权", "鉴权"}, {"token", "Token"}, {"奥特曼", "Altman"}});
    response["imported"] = 2;
    response["rejected"] = 1;
    response["rejectedLines"] = Json::array({"坏行"});
    scene.Receive(response);
    REQUIRE(!run->IsDisabled());
    // 成功几条、拒收几条，以及被拒收的行。
    REQUIRE(scene.LabelContaining(L"已导入 2 条，拒收 1 条"));
    REQUIRE(scene.LabelContaining(L"· 坏行"));
    REQUIRE(List(scene)->Entries().size() == 3);
    // 有拒收的行时留着原文，改好了可以再导一次。
    REQUIRE(!text->GetText().empty());

    // 改选「覆盖」再导入：模式跟着变。
    const auto rect = replace->GetBounds();
    scene.harness.Click(rect.x + 14.0f, rect.y + rect.height * 0.5f);
    REQUIRE(replace->IsChecked());
    REQUIRE(!append->IsChecked());
    text->SetText(L"只留这一条\t就一条");
    scene.Click(run);
    request = scene.LastCorrectionsRequest("import");
    REQUIRE(request["mode"] == "replace");
    response = CorrectionsResponse(request, true, "已导入 1 条；现在共 1 条。", {{"只留这一条", "就一条"}});
    response["imported"] = 1;
    response["rejected"] = 0;
    scene.Receive(response);
    REQUIRE(List(scene)->Entries().size() == 1);
    REQUIRE(scene.LabelContaining(L"已导入 1 条；现在共 1 条。"));
    // 全部导入成功：清空输入框。
    REQUIRE(text->GetText().empty());

    // 从文件读取：宿主弹对话框、读文件，把内容交回来填进导入框，由用户确认后再导入。
    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"从文件读取…"));
    request = scene.LastCorrectionsRequest("readFile");
    REQUIRE(request.is_object());
    scene.Receive(Json{{"type", "voiceCorrectionsResponse"},
                       {"requestId", request["requestId"]},
                       {"action", "readFile"},
                       {"ok", true},
                       {"message", ""},
                       {"cancelled", false},
                       {"text", "文件里的\t一行"}});
    REQUIRE(text->GetText() == L"文件里的\t一行");
    REQUIRE(scene.Sent("voiceCorrectionsRequest").size() == 1);
    // 取消对话框：什么都不变。
    scene.Click(scene.FindPlainButton(L"从文件读取…"));
    request = scene.LastCorrectionsRequest("readFile");
    scene.Receive(Json{{"type", "voiceCorrectionsResponse"},
                       {"requestId", request["requestId"]},
                       {"action", "readFile"},
                       {"ok", false},
                       {"message", ""},
                       {"cancelled", true}});
    REQUIRE(text->GetText() == L"文件里的\t一行");

    scene.Click(scene.FindButton(L"收起"));
    REQUIRE(scene.FindButton(L"导入") == nullptr);
    scene.onScreen = false;
}

// 语音润色分区瘦身：只剩开关、提示词和一行跳转到「AI 服务」页的链接。接口地址、模型、Token、代理、
// 测试连接、查询模型、服务商下拉都挪走了，页面也不发它们对应的消息。
TEST_CASE(voice_page_polish_section_is_slim_and_links_to_ai_service)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    voice["polish_text"] = true;
    scene.Snapshot(voice);

    // 没有服务商 / 代理下拉（只有提示词下拉），也没有测试连接、查询模型按钮。
    REQUIRE(DropdownWithValue(scene, "openai") == nullptr);
    REQUIRE(DropdownWithValue(scene, "claude") == nullptr);
    REQUIRE(scene.FindPlainButton(L"测试连接") == nullptr);
    REQUIRE(scene.FindPlainButton(L"查询模型") == nullptr);
    REQUIRE(!scene.LabelVisible(L"接口地址（必填）"));
    REQUIRE(!scene.LabelVisible(L"模型（必填）"));
    // 跳转链接：点一下导航到「AI 服务」页。
    auto *link = scene.FindLabel(L"接口地址、模型、Token 和网络代理在「AI 服务」页设置。点这里前往。");
    REQUIRE(link != nullptr);
    scene.sent.clear();
    scene.Click(link);
    REQUIRE(scene.host.navigated.size() == 1);
    REQUIRE(scene.host.navigated[0] == "ai-service");
    // 页面不再发 voice.polish / ai.service 的测试连接或查询模型消息。
    REQUIRE(scene.Sent("apiCredentialTest").empty());
    REQUIRE(scene.Sent("apiModelList").empty());
    scene.onScreen = false;
}

// 开着润色却没在「AI 服务」页填齐地址或模型时，页面提醒润色暂时不会生效；填齐后提醒消失。
TEST_CASE(voice_page_polish_hints_when_ai_service_incomplete)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    scene.Snapshot(voice, DefaultAiService());
    REQUIRE(!scene.LabelContaining(L"暂时不会生效"));
    // 开了开关但 ai_service 为空：提示。
    voice["polish_text"] = true;
    scene.Snapshot(voice, DefaultAiService());
    REQUIRE(scene.LabelContaining(L"暂时不会生效"));
    // 在「AI 服务」页填齐当前服务商的地址和模型：提示消失。
    Json service = DefaultAiService();
    service["endpoints"]["openai"] = "http://10.0.0.2:8080/v1/chat/completions";
    service["models"]["openai"] = "m";
    scene.Snapshot(voice, service);
    REQUIRE(!scene.LabelContaining(L"暂时不会生效"));
    scene.onScreen = false;
}

// 下载模型时每两秒来一份新快照：正在输入的框（这里是提示词框）不能被它冲掉。
TEST_CASE(voice_page_snapshot_keeps_text_being_typed)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    voice["polish_text"] = true;
    voice["polish_prompt_id"] = "custom_1";
    scene.Snapshot(voice);
    auto *prompt = scene.FindLabel(L"润色提示词");
    REQUIRE(prompt != nullptr);
    // 提示词框是页面上最后一个输入框。
    const auto inputs = scene.Visible<InputBox>();
    REQUIRE(!inputs.empty());
    InputBox *promptBox = inputs.back();
    scene.TypeInto(promptBox, L"我自己的提示词");
    const std::wstring typed = promptBox->GetText();
    voice["local_asr_status"]["sense-voice-small"] = Status("downloading", false, 7);
    voice["local_asr_busy"] = true;
    scene.Snapshot(voice);
    REQUIRE(promptBox->GetText() == typed);
    REQUIRE(scene.LabelVisible(L"下载中 7%"));
    scene.onScreen = false;
}

// 「其他」分区的上屏方式：选中「边说边打字」时，下拉下方显示提示；语音润色开着再补一句；切回其他方式
// 或两项任一改动都随快照即时刷新。
TEST_CASE(voice_page_live_commit_mode_notice)
{
    auto &scene = VoicePageScene::Create();

    // tsf 方式（出厂默认）：不显示「边说边打字」的提示。
    scene.Snapshot(DefaultVoice());
    REQUIRE(!scene.LabelContaining(L"这种方式不经过语音润色：说什么就直接打什么。"));

    // live 方式、润色关着：显示第一句，不显示第二句。
    Json live = DefaultVoice();
    live["commit_mode"] = "live";
    live["polish_text"] = false;
    scene.Snapshot(live);
    REQUIRE(scene.LabelContaining(L"这种方式不经过语音润色：说什么就直接打什么。"));
    REQUIRE(!scene.LabelContaining(L"语音润色已开启，但在这种方式下不会生效"));

    // live 方式、润色开着：两句都显示。
    Json livePolish = DefaultVoice();
    livePolish["commit_mode"] = "live";
    livePolish["polish_text"] = true;
    scene.Snapshot(livePolish);
    REQUIRE(scene.LabelContaining(L"这种方式不经过语音润色：说什么就直接打什么。"));
    REQUIRE(scene.LabelContaining(L"语音润色已开启，但在这种方式下不会生效。"));

    // 切回 tsf：提示消失。
    scene.Snapshot(DefaultVoice());
    REQUIRE(!scene.LabelContaining(L"这种方式不经过语音润色：说什么就直接打什么。"));
    scene.onScreen = false;
}
