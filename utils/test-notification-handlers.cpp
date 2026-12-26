// Link the actual application objects, replacing only terminal drawing.
// No providers are registered: these tests cannot send messages/read receipts.
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stack>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <sstream>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cassert>
#include <cstring>
#include <clocale>
#include <iostream>
#include <fstream>
#include <glob.h>
#include <sqlite_modern_cpp.h>
#include "protocol.h"
#include "protocolutil.h"
#include "apputil.h"
#include "owned_mutex.h"
#define private public
#include "messagecache.h"
#include "../src/uimodel.h"
#include "../src/uihistoryview.h"
#include "../src/uilistview.h"
#include "../src/uilistborderview.h"
#include "../src/uientryview.h"
#include "../src/uistatusview.h"
#undef private
#include "../src/uiview.h"
#include "../src/uiconfig.h"
#include "../src/uicontroller.h"
#include "fileutil.h"
#include "status.h"
#include "../src/terminalbadge.h"
#include "test-message-info-dialog.h"
#include "sysutil.h"
#include "../src/presencecontacts.h"

// Do not run the real thumbnail helper against the user's terminal in UI tests.
static std::vector<std::string> thumbnailCommands;
bool SysUtil::RunCommand(const std::string& command, std::string* output)
{
  assert(command == "nchat-thumbnails" || command.rfind("nchat-thumbnails ", 0) == 0);
  thumbnailCommands.push_back(command);
  if (output) *output = "8";
  return true;
}

static int bells = 0, clears = 0;
static bool badgeVisible = false, badgeWriteFails = false;
static bool liveDock = false;
class ModalReadProtocol : public ReceiptTestProtocol
{
public:
  int reads = 0;
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    assert(request->GetMessageType() == MarkMessageReadRequestType);
    ++reads;
  }
};
UiView::UiView(UiModel*) {}
UiView::~UiView() {}
void UiView::TerminalBell() { ++bells; }
void UiView::ClearTerminalBadge() { ++clears; badgeVisible = false; }
bool UiView::SyncTerminalBadge(bool active)
{
  if (badgeWriteFails) return false;
  if (liveDock && !SetKittyBadge(active)) return false;
  badgeVisible = active;
  if (active) ++bells; else ++clears;
  return true;
}
void UiView::Init() {}
void UiView::Draw() {}
#define DIRTY(name) void UiView::name(bool) {}
DIRTY(SetListDirty) DIRTY(SetStatusDirty) DIRTY(SetHistoryDirty)
DIRTY(SetHelpDirty) DIRTY(SetEntryDirty)
#define TOGGLE(name) void UiView::Set##name(bool) {} bool UiView::Get##name() { return true; }
TOGGLE(EmojiEnabled) TOGGLE(TopEnabled) TOGGLE(HelpEnabled) TOGGLE(ListEnabled)
int UiView::GetHistoryShowCount() { return 20; }
int UiView::GetHistoryLines() { return 30; }
int UiView::GetEntryWidth() { return 80; }
int UiView::GetScreenWidth() { return 100; }
int UiView::GetScreenHeight() { return 40; }
void UiView::DecreaseListWidth() {}
void UiView::IncreaseListWidth() {}

static void incoming(UiModel::Impl& model, const std::string& id,
                     const std::string& text = "hello", bool cached = false,
                     const std::string& profile = "tg", const std::string& chat = "chat", bool hasMention = false)
{
  model.m_ConnectTime[profile] = 1;
  model.m_ChatInfos[profile][chat].id = chat;
  auto event = std::make_shared<NewMessagesNotify>(profile);
  event->success = true; event->chatId = chat; event->cached = cached;
  ChatMessage message;
  static int64_t timestamp = 100;
  message.id = id; message.text = text; message.timeSent = ++timestamp;
  message.isOutgoing = false;
  message.hasMention = hasMention;
  event->chatMessages.push_back(message);
  model.MessageHandler(event);
}

static void read(UiModel::Impl& model, const std::string& id, const std::string& through = "",
                 const std::string& profile = "tg", const std::string& chat = "chat")
{
  auto event = std::make_shared<NewMessageStatusNotify>(profile);
  event->chatId = chat; event->msgId = id; event->readThroughId = through; event->isRead = true;
  model.MessageHandler(event);
}

class HistoricalTestProtocol : public ReceiptTestProtocol
{
public:
  std::vector<MessageType> requests;
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    requests.push_back(request->GetMessageType()); // Record only; never reaches a service.
  }
};

class PresenceTestProtocol : public HistoricalTestProtocol
{
public:
  bool whatsapp = true;
  std::vector<bool> availability;
  void SendRequest(std::shared_ptr<RequestMessage> request) override
  {
    HistoricalTestProtocol::SendRequest(request);
    if (request->GetMessageType() == SetStatusRequestType)
      availability.push_back(std::static_pointer_cast<SetStatusRequest>(request)->isOnline);
  }
  bool HasFeature(ProtocolFeature feature) const override
  { return whatsapp && feature == FeaturePresenceRequiresOnline; }
  bool IsGroupChat(const std::string&) const override { return false; }
};

// Advertises background presence polling and filters groups/self by id, so
// the production candidate-selection path can be exercised end to end.
class PollTestProtocol : public HistoricalTestProtocol
{
public:
  bool HasFeature(ProtocolFeature feature) const override
  { return feature == FeatureBackgroundPresencePoll; }
  bool IsGroupChat(const std::string& p_ChatId) const override
  { return p_ChatId.rfind("group", 0) == 0; }
  std::string GetSelfId() const override { return "selfchat"; }
};

static void TestPresenceStatus()
{
  AppConfig::Init(); // Date rendering uses the real timestamp-format setting.
  const std::string profile = "WhatsAppMd_presence_test", peer = "15550002@s.whatsapp.net";
  UiModel::Impl model(nullptr);
  auto protocol = std::make_shared<PresenceTestProtocol>();
  model.m_CurrentChat = {profile, peer};
  model.m_ChatVec = {model.m_CurrentChat, {profile, "other@s.whatsapp.net"}};
  model.m_CurrentChatIndex = 0;
  model.RequestUserStatusCurrentChat(); // A missing provider must not poison later requests.
  model.m_Protocols[profile] = protocol;
  model.RequestUserStatusCurrentChat();
  model.RequestUserStatusCurrentChat();
  assert(protocol->requests.size() == 2); // Reopening renews a dropped/expired subscription.
  model.RequestUserStatusNextChat();
  assert(protocol->requests.size() == 2); // No WhatsApp background prefetch.
  protocol->requests.clear();
  model.SetStatusOnline(profile, true);
  assert((protocol->requests == std::vector<MessageType>{SetStatusRequestType, GetStatusRequestType}));
  auto reconnect = std::make_shared<ConnectNotify>(profile);
  reconnect->success = true; reconnect->isReconnect = true;
  UiConfig::SetBool("online_status_dynamic", true);
  protocol->requests.clear();
  model.MessageHandler(reconnect);
  assert((protocol->requests == std::vector<MessageType>{SetStatusRequestType, GetStatusRequestType}));
  // No all-chat/contact refetch or read request on automatic reconnect.
  protocol->requests.clear();
  UiConfig::SetBool("presence_keep_available", false);
  model.m_TerminalActive = false;
  model.MessageHandler(reconnect);
  assert((protocol->requests == std::vector<MessageType>{SetStatusRequestType}));
  assert(!protocol->availability.back());
  reconnect->isReconnect = false;
  protocol->requests.clear();
  model.MessageHandler(reconnect);
  assert((protocol->requests == std::vector<MessageType>{GetChatsRequestType, GetContactsRequestType, SetStatusRequestType}));
  assert(!protocol->availability.back()); // First login while in the background is also away.
  // Presence history keeps WhatsApp available in the background: it only
  // receives contact presence while announced available.
  UiConfig::SetBool("presence_keep_available", true);
  reconnect->isReconnect = true;
  model.MessageHandler(reconnect);
  assert(protocol->availability.back());
  model.m_TerminalActive = true;
  model.SetTerminalActive(false); // Focus loss keeps WhatsApp available.
  assert(protocol->availability.back());
  protocol->whatsapp = false; // Telegram still follows focus.
  model.SetTerminalActive(true);
  model.SetTerminalActive(false);
  assert(!protocol->availability.back());
  protocol->whatsapp = true;
  reconnect->isReconnect = false;
  model.m_TerminalActive = true;
  UiConfig::SetBool("online_status_dynamic", false);
  auto status = std::make_shared<ReceiveStatusNotify>(profile);
  status->userId = peer; status->isOnline = false; status->timeSeen = 1793872800000;
  model.MessageHandler(status);
  const auto lastSeen = model.GetChatStatus(profile, peer);
  assert(lastSeen.find("last seen ") != std::string::npos && lastSeen.find("unavailable") == std::string::npos);
  status->isOnline = true; status->timeSeen = TimeSeenNone;
  model.MessageHandler(status);
  assert(model.GetChatStatus(profile, peer) == " (online)");
  model.SetStatusOnline(profile, false);
  assert(model.m_UserTimeSeen[profile][peer] == 1793872800000); // Our focus loss cannot invent a peer date.
  assert(model.GetChatStatus(profile, peer) == lastSeen);
  status->isOnline = false; // Hidden/unknown offline update clears an old timestamp.
  model.MessageHandler(status);
  assert(model.m_UserTimeSeen[profile].count(peer) == 0);
  assert(model.GetChatStatus(profile, peer) == " (last seen unavailable)");
  status->timeSeen = 1793872900000;
  model.MessageHandler(status);
  assert(model.m_UserTimeSeen[profile][peer] == 1793872900000);
  protocol->whatsapp = false; // Telegram subscriptions and labels retain their behavior.
  protocol->requests.clear();
  model.RequestUserStatusCurrentChat(); model.RequestUserStatusCurrentChat();
  assert(protocol->requests.size() == 1);
  assert(model.GetChatStatus(profile, peer).find(" (seen ") == 0);
  UiModel::Impl second(nullptr);
  second.m_Protocols[profile] = protocol;
  second.RequestUserStatus({profile, peer});
  assert(protocol->requests.size() == 2); // The guard belongs to the model, not the process.
  std::cout << "PASS: WhatsApp presence refresh on chat/focus, supplied last-seen rendering, hidden timestamps, and Telegram isolation\n";
}

static void TestPresenceAvailabilityTimer()
{
  const std::string profile = "WhatsAppMd_presence_refresh";
  const std::string telegram = "Telegram_presence_refresh";
  UiConfig::SetBool("online_status_dynamic", true);
  UiConfig::SetBool("presence_keep_available", true);
  UiConfig::SetBool("online_status_share", true);
  UiModel::Impl model(nullptr);
  auto protocol = std::make_shared<PresenceTestProtocol>();
  auto telegramProtocol = std::make_shared<PresenceTestProtocol>();
  telegramProtocol->whatsapp = false;
  model.m_Protocols[profile] = protocol;
  model.m_Protocols[telegram] = telegramProtocol;
  model.m_TerminalActive = false;
  auto reconnect = std::make_shared<ConnectNotify>(profile);
  reconnect->success = true;
  reconnect->isReconnect = true;
  auto announce = std::make_shared<SetStatusNotify>(profile);
  announce->isOnline = true;
  Status::Set(profile, Status::FlagOnline);
  Status::Set(telegram, Status::FlagOnline);
  model.SetStatusOnline(telegram, true);
  telegramProtocol->requests.clear();

  model.MessageHandler(reconnect);
  assert(protocol->availability == std::vector<bool>{true});
  auto& pending = model.m_PresencePoller.m_RefreshSubscriptions;
  model.MessageHandler(announce);
  assert(pending.empty()); // A failed announce does not trigger a resubscribe.
  announce->success = true;
  model.MessageHandler(announce);
  assert(pending.empty()); // Availability sharing alone may run with background polling off.
  UiConfig::SetNum("presence_poll_enabled", 1);
  model.MessageHandler(announce);
  assert(pending.erase(profile) == 1);

  constexpr int64_t interval = 300000;
  const int64_t due = model.m_NextPresenceAvailabilityMs.at(profile);
  model.RefreshPresenceAvailability(due - 1);
  assert(protocol->availability.size() == 1);
  model.RefreshPresenceAvailability(due);
  model.RefreshPresenceAvailability(due + 1);
  assert((protocol->availability == std::vector<bool>{true, true}));
  assert(pending.empty()); // The periodic send must also complete successfully first.
  model.MessageHandler(announce);
  assert(pending.erase(profile) == 1);
  assert(model.m_NextPresenceAvailabilityMs.at(profile) == due + interval);
  assert(telegramProtocol->requests.empty());

  Status::Clear(profile, Status::FlagOnline);
  model.RefreshPresenceAvailability(due + interval);
  assert(protocol->availability.size() == 2);
  Status::Set(profile, Status::FlagOnline | Status::FlagAway);
  model.RefreshPresenceAvailability(due + interval);
  assert(protocol->availability.size() == 3); // Retry a failed announce while still meant to be available.

  model.SetStatusOnline(profile, false);
  model.MessageHandler(announce); // An earlier announce completes after we asked to go offline.
  model.RefreshPresenceAvailability(due + 2 * interval);
  assert((protocol->availability == std::vector<bool>{true, true, true, false}));
  assert(pending.empty());

  UiConfig::SetBool("presence_keep_available", false);
  model.MessageHandler(reconnect);
  assert(!protocol->availability.back()); // Still follows focus.
  model.m_TerminalActive = true;
  model.MessageHandler(reconnect);
  assert(protocol->availability.back());
  model.MessageHandler(announce);
  const size_t optOutRequests = protocol->availability.size();
  model.RefreshPresenceAvailability(due + 3 * interval);
  assert(protocol->availability.size() == optOutRequests);
  assert(pending.empty());

  UiConfig::SetBool("presence_keep_available", true);
  UiConfig::SetBool("online_status_share", false);
  model.MessageHandler(reconnect);
  model.RefreshPresenceAvailability(due + 4 * interval);
  assert(protocol->availability.size() == optOutRequests);
  assert(!(Status::GetProfileFlags(profile) & Status::FlagAway));

  Status::Clear(profile, Status::FlagOnline);
  Status::Clear(telegram, Status::FlagOnline);
  UiConfig::SetBool("online_status_share", true);
  UiConfig::SetBool("online_status_dynamic", false);
  UiConfig::SetNum("presence_poll_enabled", 0);
  std::cout << "PASS: WhatsApp availability timer, announce feedback, disconnects and opt-outs\n";
}

static void TestPresencePollModel()
{
  UiConfig::SetNum("presence_poll_enabled", 1);

  const std::string profile = "Telegram_presence_poll";
  UiModel::Impl model(nullptr);
  auto protocol = std::make_shared<PollTestProtocol>();
  model.m_Protocols[profile] = protocol;
  Status::Set(profile, Status::FlagOnline); // eligibility accrues only while online

  // Recent private chats plus a group and a self chat that must not consume
  // poll slots.
  for (int i = 0; i < 5; ++i)
  {
    ChatInfo info;
    info.lastMessageTime = 1000 + i;
    model.m_ChatInfos[profile]["user" + std::to_string(i)] = info;
  }
  ChatInfo groupInfo;
  groupInfo.lastMessageTime = 999999;
  model.m_ChatInfos[profile]["group-one"] = groupInfo;
  ChatInfo selfInfo;
  selfInfo.lastMessageTime = 999998;
  model.m_ChatInfos[profile]["selfchat"] = selfInfo;

  // A profile without the capability is never polled.
  auto other = std::make_shared<PresenceTestProtocol>();
  model.m_Protocols["WhatsAppMd_other"] = other;
  ChatInfo otherInfo;
  otherInfo.lastMessageTime = 5000;
  model.m_ChatInfos["WhatsAppMd_other"]["peer@s.whatsapp.net"] = otherInfo;

  // Running the poller must not throw with the default configuration (this
  // previously crashed on a config-key mismatch). Whether anything is due
  // here is random-phase dependent, so no request-count assertion is made
  // for this profile; the uncapable profile below must stay quiet.
  model.ProcessPresencePoll();
  assert(other->requests.empty());

  // A protocol observation for a tracked candidate is recorded and flushed
  // to the history file.
  auto status = std::make_shared<ReceiveStatusNotify>(profile);
  status->userId = "user4";
  status->isOnline = true;
  status->timeSeen = -1;
  model.MessageHandler(status);

  // An observation for a user outside the poll set is never recorded.
  auto stranger = std::make_shared<ReceiveStatusNotify>(profile);
  stranger->userId = "stranger";
  stranger->isOnline = true;
  stranger->timeSeen = -1;
  model.MessageHandler(stranger);

  // Group and self chats are filtered out of the candidate list, so their
  // observations must not be recorded either.
  auto groupStatus = std::make_shared<ReceiveStatusNotify>(profile);
  groupStatus->userId = "group-one";
  groupStatus->isOnline = true;
  groupStatus->timeSeen = -1;
  model.MessageHandler(groupStatus);
  auto selfStatus = std::make_shared<ReceiveStatusNotify>(profile);
  selfStatus->userId = "selfchat";
  selfStatus->isOnline = true;
  selfStatus->timeSeen = -1;
  model.MessageHandler(selfStatus);

  // Bypass the once-per-second flush throttle so this tick persists the
  // queued history line, then wait for the persistence worker to finish.
  model.m_LastPresenceFlushMs = 0;
  model.ProcessPresencePoll();
  assert(model.m_PresencePoller.Drain());

  const std::string presenceDir = FileUtil::GetApplicationDir() + "/presence";
  glob_t globResult;
  memset(&globResult, 0, sizeof(globResult));
  const std::string pattern = presenceDir + "/history.*.jsonl";
  assert(glob(pattern.c_str(), 0, nullptr, &globResult) == 0);
  assert(globResult.gl_pathc == 1);
  std::ifstream file(globResult.gl_pathv[0]);
  std::stringstream buffer;
  buffer << file.rdbuf();
  const std::string history = buffer.str();
  globfree(&globResult);
  assert(history.find("\"u\":\"user4\"") != std::string::npos);
  assert(history.find("stranger") == std::string::npos);
  assert(history.find("group-one") == std::string::npos);
  assert(history.find("selfchat") == std::string::npos);
  size_t lineCount = 0;
  for (char ch : history)
  {
    if (ch == '\n') ++lineCount;
  }
  assert(lineCount == 1);

  Status::Clear(profile, Status::FlagOnline);
  UiConfig::SetNum("presence_poll_enabled", 0);
  std::cout << "PASS: presence poll wiring, candidate gating and history flush through the production model\n";
}

static void TestPairedPresencePoll()
{
  const int previousCount = UiConfig::GetNum("presence_poll_count");
  UiConfig::SetNum("presence_poll_enabled", 1);
  UiConfig::SetNum("presence_poll_count", 1);
  const std::string telegram = "Telegram_paired_test", whatsapp = "WhatsAppMd_paired_test";
  const auto tgA = StrUtil::StrToHex("101"), tgB = StrUtil::StrToHex("102");
  const std::string waA = "15550000001@s.whatsapp.net", waB = "15550000002@s.whatsapp.net";
  const std::string manual = "555555555555555@lid", noChat = "15550000001@lid";
  const std::string unmatched = "15550000003@s.whatsapp.net";
  UiModel::Impl model(nullptr);
  auto tg = std::make_shared<PollTestProtocol>(), wa = std::make_shared<PollTestProtocol>();
  model.m_Protocols[telegram] = tg; model.m_Protocols[whatsapp] = wa;
  Status::Set(telegram, Status::FlagOnline); Status::Set(whatsapp, Status::FlagOnline);
  auto add = [&](const std::string& profile, const std::string& id, int64_t time, const std::string& phone) {
    model.m_ChatInfos[profile][id].lastMessageTime = time;
    model.m_ContactInfos[profile][id].phone = phone;
    model.m_ContactInfos[profile][id].name = "Same display name";
  };
  add(telegram, tgA, 100, "+1 (555) 000-0001");
  add(telegram, tgB, 1, "0015550000002");
  add(whatsapp, waB, 90, "");
  add(whatsapp, waA, 2, "");
  add(whatsapp, unmatched, 0, "");
  model.m_ContactInfos[whatsapp][manual].name = "Manual match";
  model.m_ContactInfos[whatsapp][noChat].phone = "15550000001";
  add(whatsapp, "group-one", 999, "15550000001");
  add(whatsapp, "selfchat", 998, "15550000001");
  add(whatsapp, "other-self@s.whatsapp.net", 997, "15550000001");
  model.m_ContactInfos[whatsapp]["other-self@s.whatsapp.net"].isSelf = true;
  add(whatsapp, "updates@newsletter", 996, "15550000001");
  add(whatsapp, "status@broadcast", 995, "15550000001");
  model.m_ContactInfos[telegram][StrUtil::StrToHex("-100")].phone = "15550000001";
  model.m_ContactInfos[whatsapp]["15550000002@lid"].name = "LID digits are not a phone";
  const auto linksPath = FileUtil::GetApplicationDir() + "/presence-contact-links.json";
  const auto links = std::string("{\"version\":1,\"links\":[[[\"") + telegram + "\",\"" + tgA +
    "\"],[\"" + whatsapp + "\",\"" + manual + "\"]]]}";
  FileUtil::WriteFile(linksPath, links); assert(chmod(linksPath.c_str(), 0600) == 0);
  model.ProcessPresencePoll();
  const auto& tracked = model.m_PresencePoller.m_Tracked;
  assert(tracked.at(telegram) == (std::unordered_set<std::string>{tgA, tgB}));
  assert(tracked.at(whatsapp) == (std::unordered_set<std::string>{waA, waB, manual, noChat}));
  assert(model.m_PresenceContacts.at(whatsapp).front() != waB); // Telegram recency promotes A's counterpart.
  assert(model.m_PresenceContacts.at(telegram).front() == tgA);
  assert(PresenceContacts::Phone("+1 (555) 000-0001") == "15550000001");
  assert(PresenceContacts::Phone("+1555••••001").empty());
  assert(PresenceContacts::Phone("555+0000001").empty());

  // The added WhatsApp counterpart now records genuine updates, independently
  // of its own chat's rank. No protocol message/read operation is issued.
  auto status = std::make_shared<ReceiveStatusNotify>(whatsapp);
  status->userId = waA; status->isOnline = false; status->timeSeen = 1794266606000;
  model.MessageHandler(status);
  model.m_LastPresenceFlushMs = 0; model.ProcessPresencePoll();
  assert(model.m_PresencePoller.Drain());
  const auto history = FileUtil::ReadFile(FileUtil::GetApplicationDir() + "/presence/history." +
                                        StrUtil::StrToHex(whatsapp) + ".jsonl");
  assert(history.find(waA) != std::string::npos && history.find("1794266606000") != std::string::npos);

  // Viewer link edits are picked up on the next selection refresh. Invalid
  // snapshots fall back to phone matches and cannot add arbitrary identities.
  FileUtil::WriteFile(linksPath, "{\"version\":1,\"links\":[[false,false]]}");
  model.SelectPresenceContacts();
  assert(!model.m_PresenceLinksError.empty());
  assert(model.m_PresenceContacts.at(whatsapp).size() == 3);
  FileUtil::WriteFile(linksPath, links); assert(chmod(linksPath.c_str(), 0644) == 0);
  model.SelectPresenceContacts();
  assert(!model.m_PresenceLinksError.empty());
  assert(model.m_PresenceContacts.at(whatsapp).size() == 3);
  assert(chmod(linksPath.c_str(), 0600) == 0);
  model.SelectPresenceContacts();
  assert(model.m_PresenceLinksError.empty());
  assert(model.m_PresenceContacts.at(whatsapp).size() == 4);
  assert(unlink(linksPath.c_str()) == 0);
  assert(symlink("missing", linksPath.c_str()) == 0);
  model.SelectPresenceContacts();
  assert(!model.m_PresenceLinksError.empty());
  assert(unlink(linksPath.c_str()) == 0);
  model.SelectPresenceContacts();
  assert(model.m_PresenceLinksError.empty());
  assert(model.m_PresenceContacts.at(whatsapp).size() == 3);
  UiConfig::SetNum("presence_poll_count", 0);
  model.SelectPresenceContacts();
  assert(model.m_PresenceContacts.empty());
  Status::Clear(telegram, Status::FlagOnline); Status::Clear(whatsapp, Status::FlagOnline);
  UiConfig::SetNum("presence_poll_count", previousCount);
  UiConfig::SetNum("presence_poll_enabled", 0);
  std::cout << "PASS: paired presence selection in both directions, phone/manual links, aliases without chats, exclusions, live link edits and counterpart history persistence\n";
}

static void TestViewOnceTerminal(const std::string& root)
{
  std::setlocale(LC_ALL, "");
  FILE* output = tmpfile(); FILE* input = tmpfile();
  assert(output && input);
  SCREEN* screen = newterm("xterm-256color", output, input);
  assert(screen); set_term(screen); assert(resizeterm(35, 110) != ERR);
  // The OS pipe is empty while curses has queued keys. Those keys must drain
  // without waiting for another byte to arrive on stdin.
  const int previousInput = dup(STDIN_FILENO);
  int descriptors[2]; assert(pipe(descriptors) == 0);
  assert(dup2(descriptors[0], STDIN_FILENO) != -1);
  close(descriptors[0]);
  while (UiController::GetKey(0) != 0) {} // Discard initial resize notifications.
  for (int i = 0; i < 80; ++i) assert(unget_wch(L'x') != ERR);
  for (int i = 0; i < 80; ++i) assert(UiController::GetKey(0) == L'x');
  assert(UiController::GetKey(0) == 0);
  assert(dup2(previousInput, STDIN_FILENO) != -1);
  close(previousInput); close(descriptors[1]);
  std::cout << "PASS: buffered key bursts drain with an empty terminal descriptor and retain every key\n";
  AppConfig::Init(); AppConfig::SetNum("attachment_prefetch", AttachmentPrefetchAll);
  UiColorConfig::Init();
  const auto path = root + "/synthetic-view-once.jpg";
  FILE* image = fopen(path.c_str(), "wb"); assert(image); fputs("synthetic fixture", image); fclose(image);
  {
    UiModel model;
    auto protocol = std::make_shared<HistoricalTestProtocol>();
    const std::string profile = "WhatsAppMd_viewonce";
    auto& impl = model.m_Impl;
    impl.m_Protocols[profile] = protocol;
    impl.m_CurrentChat = {profile, "chat"}; impl.m_CurrentChatIndex = 0;
    impl.m_ChatInfos[profile]["chat"].id = "chat";
    impl.m_MessageVec[profile]["chat"] = {"photo"};
    impl.m_SelectMessageActive = true;
    UiHistoryView history(UiViewParams(0, 0, 110, 35, true, &model));
    for (const std::string prefix : {"", "[View once] ", "[View-once photo]\n", "[View-once video]\n",
                                    "[View-once voice note]\n", "[View-once video note]\n"})
      for (const FileStatus status : {FileStatusNotDownloaded, FileStatusDownloaded})
      {
        FileInfo file;
        file.fileStatus = status; file.fileId = "synthetic-id"; file.filePath = path;
        file.fileType = "image/jpeg"; file.isViewOnce = prefix.empty();
        ChatMessage message;
        message.id = "photo"; message.senderId = "sender"; message.isRead = true;
        message.text = prefix + "preserved caption";
        message.fileInfo = ProtocolUtil::FileInfoToHex(file);
        impl.m_Messages[profile]["chat"][message.id] = message;
        protocol->requests.clear();
        // Both automatic entry points must be blocked before reaching a provider,
        // including legacy cached messages with no dedicated metadata flag.
        impl.DownloadAttachment(profile, "chat", "photo", file.fileId, DownloadFileActionNone);
        impl.DownloadAttachment(profile, "chat", "photo", file.fileId, DownloadFileActionCacheOnly);
        assert(protocol->requests.empty());
        assert(impl.m_Messages[profile]["chat"].at("photo").fileInfo == message.fileInfo);
        {
          std::lock_guard<owned_mutex> lock(model.m_ModelMutex);
          for (int draw = 0; draw < 2; ++draw) { history.SetDirty(true); history.Draw(); }
        }
        assert(protocol->requests.empty() && !history.m_ThumbnailCommandHasImages);
        std::wstring text;
        for (int y = 0; y < history.m_PaddedH; ++y)
        {
          wchar_t row[111] = {};
          mvwinnwstr(history.m_PaddedWin, y, 0, row, 110); text += row; text += L'\n';
        }
        const auto label = text.find(L"[View-once photo · Ctrl+V to view]");
        assert(label != std::wstring::npos && text.find(L"[View-once", label + 1) == std::wstring::npos);
        assert(text.find(L"[View once]") == std::wstring::npos && text.find(L"preserved caption") != std::wstring::npos);
        // Explicit Open/Save retain their existing user-initiated behavior.
        impl.DownloadAttachment(profile, "chat", "photo", file.fileId, DownloadFileActionOpen);
        impl.DownloadAttachment(profile, "chat", "photo", file.fileId, DownloadFileActionSave);
        assert(protocol->requests.size() == 2 && protocol->requests.front() == DownloadFileRequestType);
      }
    FileInfo ordinary; ordinary.fileStatus = FileStatusNotDownloaded; ordinary.fileId = "normal-photo";
    ordinary.filePath = path; ordinary.fileType = "image/jpeg";
    auto& message = impl.m_Messages[profile]["chat"].at("photo");
    message.text = "normal caption"; message.fileInfo = ProtocolUtil::FileInfoToHex(ordinary);
    protocol->requests.clear();
    impl.DownloadAttachment(profile, "chat", "photo", ordinary.fileId, DownloadFileActionNone);
    assert(protocol->requests.size() == 1); // Ordinary image prefetch is unchanged.

    // A selected caption, blank line, wrapped URL, thumbnail and reaction form
    // one rectangle, including the space to the right of every content row.
    ordinary.fileStatus = FileStatusDownloaded;
    message.fileInfo = ProtocolUtil::FileInfoToHex(ordinary);
    const std::string original = "short caption\n\nhttps://example.test/" + std::string(180, 'x') + "\nend";
    message.text = original;
    message.reactions.emojiCounts["🙏"] = 1;
    for (bool selected : {true, false, true})
    {
      impl.m_SelectMessageActive = selected;
      const auto previousCommands = thumbnailCommands.size();
      const bool hadImage = history.m_ThumbnailCommandHasImages;
      {
        std::lock_guard<owned_mutex> lock(model.m_ModelMutex);
        history.SetDirty(true); history.Draw();
      }
      assert(history.m_ThumbnailCommandHasImages);
      if (hadImage) assert(thumbnailCommands.size() == previousCommands); // No image-clearing flash.
      UiHistoryView::FlushThumbnails();
      assert(thumbnailCommands.size() > previousCommands);
      assert(thumbnailCommands.back().find(path) != std::string::npos &&
             thumbnailCommands.back().find("--rows") == std::string::npos);
      assert(thumbnailCommands.back().back() == (hadImage ? '1' : '0'));
      int firstContentRow = -1;
      for (int y = 0; y < history.m_PaddedH; ++y)
      {
        wchar_t text[111] = {};
        mvwinnwstr(history.m_PaddedWin, y, 0, text, history.m_PaddedW);
        if (firstContentRow == -1 && std::wstring(text).find_first_not_of(L" ") != std::wstring::npos)
          firstContentRow = y;
        for (int x = 0; x < history.m_PaddedW; ++x)
        {
          cchar_t cell = {};
          assert(mvwin_wch(history.m_PaddedWin, y, x, &cell) != ERR);
          assert(bool(cell.attr & A_REVERSE) == (selected && firstContentRow != -1));
        }
      }
      assert(firstContentRow > 0 && firstContentRow < history.m_PaddedH - 10);
      assert(message.text == original);
    }
    const auto previousPlacement = thumbnailCommands.back();
    const auto previousCommands = thumbnailCommands.size();
    message.text += "\nextra line"; // Move the same image up by one row.
    {
      std::lock_guard<owned_mutex> lock(model.m_ModelMutex);
      history.SetDirty(true); history.Draw();
    }
    assert(thumbnailCommands.size() == previousCommands);
    UiHistoryView::FlushThumbnails();
    assert(thumbnailCommands.size() == previousCommands + 1);
    assert(thumbnailCommands.back() != previousPlacement && thumbnailCommands.back().back() == '1');
    std::cout << "PASS: scrolling and selection changes reuse existing image IDs without clearing or retransmitting pixels\n";
    std::cout << "PASS: selected message forms a full-width block across caption, blank lines, wrapped URL, image space and reactions; deselection clears it\n";
  }
  FileUtil::RmFile(path);
  endwin(); delscreen(screen); fclose(output); fclose(input);
  UiColorConfig::Cleanup(); AppConfig::Cleanup();
  std::cout << "PASS: view-once photo metadata and legacy labels block automatic downloads and cached thumbnails, preserve captions and explicit Open/Save, leave ordinary attachments unchanged\n";
}

static void TestHistoryEmojiRendering(const std::string& root, const std::string& terminal,
                                     const std::string& fixture, int rows, int columns)
{
  const char* screenEnvironment = std::getenv("STY");
  const std::string oldScreenEnvironment = screenEnvironment ? screenEnvironment : "";
  if (terminal == "screen") setenv("STY", "synthetic-screen", 1);
  else unsetenv("STY");
  std::setlocale(LC_ALL, "");
  FILE* output = tmpfile(); FILE* input = tmpfile();
  assert(output && input);
  SCREEN* screen = newterm(terminal.c_str(), output, input);
  assert(screen); set_term(screen); assert(resizeterm(rows, columns) != ERR);
  noecho(); nonl(); keypad(stdscr, TRUE);
  setenv("NCHAT_FULL_EMOJI", "1", 1);
  UiCursesText::SetOutput(output);
  AppConfig::Init(); UiColorConfig::Init();
  assert(StrUtil::TrimWString(L"ABCDEFGHIJK🇸🇬", 12) == L"ABCDEFGHIJK");
  assert(StrUtil::TrimPadWString(L"ABCDEFGHIJK🇸🇬", 12) == L"ABCDEFGHIJK ");
  assert(StrUtil::TrimWString(L"ABCDEFGHIJK🇸🇬", 13) == L"ABCDEFGHIJK🇸🇬");
  assert(StrUtil::TrimWString(L"🇸🇬🇲🇾", 3) == L"🇸🇬");
  assert(StrUtil::TrimWString(L"🇸🇬", 0).empty());
  for (unsigned width = 1; width < 18; ++width)
  {
    const std::wstring original = L"ABCéD🙂‍↔️👨‍👩‍👧‍👦🇸🇬👍🏻X";
    const auto wrapped = StrUtil::WordWrap(original, width, false, false, false, 0);
    std::wstring joined;
    for (const auto& line : wrapped)
    {
      assert(!line.empty());
      assert(line.front() != L'\U0001f1ec' && line.front() != L'\U0001f3fb' &&
             line.front() != L'\u0301' && line.front() != L'\u200d' && line.front() != L'\ufe0f');
      joined += line;
    }
    assert(joined == original);
  }
  {
    const std::vector<std::string> emojiCases = {
      "🙂‍↔️🙂‍↔️", "🙂‍↕️", "👨‍👩‍👧‍👦", "👩🏽‍💻", "❤️‍🔥",
      "❤️ ♥️ ☀️", "👁️‍🗨️", "🏳️‍🌈", "🏃‍➡️", "1️⃣ 2️⃣", "😔😪",
      "□　", "⌚︎ ⌛︎", "☝ ☰ ⚊ ⛹ ✌ ✍ 🏋 🏌 🕴 🕵 🖐", "🏴\U000e0067\U000e0062\U000e0073\U000e0063\U000e0074\U000e007f"
    };
    UiModel model;
    auto protocol = std::make_shared<HistoricalTestProtocol>();
    auto& impl = model.m_Impl;
    const std::string profile = "WhatsAppMd_synthetic_render", chat = "synthetic-chat";
    impl.m_Protocols[profile] = protocol;
    impl.m_CurrentChat = {profile, chat}; impl.m_CurrentChatIndex = 0;
    impl.m_ChatVec.push_back({profile, chat});
    impl.m_ContactInfos[profile][chat].name = "Active Chat";
    for (int i = 0; i < 80; ++i)
    {
      const auto id = "sidebar-" + std::to_string(i);
      impl.m_ChatVec.push_back({profile, id});
      impl.m_ContactInfos[profile][id].name = i % 4 == 0 ? "ABCDEFGHIJK🇸🇬" :
        (i % 4 == 1 ? "CUMSA 🇸🇬🇲🇾 -" : (i % 4 == 2 ? "Peer 👍🏻" : "Chat " + emojiCases[i % emojiCases.size()]));
    }
    impl.m_MessageVec[profile][chat] = {"new", "peer", "old"};
    impl.m_ContactInfos[profile]["self"].isSelf = true;
    impl.m_ContactInfos[profile]["peer"].name = "Peer";
    for (const std::string id : {"new", "peer", "old"})
    {
      ChatMessage message;
      message.id = id; message.senderId = id == "peer" ? "peer" : "self";
      message.isOutgoing = id != "peer"; message.isRead = true;
      message.text = "Synthetic message " + id; message.timeSent = 1794150000000;
      impl.m_Messages[profile][chat][id] = message;
    }
    for (int i = 0; i < 40; ++i)
    {
      const auto id = "older-" + std::to_string(i);
      ChatMessage message;
      message.id = id; message.senderId = i % 2 ? "self" : "peer";
      message.isOutgoing = i % 2; message.isRead = true;
      message.text = i == 0 ? emojiCases[0] : "Older message " + std::to_string(i) + " emoji " +
        emojiCases[i % emojiCases.size()] + " trailing ASCII";
      message.timeSent = 1794150000000 - (i + 1) * 60000;
      if (i % 4 == 0) message.quotedId = "peer";
      impl.m_MessageVec[profile][chat].push_back(id);
      impl.m_Messages[profile][chat][id] = message;
    }
    UiListView list(UiViewParams(0, 1, 14, rows - 4, true, &model));
    UiListBorderView borderView(UiViewParams(14, 1, 1, rows - 4, true, &model));
    UiHistoryView history(UiViewParams(15, 1, columns - 15, rows - 4, true, &model));
    UiStatusView statusView(UiViewParams(0, rows - 3, columns, 1, true, &model));
    UiEntryView entryView(UiViewParams(0, rows - 2, columns, 1, true, &model));
    const auto directory = root + "/history-render/" + fixture;
    FileUtil::MkDir(root + "/history-render"); FileUtil::MkDir(directory);
    int renderedFrame = 0;
    for (int frame = 0; frame < 20; ++frame)
    {
      const int contentFrame = frame < 8 ? frame : 6;
      const wchar_t tone = L'\U0001f3fb' + (contentFrame % 5);
      std::wstring glyph = L"👍";
      if (contentFrame == 6) glyph += L'\ufe0f';
      glyph += tone;
      const auto emoji = StrUtil::ToString(glyph);
      auto& older = impl.m_Messages[profile][chat]["old"];
      older.reactions.emojiCounts.clear();
      if (contentFrame != 5) older.reactions.emojiCounts[emoji] = 2;
      auto& latest = impl.m_Messages[profile][chat]["new"];
      if (frame < 8) latest.timeSent += 60000;
      latest.text = "Frame " + std::to_string(contentFrame) + " Body " +
        (contentFrame == 5 ? "plain" : emoji) + " tail 漢字 é 🥺 https://example.test/path";
      if (frame == 0) for (int count = 0; count < 180; ++count) latest.text += "🙂‍↔️";
      impl.m_SelectMessageActive = (frame % 2) != 0;
      if (frame < 8) impl.m_CurrentChatIndex = frame % 2 == 0 ? 0 : 70;
      const int scrollOffsets[] = {0, 1, 2, 3, 4, 5, 4, 3, 2, 1, 0, 1};
      impl.m_MessageOffset[profile][chat] = frame < 8 ? (frame % 3 == 0 ? 0 : 10) : scrollOffsets[frame - 8];
      impl.GetEntryStr() = contentFrame == 5 ? L"" : L"Draft " + glyph + L" 👨‍👩‍👧‍👦 🙂‍↔️ tail";
      impl.GetEntryPos() = static_cast<int>(impl.GetEntryStr().size());
      {
        std::lock_guard<owned_mutex> lock(model.m_ModelMutex);
        UiCursesText::BeginFrame();
        list.SetDirty(frame < 8 && frame % 3 != 2); list.Draw();
        borderView.SetDirty(frame == 0); borderView.Draw();
        history.SetDirty(frame >= 8 || frame % 3 != 1); history.Draw();
        if (frame >= 8 || frame % 3 != 1) renderedFrame = contentFrame;
        statusView.SetDirty(frame < 8 && frame % 2 == 0); statusView.Draw();
        entryView.SetDirty(frame < 8); entryView.Draw();
        curs_set(1);
        UiCursesText::EndFrame();
      }
      int combined = 0, headShakes = 0;
      for (int y = 0; y < history.m_PaddedH; ++y)
        for (int x = 0; x < history.m_PaddedW; ++x)
        {
          cchar_t cell = {};
          assert(mvwin_wch(history.m_PaddedWin, y, x, &cell) != ERR);
          const auto glyph = UiCursesText::ScreenGlyph(getbegy(history.m_PaddedWin) + y,
                                                       getbegx(history.m_PaddedWin) + x);
          if (glyph == L"🙂‍↔️") ++headShakes;
          if (glyph.empty() || glyph[0] != L'👍') continue;
          assert(renderedFrame != 5);
          assert(glyph.back() == L'\U0001f3fb' + renderedFrame % 5);
          ++combined;
          ++x; // Skip the second cell of this two-column glyph.
        }
      if (frame == 0) assert(headShakes >= (columns > 100 ? 180 : 30));
      if (frame < 8) assert(combined == (renderedFrame % 3 == 0 ? 2 : 0));
      assert(protocol->requests.empty());
      assert(impl.m_Messages[profile][chat].at("older-0").text == emojiCases[0]);
      if (contentFrame != 5) assert(impl.GetEntryStr().find(L"🙂‍↔️") != std::wstring::npos);
      fflush(output); rewind(output);
      std::ofstream raw(directory + "/" + std::to_string(frame) + ".raw", std::ios::binary);
      char bytes[4096]; size_t size = 0;
      while ((size = fread(bytes, 1, sizeof(bytes), output)) != 0) raw.write(bytes, size);
      fseek(output, 0, SEEK_END);
      std::ofstream expected(directory + "/" + std::to_string(frame) + ".expected");
      std::ofstream cells(directory + "/" + std::to_string(frame) + ".cells");
      expected << rows << " " << columns << '\n';
      int cursorY = 0, cursorX = 0;
      getyx(curscr, cursorY, cursorX);
      for (int y = 0; y < rows; ++y)
      {
        std::wstring positioned;
        std::wstring displayed;
        int nextGlyphColumn = 0;
        for (int x = 0; x < columns; ++x)
        {
          cchar_t cell = {};
          mvwin_wch(curscr, y, x, &cell);
          const bool ascii = cell.chars[0] >= 32 && cell.chars[0] <= 126 &&
            !cell.chars[1] && !(cell.attr & A_ALTCHARSET) && UiCursesText::ScreenGlyph(y, x).empty();
          positioned += ascii ? cell.chars[0] : L'\uffff';
          if (x >= nextGlyphColumn)
          {
            const auto complete = UiCursesText::ScreenGlyph(y, x);
            if (!complete.empty()) displayed += complete;
            else if ((cell.attr & A_ALTCHARSET) && cell.chars[0] == L'x') displayed += L'│';
            else if (!cell.chars[0]) displayed += L' ';
            else
              for (int part = 0; part < CCHARW_MAX && cell.chars[part]; ++part)
                displayed += cell.chars[part];
            nextGlyphColumn = x + std::max(1, wcwidth(cell.chars[0]));
          }
        }
        expected << StrUtil::ToString(displayed) << '\n';
        cells << StrUtil::ToString(positioned) << '\n';
      }
      wmove(curscr, cursorY, cursorX);
    }
  }
  endwin(); delscreen(screen); fclose(output); fclose(input);
  UiColorConfig::Cleanup(); AppConfig::Cleanup();
  UiCursesText::SetOutput(stdout);
  unsetenv("NCHAT_FULL_EMOJI");
  if (screenEnvironment) setenv("STY", oldScreenEnvironment.c_str(), 1);
  else unsetenv("STY");
  std::cout << "PASS: " << fixture << " draws stable emoji cells through content changes and scrolling, with intact flag/wrap boundaries\n";
}

static void TestTypingExpiry()
{
  const std::string profile = "WhatsAppMd_typing_test", chat = "15550003@s.whatsapp.net";
  UiModel::Impl model(nullptr);
  model.m_ChatInfos[profile][chat].id = chat;
  auto typing = std::make_shared<ReceiveTypingNotify>(profile);
  typing->chatId = chat; typing->userId = chat; typing->isTyping = true;
  model.MessageHandler(typing);
  assert(model.GetChatStatus(profile, chat).find("typing") != std::string::npos);
  model.m_ConnectTime[profile] = 1;
  auto event = std::make_shared<NewMessagesNotify>(profile);
  event->success = true; event->chatId = chat;
  ChatMessage message;
  message.id = "typing-msg"; message.senderId = chat; message.text = "hi";
  message.timeSent = 200; message.isOutgoing = false;
  event->chatMessages.push_back(message);
  model.MessageHandler(event);
  assert(model.GetChatStatus(profile, chat).find("typing") == std::string::npos); // Message ends typing.
  model.MessageHandler(typing);
  const int64_t seen = model.m_TypingSeenMs.begin()->second;
  model.ExpireTyping(seen + 19000);
  assert(model.GetChatStatus(profile, chat).find("typing") != std::string::npos); // Still fresh.
  model.ExpireTyping(seen + 20000);
  assert(model.GetChatStatus(profile, chat).find("typing") == std::string::npos); // Missed stop expires.
  assert(model.m_TypingSeenMs.empty());
  std::cout << "PASS: typing indicators clear on the sender's message and expire after a missed stop event\n";
}

int main(int argc, char** argv)
{
  assert(argc == 2 || argc == 3);
  FileUtil::SetApplicationDir(argv[1]);
  UiConfig::Init();
  UiConfig::SetBool("terminal_bell_active", true);
  UiConfig::SetBool("terminal_bell_inactive", true);
  UiConfig::SetBool("desktop_notify_active_current", false);
  UiConfig::SetBool("desktop_notify_active_noncurrent", false);
  UiConfig::SetBool("desktop_notify_inactive", false);
  UiConfig::SetBool("online_status_dynamic", false);
  UiConfig::SetBool("typing_status_share", false);
  UiConfig::SetNum("auto_select_chat_timeout_sec", 0);
  // The presence poller is opt-in per test; real-time ticking must not
  // inject GetPresenceRequest into unrelated request-sequence assertions.
  UiConfig::SetNum("presence_poll_enabled", 0);
  TestPresenceStatus();
  TestPresenceAvailabilityTimer();
  TestPresencePollModel();
  TestPairedPresencePoll();
  TestTypingExpiry();
  {
    UiModel::Impl model(nullptr);
    const std::string profile = "WhatsAppMd_live_group_names", chat = "12030004@g.us";
    model.m_TerminalActive = false;
    incoming(model, "before-metadata", "Group message", false, profile, chat);
    const auto chats = model.m_ChatVec;
    const auto pending = model.m_Notifications.PendingChats();
    const bool unread = model.m_ChatInfos[profile][chat].isUnread;
    assert(model.GetContactListName(profile, chat, true, true) == chat);
    for (const std::string title : {"Study Group 🇸🇬", "Renamed Study Group"})
    {
      auto event = std::make_shared<NewContactsNotify>(profile);
      event->fullSync = false;
      ContactInfo contact;
      contact.id = chat; contact.name = title;
      event->contactInfos.push_back(contact);
      model.MessageHandler(event);
      assert(model.GetContactListName(profile, chat, true, true) == title);
      assert(model.m_ChatVec == chats && model.m_Notifications.PendingChats() == pending);
      assert(model.m_ChatInfos[profile][chat].isUnread == unread);
      assert(!model.m_Messages[profile][chat].at("before-metadata").isRead);
    }
    std::cout << "PASS: live group name replaces numeric ID after message arrival, renames refresh the list and preserve unread state\n";
  }
  {
    UiModel::Impl model(nullptr);
    const std::string profile = "WhatsAppMd_channel_metadata_test";
    ChatInfo existing;
    existing.id = "existing@g.us"; existing.isPinned = true; existing.isArchived = true;
    existing.lastMessageTime = 12345;
    model.m_ChatInfos[profile][existing.id] = existing;
    model.m_ChatVec = {{profile, existing.id}};
    const auto order = model.m_ChatVec;
    const auto mute = [&](const std::string& id, const std::string& source)
    {
      auto event = std::make_shared<UpdateMuteNotify>(source);
      event->success = true; event->chatId = id; event->isMuted = true;
      model.MessageHandler(event);
    };
    mute("known-later@newsletter", profile);
    assert(model.m_ChatInfos[profile]["known-later@newsletter"].id == "known-later@newsletter");
    assert(model.m_ChatInfos[profile]["known-later@newsletter"].isMuted && model.m_ChatVec == order);
    const auto& preserved = model.m_ChatInfos[profile][existing.id];
    assert(preserved.isPinned && preserved.isArchived && preserved.lastMessageTime == existing.lastMessageTime);
    mute("unknown@g.us", profile);
    mute("unknown@newsletter", "Telegram_channel_metadata_test");
    assert(!model.m_ChatInfos[profile].count("unknown@g.us"));
    assert(!model.m_ChatInfos["Telegram_channel_metadata_test"].count("unknown@newsletter"));
    model.GotoChat({profile, "known-later@newsletter"}, true);
    assert(model.m_ChatInfos[profile]["known-later@newsletter"].isMuted);
  }
  {
    // Covered history is still drawn on resize/focus. Exercise the production
    // read handler for every modal kind, including its real request dispatch.
    UiModel::Impl model(nullptr);
    auto service = std::make_shared<ModalReadProtocol>();
    const auto profile = service->GetProfileId();
    model.m_Protocols[profile] = service;
    model.m_CurrentChat = {profile, "covered"};
    model.m_CurrentChatIndex = 0;
    model.m_TerminalActive = true;
    ChatMessage unread;
    unread.id = "covered-unread"; unread.senderId = "sender";
    model.m_Messages[profile]["covered"][unread.id] = unread;
    for (bool* active : {&model.m_ListDialogActive, &model.m_MessageDialogActive, &model.m_FileListDialogActive})
    {
      *active = true;
      model.MarkRead(profile, "covered", unread.id, true);
      assert(service->reads == 0 && !model.m_Messages[profile]["covered"][unread.id].isRead);
      *active = false;
    }
    model.MarkRead(profile, "covered", unread.id, true);
    assert(service->reads == 1 && model.m_Messages[profile]["covered"][unread.id].isRead);
  }
  {
    setenv("NCHAT_NO_AUTO_SELECT", "1", 1);
    UiModel::Impl model(nullptr);
    unsetenv("NCHAT_NO_AUTO_SELECT");
    model.m_ChatVec.emplace_back("tg", "chat");
    assert(!model.SetCurrentChatIndexIfNotSet());
    assert(model.m_CurrentChatIndex == -1);
    model.AnyUserKeyInput();
    assert(model.m_CurrentChatIndex == 0 && !model.m_DeferInitialChat);
    UiModel::Impl normal(nullptr);
    assert(!normal.m_DeferInitialChat);
  }
  {
    UiModel::Impl model(nullptr);
    incoming(model, "313030"); model.Process(); assert(bells == 1);
    read(model, "", "3939"); model.Process(); assert(clears == 0);
    read(model, "", "313030"); model.Process(); assert(clears == 1);
    incoming(model, "313030", "hello", true); model.Process(); assert(bells == 1);
    assert(model.m_Messages["tg"]["chat"]["313030"].isRead);
  }
  {
    UiModel::Impl model(nullptr);
    incoming(model, "1", "[Joined]"); model.Process(); assert(bells == 1);
    incoming(model, "2", "[Added someone]"); model.Process(); assert(bells == 1);
    incoming(model, "3", "[Left]"); model.Process(); assert(bells == 1);
    incoming(model, "4", "[Removed someone]"); model.Process(); assert(bells == 1);
    assert(!model.GetChatIsUnread("tg", "chat"));
    assert(!model.m_Messages["tg"]["chat"].at("1").isRead); // No synthetic read receipt.
  }
  {
    UiModel::Impl model(nullptr);
    incoming(model, "1"); model.Process(); assert(bells == 2);
    read(model, "outgoing"); model.Process(); assert(clears == 1);
    read(model, ""); model.Process(); assert(clears == 2);
  }
  std::cout << "production handlers: basic delivery, partial/whole reads, joins, stale replay passed\n";
  {
    UiModel::Impl model(nullptr);
    read(model, "", "313030");
    incoming(model, "313030", "already read before loading", true);
    model.Process(); assert(bells == 2);
  }
  {
    UiModel::Impl model(nullptr);
    read(model, "early-receipt");
    incoming(model, "early-receipt"); model.Process(); assert(bells == 2);
  }
  std::cout << "production handlers: receipt-before-delivery ordering passed\n";
  {
    UiModel::Impl model(nullptr);
    incoming(model, "1");
    incoming(model, "2"); model.Process(); assert(bells == 3);
    incoming(model, "wa1", "hello", false, "wa"); model.Process(); assert(bells == 4);
    read(model, "2"); model.Process(); assert(clears == 2);
    read(model, "1"); model.Process(); assert(clears == 2);
    read(model, "", "", "wa"); model.Process(); assert(clears == 3);
  }
  {
    UiModel::Impl model(nullptr);
    incoming(model, "read-before-tick");
    read(model, "read-before-tick"); model.Process(); assert(bells == 4);
    model.m_ChatInfos["tg"]["chat"].isMuted = true;
    incoming(model, "muted"); model.Process(); assert(bells == 4);
    model.m_ChatInfos["tg"]["chat"].isArchived = true;
    incoming(model, "archived"); model.Process(); assert(bells == 4);
  }
  {
    UiModel::Impl model(nullptr);
    incoming(model, "local"); model.Process(); assert(bells == 5);
    model.m_CurrentChatIndex = 0;
    model.MarkRead("tg", "chat", "local", true);
    model.Process(); assert(clears == 4);
  }
  std::cout << "production handlers: multiple chats/messages, mute/archive, queued and local reads passed\n";
  {
    UiModel::Impl model(nullptr);
    model.m_ConnectTime["tg"] = 1;
    model.m_ChatInfos["tg"]["chat"].id = "chat";
    auto event = std::make_shared<NewMessagesNotify>("tg");
    event->success = true; event->chatId = "chat";
    ChatMessage older; older.id = "batch1"; older.timeSent = 100; older.isOutgoing = false;
    ChatMessage newer = older; newer.id = "batch2"; newer.timeSent = 101;
    event->chatMessages = {older, newer};
    model.MessageHandler(event); model.Process(); assert(bells == 6);
    read(model, "batch1"); model.Process(); assert(clears == 4);
    read(model, "batch2"); model.Process(); assert(clears == 5);
  }
  std::cout << "production handlers: batched incoming messages passed\n";
  {
    UiModel::Impl model(nullptr);
    incoming(model, "delete-me"); model.Process(); assert(bells == 7);
    auto event = std::make_shared<DeleteMessageNotify>("tg");
    event->success = true; event->chatId = "chat"; event->msgId = "delete-me";
    model.MessageHandler(event); model.Process(); assert(clears == 6);
  }
  {
    UiModel::Impl model(nullptr);
    incoming(model, "evicted"); model.Process(); assert(bells == 8);
    model.m_Messages.clear(); model.m_MessageVec.clear();
    read(model, "evicted"); model.Process(); assert(clears == 7);
  }
  {
    UiModel::Impl model(nullptr);
    read(model, "", "313031");
    read(model, "", "3939"); // Out-of-order older marker must not undo the newer one.
    incoming(model, "313030"); model.Process(); assert(bells == 8);
    incoming(model, "313032"); model.Process(); assert(bells == 9);
    read(model, "", "313032"); model.Process(); assert(clears == 8);
  }
  {
    UiModel::Impl model(nullptr);
    model.m_TerminalActive = false;
    incoming(model, "background"); model.Process(); assert(bells == 10);
    model.MarkRead("tg", "chat", "background", true); // Not actually viewed.
    model.Process(); assert(clears == 8);
    read(model, "background"); model.Process(); assert(clears == 9);
  }
  std::cout << "production handlers: deletion, evicted history, marker regression, inactive reads passed\n";
  {
    UiModel::Impl model(nullptr);
    incoming(model, "focus"); model.Process(); assert(badgeVisible);
    badgeVisible = false; // Simulate Kitty's documented clear-on-focus behavior.
    model.m_NextBadgeSyncMs = 0; model.Process(); assert(badgeVisible);
    badgeWriteFails = true;
    read(model, "focus"); model.Process(); assert(badgeVisible);
    assert(model.m_NextBadgeSyncMs > 0); // Failed clear must remain scheduled.
    badgeWriteFails = false;
    model.m_NextBadgeSyncMs = 0; model.Process(); assert(!badgeVisible);
    assert(model.m_NextBadgeSyncMs == -1); // Stop writing after a successful clear.
    badgeWriteFails = true;
    incoming(model, "retry-set"); model.Process(); assert(!badgeVisible);
    badgeWriteFails = false;
    model.m_NextBadgeSyncMs = 0; model.Process(); assert(badgeVisible);
    read(model, "retry-set"); model.Process(); assert(!badgeVisible);
  }
  std::cout << "production badge scheduling: external clear, failed set/clear retries passed\n";
  {
    UiModel::Impl model(nullptr);
    badgeVisible = true;
    model.Init(); model.Process(); assert(!badgeVisible);
    incoming(model, "shutdown"); model.Process(); assert(badgeVisible);
    model.Cleanup(); assert(!badgeVisible);
  }
  std::cout << "production badge lifecycle: startup and clean shutdown passed\n";
  {
    UiModel::Impl model(nullptr);
    const auto before = clears;
    incoming(model, "missing-individual-receipt", "hello", false, "wa");
    incoming(model, "newer-read-message", "hello", false, "wa");
    model.Process();
    read(model, "newer-read-message", "", "wa");
    model.Process();
    assert(clears == before + 1); // Read progress must retire older orphaned alerts.
    incoming(model, "missing-individual-receipt", "cached", true, "wa");
    assert(model.m_Notifications.PendingChats() == 0);
  }
  {
    // Reproduce the observed gap: an old unacknowledged WhatsApp message,
    // followed by loading a newer message that is already marked read.
    UiModel::Impl model(nullptr);
    auto event = std::make_shared<NewMessagesNotify>("wa");
    model.m_ConnectTime["wa"] = 1;
    model.m_ChatInfos["wa"]["chat"].id = "chat";
    event->success = true; event->chatId = "chat";
    ChatMessage old; old.id = "old"; old.isOutgoing = false; old.timeSent = 1789042903149;
    event->chatMessages = {old};
    model.MessageHandler(event); model.Process();
    const auto before = clears;
    ChatMessage latest = old; latest.id = "latest"; latest.isRead = true; latest.timeSent = 1789046374254;
    event->cached = true; event->chatMessages = {latest};
    model.MessageHandler(event); model.Process();
    assert(clears == before + 1);
    event->chatMessages = {old}; // Stale cache cannot resurrect the old alert.
    model.MessageHandler(event); model.Process();
    assert(model.m_Notifications.PendingChats() == 0);
    assert(!model.m_Messages["wa"]["chat"]["old"].isRead); // No fabricated per-message receipt.
  }
  std::cout << "production read-progress regressions: missing receipt and later cached read passed\n";
  TestMessageInfoDialog();
  {
    UiModel::Impl model(nullptr);
    const std::string profile = "Telegram_membership";
    model.m_CurrentChatIndex = 0;
    model.m_CurrentChat = {profile, "other"};
    auto chats = std::make_shared<NewChatsNotify>(profile);
    chats->success = true;
    ChatInfo left, other;
    left.id = "left"; other.id = "other";
    chats->chatInfos = {left, other};
    model.MessageHandler(chats);
    incoming(model, "cached", "keep this history", true, profile, "left");
    auto membership = std::make_shared<UpdateMembershipNotify>(profile);
    membership->chatId = "left"; membership->isMember = false;
    model.MessageHandler(membership);
    assert(model.m_ChatVec.size() == 1 && model.m_ChatVec.front().second == "other");
    assert(model.m_CurrentChat.second == "other");
    assert(model.m_Messages[profile]["left"].count("cached"));
    assert(!model.m_Messages[profile]["left"]["cached"].isRead);
    model.MessageHandler(chats); // Stale metadata must not resurrect the channel.
    incoming(model, "late", "late cached post", true, profile, "left");
    assert(model.m_ChatVec.size() == 1);
    assert(model.m_Notifications.PendingChats() == 0);
    membership->isMember = true;
    model.MessageHandler(membership);
    assert(model.m_ChatVec.size() == 2); // Rejoin restores the list, not a replayed alert.
    model.m_CurrentChat = {profile, "left"};
    membership->isMember = false;
    model.MessageHandler(membership);
    assert(model.m_CurrentChat.first.empty()); // No automatic read of a different chat.
    UiModel::Impl startup(nullptr);
    startup.m_CurrentChatIndex = 0;
    startup.MessageHandler(membership); // Cached membership precedes chat enumeration.
    startup.MessageHandler(chats);
    assert(startup.m_ChatVec.size() == 1 && startup.m_ChatVec.front().second == "other");
    membership->chatId = "other";
    startup.m_CurrentChat = {profile, "other"};
    startup.MessageHandler(membership);
    assert(startup.m_ChatVec.empty() && startup.m_CurrentChat.first.empty());
    std::cout << "PASS: production nchat list excludes left chats on startup/live refresh, preserves history/read flags, suppresses late alerts, restores rejoined chats, safely handles last/selected chat\n";
  }
  {
    UiConfig::SetBool("muted_notify_unread", false);
    for (const bool archived : {false, true})
      for (const bool snapshot : {false, true})
      {
        UiModel::Impl model(nullptr);
        incoming(model, "old-alert"); model.Process();
        assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
        if (snapshot)
        {
          auto event = std::make_shared<NewChatsNotify>("tg");
          event->success = true;
          ChatInfo chat; chat.id = "chat"; chat.isMuted = !archived; chat.isArchived = archived;
          event->chatInfos = {chat};
          model.MessageHandler(event);
        }
        else if (archived)
        {
          auto event = std::make_shared<UpdateArchivedNotify>("tg");
          event->success = true; event->chatId = "chat"; event->isArchived = true;
          model.MessageHandler(event);
        }
        else
        {
          auto event = std::make_shared<UpdateMuteNotify>("tg");
          event->success = true; event->chatId = "chat"; event->isMuted = true;
          model.MessageHandler(event);
        }
        model.Process();
        assert(model.m_Notifications.PendingChats() == 0 && !badgeVisible);
        assert(!model.m_Messages["tg"]["chat"]["old-alert"].isRead); // Suppression is not a read receipt.
      }
    // The opt-in terminal policy may retain muted alerts; archive never does.
    UiConfig::SetBool("muted_notify_unread", true);
    for (const bool snapshot : {false, true})
    {
      UiModel::Impl model(nullptr);
      incoming(model, "opt-in-muted-alert"); model.Process();
      if (snapshot)
      {
        auto event = std::make_shared<NewChatsNotify>("tg"); event->success = true;
        ChatInfo chat; chat.id = "chat"; chat.isMuted = true; event->chatInfos = {chat};
        model.MessageHandler(event);
      }
      else
      {
        auto event = std::make_shared<UpdateMuteNotify>("tg");
        event->success = true; event->chatId = "chat"; event->isMuted = true;
        model.MessageHandler(event);
      }
      model.Process(); assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
      auto archive = std::make_shared<UpdateArchivedNotify>("tg");
      archive->success = true; archive->chatId = "chat"; archive->isArchived = true;
      model.MessageHandler(archive); model.Process();
      assert(model.m_Notifications.PendingChats() == 0 && !badgeVisible);
    }
    UiConfig::SetBool("muted_notify_unread", false);
    for (const bool snapshot : {false, true})
      for (const bool evicted : {false, true})
      {
        UiModel::Impl model(nullptr);
        incoming(model, "mention-alert", "hello", false, "tg", "chat", true);
        incoming(model, "ordinary-alert"); // Newer than the mention: reading it cannot retire this by time.
        model.Process(); assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
        if (evicted) { model.m_Messages.clear(); model.m_MessageVec.clear(); }
        if (snapshot)
        {
          auto event = std::make_shared<NewChatsNotify>("tg"); event->success = true;
          ChatInfo chat; chat.id = "chat"; chat.isMuted = true; event->chatInfos = {chat};
          model.MessageHandler(event);
        }
        else
        {
          auto event = std::make_shared<UpdateMuteNotify>("tg");
          event->success = true; event->chatId = "chat"; event->isMuted = true;
          model.MessageHandler(event);
        }
        model.Process(); assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
        read(model, "mention-alert"); model.Process();
        assert(model.m_Notifications.PendingChats() == 0 && !badgeVisible); // Ordinary alert was purged.
        incoming(model, "late-ordinary"); model.Process();
        assert(model.m_Notifications.PendingChats() == 0);
        incoming(model, "late-mention", "hello", false, "tg", "chat", true); model.Process();
        assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
        auto archive = std::make_shared<UpdateArchivedNotify>("tg");
        archive->success = true; archive->chatId = "chat"; archive->isArchived = true;
        model.MessageHandler(archive); model.Process();
        assert(model.m_Notifications.PendingChats() == 0 && !badgeVisible);
      }
    std::cout << "PASS: muted mentions survive live/snapshot cleanup and evicted history, ordinary alerts retire, future mention policy stays consistent\n";
    std::cout << "PASS: live/snapshot archive and mute transitions retire pending badges without marking read, while opt-in muted alerts remain\n";
  }
  {
    for (const bool cached : {false, true})
      for (const bool replace : {false, true})
      {
        UiModel::Impl model(nullptr);
        incoming(model, "retained"); model.Process();
        auto event = std::make_shared<NewMessagesNotify>("tg");
        event->success = true; event->chatId = "chat";
        ChatMessage retained = model.m_Messages["tg"]["chat"]["retained"];
        retained.isDeleted = true; retained.isRead = true;
        retained.text = replace ? "[This message was deleted]" : "[This message was deleted]\noriginal text";
        retained.fileInfo = replace ? "" : "retained-attachment";
        event->chatMessages = {retained}; model.MessageHandler(event); model.Process();
        assert(model.m_Notifications.PendingChats() == 0);
        auto stale = retained;
        stale.isDeleted = false; stale.isRead = false; stale.text = "stale original text";
        stale.fileInfo = "stale-attachment";
        event->cached = cached; event->chatMessages = {stale};
        model.MessageHandler(event); model.Process();
        const auto& actual = model.m_Messages["tg"]["chat"].at("retained");
        assert(actual.isDeleted && actual.isRead && actual.text == retained.text &&
          actual.fileInfo == retained.fileInfo);
        assert(model.m_MessageVec["tg"]["chat"].size() == 1 && model.m_Notifications.PendingChats() == 0);
        auto file = std::make_shared<NewMessageFileNotify>("tg");
        file->chatId = "chat"; file->msgId = "retained"; file->fileInfo = "download-completed";
        file->downloadFileAction = DownloadFileActionCacheOnly;
        model.MessageHandler(file);
        assert(model.m_Messages["tg"]["chat"].at("retained").fileInfo ==
          (replace ? "" : "download-completed")); // Retained media stays downloadable; redaction stays empty.
        // The same provider ID in another chat/account must remain independent.
        incoming(model, "retained", "unrelated message", cached, "wa", "other");
        assert(!model.m_Messages["wa"]["other"].at("retained").isDeleted);
      }
    std::cout << "PASS: retained deletion state, text and attachments survive stale live/cache replay without cross-chat/account interference\n";
  }
  {
    const bool cacheEnabled = MessageCache::m_CacheEnabled;
    MessageCache::m_CacheEnabled = true;
    for (const std::string profile : {"Telegram_deletedcache", "WhatsApp_deletedcache"})
    {
      auto& db = MessageCache::m_Dbs[profile];
      db.reset(new sqlite::database(":memory:"));
      *db << "CREATE TABLE messages(chatId TEXT,id TEXT,text TEXT,fileInfo TEXT,isRead INT,isDeleted INT);";
      *db << "INSERT INTO messages VALUES('chat','redacted','[This message was deleted]','',1,1),"
        "('chat','retained','[This message was deleted] retained text','original-file',1,1);";
      for (const bool cached : {false, true})
        for (const bool staleLoaded : {false, true})
        {
          UiModel::Impl model(nullptr);
          if (staleLoaded)
          {
            ChatMessage stale; stale.id = "retained"; stale.text = "stale undeleted text";
            model.m_Messages[profile]["chat"][stale.id] = stale;
            model.m_MessageVec[profile]["chat"].push_back(stale.id);
          }
          incoming(model, "retained", "stale undeleted text", cached, profile);
          incoming(model, "redacted", "stale undeleted text", cached, profile);
          model.Process();
          const auto& retained = model.m_Messages[profile]["chat"].at("retained");
          const auto& redacted = model.m_Messages[profile]["chat"].at("redacted");
          assert(retained.isDeleted && retained.isRead && retained.text == "[This message was deleted] retained text" &&
            retained.fileInfo == "original-file");
          assert(redacted.isDeleted && redacted.isRead && redacted.text == "[This message was deleted]" && redacted.fileInfo.empty());
          assert(model.m_Notifications.PendingChats() == 0);
          model.m_Messages.clear(); model.m_MessageVec.clear(); // Evict both restored overlays and replay again.
          incoming(model, "retained", "late provider replay", cached, profile);
          assert(model.m_Messages[profile]["chat"].at("retained").isDeleted);
          incoming(model, "retained", "ordinary other chat", cached, profile, "other");
          assert(!model.m_Messages[profile]["other"].at("retained").isDeleted);
        }
      MessageCache::m_Dbs.erase(profile);
    }
    MessageCache::m_CacheEnabled = cacheEnabled;
    std::cout << "PASS: production cache deletion overlays protect evicted/stale-loaded history from live/cache replay without marking other chats read\n";
  }
  {
    UiModel::Impl model(nullptr);
    for (const std::string profile : {"Telegram_edits", "WhatsAppMd_edits"})
    {
      incoming(model, "edit-message", "original", false, profile);
      auto edited = model.m_Messages[profile]["chat"].at("edit-message");
      edited.text = "updated ✓"; edited.isEdited = true;
      auto event = std::make_shared<NewMessagesNotify>(profile);
      event->success = true; event->chatId = "chat"; event->contentUpdate = true;
      auto original = edited; original.text = "updated ✓"; original.isRead = !edited.isRead;
      original.timeSent += 5000;
      event->chatMessages = {original};
      model.MessageHandler(event);
      auto stale = edited; stale.text = "original"; stale.isEdited = false;
      event->cached = true; event->chatMessages = {stale};
      model.MessageHandler(event);
      const auto& shown = model.m_Messages[profile]["chat"].at("edit-message");
      assert(shown.isEdited && shown.text == "updated ✓" && shown.timeSent == edited.timeSent);
      assert(model.m_MessageVec[profile]["chat"].size() == 1);
    }
    std::cout << "PASS: Telegram and WhatsApp live edits survive stale cached replay without duplicate rows\n";
  }
  {
    UiModel::Impl model(nullptr);
    const std::string profile = "WhatsAppMd_requestedhistory";
    incoming(model, "pending", "live unread", false, profile);
    model.Process();
    assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
    const auto beforeBells = bells, beforeClears = clears;
    auto protocol = std::make_shared<HistoricalTestProtocol>();
    model.m_Protocols[profile] = protocol;
    auto& live = model.m_Messages[profile]["chat"].at("pending");
    live.fileInfo = "live-downloaded-file";
    const auto liveTime = live.timeSent;
    auto knownRead = live; knownRead.id = "already-read"; knownRead.isRead = true;
    knownRead.timeSent = liveTime + 1;
    model.m_Messages[profile]["chat"][knownRead.id] = knownRead;
    model.m_MessageVec[profile]["chat"].push_back(knownRead.id);
    ChatInfo next; next.id = "next"; next.lastMessageTime = 9000;
    ChatInfo current; current.id = "chat"; current.lastMessageTime = 8000; current.isUnread = true;
    model.m_ChatInfos[profile]["chat"] = current;
    model.m_ChatInfos[profile]["next"] = next;
    model.m_ChatVec = {{profile, "next"}, {profile, "chat"}};
    model.m_ChatSet[profile] = {"next", "chat"};
    model.m_CurrentChat = {profile, "chat"}; model.m_CurrentChatIndex = 1;
    model.m_SelectMessageActive = true; model.m_MessageOffset[profile]["chat"] = 0;
    model.m_HistoryInteraction = true; model.m_HomeFetchAll = true;
    const auto order = model.m_ChatVec;
    auto event = std::make_shared<NewMessagesNotify>(profile);
    event->success = true; event->chatId = "chat"; event->historical = true;
    event->sequence = true; event->cached = false;
    ChatMessage historical = live; historical.id = "old-history";
    historical.timeSent = 10; historical.isRead = true;
    ChatMessage staleUnread = live; staleUnread.isRead = true; staleUnread.timeSent = liveTime + 1000;
    staleUnread.fileInfo = "older-cache-file";
    ChatMessage staleRead = knownRead; staleRead.isRead = false;
    event->chatMessages = {historical, staleUnread, staleRead};
    model.MessageHandler(event); model.Process();
    assert(model.m_Notifications.PendingChats() == 1 && badgeVisible);
    assert(bells == beforeBells && clears == beforeClears);
    assert(!model.m_Notifications.IsRead({profile, "chat"}, "pending"));
    const auto& restored = model.m_Messages[profile]["chat"].at("pending");
    assert(!restored.isRead && restored.timeSent == liveTime && restored.fileInfo == "live-downloaded-file");
    assert(model.m_Messages[profile]["chat"].at("already-read").isRead);
    assert(model.m_ChatVec == order && model.m_CurrentChat == std::make_pair(profile, std::string("chat")));
    assert(model.m_CurrentChatIndex == 1 && model.m_SelectMessageActive && model.m_HistoryInteraction && model.m_HomeFetchAll);
    assert(model.m_MessageVec[profile]["chat"].at(model.m_MessageOffset[profile]["chat"]) == "pending");
    assert(model.m_MessageVec[profile]["chat"].back() == "old-history");
    assert(model.m_OldestMessageId[profile]["chat"] == "old-history" && model.m_OldestMessageTime[profile]["chat"] == 10);
    assert(model.m_ChatInfos[profile]["chat"].isUnread && !model.m_ChatInfos[profile]["chat"].isArchived);
    assert(model.m_ChatInfos[profile]["chat"].lastMessageTime == current.lastMessageTime);
    // Requested history in next, unknown and archived chats must not start
    // provider lookups, pagination cascades or change current list metadata.
    for (const std::string chat : {"next", "unknown", "archived"})
    {
      if (chat == "archived")
      {
        auto archived = current; archived.id = chat; archived.isArchived = true;
        model.m_ChatInfos[profile][chat] = archived;
      }
      event->chatId = chat; event->chatMessages = {historical};
      model.MessageHandler(event);
      assert(model.m_Messages[profile][chat].count("old-history"));
    }
    assert(!model.m_ChatInfos[profile].count("unknown"));
    assert(model.m_ChatInfos[profile]["archived"].isArchived);
    assert(model.m_ChatVec == order && protocol->requests.empty());
    assert(model.m_HistoryInteraction && model.m_HomeFetchAll && model.m_Notifications.PendingChats() == 1);
    std::cout << "PASS: requested historical snapshots preserve live read/download state, unread badges, chat order/metadata and interaction while storing sorted history without provider requests\n";
  }
  {
    for (const std::string profile : {"Telegram_fixture", "WhatsApp_fixture"})
    {
      UiModel::Impl model(nullptr);
      for (const std::string text : {"[Joined]", "[Left]", "[Added Alice]", "[Removed Bob]"})
      {
        incoming(model, text, text, true, profile);
        assert(!model.GetChatIsUnread(profile, "chat"));
      }
      const int beforeBells = bells;
      incoming(model, "normal", "real unread message", false, profile);
      model.Process();
      assert(model.GetChatIsUnread(profile, "chat") && bells == beforeBells + 1);
      incoming(model, "join-after-unread", "[Joined]", false, profile);
      model.Process();
      assert(model.GetChatIsUnread(profile, "chat") && bells == beforeBells + 1);
      const auto activity = model.m_ChatInfos[profile]["chat"].lastMessageTime;
      assert(activity == model.m_Messages[profile]["chat"].at("join-after-unread").timeSent);
      read(model, "normal", "", profile);
      assert(!model.GetChatIsUnread(profile, "chat"));
      incoming(model, "leave-after-read", "[Left]", false, profile);
      assert(!model.GetChatIsUnread(profile, "chat"));
      // A provider refresh with a raw service unread count must not restore it.
      auto refresh = std::make_shared<NewChatsNotify>(profile);
      refresh->success = true;
      ChatInfo info; info.id = "chat"; info.isUnread = true;
      refresh->chatInfos = {info};
      model.MessageHandler(refresh);
      assert(!model.GetChatIsUnread(profile, "chat"));
      assert(model.m_Messages[profile]["chat"].size() == 7);
    }
    std::cout << "production unread markers: membership-only, earlier unread/read message, cached replay and provider refresh passed for both services\n";
  }
  {
    for (const std::string profile : {"Telegram_fixture", "WhatsApp_fixture"})
    {
      UiModel::Impl model(nullptr);
      incoming(model, "source", "🙂 hello", true, profile);
      model.m_CurrentChat = {profile, "chat"};
      model.SetSelectMessageActive(true);
      model.m_ReplyQuotes[model.m_CurrentChat] = {"source", "hello"};
      ChatMessage reply;
      model.AddQuoteFromSelectedMessage(reply);
      assert(reply.quotedText == "hello");
      assert(profile.rfind("Telegram", 0) == 0 ? reply.quotedId == "source" : reply.quotedId.rfind("3EB0", 0) == 0);
      assert(reply.quotedOffset == (profile.rfind("Telegram", 0) == 0 ? 3 : -1));
      assert(model.m_Messages[profile]["chat"].at("source").text == "🙂 hello");
      model.m_ReplyQuotes[model.m_CurrentChat] = {"source", "custom words"};
      ChatMessage custom;
      model.AddQuoteFromSelectedMessage(custom);
      assert(custom.quotedText == (profile.rfind("Telegram", 0) == 0 ? "🙂 hello" : "custom words"));
      model.SetSelectMessageActive(false);
      assert(model.m_ReplyQuotes.empty());
      model.m_ReplyQuotes[model.m_CurrentChat] = {"other-source", "wrong quote"};
      ChatMessage unchanged;
      model.AddQuoteFromSelectedMessage(unchanged);
      assert(unchanged.quotedText == "🙂 hello");
    }
    std::cout << "PASS: custom reply quotes preserve source text, detach modified WhatsApp references, validate Telegram excerpts and UTF-16 offsets, isolate selections and clear on cancel/send\n";
  }
  TestViewOnceTerminal(argv[1]);
  TestHistoryEmojiRendering(argv[1], "xterm-256color", "xterm", 24, 96);
  TestHistoryEmojiRendering(argv[1], "screen", "screen", 24, 96);
  TestHistoryEmojiRendering(argv[1], "screen", "screen-wide", 64, 216);
  if (argc == 3)
  {
    // Actual compiled UiModel -> screen's outer tty -> Kitty -> NSDockTile ACK.
    liveDock = true;
    UiModel::Impl model(nullptr);
    auto settle = [&](bool expected) {
      for (int i = 0; i < 40; ++i)
      {
        model.m_NextBadgeSyncMs = 0;
        model.Process();
        if (badgeVisible == expected && SetKittyBadge(expected)) return;
        usleep(50000);
      }
      assert(false && "Kitty did not acknowledge the real Dock badge");
    };
    for (int cycle = 0; cycle < 5; ++cycle)
    {
      const auto id = "live" + std::to_string(cycle);
      incoming(model, id); settle(true);
      read(model, id); settle(false);
    }
    incoming(model, "live-orphan", "hello", false, "wa");
    incoming(model, "live-newer", "hello", false, "wa");
    settle(true);
    read(model, "live-newer", "", "wa");
    settle(false); // Clear the real Dock badge without a receipt for live-orphan.
    std::cout << "missing older receipt through screen to real Kitty Dock: passed\n";
    std::cout << "production handlers through screen to real Kitty NSDockTile: 5 set/read/clear cycles passed\n";
  }
}
