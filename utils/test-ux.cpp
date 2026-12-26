// Offline keyboard and interface UX checks, linked with the built nchat target
// objects except main.cpp.o and uicontroller.cpp.o. Input is scripted; the fake
// protocol never contacts a chat service.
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
#include "messagecache.h"
#include "protocolutil.h"
#include "strutil.h"
#include "uicolorconfig.h"
#include "uiconfig.h"
#include "uicontroller.h"
#include "uikeyconfig.h"
#include "uicommandpalette.h"
#include "uimodel.h"
#include "uihistoryview.h"
#include "uilistview.h"
#include "uitopview.h"
#include "uiview.h"
#include "status.h"

namespace {
const std::string Profile = "Telegram_offline_ux_test";
struct Step { std::string screen; wint_t key; };
std::deque<Step> input;
int waits = 0;

// Screen contents as UTF-8, one line per terminal row.
std::string ScreenText()
{
  std::wstring text;
  for (int y = 0; y < LINES; ++y)
  {
    for (int x = 0; x < COLS; ++x)
    {
      cchar_t cell;
      wchar_t wch[CCHARW_MAX + 1] = { 0 };
      attr_t attrs = 0;
      short pair = 0;
      if ((mvwin_wch(curscr, y, x, &cell) != ERR) &&
          (getcchar(&cell, wch, &attrs, &pair, nullptr) != ERR) && (wch[0] != 0))
      {
        text += wch[0];
      }
      else
      {
        text += L' ';
      }
    }
    text += L'\n';
  }
  return StrUtil::ToString(text);
}

std::string Row(int p_Y)
{
  const std::string text = ScreenText();
  size_t start = 0;
  for (int y = 0; y < p_Y; ++y) start = text.find('\n', start) + 1;
  return text.substr(start, text.find('\n', start) - start);
}

bool OnScreen(const std::string& p_Text) { return ScreenText().find(p_Text) != std::string::npos; }

void Key(const std::string& screen, const std::string& name)
{
  input.push_back({ screen, static_cast<wint_t>(UiKeyConfig::GetKey(name)) });
}

void RawKey(const std::string& screen, wint_t key) { input.push_back({ screen, key }); }

struct FakeProtocol : Protocol
{
  std::vector<std::shared_ptr<RequestMessage>> requests;
  std::string profile = Profile;
  std::string GetProfileId() const override { return profile; }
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
  void SendRequest(std::shared_ptr<RequestMessage> request) override { requests.push_back(request); }
  int Count(MessageType p_Type) const
  {
    int count = 0;
    for (const auto& request : requests) count += (request->GetMessageType() == p_Type);
    return count;
  }
};

ChatMessage Message(const std::string& p_Id, const std::string& p_Sender, const std::string& p_Text,
                    int64_t p_Time, bool p_IsRead, bool p_IsOutgoing = false)
{
  ChatMessage message;
  message.id = p_Id;
  message.senderId = p_Sender;
  message.text = p_Text;
  message.timeSent = p_Time;
  message.isRead = p_IsRead;
  message.isOutgoing = p_IsOutgoing;
  return message;
}

void Populate(UiModel& model, const std::shared_ptr<FakeProtocol>& protocol)
{
  model.AddProtocol(protocol);
  model.Init();
  auto contacts = std::make_shared<NewContactsNotify>(protocol->profile);
  for (const auto& id : { "alpha", "beta" })
  {
    ContactInfo contact;
    contact.id = id;
    contact.name = std::string("Test ") + id;
    contacts->contactInfos.push_back(contact);
  }
  model.MessageHandler(contacts);
  auto chats = std::make_shared<NewChatsNotify>(protocol->profile);
  chats->success = true;
  for (const auto& id : { "alpha", "beta" })
  {
    ChatInfo chat;
    chat.id = id;
    chat.lastMessageTime = std::string(id) == "alpha" ? 2000 : 1000;
    chats->chatInfos.push_back(chat);
  }
  model.MessageHandler(chats);
  auto messages = std::make_shared<NewMessagesNotify>(protocol->profile);
  messages->success = true;
  messages->chatId = "alpha";
  messages->cached = true;
  messages->chatMessages = { Message("m1", "alpha", "First synthetic message", 1000, true),
                             Message("m2", "self", "Second synthetic message", 2000, true, true) };
  model.MessageHandler(messages);
}

std::wstring Entry(UiModel& model) { return model.GetEntryStrLocked(); }
void Type(UiModel& model, const std::wstring& text)
{
  for (const auto c : text) model.KeyHandler(c);
}
void Draw(UiModel& model)
{
  model.GetImpl().UpdateHelp();
  model.GetImpl().m_View->Draw();
}

void TestKeyDisplay()
{
  assert(UiKeyConfig::GetKeyNameDisplay("KEY_F2") == "F2");
  assert(UiKeyConfig::GetKeyNameDisplay("KEY_F12") == "F12");
  assert(UiKeyConfig::GetKeyNameDisplay("KEY_CTRLX") == "^X");
  assert(UiKeyConfig::GetKeyNameDisplay("KEY_HOME") == "Home");
  assert(UiKeyConfig::GetKeyNameDisplay("KEY_NONE").empty());
#if defined(__APPLE__)
  assert(UiKeyConfig::GetKeyNameDisplay("\\33\\163") == "\xe2\x8c\xa5S");             // ⌥S
  assert(UiKeyConfig::GetKeyNameDisplay("\\33\\123") == "\xe2\x8c\xa5\xe2\x87\xa7S"); // ⌥⇧S
  assert(UiKeyConfig::GetKeyNameDisplay("\\33\\57") == "\xe2\x8c\xa5/");              // ⌥/
#endif
  assert(UiKeyConfig::GetKeyDisplay("client_actions") == "F2");
}

void TestTextKeys()
{
  assert(UiKeyConfig::IsTextKey('a'));
  assert(UiKeyConfig::IsTextKey(0x4e2d));  // CJK text stays typeable
  assert(UiKeyConfig::IsTextKey(0x1f600)); // emoji
  assert(!UiKeyConfig::IsTextKey(27));
  assert(!UiKeyConfig::IsTextKey(UiKeyConfig::GetOffsettedKeyCode(KEY_F(7), true)));
  assert(!UiKeyConfig::IsTextKey(UiKeyConfig::GetKey("react"))); // reserved Alt sequence
}

void TestUnboundKeysAreIgnored(UiModel& model)
{
  model.KeyHandler(UiKeyConfig::GetOffsettedKeyCode(KEY_F(10), true));
  model.KeyHandler(UiKeyConfig::GetOffsettedKeyCode(KEY_IC, true));
  assert(Entry(model).empty());
  Type(model, L"hi");
  assert(Entry(model) == L"hi");
  model.KeyHandler(UiKeyConfig::GetOffsettedKeyCode(KEY_F(11), true));
  assert(Entry(model) == L"hi");
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  assert(Entry(model).empty());
  model.KeyHandler(UiKeyConfig::GetKey("cancel")); // restore, then clear for later tests
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
}

void TestEscapeAndCancel(UiModel& model)
{
  auto& impl = model.GetImpl();
  Type(model, L"draft");
  model.KeyHandler(UiKeyConfig::GetKey("escape")); // nothing to cancel: keep draft
  assert(Entry(model) == L"draft");

  // Enter select mode from the start of the draft, then Escape leaves it.
  for (int i = 0; i < 5; ++i) model.KeyHandler(UiKeyConfig::GetKey("left"));
  model.KeyHandler(UiKeyConfig::GetKey("up"));
  assert(impl.GetSelectMessageActive());
  model.KeyHandler(UiKeyConfig::GetKey("escape"));
  assert(!impl.GetSelectMessageActive());
  assert(Entry(model) == L"draft");

  // Ctrl-C in select mode leaves selection instead of clearing the draft.
  model.KeyHandler(UiKeyConfig::GetKey("up"));
  assert(impl.GetSelectMessageActive());
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  assert(!impl.GetSelectMessageActive());
  assert(Entry(model) == L"draft");

  // Escape closes a list dialog without choosing anything.
  const std::string chat = model.GetCurrentChatLocked().second;
  Key("Go to Chat", "escape");
  model.KeyHandler(UiKeyConfig::GetKey("goto_chat"));
  assert(input.empty());
  assert(model.GetCurrentChatLocked().second == chat);
  assert(Entry(model) == L"draft");

  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  assert(Entry(model).empty());
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
}

void TestLineNavigation(UiModel& model)
{
  auto& impl = model.GetImpl();
  const std::string profile = model.GetCurrentChatLocked().first;
  const std::string chat = model.GetCurrentChatLocked().second;
  auto pos = [&]() { return impl.m_EntryPos[profile][chat]; };

  Type(model, L"one\ntwo words");
  assert(pos() == 13);
  model.KeyHandler(UiKeyConfig::GetKey("begin_line_alt")); // ^B, which Screen leaves alone
  assert(pos() == 4);
  model.KeyHandler(UiKeyConfig::GetKey("end_line"));
  assert(pos() == 13);
  model.KeyHandler(UiKeyConfig::GetKey("home")); // start of line
  assert(pos() == 4);
  assert(!impl.GetSelectMessageActive());
  model.KeyHandler(UiKeyConfig::GetKey("home")); // already there: nothing else happens
  assert(pos() == 4);
  model.KeyHandler(UiKeyConfig::GetKey("end")); // end of line
  assert(pos() == 13);
  model.KeyHandler(UiKeyConfig::GetKey("end")); // already there: draft and history untouched
  assert(pos() == 13 && Entry(model) == L"one\ntwo words");

  // Option-<, Option-> and F9 move through history, never the cursor.
  impl.SetSelectMessageActive(true);
  model.KeyHandler(UiKeyConfig::GetKey("history_newest"));
  assert(!impl.GetSelectMessageActive());
  assert(pos() == 13);
  impl.SetSelectMessageActive(true);
  assert(UiKeyConfig::GetKeyDisplay("history_newest_alt") == "F9");
  model.KeyHandler(UiKeyConfig::GetKey("history_newest_alt"));
  assert(!impl.GetSelectMessageActive());
  assert(pos() == 13);

  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));

  // With an empty draft, Home/End do nothing at all: no full-history load.
  assert(Entry(model).empty());
  model.KeyHandler(UiKeyConfig::GetKey("home"));
  model.KeyHandler(UiKeyConfig::GetKey("end"));
  assert(!impl.m_HomeFetchAll && !impl.GetSelectMessageActive());
  assert(impl.m_MessageOffset[profile][chat] == 0);
}

void TestModeIndicator(UiModel& model)
{
  auto& impl = model.GetImpl();
  assert(impl.GetModeTag().empty() && impl.GetModeContext().empty());
  model.KeyHandler(UiKeyConfig::GetKey("up")); // empty draft: selects the newest message
  assert(impl.GetModeTag() == "[SELECT]");
  // The newest message is our own; one more step selects the contact's.
  assert(impl.GetModeContext().find("Reply to you") != std::string::npos);
  model.KeyHandler(UiKeyConfig::GetKey("up"));
  const std::string context = impl.GetModeContext();
  assert(context.find("Reply to Test alpha") != std::string::npos);
  assert(context.find("First synthetic message") != std::string::npos);
  // Short snippets for narrow status bars; an edited quote is named first.
  assert(impl.GetModeContext(8).find("First s") != std::string::npos);
  assert(impl.GetModeContext(8).find("synthetic message") == std::string::npos);
  impl.m_ReplyQuotes[model.GetCurrentChatLocked()] = { "m1", "Custom quote" };
  assert(impl.GetModeContext(8).find("Reply to Test alpha (edited quote): ") != std::string::npos);
  impl.m_ReplyQuotes.erase(model.GetCurrentChatLocked());
  Draw(model);
  // The target is in the status bar, above the message box; the box keeps
  // all of its rows for typing.
  const int statusRow = LINES - 1 /*help*/ - model.GetImpl().m_View->m_EntryHeight - 1;
  assert(Row(statusRow).find("[SELECT]") != std::string::npos);
  assert(Row(statusRow).find("Reply to Test alpha") != std::string::npos);
  assert(Row(statusRow + 1).find("Reply to") == std::string::npos);
  model.KeyHandler(UiKeyConfig::GetKey("escape"));
  assert(impl.GetModeTag().empty());
  Draw(model);
  assert(!OnScreen("Reply to Test alpha"));
}

void AddIncoming(UiModel& model, const std::string& p_Id, int64_t p_Time)
{
  auto messages = std::make_shared<NewMessagesNotify>(Profile);
  messages->success = true;
  messages->chatId = "alpha";
  messages->chatMessages = { Message(p_Id, "alpha", "Unread synthetic " + p_Id, p_Time, false) };
  model.MessageHandler(messages);
}

void TestReadReceiptsMode(UiModel& model, FakeProtocol& protocol)
{
  auto& impl = model.GetImpl();
  assert(impl.m_ReadReceipts); // default: send receipts as before
  model.KeyHandler(UiKeyConfig::GetKey("toggle_read_receipts"));
  assert(!impl.m_ReadReceipts && !UiConfig::GetBool("read_receipts"));

  const int before = protocol.Count(MarkMessageReadRequestType);
  AddIncoming(model, "u1", 3000);
  Draw(model);
  model.KeyHandler(UiKeyConfig::GetKey("end"));
  Draw(model);
  assert(protocol.Count(MarkMessageReadRequestType) == before);
  assert(!impl.m_Messages[Profile]["alpha"]["u1"].isRead);
  assert(impl.GetModeTag().find("RECEIPTS OFF: F8 marks loaded messages read") != std::string::npos);
  assert(OnScreen("[RECEIPTS OFF: F8 marks loaded messages read]"));

  model.KeyHandler(UiKeyConfig::GetKey("mark_read"));
  assert(protocol.Count(MarkMessageReadRequestType) == before + 1);
  assert(impl.m_Messages[Profile]["alpha"]["u1"].isRead);
  assert(impl.GetModeTag() == "[RECEIPTS OFF]");

  // Back on: what is on screen is marked read when drawn, as before.
  model.KeyHandler(UiKeyConfig::GetKey("toggle_read_receipts"));
  assert(impl.m_ReadReceipts && UiConfig::GetBool("read_receipts"));
  AddIncoming(model, "u2", 4000);
  Draw(model);
  assert(protocol.Count(MarkMessageReadRequestType) == before + 2);
  assert(impl.GetModeTag().empty());
}

void TestCommandPalette(UiModel& model, FakeProtocol& protocol)
{
  auto& impl = model.GetImpl();
  // Every command names a real key.conf action (or a palette-only one), and
  // has a default key, so none is silently left out of the list.
  for (const auto& command : UiCommands())
  {
    if ((command.action == "select_message") || (command.action == "toggle_top")) continue;
    assert(!UiKeyConfig::GetStr(command.action).empty());
    assert(!UiKeyConfig::GetKeyDisplay(command.action).empty());
  }

  // Titles follow the mode, so the palette says what Enter will do.
  const UiCommand send = UiCommands().front();
  assert(send.action == "send_msg");
  assert(UiCommandTitle(send, false, false) == "Send message");
  assert(UiCommandTitle(send, true, false) == "Reply to selected message");
  assert(UiCommandTitle(send, false, true) == "Save edit");
  assert(UiCommandNeedsConfirm("send_msg") && UiCommandNeedsConfirm("quit"));
  assert(!UiCommandNeedsConfirm("goto_chat"));

  // F1 then Enter, or F1 then Right, never runs anything: the first row is a
  // hint. The draft stays and nothing is sent.
  Type(model, L"keep me");
  const int sends = protocol.Count(SendMessageRequestType);
  RawKey("Type to search", UiKeyConfig::GetKey("ok"));
  RawKey("", UiKeyConfig::GetKey("right"));
  RawKey("", UiKeyConfig::GetKey("escape"));
  model.KeyHandler(UiKeyConfig::GetKey("command_palette"));
  assert(input.empty());
  assert(Entry(model) == L"keep me");
  assert(protocol.Count(SendMessageRequestType) == sends);

  // Choosing Send asks first; saying no keeps the draft.
  RawKey("Commands and keys", 0);
  for (const char c : std::string("send message")) RawKey("", (wint_t)c);
  RawKey("Send message", UiKeyConfig::GetKey("ok"));
  RawKey("Send this message to Test alpha?", UiKeyConfig::GetKey("escape"));
  model.KeyHandler(UiKeyConfig::GetKey("command_palette"));
  assert(input.empty());
  assert(Entry(model) == L"keep me");
  assert(protocol.Count(SendMessageRequestType) == sends);
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));

  // Searching by a synonym finds the command and shows its live key.
  RawKey("Commands and keys", 0);
  for (const char c : std::string("receipts seen")) RawKey("", (wint_t)c);
  RawKey("Read receipts / message info", UiKeyConfig::GetKey("escape"));
  model.KeyHandler(UiKeyConfig::GetKey("command_palette"));
  assert(input.empty());

  // Running a command from the palette: "line start" moves the cursor.
  Type(model, L"abc");
  RawKey("Commands and keys", 0);
  for (const char c : std::string("start of line")) RawKey("", (wint_t)c);
  RawKey("^B", UiKeyConfig::GetKey("ok"));
  model.KeyHandler(UiKeyConfig::GetKey("command_palette"));
  assert(input.empty());
  assert(impl.m_EntryPos[Profile]["alpha"] == 0);

  // Message commands say they need a selection until one exists.
  RawKey("Commands and keys", 0);
  for (const char c : std::string("react")) RawKey("", (wint_t)c);
  // Enter on it keeps the palette open instead of closing and doing nothing.
  RawKey("(select a message first)", UiKeyConfig::GetKey("ok"));
  RawKey("(select a message first)", UiKeyConfig::GetKey("escape"));
  model.KeyHandler(UiKeyConfig::GetKey("command_palette"));
  assert(input.empty());

  // "Select a message" works from the palette and keeps the draft.
  RawKey("Commands and keys", 0);
  for (const char c : std::string("select a message")) RawKey("", (wint_t)c);
  RawKey("Select a message", UiKeyConfig::GetKey("ok"));
  model.KeyHandler(UiKeyConfig::GetKey("command_palette"));
  assert(impl.GetSelectMessageActive());
  assert(Entry(model) == L"abc");
  model.KeyHandler(UiKeyConfig::GetKey("escape"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
  model.KeyHandler(UiKeyConfig::GetKey("cancel"));
}

void TestChatList(UiModel& model)
{
  assert(UiListView::ServiceMarker("WhatsAppMd_+1") == "W");
  assert(UiListView::ServiceMarker("Telegram_+1") == "T");
  const int64_t nowMs = (int64_t)time(nullptr) * 1000;
  const std::string today = UiListView::ShortTime(nowMs);
  assert(today.size() == 5 && today[2] == ':');
  assert(UiListView::ShortTime(nowMs - 3LL * 24 * 3600 * 1000).size() == 3); // weekday
  assert(UiListView::ShortTime(0).empty());

  // 160 columns: the automatic width is wider than the configured 14.
  assert(model.GetImpl().m_View->GetEffectiveListWidth() == 22);
  Draw(model);
  // Unread chat gets the indicator before its time; names have room.
  assert(OnScreen("Test alpha"));
  assert(OnScreen("Test beta"));
  if (getenv("UX_DUMP")) std::cerr << ScreenText();
}

void TestPerAccountStatus()
{
  assert(UiTopView::AccountLabel("WhatsAppMd_+1") == "WA");
  assert(UiTopView::AccountLabel("Telegram_+1") == "TG");

  const std::string whatsapp = "WhatsAppMd_offline_ux_test";
  MessageCache::AddProfile(whatsapp, false, 1, false, false);
  auto telegram = std::make_shared<FakeProtocol>();
  auto wa = std::make_shared<FakeProtocol>();
  wa->profile = whatsapp;
  UiModel model;
  model.AddProtocol(wa);
  Populate(model, telegram);
  Status::Set(Profile, Status::FlagOnline);
  Status::Clear(whatsapp, Status::FlagOnline);
  Status::Set(whatsapp, Status::FlagOffline);
  model.GetImpl().m_View->Draw();
  const std::string top = Row(0);
  // Full names right after the app name; the offline account comes first.
  assert(top.find(" nchat  WhatsApp Offline \xc2\xb7 Telegram Online") == 0);
  model.Cleanup();

  // Narrow bars fall back to WA/TG, then trim; never a negative pad.
  std::vector<std::pair<int, int>> spans;
  const std::vector<std::pair<std::string, uint32_t>> accounts = {
    { "Telegram_x", Status::FlagOnline }, { "WhatsAppMd_x", Status::FlagOffline } };
  assert(UiTopView::LayoutAccounts(accounts, 200, spans) == L"WhatsApp Offline \x00B7 Telegram Online");
  assert(spans.size() == 1 && spans[0].first == 0 && spans[0].second == 16);
  assert(UiTopView::LayoutAccounts(accounts, 22, spans) == L"WA Offline \x00B7 TG Online");
  assert(StrUtil::WStringWidth(UiTopView::LayoutAccounts(accounts, 5, spans)) <= 5);
  assert(UiTopView::LayoutAccounts(accounts, -3, spans).empty());
  assert(UiTopView::IsAccountAlert(Status::FlagOnline | Status::FlagConnecting));
  assert(!UiTopView::IsAccountAlert(Status::FlagOnline | Status::FlagSyncing));
}

void TestHistoryDividers()
{
  const int64_t day = 24LL * 3600 * 1000;
  const int64_t now = (int64_t)time(nullptr) * 1000;
  assert(UiHistoryView::DividerText(now, now - 60000, false, now).empty() ||
         UiHistoryView::DividerText(now, now - 60000, false, now) == "Today"); // only if minute crossed midnight
  assert(UiHistoryView::DividerText(now, now - 2 * day, false, now) == "Today");
  assert(UiHistoryView::DividerText(now - day, now - 3 * day, false, now) == "Yesterday");
  const std::string older = UiHistoryView::DividerText(now - 4 * day, now - 9 * day, false, now);
  assert(!older.empty() && older != "Today" && older != "Yesterday");
  assert(UiHistoryView::DividerText(now, now, true, now) == "New messages");
  assert(UiHistoryView::DividerText(now, now - 2 * day, true, now) == "New messages \xc2\xb7 Today");
  assert(UiHistoryView::DividerText(0, 0, false, now).empty());

  // In a chat: an older message from days ago gets a date row, and unread
  // messages present when the chat opened get a "New messages" row.
  auto protocol = std::make_shared<FakeProtocol>();
  UiModel model;
  model.AddProtocol(protocol);
  model.Init();
  auto contacts = std::make_shared<NewContactsNotify>(Profile);
  ContactInfo contact;
  contact.id = "gamma";
  contact.name = "Test gamma";
  contacts->contactInfos.push_back(contact);
  model.MessageHandler(contacts);
  auto chats = std::make_shared<NewChatsNotify>(Profile);
  chats->success = true;
  ChatInfo chat;
  chat.id = "gamma";
  chat.lastMessageTime = now;
  chats->chatInfos.push_back(chat);
  model.MessageHandler(chats);
  auto messages = std::make_shared<NewMessagesNotify>(Profile);
  messages->success = true;
  messages->chatId = "gamma";
  messages->cached = true;
  messages->chatMessages = { Message("g1", "gamma", "Old read message", now - 3 * day, true),
                             Message("g2", "gamma", "Fresh unread message", now - 1000, false) };
  model.MessageHandler(messages);
  Draw(model);
  assert(OnScreen("New messages"));
  assert(OnScreen("Today"));
  if (getenv("UX_DUMP2")) std::cerr << ScreenText();
  // Drawing marked the message read; the divider stays where it was.
  Draw(model);
  assert(OnScreen("New messages"));
  model.Cleanup();
}

void TestHelpShowsFunctionKeys(UiModel& model)
{
  Draw(model);
  // All help pages together must mention the fork's F-key panels.
  std::string pages;
  for (int i = 0; i < 12; ++i)
  {
    pages += Row(LINES - 1) + "\n";
    model.KeyHandler(UiKeyConfig::GetKey("other_commands_help"));
    Draw(model);
  }
  assert(pages.find("F1 All commands") != std::string::npos);
  assert(pages.find("F2 Tools") != std::string::npos);
  assert(pages.find("F3 Search all") != std::string::npos);
  assert(pages.find("F7 Receipts on/off") != std::string::npos);
  assert(pages.find("^X Send") != std::string::npos);
  assert(pages.find("^B Line start") != std::string::npos);
  assert(pages.find("^E Line end") != std::string::npos);
  assert(pages.find("F9 Newest") != std::string::npos);
  assert(pages.find("JumpUnrd") == std::string::npos); // no cryptic labels left

  // At 160 columns the default hints fit on one line, so there are no pages.
  // The F1 hint is on every page, even when the bar has to page.
  assert(Row(LINES - 1).find("F1 All commands") != std::string::npos);

  // Select mode shows message actions and how to leave.
  model.KeyHandler(UiKeyConfig::GetKey("up"));
  Draw(model);
  assert(Row(LINES - 1).find("^X Reply") != std::string::npos);
  assert(Row(LINES - 1).find("Esc Done") != std::string::npos);
  model.KeyHandler(UiKeyConfig::GetKey("escape"));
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
  if (!next.screen.empty() && !OnScreen(next.screen))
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
  std::setlocale(LC_ALL, "");
  char temp[] = "/tmp/nchat-ux.XXXXXX";
  const auto root = mkdtemp(temp);
  assert(root);
  FileUtil::SetApplicationDir(root);
  FileUtil::InitTempDir();
  setenv("NCHAT_NO_AUTO_SELECT", "1", 1);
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
  UiConfig::SetNum("presence_poll_enabled", 0);
  MessageCache::Init();
  MessageCache::AddProfile(Profile, false, 1, false, false);

  FILE* output = tmpfile();
  FILE* source = tmpfile();
  assert(output && source);
  SCREEN* terminal = newterm("xterm-256color", output, source);
  assert(terminal);
  set_term(terminal);
  assert(resizeterm(40, 160) != ERR);
  UiColorConfig::Init();
  UiKeyConfig::Init(false);

  TestKeyDisplay();
  TestTextKeys();
  {
    auto protocol = std::make_shared<FakeProtocol>();
    UiModel model;
    Populate(model, protocol);
    TestUnboundKeysAreIgnored(model);
    TestHelpShowsFunctionKeys(model);
    TestEscapeAndCancel(model);
    TestLineNavigation(model);
    TestModeIndicator(model);
    TestReadReceiptsMode(model, *protocol);
    TestCommandPalette(model, *protocol);
    TestChatList(model);
    model.Cleanup();
  }
  TestPerAccountStatus();
  TestHistoryDividers();

  endwin();
  delscreen(terminal);
  MessageCache::Cleanup();
  std::string cleanup = std::string("rm -rf '") + root + "'";
  assert(system(cleanup.c_str()) == 0);
  std::cout << "ux tests passed\n";
  return 0;
}
