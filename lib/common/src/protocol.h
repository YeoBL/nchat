// protocol.h
//
// Copyright (c) 2020-2026 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

class RequestMessage;
class ServiceMessage;

// Protocol interface
enum ProtocolFeature
{
  FeatureNone = 0,
  FeatureAutoGetChatsOnLogin = (1 << 0),
  FeatureTypingTimeout = (1 << 1),
  FeatureEditMessagesWithinTwoDays = (1 << 2),
  FeatureEditMessagesWithinFifteenMins = (1 << 3),
  FeatureLimitedReactions = (1 << 4),
  FeatureMarkReadEveryView = (1 << 5),
  FeatureAutoGetContactsOnLogin = (1 << 6),
  FeaturePinChat = (1 << 7),
  FeatureArchiveChat = (1 << 8),
  FeaturePinMessage = (1 << 9),
  FeaturePresenceRequiresOnline = (1 << 10),
  FeatureEditMessagePermissions = (1 << 11), // Query service permissions; no blanket age limit.
  FeatureBackgroundPresencePoll = (1 << 12), // Supports GetPresenceRequest presence sampling
};

class Protocol
{
public:
  Protocol()
  {
  }

  virtual ~Protocol()
  {
  }

  virtual std::string GetProfileId() const = 0;
  virtual std::string GetProfileDisplayName() const = 0;
  virtual bool HasFeature(ProtocolFeature p_ProtocolFeature) const = 0;
  virtual bool IsGroupChat(const std::string& p_ChatId) const = 0;
  virtual std::string GetSelfId() const = 0;

  virtual bool SetupProfile(const std::string& p_ProfilesDir, std::string& p_ProfileId) = 0;
  virtual bool LoadProfile(const std::string& p_ProfilesDir, const std::string& p_ProfileId) = 0;
  virtual bool CloseProfile() = 0;

  virtual bool Login() = 0;
  virtual bool Logout() = 0;

  virtual void SendRequest(std::shared_ptr<RequestMessage> p_Request) = 0;
  virtual void SetMessageHandler(const std::function<void(std::shared_ptr<ServiceMessage>)>& p_MessageHandler) = 0;
};

// Request and notify message types
enum MessageType
{
  UnknownType = 0,
  // Request messages
  RequestMessageType,
  GetContactsRequestType,
  GetChatsRequestType,
  GetStatusRequestType,
  GetPresenceRequestType,
  GetMessageRequestType,
  GetMessagesRequestType,
  SendMessageRequestType,
  EditMessageRequestType,
  DeferNotifyRequestType,
  DeferGetChatDetailsRequestType,
  DeferGetUserDetailsRequestType,
  DownloadFileRequestType,
  DeferDownloadFileRequestType,
  MarkMessageReadRequestType,
  DeleteMessageRequestType,
  DeleteChatRequestType,
  ArchiveChatRequestType,
  PinChatRequestType,
  PinMessageRequestType,
  SendTypingRequestType,
  SetStatusRequestType,
  CreateChatRequestType,
  SetCurrentChatRequestType,
  DeferGetSponsoredMessagesRequestType,
  GetAvailableReactionsRequestType,
  SendReactionRequestType,
  GetUnreadReactionsRequestType,
  ReinitRequestType,
  FindMessageRequestType,
  GetGroupMembersRequestType,
  // Service messages
  ServiceMessageType,
  NewContactsNotifyType,
  NewChatsNotifyType,
  NewMessagesNotifyType,
  SendMessageNotifyType,
  ConnectNotifyType,
  MarkMessageReadNotifyType,
  DeleteMessageNotifyType,
  SendTypingNotifyType,
  SetStatusNotifyType,
  CreateChatNotifyType,
  ReceiveTypingNotifyType,
  ReceiveStatusNotifyType,
  NewMessageStatusNotifyType,
  NewMessageIsPinnedNotifyType,
  NewMessageFileNotifyType,
  DeleteChatNotifyType,
  UpdateMuteNotifyType,
  ProtocolUiControlNotifyType,
  RequestAppExitNotifyType,
  NewMessageReactionsNotifyType,
  AvailableReactionsNotifyType,
  FindMessageNotifyType,
  UpdatePinNotifyType,
  NewGroupMembersNotifyType,
  UpdateArchivedNotifyType,
  GetMessageReceiptsRequestType,
  GetMessageReactionsRequestType,
  VotePollRequestType,
  GetPollVotesRequestType,
  UpdateMembershipNotifyType,
  ClientActionRequestType,
  GetMessageEditabilityRequestType,
};

// Account tools use the same labelled lists/forms for both services. Operations
// and parameters stay internal; the UI displays titles, details and field labels.
struct ClientActionField
{
  std::string key, label, value;
};

struct ClientActionItem
{
  std::string title, detail, operation;
  std::map<std::string, std::string> params;
  std::vector<ClientActionField> fields;
  bool confirm = false;
};

struct ClientActionResult
{
  bool success = true;
  std::string title, text, filePath;
  std::vector<ClientActionItem> items;
};

struct ContactInfo
{
  std::string id;
  std::string name;
  std::string phone; // without leading '+' prefix (added by UI layer)
  bool isSelf = false;
  bool isAlias = false; // only used by wmchat
};

struct ChatInfo
{
  std::string id;
  bool isUnread = false;
  bool isUnreadMention = false; // only required for tgchat
  bool isMuted = false;
  bool isPinned = false;
  bool isArchived = false;
  int64_t lastMessageTime = -1;
};

enum FileStatus
{
  FileStatusNone = -1,
  FileStatusNotDownloaded = 0,
  FileStatusDownloaded = 1,
  FileStatusDownloading = 2,
  FileStatusDownloadFailed = 3,
};

struct FileInfo
{
  FileStatus fileStatus = FileStatusNone;
  std::string fileId;
  std::string filePath;
  std::string fileType;
  bool isViewOnce = false; // Never prefetch or render an automatic thumbnail.
};

// ensure CacheUtil and Serialization are up-to-date after modifying Reactions
static const std::string s_ReactionsSelfId = "You";
struct Reactions
{
  bool needConsolidationWithCache = false; // true = need consolidation with cache before usage
  bool updateCountBasedOnSender = false; // true = need to update emojiCount based on senderEmoji
  bool replaceCount = false; // true = replace emoji counts
  std::map<std::string, std::string> senderEmojis;
  std::map<std::string, size_t> emojiCounts;

  bool operator==(const Reactions& p_Other) const
  {
    if (senderEmojis != p_Other.senderEmojis) return false;

    if (emojiCounts != p_Other.emojiCounts) return false;

    return true;
  }

  bool operator!=(const Reactions& p_Other) const
  {
    return (*this == p_Other);
  }
};

struct ChatMessage
{
  std::string id;
  std::string senderId;
  std::string text;
  std::string quotedId;
  std::string quotedText;
  int quotedOffset = -1; // UTF-16 position for an explicitly selected Telegram excerpt; send-only.
  std::string quotedSender;
  std::string fileInfo;
  std::string link; // only required for tgchat, sponsored msg, not db cached
  std::map<std::string, std::string> mentions; // displayName -> userId, not db cached
  Reactions reactions;
  int64_t timeSent = -1;
  bool isOutgoing = true;
  bool isRead = false;
  bool isEdited = false;
  bool isDeleted = false;
  bool isPinned = false;
  bool hasMention = false; // only required for tgchat, not db cached
};

enum DownloadFileAction
{
  DownloadFileActionNone = 0,
  DownloadFileActionOpen = 1,
  DownloadFileActionSave = 2,
  DownloadFileActionTranscribe = 4,
  DownloadFileActionCacheOnly = 3, // Local cache client: never open or redraw a chat.
};

// Request messages
class RequestMessage
{
public:
  virtual ~RequestMessage() { }
  virtual MessageType GetMessageType() const { return RequestMessageType; }
};

class ClientActionRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return ClientActionRequestType; }
  std::string operation;
  std::map<std::string, std::string> params;
  std::function<void(ClientActionResult)> onResult;
};

class GetContactsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetContactsRequestType; }
};

class GetChatsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetChatsRequestType; }
  std::unordered_set<std::string> chatIds; // optionally fetch only specified chats
};

class GetStatusRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetStatusRequestType; }
  std::string userId;
};

// Background presence poller request: sample one user's online/last-seen
// status without the visible-chat bookkeeping of GetStatusRequest.
class GetPresenceRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetPresenceRequestType; }
  std::string userId;
};

class GetMessageRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetMessageRequestType; }
  std::string chatId;
  std::string msgId;
  bool cached = true; // try cache before fetch
};

class GetMessagesRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetMessagesRequestType; }
  std::string chatId;
  std::string fromMsgId;
  int32_t limit;
};

struct MessageReceipt
{
  std::string userId;
  int64_t deliveredTime = 0; // Unix seconds; zero means not supplied, not undelivered.
  int64_t readTime = 0; // -1: confirmed viewer, timestamp unavailable.
};

struct MessageReceiptInfo
{
  std::vector<MessageReceipt> receipts;
  std::string note;
};

class GetMessageReceiptsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetMessageReceiptsRequestType; }
  std::string chatId;
  std::string msgId;
  std::function<void(MessageReceiptInfo)> onResult;
};

struct MessageReactor
{
  std::string userId;
  std::string emoji;
};

struct MessageReactorInfo
{
  std::vector<MessageReactor> reactors;
  std::string note;
};

class GetMessageReactionsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetMessageReactionsRequestType; }
  std::string chatId;
  std::string msgId;
  std::function<void(MessageReactorInfo)> onResult;
};

class VotePollRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return VotePollRequestType; }
  std::string chatId;
  std::string msgId;
  std::string senderId;
  std::vector<int> optionIndexes;
  bool isOutgoing = false;
  std::function<void(bool, std::string)> onResult;
};

struct PollVote
{
  int optionIndex = -1;
  std::string userId;
};

struct PollVoteInfo
{
  std::vector<PollVote> votes;
  // Fresh poll metadata accompanies voters, including when voter names are private.
  std::vector<std::string> optionTexts;
  std::vector<int> selectedOptionIndexes;
  std::string summary;
  int maxChoices = -1;
  bool selectionKnown = false;
  bool canVote = false;
  bool canRetract = false;
  bool votersLoading = false;
  std::string note;
};

class GetPollVotesRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetPollVotesRequestType; }
  std::string chatId;
  std::string msgId;
  bool includeVoters = true; // Widget results need metadata/counts, not voter pagination.
  // May receive metadata, cumulative voter pages and a final loading=false result.
  std::function<void(PollVoteInfo)> onResult;
  // Optional: refreshed/closed dialogs can stop obsolete pagination. No locks
  // are held by the caller when this callback or onResult is invoked.
  std::function<bool()> isCancelled;
};

class SendMessageRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return SendMessageRequestType; }
  std::string chatId;
  ChatMessage chatMessage;
  // Optional completion for explicitly submitted local-widget replies.
  // Success means accepted by the protocol, not delivered/read by the recipient.
  std::function<void(bool)> onResult;
};

class GetMessageEditabilityRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetMessageEditabilityRequestType; }
  std::string chatId;
  std::string msgId;
  std::function<void(bool, std::string)> onResult;
};

class EditMessageRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return EditMessageRequestType; }
  std::string chatId;
  std::string msgId;
  ChatMessage chatMessage;
};

class MarkMessageReadRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return MarkMessageReadRequestType; }
  std::string chatId;
  std::string senderId; // only required for wmchat
  std::string msgId;
  bool readAllReactions = false;
  std::function<void(bool)> onResult;
};

class DeleteMessageRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeleteMessageRequestType; }
  std::string chatId;
  std::string senderId; // only required for wmchat
  std::string msgId;
};

class DeleteChatRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeleteChatRequestType; }
  std::string chatId;
};

class ArchiveChatRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return ArchiveChatRequestType; }
  std::string chatId;
  bool isArchived = false;
};

class PinChatRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return PinChatRequestType; }
  std::string chatId;
  bool isPinned = false;
};

class PinMessageRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return PinMessageRequestType; }
  std::string chatId;
  std::string senderId; // only required for wmchat
  std::string msgId;
  bool isPinned = false;
};

class SendTypingRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return SendTypingRequestType; }
  std::string chatId;
  bool isTyping = false;
};

class SetStatusRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return SetStatusRequestType; }
  bool isOnline = false;
};

class CreateChatRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return CreateChatRequestType; }
  std::string userId;
};

class DeferNotifyRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeferNotifyRequestType; }
  std::shared_ptr<ServiceMessage> serviceMessage;
};

class DeferGetChatDetailsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeferGetChatDetailsRequestType; }
  std::vector<std::string> chatIds;
  bool isGetTypeOnly = false;
};

class DeferGetUserDetailsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeferGetUserDetailsRequestType; }
  std::vector<std::string> userIds;
};

class DownloadFileRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DownloadFileRequestType; }
  std::string chatId;
  std::string msgId;
  std::string fileId;
  DownloadFileAction downloadFileAction = DownloadFileActionNone;
};

class DeferDownloadFileRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeferDownloadFileRequestType; }
  std::string chatId;
  std::string msgId;
  std::string fileId;
  std::string downloadId;
  DownloadFileAction downloadFileAction = DownloadFileActionNone;
};

class SetCurrentChatRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return SetCurrentChatRequestType; }
  std::string chatId;
};

class DeferGetSponsoredMessagesRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return DeferGetSponsoredMessagesRequestType; }
  std::string chatId;
};

class GetAvailableReactionsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetAvailableReactionsRequestType; }
  std::string chatId;
  std::string msgId;
};

class SendReactionRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return SendReactionRequestType; }
  std::string chatId;
  std::string senderId; // only required for wmchat
  std::string msgId;
  std::string emoji;
  std::string prevEmoji; // only required for tgchat, to clear reaction
};

class GetUnreadReactionsRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetUnreadReactionsRequestType; }
  std::string chatId;
};

class ReinitRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return ReinitRequestType; }
};

class FindMessageRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return FindMessageRequestType; }
  std::string chatId;
  std::string fromMsgId;
  std::string lastMsgId;
  std::string findText;
  std::string findMsgId;
  bool findPinned = false;
};

class GetGroupMembersRequest : public RequestMessage
{
public:
  virtual MessageType GetMessageType() const { return GetGroupMembersRequestType; }
  std::string chatId;
};

// Service messages
class ServiceMessage
{
public:
  explicit ServiceMessage(const std::string& p_ProfileId)
    : profileId(p_ProfileId) { }
  virtual ~ServiceMessage() { }
  virtual MessageType GetMessageType() const { return ServiceMessageType; }
  std::string profileId;
};

class NewContactsNotify : public ServiceMessage
{
public:
  explicit NewContactsNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewContactsNotifyType; }
  bool fullSync = false;
  std::vector<ContactInfo> contactInfos;
};

class NewChatsNotify : public ServiceMessage
{
public:
  explicit NewChatsNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewChatsNotifyType; }
  bool success = false;
  std::vector<ChatInfo> chatInfos;
};

class NewMessagesNotify : public ServiceMessage
{
public:
  explicit NewMessagesNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewMessagesNotifyType; }
  bool success = false;
  std::string chatId;
  std::vector<ChatMessage> chatMessages;
  std::string fromMsgId;
  bool cached = false;
  bool historical = false; // Requested old history; not fresh unread/chat metadata.
  bool contentUpdate = false; // Persist an exact message refresh without claiming contiguous history.
  bool sequence = false;
};

class SendMessageNotify : public ServiceMessage
{
public:
  explicit SendMessageNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return SendMessageNotifyType; }
  bool success = false;
  std::string chatId;
  ChatMessage chatMessage;
};

class ConnectNotify : public ServiceMessage
{
public:
  explicit ConnectNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return ConnectNotifyType; }
  bool success = false;
  bool isReconnect = false;
};

class MarkMessageReadNotify : public ServiceMessage
{
public:
  explicit MarkMessageReadNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return MarkMessageReadNotifyType; }
  bool success = false;
  std::string chatId;
  std::string msgId;
};

class DeleteMessageNotify : public ServiceMessage
{
public:
  explicit DeleteMessageNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return DeleteMessageNotifyType; }
  bool success = false;
  std::string chatId;
  std::string msgId;
  bool isOutgoing = false; // true if local user issued the deletion
};

class SendTypingNotify : public ServiceMessage
{
public:
  explicit SendTypingNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return SendTypingNotifyType; }
  bool success = false;
  std::string chatId;
  bool isTyping;
};

class SetStatusNotify : public ServiceMessage
{
public:
  explicit SetStatusNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return SetStatusNotifyType; }
  bool success = false;
  bool isOnline;
};

class CreateChatNotify : public ServiceMessage
{
public:
  explicit CreateChatNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return CreateChatNotifyType; }
  bool success = false;
  ChatInfo chatInfo;
};

class ReceiveTypingNotify : public ServiceMessage
{
public:
  explicit ReceiveTypingNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return ReceiveTypingNotifyType; }
  std::string chatId;
  std::string userId;
  bool isTyping = false;
};

enum TimeSeen
{
  TimeSeenNone = -1, // away, offline, seen recently
  TimeSeenReserved = 0, // not used
  TimeSeenLastMonth = 1, // seen last month
  TimeSeenLastWeek = 2, // seen last week
};

class ReceiveStatusNotify : public ServiceMessage
{
public:
  explicit ReceiveStatusNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return ReceiveStatusNotifyType; }
  std::string userId;
  std::string aliasId; // optional alternate address of the same presence identity
  bool isOnline = false;
  int64_t timeSeen = -1;
  bool recently = false; // coarse "seen recently" status (Telegram), no exact time
};

class NewMessageStatusNotify : public ServiceMessage
{
public:
  explicit NewMessageStatusNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewMessageStatusNotifyType; }
  std::string chatId;
  std::string msgId; // empty with no readThroughId means the whole incoming chat
  std::string readThroughId; // Telegram inbox marker; never covers newer messages
  bool isRead = false;
};

class NewMessageIsPinnedNotify : public ServiceMessage
{
public:
  explicit NewMessageIsPinnedNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewMessageIsPinnedNotifyType; }
  std::string chatId;
  std::string msgId;
  bool isPinned = false;
};

class NewMessageFileNotify : public ServiceMessage
{
public:
  explicit NewMessageFileNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewMessageFileNotifyType; }
  std::string chatId;
  std::string msgId;
  std::string fileInfo;
  DownloadFileAction downloadFileAction;
};

class DeleteChatNotify : public ServiceMessage
{
public:
  explicit DeleteChatNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return DeleteChatNotifyType; }
  bool success = false;
  std::string chatId;
};

class UpdateMuteNotify : public ServiceMessage
{
public:
  explicit UpdateMuteNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return UpdateMuteNotifyType; }
  bool success = false;
  std::string chatId;
  bool isMuted = false;
};

class ProtocolUiControlNotify : public ServiceMessage
{
public:
  explicit ProtocolUiControlNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return ProtocolUiControlNotifyType; }
  bool isTakeControl = false;
};

class RequestAppExitNotify : public ServiceMessage
{
public:
  explicit RequestAppExitNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return RequestAppExitNotifyType; }
};

class NewMessageReactionsNotify : public ServiceMessage
{
public:
  explicit NewMessageReactionsNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewMessageReactionsNotifyType; }
  std::string chatId;
  std::string msgId;
  Reactions reactions;
};

class AvailableReactionsNotify : public ServiceMessage
{
public:
  explicit AvailableReactionsNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return AvailableReactionsNotifyType; }
  std::string chatId;
  std::string msgId;
  std::set<std::string> emojis;
};

class FindMessageNotify : public ServiceMessage
{
public:
  explicit FindMessageNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return FindMessageNotifyType; }
  bool success = false;
  std::string chatId;
  std::string msgId;
};

class UpdatePinNotify : public ServiceMessage
{
public:
  explicit UpdatePinNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return UpdatePinNotifyType; }
  bool success = false;
  std::string chatId;
  bool isPinned = false;
  int64_t timePinned = -1;
};

class NewGroupMembersNotify : public ServiceMessage
{
public:
  explicit NewGroupMembersNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return NewGroupMembersNotifyType; }
  std::string chatId;
  std::vector<ContactInfo> contactInfos;
};

class UpdateMembershipNotify : public ServiceMessage
{
public:
  explicit UpdateMembershipNotify(const std::string& p_ProfileId) : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return UpdateMembershipNotifyType; }
  std::string chatId;
  bool isMember = true;
};

class UpdateArchivedNotify : public ServiceMessage
{
public:
  explicit UpdateArchivedNotify(const std::string& p_ProfileId)
    : ServiceMessage(p_ProfileId) { }
  virtual MessageType GetMessageType() const { return UpdateArchivedNotifyType; }
  bool success = false;
  std::string chatId;
  bool isArchived = false;
};
