// Real WhatsApp contact bridge and cache; no accounts or network are opened.
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "protocol.h"
#include "config.h"
#include "sysutil.h"
#include <sqlite_modern_cpp.h>
#define private public
#include "wmchat.h"
#include "messagecache.h"
#undef private
#include <cassert>
#include <cstring>
#include <dlfcn.h>
#include <iostream>

int main()
{
  const std::string profile = "WhatsAppMd_offline_names";
  auto& db = MessageCache::m_Dbs[profile];
  db = std::make_unique<sqlite::database>(":memory:");
  *db << "CREATE TABLE contacts2(id TEXT UNIQUE ON CONFLICT REPLACE, name TEXT, phone TEXT, isSelf INT, isAlias INT);";
  *db << "INSERT INTO contacts2 VALUES('older@g.us','Earlier Group','',0,0),"
         "('person@s.whatsapp.net','Saved Person','15550002',0,0);";
  // Match nchat's local plugin loading: globally linking the Go SQLite copy
  // would interpose on the application's separate native SQLite library.
  void* library = dlopen("./build/lib/libwmchat.dylib", RTLD_NOW | RTLD_LOCAL);
  assert(library);
  auto create = reinterpret_cast<WmChat*(*)()>(dlsym(library, "CreateWmChat"));
  auto add = reinterpret_cast<void(*)(int, WmChat*)>(dlsym(library, "_ZN6WmChat11AddInstanceEiPS_"));
  auto remove = reinterpret_cast<void(*)(int)>(dlsym(library, "_ZN6WmChat14RemoveInstanceEi"));
  auto notify = reinterpret_cast<decltype(&WmNewContactsNotify)>(dlsym(library, "WmNewContactsNotify"));
  auto statusNotify = reinterpret_cast<decltype(&WmNewStatusNotify)>(dlsym(library, "WmNewStatusNotify"));
  auto setStatus = reinterpret_cast<decltype(&WmSetStatus)>(dlsym(library, "WmSetStatus"));
  auto clearStatus = reinterpret_cast<decltype(&WmClearStatus)>(dlsym(library, "WmClearStatus"));
  assert(create && add && remove && notify && statusNotify && setStatus && clearStatus);
  std::unique_ptr<WmChat> provider(create());
  add(-801, provider.get());
  auto batch = [&](const std::string& name)
  {
    // Simulate a refresh whose group request failed, and an offline startup batch.
    notify(-801, strdup("person@s.whatsapp.net"), strdup(name.c_str()), strdup("15550002"), 0, 0, 1);
    notify(-801, strdup("alias@lid"), strdup("Saved Alias"), strdup("15550003"), 0, 1, 2);
    assert(provider->m_RequestsQueue.size() == 1);
    auto deferred = std::static_pointer_cast<DeferNotifyRequest>(provider->m_RequestsQueue.front());
    provider->m_RequestsQueue.pop_front();
    auto event = std::static_pointer_cast<NewContactsNotify>(deferred->serviceMessage);
    assert(!event->fullSync && event->contactInfos.size() == 2);
    assert(provider->m_ContactInfos.empty());
    auto request = std::make_shared<MessageCache::AddContactsRequest>();
    request->profileId = profile;
    request->fullSync = event->fullSync;
    request->contactInfos = event->contactInfos;
    MessageCache::PerformRequest(request);
  };
  batch("Renamed Person");
  batch("Renamed Again");
  std::string name;
  *db << "SELECT name FROM contacts2 WHERE id='older@g.us';" >> name;
  assert(name == "Earlier Group");
  *db << "SELECT name FROM contacts2 WHERE id='person@s.whatsapp.net';" >> name;
  assert(name == "Renamed Again");
  int alias = 0, count = 0;
  *db << "SELECT isAlias FROM contacts2 WHERE id='alias@lid';" >> alias;
  *db << "SELECT count(*) FROM contacts2;" >> count;
  assert(alias == 1 && count == 3);
  MessageCache::m_MessageHandler = [&](std::shared_ptr<ServiceMessage> message)
  {
    auto fetched = std::static_pointer_cast<NewContactsNotify>(message);
    assert(fetched->contactInfos.size() == 3);
    count = 0;
    for (const auto& contact : fetched->contactInfos)
      if (contact.id == "older@g.us" && contact.name == "Earlier Group") ++count;
    assert(count == 1);
  };
  auto fetch = std::make_shared<MessageCache::FetchContactsRequest>();
  fetch->profileId = profile;
  MessageCache::PerformRequest(fetch);
  MessageCache::m_MessageHandler = nullptr;
  // A live join/rename uses NotifyDirect and must merge into the durable cache.
  *db << "INSERT INTO contacts2 VALUES('12030004@g.us','12030004@g.us','',0,0);";
  for (const std::string title : {"New Study Group", "Renamed Study Group"})
  {
    notify(-801, strdup("12030004@g.us"), strdup(title.c_str()), strdup(""), 0, 0, 0);
    assert(provider->m_RequestsQueue.size() == 1);
    auto deferred = std::static_pointer_cast<DeferNotifyRequest>(provider->m_RequestsQueue.front());
    provider->m_RequestsQueue.pop_front();
    auto event = std::static_pointer_cast<NewContactsNotify>(deferred->serviceMessage);
    assert(!event->fullSync && event->contactInfos.size() == 1);
    assert(event->contactInfos.front().id == "12030004@g.us" && event->contactInfos.front().name == title);
    assert(!event->contactInfos.front().isSelf && !event->contactInfos.front().isAlias);
    auto update = std::make_shared<MessageCache::AddContactsRequest>();
    update->profileId = profile; update->fullSync = event->fullSync;
    update->contactInfos = event->contactInfos;
    MessageCache::PerformRequest(update);
    *db << "SELECT name FROM contacts2 WHERE id='12030004@g.us';" >> name;
    assert(name == title);
    *db << "SELECT name FROM contacts2 WHERE id='older@g.us';" >> name;
    assert(name == "Earlier Group");
  }
  for (const auto seconds : {1793872800, 0})
  {
    statusNotify(-801, strdup("person@s.whatsapp.net"), strdup("alias@lid"), 0, seconds);
    assert(provider->m_RequestsQueue.size() == 1);
    auto deferred = std::static_pointer_cast<DeferNotifyRequest>(provider->m_RequestsQueue.front());
    provider->m_RequestsQueue.pop_front();
    auto event = std::static_pointer_cast<ReceiveStatusNotify>(deferred->serviceMessage);
    assert(event->userId == "person@s.whatsapp.net" && !event->isOnline);
    assert(event->aliasId == "alias@lid");
    assert(event->timeSeen == (seconds ? 1793872800000LL : TimeSeenNone));
  }
  // Actual Go-to-C++ connection flags must reach the UI on socket reconnect,
  // but the first connection retains Login()'s existing notification.
  setStatus(-801, 1 << 2); // FlagOnline.
  assert(provider->m_RequestsQueue.empty());
  setStatus(-801, 1 << 3); // A non-connection flag cannot renew presence.
  assert(provider->m_RequestsQueue.empty());
  for (int cycle = 0; cycle < 2; ++cycle)
  {
    clearStatus(-801, 1 << 2);
    setStatus(-801, 1 << 2);
    assert(provider->m_RequestsQueue.size() == 1);
    auto deferred = std::static_pointer_cast<DeferNotifyRequest>(provider->m_RequestsQueue.front());
    provider->m_RequestsQueue.pop_front();
    assert(deferred->serviceMessage->GetMessageType() == ConnectNotifyType);
    auto event = std::static_pointer_cast<ConnectNotify>(deferred->serviceMessage);
    assert(event->success && event->isReconnect);
  }
  clearStatus(-801, (1 << 2) | (1 << 3));
  remove(-801);
  MessageCache::m_Dbs.clear();
  std::cout << "WhatsApp contact bridge: partial refresh preserves group names, updates names/aliases, and cache reload retains them\n";
  std::cout << "WhatsApp status bridge: exact seconds-to-milliseconds conversion and unknown timestamp sentinel passed\n";
  std::cout << "WhatsApp reconnect bridge: initial login unchanged, repeated transport reconnects notify the UI\n";
  std::cout << "WhatsApp live group names: direct join/rename updates persist while unrelated names survive\n";
}
