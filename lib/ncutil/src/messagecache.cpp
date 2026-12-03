// messagecache.cpp
//
// Copyright (c) 2020-2026 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "messagecache.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <sqlite_modern_cpp.h>

#include "appconfig.h"
#include "cacheutil.h"
#include "log.h"
#include "fileutil.h"
#include "protocolutil.h"
#include "serialization.h"
#include "sqlitehelp.h"
#include "strutil.h"
#include "timeutil.h"

std::function<void(std::shared_ptr<ServiceMessage>)> MessageCache::m_MessageHandler;
std::mutex MessageCache::m_DbMutex;
std::map<std::string, std::unique_ptr<sqlite::database>> MessageCache::m_Dbs;
std::unordered_map<std::string, bool> MessageCache::m_SearchIndexed;
std::unordered_map<std::string, bool> MessageCache::m_CheckSequence;
std::unordered_map<std::string, std::unordered_map<std::string, bool>> MessageCache::m_UpdatedSequence;
bool MessageCache::m_Running = false;
std::thread MessageCache::m_Thread;
std::mutex MessageCache::m_QueueMutex;
std::condition_variable MessageCache::m_CondVar;
std::deque<std::shared_ptr<MessageCache::Request>> MessageCache::m_Queue;
std::string MessageCache::m_HistoryDir;
bool MessageCache::m_CacheEnabled = true;
bool MessageCache::m_CacheReadOnly = false;

static const std::string s_TableContacts = "contacts2";
static const std::string s_TableChats = "chats2";
static const std::string s_TableMessages = "messages";
// Guarded by the cache DB mutex. Keep exact WhatsApp receipts that arrived
// before their message row, including when a later delivery retries the write.
static std::deque<std::tuple<std::string, std::string, std::string>> s_EarlyWhatsAppReads;

static std::string SearchFold(const std::string& value)
{
  static const std::locale locale = []
  {
    for (const char* name : {"", "C.UTF-8", "en_US.UTF-8"})
    {
      try
      {
        std::locale candidate(name);
        if (std::use_facet<std::ctype<wchar_t>>(candidate).tolower(L'É') == L'é') return candidate;
      }
      catch (const std::runtime_error&) { }
    }
    return std::locale::classic();
  }();
  std::wstring wide = StrUtil::ToWString(value);
  if (!wide.empty()) std::use_facet<std::ctype<wchar_t>>(locale).tolower(&wide[0], &wide[0] + wide.size());
  return StrUtil::ToString(wide);
}

static std::string SearchFileType(const std::string& info)
{
  if (info.empty()) return "";
  const FileInfo file = ProtocolUtil::FileInfoFromHex(info);
  if (!file.fileType.empty()) return StrUtil::ToLower(file.fileType);
  // Older Telegram cache entries have no MIME field. Classify their existing
  // placeholders/extensions without reading or downloading the file itself.
  const std::string name = SearchFold(FileUtil::BaseName(file.filePath));
  const std::string extension = FileUtil::GetFileExt(name);
  static const std::set<std::string> images = {".jpg",".jpeg",".png",".gif",".webp",".bmp",".avif",".heic",".heif",".tif",".tiff",".svg"};
  static const std::set<std::string> videos = {".mp4",".mov",".m4v",".webm",".mkv",".avi",".3gp"};
  static const std::set<std::string> audio = {".mp3",".m4a",".aac",".ogg",".oga",".opus",".wav",".flac",".aiff",".aif"};
  if (name == "[photo]" || name == "[sticker]" || images.count(extension)) return "image/unknown";
  if (name == "[video]" || name == "[videonote]" || name == "[animation]" || videos.count(extension)) return "video/unknown";
  if (name == "[voicenote]" || audio.count(extension)) return "audio/unknown";
  return "";
}

void MessageCache::Init()
{
  m_CacheEnabled = AppConfig::GetBool("cache_enabled");

  if (!m_CacheEnabled) return;

  static const int dirVersion = 6;
  m_HistoryDir = FileUtil::GetApplicationDir() + "/history";
  FileUtil::InitDirVersion(m_HistoryDir, dirVersion);

  std::unique_lock<std::mutex> lock(m_QueueMutex);
  if (!m_Running)
  {
    m_Running = true;
    m_Thread = std::thread(MessageCache::Process);
  }
}

void MessageCache::StopWorker()
{
  {
    std::unique_lock<std::mutex> lock(m_QueueMutex);
    m_Running = false;
    m_CondVar.notify_one();
  }
  if (m_Thread.joinable()) m_Thread.join();
}

void MessageCache::Cleanup()
{
  if (!m_CacheEnabled) return;

  StopWorker();

  {
    std::unique_lock<std::mutex> lock(m_DbMutex);
    m_MessageHandler = nullptr;
    m_Dbs.clear();
    m_SearchIndexed.clear();
    s_EarlyWhatsAppReads.clear();
  }
}

void MessageCache::SetMessageHandler(const std::function<void(std::shared_ptr<ServiceMessage>)>& p_MessageHandler)
{
  if (!m_CacheEnabled) return;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  m_MessageHandler = p_MessageHandler;
}

void MessageCache::AddFromServiceMessage(const std::string& p_ProfileId,
                                         std::shared_ptr<ServiceMessage> p_ServiceMessage)
{
  switch (p_ServiceMessage->GetMessageType())
  {
    case NewChatsNotifyType:
      {
        std::shared_ptr<NewChatsNotify> newChatsNotify =
          std::static_pointer_cast<NewChatsNotify>(p_ServiceMessage);
        MessageCache::AddChats(p_ProfileId, newChatsNotify->chatInfos);
      }
      break;

    case NewContactsNotifyType:
      {
        std::shared_ptr<NewContactsNotify> newContactsNotify =
          std::static_pointer_cast<NewContactsNotify>(p_ServiceMessage);
        MessageCache::AddContacts(p_ProfileId, newContactsNotify->fullSync, newContactsNotify->contactInfos);
      }
      break;

    case NewMessagesNotifyType:
      {
        std::shared_ptr<NewMessagesNotify> newMessagesNotify =
          std::static_pointer_cast<NewMessagesNotify>(p_ServiceMessage);
        if (newMessagesNotify->success && !newMessagesNotify->cached &&
            (newMessagesNotify->sequence || newMessagesNotify->contentUpdate))
        {
          MessageCache::AddMessages(p_ProfileId, newMessagesNotify->chatId,
                                    newMessagesNotify->fromMsgId, newMessagesNotify->chatMessages,
                                    newMessagesNotify->historical, newMessagesNotify->sequence);
        }
      }
      break;

    case MarkMessageReadNotifyType:
      {
        std::shared_ptr<MarkMessageReadNotify> markMessageReadNotify =
          std::static_pointer_cast<MarkMessageReadNotify>(p_ServiceMessage);
        if (!markMessageReadNotify->success) break;
        MessageCache::UpdateMessageIsRead(p_ProfileId, markMessageReadNotify->chatId,
                                          markMessageReadNotify->msgId, true);
      }
      break;

    case DeleteMessageNotifyType:
      {
        std::shared_ptr<DeleteMessageNotify> deleteMessageNotify =
          std::static_pointer_cast<DeleteMessageNotify>(p_ServiceMessage);
        if (deleteMessageNotify->success)
        {
          MessageCache::DeleteOneMessage(p_ProfileId, deleteMessageNotify->chatId, deleteMessageNotify->msgId);
        }
      }
      break;

    case DeleteChatNotifyType:
      {
        std::shared_ptr<DeleteChatNotify> deleteChatNotify =
          std::static_pointer_cast<DeleteChatNotify>(p_ServiceMessage);
        if (deleteChatNotify->success)
        {
          MessageCache::DeleteChat(p_ProfileId, deleteChatNotify->chatId);
        }
      }
      break;

    case NewMessageStatusNotifyType:
      {
        std::shared_ptr<NewMessageStatusNotify> newMessageStatusNotify =
          std::static_pointer_cast<NewMessageStatusNotify>(p_ServiceMessage);
        MessageCache::UpdateMessageIsRead(p_ProfileId, newMessageStatusNotify->chatId,
                                          newMessageStatusNotify->msgId, newMessageStatusNotify->isRead,
                                          newMessageStatusNotify->readThroughId);
      }
      break;

    case NewMessageIsPinnedNotifyType:
      {
        std::shared_ptr<NewMessageIsPinnedNotify> newMessageIsPinnedNotify =
          std::static_pointer_cast<NewMessageIsPinnedNotify>(p_ServiceMessage);
        MessageCache::UpdateMessageIsPinned(p_ProfileId, newMessageIsPinnedNotify->chatId,
                                            newMessageIsPinnedNotify->msgId,
                                            newMessageIsPinnedNotify->isPinned);
      }
      break;

    case NewMessageFileNotifyType:
      {
        std::shared_ptr<NewMessageFileNotify> newMessageFileNotify =
          std::static_pointer_cast<NewMessageFileNotify>(p_ServiceMessage);
        MessageCache::UpdateMessageFileInfo(p_ProfileId, newMessageFileNotify->chatId,
                                            newMessageFileNotify->msgId, newMessageFileNotify->fileInfo);
      }
      break;

    case NewMessageReactionsNotifyType:
      {
        std::shared_ptr<NewMessageReactionsNotify> newMessageReactionsNotify =
          std::static_pointer_cast<NewMessageReactionsNotify>(p_ServiceMessage);
        MessageCache::UpdateMessageReactions(p_ProfileId, newMessageReactionsNotify->chatId,
                                             newMessageReactionsNotify->msgId, newMessageReactionsNotify->reactions);
      }
      break;

    case UpdateMuteNotifyType:
      {
        std::shared_ptr<UpdateMuteNotify> updateMuteNotify = std::static_pointer_cast<UpdateMuteNotify>(
          p_ServiceMessage);
        if (updateMuteNotify->success)
        {
          MessageCache::UpdateMute(p_ProfileId, updateMuteNotify->chatId, updateMuteNotify->isMuted);
        }
      }
      break;

    case UpdatePinNotifyType:
      {
        std::shared_ptr<UpdatePinNotify> updatePinNotify = std::static_pointer_cast<UpdatePinNotify>(
          p_ServiceMessage);
        if (updatePinNotify->success)
        {
          MessageCache::UpdatePin(p_ProfileId, updatePinNotify->chatId, updatePinNotify->isPinned,
                                  updatePinNotify->timePinned);
        }
      }
      break;

    case UpdateArchivedNotifyType:
      {
        std::shared_ptr<UpdateArchivedNotify> updateArchivedNotify = std::static_pointer_cast<UpdateArchivedNotify>(
          p_ServiceMessage);
        if (updateArchivedNotify->success)
        {
          MessageCache::UpdateArchived(p_ProfileId, updateArchivedNotify->chatId, updateArchivedNotify->isArchived);
        }
      }
      break;

    case NewGroupMembersNotifyType:
      {
        std::shared_ptr<NewGroupMembersNotify> newGroupMembersNotify =
          std::static_pointer_cast<NewGroupMembersNotify>(p_ServiceMessage);
        std::vector<std::string> memberIds;
        for (const auto& ci : newGroupMembersNotify->contactInfos)
        {
          memberIds.push_back(ci.id);
        }
        MessageCache::AddGroupMembers(p_ProfileId, newGroupMembersNotify->chatId, memberIds);
        std::vector<ContactInfo> namedContacts;
        for (const auto& ci : newGroupMembersNotify->contactInfos)
        {
          if (!ci.name.empty())
          {
            namedContacts.push_back(ci);
          }
        }
        if (!namedContacts.empty())
        {
          MessageCache::AddContacts(p_ProfileId, false /*p_FullSync*/, namedContacts);
        }
      }
      break;

    default:
      break;
  }
}

void MessageCache::AddProfile(const std::string& p_ProfileId, bool p_CheckSequence, int p_DirVersion, bool p_IsSetup,
                              bool p_AllowReadOnly, bool* p_IsRemoved /*= nullptr*/)
{
  if (!m_CacheEnabled) return;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (m_Dbs.count(p_ProfileId) > 0)
  {
    LOG_WARNING("profile %s already added", p_ProfileId.c_str());
    return;
  }

  m_CheckSequence[p_ProfileId] = p_CheckSequence;

  const std::string& dbDir = m_HistoryDir + "/" + p_ProfileId;
  if (p_IsSetup)
  {
    FileUtil::RmDir(dbDir);
  }

  // @todo: remove MkDir once WmChat::s_CacheDirVersion is bumped from 0, as InitDirVersion will create it
  FileUtil::MkDir(dbDir);
  FileUtil::InitDirVersion(dbDir, p_DirVersion);

  const std::string& dbPath = dbDir + "/db.sqlite";

  // If db file does not exist and we are not performing setup, it means db dir version has been bumped
  // and directory cleared, or user has manually deleted the db dir/file. In this case indicate to
  // protocol, as some need to perform reinit to fetch chats.
  if (p_IsRemoved != nullptr)
  {
    *p_IsRemoved = (!FileUtil::Exists(dbPath) && !p_IsSetup);
  }

  m_CacheReadOnly = p_AllowReadOnly && AppConfig::GetBool("cache_read_only");
  if (m_CacheReadOnly)
  {
    LOG_WARNING("cache read only");
    std::string tmpDbPath = dbPath + ".tmp";
    FileUtil::CopyFile(dbPath, tmpDbPath);
    m_Dbs[p_ProfileId].reset(new sqlite::database(tmpDbPath));
  }
  else
  {
    m_Dbs[p_ProfileId].reset(new sqlite::database(dbPath));
  }

  if (!m_Dbs[p_ProfileId]) return;

  try
  {
    // Read-only tools (peek/menu bar) briefly hold shared locks. SQLite's
    // default zero wait can abort nchat during COMMIT while they are reading.
    *m_Dbs[p_ProfileId] << "PRAGMA busy_timeout = 5000";
    *m_Dbs[p_ProfileId] << "PRAGMA synchronous = FULL";
    *m_Dbs[p_ProfileId] << "PRAGMA journal_mode = DELETE";
    *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS message_receipts ("
      "chatId TEXT NOT NULL,msgId TEXT NOT NULL,userId TEXT NOT NULL,"
      "deliveredTime INTEGER NOT NULL,readTime INTEGER NOT NULL,"
      "PRIMARY KEY(chatId,msgId,userId));";

    // note: use actual table names instead if variables during schema setup / update

    // fresh database will get version 0
    // existing legacy database will get version 3 (as the three tables existed)
    // existing modern database will have its stored version 4 or newer
    *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS version AS "
      "SELECT COUNT(name) AS schema FROM sqlite_master WHERE TYPE='table' AND "
      "(name='contacts2' OR name='chats2' OR name='messages');";

    // *INDENT-OFF*
    int64_t schemaVersion = 0;
    *m_Dbs[p_ProfileId] << "SELECT schema FROM version;" >>
      [&](const int64_t& schema)
      {
        schemaVersion = schema;
      };
    // *INDENT-ON*

    // Kept separately so ordinary chat metadata refreshes cannot erase a leave.
    *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS chat_membership ("
      "chatId TEXT PRIMARY KEY, isMember INTEGER NOT NULL);";

    LOG_DEBUG("detected db schema %d", schemaVersion);

    if (schemaVersion < 3)
    {
      LOG_INFO("create base db schema");

      *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS messages ("
        "chatId TEXT,"
        "id TEXT,"
        "senderId TEXT,"
        "text TEXT,"
        "quotedId TEXT,"
        "quotedText TEXT,"
        "quotedSender TEXT,"
        "fileInfo TEXT,"
        "fileStatus INT,"
        "fileType TEXT,"
        "timeSent INT,"
        "isOutgoing INT,"
        "isRead INT,"
        "UNIQUE(chatId, id) ON CONFLICT REPLACE"
        ");";

      *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS contacts2 ("
        "id TEXT,"
        "name TEXT,"
        "phone TEXT,"
        "isSelf INT,"
        "UNIQUE(id) ON CONFLICT REPLACE"
        ");";

      *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS chats2 ("
        "id TEXT,"
        "isMuted INT,"
        "UNIQUE(id) ON CONFLICT REPLACE"
        ");";

      schemaVersion = 3;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema=?;" << schemaVersion;
    }

    if (schemaVersion == 3)
    {
      LOG_INFO("update db schema 3 to 4");

      *m_Dbs[p_ProfileId] << "ALTER TABLE messages ADD COLUMN "
        "reactions BLOB;";

      schemaVersion = 4;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema=?;" << schemaVersion;
    }

    if (schemaVersion == 4)
    {
      LOG_INFO("update db schema 4 to 5");

      *m_Dbs[p_ProfileId] << "ALTER TABLE chats2 ADD COLUMN isPinned INT;";
      *m_Dbs[p_ProfileId] << "ALTER TABLE chats2 ADD COLUMN lastMessageTime INT;";

      schemaVersion = 5;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema=?;" << schemaVersion;
    }

    if (schemaVersion == 5)
    {
      LOG_INFO("update db schema 5 to 6");

      *m_Dbs[p_ProfileId] << "ALTER TABLE messages ADD COLUMN "
        "isSequence INT DEFAULT 1;";

      if (m_CheckSequence[p_ProfileId])
      {
        // For sequence checking protocols (ex. tg) set to zero to 'invalidate' existing cache, but
        // skip purging of the cache, to cater for export/search purposes.
        *m_Dbs[p_ProfileId] << "UPDATE messages SET isSequence = 0;";
      }

      schemaVersion = 6;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    if (schemaVersion == 6)
    {
      LOG_INFO("update db schema 6 to 7");

      *m_Dbs[p_ProfileId] << "ALTER TABLE contacts2 ADD COLUMN "
        "isAlias INT DEFAULT 0;";

      schemaVersion = 7;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    if (schemaVersion == 7)
    {
      LOG_INFO("update db schema 7 to 8");

      *m_Dbs[p_ProfileId] << "CREATE TABLE IF NOT EXISTS groupmembers ("
        "chatId TEXT,"
        "memberId TEXT"
        ");";

      schemaVersion = 8;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    if (schemaVersion == 8)
    {
      LOG_INFO("update db schema 8 to 9");

      *m_Dbs[p_ProfileId] << "ALTER TABLE chats2 ADD COLUMN isArchived INT;";

      schemaVersion = 9;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    if (schemaVersion == 9)
    {
      LOG_INFO("update db schema 9 to 10");

      *m_Dbs[p_ProfileId] << "ALTER TABLE messages ADD COLUMN isEdited INT DEFAULT 0;";

      schemaVersion = 10;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    if (schemaVersion == 10)
    {
      LOG_INFO("update db schema 10 to 11");

      *m_Dbs[p_ProfileId] << "ALTER TABLE messages ADD COLUMN isDeleted INT DEFAULT 0;";

      schemaVersion = 11;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    if (schemaVersion == 11)
    {
      LOG_INFO("update db schema 11 to 12");

      *m_Dbs[p_ProfileId] << "ALTER TABLE messages ADD COLUMN isPinned INT DEFAULT 0;";

      schemaVersion = 12;
      *m_Dbs[p_ProfileId] << "UPDATE version "
        "SET schema = ?;" << schemaVersion;
    }

    static const int64_t s_SchemaVersion = 12;
    if (schemaVersion > s_SchemaVersion)
    {
      LOG_WARNING("cache db schema %d from newer nchat version detected, if cache issues are encountered "
                  "please delete %s or perform a fresh nchat setup", schemaVersion, dbDir.c_str());
    }
    else
    {
      LOG_TRACE("db schema ready");
    }
    InitSearch(p_ProfileId);
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }
}

void MessageCache::InitSearch(const std::string& p_ProfileId)
{
  auto& db = *m_Dbs.at(p_ProfileId);
  db << "CREATE INDEX IF NOT EXISTS messages_search_time ON messages(timeSent DESC);";
  db << "CREATE INDEX IF NOT EXISTS messages_search_sender ON messages(senderId,timeSent DESC);";
  db << "CREATE INDEX IF NOT EXISTS messages_search_chat_time ON messages(chatId,timeSent DESC);";
  db.define("nchat_file_type", &SearchFileType);
  db.define("nchat_fold", &SearchFold);
  // FTS is an optional accelerator. Keep substring search working on SQLite
  // builds without FTS5/trigram rather than making the cache depend on it.
  m_SearchIndexed[p_ProfileId] = false;
  try
  {
    db << "SAVEPOINT nchat_search_index;";
    int exists = 0;
    db << "SELECT count(*) FROM sqlite_master WHERE name='messages_search_fts';" >> exists;
    db << "CREATE VIRTUAL TABLE IF NOT EXISTS messages_search_fts USING fts5(text,tokenize='trigram');";
    // BEFORE INSERT handles the cache's REPLACE conflict policy too. Normal
    // FTS tables allow ordinary DELETE, so repeated triggers are harmless.
    db << "CREATE TRIGGER IF NOT EXISTS messages_search_before_insert BEFORE INSERT ON messages BEGIN "
      "DELETE FROM messages_search_fts WHERE rowid IN (SELECT rowid FROM messages WHERE chatId=NEW.chatId AND id=NEW.id); END;";
    db << "CREATE TRIGGER IF NOT EXISTS messages_search_insert AFTER INSERT ON messages BEGIN "
      "DELETE FROM messages_search_fts WHERE rowid=NEW.rowid; "
      "INSERT INTO messages_search_fts(rowid,text) VALUES(NEW.rowid,COALESCE(NEW.text,'')); END;";
    db << "CREATE TRIGGER IF NOT EXISTS messages_search_delete AFTER DELETE ON messages BEGIN "
      "DELETE FROM messages_search_fts WHERE rowid=OLD.rowid; END;";
    db << "CREATE TRIGGER IF NOT EXISTS messages_search_update AFTER UPDATE OF text ON messages BEGIN "
      "DELETE FROM messages_search_fts WHERE rowid=OLD.rowid; "
      "INSERT INTO messages_search_fts(rowid,text) VALUES(NEW.rowid,COALESCE(NEW.text,'')); END;";
    if (!exists)
      db << "INSERT INTO messages_search_fts(rowid,text) SELECT rowid,COALESCE(text,'') FROM messages;";
    db << "RELEASE nchat_search_index;";
    m_SearchIndexed[p_ProfileId] = true;
  }
  catch (const sqlite::sqlite_exception&)
  {
    try { db << "ROLLBACK TO nchat_search_index;"; db << "RELEASE nchat_search_index;"; }
    catch (const sqlite::sqlite_exception&) { }
    LOG_DEBUG("SQLite trigram index unavailable; using bound substring search");
  }
}

void MessageCache::AddMessages(const std::string& p_ProfileId, const std::string& p_ChatId,
                               const std::string& p_FromMsgId,
                               const std::vector<ChatMessage>& p_ChatMessages, bool historical, bool sequence)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<AddMessagesRequest> addMessagesRequest = std::make_shared<AddMessagesRequest>();
  addMessagesRequest->profileId = p_ProfileId;
  addMessagesRequest->chatId = p_ChatId;
  addMessagesRequest->fromMsgId = p_FromMsgId;
  addMessagesRequest->chatMessages = p_ChatMessages;
  addMessagesRequest->historical = historical;
  addMessagesRequest->sequence = sequence;
  EnqueueRequest(addMessagesRequest);
}

void MessageCache::AddChats(const std::string& p_ProfileId, const std::vector<ChatInfo>& p_ChatInfos)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<AddChatsRequest> addChatsRequest = std::make_shared<AddChatsRequest>();
  addChatsRequest->profileId = p_ProfileId;
  addChatsRequest->chatInfos = p_ChatInfos;
  EnqueueRequest(addChatsRequest);
}

void MessageCache::AddContacts(const std::string& p_ProfileId, bool p_FullSync,
                               const std::vector<ContactInfo>& p_ContactInfos)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<AddContactsRequest> addContactsRequest = std::make_shared<AddContactsRequest>();
  addContactsRequest->profileId = p_ProfileId;
  addContactsRequest->fullSync = p_FullSync;
  addContactsRequest->contactInfos = p_ContactInfos;
  EnqueueRequest(addContactsRequest);
}

bool MessageCache::FetchChats(const std::string& p_ProfileId, const std::unordered_set<std::string>& p_ChatIds)
{
  if (!m_CacheEnabled) return false;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (!m_Dbs[p_ProfileId]) return false;

  lock.unlock();

  std::shared_ptr<FetchChatsRequest> fetchChatsRequest = std::make_shared<FetchChatsRequest>();
  fetchChatsRequest->profileId = p_ProfileId;
  fetchChatsRequest->chatIds = p_ChatIds;

  LOG_DEBUG("cache sync fetch chats");
  PerformRequest(fetchChatsRequest);
  return true;
}

bool MessageCache::FetchContacts(const std::string& p_ProfileId)
{
  if (!m_CacheEnabled) return false;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (!m_Dbs[p_ProfileId]) return false;

  lock.unlock();

  std::shared_ptr<FetchContactsRequest> fetchContactsRequest =
    std::make_shared<FetchContactsRequest>();
  fetchContactsRequest->profileId = p_ProfileId;

  LOG_DEBUG("cache sync fetch contacts");
  PerformRequest(fetchContactsRequest);
  return true;
}

bool MessageCache::FetchMessagesFrom(const std::string& p_ProfileId, const std::string& p_ChatId,
                                     const std::string& p_FromMsgId, const int p_Limit,
                                     const bool p_Sync)
{
  if (!m_CacheEnabled) return false;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (!m_Dbs[p_ProfileId]) return false;

  if (m_CheckSequence[p_ProfileId] && !m_UpdatedSequence[p_ProfileId][p_ChatId]) return false;

  int count = 0;
  int64_t fromMsgIdTimeSent = std::numeric_limits<int64_t>::max();

  try
  {
    if (!p_FromMsgId.empty())
    {
      // *INDENT-OFF*
      *m_Dbs[p_ProfileId] << "SELECT timeSent FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;"
                          << p_ChatId << p_FromMsgId >>
        [&](const int64_t& timeSent)
        {
          fromMsgIdTimeSent = timeSent;
        };
      // *INDENT-ON*
    }

    if (m_CheckSequence[p_ProfileId])
    {
      // Get count of messages older than fromMsgIdTimeSent and newer than first message with isSequence = 0.
      // Thus forcing fetching of that message from server.
      // *INDENT-OFF*
      *m_Dbs[p_ProfileId] << "SELECT COUNT(*) FROM " + s_TableMessages + " WHERE chatId = ? AND timeSent < ? "
                             "AND timeSent > COALESCE((SELECT timeSent FROM messages WHERE chatId = ? "
                             "AND isSequence = 0 AND timeSent < ? ORDER BY timeSent DESC LIMIT 1), 0)"
                          << p_ChatId << fromMsgIdTimeSent << p_ChatId << fromMsgIdTimeSent >>
        [&](const int& countRes)
        {
          count = countRes;
        };
      // *INDENT-ON*
    }
    else
    {
      // *INDENT-OFF*
      *m_Dbs[p_ProfileId] << "SELECT COUNT(*) FROM " + s_TableMessages + " WHERE chatId = ? AND timeSent < ?;"
                          << p_ChatId << fromMsgIdTimeSent >>
        [&](const int& countRes)
        {
          count = countRes;
        };
      // *INDENT-ON*
    }
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }

  lock.unlock();

  if (count > 0)
  {
    std::shared_ptr<FetchMessagesFromRequest> fetchFromRequest =
      std::make_shared<FetchMessagesFromRequest>();
    fetchFromRequest->profileId = p_ProfileId;
    fetchFromRequest->chatId = p_ChatId;
    fetchFromRequest->fromMsgIdTimeSent = fromMsgIdTimeSent;
    fetchFromRequest->limit = std::min(p_Limit, count);

    if (p_Sync)
    {
      LOG_DEBUG("cache sync fetch %s from %s count %d limit %d", p_ChatId.c_str(),
                p_FromMsgId.c_str(), count, p_Limit);
      PerformRequest(fetchFromRequest);
    }
    else
    {
      LOG_DEBUG("cache async fetch %s from %s count %d limit %d", p_ChatId.c_str(),
                p_FromMsgId.c_str(), count, p_Limit);
      EnqueueRequest(fetchFromRequest);
    }

    return true;
  }
  else
  {
    LOG_DEBUG("cache cannot fetch %s from %s count %d limit %d", p_ChatId.c_str(),
              p_FromMsgId.c_str(), count, p_Limit);
    return false;
  }
}

bool MessageCache::FetchOneMessage(const std::string& p_ProfileId, const std::string& p_ChatId,
                                   const std::string& p_MsgId, const bool p_Sync)
{
  if (!m_CacheEnabled) return false;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (!m_Dbs[p_ProfileId]) return false;

  LOG_TRACE("get cached message %d in %s", p_MsgId.c_str(), p_ChatId.c_str());

  int count = 0;
  try
  {
    // *INDENT-OFF*
    *m_Dbs[p_ProfileId] << "SELECT COUNT(*) FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;"
                        << p_ChatId << p_MsgId >>
      [&](const int& countRes)
      {
        count = countRes;
      };
    // *INDENT-ON*
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }

  lock.unlock();

  if (count > 0)
  {
    std::shared_ptr<FetchOneMessageRequest> fetchOneRequest =
      std::make_shared<FetchOneMessageRequest>();
    fetchOneRequest->profileId = p_ProfileId;
    fetchOneRequest->chatId = p_ChatId;
    fetchOneRequest->msgId = p_MsgId;

    if (p_Sync)
    {
      LOG_DEBUG("cache sync fetch one %s %s", p_ChatId.c_str(), p_MsgId.c_str());
      PerformRequest(fetchOneRequest);
    }
    else
    {
      LOG_DEBUG("cache async fetch one %s %s", p_ChatId.c_str(), p_MsgId.c_str());
      EnqueueRequest(fetchOneRequest);
    }

    return true;
  }
  else
  {
    return false;
  }
}

std::vector<std::string> MessageCache::GetUnreadChatIds(const std::string& p_ProfileId)
{
  std::vector<std::string> ids;
  std::unique_lock<std::mutex> lock(m_DbMutex);
  auto db = m_Dbs.find(p_ProfileId);
  if (db == m_Dbs.end() || !db->second) return ids;
  try
  {
    *db->second << "SELECT DISTINCT chatId FROM messages WHERE isOutgoing=0 AND isRead=0 "
      "AND COALESCE(isDeleted,0)=0;" >> [&](const std::string& id) { ids.push_back(id); };
  }
  catch (const sqlite::sqlite_exception& ex) { HANDLE_SQLITE_EXCEPTION(ex); }
  return ids;
}

std::vector<MessageCache::Attachment> MessageCache::GetAttachments()
{
  std::vector<Attachment> attachments;
  std::unique_lock<std::mutex> lock(m_DbMutex);
  for (const auto& profile : m_Dbs)
  {
    if (!profile.second) continue;
    try
    {
      *profile.second << "SELECT chatId, id, text, fileInfo, timeSent FROM messages "
        "WHERE fileInfo != '' AND COALESCE(isDeleted,0)=0 ORDER BY timeSent DESC;" >>
        [&](const std::string& chatId, const std::string& msgId, const std::string& text,
            const std::string& fileInfo, const int64_t& timeSent)
        {
          attachments.push_back({profile.first, chatId, msgId, text, fileInfo, timeSent});
        };
    }
    catch (const sqlite::sqlite_exception& ex) { HANDLE_SQLITE_EXCEPTION(ex); }
  }
  std::sort(attachments.begin(), attachments.end(), [](const Attachment& lhs, const Attachment& rhs)
  {
    return lhs.timeSent > rhs.timeSent;
  });
  return attachments;
}

std::vector<MessageCache::SearchResult> MessageCache::SearchMessages(const SearchQuery& p_Query)
{
  std::vector<SearchResult> results;
  const int limit = std::max(1, std::min(p_Query.limit, 1000));
  const std::map<std::string, std::string> types =
  {
    {"all", "1"},
    {"text", "COALESCE(m.fileInfo,'')=''"},
    {"attachment", "COALESCE(m.fileInfo,'')!=''"},
    {"image", "(nchat_file_type(m.fileInfo) LIKE 'image/%')"},
    {"video", "(nchat_file_type(m.fileInfo) LIKE 'video/%' OR m.text LIKE '[Video%')"},
    {"audio", "(nchat_file_type(m.fileInfo) LIKE 'audio/%' OR m.text LIKE '[Voice note]%' OR m.text LIKE '[Audio]%')"},
    {"file", "(COALESCE(m.fileInfo,'')!='' AND nchat_file_type(m.fileInfo) NOT LIKE 'image/%' "
      "AND nchat_file_type(m.fileInfo) NOT LIKE 'video/%' AND nchat_file_type(m.fileInfo) NOT LIKE 'audio/%')"},
    {"poll", "m.text LIKE '[Poll]%'"},
    {"link", "(instr(lower(m.text),'https://')>0 OR instr(lower(m.text),'http://')>0 OR instr(lower(m.text),'www.')>0)"},
    {"deleted", "COALESCE(m.isDeleted,0)=1"},
  };
  const std::string typeName = StrUtil::ToLower(p_Query.type);
  auto type = types.find(typeName);
  if (type == types.end()) return results;
  if (p_Query.fromTime && p_Query.toTime && p_Query.fromTime > p_Query.toTime) return results;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  for (const auto& profile : m_Dbs)
  {
    if (!profile.second || (!p_Query.profileId.empty() && profile.first != p_Query.profileId)) continue;
    try
    {
      const bool indexed = m_SearchIndexed[profile.first] && StrUtil::ToWString(p_Query.text).size() >= 3;
      std::string sql =
        "SELECT m.chatId,COALESCE(NULLIF(cc.name,''),m.chatId),"
        "CASE WHEN m.isOutgoing OR c.isSelf THEN 'You' ELSE COALESCE(NULLIF(c.name,''),NULLIF(c.phone,''),m.senderId) END,"
        "m.id,m.senderId,COALESCE(m.text,''),COALESCE(m.quotedId,''),COALESCE(m.quotedText,''),"
        "COALESCE(m.quotedSender,''),COALESCE(m.fileInfo,''),m.timeSent,"
        "COALESCE(m.isOutgoing,0),COALESCE(m.isRead,0),COALESCE(m.isEdited,0),"
        "COALESCE(m.isDeleted,0),COALESCE(m.isPinned,0) FROM messages m "
        "LEFT JOIN contacts2 c ON m.senderId=c.id LEFT JOIN contacts2 cc ON m.chatId=cc.id WHERE " + type->second;
      if (typeName != "deleted") sql += " AND COALESCE(m.isDeleted,0)=0";
      if (!p_Query.chatId.empty()) sql += " AND m.chatId=?";
      if (p_Query.fromTime) sql += " AND m.timeSent>=?";
      if (p_Query.toTime) sql += " AND m.timeSent<=?";
      if (!p_Query.sender.empty()) sql +=
        " AND (m.senderId=? OR instr(nchat_fold(COALESCE(c.name,'')),nchat_fold(?))>0 "
        "OR instr(COALESCE(c.phone,''),?)>0 OR ((m.isOutgoing OR c.isSelf) AND nchat_fold(?)='you'))";
      if (p_Query.linksOnly && typeName != "link") sql += " AND " + types.at("link");
      if (!p_Query.text.empty()) sql += indexed ?
        " AND m.rowid IN (SELECT rowid FROM messages_search_fts WHERE messages_search_fts MATCH ?)" :
        " AND instr(nchat_fold(COALESCE(m.text,'')),nchat_fold(?))>0";
      sql += " ORDER BY m.timeSent DESC,m.chatId,m.id LIMIT ?;";
      auto query = *profile.second << sql;
      if (!p_Query.chatId.empty()) query << p_Query.chatId;
      if (p_Query.fromTime) query << p_Query.fromTime;
      if (p_Query.toTime) query << p_Query.toTime;
      if (!p_Query.sender.empty()) query << p_Query.sender << p_Query.sender << p_Query.sender << p_Query.sender;
      if (!p_Query.text.empty())
      {
        std::string text = p_Query.text;
        if (indexed)
        {
          size_t pos = 0;
          while ((pos = text.find('"', pos)) != std::string::npos) { text.insert(pos, 1, '"'); pos += 2; }
          text = '"' + text + '"';
        }
        query << text;
      }
      query << limit >> [&](const std::string& chatId, const std::string& chatName, const std::string& senderName,
        const std::string& id, const std::string& senderId, const std::string& text, const std::string& quotedId,
        const std::string& quotedText, const std::string& quotedSender, const std::string& fileInfo,
        int64_t timeSent, int isOutgoing, int isRead, int isEdited, int isDeleted, int isPinned)
      {
        SearchResult result;
        result.profileId = profile.first; result.chatId = chatId;
        result.chatName = chatName; result.senderName = senderName;
        auto& message = result.message;
        message.id = id; message.senderId = senderId; message.text = text; message.quotedId = quotedId;
        message.quotedText = quotedText; message.quotedSender = quotedSender; message.fileInfo = fileInfo;
        message.timeSent = timeSent; message.isOutgoing = isOutgoing; message.isRead = isRead;
        message.isEdited = isEdited; message.isDeleted = isDeleted; message.isPinned = isPinned;
        results.push_back(std::move(result));
      };
    }
    catch (const sqlite::sqlite_exception& ex) { HANDLE_SQLITE_EXCEPTION(ex); }
  }
  std::sort(results.begin(), results.end(), [](const SearchResult& lhs, const SearchResult& rhs)
  {
    if (lhs.message.timeSent != rhs.message.timeSent) return lhs.message.timeSent > rhs.message.timeSent;
    return std::tie(lhs.profileId,lhs.chatId,lhs.message.id) < std::tie(rhs.profileId,rhs.chatId,rhs.message.id);
  });
  if (results.size() > static_cast<size_t>(limit)) results.resize(limit);
  return results;
}

std::map<std::string, ChatMessage> MessageCache::GetDeletedMessageOverlays(const std::string& p_ProfileId,
  const std::string& p_ChatId, const std::set<std::string>& p_Ids)
{
  std::map<std::string, ChatMessage> messages;
  if (!m_CacheEnabled || p_Ids.empty()) return messages;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  auto db = m_Dbs.find(p_ProfileId);
  if (db == m_Dbs.end() || !db->second) return messages;
  try
  {
    for (auto next = p_Ids.begin(); next != p_Ids.end(); )
    {
      std::vector<std::string> ids;
      std::string sql = "SELECT id,text,fileInfo,isRead FROM messages WHERE chatId=? AND isDeleted=1 AND id IN (";
      while (next != p_Ids.end() && ids.size() < 512)
      {
        if (!ids.empty()) sql += ',';
        sql += '?';
        ids.push_back(*next++);
      }
      sql += ");";
      auto statement = *db->second << sql;
      statement << p_ChatId;
      for (const auto& id : ids) statement << id;
      statement >> [&](const std::string& id, const std::string& text, const std::string& fileInfo,
                       const int& isRead)
      {
        ChatMessage message;
        message.id = id;
        message.text = text;
        message.fileInfo = fileInfo;
        message.isRead = isRead;
        message.isDeleted = true;
        messages.emplace(id, std::move(message));
      };
    }
  }
  catch (const sqlite::sqlite_exception& ex) { HANDLE_SQLITE_EXCEPTION(ex); }
  return messages;
}

std::vector<std::string> MessageCache::GetUnreadMessageIds(const std::string& p_ProfileId,
                                                         const std::string& p_ChatId)
{
  std::vector<std::string> ids;
  std::unique_lock<std::mutex> lock(m_DbMutex);
  auto db = m_Dbs.find(p_ProfileId);
  if (db == m_Dbs.end() || !db->second) return ids;
  try
  {
    *db->second << "SELECT id FROM messages WHERE chatId=? AND isOutgoing=0 AND isRead=0 "
      "AND COALESCE(isDeleted,0)=0;" << p_ChatId >>
      [&](const std::string& id) { ids.push_back(id); };
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }
  return ids;
}

bool MessageCache::GetOneMessage(const std::string& p_ProfileId, const std::string& p_ChatId,
                                 const std::string& p_MsgId, std::vector<ChatMessage>& p_ChatMessages)
{
  if (!m_CacheEnabled) return false;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (!m_Dbs[p_ProfileId]) return false;

  PerformFetchOneMessage(p_ProfileId, p_ChatId, p_MsgId, p_ChatMessages);
  return !p_ChatMessages.empty();
}

bool MessageCache::FindNewerMessage(const std::string& profileId, const std::string& chatId,
  int64_t timeSent, ChatMessage& result)
{
  result = {};
  if (!m_CacheEnabled || timeSent <= 0) return false;
  std::unique_lock<std::mutex> lock(m_DbMutex);
  auto db = m_Dbs.find(profileId);
  if (db == m_Dbs.end() || !db->second) return false;
  try
  {
    std::string id;
    // WhatsApp group-info rows use the timestamp itself as a local synthetic
    // ID. Such rows cannot anchor a phone history request. Telegram numeric IDs
    // and real protocol IDs (including other numeric values) stay eligible.
    const bool otherProtocol = profileId.rfind("WhatsApp", 0) != 0;
    *db->second << "SELECT id FROM messages WHERE chatId=? AND timeSent>? AND id<>'' AND id NOT LIKE '+%' "
      "AND (? OR id<>CAST(timeSent/1000 AS TEXT)) ORDER BY timeSent ASC,id ASC LIMIT 1;" <<
      chatId << timeSent << int(otherProtocol) >>
      [&](std::string value) { id = value; };
    if (id.empty()) return false;
    std::vector<ChatMessage> messages;
    PerformFetchOneMessage(profileId, chatId, id, messages);
    if (messages.empty()) return false;
    result = std::move(messages.front());
    return true;
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }
  return false;
}

static void PreserveHistoricalState(ChatMessage& message, const std::vector<ChatMessage>& previous)
{
  if (!previous.empty())
  {
    message.isRead = previous.front().isRead;
    message.timeSent = previous.front().timeSent;
    if (!previous.front().fileInfo.empty()) message.fileInfo = previous.front().fileInfo;
  }
  else if (!message.isOutgoing)
  {
    // Requested old history has no authoritative incoming unread state. It is
    // locally non-notifying, not a server read confirmation; no receipt is sent.
    message.isRead = true;
  }
}

void MessageCache::PrepareHistoricalMessage(const std::string& profileId, const std::string& chatId,
  ChatMessage& message)
{
  std::vector<ChatMessage> previous;
  GetOneMessage(profileId, chatId, message.id, previous);
  PreserveHistoricalState(message, previous);
}

void MessageCache::FindMessage(const std::string& p_ProfileId, const std::string& p_ChatId,
                               const std::string& p_FromMsgId, const std::string& p_LastMsgId,
                               const std::string& p_FindText, const std::string& p_FindMsgId,
                               bool p_FindPinned)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<FindCachedMessageRequest> findCachedMessageRequest =
    std::make_shared<FindCachedMessageRequest>();
  findCachedMessageRequest->profileId = p_ProfileId;
  findCachedMessageRequest->chatId = p_ChatId;
  findCachedMessageRequest->fromMsgId = p_FromMsgId;
  findCachedMessageRequest->lastMsgId = p_LastMsgId;
  findCachedMessageRequest->findText = p_FindText;
  findCachedMessageRequest->findMsgId = p_FindMsgId;
  findCachedMessageRequest->findPinned = p_FindPinned;
  EnqueueRequest(findCachedMessageRequest);
}

void MessageCache::DeleteOneMessage(const std::string& p_ProfileId, const std::string& p_ChatId,
                                    const std::string& p_MsgId)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<DeleteOneMessageRequest> deleteOneMessageRequest =
    std::make_shared<DeleteOneMessageRequest>();
  deleteOneMessageRequest->profileId = p_ProfileId;
  deleteOneMessageRequest->chatId = p_ChatId;
  deleteOneMessageRequest->msgId = p_MsgId;
  EnqueueRequest(deleteOneMessageRequest);
}

void MessageCache::DeleteChat(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<DeleteOneChatRequest> deleteChatRequest =
    std::make_shared<DeleteOneChatRequest>();
  deleteChatRequest->profileId = p_ProfileId;
  deleteChatRequest->chatId = p_ChatId;
  EnqueueRequest(deleteChatRequest);
}

void MessageCache::UpdateMessageIsPinned(const std::string& p_ProfileId, const std::string& p_ChatId,
                                         const std::string& p_MsgId, bool p_IsPinned)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdateMessageIsPinnedRequest> updateIsPinnedRequest =
    std::make_shared<UpdateMessageIsPinnedRequest>();
  updateIsPinnedRequest->profileId = p_ProfileId;
  updateIsPinnedRequest->chatId = p_ChatId;
  updateIsPinnedRequest->msgId = p_MsgId;
  updateIsPinnedRequest->isPinned = p_IsPinned;
  EnqueueRequest(updateIsPinnedRequest);
}

void MessageCache::UpdateMessageIsRead(const std::string& p_ProfileId, const std::string& p_ChatId,
                                       const std::string& p_MsgId, bool p_IsRead,
                                       const std::string& p_ReadThroughId)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdateMessageIsReadRequest> updateIsReadRequest = std::make_shared<UpdateMessageIsReadRequest>();
  updateIsReadRequest->profileId = p_ProfileId;
  updateIsReadRequest->chatId = p_ChatId;
  updateIsReadRequest->msgId = p_MsgId;
  updateIsReadRequest->readThroughId = p_ReadThroughId;
  updateIsReadRequest->isRead = p_IsRead;
  EnqueueRequest(updateIsReadRequest);
}

void MessageCache::UpdateMessageFileInfo(const std::string& p_ProfileId, const std::string& p_ChatId,
                                         const std::string& p_MsgId, const std::string& p_FileInfo)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdateMessageFileInfoRequest> updateMessageFileInfoRequest =
    std::make_shared<UpdateMessageFileInfoRequest>();
  updateMessageFileInfoRequest->profileId = p_ProfileId;
  updateMessageFileInfoRequest->chatId = p_ChatId;
  updateMessageFileInfoRequest->msgId = p_MsgId;
  updateMessageFileInfoRequest->fileInfo = p_FileInfo;
  EnqueueRequest(updateMessageFileInfoRequest);
}

void MessageCache::UpdateMessageReactions(const std::string& p_ProfileId, const std::string& p_ChatId,
                                          const std::string& p_MsgId, const Reactions& p_Reactions)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdateMessageReactionsRequest> updateMessageReactionsRequest =
    std::make_shared<UpdateMessageReactionsRequest>();
  updateMessageReactionsRequest->profileId = p_ProfileId;
  updateMessageReactionsRequest->chatId = p_ChatId;
  updateMessageReactionsRequest->msgId = p_MsgId;
  updateMessageReactionsRequest->reactions = p_Reactions;
  EnqueueRequest(updateMessageReactionsRequest);
}

void MessageCache::UpdateMute(const std::string& p_ProfileId, const std::string& p_ChatId, bool p_IsMuted)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdateMuteRequest> updateMuteRequest =
    std::make_shared<UpdateMuteRequest>();
  updateMuteRequest->profileId = p_ProfileId;
  updateMuteRequest->chatId = p_ChatId;
  updateMuteRequest->isMuted = p_IsMuted;
  EnqueueRequest(updateMuteRequest);
}

void MessageCache::UpdateMembership(const std::string& p_ProfileId, const std::string& p_ChatId, bool p_IsMember)
{
  if (!m_CacheEnabled) return;
  auto request = std::make_shared<UpdateMembershipRequest>();
  request->profileId = p_ProfileId;
  request->chatId = p_ChatId;
  request->isMember = p_IsMember;
  EnqueueRequest(request);
}

void MessageCache::UpdateArchived(const std::string& p_ProfileId, const std::string& p_ChatId, bool p_IsArchived)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdateArchivedRequest> updateArchivedRequest =
    std::make_shared<UpdateArchivedRequest>();
  updateArchivedRequest->profileId = p_ProfileId;
  updateArchivedRequest->chatId = p_ChatId;
  updateArchivedRequest->isArchived = p_IsArchived;
  EnqueueRequest(updateArchivedRequest);
}

void MessageCache::UpdatePin(const std::string& p_ProfileId, const std::string& p_ChatId, bool p_IsPinned,
                             int64_t p_TimePinned)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<UpdatePinRequest> updatePinRequest =
    std::make_shared<UpdatePinRequest>();
  updatePinRequest->profileId = p_ProfileId;
  updatePinRequest->chatId = p_ChatId;
  updatePinRequest->isPinned = p_IsPinned;
  updatePinRequest->timePinned = p_TimePinned;
  EnqueueRequest(updatePinRequest);
}

void MessageCache::AddGroupMembers(const std::string& p_ProfileId, const std::string& p_ChatId,
                                   const std::vector<std::string>& p_MemberIds)
{
  if (!m_CacheEnabled) return;

  std::shared_ptr<AddGroupMembersRequest> addGroupMembersRequest =
    std::make_shared<AddGroupMembersRequest>();
  addGroupMembersRequest->profileId = p_ProfileId;
  addGroupMembersRequest->chatId = p_ChatId;
  addGroupMembersRequest->memberIds = p_MemberIds;
  EnqueueRequest(addGroupMembersRequest);
}

void MessageCache::FetchGroupMembers(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  LOG_INFO("FetchGroupMembers()");
  if (!m_CacheEnabled) return;

  std::shared_ptr<FetchGroupMembersRequest> fetchGroupMembersRequest =
    std::make_shared<FetchGroupMembersRequest>();
  fetchGroupMembersRequest->profileId = p_ProfileId;
  fetchGroupMembersRequest->chatId = p_ChatId;
  EnqueueRequest(fetchGroupMembersRequest);
}

std::vector<ContactInfo> MessageCache::FetchGroupMembersSync(const std::string& p_ProfileId,
                                                             const std::string& p_ChatId)
{
  std::vector<ContactInfo> contactInfos;
  if (!m_CacheEnabled) return contactInfos;

  std::unique_lock<std::mutex> lock(m_DbMutex);
  if (!m_Dbs[p_ProfileId]) return contactInfos;

  try
  {
    // *INDENT-OFF*
    *m_Dbs[p_ProfileId] <<
      "SELECT g.memberId, COALESCE(c.name, ''), COALESCE(c.phone, ''), COALESCE(c.isSelf, 0) "
      "FROM groupmembers g LEFT JOIN " + s_TableContacts + " c ON g.memberId = c.id "
      "WHERE g.chatId = ?;" << p_ChatId >>
      [&](const std::string& memberId, const std::string& name, const std::string& phone, int32_t isSelf)
      {
        ContactInfo ci;
        ci.id = memberId;
        ci.name = name;
        ci.phone = phone;
        ci.isSelf = isSelf;
        contactInfos.push_back(ci);
      };
    // *INDENT-ON*
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }

  return contactInfos;
}

void MessageCache::Export(const std::string& p_ExportDir)
{
  if (!m_CacheEnabled)
  {
    std::cout << "Export failed (cache not enabled).\n";
    LOG_ERROR("export failed, cache not enabled.");
    return;
  }

  std::unique_lock<std::mutex> lock(m_DbMutex);

  for (auto& db : m_Dbs)
  {
    const std::string profileId = db.first;
    const std::string dirPath = p_ExportDir + "/" + profileId;
    FileUtil::RmDir(dirPath);
    FileUtil::MkDir(dirPath);

    std::cout << profileId << "\n";

    std::vector<std::string> chatIds;
    std::map<std::string, std::string> contactNames;

    try
    {
      // *INDENT-OFF*
      *m_Dbs[profileId] << "SELECT DISTINCT chatId FROM messages;" >>
        [&](const std::string& chatId)
        {
          chatIds.push_back(chatId);
        };

      const std::string selfName = "You";
      *m_Dbs[profileId] << "SELECT id, name, isSelf FROM " + s_TableContacts + ";" >>
        [&](const std::string& id, const std::string& name, int32_t isSelf)
        {
          contactNames[id] = isSelf ? selfName : name;
        };
      // *INDENT-ON*
    }
    catch (const sqlite::sqlite_exception& ex)
    {
      HANDLE_SQLITE_EXCEPTION(ex);
    }

    const int limit = std::numeric_limits<int>::max();
    const int64_t fromMsgIdTimeSent = std::numeric_limits<int64_t>::max();
    for (const auto& chatId : chatIds)
    {
      std::ofstream outFile;
      std::string lastYear;
      std::string chatName = chatId;
      std::string chatUser = contactNames[chatId];
      if (!chatUser.empty())
      {
        chatUser.erase(remove_if(chatUser.begin(), chatUser.end(), [](char c) { return !isalpha(c); }), chatUser.end());
        chatName += "_" + chatUser;
      }

      std::vector<ChatMessage> chatMessages;
      PerformFetchMessagesFrom(profileId, chatId, fromMsgIdTimeSent, limit, chatMessages);

      std::map<std::string, std::string> messageMap;
      for (auto chatMessage = chatMessages.rbegin(); chatMessage != chatMessages.rend(); ++chatMessage)
      {
        std::string timestr = TimeUtil::GetTimeString(chatMessage->timeSent, true /* p_IsExport */);
        std::string year = TimeUtil::GetYearString(chatMessage->timeSent);;
        if (year != lastYear)
        {
          lastYear = year;
          std::string outPath = dirPath + "/" + chatName + "_" + year + ".txt";
          std::cout << "Writing " << outPath << "\n";
          if (outFile.is_open())
          {
            outFile.close();
          }

          outFile.open(outPath, std::ios::binary);
        }

        std::string sender =
          contactNames[chatMessage->senderId].empty() ? chatMessage->senderId : contactNames[chatMessage->senderId];
        std::string header = sender + " (" + timestr + ")";
        outFile << header << "\n";

        std::string quotedMsg;
        messageMap[chatMessage->id] = chatMessage->text;
        if (!chatMessage->quotedId.empty())
        {
          auto quotedIt = messageMap.find(chatMessage->quotedId);
          if (quotedIt != messageMap.end())
          {
            quotedMsg = "> " + quotedIt->second;
            quotedMsg =
              StrUtil::ToString(StrUtil::Join(StrUtil::WordWrap(StrUtil::ToWString(quotedMsg),
                                                                72, false, false, true, 2), L"\n"));
          }
          else
          {
            quotedMsg = ">";
          }

          outFile << quotedMsg << "\n";
        }

        if (!chatMessage->fileInfo.empty())
        {
          FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(chatMessage->fileInfo);
          std::string fileName = FileUtil::BaseName(fileInfo.filePath);
          outFile << fileName << "\n";
        }

        if (!chatMessage->text.empty())
        {
          outFile << chatMessage->text << "\n";
        }

        outFile << "\n";
      }
    }
  }

  std::cout << "Export completed.\n";
}

void MessageCache::Process()
{
  while (true)
  {
    std::shared_ptr<Request> request;

    {
      std::unique_lock<std::mutex> lock(m_QueueMutex);
      while (m_Queue.empty() && m_Running)
      {
        m_CondVar.wait(lock);
      }

      if (!m_Running && m_Queue.empty())
      {
        break;
      }

      request = m_Queue.front();
      m_Queue.pop_front();
    }

    PerformRequest(request);
    std::this_thread::yield(); // hack for GCC -O2 to enable context switching
  }
}

void MessageCache::EnqueueRequest(std::shared_ptr<Request> p_Request)
{
  std::unique_lock<std::mutex> lock(m_QueueMutex);
  if (!m_Running)
  {
    LOG_WARNING("cache request rejected after worker stop");
    return;
  }
  m_Queue.push_back(p_Request);
  m_CondVar.notify_one();
}

void MessageCache::MessageReceipts(const std::string& profileId, const std::string& chatId,
  const std::string& msgId, const std::vector<MessageReceipt>& receipts,
  std::function<void(MessageReceiptInfo)> onResult)
{
  if (!m_CacheEnabled)
  {
    if (onResult) onResult({{}, "Message cache is disabled; receipt details unavailable."});
    return;
  }
  auto request = std::make_shared<MessageReceiptsRequest>();
  request->profileId = profileId; request->chatId = chatId; request->msgId = msgId;
  request->receipts = receipts; request->onResult = onResult;
  EnqueueRequest(request);
}

void MessageCache::MergeMessageReceiptAliases(MessageReceiptInfo& info,
  const std::map<std::string, std::string>& aliases)
{
  std::map<std::string, MessageReceipt> merged;
  auto earliestKnown = [](int64_t first, int64_t second)
  {
    if (first > 0 && second > 0) return std::min(first, second);
    return std::max(first, second);
  };
  for (const auto& receipt : info.receipts)
  {
    const auto alias = aliases.find(receipt.userId);
    const std::string& id = alias != aliases.end() && !alias->second.empty()
      ? alias->second : receipt.userId;
    if (id.empty() || (receipt.deliveredTime <= 0 && receipt.readTime <= 0 && receipt.readTime != -1)) continue;
    auto& target = merged[id];
    target.userId = id;
    target.deliveredTime = earliestKnown(target.deliveredTime, receipt.deliveredTime);
    // -1 means a known reader without a supplied read date. Keep that confirmation
    // unless a real positive timestamp is available; never invent a delivery date.
    target.readTime = target.readTime == 0 ? receipt.readTime :
      (receipt.readTime == 0 ? target.readTime : earliestKnown(target.readTime, receipt.readTime));
  }
  info.receipts.clear();
  for (auto& receipt : merged) info.receipts.push_back(std::move(receipt.second));
}

void MessageCache::PerformRequest(std::shared_ptr<Request> p_Request)
{
  switch (p_Request->GetRequestType())
  {
    case MessageReceiptsRequestType:
      {
        auto request = std::static_pointer_cast<MessageReceiptsRequest>(p_Request);
        MessageReceiptInfo info;
        {
          std::unique_lock<std::mutex> lock(m_DbMutex);
          auto it = m_Dbs.find(request->profileId);
          if (it == m_Dbs.end() || !it->second)
            info.note = "Receipt cache unavailable.";
          else try
          {
            auto& db = *it->second;
            if (request->onResult)
            {
              db << "SELECT userId,deliveredTime,readTime FROM message_receipts WHERE chatId=? AND msgId=? ORDER BY userId;"
                << request->chatId << request->msgId >> [&](std::string user, int64_t delivered, int64_t read)
                { info.receipts.push_back({user, delivered, read}); };
              info.note = "WhatsApp: recorded receipts only. Missing entries/times are unknown, not proof of unread or undelivered. Older history may be incomplete.";
            }
            else for (const auto& receipt : request->receipts)
            {
              if (receipt.userId.empty() || (receipt.deliveredTime <= 0 && receipt.readTime <= 0)) continue;
              // Preserve the earliest nonzero time across duplicate/out-of-order receipts.
              db << "INSERT INTO message_receipts VALUES(?,?,?,?,?) ON CONFLICT(chatId,msgId,userId) DO UPDATE SET "
                "deliveredTime=CASE WHEN excluded.deliveredTime<=0 THEN deliveredTime WHEN deliveredTime<=0 THEN excluded.deliveredTime ELSE min(deliveredTime,excluded.deliveredTime) END,"
                "readTime=CASE WHEN excluded.readTime<=0 THEN readTime WHEN readTime<=0 THEN excluded.readTime ELSE min(readTime,excluded.readTime) END;"
                << request->chatId << request->msgId << receipt.userId << receipt.deliveredTime << receipt.readTime;
            }
          }
          catch (const sqlite::sqlite_exception&)
          { info.note = "Receipt cache could not be read or updated. Try again."; }
        }
        if (request->onResult) request->onResult(info); // Never call UI code with the DB locked.
      }
      break;
    case AddMessagesRequestType:
      {
        std::vector<std::shared_ptr<ServiceMessage>> notifications;
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<AddMessagesRequest> addMessagesRequest =
          std::static_pointer_cast<AddMessagesRequest>(p_Request);
        const std::string& profileId = addMessagesRequest->profileId;
        if (!m_Dbs[profileId]) return;

        if (addMessagesRequest->chatMessages.empty()) return;

        const std::string& chatId = addMessagesRequest->chatId;
        const std::string& fromMsgId = addMessagesRequest->fromMsgId;
        LOG_DEBUG("cache add %s %s %d", chatId.c_str(), fromMsgId.c_str(),
                  addMessagesRequest->chatMessages.size());

        if (addMessagesRequest->sequence && m_CheckSequence[profileId])
        {
          if (!m_UpdatedSequence[profileId][chatId])
          {
            m_UpdatedSequence[profileId][chatId] = true;

            std::map<int64_t, std::string> timeSentMsgId;
            for (const auto& msg : addMessagesRequest->chatMessages)
            {
              timeSentMsgId[msg.timeSent] = msg.id;
            }

            auto oldestMsg = timeSentMsgId.begin();
            const int64_t oldestTimeSent = oldestMsg->first;
            const std::string oldestMsgId = oldestMsg->second;

            int count = 0;
            try
            {
              // *INDENT-OFF*
              *m_Dbs[profileId] << "SELECT COUNT(*) FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;"
                                << chatId << oldestMsgId >>
                [&](const int& countRes)
                {
                  count = countRes;
                };
              // *INDENT-ON*
            }
            catch (const sqlite::sqlite_exception& ex)
            {
              HANDLE_SQLITE_EXCEPTION(ex);
            }

            if (count > 0)
            {
              LOG_DEBUG("cache in sequence %s", chatId.c_str());
            }
            else
            {
              LOG_DEBUG("cache clear sequence %s before %lld", chatId.c_str(), oldestTimeSent);
              try
              {
                // When adding new messages to cache and there is a gap until existing cached messages
                // set isSequence = 0 for the newest existing cached message, indicating that messages
                // must be fetched from server up until that point.
                // Once fetched from server isSequence will be overwritted during INSERT INTO with default
                // value of 1.
                // *INDENT-OFF*
                *m_Dbs[profileId] << "UPDATE " + s_TableMessages + " SET isSequence = 0 "
                                     "WHERE chatId = ? AND id = "
                                     "(SELECT id FROM " + s_TableMessages + " "
                                     " WHERE chatId = ? AND timeSent < ? ORDER BY timeSent DESC LIMIT 1)"
                                  << chatId << chatId << oldestTimeSent;
                // *INDENT-ON*
              }
              catch (const sqlite::sqlite_exception& ex)
              {
                HANDLE_SQLITE_EXCEPTION(ex);
              }
            }
          }
        }

        for (auto msg : addMessagesRequest->chatMessages)
        {
          if (addMessagesRequest->historical)
          {
            // Re-read at the actual write while holding m_DbMutex. A receipt or
            // download can finish between preparing the notification and here.
            std::vector<ChatMessage> previous;
            PerformFetchOneMessage(profileId, chatId, msg.id, previous);
            PreserveHistoricalState(msg, previous);
          }
          // A single-message edit/lookup updates content without declaring a
          // history gap filled. Preserve an existing boundary, or create one.
          int sequence = addMessagesRequest->sequence ? 1 : 0;
          if (!addMessagesRequest->sequence)
          {
            try
            {
              *m_Dbs[profileId] << "SELECT isSequence, isRead, timeSent FROM " + s_TableMessages +
                " WHERE chatId = ? AND id = ?;" << chatId << msg.id >>
                [&](int storedSequence, bool isRead, int64_t timeSent)
                {
                  sequence = storedSequence;
                  msg.isRead = isRead;
                  msg.timeSent = timeSent;
                };
            }
            catch (const sqlite::sqlite_exception& ex)
            {
              HANDLE_SQLITE_EXCEPTION(ex);
            }
          }
          // Telegram omits permanently deleted messages from history. Keep a
          // cached deletion marker if stale history ever supplies that ID.
          int wasDeleted = 0;
          int wasEdited = 0;
          try
          {
            *m_Dbs[profileId] << "SELECT COALESCE(isDeleted, 0), COALESCE(isEdited, 0) FROM " + s_TableMessages +
              " WHERE chatId = ? AND id = ?;" << chatId << msg.id >>
              [&](int isDeleted, int isEdited)
              {
                wasDeleted = isDeleted;
                wasEdited = isEdited;
              };
          }
          catch (const sqlite::sqlite_exception& ex)
          {
            HANDLE_SQLITE_EXCEPTION(ex);
          }
          if (wasDeleted && !msg.isDeleted) continue;
          if (wasEdited && !msg.isEdited && !msg.isDeleted)
          {
            std::vector<ChatMessage> previous;
            PerformFetchOneMessage(profileId, chatId, msg.id, previous);
            if (!previous.empty()) CacheUtil::PreserveEditedContent(previous.front(), msg);
          }
          if (!msg.isRead && !s_EarlyWhatsAppReads.empty() &&
              std::find(s_EarlyWhatsAppReads.begin(), s_EarlyWhatsAppReads.end(),
                        std::tie(profileId, chatId, msg.id)) != s_EarlyWhatsAppReads.end())
          {
            msg.isRead = true;
          }

          // Fetch already cached message reactions
          Reactions oldReactions;
          try
          {
            // *INDENT-OFF*
            *m_Dbs[profileId] << "SELECT reactions FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" <<
              chatId << msg.id >>
              [&](const std::vector<char>& reactionsBytes)
              {
                if (!reactionsBytes.empty())
                {
                  oldReactions = Serialization::FromBytes<Reactions>(reactionsBytes);
                }
              };
            // *INDENT-ON*
          }
          catch (const sqlite::sqlite_exception& ex)
          {
            HANDLE_SQLITE_EXCEPTION(ex);
          }

          Reactions reactions = msg.reactions;
          if (CacheUtil::IsDefaultReactions(oldReactions))
          {
            // If not previously cached, or cached reactions are default, then overwrite.

            LOG_DEBUG("insert reactions %s", msg.id.c_str());

            std::vector<char> reactionsBytes;
            if (!CacheUtil::IsDefaultReactions(reactions))
            {
              reactionsBytes = Serialization::ToBytes(reactions);
            }

            try
            {
              *m_Dbs[profileId] << "INSERT INTO " + s_TableMessages + " "
                "(chatId, id, senderId, text, quotedId, quotedText, quotedSender, fileInfo, timeSent, isOutgoing, isRead, isEdited, isDeleted, isPinned, reactions, isSequence) VALUES "
                "(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);" <<
                chatId << msg.id << msg.senderId << msg.text << msg.quotedId << msg.quotedText << msg.quotedSender <<
                msg.fileInfo << msg.timeSent << msg.isOutgoing << msg.isRead << msg.isEdited << msg.isDeleted << msg.isPinned << reactionsBytes << sequence;
            }
            catch (const sqlite::sqlite_exception& ex)
            {
              HANDLE_SQLITE_EXCEPTION(ex);
            }
          }
          else
          {
            // If message already exists and has non-default reactions, then merge reactions.

            LOG_DEBUG("merge reactions %s", msg.id.c_str());
            CacheUtil::UpdateReactions(oldReactions, reactions);
            std::vector<char> reactionsBytes;
            if (!CacheUtil::IsDefaultReactions(reactions))
            {
              reactionsBytes = Serialization::ToBytes(reactions);
            }

            try
            {
              *m_Dbs[profileId] << "INSERT INTO " + s_TableMessages + " "
                "(chatId, id, senderId, text, quotedId, quotedText, quotedSender, fileInfo, timeSent, isOutgoing, isRead, isEdited, isDeleted, isPinned, reactions, isSequence) VALUES "
                "(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);" <<
                chatId << msg.id << msg.senderId << msg.text << msg.quotedId << msg.quotedText << msg.quotedSender <<
                msg.fileInfo << msg.timeSent << msg.isOutgoing << msg.isRead << msg.isEdited << msg.isDeleted << msg.isPinned << reactionsBytes << sequence;
            }
            catch (const sqlite::sqlite_exception& ex)
            {
              HANDLE_SQLITE_EXCEPTION(ex);
            }

            {
              // Send consolidated info to ui
              std::shared_ptr<NewMessageReactionsNotify> newMessageReactionsNotify =
                std::make_shared<NewMessageReactionsNotify>(profileId);
              newMessageReactionsNotify->chatId = chatId;
              newMessageReactionsNotify->msgId = msg.id;
              newMessageReactionsNotify->reactions = reactions;
              notifications.push_back(newMessageReactionsNotify);
            }
          }
        }
        // Callers can hold the model mutex while reading the cache. Never take
        // that mutex through a UI callback while retaining the database mutex.
        lock.unlock();
        for (const auto& notification : notifications) CallMessageHandler(notification);
      }
      break;

    case AddChatsRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<AddChatsRequest> addChatsRequest =
          std::static_pointer_cast<AddChatsRequest>(p_Request);
        const std::string& profileId = addChatsRequest->profileId;
        if (!m_Dbs[profileId]) return;

        LOG_DEBUG("cache add chats %d", addChatsRequest->chatInfos.size());

        if (addChatsRequest->chatInfos.empty()) return;

        try
        {
          *m_Dbs[profileId] << "BEGIN;";
          for (const auto& chatInfo : addChatsRequest->chatInfos)
          {
            *m_Dbs[profileId] << "INSERT INTO " + s_TableChats + " "
              "(id, isMuted, isPinned, lastMessageTime, isArchived) VALUES "
              "(?, ?, ?, ?, ?);" <<
              chatInfo.id << chatInfo.isMuted << chatInfo.isPinned <<
              chatInfo.lastMessageTime << chatInfo.isArchived;
          }
          *m_Dbs[profileId] << "COMMIT;";
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }
      }
      break;

    case AddContactsRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<AddContactsRequest> addContactsRequest =
          std::static_pointer_cast<AddContactsRequest>(p_Request);
        const bool fullSync = addContactsRequest->fullSync;
        const std::string& profileId = addContactsRequest->profileId;
        if (!m_Dbs[profileId]) return;

        LOG_DEBUG("cache add contacts %d", addContactsRequest->contactInfos.size());

        if (addContactsRequest->contactInfos.empty()) return;

        try
        {
          *m_Dbs[profileId] << "BEGIN;";
          if (fullSync)
          {
            *m_Dbs[profileId] << "DELETE FROM " + s_TableContacts + ";";
          }

          for (const auto& contactInfo : addContactsRequest->contactInfos)
          {
            *m_Dbs[profileId] << "INSERT INTO " + s_TableContacts + " "
              "(id, name, phone, isSelf, isAlias) VALUES "
              "(?,?,?,?,?);" <<
              contactInfo.id << contactInfo.name << contactInfo.phone << contactInfo.isSelf <<
              contactInfo.isAlias;
          }
          *m_Dbs[profileId] << "COMMIT;";
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }
      }
      break;

    case FetchChatsRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<FetchChatsRequest> fetchChatsRequest =
          std::static_pointer_cast<FetchChatsRequest>(p_Request);
        const std::string& profileId = fetchChatsRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const bool noFilter = fetchChatsRequest->chatIds.empty();
        std::vector<ChatInfo> chatInfos;
        std::map<std::string, int> memberships;
        try
        {
          *m_Dbs[profileId] << "SELECT chatId,isMember FROM chat_membership;" >>
            [&](const std::string& id, int member) { memberships[id] = member; };
          // *INDENT-OFF*
          std::map<std::string, int32_t> chatIdMuted;
          std::map<std::string, int32_t> chatIdPinned;
          std::map<std::string, int64_t> chatIdLastMessageTime;
          std::map<std::string, int32_t> chatIdArchived;
          *m_Dbs[profileId] << "SELECT id, isMuted, isPinned, lastMessageTime, isArchived FROM " + s_TableChats + ";" >>
            [&](const std::string& chatId, int32_t isMuted, int32_t isPinned, int64_t lastMessageTime,
                int32_t isArchived)
            {
              chatIdMuted[chatId] = isMuted;
              chatIdPinned[chatId] = isPinned;
              chatIdLastMessageTime[chatId] = lastMessageTime;
              chatIdArchived[chatId] = isArchived;
            };

          // Match NotificationState::IsMembershipEvent (and the widget filter).
          // Compute unread from the newest conversation message, independently
          // of the latest activity timestamp, which includes joins and leaves.
          std::map<std::string, bool> chatIdUnread;
          *m_Dbs[profileId] << "SELECT chatId, MAX(timeSent), isOutgoing, isRead FROM " + s_TableMessages + " "
            "WHERE COALESCE(text,'') NOT IN ('[Joined]','[Left]') "
            "AND NOT (length(COALESCE(text,''))>8 AND (text GLOB '[[]Added *]' OR text GLOB '[[]Removed *]')) "
            "GROUP BY chatId;" >>
            [&](const std::string& chatId, int64_t /*timeSent*/, int32_t isOutgoing, int32_t isRead)
            {
              chatIdUnread[chatId] = !isOutgoing && !isRead;
            };

          *m_Dbs[profileId] << "SELECT chatId, MAX(timeSent) FROM " + s_TableMessages + " "
            "GROUP BY chatId;" >>
            [&](const std::string& chatId, int64_t timeSent)
            {
              if (noFilter || fetchChatsRequest->chatIds.count(chatId))
              {
                ChatInfo chatInfo;
                chatInfo.id = chatId;
                chatInfo.isUnread = chatIdUnread[chatId];
                chatInfo.isMuted = chatIdMuted[chatId];
                chatInfo.isPinned = chatIdPinned[chatId];
                chatInfo.isArchived = chatIdArchived[chatId];
                chatInfo.lastMessageTime = chatInfo.isPinned ? chatIdLastMessageTime[chatId] : timeSent;
                chatInfos.push_back(chatInfo);
              }
            };
          // *INDENT-ON*
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        lock.unlock();
        LOG_DEBUG("cache fetch %d chats", chatInfos.size());

        for (const auto& membership : memberships)
        {
          auto notify = std::make_shared<UpdateMembershipNotify>(profileId);
          notify->chatId = membership.first;
          notify->isMember = membership.second;
          CallMessageHandler(notify);
        }

        std::shared_ptr<NewChatsNotify> newChatsNotify =
          std::make_shared<NewChatsNotify>(profileId);
        newChatsNotify->success = true;
        newChatsNotify->chatInfos = chatInfos;
        CallMessageHandler(newChatsNotify);
      }
      break;

    case FetchContactsRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<FetchContactsRequest> fetchContactsRequest =
          std::static_pointer_cast<FetchContactsRequest>(p_Request);
        const std::string& profileId = fetchContactsRequest->profileId;
        if (!m_Dbs[profileId]) return;

        std::vector<ContactInfo> contactInfos;
        try
        {
          // *INDENT-OFF*
          *m_Dbs[profileId] << "SELECT id, name, phone, isSelf, isAlias FROM " + s_TableContacts + ";" >>
            [&](const std::string& id, const std::string& name, const std::string& phone, int32_t isSelf, int32_t isAlias)
            {
              ContactInfo contactInfo;
              contactInfo.id = id;
              contactInfo.name = name;
              contactInfo.phone = phone;
              contactInfo.isSelf = isSelf;
              contactInfo.isAlias = isAlias;
              contactInfos.push_back(contactInfo);
            };
          // *INDENT-ON*
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        lock.unlock();
        LOG_DEBUG("cache fetch %d contacts", contactInfos.size());

        std::shared_ptr<NewContactsNotify> newContactsNotify =
          std::make_shared<NewContactsNotify>(profileId);
        newContactsNotify->contactInfos = contactInfos;
        CallMessageHandler(newContactsNotify);
      }
      break;

    case FetchMessagesFromRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<FetchMessagesFromRequest> fetchFromRequest =
          std::static_pointer_cast<FetchMessagesFromRequest>(p_Request);
        const std::string& profileId = fetchFromRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = fetchFromRequest->chatId;
        const std::string& fromMsgId = fetchFromRequest->fromMsgId;
        const int64_t fromMsgIdTimeSent = fetchFromRequest->fromMsgIdTimeSent;
        const int limit = fetchFromRequest->limit;

        std::vector<ChatMessage> chatMessages;
        PerformFetchMessagesFrom(profileId, chatId, fromMsgIdTimeSent, limit, chatMessages);
        LOG_DEBUG("cache fetch from %s %s %d %d", chatId.c_str(), fromMsgId.c_str(), limit, chatMessages.size());
        lock.unlock();

        std::shared_ptr<NewMessagesNotify> newMessagesNotify = std::make_shared<NewMessagesNotify>(profileId);
        newMessagesNotify->success = true;
        newMessagesNotify->chatId = chatId;
        newMessagesNotify->chatMessages = chatMessages;
        newMessagesNotify->fromMsgId = fromMsgId;
        newMessagesNotify->cached = true;
        newMessagesNotify->sequence = true; // in-sequence history request
        CallMessageHandler(newMessagesNotify);
      }
      break;

    case FetchOneMessageRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<FetchOneMessageRequest> fetchOneRequest =
          std::static_pointer_cast<FetchOneMessageRequest>(p_Request);
        const std::string& profileId = fetchOneRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = fetchOneRequest->chatId;
        const std::string& msgId = fetchOneRequest->msgId;

        std::vector<ChatMessage> chatMessages;
        PerformFetchOneMessage(profileId, chatId, msgId, chatMessages);
        LOG_DEBUG("cache fetch one %s %s %d", chatId.c_str(), msgId.c_str(), chatMessages.size());
        lock.unlock();

        if (!chatMessages.empty())
        {
          std::shared_ptr<NewMessagesNotify> newMessagesNotify = std::make_shared<NewMessagesNotify>(profileId);
          newMessagesNotify->success = true;
          newMessagesNotify->chatId = chatId;
          newMessagesNotify->chatMessages = chatMessages;
          newMessagesNotify->cached = true;
          newMessagesNotify->sequence = false; // out-of-sequence single message
          CallMessageHandler(newMessagesNotify);
        }
      }
      break;

    case FindCachedMessageRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<FindCachedMessageRequest> findCachedMessageRequest =
          std::static_pointer_cast<FindCachedMessageRequest>(p_Request);
        const std::string& profileId = findCachedMessageRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = findCachedMessageRequest->chatId;
        const std::string& fromMsgId = findCachedMessageRequest->fromMsgId;
        const std::string& findText = findCachedMessageRequest->findText;
        const std::string& findMsgId = findCachedMessageRequest->findMsgId;
        const bool findPinned = findCachedMessageRequest->findPinned;

        int64_t findFromMsgIdTimeSent = 0;
        if (!fromMsgId.empty())
        {
          try
          {
            // *INDENT-OFF*
            *m_Dbs[profileId] << "SELECT timeSent FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" <<
              chatId << fromMsgId >>
              [&](const int64_t& timeSent)
              {
                findFromMsgIdTimeSent = timeSent;
              };
            // *INDENT-ON*
          }
          catch (const sqlite::sqlite_exception& ex)
          {
            HANDLE_SQLITE_EXCEPTION(ex);
          }
        }
        else
        {
          findFromMsgIdTimeSent = std::numeric_limits<int64_t>::max();
        }

        std::string foundMsgId;
        int64_t foundMsgIdTimeSent = 0;
        if (!findText.empty())
        {
          try
          {
            // *INDENT-OFF*
            *m_Dbs[profileId] <<
              "SELECT " + s_TableMessages + ".id, timeSent "
              "FROM " + s_TableMessages + " "
              "LEFT JOIN " + s_TableContacts + " "
              "ON " + s_TableMessages + ".senderId = " + s_TableContacts + ".id "
              "WHERE chatId = ? AND timeSent < ? "
              "AND ((instr(lower(text), lower(?)) > 0) OR "
              "     (instr(lower(CASE WHEN isSelf THEN 'You' ELSE name END), lower(?)) > 0)) "
              "ORDER BY timeSent DESC LIMIT 1;"
              << chatId << findFromMsgIdTimeSent << findText << findText >>
              [&](const std::string& id, const int64_t& timeSent)
              {
                foundMsgId = id;
                foundMsgIdTimeSent = timeSent;
              };
            // *INDENT-ON*
          }
          catch (const sqlite::sqlite_exception& ex)
          {
            HANDLE_SQLITE_EXCEPTION(ex);
          }
        }
        else if (!findMsgId.empty())
        {
          try
          {
            // *INDENT-OFF*
            *m_Dbs[profileId] <<
              "SELECT id, timeSent FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" << chatId << findMsgId >>
              [&](const std::string& id, const int64_t& timeSent)
              {
                foundMsgId = id;
                foundMsgIdTimeSent = timeSent;
              };
            // *INDENT-ON*
          }
          catch (const sqlite::sqlite_exception& ex)
          {
            HANDLE_SQLITE_EXCEPTION(ex);
          }
        }
        else if (findPinned)
        {
          try
          {
            // *INDENT-OFF*
            *m_Dbs[profileId] <<
              "SELECT id, timeSent FROM " + s_TableMessages + " WHERE chatId = ? AND timeSent < ? AND isPinned = 1 "
              "ORDER BY timeSent DESC LIMIT 1;" << chatId << findFromMsgIdTimeSent >>
              [&](const std::string& id, const int64_t& timeSent)
              {
                foundMsgId = id;
                foundMsgIdTimeSent = timeSent;
              };
            // *INDENT-ON*
          }
          catch (const sqlite::sqlite_exception& ex)
          {
            HANDLE_SQLITE_EXCEPTION(ex);
          }
        }
        else
        {
          LOG_WARNING("neither text nor msg id nor pinned specified");
        }

        if (!foundMsgId.empty())
        {
          int64_t fetchFromMsgIdTimeSent = 0;
          const std::string& lastMsgId = findCachedMessageRequest->lastMsgId;
          if (!lastMsgId.empty())
          {
            try
            {
              // *INDENT-OFF*
              *m_Dbs[profileId] << "SELECT timeSent FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" <<
                chatId << lastMsgId >>
                [&](const int64_t& timeSent)
                {
                  fetchFromMsgIdTimeSent = timeSent;
                };
              // *INDENT-ON*
            }
            catch (const sqlite::sqlite_exception& ex)
            {
              HANDLE_SQLITE_EXCEPTION(ex);
            }
          }
          else
          {
            fetchFromMsgIdTimeSent = std::numeric_limits<int64_t>::max();
          }

          int limit = 0;
          if (fetchFromMsgIdTimeSent > foundMsgIdTimeSent)
          {
            // Determine number of messages to fetch
            try
            {
              // *INDENT-OFF*
              *m_Dbs[profileId] << "SELECT COUNT(id) FROM " + s_TableMessages + " WHERE chatId = ? AND timeSent < ? AND timeSent >= ?;" <<
                chatId << fetchFromMsgIdTimeSent << foundMsgIdTimeSent >>
                [&](const int64_t& count)
                {
                  limit = count;
                };
              // *INDENT-ON*
            }
            catch (const sqlite::sqlite_exception& ex)
            {
              HANDLE_SQLITE_EXCEPTION(ex);
            }
          }

          std::vector<ChatMessage> chatMessages;
          if (limit > 0)
          {
            // @todo: consider not fetching cache with "gaps" when isSequence = 0 is encountered.
            PerformFetchMessagesFrom(profileId, chatId, fetchFromMsgIdTimeSent, limit, chatMessages);
          }

          lock.unlock();

          if (!chatMessages.empty())
          {
            std::shared_ptr<NewMessagesNotify> newMessagesNotify = std::make_shared<NewMessagesNotify>(profileId);
            newMessagesNotify->success = true;
            newMessagesNotify->chatId = chatId;
            newMessagesNotify->chatMessages = chatMessages;
            newMessagesNotify->fromMsgId = lastMsgId;
            newMessagesNotify->cached = true;
            newMessagesNotify->sequence = true; // in-sequence history request
            CallMessageHandler(newMessagesNotify);
          }

          std::shared_ptr<FindMessageNotify> findMessageNotify = std::make_shared<FindMessageNotify>(profileId);
          findMessageNotify->success = true;
          findMessageNotify->chatId = chatId;
          findMessageNotify->msgId = foundMsgId;
          CallMessageHandler(findMessageNotify);
        }
        else
        {
          lock.unlock();

          std::shared_ptr<FindMessageNotify> findMessageNotify = std::make_shared<FindMessageNotify>(profileId);
          findMessageNotify->success = false;
          findMessageNotify->chatId = chatId;
          findMessageNotify->msgId = findMsgId;
          CallMessageHandler(findMessageNotify);
        }
      }
      break;

    case DeleteOneMessageRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<DeleteOneMessageRequest> deleteOneMessageRequest =
          std::static_pointer_cast<DeleteOneMessageRequest>(p_Request);
        const std::string& profileId = deleteOneMessageRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = deleteOneMessageRequest->chatId;
        const std::string& msgId = deleteOneMessageRequest->msgId;

        try
        {
          *m_Dbs[profileId] << "DELETE FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" << chatId << msgId;
          *m_Dbs[profileId] << "DELETE FROM message_receipts WHERE chatId=? AND msgId=?;" << chatId << msgId;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache delete %s %s", chatId.c_str(), msgId.c_str());
      }
      break;

    case DeleteOneChatRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<DeleteOneChatRequest> deleteChatRequest =
          std::static_pointer_cast<DeleteOneChatRequest>(p_Request);
        const std::string& profileId = deleteChatRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = deleteChatRequest->chatId;

        try
        {
          *m_Dbs[profileId] << "DELETE FROM " + s_TableMessages + " WHERE chatId = ?;" << chatId;

          *m_Dbs[profileId] << "DELETE FROM " + s_TableChats + " WHERE id = ?;" << chatId;
          *m_Dbs[profileId] << "DELETE FROM message_receipts WHERE chatId=?;" << chatId;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache delete %s", chatId.c_str());
      }
      break;

    case UpdateMessageIsReadRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdateMessageIsReadRequest> updateIsReadRequest =
          std::static_pointer_cast<UpdateMessageIsReadRequest>(p_Request);
        const std::string& profileId = updateIsReadRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = updateIsReadRequest->chatId;
        const std::string& msgId = updateIsReadRequest->msgId;
        bool isRead = updateIsReadRequest->isRead;

        try
        {
          const std::string& through = updateIsReadRequest->readThroughId;
          if (!through.empty())
          {
            *m_Dbs[profileId] << "UPDATE " + s_TableMessages +
              " SET isRead = ? WHERE chatId = ? AND isOutgoing = 0 AND "
              "(length(id) < length(?) OR (length(id) = length(?) AND id <= ?));" <<
              (int)isRead << chatId << through << through << through;
          }
          else if (msgId.empty())
          {
            *m_Dbs[profileId] << "UPDATE " + s_TableMessages +
              " SET isRead = ? WHERE chatId = ? AND isOutgoing = 0;" << (int)isRead << chatId;
          }
          else
          {
            *m_Dbs[profileId] << "UPDATE " + s_TableMessages + " SET isRead = ? WHERE chatId = ? AND id = ?;" <<
              (int)isRead << chatId << msgId;
            if (profileId.rfind("WhatsApp", 0) == 0)
            {
              const auto key = std::tie(profileId, chatId, msgId);
              const auto pending = std::find(s_EarlyWhatsAppReads.begin(), s_EarlyWhatsAppReads.end(), key);
              if (!isRead && pending != s_EarlyWhatsAppReads.end())
                s_EarlyWhatsAppReads.erase(pending);
              if (isRead && sqlite3_changes(m_Dbs[profileId]->connection().get()) == 0 &&
                  pending == s_EarlyWhatsAppReads.end())
              {
                if (s_EarlyWhatsAppReads.size() == 1024) s_EarlyWhatsAppReads.pop_front();
                s_EarlyWhatsAppReads.emplace_back(profileId, chatId, msgId);
              }
            }
          }
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache update read %s %s %d", chatId.c_str(), msgId.c_str(), isRead);
      }
      break;

    case UpdateMessageIsPinnedRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdateMessageIsPinnedRequest> updateIsPinnedRequest =
          std::static_pointer_cast<UpdateMessageIsPinnedRequest>(p_Request);
        const std::string& profileId = updateIsPinnedRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = updateIsPinnedRequest->chatId;
        const std::string& msgId = updateIsPinnedRequest->msgId;
        bool isPinned = updateIsPinnedRequest->isPinned;

        try
        {
          *m_Dbs[profileId] << "UPDATE " + s_TableMessages + " SET isPinned = ? WHERE chatId = ? AND id = ?;" <<
            (int)isPinned << chatId << msgId;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache update pinned %s %s %d", chatId.c_str(), msgId.c_str(), isPinned);
      }
      break;

    case UpdateMessageFileInfoRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdateMessageFileInfoRequest> updateMessageFileInfoRequest =
          std::static_pointer_cast<UpdateMessageFileInfoRequest>(p_Request);
        const std::string& profileId = updateMessageFileInfoRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = updateMessageFileInfoRequest->chatId;
        const std::string& msgId = updateMessageFileInfoRequest->msgId;
        const std::string& fileInfo = updateMessageFileInfoRequest->fileInfo;

        try
        {
          // A late download must not restore media to a redacted deletion placeholder.
          *m_Dbs[profileId] << "UPDATE " + s_TableMessages + " SET fileInfo = ? WHERE chatId = ? AND id = ? "
            "AND (COALESCE(isDeleted,0)=0 OR COALESCE(fileInfo,'')!='');"
                            << fileInfo << chatId << msgId;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache update fileInfo %s %s %s %d", chatId.c_str(), msgId.c_str(), fileInfo.c_str());
      }
      break;

    case UpdateMessageReactionsRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdateMessageReactionsRequest> updateMessageReactionsRequest =
          std::static_pointer_cast<UpdateMessageReactionsRequest>(p_Request);
        const std::string& profileId = updateMessageReactionsRequest->profileId;
        if (!m_Dbs[profileId]) return;

        if (CacheUtil::IsDefaultReactions(updateMessageReactionsRequest->reactions)) return;

        Reactions oldReactions;
        Reactions reactions = updateMessageReactionsRequest->reactions;
        const std::string& chatId = updateMessageReactionsRequest->chatId;
        const std::string& msgId = updateMessageReactionsRequest->msgId;

        try
        {
          // *INDENT-OFF*
          *m_Dbs[profileId] << "SELECT reactions FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" <<
            chatId << msgId >>
            [&](const std::vector<char>& reactionsBytes)
            {
              if (!reactionsBytes.empty())
              {
                oldReactions = Serialization::FromBytes<Reactions>(reactionsBytes);
              }
            };
          // *INDENT-ON*
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("update reactions %s", msgId.c_str());
        CacheUtil::UpdateReactions(oldReactions, reactions);

        std::vector<char> reactionsBytes;
        if (!CacheUtil::IsDefaultReactions(reactions))
        {
          reactionsBytes = Serialization::ToBytes(reactions);
        }

        try
        {
          *m_Dbs[profileId] << "UPDATE " + s_TableMessages + " SET reactions = ? WHERE chatId = ? AND id = ?;"
                            << reactionsBytes << chatId << msgId;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        lock.unlock();
        {
          // Send consolidated info to ui
          std::shared_ptr<NewMessageReactionsNotify> newMessageReactionsNotify =
            std::make_shared<NewMessageReactionsNotify>(profileId);
          newMessageReactionsNotify->chatId = chatId;
          newMessageReactionsNotify->msgId = msgId;
          newMessageReactionsNotify->reactions = reactions;
          CallMessageHandler(newMessageReactionsNotify);
        }

        LOG_DEBUG("cache update reactions %s %s", chatId.c_str(), msgId.c_str());
      }
      break;

    case UpdateMuteRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdateMuteRequest> updateMuteRequest =
          std::static_pointer_cast<UpdateMuteRequest>(p_Request);
        const std::string& profileId = updateMuteRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = updateMuteRequest->chatId;
        bool isMuted = updateMuteRequest->isMuted;

        try
        {
          *m_Dbs[profileId] << "INSERT INTO " + s_TableChats + " "
            "(id, isMuted) VALUES "
            "(?, ?) ON CONFLICT(id) DO UPDATE SET isMuted=?;" <<
            chatId << isMuted << isMuted;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache update muted %s %d", chatId.c_str(), isMuted);
      }
      break;

    case UpdatePinRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdatePinRequest> updatePinRequest =
          std::static_pointer_cast<UpdatePinRequest>(p_Request);
        const std::string& profileId = updatePinRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = updatePinRequest->chatId;
        bool isPinned = updatePinRequest->isPinned;
        int64_t timePinned = updatePinRequest->timePinned;

        try
        {
          *m_Dbs[profileId] << "INSERT INTO " + s_TableChats + " "
            "(id, isPinned, lastMessageTime) VALUES "
            "(?, ?, ?) ON CONFLICT(id) DO UPDATE SET isPinned=?, lastMessageTime=?;" <<
            chatId << isPinned << timePinned << isPinned << timePinned;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache update pinned %s %d", chatId.c_str(), isPinned);
      }
      break;

    case UpdateMembershipRequestType:
      {
        auto request = std::static_pointer_cast<UpdateMembershipRequest>(p_Request);
        std::unique_lock<std::mutex> lock(m_DbMutex);
        auto db = m_Dbs.find(request->profileId);
        if (db == m_Dbs.end() || !db->second) return;
        try
        {
          *db->second << "INSERT INTO chat_membership(chatId,isMember) VALUES(?,?) "
            "ON CONFLICT(chatId) DO UPDATE SET isMember=excluded.isMember;" << request->chatId << request->isMember;
        }
        catch (const sqlite::sqlite_exception& ex) { HANDLE_SQLITE_EXCEPTION(ex); return; }
        lock.unlock();
        auto notify = std::make_shared<UpdateMembershipNotify>(request->profileId);
        notify->chatId = request->chatId;
        notify->isMember = request->isMember;
        CallMessageHandler(notify);
      }
      break;

    case UpdateArchivedRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<UpdateArchivedRequest> updateArchivedRequest =
          std::static_pointer_cast<UpdateArchivedRequest>(p_Request);
        const std::string& profileId = updateArchivedRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = updateArchivedRequest->chatId;
        bool isArchived = updateArchivedRequest->isArchived;

        try
        {
          *m_Dbs[profileId] << "INSERT INTO " + s_TableChats + " "
            "(id, isArchived) VALUES "
            "(?, ?) ON CONFLICT(id) DO UPDATE SET isArchived=?;" <<
            chatId << isArchived << isArchived;
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache update archived %s %d", chatId.c_str(), isArchived);
      }
      break;

    case AddGroupMembersRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<AddGroupMembersRequest> addGroupMembersRequest =
          std::static_pointer_cast<AddGroupMembersRequest>(p_Request);
        const std::string& profileId = addGroupMembersRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = addGroupMembersRequest->chatId;
        const std::vector<std::string>& memberIds = addGroupMembersRequest->memberIds;

        try
        {
          *m_Dbs[profileId] << "BEGIN;";
          *m_Dbs[profileId] << "DELETE FROM groupmembers WHERE chatId = ?;" << chatId;
          for (const auto& memberId : memberIds)
          {
            *m_Dbs[profileId] << "INSERT INTO groupmembers (chatId, memberId) VALUES (?, ?);"
                              << chatId << memberId;
          }
          *m_Dbs[profileId] << "COMMIT;";
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        LOG_DEBUG("cache add %d group members %s", (int)memberIds.size(), chatId.c_str());
      }
      break;

    case FetchGroupMembersRequestType:
      {
        std::unique_lock<std::mutex> lock(m_DbMutex);
        std::shared_ptr<FetchGroupMembersRequest> fetchGroupMembersRequest =
          std::static_pointer_cast<FetchGroupMembersRequest>(p_Request);
        const std::string& profileId = fetchGroupMembersRequest->profileId;
        if (!m_Dbs[profileId]) return;

        const std::string& chatId = fetchGroupMembersRequest->chatId;
        std::vector<ContactInfo> contactInfos;

        try
        {
          // *INDENT-OFF*
          *m_Dbs[profileId] << "SELECT memberId FROM groupmembers WHERE chatId = ?;" << chatId >>
            [&](const std::string& memberId)
            {
              ContactInfo ci;
              ci.id = memberId;
              contactInfos.push_back(ci);
            };
          // *INDENT-ON*
        }
        catch (const sqlite::sqlite_exception& ex)
        {
          HANDLE_SQLITE_EXCEPTION(ex);
        }

        lock.unlock();
        LOG_DEBUG("cache fetch %d group members", (int)contactInfos.size());

        if (!contactInfos.empty())
        {
          LOG_INFO("FetchGroupMembers cache handled");
          std::shared_ptr<NewGroupMembersNotify> newGroupMembersNotify =
            std::make_shared<NewGroupMembersNotify>(profileId);
          newGroupMembersNotify->chatId = chatId;
          newGroupMembersNotify->contactInfos = contactInfos;
          CallMessageHandler(newGroupMembersNotify);
        }
      }
      break;

    default:
      {
        LOG_WARNING("cache unknown request type %d", p_Request->GetRequestType());
      }
      break;
  }
}

void MessageCache::PerformFetchMessagesFrom(const std::string& p_ProfileId, const std::string& p_ChatId,
                                            const int64_t p_FromMsgIdTimeSent, const int p_Limit,
                                            std::vector<ChatMessage>& p_ChatMessages)
{
  try
  {
    // *INDENT-OFF*
    *m_Dbs[p_ProfileId] <<
      "SELECT id, senderId, text, quotedId, quotedText, quotedSender, fileInfo, reactions, timeSent, "
      "isOutgoing, isRead, isEdited, isDeleted, isPinned FROM " + s_TableMessages + " WHERE chatId = ? AND timeSent < ? "
      "ORDER BY timeSent DESC LIMIT ?;" << p_ChatId << p_FromMsgIdTimeSent << p_Limit >>
      [&](const std::string& id, const std::string& senderId, const std::string& text,
          const std::string& quotedId, const std::string& quotedText,
          const std::string& quotedSender, const std::string& fileInfo,
          std::vector<char> reactionsBytes,
          int64_t timeSent, int32_t isOutgoing, int32_t isRead, int32_t isEdited, int32_t isDeleted,
          int32_t isPinned)
      {
        ChatMessage chatMessage;
        chatMessage.id = id;
        chatMessage.senderId = senderId;
        chatMessage.text = text;
        chatMessage.quotedId = quotedId;
        chatMessage.quotedText = quotedText;
        chatMessage.quotedSender = quotedSender;
        chatMessage.fileInfo = fileInfo;
        chatMessage.timeSent = timeSent;
        chatMessage.isOutgoing = isOutgoing;
        chatMessage.isRead = isRead;
        chatMessage.isEdited = isEdited;
        chatMessage.isDeleted = isDeleted;
        chatMessage.isPinned = isPinned;

        if (!reactionsBytes.empty())
        {
          chatMessage.reactions = Serialization::FromBytes<Reactions>(reactionsBytes);
        }

        p_ChatMessages.push_back(chatMessage);
      };
    // *INDENT-ON*
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }
}

void MessageCache::PerformFetchOneMessage(const std::string& p_ProfileId, const std::string& p_ChatId,
                                          const std::string& p_MsgId,
                                          std::vector<ChatMessage>& p_ChatMessages)
{
  try
  {
    // *INDENT-OFF*
    *m_Dbs[p_ProfileId] <<
      "SELECT id, senderId, text, quotedId, quotedText, quotedSender, fileInfo, reactions, timeSent, "
      "isOutgoing, isRead, isEdited, isDeleted, isPinned FROM " + s_TableMessages + " WHERE chatId = ? AND id = ?;" << p_ChatId << p_MsgId >>
      [&](const std::string& id, const std::string& senderId, const std::string& text,
          const std::string& quotedId, const std::string& quotedText,
          const std::string& quotedSender, const std::string& fileInfo,
          std::vector<char> reactionsBytes,
          int64_t timeSent, int32_t isOutgoing, int32_t isRead, int32_t isEdited, int32_t isDeleted,
          int32_t isPinned)
      {
        ChatMessage chatMessage;
        chatMessage.id = id;
        chatMessage.senderId = senderId;
        chatMessage.text = text;
        chatMessage.quotedId = quotedId;
        chatMessage.quotedText = quotedText;
        chatMessage.quotedSender = quotedSender;
        chatMessage.fileInfo = fileInfo;
        chatMessage.timeSent = timeSent;
        chatMessage.isOutgoing = isOutgoing;
        chatMessage.isRead = isRead;
        chatMessage.isEdited = isEdited;
        chatMessage.isDeleted = isDeleted;
        chatMessage.isPinned = isPinned;

        if (!reactionsBytes.empty())
        {
          chatMessage.reactions = Serialization::FromBytes<Reactions>(reactionsBytes);
        }

        p_ChatMessages.push_back(chatMessage);
      };
    // *INDENT-ON*
  }
  catch (const sqlite::sqlite_exception& ex)
  {
    HANDLE_SQLITE_EXCEPTION(ex);
  }
}

void MessageCache::CallMessageHandler(std::shared_ptr<ServiceMessage> p_ServiceMessage)
{
  std::function<void(std::shared_ptr<ServiceMessage>)> handler;
  {
    std::unique_lock<std::mutex> lock(m_DbMutex);
    handler = m_MessageHandler;
  }
  if (handler)
  {
    handler(p_ServiceMessage);
  }
  else
  {
    LOG_WARNING("message handler not set");
  }
}
