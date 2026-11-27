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

constexpr size_t kHotkeyRadios = 6;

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

// 录音快捷键是六选一：页面列出的六种方式与 Server 认的六个取值一一对应，选一个就取消其余的。
TEST_CASE(voice_page_hotkey_is_a_six_way_radio_group)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    voice["hotkey_mode"] = "ctrl_win";
    scene.Snapshot(voice);

    auto radios = scene.Visible<RadioOption>();
    REQUIRE(radios.size() >= kHotkeyRadios);
    const std::vector<std::wstring> labels = {L"长按右 Alt，松开结束",         L"按 Ctrl + F9 开始，再按一次结束",
                                              L"长按 Ctrl + Win，松开结束",    L"长按右 Ctrl + 右 Alt，松开结束",
                                              L"单击鼠标中键开始，再单击结束", L"按住鼠标中键，松开结束"};
    const auto &ids = VoiceInput::HotkeyModeIds();
    REQUIRE(ids.size() == kHotkeyRadios);
    for (size_t i = 0; i < kHotkeyRadios; ++i)
    {
        REQUIRE(radios[i]->GetText() == labels[i]);
        // 快照里是 ctrl_win：只有它被选中。
        REQUIRE(radios[i]->IsChecked() == (ids[i] == "ctrl_win"));
    }

    // 逐个点过去：写进配置的值就是 Server 的取值，任何时候都只有一个被选中。
    for (size_t i = 0; i < kHotkeyRadios; ++i)
    {
        if (radios[i]->IsChecked())
            continue;
        scene.sent.clear();
        const auto rect = radios[i]->GetBounds();
        scene.harness.Click(rect.x + 14.0f, rect.y + rect.height * 0.5f);
        REQUIRE(scene.ConfigWritten("voice_input.hotkey_mode", std::string(ids[i])));
        REQUIRE(scene.Sent("configUpdate").size() == 1);
        for (size_t j = 0; j < kHotkeyRadios; ++j)
            REQUIRE(radios[j]->IsChecked() == (j == i));
    }

    // 旧版那四个独立的开关不再存在，页面不会去写它们。
    for (const std::string &path : scene.ConfigPathsWritten())
        REQUIRE(path == "voice_input.hotkey_mode");

    // 空格锁定是独立的复选框，并说明只对长按类方式有效；Esc 取消有一行说明。
    const auto checks = scene.Visible<CheckOption>();
    REQUIRE(checks.size() == 1);
    REQUIRE(checks[0]->IsChecked());
    REQUIRE(scene.LabelContaining(L"只对「长按」和「按住」的方式有效"));
    REQUIRE(scene.LabelVisible(L"录音中按 Esc 取消本次录音。"));
    scene.sent.clear();
    const auto rect = checks[0]->GetBounds();
    scene.harness.Click(rect.x + 12.0f, rect.y + rect.height * 0.5f);
    REQUIRE(scene.ConfigWritten("voice_input.hotkey_hold_space_lock", false));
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

    // 面板默认收着，点「批量导入…」展开。
    REQUIRE(scene.FindButton(L"导入") == nullptr);
    REQUIRE(scene.Visible<RadioOption>().size() == kHotkeyRadios + 3);
    scene.Click(scene.FindButton(L"批量导入…"));
    auto *run = scene.FindButton(L"导入");
    REQUIRE(run != nullptr);
    REQUIRE(scene.LabelContaining(L"每行一条，写成「错词 -> 正词」"));
    REQUIRE(scene.FindPlainButton(L"从文件读取…") != nullptr);
    auto radios = scene.Visible<RadioOption>();
    REQUIRE(radios.size() == kHotkeyRadios + 3 + 2);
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

// 润色的地址、模型、Token 按服务商分槽：切换服务商显示它自己存的那一份，改哪个槽就写哪个键。
TEST_CASE(voice_page_polish_uses_per_provider_slots)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    voice["polish_text"] = true;
    voice["polish_endpoint_openai"] = "http://192.168.1.10:8000/v1";
    voice["polish_model_openai"] = "qwen-local";
    voice["polish_token_openai"] = "sk-openai";
    voice["polish_endpoint_claude"] = "http://192.168.1.20:9000";
    voice["polish_model_claude"] = "claude-local";
    scene.Snapshot(voice);

    Dropdown *provider = DropdownWithValue(scene, "openai");
    REQUIRE(provider != nullptr);
    REQUIRE(provider->GetOptions().size() == 2);
    REQUIRE(provider->GetOptions()[0].label == L"OpenAI 兼容");
    REQUIRE(provider->GetOptions()[1].label == L"Claude");
    REQUIRE(provider->GetOptions()[1].value == "claude");

    // 输入框的顺序：纠正词两个，然后是接口地址、模型、Token、提示词。
    auto inputs = scene.Visible<InputBox>();
    REQUIRE(inputs.size() == 6);
    InputBox *endpoint = inputs[2];
    InputBox *model = inputs[3];
    InputBox *token = inputs[4];
    REQUIRE(scene.LabelVisible(L"模型（必填）"));
    REQUIRE(endpoint->GetText() == L"http://192.168.1.10:8000/v1");
    REQUIRE(model->GetText() == L"qwen-local");
    REQUIRE(token->GetText() == L"sk-openai");

    // 测试连接：service 是 voice.polish，配置是界面上此刻的这一份，值全是字符串。
    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"测试连接"));
    auto tests = scene.Sent("apiCredentialTest");
    REQUIRE(tests.size() == 1);
    REQUIRE(tests[0]["data"]["service"] == "voice.polish");
    Json config = tests[0]["data"]["config"];
    REQUIRE(config["provider"] == "openai");
    REQUIRE(config["endpoint"] == "http://192.168.1.10:8000/v1");
    REQUIRE(config["model"] == "qwen-local");
    REQUIRE(config["token"] == "sk-openai");
    // 提示词是已经解析好的那一段（这里是内置的「精炼整理」），不再发提示词的 id 和各个槽位。
    REQUIRE(config["prompt"].is_string());
    REQUIRE(config["prompt"].get<std::string>().find("语音转写整理助手") != std::string::npos);
    for (const auto &item : config.items())
    {
        REQUIRE(item.value().is_string());
        REQUIRE(item.key().rfind("polish_", 0) != 0);
    }
    scene.Receive(Json{{"type", "apiCredentialTestResult"},
                       {"requestId", tests[0]["data"]["requestId"]},
                       {"ok", true},
                       {"message", "连接正常。"}});
    REQUIRE(scene.LabelVisible(L"连接正常。"));

    // 查询模型：只带去哪里问、用什么凭据。
    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"查询模型"));
    auto lists = scene.Sent("apiModelList");
    REQUIRE(lists.size() == 1);
    REQUIRE(lists[0]["data"]["service"] == "voice.polish");
    config = lists[0]["data"]["config"];
    REQUIRE(config.size() == 4);
    REQUIRE(config["provider"] == "openai");
    REQUIRE(config["endpoint"] == "http://192.168.1.10:8000/v1");
    REQUIRE(config["token"] == "sk-openai");
    // 每功能代理选择也随查询模型一并带上，默认 none（直连）。
    REQUIRE(config["proxy"] == "none");
    scene.Receive(Json{{"type", "apiModelListResult"},
                       {"requestId", lists[0]["data"]["requestId"]},
                       {"ok", false},
                       {"message", "没查到模型，请直接填写模型名。"},
                       {"models", Json::array()}});
    REQUIRE(scene.LabelVisible(L"没查到模型，请直接填写模型名。"));

    // 切到 Claude：打开下拉、↑ 跳到末项、回车。显示 Claude 那一槽存的值（Token 没存过，是空的），之前的查询结果清掉。
    scene.sent.clear();
    scene.harness.GiveWindowKeyboardFocus();
    const auto rect = provider->GetBounds();
    scene.harness.Click(rect.x + 20.0f, rect.y + rect.height * 0.5f);
    scene.harness.Key(VK_UP);
    scene.harness.Key(VK_RETURN);
    REQUIRE(provider->GetValue() == "claude");
    REQUIRE(scene.ConfigWritten("voice_input.polish_provider", "claude"));
    REQUIRE(endpoint->GetText() == L"http://192.168.1.20:9000");
    REQUIRE(model->GetText() == L"claude-local");
    REQUIRE(token->GetText().empty());
    REQUIRE(!scene.LabelVisible(L"没查到模型，请直接填写模型名。"));
    REQUIRE(!scene.LabelVisible(L"连接正常。"));
    // 切换本身不改任何一槽的内容。
    for (const std::string &path : scene.ConfigPathsWritten())
        REQUIRE(path == "voice_input.polish_provider");

    // 在 Claude 下改 Token：写的是 Claude 的槽位。
    scene.sent.clear();
    scene.TypeInto(token, L"k");
    scene.Click(scene.FindPlainButton(L"测试连接"));
    REQUIRE(scene.ConfigWritten("voice_input.polish_token_claude", "k"));
    tests = scene.Sent("apiCredentialTest");
    REQUIRE(tests.size() == 1);
    REQUIRE(tests[0]["data"]["config"]["provider"] == "claude");
    REQUIRE(tests[0]["data"]["config"]["endpoint"] == "http://192.168.1.20:9000");
    REQUIRE(tests[0]["data"]["config"]["token"] == "k");
    for (const std::string &path : scene.ConfigPathsWritten())
        REQUIRE(path.find("openai") == std::string::npos);
    scene.onScreen = false;
}

// 语音润色分区有「网络代理」下拉（直连 / 跟随全局）：反映快照、改动写回 polish_proxy_mode，并随测试连接带上。
TEST_CASE(voice_page_polish_proxy_dropdown_round_trips)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    voice["polish_text"] = true;
    voice["polish_endpoint_openai"] = "http://10.0.0.2:8080/v1";
    voice["polish_model_openai"] = "m";
    scene.Snapshot(voice); // polish_proxy_mode 缺省 -> none（直连）

    Dropdown *proxy = DropdownWithValue(scene, "none");
    REQUIRE(proxy != nullptr);
    REQUIRE(proxy->GetOptions().size() == 2);
    REQUIRE(proxy->GetOptions()[0].value == "none");
    REQUIRE(proxy->GetOptions()[0].label == L"不使用代理（直连）");
    REQUIRE(proxy->GetOptions()[1].value == "global");

    // 改成「跟随全局」：开下拉、↑ 跳到末项、回车（与服务商下拉同一套交互），写回 voice_input.polish_proxy_mode。
    scene.sent.clear();
    scene.harness.GiveWindowKeyboardFocus();
    const auto rect = proxy->GetBounds();
    scene.harness.Click(rect.x + 20.0f, rect.y + rect.height * 0.5f);
    scene.harness.Key(VK_UP);
    scene.harness.Key(VK_RETURN);
    REQUIRE(proxy->GetValue() == "global");
    REQUIRE(scene.ConfigWritten("voice_input.polish_proxy_mode", "global"));

    // 测试连接的 config 里带上当前的代理选择。
    scene.sent.clear();
    scene.Click(scene.FindPlainButton(L"测试连接"));
    const auto tests = scene.Sent("apiCredentialTest");
    REQUIRE(tests.size() == 1);
    REQUIRE(tests[0]["data"]["config"]["proxy"] == "global");
    scene.onScreen = false;
}

// 开着润色却没填地址或模型时，页面提醒润色不会生效；填齐后提醒消失。
TEST_CASE(voice_page_polish_hints_when_incomplete)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    scene.Snapshot(voice);
    REQUIRE(!scene.LabelContaining(L"润色才会生效"));
    voice["polish_text"] = true;
    scene.Snapshot(voice);
    REQUIRE(scene.LabelContaining(L"润色才会生效"));
    voice["polish_endpoint_openai"] = "http://10.0.0.2:8080/v1/chat/completions";
    voice["polish_model_openai"] = "m";
    scene.Snapshot(voice);
    REQUIRE(!scene.LabelContaining(L"润色才会生效"));
    scene.onScreen = false;
}

// 下载模型时每两秒来一份新快照：正在输入的框不能被它冲掉。
TEST_CASE(voice_page_snapshot_keeps_text_being_typed)
{
    auto &scene = VoicePageScene::Create();
    Json voice = DefaultVoice();
    voice["polish_endpoint_openai"] = "http://a";
    scene.Snapshot(voice);
    const auto inputs = scene.Visible<InputBox>();
    REQUIRE(inputs.size() == 6);
    InputBox *endpoint = inputs[2];
    scene.TypeInto(endpoint, L"x");
    const std::wstring typed = endpoint->GetText();
    REQUIRE(typed != L"http://a");
    voice["local_asr_status"]["sense-voice-small"] = Status("downloading", false, 7);
    voice["local_asr_busy"] = true;
    scene.Snapshot(voice);
    REQUIRE(endpoint->GetText() == typed);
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
