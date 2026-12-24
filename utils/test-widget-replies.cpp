// Integration test: real file bridge + real temporary cache + fake protocol.
// No user profiles, UI selection, read-receipt requests, or network access.
#include <cassert>
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sys/time.h>
#include "appconfig.h"
#include "widgetreplies.h"
#include "peekdownloads.h"

struct FakeProtocol : Protocol {
  std::atomic<int> calls{0};
  std::atomic<int> reads{0};
  std::atomic<int> downloads{0};
  std::atomic<int> pollLoads{0}, pollVotes{0};
  std::vector<int> choices;
  std::atomic<bool> success{true};
  std::string profile, chat, text;
  explicit FakeProtocol(std::string p) : profile(std::move(p)) {}
  std::string GetProfileId() const override { return profile; }
  std::string GetProfileDisplayName() const override { return profile; }
  bool HasFeature(ProtocolFeature) const override { return false; }
  bool IsGroupChat(const std::string&) const override { return false; }
  std::string GetSelfId() const override { return "self"; }
  bool SetupProfile(const std::string&, std::string&) override { return false; }
  bool LoadProfile(const std::string&, const std::string&) override { return false; }
  bool CloseProfile() override { return true; }
  bool Login() override { return false; }
  bool Logout() override { return true; }
  void SetMessageHandler(const std::function<void(std::shared_ptr<ServiceMessage>)>&) override {}
  bool expectQuote = false;
  ChatMessage lastSent;
  void SendRequest(std::shared_ptr<RequestMessage> request) override {
    if (request->GetMessageType() == GetPollVotesRequestType) {
      auto poll = std::static_pointer_cast<GetPollVotesRequest>(request);
      assert(poll->chatId == "right-chat" && poll->msgId == "poll-ref" && !poll->includeVoters);
      PollVoteInfo info;
      info.optionTexts = {"Tea 🍵 (2 votes, 67%)", "Coffee \"iced\"\n(1 vote, 33%)"};
      info.selectedOptionIndexes = {0}; info.maxChoices = 2;
      info.selectionKnown = info.canVote = info.canRetract = true;
      info.summary = "3 total voters";
      info.votes.push_back({0, "SHOULD_NOT_LEAK"});
      poll->onResult(info);
      assert(poll->isCancelled());
      info.summary = "Duplicate callback must be ignored";
      poll->onResult(info);
      ++pollLoads;
      return;
    }
    if (request->GetMessageType() == VotePollRequestType) {
      auto vote = std::static_pointer_cast<VotePollRequest>(request);
      assert(vote->chatId == "right-chat" && vote->msgId == "poll-ref" && vote->senderId == "sender" && !vote->isOutgoing);
      choices = vote->optionIndexes;
      vote->onResult(success, success ? "Vote sent" : "Rejected");
      ++pollVotes;
      return;
    }
    if (request->GetMessageType() == DownloadFileRequestType) {
      auto download = std::static_pointer_cast<DownloadFileRequest>(request);
      assert(download->chatId == "right-chat" && download->msgId == "ordinary-photo");
      assert(download->downloadFileAction == DownloadFileActionCacheOnly);
      ++downloads;
      return;
    }
    if (request->GetMessageType() == MarkMessageReadRequestType) {
      auto read = std::static_pointer_cast<MarkMessageReadRequest>(request);
      assert(read->chatId == "right-chat" && read->msgId == "reference" && read->senderId == "sender");
      assert(!read->readAllReactions);
      read->onResult(success);
      ++reads;
      return;
    }
    assert(request->GetMessageType() == SendMessageRequestType);
    auto send = std::static_pointer_cast<SendMessageRequest>(request);
    if (!expectQuote) assert(send->chatMessage.quotedId.empty()); // Normal requests never become quotes.
    lastSent = send->chatMessage;
    assert(send->chatMessage.fileInfo.empty());
    chat = send->chatId; text = send->chatMessage.text;
    send->onResult(success);
    ++calls;
  }
};

static std::string Read(const std::string& path) {
  std::ifstream file(path);
  return std::string(std::istreambuf_iterator<char>(file), {});
}
static void Write(const std::string& path, const std::string& data) {
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  assert(fd >= 0 && write(fd, data.data(), data.size()) == (ssize_t)data.size());
  close(fd);
}
static void Await(const std::function<bool()>& ready) {
  for (int i=0; i<150 && !ready(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  assert(ready());
}

int main() {
  FileInfo file;
  file.fileStatus = FileStatusNotDownloaded;
  file.fileId = "synthetic-remote";
  file.filePath = "[Photo]";
  file.fileType = "image/jpeg";
  const auto legacy = ProtocolUtil::FileInfoToHex(file);
  assert(std::count(legacy.begin(), legacy.end(), ',') == 3);
  assert(!ProtocolUtil::FileInfoFromHex(legacy).isViewOnce);
  file.isViewOnce = true;
  const auto encoded = ProtocolUtil::FileInfoToHex(file);
  const auto decoded = ProtocolUtil::FileInfoFromHex(encoded);
  assert(decoded.isViewOnce && decoded.fileId == file.fileId && decoded.filePath == file.filePath);
  assert(decoded.fileStatus == file.fileStatus && decoded.fileType == "image/jpeg");
  assert(ProtocolUtil::FileInfoFromHex(encoded.substr(0, encoded.size() - 1)).isViewOnce);
  ChatMessage sensitive;
  sensitive.fileInfo = encoded;
  assert(ProtocolUtil::IsViewOnce(sensitive));
  sensitive.fileInfo = legacy;
  sensitive.text = "[View once] caption";
  assert(ProtocolUtil::IsViewOnce(sensitive));
  sensitive.text = "[View-once photo]\ncaption";
  assert(ProtocolUtil::IsViewOnce(sensitive));
  sensitive.text = "ordinary caption mentioning [View once]";
  assert(!ProtocolUtil::IsViewOnce(sensitive));
  char temporary[] = "/tmp/nchat-widget-replies.XXXXXX";
  const char* root = mkdtemp(temporary);
  assert(root);
  FileUtil::SetApplicationDir(root);
  AppConfig::Init(); MessageCache::Init();
  const std::string profile = "Telegram_test";
  MessageCache::AddProfile(profile, false, 1, false, false);
  ChatMessage message;
  message.id = "reference"; message.senderId = "sender"; message.text = "cached incoming";
  message.timeSent = 1000; message.isOutgoing = false; message.isRead = false;
  MessageCache::AddMessages(profile, "right-chat", "", {message});
  std::vector<ChatMessage> cached;
  Await([&] { cached.clear(); return MessageCache::GetOneMessage(profile, "right-chat", "reference", cached); });
  auto fake = std::make_shared<FakeProtocol>(profile);
  const std::string waProfile = "WhatsAppMd_test";
  MessageCache::AddProfile(waProfile, false, 1, false, false);
  MessageCache::AddMessages(waProfile, "right-chat", "", {message});
  Await([&] { cached.clear(); return MessageCache::GetOneMessage(waProfile, "right-chat", "reference", cached); });
  auto waFake = std::make_shared<FakeProtocol>(waProfile);
  ChatMessage pollMessage = message;
  pollMessage.id = "poll-ref"; pollMessage.text = "[Poll] Lunch?\n• Tea\n• Coffee";
  for (const auto& account : {profile, waProfile}) {
    MessageCache::AddMessages(account, "right-chat", "", {pollMessage});
    Await([&] { cached.clear(); return MessageCache::GetOneMessage(account, "right-chat", "poll-ref", cached); });
  }
  const std::string dir = std::string(root) + "/widget-replies";
  {
    WidgetReplies server({{profile, fake}, {waProfile, waFake}});
    std::istringstream marker(Read(dir + "/server"));
    std::string pid, nonce; marker >> pid >> nonce;
    assert(nonce.size() == 32);
    auto path = [&](int id) { std::ostringstream out; out << dir << "/" << std::setfill('0') << std::setw(32) << std::hex << id; return out.str(); };
    auto payload = [&](const std::string& chat, const std::string& text, const std::string& session) {
      return session + "\n" + StrUtil::StrToHex(profile) + "\n" + StrUtil::StrToHex(chat) + "\n" +
        StrUtil::StrToHex("reference") + "\n" + StrUtil::StrToHex(text) + "\n";
    };
    const std::string text = "Hello 🐢\nQuotes ' \" and $(not a command)";
    Write(path(1) + ".request", payload("right-chat", text, nonce));
    Await([&] { return fake->calls == 1; });
    assert(fake->chat == "right-chat" && fake->text == text);
    assert(Read(path(1) + ".result") == "accepted\n");
    Write(path(1) + ".request", payload("right-chat", text, nonce));
    Await([&] { return access((path(1) + ".request").c_str(), F_OK) != 0; });
    assert(fake->calls == 1); // Duplicate request IDs cannot submit twice.
    for (int id : {2, 3, 4, 5, 6}) {
      std::string body = payload(id == 2 ? "wrong-chat" : "right-chat",
        id == 3 ? " \t\n" : id == 4 ? std::string(4001, 'x') : id == 6 ? std::string("\xff", 1) : text,
        id == 5 ? std::string(32, '0') : nonce);
      Write(path(id) + ".request", body);
      Await([&] { return Read(path(id) + ".result") == "rejected\n"; });
    }
    Write(path(7) + ".request", payload("right-chat", text, nonce));
    timeval old[2] = {{time(nullptr)-60,0},{time(nullptr)-60,0}};
    utimes((path(7) + ".request").c_str(), old);
    Await([&] { return Read(path(7) + ".result") == "rejected\n"; });
    assert(fake->calls == 1);
    fake->success = false;
    Write(path(8) + ".request", payload("right-chat", "failure test", nonce));
    Await([&] { return fake->calls == 2; });
    assert(Read(path(8) + ".result") == "failed\n");
    cached.clear();
    assert(MessageCache::GetOneMessage(profile, "right-chat", "reference", cached));
    assert(!cached.front().isRead);
    fake->success = true;
    Write(path(10) + ".read", payload("right-chat", "mark-read", nonce));
    Await([&] { return Read(path(10) + ".result") == "accepted\n"; });
    assert(fake->reads == 1 && fake->calls == 2);
    Write(path(10) + ".read", payload("right-chat", "mark-read", nonce));
    Await([&] { return access((path(10) + ".read").c_str(), F_OK) != 0; });
    assert(fake->reads == 1);
    Write(path(11) + ".read", payload("wrong-chat", "mark-read", nonce));
    Await([&] { return Read(path(11) + ".result") == "rejected\n"; });
    Write(path(12) + ".read", payload("right-chat", "reply must not become a read", nonce));
    Await([&] { return Read(path(12) + ".result") == "rejected\n"; });
    fake->success = false;
    Write(path(13) + ".read", payload("right-chat", "mark-read", nonce));
    Await([&] { return Read(path(13) + ".result") == "failed\n"; });
    assert(fake->reads == 2 && fake->calls == 2);
    const std::string waPayload = nonce + "\n" + StrUtil::StrToHex(waProfile) + "\n" +
      StrUtil::StrToHex("right-chat") + "\n" + StrUtil::StrToHex("reference") + "\n" + StrUtil::StrToHex("mark-read") + "\n";
    Write(path(14) + ".read", waPayload);
    Await([&] { return Read(path(14) + ".result") == "accepted\n"; });
    assert(waFake->reads == 1 && waFake->calls == 0 && fake->reads == 2);
    cached.clear();
    assert(MessageCache::GetOneMessage(profile, "right-chat", "reference", cached) && !cached.front().isRead);
    std::cout << "PASS: explicit mark-read uses exact chat/message/sender, no text send, no cache rewrite, duplicates rejected and failures acknowledged\n";
    int next = 100;
    for (auto service : {fake, waFake}) {
      auto pollPayload = [&](const std::string& target, const std::string& id, const std::string& value) {
        return nonce + "\n" + StrUtil::StrToHex(service->profile) + "\n" + StrUtil::StrToHex(target) + "\n" +
          StrUtil::StrToHex(id) + "\n" + StrUtil::StrToHex(value) + "\n";
      };
      service->success = true;
      const auto query = path(next++);
      Write(query + ".poll", pollPayload("right-chat", "poll-ref", "poll-info"));
      Await([&] { return Read(query + ".result") == "accepted\n"; });
      const auto data = Read(query + ".result.poll-data");
      assert(data.find("3 total voters") != std::string::npos && data.find("SHOULD_NOT_LEAK") == std::string::npos);
      assert(data.find("Duplicate callback") == std::string::npos && data.find("\\\"iced\\\"") != std::string::npos);
      assert(service->pollLoads == 1 && service->pollVotes == 0);
      for (const auto& selection : {"1", "0,1", "withdraw"}) {
        const auto vote = path(next++);
        Write(vote + ".vote", pollPayload("right-chat", "poll-ref", selection));
        Await([&] { return Read(vote + ".result") == "accepted\n"; });
        if (std::string(selection) == "1") assert(service->choices == std::vector<int>{1});
        else if (std::string(selection) == "0,1") assert((service->choices == std::vector<int>{0,1}));
        else assert(service->choices.empty());
        const int calls = service->pollVotes;
        Write(vote + ".vote", pollPayload("right-chat", "poll-ref", selection));
        Await([&] { return access((vote + ".vote").c_str(), F_OK) != 0; });
        assert(service->pollVotes == calls);
      }
      for (const auto& selection : {"1,1", "-1", "100", "1,", ",1", "1,abc"}) {
        const auto vote = path(next++);
        Write(vote + ".vote", pollPayload("right-chat", "poll-ref", selection));
        Await([&] { return Read(vote + ".result") == "rejected\n"; });
      }
      for (const auto& target : {"wrong-chat", "right-chat"}) {
        const auto bad = path(next++);
        Write(bad + ".poll", pollPayload(target, std::string(target) == "right-chat" ? "reference" : "poll-ref", "poll-info"));
        Await([&] { return Read(bad + ".result") == "rejected\n"; });
      }
      service->success = false;
      const auto failed = path(next++);
      Write(failed + ".vote", pollPayload("right-chat", "poll-ref", "1"));
      Await([&] { return Read(failed + ".result") == "failed\n"; });
      service->success = true;
      cached.clear();
      assert(MessageCache::GetOneMessage(service->profile, "right-chat", "poll-ref", cached) && !cached.front().isRead);
    }
    assert(fake->calls == 2 && fake->reads == 2 && waFake->calls == 0 && waFake->reads == 1);
    std::cout << "PASS: widget polls use exact account/chat/message, metadata-only results, explicit single/multiple/withdraw votes, duplicate protection and unchanged read flags on both services\n";
    waFake->expectQuote = true;
    for (int detached : {0, 1}) {
      const int id = 500 + detached;
      const std::string body = nonce + "\n" + StrUtil::StrToHex(waProfile) + "\n" +
        StrUtil::StrToHex("right-chat") + "\n" + StrUtil::StrToHex("reference") + "\n" +
        StrUtil::StrToHex("Custom quote\nReply body") + "\n" + (detached ? "detached\n" : "");
      Write(path(id) + ".quote", body);
      Await([&] { return Read(path(id) + ".result") == "accepted\n"; });
      assert(waFake->lastSent.quotedText == "Custom quote" && waFake->lastSent.text == "Reply body");
      assert(waFake->lastSent.quotedSender == "sender");
      assert(detached ? waFake->lastSent.quotedId != "reference" : waFake->lastSent.quotedId == "reference");
    }
    std::cout << "PASS: explicit native/detached quote probes keep reference sender, separate quote/body and require current-session authentication\n";
    waFake->expectQuote = false;
    const std::string group = "1234@g.us";
    MessageCache::AddMessages(waProfile, group, "", {message});
    Await([&] { cached.clear(); return MessageCache::GetOneMessage(waProfile, group, "reference", cached); });
    auto line = [](const std::string& name, const std::string& id) {
      return StrUtil::StrToHex(name) + " " + StrUtil::StrToHex(id) + "\n"; };
    auto mentionBody = [&](const std::string& account, const std::string& target, const std::string& value, const std::string& people) {
      return nonce + "\n" + StrUtil::StrToHex(account) + "\n" + StrUtil::StrToHex(target) + "\n" +
        StrUtil::StrToHex("reference") + "\n" + StrUtil::StrToHex(value) + "\n" + people; };
    const std::string greeting = "Hi @[Ann Lee] @[Bo] \xf0\x9f\x8e\x84";
    const std::string both = line("Ann Lee", "111@lid") + line("Bo", "222@s.whatsapp.net");
    const int before = waFake->calls, telegramBefore = fake->calls;
    Write(path(600) + ".mention", mentionBody(waProfile, group, greeting, both));
    Await([&] { return Read(path(600) + ".result") == "accepted\n"; });
    assert(waFake->calls == before + 1 && waFake->chat == group && waFake->text == greeting);
    assert(waFake->lastSent.quotedId.empty() && (waFake->lastSent.mentions ==
      std::map<std::string, std::string>{{"Ann Lee", "111@lid"}, {"Bo", "222@s.whatsapp.net"}}));
    Write(path(600) + ".mention", mentionBody(waProfile, group, greeting, both));
    Await([&] { return access((path(600) + ".mention").c_str(), F_OK) != 0; });
    assert(waFake->calls == before + 1);
    int bad = 601;
    for (const auto& body : {mentionBody(waProfile, group, greeting, ""), mentionBody(waProfile, group, greeting, line("Cy", "333@lid")),
        mentionBody(waProfile, group, greeting, line("Bo", "x22@lid")), mentionBody(waProfile, group, greeting, line("Bo", "222@g.us")),
        mentionBody(waProfile, group, greeting, line("Bo", "222")), mentionBody(waProfile, group, greeting, "zz 11\n"),
        mentionBody(waProfile, group, greeting, line("Bo", "222@lid") + line("Bo", "333@lid")),
        mentionBody(waProfile, "right-chat", greeting, both), mentionBody(profile, "right-chat", greeting, both)}) {
      Write(path(bad) + ".mention", body);
      Await([&] { return Read(path(bad) + ".result") == "rejected\n"; });
      ++bad;
    }
    Write(path(620) + ".request", mentionBody(waProfile, group, greeting, both)); // Plain replies still take no extras.
    Await([&] { return Read(path(620) + ".result") == "rejected\n"; });
    assert(waFake->calls == before + 1 && fake->calls == telegramBefore);
    std::cout << "PASS: group mentions notify exact WhatsApp users once; unknown, malformed, duplicate, private and Telegram targets are rejected\n";

  }
  assert(access((dir + "/server").c_str(), F_OK) != 0);
  {
    PeekDownloads server({{profile, fake}});
    for (const std::string& id : {"flagged-photo", "legacy-photo", "ordinary-photo"}) {
      ChatMessage photo = message;
      photo.id = id;
      photo.fileInfo = id == "flagged-photo" ? encoded : legacy;
      photo.text = id == "legacy-photo" ? "[View once] caption" : "photo caption";
      MessageCache::AddMessages(profile, "right-chat", "", {photo});
      Await([&] { cached.clear(); return MessageCache::GetOneMessage(profile, "right-chat", id, cached); });
      const std::string request = std::string(root) + "/peek-downloads/" + std::string(32, 'a') + ".request";
      Write(request, StrUtil::StrToHex(profile) + "\n" + StrUtil::StrToHex("right-chat") + "\n" +
        StrUtil::StrToHex(id) + "\n");
      Await([&] { return access(request.c_str(), F_OK) != 0; });
    }
    Await([&] { return fake->downloads == 1; });
    assert(fake->reads == 2 && fake->calls == 2);
    std::cout << "PASS: view-once metadata round trips, legacy labels block peek downloads, ordinary images still download\n";
  }
  MessageCache::Cleanup(); AppConfig::Cleanup();
  FileUtil::RmDir(root);
  std::cout << "PASS: exact recipient/text, Unicode/newlines, no receipt requests, unchanged cache read flag, duplicate prevention, stale sessions, expired requests, invalid text, failures and shutdown\n";
}
