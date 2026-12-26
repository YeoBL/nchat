// Offline integration test linked with the built nchat target objects, except
// main.cpp.o and uicontroller.cpp.o. The only substituted component is input:
// all models, dialogs, rendering, local state and cache queries are production.
#include <cassert>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iostream>
#include <thread>

#include <ncurses.h>
#include <unistd.h>

#include "appconfig.h"
#include "fileutil.h"
#include "localfeatures.h"
#include "messagecache.h"
#include "protocolutil.h"
#include "status.h"
#include "strutil.h"
#include "timeutil.h"
#include "uicolorconfig.h"
#include "uiconfig.h"
#include "uicontroller.h"
#include "uikeyconfig.h"
#include "uimodel.h"

static_assert(DownloadFileActionTranscribe != DownloadFileActionCacheOnly,
  "Transcription downloads must not be swallowed by the read-only cache action");

namespace {
const std::string Profile = "Telegram_offline_ui_test";
struct Step { std::string screen; wint_t key; };
std::deque<Step> input;
int waits = 0;

std::string ScreenText()
{
  std::string text;
  for (int y = 0; y < LINES; ++y)
  {
    for (int x = 0; x < COLS; ++x)
    {
      const auto c = mvwinch(curscr, y, x) & A_CHARTEXT;
      text += c >= 32 && c < 127 ? static_cast<char>(c) : ' ';
    }
    text += '\n';
  }
  return text;
}

void Key(const std::string& screen, const std::string& name)
{
  input.push_back({screen, static_cast<wint_t>(UiKeyConfig::GetKey(name))});
}
void Text(const std::string& text)
{
  for (const auto c : text) input.push_back({"", static_cast<wint_t>(c)});
}
void Choose(const std::string& screen, const std::string& filter)
{
  // Filter the real list, then End selects the item's final wrapped detail row.
  input.push_back({screen, 0});
  // Restored pages retain their last list filter, including after canceling a
  // field editor. Clear it before choosing a different action on that page.
  for (int i = 0; i < 100; ++i) Key("", "backspace");
  Text(filter);
  Key("", "end");
  Key("", "ok");
}
void Run(UiModel& model, const std::string& shortcut)
{
  waits = 0;
  model.KeyHandler(UiKeyConfig::GetKey(shortcut));
  assert(input.empty());
}

struct FakeProtocol : Protocol
{
  std::vector<MessageType> requests;
  std::string profile = Profile;
  std::vector<ChatMessage> sentReplies;
  std::string GetProfileId() const override { return profile; }
  // Real providers return an empty display name until the user names a profile.
  std::string GetProfileDisplayName() const override { return ""; }
  bool HasFeature(ProtocolFeature) const override { return false; }
  bool IsGroupChat(const std::string&) const override { return false; }
  std::string GetSelfId() const override { return "self"; }
  bool SetupProfile(const std::string&, std::string&) override { return false; }
  bool LoadProfile(const std::string&, const std::string&) override { return false; }
  bool CloseProfile() override { return true; }
  bool Login() override { return false; }
  bool Logout() override { return true; }
  void SetMessageHandler(const std::function<void(std::shared_ptr<ServiceMessage>)>&) override {}
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    requests.push_back(request->GetMessageType());
    if (request->GetMessageType() == SendMessageRequestType)
      sentReplies.push_back(std::static_pointer_cast<SendMessageRequest>(request)->chatMessage);
    // This test deliberately never contacts Telegram or launches native helpers.
    if (request->GetMessageType() == ClientActionRequestType)
    {
      auto action = std::static_pointer_cast<ClientActionRequest>(request);
      ClientActionResult page;
      page.title = "Offline account tools";
      action->onResult(page);
    }
  }
  void AssertNoMutations() const
  {
    for (const auto type : requests)
      assert(type != SendMessageRequestType && type != MarkMessageReadRequestType &&
             type != DeleteMessageRequestType && type != ClientActionRequestType);
  }
};

struct EditingProtocol : FakeProtocol
{
  explicit EditingProtocol(std::string id = Profile) : profile(std::move(id)) {}
  std::string GetProfileId() const override { return profile; }
  bool HasFeature(ProtocolFeature feature) const override { return feature == FeatureEditMessagesWithinTwoDays; }
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    if (request->GetMessageType() == EditMessageRequestType)
      edits.push_back(std::static_pointer_cast<EditMessageRequest>(request));
    if (request->GetMessageType() == ClientActionRequestType && !composeTarget.empty())
    {
      requests.push_back(request->GetMessageType());
      auto action = std::static_pointer_cast<ClientActionRequest>(request);
      ClientActionResult page;
      page.title = "Offline cloud draft";
      ClientActionItem item;
      item.title = "Load into textbox";
      item.operation = "local.compose";
      item.params = {{"profile", profile}, {"chatId", composeTarget}, {"text", composeText}};
      page.items.push_back(item);
      action->onResult(page);
      return;
    }
    FakeProtocol::SendRequest(request);
  }
  std::string profile, composeTarget, composeText;
  std::vector<std::shared_ptr<EditMessageRequest>> edits;
};

struct MentionProtocol : EditingProtocol
{
  bool IsGroupChat(const std::string& chat) const override { return chat == "alpha"; }
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    if (request->GetMessageType() == SendMessageRequestType)
      sends.push_back(std::static_pointer_cast<SendMessageRequest>(request));
    EditingProtocol::SendRequest(request);
  }
  std::vector<std::shared_ptr<SendMessageRequest>> sends;
};

struct PermissionEditingProtocol : EditingProtocol
{
  bool allowed = true;
  int checks = 0;
  std::function<void()> whileChecking;
  bool HasFeature(ProtocolFeature feature) const override { return feature == FeatureEditMessagePermissions; }
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    if (request->GetMessageType() == GetMessageEditabilityRequestType)
    {
      auto query = std::static_pointer_cast<GetMessageEditabilityRequest>(request);
      assert(query->chatId == "alpha" && query->msgId == "loaded-message");
      ++checks;
      if (whileChecking) whileChecking(); // Must run outside the model lock.
      query->onResult(allowed, allowed ? "" : "Telegram does not allow editing this message.");
      query->onResult(!allowed, "Duplicate callback ignored");
      return;
    }
    EditingProtocol::SendRequest(request);
  }
};

struct HistoryProtocol : FakeProtocol
{
  const std::string profile = "WhatsAppMd_offline_history_test";
  std::vector<std::shared_ptr<ClientActionRequest>> historyRequests;
  int menus = 0;
  std::string GetProfileId() const override { return profile; }
  std::string GetProfileDisplayName() const override { return ""; }
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    assert(request->GetMessageType() != SendMessageRequestType &&
      request->GetMessageType() != MarkMessageReadRequestType);
    if (request->GetMessageType() != ClientActionRequestType) return;
    auto action = std::static_pointer_cast<ClientActionRequest>(request);
    assert(action->params.at("profile") == profile);
    if (action->operation == "menu")
    {
      ++menus;
      ClientActionResult result;
      result.title = "Synthetic WhatsApp account tools";
      action->onResult(result);
      return;
    }
    assert(action->operation == "history_request");
    historyRequests.push_back(action);
    ClientActionResult result;
    result.title = "Synthetic history requested";
    result.text = "Offline request acknowledgement only.";
    action->onResult(result);
  }
};

void Populate(UiModel& model, const std::shared_ptr<FakeProtocol>& protocol)
{
  model.AddProtocol(protocol);
  model.Init();
  auto contacts = std::make_shared<NewContactsNotify>(Profile);
  for (const auto& id : {"alpha", "beta"})
  {
    ContactInfo contact;
    contact.id = id;
    contact.name = std::string("Test ") + id;
    contacts->contactInfos.push_back(contact);
  }
  model.MessageHandler(contacts);
  auto chats = std::make_shared<NewChatsNotify>(Profile);
  chats->success = true;
  for (const auto& id : {"alpha", "beta"})
  {
    ChatInfo chat;
    chat.id = id;
    chat.lastMessageTime = std::string(id) == "alpha" ? 2000 : 1000;
    chats->chatInfos.push_back(chat);
  }
  model.MessageHandler(chats);
  auto messages = std::make_shared<NewMessagesNotify>(Profile);
  messages->success = true;
  messages->chatId = "alpha";
  messages->cached = true;
  ChatMessage message;
  message.id = "loaded-message";
  message.senderId = "alpha";
  message.text = "Loaded synthetic message for safe bulk selection";
  message.timeSent = 2000;
  message.isRead = true;
  messages->chatMessages = {message};
  model.MessageHandler(messages);
}

// Locked getters are safe here: this model is accessed by one test thread only,
// and the fake service never calls it back or starts any service threads.
std::wstring Entry(UiModel& model) { return model.GetEntryStrLocked(); }
std::string Chat(UiModel& model) { return model.GetCurrentChatLocked().second; }
void Type(UiModel& model, const std::wstring& text)
{
  for (const auto c : text) model.KeyHandler(c);
}

void TestPresencePollCounts()
{
  struct PresenceProtocol : FakeProtocol
  {
    bool HasFeature(ProtocolFeature feature) const override
    {
      return feature == FeatureBackgroundPresencePoll ||
        (feature == FeaturePresenceRequiresOnline && profile == "WhatsAppMd_poll_count");
    }
  };

  UiConfig::SetNum("presence_poll_enabled", 1);
  UiConfig::SetNum("presence_poll_count", 1);
  UiModel::Impl impl(nullptr);
  const std::string telegram = "Telegram_poll_count", whatsapp = "WhatsAppMd_poll_count";
  const std::string other = "Other_poll_count";
  for (const auto& profile : {telegram, whatsapp, other})
  {
    auto protocol = std::make_shared<PresenceProtocol>();
    protocol->profile = profile;
    impl.m_Protocols[profile] = protocol;
    impl.m_ChatInfos[profile]["recent"].lastMessageTime = 30;
    impl.m_ChatInfos[profile]["older"].lastMessageTime = 20;
  }
  const std::string counterpart = "15550000001@s.whatsapp.net";
  impl.m_ChatInfos[whatsapp][counterpart].lastMessageTime = 10;
  impl.m_ContactInfos[telegram]["recent"].phone = "15550000001";

  auto checkTracked = [&](size_t tg, size_t wa, size_t otherCount) {
    impl.m_NextPresenceSelectionMs = 0;
    impl.ProcessPresencePoll();
    const auto& tracked = impl.m_PresencePoller.m_Tracked;
    assert(tracked.at(telegram).size() == tg);
    assert(tracked.at(whatsapp).size() == wa);
    assert(tracked.at(other).size() == otherCount);
  };
  checkTracked(1, 2, 1); // Missing overrides inherit 1, and the phone match adds a WhatsApp contact.
  assert(impl.m_PresencePoller.m_Tracked.at(whatsapp).count(counterpart) == 1);

  UiConfig::SetNum("presence_poll_count_telegram", 2);
  UiConfig::SetNum("presence_poll_count_whatsapp", 2);
  checkTracked(2, 3, 1); // Both overrides apply before matching. Other protocols still inherit 1.

  UiConfig::SetNum("presence_poll_count_whatsapp", 0);
  checkTracked(2, 0, 1); // A phone match cannot add a contact to a disabled service.
  impl.SetStatusOnline(whatsapp, true);
  auto announce = std::make_shared<SetStatusNotify>(whatsapp);
  announce->success = true;
  announce->isOnline = true;
  impl.MessageHandler(announce);
  auto& refreshes = impl.m_PresencePoller.m_RefreshSubscriptions;
  assert(refreshes.empty());

  UiConfig::SetNum("presence_poll_count", 0);
  UiConfig::SetNum("presence_poll_count_whatsapp", -1);
  UiConfig::SetNum("presence_poll_count_telegram", 200);
  checkTracked(2, 0, 0);

  UiConfig::SetNum("presence_poll_count_telegram", -1);
  UiConfig::SetNum("presence_poll_count_whatsapp", 1);
  checkTracked(0, 1, 0);
  impl.MessageHandler(announce);
  assert(refreshes.erase(whatsapp) == 1);

  UiConfig::SetNum("presence_poll_count_whatsapp", -1);
  checkTracked(0, 0, 0);
  UiConfig::SetNum("presence_poll_count", 50);
  UiConfig::SetNum("presence_poll_enabled", 0);
  std::cout << "PASS: per-service presence limits, fallback, matched contacts and subscription refresh\n";
}

void TestWhatsAppPresenceAliases()
{
  struct PresenceProtocol : FakeProtocol
  {
    std::vector<std::string> polls;
    bool HasFeature(ProtocolFeature feature) const override
    {
      return feature == FeatureBackgroundPresencePoll || feature == FeaturePresenceRequiresOnline;
    }
    void SendRequest(std::shared_ptr<RequestMessage> request) override
    {
      if (request->GetMessageType() == GetPresenceRequestType)
        polls.push_back(std::static_pointer_cast<GetPresenceRequest>(request)->userId);
      FakeProtocol::SendRequest(request);
    }
  };

  UiConfig::SetNum("presence_poll_enabled", 1);
  UiConfig::SetNum("presence_poll_count_whatsapp", 2);
  UiConfig::SetNum("online_status_share", 1);
  UiModel owner;
  owner.Init();
  auto& model = owner.GetImpl();
  const std::string profile = "WhatsAppMd_lid_presence";
  const std::string lid = "90001@lid", lidOnly = "90002@lid", phone = "15550000001@s.whatsapp.net";
  auto protocol = std::make_shared<PresenceProtocol>();
  protocol->profile = profile;
  model.m_Protocols[profile] = protocol;
  Status::Set(profile, Status::FlagOnline);
  model.m_ChatInfos[profile][lid].lastMessageTime = 30;
  model.m_ChatInfos[profile][lidOnly].lastMessageTime = 10;
  auto& poller = model.m_PresencePoller;
  model.ProcessPresencePoll();
  assert(model.m_PresenceContacts.at(profile) == (std::vector<std::string>{lid, lidOnly}));

  // A response carrying the PN can be recorded immediately, before contact
  // metadata or the next selection pass has connected it to the active LID.
  auto status = std::make_shared<ReceiveStatusNotify>(profile);
  status->userId = phone; status->aliasId = lid; status->timeSeen = 1794266606000;
  model.MessageHandler(status);
  assert(model.m_UserTimeSeen.at(profile).at(lid) == status->timeSeen);
  assert(model.GetChatStatus(profile, lid).find("last seen ") != std::string::npos);

  // PN and LID chat entries for one person consume one slot. The LID-only
  // contact remains selected, receives status and retains its original ID.
  model.m_ChatInfos[profile][phone].lastMessageTime = 20;
  model.ProcessPresencePoll();
  assert(model.m_PresenceContacts.at(profile) == (std::vector<std::string>{phone, lidOnly}));
  status->userId = lidOnly; status->aliasId.clear(); status->timeSeen = -1; status->isOnline = true;
  model.MessageHandler(status);
  assert(model.GetChatStatus(profile, lidOnly) == " (online)");

  protocol->polls.clear();
  for (auto& schedule : poller.m_NextPollMs.at(profile)) schedule.second = poller.SteadyNow();
  poller.m_LastDispatchMs[profile] = 0;
  model.ProcessPresencePoll();
  assert(std::set<std::string>(protocol->polls.begin(), protocol->polls.end()) ==
         (std::set<std::string>{phone, lidOnly}));
  assert(protocol->polls.size() == 2);
  protocol->AssertNoMutations();

  assert(poller.Flush(true) && poller.Drain());
  const auto history = FileUtil::ReadFile(FileUtil::GetApplicationDir() + "/presence/history." +
                                        StrUtil::StrToHex(profile) + ".jsonl");
  assert(history.find("\"u\":\"" + phone + "\",\"on\":0,\"seen\":1794266606000") != std::string::npos);
  assert(history.find("\"u\":\"" + lidOnly + "\",\"on\":1") != std::string::npos);
  assert(history.find(lid + "\"") == std::string::npos);
  Status::Clear(profile, Status::FlagOnline);
  owner.Cleanup();
  UiConfig::SetNum("presence_poll_count_whatsapp", -1);
  UiConfig::SetNum("presence_poll_enabled", 0);
  std::cout << "PASS: WhatsApp LID-only polling, PN/LID reconciliation, history and visible chat status\n";
}
}

UiController::UiController() {}
UiController::~UiController() {}
void UiController::Init() {}
void UiController::Cleanup() {}
wint_t UiController::GetKey(int)
{
  assert(!input.empty() && "Dialog requested unexpected input");
  const auto& next = input.front();
  if (!next.screen.empty() && ScreenText().find(next.screen) == std::string::npos)
  {
    if (++waits > 1000)
    {
      std::cerr << "Missing screen text: " << next.screen << "\n" << ScreenText();
      std::abort();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return 0;
  }
  waits = 0;
  const auto key = next.key;
  input.pop_front();
  return key;
}

int main()
{
  std::setlocale(LC_ALL, ""); // Match Ui::Init(), including multibyte emoji conversion.
  char temp[] = "/tmp/nchat-ui-features.XXXXXX";
  const auto root = mkdtemp(temp);
  assert(root);
  FileUtil::SetApplicationDir(root);
  FileUtil::InitTempDir();
  unsetenv("NCHAT_NO_AUTO_SELECT");
  // Dialogs clear terminal thumbnails through the configured command. Use the
  // system no-op, never any real thumbnail, recording or transcription helper.
  {
    std::ofstream config(std::string(root) + "/ui.conf");
    config << "thumbnail_command=/usr/bin/true\n";
  }
  AppConfig::Init();
  UiConfig::Init();
  UiConfig::SetBool("desktop_notify_enabled", false);
  UiConfig::SetBool("terminal_bell_active", false);
  UiConfig::SetBool("terminal_bell_inactive", false);
  UiConfig::SetBool("typing_status_share", false);
  // Keep the background presence poller out of focused UI-sequence tests.
  UiConfig::SetNum("presence_poll_enabled", 0);
  MessageCache::Init();
  MessageCache::AddProfile(Profile, false, 1, false, false);
  ChatMessage unread;
  unread.id = "off-chat-unread";
  unread.senderId = "test-sender";
  unread.text = "unique-preview-text with a complete second line\nPreview must not read this message.";
  unread.timeSent = 1500;
  unread.isRead = false;
  MessageCache::AddMessages(Profile, "cache-only-chat", "", {unread});
  std::vector<ChatMessage> cached;
  for (int i = 0; i < 100 && !MessageCache::GetOneMessage(Profile, "cache-only-chat", unread.id, cached); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  assert(!cached.empty());
  {
    LocalFeatures local;
    assert(local.SetBookmark({Profile, "cache-only-chat"}, unread.id, unread.text, unread.timeSent));
  }

  FILE* output = tmpfile();
  FILE* source = tmpfile();
  assert(output && source);
  SCREEN* terminal = newterm("xterm-256color", output, source);
  assert(terminal);
  set_term(terminal);
  assert(resizeterm(45, 140) != ERR);
  UiColorConfig::Init();
  UiKeyConfig::Init(false);
  assert(UiKeyConfig::GetStr("client_actions") == "KEY_F2");
  assert(UiKeyConfig::GetStr("global_search") == "KEY_F3");
  assert(UiKeyConfig::GetStr("folders") == "KEY_F4");
  assert(UiKeyConfig::GetStr("bookmarks") == "KEY_F5");
  assert(UiKeyConfig::GetStr("bulk_select") == "KEY_F6");
  {
    auto mentions = std::make_shared<MentionProtocol>();
    UiModel model;
    Populate(model, mentions);
    auto members = std::make_shared<NewGroupMembersNotify>(Profile);
    members->chatId = "alpha";
    members->contactInfos = {{"person-nora", "Nora", "", false, false},
                            {"person-robin", "Robin", "", false, false},
                            {"person-taylor", "Taylor Lee", "", false, false},
                            {"person-phone", "+1555••004", "15550000004", false, false}};
    model.MessageHandler(members);
    auto& impl = model.GetImpl();
    const std::map<std::string, std::string> expected = {
      {"Nora", "person-nora"}, {"Robin", "person-robin"}, {"Taylor Lee", "person-taylor"}};
    assert(impl.ParseMentions(Profile, "alpha", "@Nora@Robin@[Taylor Lee]") == expected);
    assert(impl.ParseMentions(Profile, "alpha", "@Nora,@Robin!@[Taylor Lee]?") == expected);
    assert(impl.ParseMentions(Profile, "alpha", "@Nora @Robin @[Taylor Lee]") == expected);
    assert(impl.ParseMentions(Profile, "alpha", "@NoraOther @unknown").empty());
    assert(impl.ParseMentions(Profile, "alpha", "@+15550000004").at("+15550000004") == "person-phone");
    impl.ReplaceDraft("Hi");
    for (const auto& name : {"Nora", "Robin", "Taylor Lee"})
    {
      Choose("Mention", name);
      Run(model, "select_mention");
    }
    assert(Entry(model) == L"Hi @Nora @Robin @[Taylor Lee] ");
    Type(model, L"will lunch work?");
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    assert(mentions->sends.size() == 1 && mentions->sends.back()->chatMessage.mentions == expected);
    assert(mentions->sends.back()->chatMessage.text == "Hi @Nora @Robin @[Taylor Lee] will lunch work?");
    // Old adjacent mentions must survive the same path when edited.
    auto& original = impl.GetMessages(Profile, "alpha").at("loaded-message");
    original.text = "@Nora@Robin@[Taylor Lee]";
    original.isOutgoing = true;
    original.timeSent = TimeUtil::GetCurrentTimeMSec();
    impl.SetSelectMessageActive(true); impl.GetMessageOffset(Profile, "alpha") = 0;
    model.KeyHandler(UiKeyConfig::GetKey("edit_msg"));
    assert(impl.GetEditMessageActive());
    // The picker used to return immediately while an editor was open.
    Choose("Mention", "+15550000004");
    Run(model, "select_mention");
    assert(Entry(model).find(L"@+15550000004 ") != std::wstring::npos);
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    assert(mentions->edits.size() == 1);
    auto edited = expected; edited["+15550000004"] = "person-phone";
    assert(mentions->edits.back()->chatMessage.mentions == edited);
    // Cancellation adds no text and preserves the draft cursor.
    impl.ReplaceDraft("Keep this draft");
    const int cursor = impl.GetEntryPos();
    Key("Mention", "cancel"); Run(model, "select_mention");
    assert(Entry(model) == L"Keep this draft" && impl.GetEntryPos() == cursor);
    impl.ReplaceDraft("");
    model.Cleanup();
    std::cout << "PASS: Option-2 inserts separated mentions, adjacent legacy names and phone fallbacks retain recipient IDs, and picker/send/edit/cancel use the production UI paths\n";
  }
  auto protocol = std::make_shared<FakeProtocol>();
  {
    UiModel model;
    Populate(model, protocol);
    Type(model, L"Draft alpha ");
    assert(Chat(model) == "alpha");
    model.KeyHandler(UiKeyConfig::GetKey("next_chat"));
    assert(Chat(model) == "beta");
    Type(model, L"Draft beta");
    model.KeyHandler(UiKeyConfig::GetKey("prev_chat"));
    assert(Chat(model) == "alpha" && Entry(model) == L"Draft alpha ");

    Key("Search messages across chats", "cancel");
    Run(model, "client_actions");

    input.push_back({"Message contains", 0});
    Text("unique-preview-text");
    Key("", "ok");
    // One text submission must go straight to results: any old scope menu,
    // sender/type/date wizard or review page fails this screen assertion.
    Choose("Search results", "unique-preview-text");
    Key("Preview must not read this message.", "cancel");
    Run(model, "global_search");
    assert(Chat(model) == "alpha" && Entry(model) == L"Draft alpha ");

    // Filters are optional, independently editable and survive Back/cancel.
    Key("Message contains", "ok"); // blank query: show recent messages
    Choose("Search results", "Filters (optional)");
    Choose("Search filters", "Sender: Any");
    Text("not-a-matching-sender");
    Key("", "ok"); // no other field prompts and no review
    Choose("Sender: not-a-matching-sender", "From date: Any");
    Text("2000-01-01");
    Key("", "cancel");
    Choose("From date: Any", "Apply filters");
    Choose("Search results", "Edit search");
    Text("changed but canceled");
    Key("", "cancel");
    Choose("Search results", "Filters (optional)");
    Key("Sender: not-a-matching-sender", "left");
    Choose("Search results", "Clear filters");
    Choose("Search results", "unique-preview-text");
    Key("Preview must not read this message.", "left");
    Choose("Search results", "Edit search");
    Text("no-matches-text");
    Key("", "ok");
    Choose("Search results", "Edit search");
    Key("Message contains", "delete_line_before_cursor");
    Text("unique-preview-text");
    Key("", "ok");
    Choose("Search results", "unique-preview-text");
    Key("Preview must not read this message.", "cancel");
    Run(model, "global_search");

    // The F2 entry shares the query-only UX, rather than restoring the wizard.
    Choose("Search messages across chats", "Search messages across chats");
    Text("unique-preview-text");
    Key("", "ok");
    Choose("Search results", "unique-preview-text");
    Key("Preview must not read this message.", "cancel");
    Run(model, "client_actions");

    Choose("Chat folders", "Create folder");
    Choose("Review: Create folder", "Folder name");
    input.push_back({"Folder name", 0});
    Text("Offline friends");
    Key("", "ok");
    Choose("Review: Create folder", "Confirm: Create folder");
    Choose("Chat folders", "Offline friends");
    Choose("Add current chat to folder", "Add current chat to folder");
    Key("Remove current chat from folder", "cancel");
    Run(model, "folders");
    {
      LocalFeatures local;
      assert(local.InFolder({Profile, "alpha"}, "Offline friends"));
    }

    Key("Local bookmarks remain", "end");
    Key("", "ok");
    Key("Preview must not read this message.", "cancel");
    Run(model, "bookmarks");

    Choose("Selected messages", "Select all loaded messages");
    Choose("Delete selected messages", "Delete selected messages");
    Key("Confirm action", "cancel");
    Key("Delete selected messages", "cancel");
    Run(model, "bulk_select");
    protocol->AssertNoMutations();
    cached.clear();
    assert(MessageCache::GetOneMessage(Profile, "cache-only-chat", unread.id, cached));
    assert(!cached.front().isRead);

    // A downloaded file can arrive after the user switches to another account
    // or chat. Deferred transcription must retain its source, not the current
    // selection. Inspect the queue without Process(), so no helper is launched.
    const std::string sourceProfile = "WhatsAppMd_other_offline_test";
    const std::string audioPath = std::string(root) + "/synthetic-audio.m4a";
    {
      std::ofstream audio(audioPath);
      audio << "Synthetic fixture: never decoded or sent";
    }
    FileInfo file;
    file.fileStatus = FileStatusDownloaded;
    file.filePath = audioPath;
    file.fileType = "audio/mp4";
    auto downloaded = std::make_shared<NewMessageFileNotify>(sourceProfile);
    downloaded->chatId = "source-chat-not-current";
    downloaded->msgId = "source-message-not-selected";
    downloaded->fileInfo = ProtocolUtil::FileInfoToHex(file);
    downloaded->downloadFileAction = DownloadFileActionTranscribe;
    model.MessageHandler(downloaded);
    assert(Chat(model) == "alpha");
    std::map<std::string, std::string> origin;
    const auto takeTranscription = [&]()
    {
      std::unique_lock<owned_mutex> lock(model.m_ModelMutex);
      return model.GetImpl().TakePendingTranscription(origin);
    };
    model.SetListDialogActive(true);
    assert(takeTranscription().empty());
    assert(origin.empty());
    model.SetListDialogActive(false);
    assert(takeTranscription() == audioPath);
    assert(origin.at("profile") == sourceProfile);
    assert(origin.at("chatId") == downloaded->chatId);
    assert(origin.at("msgId") == downloaded->msgId);
    assert(takeTranscription().empty());
    model.Cleanup();
  }
  {
    UiModel model;
    Populate(model, protocol);
    model.KeyHandler(UiKeyConfig::GetKey("left")); // Select initial chat without editing.
    assert(Chat(model) == "alpha" && Entry(model) == L"Draft alpha ");
    model.KeyHandler(UiKeyConfig::GetKey("next_chat"));
    assert(Chat(model) == "beta" && Entry(model) == L"Draft beta");
    model.Cleanup();
  }
  protocol->AssertNoMutations();

  // Selected-message recovery must anchor after the target's provider second,
  // not on the target itself or a subsecond cache tie-breaker. This exercises
  // the actual UI dispatch and cache without contacting a phone or marking read.
  {
    auto history = std::make_shared<HistoryProtocol>();
    MessageCache::AddProfile(history->profile, false, 1, false, false);
    ChatMessage target;
    target.id = "selected"; target.timeSent = 10099;
    target.text = "synthetic-cross-account-history-target";
    target.isRead = false;
    ChatMessage sameSecond = target;
    sameSecond.id = "same-second"; sameSecond.timeSent = 10999;
    sameSecond.text = "Different synthetic message";
    ChatMessage later = target;
    later.id = "later-anchor"; later.timeSent = 12099; later.isOutgoing = true;
    later.text = "Later anchor only";
    later.senderId = "self";
    ChatMessage localGroupEvent = target;
    localGroupEvent.id = "11"; localGroupEvent.timeSent = 11050;
    localGroupEvent.text = "Local group event";
    MessageCache::AddMessages(history->profile, "history-chat", "", {target, sameSecond, localGroupEvent, later});
    std::vector<ChatMessage> stored;
    for (int i = 0; i < 100 && !MessageCache::GetOneMessage(history->profile, "history-chat", later.id, stored); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(!stored.empty());
    assert(resizeterm(24, 80) != ERR); // Match the user's real Screen viewport.
    {
      setenv("NCHAT_NO_AUTO_SELECT", "1", 1);
      UiModel blank;
      unsetenv("NCHAT_NO_AUTO_SELECT");
      Populate(blank, protocol);
      blank.AddProtocol(history);
      const auto beforeChat = Chat(blank);
      assert(blank.GetCurrentChatIndexLocked() < 0);
      Choose("Choose account", "Choose account");
      // Require the friendly title with following padding. The raw profile ID
      // in the detail has an underscore, so it cannot satisfy this assertion.
      input.push_back({"Telegram ", 0});
      Choose("WhatsApp ", "WhatsApp");
      Key("Synthetic WhatsApp account tools", "cancel");
      Run(blank, "client_actions");
      assert(history->menus == 1 && history->historyRequests.empty());
      assert(Chat(blank) == beforeChat && blank.GetCurrentChatIndexLocked() < 0);
      blank.Cleanup();
    }
    UiModel model;
    Populate(model, protocol);
    model.AddProtocol(history);
    assert(Chat(model) == "alpha"); // Remain on the unrelated Telegram chat.
    input.push_back({"Message contains", 0});
    Text(target.text);
    Key("", "ok");
    Choose("Search results", target.text);
    Choose("Message preview", "Recover message details");
    Choose("Review: Recover message details", "Confirm: Recover message details");
    Key("Synthetic history requested", "cancel");
    Run(model, "global_search");
    assert(Chat(model) == "alpha" && history->historyRequests.size() == 1);
    auto crossChat = history->historyRequests.front()->params;
    assert(crossChat.at("profile") == history->profile && crossChat.at("chatId") == "history-chat");
    assert(crossChat.at("targetMsgId") == target.id && crossChat.at("msgId") == later.id);
    stored.clear();
    assert(MessageCache::GetOneMessage(history->profile, "history-chat", target.id, stored) && !stored.front().isRead);
    const std::map<std::string, std::string> values = {{"profile", history->profile},
      {"chatId", "history-chat"}, {"msgId", target.id}, {"timeSent", "999999999"}}; // Stale UI metadata is not authoritative.
    Key("Synthetic history requested", "cancel");
    model.OnKeyClientActions("local.whatsapp.history", values);
    assert(input.empty() && history->historyRequests.size() == 2);
    const auto& sent = history->historyRequests.back()->params;
    assert(sent.at("msgId") == later.id && sent.at("timeSent") == "12099" && sent.at("isOutgoing") == "1");
    assert(sent.at("targetMsgId") == target.id && sent.at("targetTimeSent") == "10099");
    auto noAnchor = values;
    noAnchor["msgId"] = later.id; noAnchor["timeSent"] = "12099";
    Key("No later cached message", "cancel");
    model.OnKeyClientActions("local.whatsapp.history", noAnchor);
    assert(input.empty() && history->historyRequests.size() == 2);
    auto unloaded = values;
    unloaded["profile"] = "WhatsAppMd_unloaded";
    Key("This WhatsApp account is not loaded", "cancel");
    model.OnKeyClientActions("local.whatsapp.history", unloaded);
    assert(input.empty() && history->historyRequests.size() == 2 && Chat(model) == "alpha");
    model.Cleanup();
    assert(resizeterm(45, 140) != ERR);
  }

  // Native permission checks override the blanket age/ownership assumptions.
  {
    auto editing = std::make_shared<PermissionEditingProtocol>();
    UiModel model;
    Populate(model, editing);
    auto& impl = model.GetImpl();
    auto& message = impl.GetMessages(Profile, "alpha").at("loaded-message");
    message.isOutgoing = true; message.timeSent = 1000;
    impl.ReplaceDraft("Keep this unsent draft");
    impl.SetSelectMessageActive(true); impl.GetMessageOffset(Profile, "alpha") = 0;
    model.KeyHandler(UiKeyConfig::GetKey("edit_msg"));
    assert(editing->checks == 1 && impl.GetEditMessageActive());
    model.KeyHandler(UiKeyConfig::GetKey("cancel"));
    assert(Entry(model) == L"Keep this unsent draft");
    editing->allowed = false;
    Key("Telegram does not allow editing this message.", "ok");
    Run(model, "edit_msg");
    assert(!impl.GetEditMessageActive() && Entry(model) == L"Keep this unsent draft");
    editing->allowed = true;
    message.isOutgoing = false; // E.g. channel posts editable by an authorized admin.
    Run(model, "edit_msg");
    assert(impl.GetEditMessageActive());
    Type(model, L" synthetic amendment");
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    assert(editing->edits.size() == 1 && editing->edits.front()->msgId == "loaded-message");
    assert(Entry(model) == L"Keep this unsent draft");
    editing->whileChecking = [&] { impl.GotoChat({Profile, "beta"}); };
    impl.SetSelectMessageActive(true); impl.GetMessageOffset(Profile, "alpha") = 0;
    model.KeyHandler(UiKeyConfig::GetKey("edit_msg"));
    assert(Chat(model) == "beta" && !impl.GetEditMessageActive());
    assert(impl.GetLocalFeatures().GetDraft({Profile, "alpha"}) == "Keep this unsent draft");
    std::cout << "PASS: old Telegram messages use native permissions, denials preserve drafts, authorized incoming posts edit exact targets, duplicate replies/navigation cannot reopen editors\n";
  }

  // Editing a sent message is a temporary composer mode. Cancel, save, cloud
  // draft loading, navigation and disappearing history must never turn its
  // contents into a new chat's edit or destroy the original unsent draft.
  {
    auto editing = std::make_shared<EditingProtocol>();
    auto other = std::make_shared<EditingProtocol>("WhatsAppMd_offline_edit_test");
    UiModel model;
    Populate(model, editing);
    model.AddProtocol(other);
    auto& impl = model.GetImpl();
    auto originalMessage = impl.GetMessages(Profile, "alpha").at("loaded-message");
    originalMessage.isOutgoing = true;
    originalMessage.timeSent = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
    impl.GetMessages(Profile, "alpha")[originalMessage.id] = originalMessage;
    const std::string originalDraft = "Unsent Unicode draft Ω\nSecond line";
    const int originalCursor = 7;
    impl.ReplaceDraft(originalDraft);
    impl.GetEntryPos() = originalCursor;
    const auto beginEdit = [&]() {
      impl.SetSelectMessageActive(true);
      impl.GetMessageOffset(Profile, "alpha") = 0;
      model.KeyHandler(UiKeyConfig::GetKey("edit_msg"));
      assert(impl.GetEditMessageActive());
      assert(Entry(model) == StrUtil::ToWString(originalMessage.text));
    };
    const auto restored = [&]() {
      assert(!impl.GetEditMessageActive());
      assert(Entry(model) == StrUtil::ToWString(originalDraft));
      assert(impl.GetEntryPos() == originalCursor);
      assert(impl.GetLocalFeatures().GetDraft({Profile, "alpha"}) == originalDraft);
    };

    beginEdit();
    Type(model, L" changed then cancelled");
    model.KeyHandler(UiKeyConfig::GetKey("cancel"));
    restored();
    assert(impl.GetLocalFeatures().Flush());
    { LocalFeatures disk; assert(disk.GetDraft({Profile, "alpha"}) == originalDraft); }

    beginEdit();
    Type(model, L" amended");
    const auto editedText = StrUtil::ToString(Entry(model));
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    assert(editing->edits.size() == 1);
    assert(editing->edits.back()->chatId == "alpha" && editing->edits.back()->msgId == originalMessage.id);
    assert(editing->edits.back()->chatMessage.text == editedText);
    restored();

    beginEdit();
    impl.GetMessages(Profile, "alpha").erase(originalMessage.id);
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    restored();
    assert(editing->edits.size() == 1);
    impl.GetMessages(Profile, "alpha")[originalMessage.id] = originalMessage;
    beginEdit();
    impl.GetMessages(Profile, "alpha")[originalMessage.id].isDeleted = true;
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    restored();
    assert(editing->edits.size() == 1);
    impl.GetMessages(Profile, "alpha")[originalMessage.id] = originalMessage;

    // Emoji display is global. Toggling it during an edit must transform the
    // suspended draft too, preserving its logical cursor through both formats.
    if (!impl.GetEmojiEnabled()) model.KeyHandler(UiKeyConfig::GetKey("toggle_emoji"));
    const std::string textDraft = "Before :smile: after";
    const auto emojiDraft = StrUtil::ToWString(StrUtil::Emojize(textDraft, true));
    assert(emojiDraft != StrUtil::ToWString(textDraft));
    const int emojiCursor = static_cast<int>(StrUtil::ToWString(StrUtil::Emojize("Before :smile:", true)).size());
    impl.ReplaceDraft(StrUtil::ToString(emojiDraft));
    impl.GetEntryPos() = emojiCursor;
    beginEdit();
    model.KeyHandler(UiKeyConfig::GetKey("toggle_emoji"));
    model.KeyHandler(UiKeyConfig::GetKey("cancel"));
    assert(!impl.GetEmojiEnabled() && !impl.GetEditMessageActive());
    assert(Entry(model) == StrUtil::ToWString(textDraft));
    assert(impl.GetEntryPos() == static_cast<int>(std::string("Before :smile:").size()));
    beginEdit();
    model.KeyHandler(UiKeyConfig::GetKey("toggle_emoji"));
    model.KeyHandler(UiKeyConfig::GetKey("cancel"));
    assert(impl.GetEmojiEnabled() && !impl.GetEditMessageActive());
    assert(Entry(model) == emojiDraft && impl.GetEntryPos() == emojiCursor);
    // Saving after a display-mode change also restores the converted draft.
    beginEdit();
    model.KeyHandler(UiKeyConfig::GetKey("toggle_emoji"));
    model.KeyHandler(UiKeyConfig::GetKey("send_msg"));
    assert(editing->edits.size() == 2 && !impl.GetEditMessageActive());
    assert(Entry(model) == StrUtil::ToWString(textDraft));
    assert(impl.GetEntryPos() == static_cast<int>(std::string("Before :smile:").size()));
    model.KeyHandler(UiKeyConfig::GetKey("toggle_emoji"));
    impl.ReplaceDraft(originalDraft);
    impl.GetEntryPos() = originalCursor;
    restored();

    impl.GotoChat({Profile, "beta"});
    impl.ReplaceDraft("Unchanged beta draft");
    impl.GetEntryPos() = 3;
    impl.GotoChat({Profile, "alpha"});
    restored();
    assert(impl.GetLocalFeatures().SetFolder({Profile, "beta"}, "Edit navigation target", true));
    beginEdit();
    Choose("Chat folders", "Edit navigation target");
    Choose("Edit navigation target", "Test beta");
    Run(model, "folders");
    assert(Chat(model) == "beta" && !impl.GetEditMessageActive());
    assert(Entry(model) == L"Unchanged beta draft" && impl.GetEntryPos() == 3);
    impl.SaveEditMessage(); // No stale ID lookup or outgoing request after navigation.
    assert(editing->edits.size() == 2);
    impl.GotoChat({Profile, "alpha"});
    restored();

    assert(impl.GetLocalFeatures().SetDraft({other->profile, "other-chat"}, "Other account draft"));
    beginEdit();
    impl.GotoChat({other->profile, "other-chat"}, true);
    assert(!impl.GetEditMessageActive() && Entry(model) == L"Other account draft");
    impl.GotoChat({Profile, "alpha"});
    restored();

    // Compose replacement is reviewed before navigation. A cancelled review
    // preserves the current editing session as well as both chats' drafts.
    editing->composeTarget = "beta";
    editing->composeText = "Cloud replacement";
    const auto compose = [&](bool review, bool accept) {
      Choose("Search messages across chats", "Account tools");
      Choose("Offline cloud draft", "Load into textbox");
      if (review) Key("This chat already has an unsent draft.", accept ? "ok" : "cancel");
      Run(model, "client_actions");
    };
    beginEdit();
    const auto editingEntry = Entry(model);
    compose(true, false);
    assert(Chat(model) == "alpha" && impl.GetEditMessageActive() && Entry(model) == editingEntry);
    assert(impl.GetLocalFeatures().GetDraft({Profile, "beta"}) == "Unchanged beta draft");
    compose(true, true);
    assert(Chat(model) == "beta" && !impl.GetEditMessageActive() && Entry(model) == L"Cloud replacement");
    impl.GetEntryPos() = 2;
    compose(false, false); // Identical text: neither prompt nor cursor jump.
    assert(Chat(model) == "beta" && Entry(model) == L"Cloud replacement" && impl.GetEntryPos() == 2);
    editing->composeTarget = "empty-new-chat";
    editing->composeText = "First draft";
    compose(false, false); // Empty destination: no destructive replacement.
    assert(Chat(model) == "empty-new-chat" && Entry(model) == L"First draft");

    impl.GotoChat({Profile, "alpha"});
    restored();
    beginEdit();
    impl.ReplaceDraft(originalDraft); // Same-chat compose also exits edit safely.
    restored();
    beginEdit();
    model.Cleanup(); // Shutdown while editing preserves the ordinary draft.
    restored();
    { LocalFeatures disk; assert(disk.GetDraft({Profile, "alpha"}) == originalDraft); }
    assert(editing->edits.size() == 2);
    for (const auto type : editing->requests)
      assert(type != SendMessageRequestType && type != DeleteMessageRequestType && type != MarkMessageReadRequestType);
  }
  {
    UiModel model;
    auto telegram = std::make_shared<FakeProtocol>();
    Populate(model, telegram);
    auto whatsapp = std::make_shared<FakeProtocol>();
    whatsapp->profile = "WhatsAppMd_quote_test";
    model.AddProtocol(whatsapp);
    auto& impl = model.GetImpl();
    impl.GotoChat({whatsapp->profile, "quote-chat"}, true);
    ChatMessage original;
    original.id = "source"; original.senderId = "someone"; original.text = "Original message text";
    impl.GetMessages(whatsapp->profile, "quote-chat")[original.id] = original;
    impl.GetMessageVec(whatsapp->profile, "quote-chat") = {original.id};
    impl.GetMessageOffset(whatsapp->profile, "quote-chat") = 0;
    impl.SetSelectMessageActive(true);
    for (int i = 0; i < 100; ++i) Key(i == 0 ? "Quote:" : "", "backspace");
    Text("Custom quote text"); Key("", "ok");
    Run(model, "edit_reply_quote");
    // Reopening must select the original source, not the snapshot's wire ID.
    Key("Quote:", "ok");
    Run(model, "edit_reply_quote");
    Type(model, L"My actual reply");
    Run(model, "send_msg");
    assert(whatsapp->sentReplies.size() == 1);
    const auto& sent = whatsapp->sentReplies.front();
    assert(sent.text == "My actual reply" && sent.quotedId != "source" && sent.quotedId.rfind("3EB0", 0) == 0);
    assert(sent.quotedText == "Custom quote text" && sent.quotedSender == "someone");
    assert(impl.GetMessages(whatsapp->profile, "quote-chat").at("source").text == original.text);
    model.Cleanup();
    std::cout << "PASS: real quote editor keyboard workflow forwards custom WhatsApp quote as a standalone snapshot to a fake provider; no network send\n";
  }
  {
    UiModel model;
    Populate(model, std::make_shared<FakeProtocol>());
    auto whatsapp = std::make_shared<FakeProtocol>();
    whatsapp->profile = "WhatsAppMd_view_once_test";
    model.AddProtocol(whatsapp);
    auto& impl = model.GetImpl();
    const std::string chat = "view-once";
    impl.GotoChat({whatsapp->profile, chat}, true);
    ChatMessage message;
    message.id = "incoming";
    message.senderId = "sender";
    message.text = "[View once restricted to phone]";
    message.isRead = true;
    message.isOutgoing = false;
    impl.GetMessageVec(whatsapp->profile, chat) = {message.id};
    impl.SetSelectMessageActive(true);
    auto& current = impl.GetMessages(whatsapp->profile, chat)[message.id];
    for (bool attachmentWithoutContent : {false, true})
    {
      current = message;
      if (attachmentWithoutContent)
      {
        current.text = "[View once] caption";
        FileInfo file;
        file.fileStatus = FileStatusNotDownloaded;
        file.filePath = "/no-synthetic-view-once-photo.jpg";
        file.fileType = "image/jpeg";
        file.isViewOnce = true;
        current.fileInfo = ProtocolUtil::FileInfoToHex(file);
      }
      model.ReinitView();
      model.Draw();
      assert(ScreenText().find("Open in WhatsApp on your phone") != std::string::npos);
      assert(ScreenText().find("Ctrl+V to view") == std::string::npos);
      whatsapp->requests.clear();
      Key("WhatsApp did not deliver the media to nchat.", "ok");
      Run(model, "open");
      assert(whatsapp->requests.empty());
    }
    FileInfo delivered;
    delivered.fileStatus = FileStatusNotDownloaded;
    delivered.fileId = "synthetic-media-reference";
    delivered.fileType = "image/jpeg";
    delivered.isViewOnce = true;
    current.fileInfo = ProtocolUtil::FileInfoToHex(delivered);
    model.ReinitView();
    model.Draw();
    assert(ScreenText().find("Ctrl+V to view") != std::string::npos);
    whatsapp->requests.clear();
    Run(model, "open");
    assert(whatsapp->requests == std::vector<MessageType>{DownloadFileRequestType});
    model.Cleanup();
    std::cout << "PASS: Ctrl+V explains phone-only WhatsApp View Once without a provider request and preserves explicit open for delivered media\n";
  }
  TestPresencePollCounts();
  TestWhatsAppPresenceAliases();
  UiKeyConfig::Cleanup();
  UiColorConfig::Cleanup();
  endwin();
  delscreen(terminal);
  fclose(source);
  fclose(output);
  MessageCache::Cleanup();
  UiConfig::Cleanup();
  AppConfig::Cleanup();
  FileUtil::RmDir(root);
  std::cout << "PASS: F2-F6 workflows, persistent drafts, edit cancel/save/navigation/missing-message safety, reviewed cloud-draft replacement and transcription origin; fake protocols only, no real service mutations or device access\n";
}
