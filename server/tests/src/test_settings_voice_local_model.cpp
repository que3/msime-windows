#include "tests/includes/voice_page_scene.h"

#include <algorithm>
#include <string>
#include <vector>

namespace
{
// 语音润色分区标题旁的「!」注意图标也是 HelpTip；本地模型行的测试只看模型那几个，把它滤掉。
std::vector<native_settings::HelpTip *> ModelRowTips(voice_page_test::VoicePageScene &scene)
{
    auto tips = scene.Visible<native_settings::HelpTip>();
    tips.erase(std::remove_if(tips.begin(), tips.end(),
                              [](native_settings::HelpTip *tip) {
                                  return tip->GetText().find(L"语音润色") != std::wstring::npos;
                              }),
               tips.end());
    return tips;
}
} // namespace

// 语音输入页的「本地模型」分区：模型列表的每一行按磁盘状态给出文字和按钮，行尾的「?」提示写着这个
// 模型的优点；模型目录一行能更改、恢复默认、打开；页面在屏幕上时定期向宿主要最新的磁盘状态。
namespace
{
using namespace voice_page_test;
using native_settings::HelpTip;
using native_settings::RadioOption;

// 录音快捷键已挪到「快捷键」页，语音页上可见的单选圈就是模型行（批量导入面板默认收起，它的单选不可见）。
std::vector<RadioOption *> ModelRadios(VoicePageScene &scene)
{
    const auto radios = scene.Visible<RadioOption>();
    REQUIRE(radios.size() >= 3);
    return {radios.begin(), radios.begin() + 3};
}

Json WithStatus(Json voice, const std::string &id, const Json &status)
{
    voice["local_asr_status"][id] = status;
    return voice;
}

bool Overlaps(const msimeui::RectF &a, const msimeui::RectF &b)
{
    return a.x < b.x + b.width - 0.5f && b.x < a.x + a.width - 0.5f && a.y < b.y + b.height - 0.5f &&
           b.y < a.y + a.height - 0.5f;
}

// 页面上能点的东西（按钮、「?」图标）不压在文字（标签、单选项）上，也不伸出页面右边。
void RequireNothingOverlaps(VoicePageScene &scene)
{
    std::vector<msimeui::RectF> controls;
    for (auto *button : scene.Visible<native_settings::Button>())
        controls.push_back(button->GetBounds());
    for (auto *tip : scene.Visible<HelpTip>())
        controls.push_back(tip->GetBounds());
    std::vector<msimeui::RectF> texts;
    for (auto *label : scene.Visible<native_settings::Label>())
        texts.push_back(label->GetBounds());
    for (auto *radio : scene.Visible<RadioOption>())
        texts.push_back(radio->GetBounds());
    REQUIRE(controls.size() >= 6);
    REQUIRE(texts.size() >= 20);
    for (const auto &control : controls)
    {
        REQUIRE(control.x >= 0.0f);
        REQUIRE(control.x + control.width <= scene.width + 0.5f);
        for (const auto &text : texts)
            REQUIRE(!Overlaps(control, text));
    }
    for (size_t i = 0; i < controls.size(); ++i)
        for (size_t j = i + 1; j < controls.size(); ++j)
            REQUIRE(!Overlaps(controls[i], controls[j]));
}
} // namespace

// 识别只在本机做：页面上没有任何云端识别的服务商、Token、接口地址或测试按钮。
TEST_CASE(voice_page_has_no_cloud_recognition)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    for (const wchar_t *gone : {L"豆包", L"ASR API", L"SiliconFlow", L"Groq", L"DeepSeek", L"思考强度", L"Access Token",
                                L"API Key", L"Resource ID", L"热词", L"服务提供商", L"鉴权方式"})
        REQUIRE(!scene.LabelContaining(gone));
    // 润色的接口地址、模型、Token、测试连接都搬到了「AI 服务」页：语音页上不再有它们。
    REQUIRE(!scene.LabelVisible(L"接口地址（必填）"));
    REQUIRE(!scene.LabelVisible(L"接口地址"));
    REQUIRE(scene.FindPlainButton(L"测试连接") == nullptr);
    REQUIRE(scene.FindPlainButton(L"测试配置") == nullptr);
    scene.onScreen = false;
}

// 页面显示出来时（窗口对页面根调 Attach）才向宿主要数据；之后的状态都从快照来。
TEST_CASE(voice_page_asks_for_fresh_state_when_shown)
{
    auto &scene = VoicePageScene::Create();
    REQUIRE(scene.Sent("localAsrModelStatusRequest").size() == 1);
    const Json list = scene.LastCorrectionsRequest("list");
    REQUIRE(list.is_object());
    REQUIRE(!list.value("requestId", std::string()).empty());
    scene.onScreen = false;
}

TEST_CASE(voice_page_model_rows_follow_disk_state)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    // 三个模型都没装：每行「未安装」，能下载、能导入，没有可删的。
    REQUIRE(scene.LabelVisible(L"未安装"));
    REQUIRE(scene.Buttons(L"下载").size() == 3);
    REQUIRE(scene.Buttons(L"导入…").size() == 3);
    REQUIRE(scene.Buttons(L"删除").empty());
    // 下载大小和内存占用写在每一行里。
    REQUIRE(scene.LabelVisible(L"· 下载约 134 MB · 运行时内存约 0.5 GB"));
    REQUIRE(scene.LabelVisible(L"· 下载约 78 MB · 运行时内存约 0.3 GB"));
    // 当前选中的模型没装，页面明说。
    REQUIRE(scene.LabelContaining(L"当前选择的模型「中英流式（X-ASR）」还没有安装"));

    // 第二行（SenseVoice）点下载：带着它自己的 id，不改动已有的选择。
    scene.sent.clear();
    scene.Click(scene.Buttons(L"下载")[1]);
    const auto downloads = scene.Sent("localAsrModelDownload");
    REQUIRE(downloads.size() == 1);
    REQUIRE(downloads[0]["data"]["modelId"] == "sense-voice-small");
    REQUIRE(scene.ConfigPathsWritten().empty());

    // 下载中：这一行显示进度、没有按钮；其余行的下载、导入点不了（同一时刻只跑一个任务）。
    Json voice = WithStatus(DefaultVoice(), "sense-voice-small", Status("downloading", false, 42));
    voice["local_asr_busy"] = true;
    scene.Snapshot(voice);
    REQUIRE(scene.LabelVisible(L"下载中 42%"));
    REQUIRE(scene.Buttons(L"下载").size() == 2);
    for (auto *button : scene.Buttons(L"下载"))
        REQUIRE(button->IsDisabled());
    for (auto *button : scene.Buttons(L"导入…"))
        REQUIRE(button->IsDisabled());

    voice = WithStatus(DefaultVoice(), "sense-voice-small", Status("extracting", false, 0));
    voice["local_asr_busy"] = true;
    scene.Snapshot(voice);
    REQUIRE(scene.LabelVisible(L"解压中…"));

    // 装好了：「已安装」，只剩删除。
    scene.Snapshot(WithStatus(DefaultVoice(), "sense-voice-small", Status("ready", true, 100)));
    REQUIRE(scene.LabelVisible(L"已安装"));
    REQUIRE(scene.Buttons(L"下载").size() == 2);
    REQUIRE(scene.Buttons(L"导入…").size() == 2);
    REQUIRE(!scene.Buttons(L"下载")[0]->IsDisabled());
    REQUIRE(scene.Buttons(L"删除").size() == 1);
    scene.sent.clear();
    scene.Click(scene.FindButton(L"删除"));
    REQUIRE(scene.host.confirmMessage.find(L"快速整句（SenseVoice）") != std::wstring::npos);
    const auto deletes = scene.Sent("localAsrModelDelete");
    REQUIRE(deletes.size() == 1);
    REQUIRE(deletes[0]["data"]["modelId"] == "sense-voice-small");

    // 文件被别的程序删掉了：下一份快照里它回到「未安装」，下载又可以点。
    scene.Snapshot(DefaultVoice());
    REQUIRE(!scene.LabelVisible(L"已安装"));
    REQUIRE(scene.Buttons(L"下载").size() == 3);
    REQUIRE(scene.Buttons(L"删除").empty());

    // 出错：原因写在行里，可以重新下载。
    scene.Snapshot(WithStatus(DefaultVoice(), "paraformer-zh-small", Status("error", false, 0, "下载中断")));
    REQUIRE(scene.LabelVisible(L"出错"));
    REQUIRE(scene.LabelContaining(L"下载中断。可以再试一次，或者用浏览器下好压缩包后点「导入…」。"));
    REQUIRE(scene.Buttons(L"下载").size() == 3);

    // 只装了一部分（比如手动导入了模型，运行库还没有）。
    scene.Snapshot(WithStatus(DefaultVoice(), "paraformer-zh-small", Status("absent", true, 0, "", "还缺运行库")));
    REQUIRE(scene.LabelVisible(L"未装全"));
    REQUIRE(scene.LabelVisible(L"还缺运行库，点「下载」补齐。"));
    REQUIRE(scene.Buttons(L"删除").size() == 1);
    scene.onScreen = false;
}

// 选中的模型被外部删除后，页首状态和「本地模型」里的提醒都要说清楚；装回来提醒消失。
TEST_CASE(voice_page_warns_when_selected_model_is_missing)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(WithStatus(DefaultVoice(), "x-asr-zh-en-streaming", Status("ready", true, 100)));
    REQUIRE(!scene.LabelContaining(L"还没有安装"));

    scene.Snapshot(DefaultVoice());
    REQUIRE(scene.LabelContaining(L"当前选择的模型「中英流式（X-ASR）」还没有安装，语音输入暂时用不了"));

    // 配置里没选（或选了目录里没有的 id）：提醒去选一个；这时点哪一行的下载就选中哪一行。
    Json voice = DefaultVoice();
    voice["local_asr_model"] = "";
    scene.Snapshot(voice);
    REQUIRE(scene.LabelContaining(L"还没有选择模型"));
    for (auto *radio : ModelRadios(scene))
        REQUIRE(!radio->IsChecked());
    scene.sent.clear();
    scene.Click(scene.Buttons(L"下载")[2]);
    REQUIRE(scene.ConfigWritten("voice_input.local_asr_model", "paraformer-zh-small"));
    REQUIRE(scene.Sent("localAsrModelDownload")[0]["data"]["modelId"] == "paraformer-zh-small");
    scene.onScreen = false;
}

// 模型是单选：点哪一行的圈就把它写进 local_asr_model，没安装的也可以先选。
TEST_CASE(voice_page_selecting_a_model_writes_config)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    auto radios = ModelRadios(scene);
    REQUIRE(radios[0]->GetText() == L"中英流式（X-ASR）");
    REQUIRE(radios[1]->GetText() == L"快速整句（SenseVoice）");
    REQUIRE(radios[2]->GetText() == L"轻量（Paraformer）");
    REQUIRE(radios[0]->IsChecked());
    REQUIRE(!radios[1]->IsChecked());

    scene.sent.clear();
    const auto rect = radios[1]->GetBounds();
    scene.harness.Click(rect.x + 14.0f, rect.y + rect.height * 0.5f);
    REQUIRE(scene.ConfigWritten("voice_input.local_asr_model", "sense-voice-small"));
    radios = ModelRadios(scene);
    REQUIRE(!radios[0]->IsChecked());
    REQUIRE(radios[1]->IsChecked());
    REQUIRE(!radios[2]->IsChecked());
    // 整句模型需要断句模型：浏览器下载的直链里多出它。
    REQUIRE(scene.LabelVisible(L"断句模型 silero_vad.onnx"));
    scene.onScreen = false;
}

// 设置窗口最窄能拖到 600 DIP 宽，这时页面只有 350 左右：模型行把按钮折到名称下面、目录一行把按钮折到
// 标题下面，谁也不压着谁；「?」仍在每行的最右边。宽窗口里则排成一行。
TEST_CASE(voice_page_layout_holds_from_wide_to_narrowest_window)
{
    for (const float dpi : {96.0f, 144.0f})
    {
        for (const float width : {VoicePageScene::kWidth, 560.0f, 420.0f, 350.0f})
        {
            auto &scene = VoicePageScene::Create(dpi, 2000, width);
            // 一行已安装（只有删除）、一行出错（文字最长）、其余未安装；目录改过（多一个「恢复默认」）。
            Json voice = WithStatus(DefaultVoice(), "x-asr-zh-en-streaming", Status("ready", true, 100));
            voice["local_asr_status"]["paraformer-zh-small"] = Status(
                "error", false, 0, "sherpa-onnx-paraformer-zh-small-2024-03-09.tar.bz2 的大小或校验和与发布文件不符");
            voice["local_asr_model_dir"] = "D:\\语音 模型";
            voice["local_asr_dir"] = {{"path", "D:\\一个 比较 长的\\目录 名字\\语音 模型\\voice-asr"},
                                      {"defaultPath", "C:\\数据\\models\\voice-asr"},
                                      {"isDefault", false},
                                      {"writable", true}};
            scene.Snapshot(voice);
            scene.Click(scene.FindButton(L"批量导入…"));
            RequireNothingOverlaps(scene);

            const auto tips = ModelRowTips(scene);
            REQUIRE(tips.size() == 3);
            const auto radios = ModelRadios(scene);
            for (size_t i = 0; i < tips.size(); ++i)
            {
                // 「?」在自己那一行、页面的最右一列。
                const auto icon = tips[i]->GetBounds();
                REQUIRE(icon.x > width * 0.6f);
                REQUIRE(icon.x == tips[0]->GetBounds().x);
                REQUIRE(icon.y + icon.height > radios[i]->GetBounds().y);
                if (i + 1 < radios.size())
                    REQUIRE(icon.y < radios[i + 1]->GetBounds().y);
            }
            scene.onScreen = false;
        }
    }
}

// 每个模型行的右端有一个「?」图标，悬停时弹出这个模型的一句话优点。
TEST_CASE(voice_page_model_row_tip_shows_advantage)
{
    for (const float dpi : {96.0f, 120.0f, 144.0f, 192.0f})
    {
        auto &scene = VoicePageScene::Create(dpi);
        scene.Snapshot(DefaultVoice());
        const auto tips = ModelRowTips(scene);
        REQUIRE(tips.size() == 3);
        REQUIRE(tips[0]->GetText() == L"边说边出字，中英文混着说也准，占内存最少");
        REQUIRE(tips[1]->GetText() == L"出字最快，还能听懂日语、韩语和粤语");
        REQUIRE(tips[2]->GetText() == L"体积最小、下载最快，适合老电脑；不带标点");

        const auto radios = ModelRadios(scene);
        for (size_t i = 0; i < tips.size(); ++i)
        {
            // 图标在自己那一行的最右边。
            const auto icon = tips[i]->GetBounds();
            const auto row = radios[i]->GetBounds();
            REQUIRE(icon.y + icon.height > row.y && icon.y < row.y + 80.0f);
            for (auto *button : scene.Visible<native_settings::Button>())
            {
                const auto rect = button->GetBounds();
                if (rect.y + rect.height > icon.y && rect.y < icon.y + icon.height)
                    REQUIRE(rect.x + rect.width <= icon.x);
            }

            REQUIRE(!tips[i]->IsOpen());
            scene.harness.Move(icon.x + icon.width * 0.5f, icon.y + icon.height * 0.5f);
            REQUIRE(tips[i]->IsOpen());
            // 提示框完整落在窗口里，不盖住图标本身。
            const auto bubble = tips[i]->GetTipBounds();
            REQUIRE(bubble.width > 40.0f && bubble.height > 20.0f);
            REQUIRE(bubble.x >= 0.0f && bubble.x + bubble.width <= VoicePageScene::kWidth);
            REQUIRE(bubble.y + bubble.height <= icon.y || bubble.y >= icon.y + icon.height);
            // 它不接收输入：指针下面仍然是图标，焦点也没有被拿走。
            REQUIRE(scene.harness.VisualAt(bubble.x + bubble.width * 0.5f, bubble.y + bubble.height * 0.5f) !=
                    static_cast<msimeui::Visual *>(tips[i]));
            REQUIRE(dynamic_cast<HelpTip *>(
                        scene.harness.VisualAt(icon.x + icon.width * 0.5f, icon.y + icon.height * 0.5f)) == tips[i]);
            // 指针移到别的行：这一个收起。
            scene.harness.Move(icon.x - 300.0f, icon.y + icon.height * 0.5f);
            REQUIRE(!tips[i]->IsOpen());
        }
        scene.onScreen = false;
    }
}

TEST_CASE(voice_page_model_directory_row)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    // 没改过：显示默认目录并标「默认」，没有可恢复的。
    REQUIRE(scene.LabelVisible(L"C:\\数据\\models\\voice-asr"));
    REQUIRE(scene.LabelVisible(L"默认"));
    REQUIRE(scene.FindButton(L"恢复默认") == nullptr);
    REQUIRE(scene.FindButton(L"更改…") != nullptr);
    REQUIRE(scene.FindButton(L"打开文件夹") != nullptr);
    REQUIRE(scene.LabelContaining(L"更改后不会移动已下载的模型"));

    // 更改：只告诉宿主「用户要选目录」，路径由宿主的对话框给，页面自己不传路径。
    scene.sent.clear();
    scene.Click(scene.FindButton(L"更改…"));
    auto requests = scene.Sent("localAsrModelDirectoryRequest");
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0]["data"]["action"] == "choose");
    REQUIRE(requests[0]["data"].size() == 2);
    const std::string chooseId = requests[0]["data"]["requestId"];

    // 宿主拒绝（目录写不进去）：把原因显示出来，目录不变。
    scene.Receive(Json{{"type", "localAsrModelDirectoryResponse"},
                       {"requestId", chooseId},
                       {"action", "choose"},
                       {"ok", false},
                       {"message", "这个文件夹无法写入，请换一个。"},
                       {"cancelled", false}});
    REQUIRE(scene.LabelVisible(L"这个文件夹无法写入，请换一个。"));
    REQUIRE(scene.LabelVisible(L"C:\\数据\\models\\voice-asr"));

    // 换成功：快照带来新目录，「默认」标记消失，多出「恢复默认」；新目录里没有的模型显示为未安装。
    Json voice = DefaultVoice();
    voice["local_asr_model_dir"] = "D:\\语音 模型";
    voice["local_asr_dir"] = {{"path", "D:\\语音 模型"},
                              {"defaultPath", "C:\\数据\\models\\voice-asr"},
                              {"isDefault", false},
                              {"writable", true}};
    scene.Snapshot(voice);
    REQUIRE(scene.LabelVisible(L"D:\\语音 模型"));
    REQUIRE(!scene.LabelVisible(L"默认"));
    REQUIRE(scene.Buttons(L"下载").size() == 3);
    auto *reset = scene.FindButton(L"恢复默认");
    REQUIRE(reset != nullptr);
    scene.sent.clear();
    scene.Click(reset);
    requests = scene.Sent("localAsrModelDirectoryRequest");
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0]["data"]["action"] == "reset");
    scene.Receive(Json{{"type", "localAsrModelDirectoryResponse"},
                       {"requestId", requests[0]["data"]["requestId"]},
                       {"action", "reset"},
                       {"ok", true},
                       {"message", "已恢复默认目录。"},
                       {"cancelled", false}});
    REQUIRE(scene.LabelVisible(L"已恢复默认目录。"));

    scene.sent.clear();
    scene.Click(scene.FindButton(L"打开文件夹"));
    requests = scene.Sent("localAsrModelDirectoryRequest");
    REQUIRE(requests.size() == 1);
    REQUIRE(requests[0]["data"]["action"] == "open");
    // 取消对话框、成功打开文件夹都不留下提示。
    scene.Receive(Json{{"type", "localAsrModelDirectoryResponse"},
                       {"requestId", requests[0]["data"]["requestId"]},
                       {"action", "open"},
                       {"ok", true},
                       {"message", ""},
                       {"cancelled", false}});
    REQUIRE(!scene.LabelVisible(L"已恢复默认目录。"));

    // 当前目录写不进去（比如换了权限）：给出提醒。
    voice["local_asr_dir"]["writable"] = false;
    scene.Snapshot(voice);
    REQUIRE(scene.LabelContaining(L"这个文件夹无法写入，模型下载不进去"));

    // 有任务在跑时不能换目录。
    voice["local_asr_dir"]["writable"] = true;
    voice["local_asr_busy"] = true;
    voice["local_asr_status"]["sense-voice-small"] = Status("downloading", false, 3);
    scene.Snapshot(voice);
    REQUIRE(scene.FindButton(L"更改…")->IsDisabled());
    REQUIRE(!scene.LabelContaining(L"这个文件夹无法写入，模型下载不进去"));
    scene.onScreen = false;
}

// 状态以磁盘为准：页面在屏幕上时，即使没有任何任务也每隔一会儿向宿主要一次状态；宿主对内容不变的
// 快照不再推送，所以轮询靠页面自己续，不靠回包。离开屏幕且没有任务时停下；有下载在跑时照常问。
TEST_CASE(voice_page_polls_disk_state_while_on_screen)
{
    auto &scene = VoicePageScene::Create(96.0f, 300);
    scene.Snapshot(DefaultVoice());
    scene.sent.clear();
    // 不喂任何快照，只泵消息。
    Pump(2000);
    REQUIRE(scene.Sent("localAsrModelStatusRequest").size() >= 4);

    // 页面不在屏幕上了（换页、窗口隐藏）：已排上的那一轮落空，之后安静。
    scene.onScreen = false;
    Pump(700);
    scene.sent.clear();
    Pump(1200);
    REQUIRE(scene.Sent("localAsrModelStatusRequest").empty());

    // 下载进行中：不在屏幕上也继续问，进度停在同一个百分比（收不到新快照）也不断。
    Json voice = DefaultVoice();
    voice["local_asr_busy"] = true;
    voice["local_asr_status"]["sense-voice-small"] = Status("downloading", false, 0);
    scene.Snapshot(voice);
    scene.sent.clear();
    Pump(1500);
    REQUIRE(scene.Sent("localAsrModelStatusRequest").size() >= 3);

    // 回到空闲后停下。
    scene.Snapshot(DefaultVoice());
    Pump(700);
    scene.sent.clear();
    Pump(1200);
    REQUIRE(scene.Sent("localAsrModelStatusRequest").empty());

    // 页面又被显示（窗口重新对它 Attach）：立刻要一次，并恢复轮询。
    scene.onScreen = true;
    scene.harness.Window().GetScene()->Attach(&scene.harness.Window());
    REQUIRE(scene.Sent("localAsrModelStatusRequest").size() == 1);
    Pump(1500);
    REQUIRE(scene.Sent("localAsrModelStatusRequest").size() >= 3);
    scene.onScreen = false;
}

// ---- 放进目录的模型：压缩包发现、自定义模型、崩溃标记、随磁盘变化 ----

namespace
{
// 一份带自定义模型的快照：内置三个之外再加一个 custom:my-asr。
Json CustomVoice()
{
    Json voice = DefaultVoice();
    voice["local_asr_catalog"].push_back(
        Json{{"id", "custom:my-asr"},
             {"title", "my-asr"},
             {"custom", true},
             {"folder", "my-asr"},
             {"typeText", "流式 · Transducer"},
             {"sizeBytes", static_cast<long long>(47185920)},
             {"needsVad", false},
             {"advantage", "你自己放进模型目录的模型，类型是按目录名和文件推断出来的。"}});
    voice["local_asr_status"]["custom:my-asr"] = Status("ready", true);
    return voice;
}
} // namespace

// 内置模型的压缩包放在目录里：行显示「已找到压缩包」，「安装」按钮走下载 / 导入流程（不弹文件对话框）。
TEST_CASE(voice_page_archive_found_offers_install)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(WithStatus(DefaultVoice(), "x-asr-zh-en-streaming", Status("archive")));
    REQUIRE(scene.LabelContaining(L"已找到压缩包"));
    auto *install = scene.FindButton(L"安装");
    REQUIRE(install != nullptr);
    scene.sent.clear();
    scene.Click(install);
    const auto posts = scene.Sent("localAsrModelDownload");
    REQUIRE(posts.size() == 1);
    REQUIRE(posts[0]["data"].value("modelId", std::string()) == "x-asr-zh-en-streaming");
    scene.onScreen = false;
}

// 模型标题由单选项（RadioOption）渲染，不是 Label；按文字找单选项。
RadioOption *FindModelRadio(VoicePageScene &scene, const std::wstring &text)
{
    for (auto *radio : scene.Visible<RadioOption>())
        if (radio->GetText() == text)
            return radio;
    return nullptr;
}

// 自定义模型：标「自定义」、有「打开文件夹」、「?」提示说明它是推断出来的；选中写 custom:<目录名>。
TEST_CASE(voice_page_custom_model_row_select_and_open)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(CustomVoice());
    REQUIRE(FindModelRadio(scene, L"my-asr") != nullptr);
    REQUIRE(scene.LabelContaining(L"自定义"));
    REQUIRE(scene.LabelContaining(L"流式 · Transducer"));
    REQUIRE(scene.FindButton(L"打开文件夹") != nullptr);
    bool tipFound = false;
    for (auto *tip : scene.Visible<HelpTip>())
        if (tip->GetText().find(L"推断") != std::wstring::npos)
            tipFound = true;
    REQUIRE(tipFound);

    native_settings::RadioOption *custom = FindModelRadio(scene, L"my-asr");
    REQUIRE(custom != nullptr);
    scene.sent.clear();
    scene.Click(custom);
    REQUIRE(scene.ConfigWritten("voice_input.local_asr_model", std::string("custom:my-asr")));

    // 「打开文件夹」发 openCustom，并带上这个自定义模型的 id。模型目录区也有一个同名按钮，自定义模型行
    // 的那个在下面：取最靠下的一个点。
    auto folderButtons = scene.Buttons(L"打开文件夹");
    REQUIRE(folderButtons.size() >= 2); // 一个是模型目录的，一个是这个自定义模型的
    scene.sent.clear();
    scene.Click(folderButtons.back());
    bool openCustomSeen = false;
    for (const Json &message : scene.Sent("localAsrModelDirectoryRequest"))
    {
        if (message["data"].value("action", std::string()) == "openCustom")
        {
            REQUIRE(message["data"].value("modelId", std::string()) == "custom:my-asr");
            openCustomSeen = true;
        }
    }
    REQUIRE(openCustomSeen);
    scene.onScreen = false;
}

// 带崩溃标记的自定义模型：说清问题，并告诉用户怎么清除（删 .load-crashed 标记或整个目录）。
TEST_CASE(voice_page_custom_crash_marker_shows_problem)
{
    auto &scene = VoicePageScene::Create();
    Json voice = CustomVoice();
    voice["local_asr_status"]["custom:my-asr"] = Status("crashed", true);
    scene.Snapshot(voice);
    REQUIRE(scene.LabelContaining(L"已暂停"));
    REQUIRE(scene.LabelContaining(L".load-crashed"));
    scene.onScreen = false;
}

// 自定义模型随磁盘增删：新快照里出现就加行，消失就隐藏。
TEST_CASE(voice_page_custom_model_follows_disk_changes)
{
    auto &scene = VoicePageScene::Create();
    scene.Snapshot(DefaultVoice());
    REQUIRE(FindModelRadio(scene, L"my-asr") == nullptr);
    scene.Snapshot(CustomVoice());
    REQUIRE(FindModelRadio(scene, L"my-asr") != nullptr);
    scene.Snapshot(DefaultVoice()); // 目录被删：行隐藏
    REQUIRE(FindModelRadio(scene, L"my-asr") == nullptr);
    scene.onScreen = false;
}

// 选中的自定义模型目录消失：和内置模型「未安装」同等对待，给出明确提示。
TEST_CASE(voice_page_selected_custom_model_gone_warns)
{
    auto &scene = VoicePageScene::Create();
    Json voice = CustomVoice();
    voice["local_asr_model"] = "custom:my-asr";
    scene.Snapshot(voice);
    REQUIRE(FindModelRadio(scene, L"my-asr") != nullptr);
    Json gone = DefaultVoice();
    gone["local_asr_model"] = "custom:my-asr";
    scene.Snapshot(gone);
    REQUIRE(scene.LabelContaining(L"自定义模型已经不在了"));
    scene.onScreen = false;
}
