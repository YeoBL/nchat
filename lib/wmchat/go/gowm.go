// gowm.go
//
// Copyright (c) 2021-2026 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

package main

import (
	"bufio"
	"context"
	"encoding/gob"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"mime"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"slices"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"google.golang.org/protobuf/proto"

	"go.mau.fi/whatsmeow/proto/waCompanionReg"
	"go.mau.fi/whatsmeow/proto/waE2E"
	"go.mau.fi/whatsmeow/proto/waHistorySync"
	"go.mau.fi/whatsmeow/proto/waWeb"
	"go.mau.fi/whatsmeow/store"

	"github.com/mdp/qrterminal"

	_ "github.com/mattn/go-sqlite3"
	"github.com/skip2/go-qrcode"
	"go.mau.fi/libsignal/logger"
	"go.mau.fi/whatsmeow"
	"go.mau.fi/whatsmeow/appstate"
	"go.mau.fi/whatsmeow/store/sqlstore"
	"go.mau.fi/whatsmeow/types"
	"go.mau.fi/whatsmeow/types/events"
	waLog "go.mau.fi/whatsmeow/util/log"
)

var whatsmeowDate int = 20260630

type JSONMessage []json.RawMessage
type JSONMessageType string

type intString struct {
	i int
	s string
}

type PollState struct {
	Name         string
	Options      []string
	MaxChoices   int                 // Zero means any number of options.
	KnownLimit   bool                // Old cached polls did not record their choice limit.
	HiddenVoters bool                // The poll owner disabled participant-name disclosure.
	Votes        map[string][]string // voter ID to SHA-256 option hashes
	VoteTimes    map[string]int64    // latest vote timestamp in milliseconds, including withdrawn votes
	SenderID     string
	RawSenderID  string
	TimeSent     int
	FromMe       bool
	IsRead       bool
}

type pendingPollVote struct {
	key   string
	event *events.Message
	vote  *waE2E.PollVoteMessage
}

const (
	maxPendingPollVotes        = 512
	maxPendingPollVotesPerPoll = 256
	maxPendingPollVoteSize     = 16 * 1024
)

type State int64

const (
	None State = iota
	Connecting
	Connected
	Disconnected
	Outdated
)

var (
	mx               sync.Mutex
	nextConnId       int                           = 0
	clients          map[int]*whatsmeow.Client     = make(map[int]*whatsmeow.Client)
	paths            map[int]string                = make(map[int]string)
	contacts         map[int]map[string]string     = make(map[int]map[string]string)
	senders          map[int]map[string]string     = make(map[int]map[string]string)
	states           map[int]State                 = make(map[int]State)
	timeReads        map[int]map[string]time.Time  = make(map[int]map[string]time.Time)
	expirations      map[int]map[string]uint32     = make(map[int]map[string]uint32)
	handlers         map[int]*WmEventHandler       = make(map[int]*WmEventHandler)
	sendTypes        map[int]int                   = make(map[int]int)
	namesSynced      map[int]bool                  = make(map[int]bool)
	passkeyWait      map[int]bool                  = make(map[int]bool)
	pollStates       map[int]map[string]*PollState = make(map[int]map[string]*PollState)
	pendingPollVotes map[int][]pendingPollVote     = make(map[int][]pendingPollVote)
)

func pollStateKey(chatID, messageID string) string { return chatID + "\x00" + messageID }

// Called with mx held. Early votes are bounded and saved with the private poll cache.
func queuePendingPollVote(connID int, key string, event *events.Message, vote *waE2E.PollVoteMessage) {
	if event == nil || event.Message == nil || proto.Size(event.Message) > maxPendingPollVoteSize ||
		(vote != nil && proto.Size(vote) > maxPendingPollVoteSize) {
		return
	}
	pending := pendingPollVotes[connID]
	count, oldest := 0, -1
	for i, previous := range pending {
		if previous.key != key {
			continue
		}
		if previous.event.Info.ID == event.Info.ID &&
			canonicalPollVoterID(clients[connID], previous.event.Info.Sender.String()) ==
				canonicalPollVoterID(clients[connID], event.Info.Sender.String()) {
			if previous.vote == nil && vote != nil {
				// Phone history can supply the already-decoded version of an
				// update whose original encryption secret never reaches us.
				copyEvent := *event
				copyEvent.Message = proto.Clone(event.Message).(*waE2E.Message)
				pending[i] = pendingPollVote{key, &copyEvent, proto.Clone(vote).(*waE2E.PollVoteMessage)}
				pendingPollVotes[connID] = pending
			}
			return // Never downgrade a decoded update on an encrypted resend.
		}
		if oldest < 0 {
			oldest = i
		}
		count++
	}
	if count >= maxPendingPollVotesPerPoll {
		pending = append(pending[:oldest], pending[oldest+1:]...)
	}
	if len(pending) >= maxPendingPollVotes {
		pending = pending[1:]
	}
	copyEvent := *event
	copyEvent.Message = proto.Clone(event.Message).(*waE2E.Message)
	if vote != nil {
		vote = proto.Clone(vote).(*waE2E.PollVoteMessage)
	}
	pendingPollVotes[connID] = append(pending, pendingPollVote{key, &copyEvent, vote})
}

// Called with mx held; other polls and accounts keep their own early votes.
func takePendingPollVotes(connID int, key string) []pendingPollVote {
	var ready, remaining []pendingPollVote
	for _, update := range pendingPollVotes[connID] {
		if update.key == key {
			ready = append(ready, update)
		} else {
			remaining = append(remaining, update)
		}
	}
	if len(remaining) == 0 {
		delete(pendingPollVotes, connID)
	} else {
		pendingPollVotes[connID] = remaining
	}
	return ready
}

func decryptPendingPollVotes(client *whatsmeow.Client, pending []pendingPollVote) []pendingPollVote {
	var ready []pendingPollVote
	for _, update := range pending {
		if update.vote == nil {
			if client == nil || client.Store == nil || client.Store.MsgSecrets == nil {
				continue
			}
			vote, err := client.DecryptPollVote(context.Background(), update.event)
			if err != nil {
				continue // Missing or invalid secrets cannot produce a trustworthy vote.
			}
			update.vote = vote
		}
		ready = append(ready, update)
	}
	return ready
}

func recordPollUpdate(state *PollState, client *whatsmeow.Client, update pendingPollVote) bool {
	timestamp := update.event.Message.GetPollUpdateMessage().GetSenderTimestampMS()
	if timestamp <= 0 {
		timestamp = update.event.Info.Timestamp.UnixMilli()
	}
	voterID := canonicalPollVoterID(client, update.event.Info.Sender.String())
	return setRecordedPollVote(state, voterID, update.vote.GetSelectedOptions(), timestamp)
}

func pollStorePath(path string) string { return path + "/polls.dat" }

// keep in sync with enum AttachmentSendType in appconfig.h
var AttachmentSendAsDocument = 0
var AttachmentSendAsType = 1
var AttachmentSendAsSticker = 2

// keep in sync with enum FileStatus in protocol.h
var FileStatusNone = -1
var FileStatusNotDownloaded = 0
var FileStatusDownloaded = 1
var FileStatusDownloading = 2
var FileStatusDownloadFailed = 3

// keep in sync with enum Flag in status.h
var FlagNone = 0
var FlagOffline = (1 << 0)
var FlagConnecting = (1 << 1)
var FlagOnline = (1 << 2)
var FlagFetching = (1 << 3)
var FlagSending = (1 << 4)
var FlagUpdating = (1 << 5)
var FlagSyncing = (1 << 6)
var FlagAway = (1 << 7)

// keep in sync with enum NotifyType in wmchat.cpp
var NotifyDirect = 0
var NotifyCache = 1
var NotifySendCached = 2

func SaveMap(path string, m map[string]string) error {
	f, err := os.Create(path)
	if err != nil {
		return err
	}
	defer f.Close()
	return gob.NewEncoder(f).Encode(m)
}

func LoadMap(path string) (map[string]string, error) {
	f, err := os.Open(path)
	if err != nil {
		return make(map[string]string), err
	}
	defer f.Close()
	var m map[string]string
	if err := gob.NewDecoder(f).Decode(&m); err != nil {
		return make(map[string]string), err
	}
	return m, nil
}

func GetContactsStorePath(connPath string) string {
	return connPath + "/contacts.dat"
}

func GetSendersStorePath(connPath string) string {
	return connPath + "/senders.dat"
}

func AddConn(conn *whatsmeow.Client, path string, sendType int) int {
	mx.Lock()
	var connId int = nextConnId
	nextConnId++
	clients[connId] = conn
	paths[connId] = path
	contacts[connId], _ = LoadMap(GetContactsStorePath(path))
	senders[connId], _ = LoadMap(GetSendersStorePath(path))
	states[connId] = None
	timeReads[connId] = make(map[string]time.Time)
	expirations[connId] = make(map[string]uint32)
	handlers[connId] = &WmEventHandler{connId: connId, mutes: &chatMuteState{}, favorites: &widgetFavorites{}}
	sendTypes[connId] = sendType
	namesSynced[connId] = false
	var loadErr error
	pollStates[connId], pendingPollVotes[connId], loadErr = loadPollCache(pollStorePath(path))
	if loadErr != nil {
		pollStoreBlocked[connId] = true
		LOG_WARNING(fmt.Sprintf("load poll cache failed: %v", loadErr))
	}
	mx.Unlock()
	return connId
}

func RemoveConn(connId int) {
	if handler := GetHandler(connId); handler != nil {
		handler.stopMuteTimers()
	}
	closeActionMessages(GetPath(connId))
	mx.Lock()
	SaveMap(GetContactsStorePath(paths[connId]), contacts[connId])
	SaveMap(GetSendersStorePath(paths[connId]), senders[connId])
	savePollCache(connId)
	delete(clients, connId)
	delete(paths, connId)
	delete(contacts, connId)
	delete(senders, connId)
	delete(states, connId)
	delete(timeReads, connId)
	delete(expirations, connId)
	delete(handlers, connId)
	delete(sendTypes, connId)
	delete(namesSynced, connId)
	delete(pollStates, connId)
	delete(pendingPollVotes, connId)
	delete(pollStoreBlocked, connId)
	delete(pollStoreWriteErrors, connId)
	mx.Unlock()
}

func GetClient(connId int) *whatsmeow.Client {
	mx.Lock()
	var client *whatsmeow.Client = clients[connId]
	mx.Unlock()
	return client
}

func GetHandler(connId int) *WmEventHandler {
	mx.Lock()
	var handler *WmEventHandler = handlers[connId]
	mx.Unlock()
	return handler
}

func GetPath(connId int) string {
	mx.Lock()
	var path string = paths[connId]
	mx.Unlock()
	return path
}

func GetSendType(connId int) int {
	mx.Lock()
	var sendType int = sendTypes[connId]
	mx.Unlock()
	return sendType
}

func GetState(connId int) State {
	mx.Lock()
	var state State = states[connId]
	mx.Unlock()
	return state
}

func SetState(connId int, status State) {
	mx.Lock()
	states[connId] = status
	mx.Unlock()
}

func SetPasskeyWait(connId int, isWait bool) {
	mx.Lock()
	passkeyWait[connId] = isWait
	mx.Unlock()
}

func GetPasskeyWait(connId int) bool {
	mx.Lock()
	var isWait bool = passkeyWait[connId]
	mx.Unlock()
	return isWait
}

func GetNamesSynced(connId int) bool {
	mx.Lock()
	var isNamesSynced bool = namesSynced[connId]
	mx.Unlock()
	return isNamesSynced
}

func SetNamesSynced(connId int, synced bool) {
	mx.Lock()
	namesSynced[connId] = synced
	mx.Unlock()
}

func HasContact(connId int, id string) bool {
	var ok bool
	mx.Lock()
	_, ok = contacts[connId][id]
	mx.Unlock()
	return ok
}

func AddContactName(connId int, id string, name string) {
	mx.Lock()
	if contacts[connId] == nil {
		contacts[connId] = make(map[string]string)
	}
	contacts[connId][id] = name
	mx.Unlock()
}

func GetContactName(connId int, id string) string {
	var name string
	var ok bool
	mx.Lock()
	name, ok = contacts[connId][id]
	mx.Unlock()
	if !ok {
		name = id
	}
	return name
}

func preferKnownName(connId int, id, name string) string {
	known := GetContactName(connId, id)
	if (name == "" || strings.HasPrefix(name, "+")) && known != id && known != "" && !strings.HasPrefix(known, "+") {
		return known
	}
	return name
}

func HasSender(connId int, id string) bool {
	var ok bool
	mx.Lock()
	_, ok = senders[connId][id]
	mx.Unlock()
	return ok
}

func AddSender(connId int, id string, name string) {
	mx.Lock()
	if senders[connId] == nil {
		senders[connId] = make(map[string]string)
	}
	senders[connId][id] = name
	mx.Unlock()
}

func GetAllSenders(connId int) map[string]string {
	allSenders := make(map[string]string)
	mx.Lock()
	allSenders = senders[connId]
	mx.Unlock()
	return allSenders
}

func RemoveSender(connId int, id string) {
	mx.Lock()
	if senders[connId] != nil {
		delete(senders[connId], id)
	}
	mx.Unlock()
}

func GetTimeRead(connId int, chatId string) time.Time {
	var timeRead time.Time
	var ok bool
	mx.Lock()
	timeRead, ok = timeReads[connId][chatId]
	mx.Unlock()
	if !ok {
		timeRead = time.Time{}
	}
	return timeRead
}

func SetTimeRead(connId int, chatId string, timeRead time.Time) {
	mx.Lock()
	if timeReads[connId] == nil {
		timeReads[connId] = make(map[string]time.Time)
	}
	timeReads[connId][chatId] = timeRead
	mx.Unlock()
}

func GetExpiration(connId int, chatId string) uint32 {
	var expiration uint32
	var ok bool
	mx.Lock()
	expiration, ok = expirations[connId][chatId]
	mx.Unlock()
	if !ok {
		expiration = 0
	}
	return expiration
}

func SetExpiration(connId int, chatId string, expiration uint32) {
	mx.Lock()
	if expirations[connId] == nil {
		expirations[connId] = make(map[string]uint32)
	}
	expirations[connId][chatId] = expiration
	mx.Unlock()
}

// download info
var downloadInfoVersion = 2 // Bump for incompatible changes; optional fields preserve existing download IDs.
type DownloadInfo struct {
	Version    int    `json:"Version_int"`
	Url        string `json:"Url_string"`
	DirectPath string `json:"DirectPath_string"`

	TargetPath string              `json:"TargetPath_string"`
	MediaKey   []byte              `json:"MediaKey_arraybyte"`
	MediaType  whatsmeow.MediaType `json:"MediaType_MediaType"`

	FileEncSha256 []byte `json:"FileEncSha256_arraybyte"`
	FileSha256    []byte `json:"FileSha256_arraybyte"`
	ViewOnce      bool   `json:"ViewOnce_bool,omitempty"`
}

func DownloadableMessageToFileId(client *whatsmeow.Client, msg whatsmeow.DownloadableMessage, targetPath string) string {
	var info DownloadInfo
	info.Version = downloadInfoVersion

	info.TargetPath = targetPath
	info.MediaKey = msg.GetMediaKey()
	info.FileEncSha256 = msg.GetFileEncSHA256()
	info.FileSha256 = msg.GetFileSHA256()
	info.ViewOnce = isViewOnceDownload(msg)

	info.MediaType = whatsmeow.GetMediaType(msg)
	if len(info.MediaType) == 0 {
		LOG_WARNING(fmt.Sprintf("unknown mediatype in msg %+v", msg))
		return ""
	}

	urlable, ok := msg.(whatsmeow.DownloadableMessageWithURL)
	if ok && len(urlable.GetUrl()) > 0 {
		info.Url = urlable.GetUrl()
	} else if len(msg.GetDirectPath()) > 0 {
		info.DirectPath = msg.GetDirectPath()
	} else {
		LOG_WARNING(fmt.Sprintf("url and path not present"))
		return ""
	}

	LOG_TRACE(fmt.Sprintf("fileInfo %#v", info))
	bytes, err := json.Marshal(info)
	if err != nil {
		LOG_WARNING(fmt.Sprintf("json encode failed"))
		return ""
	}

	str := string(bytes)
	LOG_TRACE(fmt.Sprintf("fileId %s", str))

	return str
}

func DownloadFromFileId(connId int, fileId string) (string, int) {
	LOG_TRACE(fmt.Sprintf("fileId %s", fileId))
	var info DownloadInfo
	if err := json.Unmarshal([]byte(fileId), &info); err != nil {
		LOG_WARNING(fmt.Sprintf("unmarshal fileId failed: %v", err))
		return "", FileStatusDownloadFailed
	}
	if info.Version != downloadInfoVersion {
		LOG_WARNING(fmt.Sprintf("unsupported version %d", info.Version))
		return "", FileStatusDownloadFailed
	}

	LOG_TRACE(fmt.Sprintf("fileInfo %#v", info))

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return "", FileStatusDownloadFailed
	}

	targetPath := info.TargetPath
	filePath := ""
	fileStatus := FileStatusNone

	// download if not yet present
	if _, statErr := os.Stat(targetPath); os.IsNotExist(statErr) {
		LOG_TRACE(fmt.Sprintf("download new %#v", targetPath))
		CWmSetStatus(connId, FlagFetching)

		data, err := DownloadFromFileInfo(client, info)
		if err != nil {
			LOG_WARNING(fmt.Sprintf("download error %#v", err))
			fileStatus = FileStatusDownloadFailed
		} else {
			file, err := os.Create(targetPath)
			if err != nil {
				LOG_WARNING(fmt.Sprintf("create error %#v", err))
				fileStatus = FileStatusDownloadFailed
			} else {
				defer file.Close()
				_, err = file.Write(data)
				if err != nil {
					LOG_WARNING(fmt.Sprintf("write error %#v", err))
					fileStatus = FileStatusDownloadFailed
				} else {
					LOG_TRACE(fmt.Sprintf("download ok"))
					filePath = targetPath
					fileStatus = FileStatusDownloaded
				}
			}
		}
		CWmClearStatus(connId, FlagFetching)
	} else {
		LOG_TRACE(fmt.Sprintf("download cached %#v", targetPath))
		filePath = targetPath
		fileStatus = FileStatusDownloaded
	}

	return filePath, fileStatus
}

func DownloadFromFileInfo(client *whatsmeow.Client, info DownloadInfo) ([]byte, error) {
	ctx := context.TODO()
	if len(info.Url) > 0 {
		LOG_TRACE(fmt.Sprintf("download url: %s", info.Url))
		return client.DownloadMediaWithUrl(ctx, info.Url, info.MediaKey, info.MediaType, info.FileEncSha256, info.FileSha256)
	} else if len(info.DirectPath) > 0 {
		LOG_TRACE(fmt.Sprintf("download directpath: %s", info.DirectPath))
		return client.DownloadMediaWithPath(ctx, info.DirectPath, info.FileEncSha256, info.FileSha256, info.MediaKey, info.MediaType, whatsmeow.GetMMSType(info.MediaType), false)
	} else {
		LOG_WARNING(fmt.Sprintf("url and path not present"))
		return nil, whatsmeow.ErrNoURLPresent
	}
}

// utils
func ShowImage(path string) {
	switch runtime.GOOS {
	case "linux":
		LOG_DEBUG("xdg-open " + path)
		exec.Command("xdg-open", path).Start()
	case "darwin":
		LOG_DEBUG("open " + path)
		exec.Command("open", path).Start()
	default:
		LOG_WARNING(fmt.Sprintf("unsupported os \"%s\"", runtime.GOOS))
	}
}

func GetOSName() string {
	switch runtime.GOOS {
	case "linux":
		return "Linux"
	case "darwin":
		return "Mac OS"
	default:
		return "Linux"
	}
}

func GetClientDisplayName() string {
	return "Firefox (" + GetOSName() + ")"
}

func GetPhoneNumberFromPath(path string) string {
	profileDirName := filepath.Base(filepath.Clean(path)) // e.g. "WhatsAppMd_+6511111111"
	lastUnderscoreIndex := strings.LastIndex(profileDirName, "_")
	if lastUnderscoreIndex != -1 && lastUnderscoreIndex+1 < len(profileDirName) {
		return profileDirName[lastUnderscoreIndex+1:]
	}
	return ""
}

func GetConfigOrEnvFlag(envVarName string) bool {
	configParamName := strings.ToLower(envVarName)
	isConfigSet := CWmAppConfigGetNum(configParamName)
	if IntToBool(isConfigSet) {
		return true
	}

	_, isEnvSet := os.LookupEnv(envVarName)
	if isEnvSet {
		CWmAppConfigSetNum(configParamName, 1)
		return true
	}

	return false
}

func HasGUI() bool {
	return IntToBool(CWmHasGui())
}

func BoolToInt(b bool) int {
	if b {
		return 1
	}
	return 0
}

func IntToBool(i int) bool {
	return i != 0
}

func StringToInt(s string) int {
	i, err := strconv.Atoi(s)
	if err != nil {
		return 0
	}
	return i
}

func SanitizeName(text string) string {
	newText := strings.ReplaceAll(text, "\n", " ")
	if newText != text {
		LOG_DEBUG(fmt.Sprintf("sanitized '%s' -> '%s'", text, newText))
	}
	return newText
}

// Convert Jid to string without any mapping, use with care!
func StrFromJid(jid types.JID) string {
	return jid.User + "@" + jid.Server
}

// Check if self id
func IsSelfUser(client *whatsmeow.Client, userId string) bool {
	if client == nil || client.Store.ID == nil {
		return false
	}
	return (StrFromJid(*client.Store.ID) == userId) || (StrFromJid(client.Store.LID) == userId)
}

// Check if self chat
func IsSelfChat(client *whatsmeow.Client, chatId string) bool {
	if client == nil || client.Store.ID == nil {
		return false
	}
	return (StrFromJid(*client.Store.ID) == chatId)
}

// Get chat id
func GetChatId(client *whatsmeow.Client, chatJid *types.JID, senderJid *types.JID) string {
	if chatJid == nil {
		LOG_WARNING(fmt.Sprintf("chatJid is nil\n%s", string(debug.Stack())))
		return ""
	} else if chatJid.Server == types.BroadcastServer && chatJid.User == "status" {
		// place status messages under a dedicated chat
		return StrFromJid(*chatJid)
	} else if chatJid.Server == types.BroadcastServer && chatJid.User != "status" {
		if senderJid != nil {
			userId := GetUserId(client, nil, senderJid)
			if client.Store.ID != nil && userId == StrFromJid(*client.Store.ID) {
				// place broadcast message from self under the broadcast list chat
				return StrFromJid(*chatJid)
			} else {
				// place broadcast messages under corresponding sender, not a dedicated 'broadcast' chat
				// i.e. intentional fall-through to second argument
				return userId
			}
		} else {
			// @todo: consider if we need to avoid this scenario
		}
	} else if chatJid.Server == types.HiddenUserServer {
		// try map lid chat id to phone number based
		ctx := context.TODO()
		if pChatJid, _ := client.Store.LIDs.GetPNForLID(ctx, *chatJid); !pChatJid.IsEmpty() {
			return StrFromJid(pChatJid)
		}
	}

	// fall back to plain chatJid
	return StrFromJid(*chatJid)
}

// Get user id
func GetUserId(client *whatsmeow.Client, chatJid *types.JID, userJid *types.JID) string {
	if userJid == nil {
		LOG_WARNING(fmt.Sprintf("userJid is nil\n%s", string(debug.Stack())))
		return ""
	} else if chatJid != nil && chatJid.Server == types.GroupServer {
		// use sender jid as-is in group
		return StrFromJid(*userJid)
	} else if userJid.Server == types.HiddenUserServer {
		// try map lid sender id to phone number based
		ctx := context.TODO()
		if pUserJid, _ := client.Store.LIDs.GetPNForLID(ctx, *userJid); !pUserJid.IsEmpty() {
			return StrFromJid(pUserJid)
		}
	}

	// fall back to plain senderJid
	return StrFromJid(*userJid)
}

// Check if read
func IsRead(isSyncRead bool, isSelfChat bool, fromMe bool, timeSent time.Time, timeRead time.Time) bool {
	// consider message read:
	// - during initial sync for chats with no unread messages
	// - in self chat / saved messages
	// - from others and timeSent <= timeRead i.e.. !timeSent.After(timeRead)
	return isSyncRead || isSelfChat || (!fromMe && !timeSent.After(timeRead))
}

func ParseWebMessageInfo(selfJid types.JID, chatJid types.JID, webMsg *waWeb.WebMessageInfo) *types.MessageInfo {
	info := types.MessageInfo{
		MessageSource: types.MessageSource{
			Chat:     chatJid,
			IsFromMe: webMsg.GetKey().GetFromMe(),
			IsGroup:  chatJid.Server == types.GroupServer,
		},
		ID:        webMsg.GetKey().GetID(),
		PushName:  webMsg.GetPushName(),
		Timestamp: time.Unix(int64(webMsg.GetMessageTimestamp()), 0),
	}
	if info.IsFromMe {
		info.Sender = selfJid
	} else if webMsg.GetParticipant() != "" {
		info.Sender, _ = types.ParseJID(webMsg.GetParticipant())
	} else if webMsg.GetKey().GetParticipant() != "" {
		info.Sender, _ = types.ParseJID(webMsg.GetKey().GetParticipant())
	} else {
		info.Sender = chatJid
	}
	if info.Sender.IsEmpty() {
		return nil
	}
	return &info
}

func SliceIndex(list []string, value string, defaultValue int) int {
	index := slices.Index(list, value)
	if index == -1 {
		index = defaultValue
	}
	return index
}

func ExtensionByType(mimeType string, defaultExt string) string {
	ext := defaultExt
	exts, extErr := mime.ExtensionsByType(mimeType)
	if extErr == nil && len(exts) > 0 {
		// prefer common extensions over less common (.jpe, etc) returned by mime library
		preferredExts := []string{".jpg", ".jpeg"}
		sort.Slice(exts, func(i, j int) bool {
			return SliceIndex(preferredExts, exts[i], math.MaxInt32) < SliceIndex(preferredExts, exts[j], math.MaxInt32)
		})
		ext = exts[0]
	}

	return ext
}

// logger
type ncLogger struct{}

func (s *ncLogger) Debugf(msg string, args ...interface{}) {
	LOG_TRACE(fmt.Sprintf("whatsmeow %s", fmt.Sprintf(msg, args...)))
}

func (s *ncLogger) Infof(msg string, args ...interface{}) {
	LOG_INFO(fmt.Sprintf("whatsmeow %s", fmt.Sprintf(msg, args...)))
}

func (s *ncLogger) Warnf(msg string, args ...interface{}) {
	LOG_WARNING(fmt.Sprintf("whatsmeow %s", fmt.Sprintf(msg, args...)))
}

func (s *ncLogger) Errorf(msg string, args ...interface{}) {
	LOG_ERROR(fmt.Sprintf("whatsmeow %s", fmt.Sprintf(msg, args...)))
}

func (s *ncLogger) Sub(mod string) waLog.Logger {
	return s
}

func NcLogger() waLog.Logger {
	return &ncLogger{}
}

// loggable
type ncSignalLogger struct{}

func (s *ncSignalLogger) Debug(caller, msg string) {
	LOG_DEBUG(fmt.Sprintf("whatsmeow %s", fmt.Sprintf("%s %s", caller, msg)))
}

func (s *ncSignalLogger) Info(caller, msg string) {
	LOG_INFO(fmt.Sprintf("whatsmeow %s", fmt.Sprintf("%s %s", caller, msg)))
}

func (s *ncSignalLogger) Warning(caller, msg string) {
	LOG_WARNING(fmt.Sprintf("whatsmeow %s", fmt.Sprintf("%s %s", caller, msg)))
}

func (s *ncSignalLogger) Error(caller, msg string) {
	LOG_ERROR(fmt.Sprintf("whatsmeow %s", fmt.Sprintf("%s %s", caller, msg)))
}

func (s *ncSignalLogger) Configure(ss string) {
}

// event handling
type WmEventHandler struct {
	favorites       *widgetFavorites       // Shared with copied importers.
	mutes           *chatMuteState         // Shared by copied history importers for this connection.
	notifyMute      func(int, string, int) // Optional offline mute sink.
	connId          int
	importedHistory bool
	notifyMessage   messageNotifyFunc                                // Optional per-handler sink for offline bridge fixtures.
	notifyStatus    func(int, string, string, int, int)              // Optional offline presence sink.
	notifyContact   func(int, string, string, string, int, int, int) // Optional offline contact sink.
}

func (handler *WmEventHandler) HandleEvent(rawEvt interface{}) {
	switch evt := rawEvt.(type) {

	case *events.AppStateSyncComplete:
		// this happens after initial logon via QR code
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		if evt.Name == appstate.WAPatchCriticalBlock {
			LOG_TRACE("AppStateSyncComplete WAPatchCriticalBlock")
			handler.HandleConnected()
		} else if evt.Name == appstate.WAPatchRegularLow {
			if client := GetClient(handler.connId); client != nil {
				handler.refreshKnownChatMutes(client)
			}
		} else if evt.Name == appstate.WAPatchRegular {
			LOG_TRACE("AppStateSyncComplete WAPatchRegular")
			handler.HandleSyncContacts()
		}

	case *events.PushNameSetting:
		// send presence when the pushname is changed remotely
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleConnected()

	case *events.PushName:
		// other device changed our friendly name
		LOG_TRACE(fmt.Sprintf("%#v", evt))

	case *events.Connected:
		// connected
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleConnected()
		// Availability is unknown until the first successful announce, so
		// mark away BEFORE publishing connected/online: the reconnect
		// notification can otherwise announce availability and clear away
		// before this handler sets it.
		CWmSetStatus(handler.connId, FlagAway)
		SetState(handler.connId, Connected)
		CWmSetStatus(handler.connId, FlagOnline)
		CWmClearStatus(handler.connId, FlagConnecting)
		handler.loadWidgetFavorites()

	case *events.Disconnected:
		// disconnected
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		CWmClearStatus(handler.connId, FlagOnline)
		// Do not keep displaying a stale away state while disconnected;
		// Connected re-marks the profile away until the next announce.
		CWmClearStatus(handler.connId, FlagAway)

	case *events.StreamReplaced:
		// TODO: find out when exactly this happens and how to handle it
		LOG_TRACE(fmt.Sprintf("%#v", evt))

	case *events.Message:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		message := evt.Message
		if evt.IsViewOnce {
			message = markDeliveredViewOnce(message)
		}
		info := evt.Info
		if evt.IsEdit {
			info.Edit = types.EditAttributeMessageEdit
		}
		handler.HandleMessage(info, message, false /*isSyncRead*/)
		if evt.SourceWebMsg != nil {
			handler.RecoverHistoricalReceipts(evt.Info.Chat, evt.SourceWebMsg)
			handler.RecoverHistoricalPollVotes(evt.Info, evt.SourceWebMsg)
		}

	case *events.UndecryptableMessage:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleUndecryptableMessage(evt)

	case *events.Receipt:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleReceipt(evt)

	case *events.Presence:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandlePresence(evt)

	case *events.ChatPresence:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleChatPresence(evt)

	case *events.HistorySync:
		// This happens after initial logon via QR code (after AppStateSyncComplete)
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleHistorySync(evt)

	case *events.NewsletterJoin:
		name := evt.ThreadMeta.Name.Text
		CWmNewContactsNotify(handler.connId, evt.ID.String(), name, "", 0, 0, NotifyDirect)
		AddContactName(handler.connId, evt.ID.String(), name)
	case *events.NewsletterLeave:
		CWmUpdateMuteNotify(handler.connId, evt.ID.String(), 1)
	case *events.NewsletterMuteChange:
		CWmUpdateMuteNotify(handler.connId, evt.ID.String(), BoolToInt(evt.Mute == types.NewsletterMuteOn))

	case *events.AppState:
		if len(evt.Index) > 0 && evt.Index[0] == appstate.IndexFavorites {
			handler.handleWidgetFavorites(evt)
			return
		}
		LOG_TRACE(fmt.Sprintf("%#v - %#v / %#v", evt, evt.Index, evt.SyncActionValue))

	case *events.MarkChatAsRead:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		if evt.Action != nil && evt.Action.GetRead() {
			client := GetClient(handler.connId)
			if client != nil {
				CWmNewMessageStatusNotify(handler.connId, GetChatId(client, &evt.JID, nil), "", BoolToInt(true))
			}
		}

	case *events.LoggedOut:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleLoggedOut()

	case *events.QR:
		// handled in WmLogin
		LOG_TRACE(fmt.Sprintf("%#v", evt))

	case *events.PairSuccess:
		LOG_TRACE(fmt.Sprintf("%#v", evt))

	case *events.JoinedGroup:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		if evt != nil {
			handler.PublishGroupName(&evt.GroupInfo)
		}

	case *events.OfflineSyncCompleted:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleSyncContacts()

	case *events.GroupInfo:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleGroupInfo(evt)

	case *events.DeleteChat:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleDeleteChat(evt)

	case *events.Mute:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleMute(evt)

	case *events.Archive:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleArchive(evt)

	case *events.Pin:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandlePin(evt)

	case *events.ClientOutdated:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleClientOutdated()

	case *events.DeleteForMe:
		LOG_TRACE(fmt.Sprintf("%#v", evt))
		handler.HandleDeleteForMe(evt)

	default:
		LOG_TRACE(fmt.Sprintf("Event type not handled: %#v", rawEvt))
	}
}

func (handler *WmEventHandler) HandleConnected() {
	LOG_TRACE(fmt.Sprintf("HandleConnected"))
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	handler.ReplayCachedPolls()
	handler.refreshKnownChatMutes(client)

	if len(client.Store.PushName) == 0 {
		return
	}
}

func (handler *WmEventHandler) HandleReceipt(receipt *events.Receipt) {
	// Preserve recipient-level events before reducing them to the legacy checkmark.
	// Self/sync receipts describe our reading of incoming messages, not recipients.
	if receipt.Type == types.ReceiptTypeDelivered || receipt.Type == types.ReceiptTypeRead || receipt.Type == types.ReceiptTypePlayed {
		if client := GetClient(handler.connId); client != nil && !receipt.Sender.IsEmpty() && !IsSelfUser(client, StrFromJid(receipt.Sender)) {
			var delivered, read int64
			if receipt.Type == types.ReceiptTypeDelivered {
				delivered = receipt.Timestamp.Unix()
			} else {
				read = receipt.Timestamp.Unix()
			}
			userID := canonicalReceiptUserID(client, receipt.Sender.String())
			for _, id := range receipt.MessageIDs {
				CWmMessageReceipt(handler.connId, GetChatId(client, &receipt.Chat, nil), id, userID, delivered, read)
			}
		}
	}
	if receipt.Type == events.ReceiptTypeRead || receipt.Type == events.ReceiptTypeReadSelf {
		LOG_TRACE(fmt.Sprintf("%#v was read by %s at %s", receipt.MessageIDs, receipt.SourceString(), receipt.Timestamp))
		connId := handler.connId
		var client *whatsmeow.Client = GetClient(connId)
		if client == nil {
			LOG_WARNING("client is nil")
			return
		}
		chatId := GetChatId(client, &receipt.MessageSource.Chat, nil)
		isRead := true
		for _, msgId := range receipt.MessageIDs {
			LOG_TRACE(fmt.Sprintf("Call CWmNewMessageStatusNotify"))
			CWmNewMessageStatusNotify(connId, chatId, msgId, BoolToInt(isRead))
		}
	} else if receipt.Type == types.ReceiptTypePlayed || receipt.Type == types.ReceiptTypePlayedSelf {
		// played receipts are sent for view-once media and for voice notes; treat both as read.
		connId := handler.connId
		var client *whatsmeow.Client = GetClient(connId)
		if client == nil {
			LOG_WARNING("client is nil")
			return
		}
		chatId := GetChatId(client, &receipt.MessageSource.Chat, nil)
		isRead := true
		for _, msgId := range receipt.MessageIDs {
			LOG_TRACE(fmt.Sprintf("Call CWmNewMessageStatusNotify"))
			CWmNewMessageStatusNotify(connId, chatId, msgId, BoolToInt(isRead))
		}
	}
}

func (handler *WmEventHandler) HandleUndecryptableMessage(evt *events.UndecryptableMessage) {
	if evt.UnavailableType != events.UnavailableTypeViewOnce {
		LOG_TRACE(fmt.Sprintf("UndecryptableMessage type %q ignore", evt.UnavailableType))
		return
	}

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	messageInfo := evt.Info
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(false /*isSyncRead*/, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))

	// WhatsApp does not relay view-once content to companion devices; show an informational
	// message similar to WhatsApp Web's so the user knows what arrived and where to view it.
	text := "[View once restricted to phone]"

	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: view once placeholder", chatId))
	CWmNewMessagesNotify(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), "" /*quotedId*/, "" /*fileId*/, "" /*filePath*/, FileStatusNone, timeSent,
		BoolToInt(isRead), BoolToInt(false) /*isEdited*/)
}

func (handler *WmEventHandler) HandlePresence(presence *events.Presence) {
	if presence != nil && presence.From.User != "" && (presence.From.Server == types.DefaultUserServer || presence.From.Server == types.HiddenUserServer) {
		connId := handler.connId
		var client *whatsmeow.Client = GetClient(connId)
		if client == nil {
			LOG_WARNING("client is nil")
			return
		}
		user, alias := presenceIdentities(context.TODO(), client.Store.LIDs, presence.From)
		aliasId := ""
		if !alias.IsEmpty() {
			aliasId = StrFromJid(alias)
		}
		isOnline := !presence.Unavailable
		timeSeen := 0 // Unknown/hidden, never convert Go's zero time to a date.
		if !isOnline && !presence.LastSeen.IsZero() && presence.LastSeen.Unix() > 0 && presence.LastSeen.Unix() <= math.MaxInt32 {
			timeSeen = int(presence.LastSeen.Unix())
		}
		notify := handler.notifyStatus
		if notify == nil {
			notify = CWmNewStatusNotify
		}
		notify(connId, StrFromJid(user), aliasId, BoolToInt(isOnline), timeSeen)
	}
}

func (handler *WmEventHandler) HandleChatPresence(chatPresence *events.ChatPresence) {
	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &chatPresence.MessageSource.Chat, &chatPresence.MessageSource.Sender)
	userId := GetUserId(client, &chatPresence.MessageSource.Chat, &chatPresence.MessageSource.Sender)
	isTyping := (chatPresence.State == types.ChatPresenceComposing)
	LOG_TRACE(fmt.Sprintf("Call CWmNewTypingNotify"))
	CWmNewTypingNotify(connId, chatId, userId, BoolToInt(isTyping))
}

func (handler *WmEventHandler) HandleHistorySync(historySync *events.HistorySync) {
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil || client.Store.ID == nil {
		LOG_WARNING("client or Store.ID is nil")
		return
	}
	selfJid := *client.Store.ID
	onDemand := historySync.Data.GetSyncType() == waHistorySync.HistorySync_ON_DEMAND
	if onDemand {
		// A private handler copy carries import context through each renderer;
		// concurrent live messages keep their own normal notification semantics.
		importer := *handler
		importer.importedHistory = true
		handler = &importer
		messages, receipts, votes := suppliedHistoryCounts(historySync.Data)
		// Aggregate diagnostics distinguish an actual phone response from a peer
		// request acknowledgement without logging chat IDs, names or message text.
		LOG_INFO(fmt.Sprintf("Phone history received: %d messages, %d supplied receipt records, %d supplied poll updates", messages, receipts, votes))
	}

	LOG_TRACE(fmt.Sprintf("HandleHistorySync SyncType %s Progress %d",
		historySync.Data.GetSyncType().String(), historySync.Data.GetProgress()))

	if !onDemand && historySync.Data.GetProgress() < 98 {
		LOG_TRACE("Set Syncing")
		CWmSetStatus(handler.connId, FlagSyncing)
	}

	conversations := historySync.Data.GetConversations()
	for _, conversation := range conversations {
		LOG_TRACE(fmt.Sprintf("HandleHistorySync Conversation %#v", conversation))

		chatJid, _ := types.ParseJID(conversation.GetID())

		isUnread := 0
		lastMessageTime := 0

		isSyncRead := !onDemand && conversation.GetUnreadCount() == 0
		hasMessages := false
		syncMessages := conversation.GetMessages()
		for _, syncMessage := range syncMessages {
			webMessageInfo := syncMessage.Message
			messageInfo := ParseWebMessageInfo(selfJid, chatJid, webMessageInfo)
			handler.RecoverHistoricalReceipts(chatJid, webMessageInfo)
			message := webMessageInfo.GetMessage()

			if (messageInfo == nil) || (message == nil) {
				continue
			}

			handler.HandleMessage(*messageInfo, message, isSyncRead)
			handler.RecoverHistoricalPollVotes(*messageInfo, webMessageInfo)
			hasMessages = true

			messageTime := int(messageInfo.Timestamp.Unix())
			if messageTime > lastMessageTime {
				lastMessageTime = messageTime
			}
		}

		chatId := GetChatId(client, &chatJid, nil)
		if hasMessages && !onDemand {
			isMuted := false
			isPinned := false
			isArchived := conversation.GetArchived()
			ctx := context.TODO()
			settings, setErr := client.Store.ChatSettings.GetChatSettings(ctx, chatJid)
			if setErr != nil {
				LOG_WARNING(fmt.Sprintf("Get chat settings failed %#v", setErr))
			}
			// App state stores settings under LID JID, try that if phone JID lookup missed
			if !settings.Found && chatJid.Server == types.DefaultUserServer {
				if lidJid, err := client.Store.LIDs.GetLIDForPN(ctx, chatJid); err == nil && !lidJid.IsEmpty() {
					settings, setErr = client.Store.ChatSettings.GetChatSettings(ctx, lidJid)
					if setErr != nil {
						LOG_WARNING(fmt.Sprintf("Get chat settings by LID failed %#v", setErr))
					}
				}
			}
			if settings.Found {
				isMuted = settings.MutedUntil == store.MutedForever || settings.MutedUntil.After(time.Now())
				handler.refreshChatMute(client, chatJid)
				isPinned = settings.Pinned
				isArchived = isArchived || settings.Archived
			} else {
				LOG_DEBUG(fmt.Sprintf("Chat settings not found %s", chatId))
			}

			LOG_TRACE(fmt.Sprintf("Call CWmNewChatsNotify %s muted=%t pinned=%t archived=%t",
				chatId, isMuted, isPinned, isArchived))
			CWmNewChatsNotify(handler.connId, chatId, isUnread, BoolToInt(isMuted), BoolToInt(isPinned), BoolToInt(isArchived), lastMessageTime)
		} else {
			LOG_TRACE(fmt.Sprintf("Skip CWmNewChatsNotify %s %d", chatId, len(syncMessages)))
		}

	}

	if !onDemand && historySync.Data.GetProgress() == 100 {
		LOG_TRACE("Clear Syncing")
		CWmClearStatus(handler.connId, FlagSyncing)
	}
}

func (handler *WmEventHandler) PublishGroupName(group *types.GroupInfo) {
	if group == nil || group.JID.IsEmpty() || group.JID.Server != types.GroupServer {
		return
	}
	groupID := StrFromJid(group.JID)
	name := SanitizeName(GetGroupDisplayName(handler.connId, group))
	// Partial metadata must not replace a name already learned from the service.
	if group.Name == "" {
		knownName := GetContactName(handler.connId, groupID)
		if knownName != "" && knownName != groupID && knownName != "Unnamed Group" {
			name = knownName
		}
	}
	AddContactName(handler.connId, groupID, name)
	notify := handler.notifyContact
	if notify == nil {
		notify = CWmNewContactsNotify
	}
	notify(handler.connId, groupID, name, "", 0, 0, NotifyDirect)
}

func (handler *WmEventHandler) HandleGroupInfo(groupInfo *events.GroupInfo) {
	if groupInfo == nil || groupInfo.JID.IsEmpty() || groupInfo.JID.Server != types.GroupServer {
		return
	}
	if groupInfo.Name != nil {
		handler.PublishGroupName(&types.GroupInfo{JID: groupInfo.JID, GroupName: *groupInfo.Name})
	}
	connId := handler.connId
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &groupInfo.JID, nil)
	userId := GetUserId(client, &groupInfo.JID, groupInfo.Sender)

	senderJidStr := ""
	if userId != chatId {
		senderJidStr = userId
	}

	// text
	text := ""
	if groupInfo.Name != nil {
		// Group name change
		if senderJidStr == "" {
			senderJidStr = chatId
		}

		groupName := *groupInfo.Name
		text = "[Changed group name to " + groupName.Name + "]"
	} else if len(groupInfo.Join) > 0 {
		// Group member joined
		if (len(groupInfo.Join) == 1) && ((senderJidStr == "") || (senderJidStr == GetUserId(client, &groupInfo.JID, &groupInfo.Join[0]))) {
			senderJidStr = GetUserId(client, &groupInfo.JID, &groupInfo.Join[0])
			text = "[Joined]"
		} else {
			if senderJidStr == "" {
				senderJidStr = GetChatId(client, &groupInfo.JID, nil)
			}

			joined := ""
			for _, jid := range groupInfo.Join {
				if joined != "" {
					joined += ", "
				}

				joined += GetContactName(connId, GetUserId(client, nil, &jid))
			}

			text = "[Added " + joined + "]"
		}
	} else if len(groupInfo.Leave) > 0 {
		// Group member left
		if (len(groupInfo.Leave) == 1) && ((senderJidStr == "") || (senderJidStr == GetUserId(client, &groupInfo.JID, &groupInfo.Leave[0]))) {
			senderJidStr = GetUserId(client, &groupInfo.JID, &groupInfo.Leave[0])
			fromMe := IsSelfUser(client, senderJidStr)
			if !fromMe {
				text = "[Left]"
			}
		} else {
			if senderJidStr == "" {
				senderJidStr = GetChatId(client, &groupInfo.JID, nil)
			}

			left := ""
			for _, jid := range groupInfo.Leave {
				if left != "" {
					left += ", "
				}

				left += GetContactName(connId, GetUserId(client, nil, &jid))
			}

			text = "[Removed " + left + "]"
		}
	}

	if text == "" {
		LOG_TRACE(fmt.Sprintf("HandleGroupInfo ignore"))
		return
	} else {
		LOG_TRACE(fmt.Sprintf("HandleGroupInfo notify"))
	}

	// context
	quotedId := ""

	// file id, path and status
	fileId := ""
	filePath := ""
	fileStatus := FileStatusNone

	// general
	timeSent := int(groupInfo.Timestamp.Unix())
	msgId := strconv.Itoa(timeSent) // group info updates do not have msg id
	fromMe := IsSelfUser(client, senderJidStr)
	senderId := senderJidStr
	isSelfChat := IsSelfChat(client, chatId)
	isSyncRead := false
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, groupInfo.Timestamp, GetTimeRead(connId, chatId))
	isEdited := false

	// reset typing if needed
	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: %s", chatId, text))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited))
}

func (handler *WmEventHandler) HandleDeleteChat(deleteChat *events.DeleteChat) {
	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &deleteChat.JID, nil)

	LOG_TRACE(fmt.Sprintf("Call CWmDeleteChatNotify %s", chatId))
	CWmDeleteChatNotify(connId, chatId)
}

func (handler *WmEventHandler) HandleMute(mute *events.Mute) {
	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &mute.JID, nil)
	muteAction := mute.Action
	if muteAction == nil {
		LOG_WARNING(fmt.Sprintf("mute event missing mute action"))
		return
	}

	var until time.Time
	if muteAction.GetMuted() {
		if muteAction.GetMuteEndTimestamp() < 0 {
			until = store.MutedForever
		} else {
			until = time.UnixMilli(muteAction.GetMuteEndTimestamp())
		}
	}
	state := handler.chatMutes()
	state.Lock()
	defer state.Unlock()
	handler.publishMuteLocked(state, client, mute.JID, chatId, until)
}

func (handler *WmEventHandler) HandleArchive(archive *events.Archive) {
	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &archive.JID, nil)
	archiveAction := archive.Action
	if archiveAction == nil {
		LOG_WARNING(fmt.Sprintf("archive event missing archive action"))
		return
	}

	isArchived := archiveAction.GetArchived()

	LOG_TRACE(fmt.Sprintf("Call CWmUpdateArchivedNotify %s %t", chatId, isArchived))
	CWmUpdateArchivedNotify(connId, chatId, BoolToInt(isArchived))
}

func (handler *WmEventHandler) HandlePin(pin *events.Pin) {
	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &pin.JID, nil)
	pinAction := pin.Action
	if pinAction == nil {
		LOG_WARNING(fmt.Sprintf("pin event missing pin action"))
		return
	}

	isPinned := pinAction.GetPinned()
	timePinned := int(pin.Timestamp.Unix())

	LOG_TRACE(fmt.Sprintf("Call CWmUpdatePinNotify %s %s %d", chatId, strconv.FormatBool(isPinned), timePinned))
	CWmUpdatePinNotify(connId, chatId, BoolToInt(isPinned), timePinned)
}

func (handler *WmEventHandler) HandleClientOutdated() {
	connId := handler.connId
	LOG_WARNING(fmt.Sprintf("Client Outdated"))
	SetState(connId, Outdated)
}

func (handler *WmEventHandler) HandleDeleteForMe(deleteForMe *events.DeleteForMe) {
	connId := handler.connId
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	chatId := GetChatId(client, &deleteForMe.ChatJID, nil)
	msgId := deleteForMe.MessageID
	LOG_TRACE(fmt.Sprintf("Call CWmDeleteMessageNotify %s %s", chatId, msgId))
	CWmDeleteMessageNotify(connId, chatId, msgId, BoolToInt(true))
}

func (handler *WmEventHandler) HandleLoggedOut() {
	LOG_INFO("logged out by server, reinit")
	connId := handler.connId

	LOG_TRACE(fmt.Sprintf("Call CWmReinit"))
	CWmReinit(connId)
}

func GetNameFromContactInfo(contactInfo types.ContactInfo) string {
	if len(contactInfo.FullName) > 0 {
		return SanitizeName(contactInfo.FullName)
	}

	if len(contactInfo.FirstName) > 0 {
		return SanitizeName(contactInfo.FirstName)
	}

	if len(contactInfo.PushName) > 0 {
		return SanitizeName(contactInfo.PushName)
	}

	if len(contactInfo.BusinessName) > 0 {
		return SanitizeName(contactInfo.BusinessName)
	}

	return ""
}

func GetGroupDisplayName(connId int, groupInfo *types.GroupInfo) string {
	// Use group name if set
	if len(groupInfo.GroupName.Name) > 0 {
		return groupInfo.GroupName.Name
	}

	// Otherwise build group name from participants
	const maxParticipants = 6
	names := []string{}
	client := GetClient(connId)
	if client == nil {
		return "Unnamed Group"
	}
	for _, participant := range groupInfo.Participants {
		if len(names) >= maxParticipants {
			break
		}

		userId := StrFromJid(participant.JID)
		if IsSelfUser(client, userId) {
			continue
		}

		name := GetContactName(connId, userId)
		if len(name) == 0 {
			name = participant.DisplayName
		}

		names = append(names, name)
	}

	if len(names) == 0 {
		return "Unnamed Group"
	}

	if len(names) == 1 {
		return names[0]
	}

	if len(names) == 2 {
		return names[0] + " & " + names[1]
	}

	return strings.Join(names[:len(names)-1], ", ") + " & " + names[len(names)-1]
}

func PhoneFromUserId(userId string) string {
	phone := ""
	if strings.HasSuffix(userId, "@s.whatsapp.net") {
		phone = strings.Replace(userId, "@s.whatsapp.net", "", 1)
	}

	return phone
}

func (handler *WmEventHandler) HandleSyncContacts() {
	LOG_TRACE(fmt.Sprintf("HandleSyncContacts"))
	GetContacts(handler.connId)
}

func GetContacts(connId int) {
	LOG_TRACE(fmt.Sprintf("GetContacts"))
	CWmSetStatus(connId, FlagFetching)

	var client *whatsmeow.Client = GetClient(connId)
	if client == nil || client.Store.ID == nil {
		LOG_WARNING("client or Store.ID is nil")
		CWmClearStatus(connId, FlagFetching)
		return
	}

	// common
	var notify int = NotifyCache // defer notification until last contact

	// special handling for self (if not in contacts)
	{
		selfId := StrFromJid(*client.Store.ID)
		selfName := client.Store.PushName // used for mentions
		selfPhone := PhoneFromUserId(StrFromJid(*client.Store.ID))
		isSelf := BoolToInt(true) // self
		isAlias := BoolToInt(false)

		LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify %s %s", selfId, selfName))
		CWmNewContactsNotify(connId, selfId, selfName, selfPhone, isSelf, isAlias, notify)
		AddContactName(connId, selfId, selfName)

		selfLid := StrFromJid(client.Store.LID)
		isAlias = BoolToInt(true)
		LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify %s %s", selfLid, selfName))
		CWmNewContactsNotify(connId, selfLid, selfName, selfPhone, isSelf, isAlias, notify)
		AddContactName(connId, selfLid, selfName)
	}

	// contacts
	ctx := context.TODO()
	contacts, contErr := client.Store.Contacts.GetAllContacts(ctx)
	if contErr != nil {
		LOG_WARNING(fmt.Sprintf("get all contacts failed %#v", contErr))
		// A failed lookup is not an empty address book. Keep the last known names.
		CWmClearStatus(connId, FlagFetching)
		return
	} else {
		LOG_TRACE(fmt.Sprintf("contacts %#v", contacts))
		var userIdPhones map[string]string = make(map[string]string)      // phone
		var userIdNames map[string]string = make(map[string]string)       // contacts
		var aliasUserIdNames map[string]string = make(map[string]string)  // public
		var senderUserIdNames map[string]string = make(map[string]string) // public/phone

		// Reconcile persisted mute flags even when no fresh history is downloaded.
		if handler := GetHandler(connId); handler != nil {
			for jid := range contacts {
				handler.refreshChatMute(client, jid)
			}
		}

		// add regular data first (address book names)
		for jid, contactInfo := range contacts {
			if jid.Server != types.HiddenUserServer {
				name := GetNameFromContactInfo(contactInfo)
				userId := StrFromJid(jid)
				phone := PhoneFromUserId(userId)
				if name == "" && phone != "" {
					name = "+" + phone
				}
				name = preferKnownName(connId, userId, name)
				hasName := name != "" && name != "+"+phone
				if len(name) > 0 {
					userIdNames[userId] = name
					userIdPhones[userId] = phone

					// add lid alias if available
					if lid, _ := client.Store.LIDs.GetLIDForPN(ctx, jid); hasName && !lid.IsEmpty() {
						userLid := StrFromJid(lid)
						aliasUserIdNames[userLid] = name
						userIdPhones[userLid] = userIdPhones[userId]
					}
				} else {
					LOG_WARNING(fmt.Sprintf("Skip empty name %s %#v", userId, contactInfo))
				}
			}
		}

		// add lid-based data second (public names)
		for jid, contactInfo := range contacts {
			if jid.Server == types.HiddenUserServer {
				name := GetNameFromContactInfo(contactInfo)
				userId := StrFromJid(jid)
				name = preferKnownName(connId, userId, name)
				// check for phone-number based id
				if pid, _ := client.Store.LIDs.GetPNForLID(ctx, jid); !pid.IsEmpty() {
					// Keep the same name on both addresses so presence stored under the PN
					// can use a name learned from a LID-only contact entry.
					userPid := StrFromJid(pid)
					phone := PhoneFromUserId(userPid)
					if pname := userIdNames[userPid]; pname != "" && pname != "+"+phone {
						name = pname
					} else if name == "" && phone != "" {
						name = "+" + phone
					}
					if name != "" {
						userIdNames[userPid] = name
						userIdPhones[userPid] = phone
						aliasUserIdNames[userId] = name
						userIdPhones[userId] = phone
					}
					continue
				}

				// otherwise, treat it as non-alias, and use lid-based name
				if name != "" {
					userIdNames[userId] = name
					userIdPhones[userId] = ""
				} else {
					LOG_WARNING(fmt.Sprintf("Skip empty name %s %#v", userId, contactInfo))
				}
			}
		}

		// add alias names based on local cache
		senders := GetAllSenders(connId)
		for userId, name := range senders {
			if existing, ok := userIdNames[userId]; ok {
				if existing == "+"+userIdPhones[userId] && name != "" && !strings.Contains(name, "•") && !strings.HasPrefix(name, "+") {
					userIdNames[userId] = name
				}
				RemoveSender(connId, userId)
			} else if _, ok := aliasUserIdNames[userId]; ok {
				RemoveSender(connId, userId)
			} else {
				senderUserIdNames[userId] = name
				userIdPhones[userId] = ""
			}
		}

		// propagate regular names
		for userId, name := range userIdNames {
			isSelf := IsSelfUser(client, userId)
			if !isSelf {
				phone := userIdPhones[userId]
				isAlias := BoolToInt(false)
				LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify regular %s %s", userId, name))
				CWmNewContactsNotify(connId, userId, name, phone, BoolToInt(isSelf), isAlias, notify)
				AddContactName(connId, userId, name)
			}
		}

		// propagate alias names
		for userId, name := range aliasUserIdNames {
			isSelf := IsSelfUser(client, userId)
			if !isSelf {
				phone := userIdPhones[userId]
				isAlias := BoolToInt(true)
				LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify alias %s %s", userId, name))
				CWmNewContactsNotify(connId, userId, name, phone, BoolToInt(isSelf), isAlias, notify)
				AddContactName(connId, userId, name)
			}
		}

		// propagate sender names
		for userId, name := range senderUserIdNames {
			isSelf := IsSelfUser(client, userId)
			if !isSelf {
				phone := userIdPhones[userId]
				isAlias := BoolToInt(true)
				LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify sender %s %s", userId, name))
				CWmNewContactsNotify(connId, userId, name, phone, BoolToInt(isSelf), isAlias, notify)
				AddContactName(connId, userId, name)
			}
		}
	}

	// groups
	groups, groupErr := client.GetJoinedGroups(ctx)
	if groupErr != nil {
		LOG_WARNING(fmt.Sprintf("get joined groups failed %#v", groupErr))
	} else {
		LOG_TRACE(fmt.Sprintf("groups %#v", groups))
		for _, group := range groups {
			if group == nil {
				continue
			}

			groupId := StrFromJid(group.JID)
			groupName := GetGroupDisplayName(connId, group)
			groupPhone := ""
			isSelf := BoolToInt(false)
			isAlias := BoolToInt(false)
			LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify %s %s", groupId, groupName))
			CWmNewContactsNotify(connId, groupId, groupName, groupPhone, isSelf, isAlias, notify)
			AddContactName(connId, groupId, groupName)
			if handler := GetHandler(connId); handler != nil {
				handler.refreshChatMute(client, group.JID)
			}

			if group.GroupEphemeral.IsEphemeral {
				SetExpiration(connId, groupId, group.GroupEphemeral.DisappearingTimer)
			}
		}
	}

	// special handling for official whatsapp account
	{
		whatsappId := "0@s.whatsapp.net"
		whatsappName := "WhatsApp"
		whatsappPhone := ""
		isSelf := BoolToInt(false)
		isAlias := BoolToInt(false)
		LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify %s %s", whatsappId, whatsappName))
		CWmNewContactsNotify(connId, whatsappId, whatsappName, whatsappPhone, isSelf, isAlias, notify)
		AddContactName(connId, whatsappId, whatsappName)
	}

	// special handling for status updates
	{
		statusId := "status@broadcast"
		statusName := "Status Updates"
		statusPhone := ""
		isSelf := BoolToInt(false)
		isAlias := BoolToInt(false)
		notify = NotifySendCached // perform notification upon last contact
		LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify %s %s", statusId, statusName))
		CWmNewContactsNotify(connId, statusId, statusName, statusPhone, isSelf, isAlias, notify)
		AddContactName(connId, statusId, statusName)
	}

	SetNamesSynced(connId, true)
	CWmClearStatus(connId, FlagFetching)
}

func (handler *WmEventHandler) HandleMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	msg = unwrapActionMessage(msg)
	if msg == nil {
		return
	}
	recordStatusMessage(handler.connId, messageInfo, msg)
	if messageInfo.Chat == types.StatusBroadcastJID && msg.GetProtocolMessage() == nil {
		handler.ProcessMessageInfo(messageInfo)
		return // Statuses belong in their expiring browser, not the unread chat list.
	}
	recordActionMessage(handler.connId, messageInfo, msg)
	if text := structuredMessageText(msg); text != "" {
		handler.HandleTextMessage(messageInfo, &waE2E.Message{Conversation: &text}, isSyncRead)
		return
	}
	switch {
	case msg.Conversation != nil || msg.ExtendedTextMessage != nil:
		handler.HandleTextMessage(messageInfo, msg, isSyncRead)

	case msg.ImageMessage != nil:
		handler.HandleImageMessage(messageInfo, msg, isSyncRead)

	case msg.VideoMessage != nil || msg.PtvMessage != nil:
		handler.HandleVideoMessage(messageInfo, msg, isSyncRead)

	case msg.AudioMessage != nil:
		handler.HandleAudioMessage(messageInfo, msg, isSyncRead)

	case msg.DocumentMessage != nil:
		handler.HandleDocumentMessage(messageInfo, msg, isSyncRead)

	case msg.PollCreationMessage != nil || msg.PollCreationMessageV2 != nil || msg.PollCreationMessageV3 != nil:
		handler.HandlePollMessage(messageInfo, msg, isSyncRead)

	case msg.PollUpdateMessage != nil:
		handler.HandlePollUpdate(messageInfo, msg)

	case msg.StickerMessage != nil:
		handler.HandleStickerMessage(messageInfo, msg, isSyncRead)

	case msg.TemplateMessage != nil:
		handler.HandleTemplateMessage(messageInfo, msg, isSyncRead)

	case msg.ReactionMessage != nil:
		handler.HandleReactionMessage(messageInfo, msg, isSyncRead)

	case msg.ProtocolMessage != nil:
		handler.HandleProtocolMessage(messageInfo, msg, isSyncRead)

	case msg.PinInChatMessage != nil:
		handler.HandlePinInChatMessage(messageInfo, msg)

	default:
		handler.HandleUnsupportedMessage(messageInfo, msg, isSyncRead)
	}
}

func formatPollState(state *PollState) string {
	text := "[Poll] " + state.Name
	for _, option := range state.Options {
		count := 0
		wanted := fmt.Sprintf("%x", whatsmeow.HashPollOptions([]string{option})[0])
		for _, hashes := range state.Votes {
			for _, hash := range hashes {
				if hash == wanted {
					count++
				}
			}
		}
		text += "\n• " + option
		if count > 0 {
			text += fmt.Sprintf(" (%d recorded vote", count)
			if count != 1 {
				text += "s"
			}
			text += ")"
		}
	}
	if state.KnownLimit && state.MaxChoices != 1 {
		if state.MaxChoices == 0 {
			text += "\n[Choose multiple]"
		} else {
			text += fmt.Sprintf("\n[Choose up to %d]", state.MaxChoices)
		}
	}
	return text
}

func (handler *WmEventHandler) HandlePollMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	poll := msg.GetPollCreationMessage()
	if poll == nil {
		poll = msg.GetPollCreationMessageV2()
	}
	if poll == nil {
		poll = msg.GetPollCreationMessageV3()
	}
	if poll == nil {
		return
	}
	client := GetClient(handler.connId)
	if client == nil {
		return
	}
	chatID := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	state := &PollState{
		Name: poll.GetName(), SenderID: GetUserId(client, &messageInfo.Chat, &messageInfo.Sender),
		MaxChoices: int(poll.GetSelectableOptionsCount()), KnownLimit: true,
		HiddenVoters: poll.GetHideParticipantName(),
		RawSenderID:  messageInfo.Sender.String(),
		TimeSent:     int(messageInfo.Timestamp.Unix()), FromMe: messageInfo.IsFromMe,
		IsRead: IsRead(isSyncRead, IsSelfChat(client, chatID), messageInfo.IsFromMe,
			messageInfo.Timestamp, GetTimeRead(handler.connId, chatID)),
	}
	for _, option := range poll.GetOptions() {
		if option != nil {
			state.Options = append(state.Options, option.GetOptionName())
		}
	}
	mx.Lock()
	previousPoll := false
	if previous := pollStates[handler.connId][pollStateKey(chatID, messageInfo.ID)]; previous != nil {
		previousPoll = true
		state.Votes = previous.Votes
		state.VoteTimes = previous.VoteTimes
		state.IsRead = previous.IsRead
	}
	if state.Votes == nil {
		state.Votes = make(map[string][]string)
	}
	normalizeRecordedPollVoters(state, func(raw string) string { return canonicalPollVoterID(client, raw) })
	stateKey := pollStateKey(chatID, messageInfo.ID)
	pollStates[handler.connId][stateKey] = state
	savePollCache(handler.connId)
	mx.Unlock()
	replayPendingPollVotes(handler.connId, client, stateKey)
	mx.Lock()
	state = pollStates[handler.connId][stateKey]
	if state == nil {
		mx.Unlock()
		return
	}
	text := formatPollState(state)
	mx.Unlock()
	if previousPoll {
		messageInfo.Edit = types.EditAttributeMessageEdit // Keep the original cached read state during replay.
	}
	handler.HandleTextMessage(messageInfo, &waE2E.Message{ExtendedTextMessage: &waE2E.ExtendedTextMessage{
		Text: &text, ContextInfo: poll.GetContextInfo(),
	}}, isSyncRead)
}

func (handler *WmEventHandler) HandlePollUpdate(messageInfo types.MessageInfo, msg *waE2E.Message) {
	client := GetClient(handler.connId)
	if client == nil {
		return
	}
	key := msg.GetPollUpdateMessage().GetPollCreationMessageKey()
	if key == nil || key.GetID() == "" {
		return
	}
	chatID := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	stateKey := pollStateKey(chatID, key.GetID())
	event := &events.Message{Info: messageInfo, Message: msg}
	mx.Lock()
	if pollStates[handler.connId][stateKey] == nil {
		queuePendingPollVote(handler.connId, stateKey, event, nil)
		savePollCache(handler.connId)
		mx.Unlock()
		return
	}
	mx.Unlock()
	vote, err := client.DecryptPollVote(context.Background(), event)
	mx.Lock()
	state := pollStates[handler.connId][stateKey]
	if state == nil {
		queuePendingPollVote(handler.connId, stateKey, event, vote)
		savePollCache(handler.connId)
		mx.Unlock()
		return
	}
	if err != nil {
		queuePendingPollVote(handler.connId, stateKey, event, nil)
		savePollCache(handler.connId)
		mx.Unlock()
		LOG_WARNING(fmt.Sprintf("decrypt poll vote failed: %v", err))
		return
	}
	text := ""
	senderID := ""
	fromMe := false
	timeSent := 0
	isRead := false
	if state != nil {
		changed := normalizeRecordedPollVoters(state, func(raw string) string { return canonicalPollVoterID(client, raw) })
		if recordPollUpdate(state, client, pendingPollVote{stateKey, event, vote}) {
			changed = true
		}
		if changed {
			savePollCache(handler.connId)
			text = formatPollState(state)
			senderID, fromMe, timeSent, isRead = state.SenderID, state.FromMe, state.TimeSent, state.IsRead
		}
	}
	mx.Unlock()
	if text == "" {
		return
	}
	handler.NotifyNewMessage(handler.connId, chatID, key.GetID(), senderID, text,
		BoolToInt(fromMe), "", "", "", FileStatusNone, timeSent, BoolToInt(isRead), BoolToInt(true))
}

func (handler *WmEventHandler) HandlePinInChatMessage(messageInfo types.MessageInfo, msg *waE2E.Message) {
	LOG_TRACE(fmt.Sprintf("PinInChatMessage"))

	connId := handler.connId
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	pin := msg.GetPinInChatMessage()
	if pin == nil {
		LOG_WARNING("get pin in chat message failed")
		return
	}

	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := pin.GetKey().GetID()
	isPinned := (pin.GetType() == waE2E.PinInChatMessage_PIN_FOR_ALL)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessageIsPinnedNotify %s %s %t", chatId, msgId, isPinned))
	CWmNewMessageIsPinnedNotify(connId, chatId, msgId, BoolToInt(isPinned))
}

func (handler *WmEventHandler) ProcessContextInfo(contextInfo *waE2E.ContextInfo, quotedId *string, text *string) {
	if contextInfo != nil {
		if quotedId != nil {
			*quotedId = contextInfo.GetStanzaID()
		}

		if (contextInfo.MentionedJID != nil) && (text != nil) {
			connId := handler.connId
			for _, mentionedStr := range contextInfo.MentionedJID {
				mentionedStrParts := strings.SplitN(mentionedStr, "@", 2)
				mentionedJid, _ := types.ParseJID(mentionedStr)      // ex: 121874109111111@lid
				mentionedId := StrFromJid(mentionedJid)              // ex: 121874109111111@lid (skip phone mapping, whatsapp mentions only in groups)
				mentionedName := GetContactName(connId, mentionedId) // ex: Michael Scott
				mentionedOrigText := "@" + mentionedStrParts[0]      // ex: @121874109111111
				mentionedQuoted := CWmAppConfigGetNum("mentions_quoted") != 0
				mentionedHasSpace := strings.Contains(mentionedName, " ")
				var mentionedNewText string
				if mentionedQuoted && mentionedHasSpace {
					mentionedNewText = "@[" + mentionedName + "]" // ex: @[Michael Scott]
				} else {
					mentionedNewText = "@" + mentionedName // ex: @Michael Scott
				}
				LOG_TRACE(fmt.Sprintf("mention jid %s id %s name %s", StrFromJid(mentionedJid), mentionedId, mentionedName)) // @todo: remove
				*text = strings.ReplaceAll(*text, mentionedOrigText, mentionedNewText)
			}
		}
	}
}

func (handler *WmEventHandler) ProcessMessageInfo(messageInfo types.MessageInfo) {
	connId := handler.connId
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		return
	}
	userId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	pushName := SanitizeName(messageInfo.PushName)
	if strings.Contains(pushName, "•") {
		pushName = ""
	}
	if pushName != "" &&
		(!HasContact(connId, userId) || strings.HasPrefix(GetContactName(connId, userId), "+")) {
		AddSender(connId, userId, pushName)
		if GetNamesSynced(connId) {
			CWmNewContactsNotify(connId, userId, pushName, "", BoolToInt(false), BoolToInt(true), NotifyDirect)
			AddContactName(connId, userId, pushName)
		}
		return
	}
	if messageInfo.Sender.Server != types.HiddenUserServer {
		return
	}

	if HasSender(connId, userId) ||
		(HasContact(connId, userId) && !strings.HasPrefix(GetContactName(connId, userId), "+")) {
		return
	}

	// check for phone-number based id
	ctx := context.TODO()
	if pid, _ := client.Store.LIDs.GetPNForLID(ctx, messageInfo.Sender); !pid.IsEmpty() {
		userPid := StrFromJid(pid)
		name := SanitizeName(messageInfo.PushName)
		if strings.Contains(name, "•") {
			name = ""
		}
		if name == "" {
			if HasContact(connId, userId) {
				return
			}
			name = "+" + PhoneFromUserId(userPid)
		}
		LOG_TRACE(fmt.Sprintf("add sender %s %s", userId, name))
		AddSender(connId, userId, name)

		if GetNamesSynced(connId) {
			phone := ""
			isSelf := BoolToInt(false)
			isAlias := BoolToInt(true)
			var notify int = NotifyDirect // notify without cache
			LOG_TRACE(fmt.Sprintf("Call CWmNewContactsNotify sender %s %s", userId, name))
			CWmNewContactsNotify(connId, userId, name, phone, isSelf, isAlias, notify)
			AddContactName(connId, userId, name)
		}
	}
}

func (handler *WmEventHandler) HandleTextMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("TextMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}
	text := ""

	// text
	quotedId := ""
	if msg.GetExtendedTextMessage() == nil {
		text = msg.GetConversation()
	} else {
		text = msg.GetExtendedTextMessage().GetText()
		ci := msg.GetExtendedTextMessage().GetContextInfo()
		handler.ProcessContextInfo(ci, &quotedId, &text)
	}

	// file id, path and status
	fileId := ""
	filePath := ""
	fileStatus := FileStatusNone

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))
	isEdited := (messageInfo.Edit == "1")

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: %s", chatId, text))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited), replyQuoteText(msg))
}

func (handler *WmEventHandler) HandleImageMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("ImageMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get image part
	img := msg.GetImageMessage()
	if img == nil {
		LOG_WARNING(fmt.Sprintf("get image message failed"))
		return
	}

	// get extension
	ext := ExtensionByType(img.GetMimetype(), ".jpg")

	// text
	text := viewOnceLabel(img.GetCaption(), img.GetViewOnce())
	isEdited := (messageInfo.Edit == "1")

	// context
	quotedId := ""
	ci := img.GetContextInfo()
	handler.ProcessContextInfo(ci, &quotedId, &text)

	// file path, id and status
	filePath := ""
	fileId := ""
	fileStatus := FileStatusNotDownloaded
	if !isEdited {
		var tmpPath string = GetPath(connId) + "/tmp"
		filePath = fmt.Sprintf("%s/%s%s", tmpPath, messageInfo.ID, ext)
		fileId = DownloadableMessageToFileId(client, img, filePath)
	}

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: image", chatId))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited), replyQuoteText(msg))
}

func (handler *WmEventHandler) HandleVideoMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("VideoMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get video part
	vid := msg.GetVideoMessage()
	if vid == nil {
		vid = msg.GetPtvMessage()
	}
	if vid == nil {
		LOG_WARNING(fmt.Sprintf("get video message failed"))
		return
	}

	// get extension
	ext := ExtensionByType(vid.GetMimetype(), ".mp4")

	// text
	text := vid.GetCaption()
	if text == "" {
		if msg.GetPtvMessage() != nil {
			text = "[Video note]"
		} else {
			text = "[Video]"
		}
	}
	text = viewOnceLabel(text, vid.GetViewOnce())
	isEdited := (messageInfo.Edit == "1")

	// context
	quotedId := ""
	ci := vid.GetContextInfo()
	handler.ProcessContextInfo(ci, &quotedId, &text)

	// file path, id and status
	filePath := ""
	fileId := ""
	fileStatus := FileStatusNotDownloaded
	if !isEdited {
		var tmpPath string = GetPath(connId) + "/tmp"
		filePath = fmt.Sprintf("%s/%s%s", tmpPath, messageInfo.ID, ext)
		fileId = DownloadableMessageToFileId(client, vid, filePath)
	}

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: video", chatId))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited), replyQuoteText(msg))
}

func (handler *WmEventHandler) HandleAudioMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("AudioMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get audio part
	aud := msg.GetAudioMessage()
	if aud == nil {
		LOG_WARNING(fmt.Sprintf("get audio message failed"))
		return
	}

	// get extension
	ext := ExtensionByType(aud.GetMimetype(), ".ogg")

	// text
	text := "[Audio]"
	if aud.GetPTT() {
		text = "[Voice note]"
	}
	text = viewOnceLabel(text, aud.GetViewOnce())

	// context
	quotedId := ""
	ci := aud.GetContextInfo()
	handler.ProcessContextInfo(ci, &quotedId, &text)

	// file id, path and status
	var tmpPath string = GetPath(connId) + "/tmp"
	filePath := fmt.Sprintf("%s/%s%s", tmpPath, messageInfo.ID, ext)
	fileId := DownloadableMessageToFileId(client, aud, filePath)
	fileStatus := FileStatusNotDownloaded

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))
	isEdited := (messageInfo.Edit == "1")

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: audio", chatId))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited), replyQuoteText(msg))
}

func (handler *WmEventHandler) HandleDocumentMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("DocumentMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get doc part
	doc := msg.GetDocumentMessage()
	if doc == nil {
		LOG_WARNING(fmt.Sprintf("get document message failed"))
		return
	}

	// text
	text := doc.GetCaption()
	if text == "" {
		text = "[File]"
		if doc.GetFileName() != "" {
			text += " " + doc.GetFileName()
		}
	}
	isEdited := (messageInfo.Edit == "1")

	// context
	quotedId := ""
	ci := doc.GetContextInfo()
	handler.ProcessContextInfo(ci, &quotedId, &text)

	// file path, id and status
	filePath := ""
	fileId := ""
	fileStatus := FileStatusNotDownloaded
	if !isEdited {
		var tmpPath string = GetPath(connId) + "/tmp"
		filePath = fmt.Sprintf("%s/%s-%s", tmpPath, messageInfo.ID, doc.GetFileName())
		fileId = DownloadableMessageToFileId(client, doc, filePath)
	}

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: document", chatId))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited), replyQuoteText(msg))
}

func (handler *WmEventHandler) HandleStickerMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("StickerMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get sticker part
	sticker := msg.GetStickerMessage()
	if sticker == nil {
		LOG_WARNING(fmt.Sprintf("get sticker message failed"))
		return
	}

	// get extension
	ext := ExtensionByType(sticker.GetMimetype(), ".webp")

	// text
	text := ""

	// context
	quotedId := ""
	ci := sticker.GetContextInfo()
	handler.ProcessContextInfo(ci, &quotedId, &text)

	// file id, path and status
	var tmpPath string = GetPath(connId) + "/tmp"
	filePath := fmt.Sprintf("%s/%s%s", tmpPath, messageInfo.ID, ext)
	fileId := DownloadableMessageToFileId(client, sticker, filePath)
	fileStatus := FileStatusNotDownloaded

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))
	isEdited := (messageInfo.Edit == "1")

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: sticker", chatId))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited), replyQuoteText(msg))
}

func (handler *WmEventHandler) HandleTemplateMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("TemplateMessage"))

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get template part
	tpl := msg.GetTemplateMessage()
	if tpl == nil {
		LOG_WARNING(fmt.Sprintf("get template message failed"))
		return
	}

	// handle hydrated template
	hydtpl := tpl.GetHydratedTemplate()
	if hydtpl == nil {
		LOG_TRACE(fmt.Sprintf("unhandled template type"))
		return
	}

	// text slice
	var texts []string

	// title
	switch hydtitle := hydtpl.GetTitle().(type) {
	case *waE2E.TemplateMessage_HydratedFourRowTemplate_DocumentMessage:
		texts = append(texts, "[Document]")
	case *waE2E.TemplateMessage_HydratedFourRowTemplate_ImageMessage:
		texts = append(texts, "[Image]")
	case *waE2E.TemplateMessage_HydratedFourRowTemplate_VideoMessage:
		texts = append(texts, "[Video]")
	case *waE2E.TemplateMessage_HydratedFourRowTemplate_LocationMessage:
		texts = append(texts, "[Location]")
	case *waE2E.TemplateMessage_HydratedFourRowTemplate_HydratedTitleText:
		if hydtitle.HydratedTitleText != "" {
			texts = append(texts, hydtitle.HydratedTitleText)
		}
	}

	// content
	content := hydtpl.GetHydratedContentText()
	if content != "" {
		texts = append(texts, content)
	}

	// buttons
	buttons := hydtpl.GetHydratedButtons()
	for _, button := range buttons {
		switch hydbutton := button.GetHydratedButton().(type) {
		case *waE2E.HydratedTemplateButton_QuickReplyButton:
			texts = append(texts, fmt.Sprintf("%s", hydbutton.QuickReplyButton.GetDisplayText()))
		case *waE2E.HydratedTemplateButton_CallButton:
			texts = append(texts, fmt.Sprintf("%s: %s", hydbutton.CallButton.GetDisplayText(), hydbutton.CallButton.GetPhoneNumber()))
		}
	}

	// footer
	footer := hydtpl.GetHydratedFooterText()
	if footer != "" {
		texts = append(texts, footer)
	}

	// text
	text := strings.Join(texts, "\n")

	// context
	quotedId := ""
	ci := tpl.GetContextInfo()
	handler.ProcessContextInfo(ci, &quotedId, &text)

	// file id, path and status
	fileId := ""
	filePath := ""
	fileStatus := FileStatusNone

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))
	isEdited := (messageInfo.Edit == "1")

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: template", chatId))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited))
}

func (handler *WmEventHandler) HandleReactionMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("ReactionMessage"))

	connId := handler.connId
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// get reaction part
	reaction := msg.GetReactionMessage()
	if reaction == nil {
		LOG_WARNING(fmt.Sprintf("get reaction message failed"))
		return
	}

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	text := reaction.GetText()
	msgId := reaction.GetKey().GetID()

	CWmNewMessageReactionNotify(connId, chatId, msgId, senderId, text, BoolToInt(fromMe))

	// @todo: add auto-marking reactions of read, investigate why below does not work
	//reMsgId := messageInfo.ID
	//WmMarkMessageRead(connId, chatId, senderId, reMsgId)
}

func (handler *WmEventHandler) HandleProtocolMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	LOG_TRACE(fmt.Sprintf("ProtocolMessage"))

	// get protocol part
	protocol := msg.GetProtocolMessage()
	if protocol == nil {
		LOG_WARNING(fmt.Sprintf("get protocol message failed"))
		return
	}

	if protocol.GetType() == waE2E.ProtocolMessage_MESSAGE_EDIT {
		// handle message edit
		editedMsg := protocol.GetEditedMessage()
		if editedMsg != nil && protocol.GetKey().GetID() != "" {
			newMessageInfo := messageInfo
			newMessageInfo.ID = protocol.GetKey().GetID()
			newMessageInfo.Edit = types.EditAttributeMessageEdit
			handler.HandleMessage(newMessageInfo, editedMsg, isSyncRead)
		} else {
			LOG_WARNING(fmt.Sprintf("get edited message failed"))
		}
	} else if protocol.GetType() == waE2E.ProtocolMessage_REVOKE {
		// handle message revoke
		connId := handler.connId
		var client *whatsmeow.Client = GetClient(connId)
		if client == nil {
			LOG_WARNING("client is nil")
			return
		}
		chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
		msgId := protocol.GetKey().GetID()
		LOG_TRACE(fmt.Sprintf("Call CWmDeleteMessageNotify %s %s", chatId, msgId))
		CWmDeleteMessageNotify(connId, chatId, msgId, BoolToInt(messageInfo.IsFromMe))
	} else {
		LOG_TRACE(fmt.Sprintf("ProtocolMessage %#v ignore", protocol.GetType()))
	}
}

func (handler *WmEventHandler) HandleUnsupportedMessage(messageInfo types.MessageInfo, msg *waE2E.Message, isSyncRead bool) {
	// list from type Message struct in def.pb.go
	msgType := "Unknown"
	msgNotify := false
	switch {
	case msg.ImageMessage != nil:
		msgType = "ImageMessage"

	case msg.ExtendedTextMessage != nil:
		msgType = "ExtendedTextMessage"

	case msg.DocumentMessage != nil:
		msgType = "DocumentMessage"

	case msg.AudioMessage != nil:
		msgType = "AudioMessage"

	case msg.VideoMessage != nil:
		msgType = "VideoMessage"

	case msg.StickerMessage != nil:
		msgType = "StickerMessage"

	case msg.SenderKeyDistributionMessage != nil:
		msgType = "SenderKeyDistributionMessage"

	case msg.ContactMessage != nil:
		msgType = "Contact"
		msgNotify = true

	case msg.LocationMessage != nil:
		msgType = "Location"
		msgNotify = true

	case msg.Call != nil:
		msgType = "Call"
		msgNotify = true

	case msg.Chat != nil:
		msgType = "Chat"

	case msg.ContactsArrayMessage != nil:
		msgType = "ContactsArrayMessage"

	case msg.HighlyStructuredMessage != nil:
		msgType = "HighlyStructuredMessage"

	case msg.FastRatchetKeySenderKeyDistributionMessage != nil:
		msgType = "FastRatchetKeySenderKeyDistributionMessage"

	case msg.SendPaymentMessage != nil:
		msgType = "SendPaymentMessage"

	case msg.LiveLocationMessage != nil:
		msgType = "LiveLocation"
		msgNotify = true

	case msg.RequestPaymentMessage != nil:
		msgType = "RequestPaymentMessage"

	case msg.DeclinePaymentRequestMessage != nil:
		msgType = "DeclinePaymentRequestMessage"

	case msg.CancelPaymentRequestMessage != nil:
		msgType = "CancelPaymentRequestMessage"

	case msg.GroupInviteMessage != nil:
		msgType = "GroupInviteMessage"

	case msg.TemplateButtonReplyMessage != nil:
		msgType = "TemplateButtonReplyMessage"

	case msg.ProductMessage != nil:
		msgType = "ProductMessage"

	case msg.DeviceSentMessage != nil:
		msgType = "DeviceSentMessage"

	case msg.MessageContextInfo != nil:
		msgType = "MessageContextInfo"

	case msg.ListMessage != nil:
		msgType = "ListMessage"

	case msg.ViewOnceMessage != nil:
		msgType = "ViewOnceMessage"

	case msg.OrderMessage != nil:
		msgType = "OrderMessage"

	case msg.ListResponseMessage != nil:
		msgType = "ListResponseMessage"

	case msg.EphemeralMessage != nil:
		msgType = "EphemeralMessage"

	case msg.InvoiceMessage != nil:
		msgType = "InvoiceMessage"

	case msg.ButtonsMessage != nil:
		msgType = "ButtonsMessage"

	case msg.ButtonsResponseMessage != nil:
		msgType = "ButtonsResponseMessage"

	case msg.PaymentInviteMessage != nil:
		msgType = "PaymentInviteMessage"

	case msg.InteractiveMessage != nil:
		msgType = "InteractiveMessage"

	case msg.ReactionMessage != nil:
		msgType = "ReactionMessage"

	case msg.StickerSyncRmrMessage != nil:
		msgType = "StickerSyncRmrMessage"

	case msg.InteractiveResponseMessage != nil:
		msgType = "InteractiveResponseMessage"

	case msg.PollCreationMessage != nil:
		msgType = "PollCreationMessage"

	case msg.PollUpdateMessage != nil:
		msgType = "PollUpdateMessage"

	case msg.KeepInChatMessage != nil:
		msgType = "KeepInChatMessage"

	case msg.DocumentWithCaptionMessage != nil:
		msgType = "DocumentWithCaptionMessage"

	case msg.RequestPhoneNumberMessage != nil:
		msgType = "RequestPhoneNumberMessage"

	case msg.ViewOnceMessageV2 != nil:
		msgType = "ViewOnceMessageV2"

	case msg.EncReactionMessage != nil:
		msgType = "EncReactionMessage"

	case msg.EditedMessage != nil:
		msgType = "EditedMessage"

	case msg.ViewOnceMessageV2Extension != nil:
		msgType = "ViewOnceMessageV2Extension"

	case msg.PollCreationMessageV2 != nil:
		msgType = "PollCreationMessageV2"

	case msg.ScheduledCallCreationMessage != nil:
		msgType = "ScheduledCallCreationMessage"

	case msg.GroupMentionedMessage != nil:
		msgType = "GroupMentionedMessage"

	case msg.PollCreationMessageV3 != nil:
		msgType = "PollCreationMessageV3"

	case msg.ScheduledCallEditMessage != nil:
		msgType = "ScheduledCallEditMessage"

	case msg.PtvMessage != nil:
		msgType = "PtvMessage"
	}

	if !msgNotify {
		LOG_TRACE(fmt.Sprintf("%s ignore", msgType))
		return
	} else {
		LOG_TRACE(fmt.Sprintf("%s notify", msgType))
	}

	connId := handler.connId
	var client *whatsmeow.Client = GetClient(handler.connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return
	}

	// text
	text := "[" + msgType + "]"

	// context
	quotedId := ""

	// file id, path and status
	fileId := ""
	filePath := ""
	fileStatus := FileStatusNone

	// general
	chatId := GetChatId(client, &messageInfo.Chat, &messageInfo.Sender)
	msgId := messageInfo.ID
	fromMe := messageInfo.IsFromMe
	senderId := GetUserId(client, &messageInfo.Chat, &messageInfo.Sender)
	isSelfChat := IsSelfChat(client, chatId)
	timeSent := int(messageInfo.Timestamp.Unix())
	isRead := IsRead(isSyncRead, isSelfChat, fromMe, messageInfo.Timestamp, GetTimeRead(connId, chatId))
	isEdited := (messageInfo.Edit == "1")

	ResetTypingStatus(connId, chatId, senderId, fromMe, isSyncRead)
	handler.ProcessMessageInfo(messageInfo)

	LOG_TRACE(fmt.Sprintf("Call CWmNewMessagesNotify %s: %s", chatId, text))
	handler.NotifyNewMessage(connId, chatId, msgId, senderId, text, BoolToInt(fromMe), quotedId, fileId, filePath, fileStatus, timeSent,
		BoolToInt(isRead), BoolToInt(isEdited))
}

func ResetTypingStatus(connId int, chatId string, userId string, fromMe bool, isSyncRead bool) {

	// ignore new messages from self and during initial sync
	if fromMe || isSyncRead {
		return
	}

	LOG_TRACE("reset typing status " + strconv.Itoa(connId) + ", " + chatId + ", " + userId)

	// update
	isTyping := false

	LOG_TRACE(fmt.Sprintf("Call CWmNewTypingNotify %t %s %s", isTyping, chatId, userId))
	CWmNewTypingNotify(connId, chatId, userId, BoolToInt(isTyping))
}

func WmInit(path string, proxy string, sendType int) int {

	LOG_DEBUG("init " + filepath.Base(path))

	// create tmp dir
	var tmpPath string = path + "/tmp"
	tmpErr := os.MkdirAll(tmpPath, os.ModePerm)
	if tmpErr != nil {
		LOG_WARNING(fmt.Sprintf("mkdir error %#v", tmpErr))
		return -1
	}

	var ncLogger logger.Loggable = &ncSignalLogger{}
	logger.Setup(&ncLogger)

	ctx := context.TODO()
	dbLog := NcLogger()
	sessionPath := path + "/session.db"
	sqlAddress := fmt.Sprintf("file:%s?_foreign_keys=on", sessionPath)
	container, sqlErr := sqlstore.New(ctx, "sqlite3", sqlAddress, dbLog)
	if sqlErr != nil {
		LOG_WARNING(fmt.Sprintf("sqlite error %#v", sqlErr))
		return -1
	}

	deviceStore, devErr := container.GetFirstDevice(ctx)
	if devErr != nil {
		LOG_WARNING(fmt.Sprintf("dev store error %#v", devErr))
		return -1
	}

	store.DeviceProps.RequireFullSync = proto.Bool(true)
	store.DeviceProps.HistorySyncConfig = &waCompanionReg.DeviceProps_HistorySyncConfig{
		FullSyncDaysLimit:   proto.Uint32(3650),
		FullSyncSizeMbLimit: proto.Uint32(102400),
		StorageQuotaMb:      proto.Uint32(102400),
	}

	store.DeviceProps.PlatformType = waCompanionReg.DeviceProps_FIREFOX.Enum()
	store.DeviceProps.Os = proto.String(GetOSName())

	// create new whatsapp connection
	refreshWhatsAppVersionOnce(proxy)
	clientLog := NcLogger()
	client := whatsmeow.NewClient(deviceStore, clientLog)
	if client == nil {
		LOG_WARNING("client error")
		return -1
	}

	// set proxy details
	if len(proxy) > 0 {
		client.SetProxyAddress(proxy)
	}

	// store connection and get id
	var connId int = AddConn(client, path, sendType)

	LOG_DEBUG("connId " + strconv.Itoa(connId))

	return connId
}

// ReadPastedJson reads lines from r until the accumulated content parses as a
// complete JSON value. This allows the user to paste either a single-line or a
// pretty-printed JSON document. It returns an error on EOF or if only blank
// input is provided.
func ReadPastedJson(r io.Reader) ([]byte, error) {
	reader := bufio.NewReader(r)
	var buf strings.Builder
	for {
		line, err := reader.ReadString('\n')
		buf.WriteString(line)
		trimmed := strings.TrimSpace(buf.String())
		if (len(trimmed) > 0) && json.Valid([]byte(trimmed)) {
			return []byte(trimmed), nil
		}
		if err != nil {
			if len(trimmed) == 0 {
				return nil, fmt.Errorf("no passkey response provided")
			}
			return nil, fmt.Errorf("incomplete or invalid passkey response json")
		}
	}
}

// GetPasskeyResponse handles an *events.PairPasskeyRequest by asking the user to
// produce a WebAuthn assertion for the given challenge and reading the resulting
// response json from stdin.
//
// WhatsApp passkey-locked accounts require an assertion signed by the account
// owner's own authenticator, bound to the web.whatsapp.com origin. This cannot
// be produced by nchat itself, so the user must run navigator.credentials.get()
// in a signed-in web.whatsapp.com browser tab and paste the result back here.
// See doc/WMPASSKEY.md for details.
func GetPasskeyResponse(publicKey *types.WebAuthnPublicKey) (*types.WebAuthnResponse, error) {
	pubKeyJson, err := json.Marshal(publicKey)
	if err != nil {
		return nil, fmt.Errorf("failed to marshal passkey request options: %w", err)
	}

	fmt.Printf("\n")
	fmt.Printf("This WhatsApp account requires passkey authentication to link a new device.\n")
	fmt.Printf("nchat cannot access your passkey directly, so please complete these steps:\n")
	fmt.Printf("\n")
	fmt.Printf("1. In a browser, open https://web.whatsapp.com signed in to (or able to\n")
	fmt.Printf("   authenticate with the passkey of) this WhatsApp account.\n")
	fmt.Printf("2. Open the browser developer console (F12 / Cmd-Opt-J) and run:\n")
	fmt.Printf("\n")
	fmt.Printf("   const opts = PublicKeyCredential.parseRequestOptionsFromJSON(%s);\n", string(pubKeyJson))
	fmt.Printf("   const cred = await navigator.credentials.get({ publicKey: opts });\n")
	fmt.Printf("   console.log(JSON.stringify(cred.toJSON()));\n")
	fmt.Printf("\n")
	fmt.Printf("3. Approve the passkey prompt, then copy the single JSON line it prints.\n")
	fmt.Printf("4. Paste that JSON below and press Enter (or press CTRL-C to abort):\n")
	fmt.Printf("\n")

	respJson, err := ReadPastedJson(os.Stdin)
	if err != nil {
		return nil, err
	}

	var resp types.WebAuthnResponse
	if err := json.Unmarshal(respJson, &resp); err != nil {
		return nil, fmt.Errorf("failed to parse pasted passkey response: %w", err)
	}

	return &resp, nil
}

// ConfirmPasskeyHandoff handles an *events.PairPasskeyConfirmation with
// SkipHandoffUX set to false by showing the pairing code and asking the user to
// verify it matches the code shown on their phone before completing pairing.
// When SkipHandoffUX is true the QR channel confirms automatically and this is
// not reached.
func ConfirmPasskeyHandoff(connId int, cli *whatsmeow.Client, confirmation *events.PairPasskeyConfirmation) {
	fmt.Printf("\n")
	fmt.Printf("Verify that your phone shows the following pairing code:\n")
	fmt.Printf("\n")
	fmt.Printf("    %s\n", confirmation.Code)
	fmt.Printf("\n")
	fmt.Printf("Press Enter to confirm the codes match (or press CTRL-C to abort):\n")

	reader := bufio.NewReader(os.Stdin)
	_, _ = reader.ReadString('\n')

	if err := cli.SendPasskeyConfirmation(context.TODO()); err != nil {
		LOG_WARNING(fmt.Sprintf("send passkey confirmation error %#v", err))
		SetState(connId, Disconnected)
	}
}

func WmLogin(connId int) int {

	LOG_DEBUG("login " + strconv.Itoa(connId) + " whatsmeow " + strconv.Itoa(whatsmeowDate))

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get path and conn
	var path string = GetPath(connId)
	var cli *whatsmeow.Client = GetClient(connId)
	if cli == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// authenticate if needed, otherwise just connect
	// Publish durable names before any network work, including failed logins.
	publishCachedContactNames(connId, cli, CWmNewContactsNotify)
	SetState(connId, Connecting)
	var timeoutMs int = 10000 // 10 sec timeout by default (regular connect)

	ch, err := cli.GetQRChannel(context.Background())
	if err != nil {
		if errors.Is(err, whatsmeow.ErrQRStoreContainsID) {
			// This error means that we're already logged in, so ignore it.
		} else {
			LOG_WARNING(fmt.Sprintf("failed to get qr channel %#v", err))
			SetState(connId, Disconnected)
		}
	} else {
		timeoutMs = 60000 // 60 sec timeout during setup / qr code scan
		go func() {
			hasGUI := HasGUI()
			usePairingCode := GetConfigOrEnvFlag("USE_PAIRING_CODE")

			LOG_TRACE(fmt.Sprintf("acquire console"))
			CWmSetProtocolUiControl(connId, 1)

			if usePairingCode {
				fmt.Printf("\n")
				fmt.Printf("Open the WhatsApp notification \"Enter code to link new device\" on your phone,\n")
				fmt.Printf("click \"Confirm\" and enter below pairing code on your phone, or press CTRL-C\n")
				fmt.Printf("to abort.\n")
				fmt.Printf("\n")
			} else {
				fmt.Printf("\n")
				fmt.Printf("Open WhatsApp on your phone, click the menu bar and select \"Linked devices\".\n")
				fmt.Printf("Click on \"Link a device\", unlock the phone and aim its camera at the\n")
				fmt.Printf("Qr code displayed on the computer screen.\n")
				fmt.Printf("\n")
				fmt.Printf("Scan the Qr code to authenticate, or press CTRL-C to abort.\n")
			}

			passkeyRequired := false
			for evt := range ch {
				if evt.Event == whatsmeow.QRChannelEventCode {
					if passkeyRequired {
						// Passkey-locked accounts keep emitting QR codes that can
						// never complete pairing, so ignore them once a passkey
						// response has been requested.
						continue
					}
					if usePairingCode {
						ctx := context.TODO()
						phoneNumber := GetPhoneNumberFromPath(path)
						showPushNotification := true
						pairCode, pairErr := cli.PairPhone(ctx, phoneNumber, showPushNotification, whatsmeow.PairClientFirefox, GetClientDisplayName())
						if pairErr != nil {
							LOG_WARNING(fmt.Sprintf("pair phone error %#v", pairErr))
							SetState(connId, Disconnected)
						} else {
							fmt.Printf("Code: %s\n", pairCode)
							fmt.Printf("\n")
						}
					} else {
						if hasGUI {
							qrPath := path + "/tmp/qr.png"
							qrcode.WriteFile(evt.Code, qrcode.Medium, 512, qrPath)
							ShowImage(qrPath)
						} else {
							qrterminal.GenerateHalfBlock(evt.Code, qrterminal.L, os.Stdout)
						}
					}
				} else if evt.Event == whatsmeow.QRChannelEventPasskeyRequest {
					passkeyRequired = true
					SetPasskeyWait(connId, true)
					resp, respErr := GetPasskeyResponse(evt.PasskeyRequest.PublicKey)
					SetPasskeyWait(connId, false)
					if respErr != nil {
						LOG_WARNING(fmt.Sprintf("get passkey response error %#v", respErr))
						SetState(connId, Disconnected)
					} else if sendErr := cli.SendPasskeyResponse(context.TODO(), resp); sendErr != nil {
						LOG_WARNING(fmt.Sprintf("send passkey response error %#v", sendErr))
						SetState(connId, Disconnected)
					} else {
						fmt.Printf("\n")
						fmt.Printf("Passkey response sent, completing pairing...\n")
					}
				} else if evt.Event == whatsmeow.QRChannelEventPasskeyResponse {
					// Reached only when SkipHandoffUX is false; otherwise the QR
					// channel sends the confirmation automatically.
					ConfirmPasskeyHandoff(connId, cli, evt.PasskeyConfirmation)
				} else if evt == whatsmeow.QRChannelSuccess {
					LOG_DEBUG("qr channel event success")
				} else if evt == whatsmeow.QRChannelClientOutdated {
					LOG_WARNING(fmt.Sprintf("qr channel result %#v", evt.Event))
					SetState(connId, Outdated)
				} else {
					LOG_WARNING(fmt.Sprintf("qr channel result %#v", evt.Event))
					SetState(connId, Disconnected)
				}
			}

			LOG_TRACE(fmt.Sprintf("release console"))
			CWmSetProtocolUiControl(connId, 0)
		}()
	}

	eventHandler := GetHandler(connId)
	cli.AddEventHandler(eventHandler.HandleEvent)
	err = cli.Connect()
	if err != nil {
		LOG_WARNING(fmt.Sprintf("failed to connect %#v", err))
		CWmClearStatus(connId, FlagConnecting)
		return -1
	}

	LOG_DEBUG("connect ok")

	// wait for result (up to timeout, 100 ms at a time)
	LOG_DEBUG("wait start")
	waitedMs := 0
	for GetState(connId) == Connecting {
		if GetPasskeyWait(connId) {
			// Suspend the pairing timeout while awaiting an interactive passkey
			// response, as that involves a manual browser step by the user.
			waitedMs = 0
		} else if waitedMs >= timeoutMs {
			break
		}
		time.Sleep(100 * time.Millisecond)
		waitedMs += 100
	}
	LOG_DEBUG("wait done")

	// delete temporary image file
	_ = os.Remove(path + "/tmp/qr.png")

	// log error on stdout
	if GetState(connId) != Connected {
		LOG_WARNING(fmt.Sprintf("state not connected %#v", GetState(connId)))

		LOG_TRACE(fmt.Sprintf("acquire console"))
		CWmSetProtocolUiControl(connId, 1)

		fmt.Printf("\n")
		if GetState(connId) == Outdated {
			fmt.Printf("ERROR:\n")
			fmt.Printf("WhatsApp client is outdated, please update nchat to a newer version. See:\n")
			fmt.Printf("https://github.com/d99kris/nchat/blob/master/doc/WMOUTDATED.md\n")
		} else {
			fmt.Printf("ERROR:\n")
			fmt.Printf("Please see the log for details.\n")
		}
		fmt.Printf("\n")

		LOG_TRACE(fmt.Sprintf("release console"))
		CWmSetProtocolUiControl(connId, 0)

		CWmClearStatus(connId, FlagConnecting)
		return -1
	}

	LOG_DEBUG("login ok")
	return 0
}

func WmLogout(connId int) int {

	LOG_DEBUG("logout " + strconv.Itoa(connId))

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// disconnect
	client.Disconnect()

	// set state
	SetState(connId, Disconnected)

	LOG_DEBUG("logout ok")

	return 0
}

func WmCleanup(connId int) int {

	LOG_DEBUG("cleanup " + strconv.Itoa(connId))
	RemoveConn(connId)
	return 0
}

func WmGetVersion() int {
	return whatsmeowDate
}

func WmGetMessages(connId int, chatId string, limit int, fromMsgId string, owner int) int {
	// not supported in multi-device
	return -1
}

func WmSendMessage(connId int, chatId string, text string, quotedId string, quotedText string, quotedSender string, filePath string, fileType string, editMsgId string, editMsgSent int, mentionsJson string) int {

	LOG_TRACE("send message " + strconv.Itoa(connId) + ", " + chatId + ", " + text + ", " + quotedId + ", " + filePath + ", " + editMsgId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get conn
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// local vars
	var sendErr error
	var message waE2E.Message
	var sendResponse whatsmeow.SendResponse

	// recipient
	chatJid, jidErr := types.ParseJID(chatId)
	if jidErr != nil {
		LOG_WARNING(fmt.Sprintf("jid err %#v", jidErr))
		return -1
	}
	if chatJid.Server == types.NewsletterServer {
		if err := verifyChannelPosting(context.Background(), chatJid, filePath, client.GetNewsletterInfo); err != nil {
			LOG_WARNING(err.Error())
			return -1
		}
	}

	isSend := false
	isEdited := (len(editMsgId) > 0)

	// quote context
	contextInfo := replyContext(quotedId, quotedText, quotedSender)

	expiration := GetExpiration(connId, chatId)
	if expiration != 0 {
		LOG_TRACE("send expiration " + strconv.FormatUint(uint64(expiration), 10))
		contextInfo.Expiration = &expiration
	}

	// process mentions
	if len(mentionsJson) > 0 {
		var mentions map[string]string
		if jsonErr := json.Unmarshal([]byte(mentionsJson), &mentions); jsonErr == nil {
			var mentionedJids []string
			for name, userId := range mentions {
				// Replace @Name or @[Name] with @<user-local-part> in text
				userJid, parseErr := types.ParseJID(userId)
				if parseErr != nil {
					LOG_WARNING(fmt.Sprintf("mention jid parse err %#v", parseErr))
					continue
				}
				userLocal := userJid.User
				bracketPattern := "@[" + name + "]"
				atPattern := "@" + name
				if strings.Contains(text, bracketPattern) {
					text = strings.Replace(text, bracketPattern, "@"+userLocal, 1)
				} else if strings.Contains(text, atPattern) {
					text = strings.Replace(text, atPattern, "@"+userLocal, 1)
				}
				mentionedJids = append(mentionedJids, userId)
			}
			if len(mentionedJids) > 0 {
				contextInfo.MentionedJID = mentionedJids
			}
		}
	}

	// check message type
	if len(filePath) == 0 {

		// text message
		extendedTextMessage := waE2E.ExtendedTextMessage{
			Text:        &text,
			ContextInfo: &contextInfo,
		}

		message.ExtendedTextMessage = &extendedTextMessage
		isSend = true

	} else {

		var sendType int = GetSendType(connId)
		mimeParts := strings.Split(fileType, "/")
		mimeType := mimeParts[0] // image, text, application, video, etc.
		mimeSubType := ""
		if len(mimeParts) > 1 {
			mimeSubType = mimeParts[1] // webp, mp4, png, etc.
		}

		// sendType == AttachmentSendAsSticker: special handling for sticker/gif formats when no text/quote
		hasQuote := (contextInfo.QuotedMessage != nil)
		hasText := (len(text) > 0)
		isSendAsSpecial := (sendType == AttachmentSendAsSticker) && !hasText && !hasQuote

		if isSendAsSpecial && (mimeSubType == "webp") {

			LOG_TRACE("send sticker " + fileType)
			data, err := os.ReadFile(filePath)
			if err != nil {
				LOG_WARNING(fmt.Sprintf("read file %s err %#v", filePath, err))
				return -1
			}

			uploaded, upErr := client.Upload(context.Background(), data, whatsmeow.MediaImage)
			if upErr != nil {
				LOG_WARNING(fmt.Sprintf("upload error %#v", upErr))
				return -1
			}

			stickerMessage := waE2E.StickerMessage{
				URL:           proto.String(uploaded.URL),
				DirectPath:    proto.String(uploaded.DirectPath),
				MediaKey:      uploaded.MediaKey,
				Mimetype:      proto.String(fileType),
				FileEncSHA256: uploaded.FileEncSHA256,
				FileSHA256:    uploaded.FileSHA256,
				FileLength:    proto.Uint64(uint64(len(data))),
				ContextInfo:   &contextInfo,
			}

			message.StickerMessage = &stickerMessage
			isSend = true

		} else if isSendAsSpecial && (mimeSubType == "mp4" || mimeSubType == "x-m4v") {

			LOG_TRACE("send gif " + fileType)
			data, err := os.ReadFile(filePath)
			if err != nil {
				LOG_WARNING(fmt.Sprintf("read file %s err %#v", filePath, err))
				return -1
			}

			uploaded, upErr := client.Upload(context.Background(), data, whatsmeow.MediaVideo)
			if upErr != nil {
				LOG_WARNING(fmt.Sprintf("upload error %#v", upErr))
				return -1
			}

			videoMessage := waE2E.VideoMessage{
				URL:           proto.String(uploaded.URL),
				DirectPath:    proto.String(uploaded.DirectPath),
				MediaKey:      uploaded.MediaKey,
				Mimetype:      proto.String(fileType),
				FileEncSHA256: uploaded.FileEncSHA256,
				FileSHA256:    uploaded.FileSHA256,
				FileLength:    proto.Uint64(uint64(len(data))),
				GifPlayback:   proto.Bool(true),
				ContextInfo:   &contextInfo,
			}

			message.VideoMessage = &videoMessage
			isSend = true

		} else if (sendType >= AttachmentSendAsType) && (mimeType == "audio") {

			LOG_TRACE("send audio " + fileType)
			data, err := os.ReadFile(filePath)
			if err != nil {
				LOG_WARNING(fmt.Sprintf("read file %s err %#v", filePath, err))
				return -1
			}

			uploaded, upErr := client.Upload(context.Background(), data, whatsmeow.MediaAudio)
			if upErr != nil {
				LOG_WARNING(fmt.Sprintf("upload error %#v", upErr))
				return -1
			}

			audioMime := fileType
			if fileType == "audio/ogg" {
				audioMime = "audio/ogg; codecs=opus"
			}

			audioMessage := waE2E.AudioMessage{
				URL:           proto.String(uploaded.URL),
				DirectPath:    proto.String(uploaded.DirectPath),
				MediaKey:      uploaded.MediaKey,
				Mimetype:      proto.String(audioMime),
				FileEncSHA256: uploaded.FileEncSHA256,
				FileSHA256:    uploaded.FileSHA256,
				FileLength:    proto.Uint64(uint64(len(data))),
				ContextInfo:   &contextInfo,
			}

			message.AudioMessage = &audioMessage
			isSend = true

		} else if (sendType >= AttachmentSendAsType) && (mimeType == "video") {

			videoMessage := waE2E.VideoMessage{}

			if len(editMsgId) > 0 {

				LOG_TRACE("edit video caption " + fileType)
				videoMessage = waE2E.VideoMessage{
					Caption: proto.String(text),
				}
				isEdited = true

			} else {

				LOG_TRACE("send video " + fileType)
				data, err := os.ReadFile(filePath)
				if err != nil {
					LOG_WARNING(fmt.Sprintf("read file %s err %#v", filePath, err))
					return -1
				}

				uploaded, upErr := client.Upload(context.Background(), data, whatsmeow.MediaVideo)
				if upErr != nil {
					LOG_WARNING(fmt.Sprintf("upload error %#v", upErr))
					return -1
				}

				videoMessage = waE2E.VideoMessage{
					Caption:       proto.String(text),
					URL:           proto.String(uploaded.URL),
					DirectPath:    proto.String(uploaded.DirectPath),
					MediaKey:      uploaded.MediaKey,
					Mimetype:      proto.String(fileType),
					FileEncSHA256: uploaded.FileEncSHA256,
					FileSHA256:    uploaded.FileSHA256,
					FileLength:    proto.Uint64(uint64(len(data))),
					ContextInfo:   &contextInfo,
				}
			}

			message.VideoMessage = &videoMessage
			isSend = true

		} else if (sendType >= AttachmentSendAsType) && (mimeType == "image") {

			imageMessage := waE2E.ImageMessage{}

			if len(editMsgId) > 0 {

				LOG_TRACE("edit image caption " + fileType)
				imageMessage = waE2E.ImageMessage{
					Caption: proto.String(text),
				}
				isEdited = true

			} else {

				LOG_TRACE("send image " + fileType)
				data, err := os.ReadFile(filePath)
				if err != nil {
					LOG_WARNING(fmt.Sprintf("read file %s err %#v", filePath, err))
					return -1
				}

				uploaded, upErr := client.Upload(context.Background(), data, whatsmeow.MediaImage)
				if upErr != nil {
					LOG_WARNING(fmt.Sprintf("upload error %#v", upErr))
					return -1
				}

				imageMessage = waE2E.ImageMessage{
					Caption:       proto.String(text),
					URL:           proto.String(uploaded.URL),
					DirectPath:    proto.String(uploaded.DirectPath),
					MediaKey:      uploaded.MediaKey,
					Mimetype:      proto.String(fileType),
					FileEncSHA256: uploaded.FileEncSHA256,
					FileSHA256:    uploaded.FileSHA256,
					FileLength:    proto.Uint64(uint64(len(data))),
					ContextInfo:   &contextInfo,
				}
			}

			message.ImageMessage = &imageMessage
			isSend = true

		} else {

			documentMessage := waE2E.DocumentMessage{}

			if len(editMsgId) > 0 {

				LOG_TRACE("edit document caption " + fileType)
				documentMessage = waE2E.DocumentMessage{
					Caption: proto.String(text),
				}
				isEdited = true

			} else {

				LOG_TRACE("send document " + fileType)
				data, err := os.ReadFile(filePath)
				if err != nil {
					LOG_WARNING(fmt.Sprintf("read file %s err %#v", filePath, err))
					return -1
				}

				uploaded, upErr := client.Upload(context.Background(), data, whatsmeow.MediaDocument)
				if upErr != nil {
					LOG_WARNING(fmt.Sprintf("upload error %#v", upErr))
					return -1
				}

				fileName := filepath.Base(filePath)

				documentMessage = waE2E.DocumentMessage{
					Caption:       proto.String(text),
					URL:           proto.String(uploaded.URL),
					DirectPath:    proto.String(uploaded.DirectPath),
					MediaKey:      uploaded.MediaKey,
					Mimetype:      proto.String(fileType),
					FileEncSHA256: uploaded.FileEncSHA256,
					FileSHA256:    uploaded.FileSHA256,
					FileLength:    proto.Uint64(uint64(len(data))),
					FileName:      proto.String(fileName),
					ContextInfo:   &contextInfo,
				}
			}

			message.DocumentMessage = &documentMessage
			isSend = true
		}
	}

	if isSend {

		if len(editMsgId) > 0 {
			// edit message
			sendResponse, sendErr =
				client.SendMessage(context.Background(), chatJid, client.BuildEdit(chatJid, editMsgId, &message))

		} else {
			// send message
			sendResponse, sendErr = client.SendMessage(context.Background(), chatJid, &message)

		}
	}

	// log any error
	if sendErr != nil {
		LOG_WARNING(fmt.Sprintf("send message error %#v", sendErr))
		return -1
	} else {
		LOG_TRACE(fmt.Sprintf("send message ok"))

		// messageInfo
		var messageInfo types.MessageInfo
		messageInfo.Chat = chatJid
		messageInfo.IsFromMe = true
		if client.Store.ID != nil {
			messageInfo.Sender = *client.Store.ID
		}
		if isEdited {
			messageInfo.Edit = "1"
		}

		if len(editMsgId) > 0 {
			messageInfo.ID = editMsgId
			messageInfo.Timestamp = time.Unix(int64(editMsgSent), 0)
		} else {
			messageInfo.ID = sendResponse.ID
			messageInfo.Timestamp = sendResponse.Timestamp
		}

		isSyncRead := false
		handler := GetHandler(connId)
		handler.HandleMessage(messageInfo, &message, isSyncRead)
	}

	return 0
}

func WmGetGroupMembers(connId int, chatId string) int {

	LOG_TRACE("get group members " + strconv.Itoa(connId) + ", " + chatId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	var client *whatsmeow.Client = GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// parse chat JID
	chatJid, jidErr := types.ParseJID(chatId)
	if jidErr != nil {
		LOG_WARNING(fmt.Sprintf("jid err %#v", jidErr))
		return -1
	}

	if chatJid.Server != types.GroupServer {
		LOG_WARNING("not a group chat")
		return -1
	}

	// get group info
	ctx := context.TODO()
	groupInfo, groupErr := client.GetGroupInfo(ctx, chatJid)
	if groupErr != nil {
		LOG_WARNING(fmt.Sprintf("get group info failed %#v", groupErr))
		return -1
	}

	type MemberInfo struct {
		Id   string `json:"id"`
		Name string `json:"name"`
	}
	var members []MemberInfo
	for _, participant := range groupInfo.Participants {
		memberId := StrFromJid(participant.JID)
		memberName := GetContactName(connId, memberId)
		if memberName == memberId && participant.DisplayName != "" {
			memberName = SanitizeName(participant.DisplayName)
		}
		members = append(members, MemberInfo{Id: memberId, Name: memberName})
	}
	membersJsonBytes, jsonErr := json.Marshal(members)
	if jsonErr != nil {
		LOG_WARNING(fmt.Sprintf("marshal group members err %#v", jsonErr))
		return -1
	}
	CWmNewGroupMembersNotify(connId, chatId, string(membersJsonBytes))

	return 0
}

func WmGetContacts(connId int) int {

	LOG_TRACE("get contacts " + strconv.Itoa(connId))

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// sync contacts
	err := client.FetchAppState(context.TODO(), appstate.WAPatchCriticalUnblockLow, true, false)
	if err != nil {
		LOG_WARNING(fmt.Sprintf("fetch contacts app state failed %#v", err))
	}

	// get contacts
	GetContacts(connId)

	return 0
}

func WmGetStatus(connId int, userId string) int {

	LOG_TRACE("get status " + strconv.Itoa(connId) + ", " + userId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// ignore presence requests before connected
	if GetState(connId) != Connected {
		return -1
	}

	// ignore presence requests for groups
	userJid, parseErr := types.ParseJID(userId)
	if parseErr != nil || userJid.User == "" || (userJid.Server != types.DefaultUserServer && userJid.Server != types.HiddenUserServer) {
		return -1
	}

	// ignore presence requests for self
	isSelfUser := IsSelfUser(client, StrFromJid(userJid))
	if isSelfUser {
		return -1
	}

	// subscribe user presence
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	err := subscribeUserPresence(ctx, client.Store.LIDs, userJid, client.SubscribePresence)

	// log any error
	if err != nil {
		LOG_WARNING(fmt.Sprintf("get user status error %#v", err))
		return -1
	} else {
		LOG_TRACE(fmt.Sprintf("get user status ok"))
	}

	return 0
}

func WmMarkMessageRead(connId int, chatId string, senderId string, msgId string) int {

	LOG_TRACE("mark message read " + strconv.Itoa(connId) + ", " + chatId + ", " + senderId + ", " + msgId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// mark read
	msgIds := []types.MessageID{
		msgId,
	}
	timeRead := time.Now()
	chatJid, _ := types.ParseJID(chatId)
	senderJid, _ := types.ParseJID(senderId)
	ctx := context.TODO()
	err := client.MarkRead(ctx, msgIds, timeRead, chatJid, senderJid)

	// log any error
	if err != nil {
		LOG_WARNING(fmt.Sprintf("mark message read error %#v", err))
		return -1
	} else {
		LOG_TRACE(fmt.Sprintf("mark message read ok %#v", msgId))
	}
	// Advance local read progress only after the receipt was sent successfully.
	SetTimeRead(connId, chatId, timeRead)

	return 0
}

func WmDeleteMessage(connId int, chatId string, senderId string, msgId string) int {

	LOG_TRACE("delete message " + strconv.Itoa(connId) + ", " + chatId + ", " + msgId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	chatJid, _ := types.ParseJID(chatId)
	senderJid, _ := types.ParseJID(senderId)

	// skip deleting messages sent by others in private chat
	isGroup := (chatJid.Server == types.GroupServer)
	isFromSelf := IsSelfUser(client, senderId)
	if !isFromSelf && !isGroup {
		LOG_TRACE(fmt.Sprintf("delete message isGroup %t isFromSelf %t skip %#v",
			isGroup, isFromSelf, msgId))
		return -1
	}

	// delete message
	_, err := client.SendMessage(context.Background(), chatJid, client.BuildRevoke(chatJid, senderJid, msgId),
		whatsmeow.SendRequestExtra{Peer: false, Timeout: 3 * time.Second})

	// log any error
	if err != nil {
		LOG_WARNING(fmt.Sprintf("delete message error %#v", err))
		return -1
	} else {
		LOG_TRACE(fmt.Sprintf("delete message ok %#v", msgId))
	}

	return 0
}

func WmDeleteChat(connId int, chatId string) int {

	LOG_TRACE("delete chat " + strconv.Itoa(connId) + ", " + chatId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// get chat jid
	chatJid, _ := types.ParseJID(chatId)

	// leave / delete
	if chatJid.Server == types.GroupServer {
		// if group, exit it
		ctx := context.TODO()
		err := client.LeaveGroup(ctx, chatJid)

		// log any error
		if err != nil {
			LOG_WARNING(fmt.Sprintf("leave group error %s %#v", chatId, err))
			return -1
		} else {
			LOG_TRACE(fmt.Sprintf("leave group ok (but not deleted) %s", chatId))
		}
	} else {
		// if private, log warning (function not supported by underlying library)
		LOG_WARNING(fmt.Sprintf("delete chat not supported %s", chatId))
	}

	return 0
}

func WmArchiveChat(connId int, chatId string, isArchived int) int {

	LOG_TRACE("archive chat " + strconv.Itoa(connId) + ", " + chatId + ", " + strconv.Itoa(isArchived))

	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}
	chatJid, _ := types.ParseJID(chatId)
	archived := isArchived != 0

	ctx := context.TODO()
	err := client.SendAppState(ctx, appstate.BuildArchive(chatJid, archived, time.Time{}, nil))
	if err != nil {
		LOG_WARNING(fmt.Sprintf("archive chat error %s %#v", chatId, err))
		return -1
	}

	LOG_TRACE(fmt.Sprintf("archive chat ok %s %t", chatId, archived))
	return 0
}

func WmPinChat(connId int, chatId string, isPinned int) int {

	LOG_TRACE("pin chat " + strconv.Itoa(connId) + ", " + chatId + ", " + strconv.Itoa(isPinned))

	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}
	chatJid, _ := types.ParseJID(chatId)
	pin := isPinned != 0

	ctx := context.TODO()
	err := client.SendAppState(ctx, appstate.BuildPin(chatJid, pin))
	if err != nil {
		LOG_WARNING(fmt.Sprintf("pin chat error %s %#v", chatId, err))
		return -1
	}

	LOG_TRACE(fmt.Sprintf("pin chat ok %s %t", chatId, pin))
	return 0
}

func WmSendTyping(connId int, chatId string, isTyping int) int {

	LOG_TRACE("send typing " + strconv.Itoa(connId) + ", " + chatId + ", " + strconv.Itoa(isTyping))

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// do not send typing to self chat
	isSelfChat := IsSelfChat(client, chatId)
	if isSelfChat {
		return 0
	}

	// set presence
	var chatPresence types.ChatPresence = types.ChatPresencePaused
	if isTyping == 1 {
		chatPresence = types.ChatPresenceComposing
	}

	var chatPresenceMedia types.ChatPresenceMedia = types.ChatPresenceMediaText
	chatJid, _ := types.ParseJID(chatId)
	ctx := context.TODO()
	err := client.SendChatPresence(ctx, chatJid, chatPresence, chatPresenceMedia)

	// log any error
	if err != nil {
		LOG_WARNING(fmt.Sprintf("send typing error %#v", err))
		return -1
	} else {
		LOG_TRACE(fmt.Sprintf("send typing ok"))
	}

	return 0
}

func WmSendStatus(connId int, isOnline int) int {

	LOG_TRACE("send status " + strconv.Itoa(connId) + ", " + strconv.Itoa(isOnline))

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// bail out if no push name yet
	if len(client.Store.PushName) == 0 {
		// No announce can be sent, so peer presence cannot flow either.
		CWmSetStatus(connId, FlagAway)
		return -1
	}

	// set presence
	var presence types.Presence = types.PresenceUnavailable
	if isOnline == 1 {
		presence = types.PresenceAvailable
	}

	ctx := context.TODO()
	err := client.SendPresence(ctx, presence)
	if err != nil {
		LOG_WARNING(fmt.Sprintf("Failed to send presence: %v", err))
		if isOnline == 1 {
			// Pause polling while availability is unconfirmed. A later
			// successful announce will make the profile eligible again.
			CWmSetStatus(connId, FlagAway)
		}
		return -1
	}

	LOG_TRACE("Sent presence ok")
	if isOnline == 1 {
		CWmClearStatus(connId, FlagAway)
	} else {
		CWmSetStatus(connId, FlagAway)
	}

	return 0
}

func WmDownloadFile(connId int, chatId string, msgId string, fileId string, action int) int {

	LOG_TRACE("download file " + strconv.Itoa(connId) + ", " + chatId + ", " + msgId + ", " + fileId)

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// download file
	filePath, fileStatus := DownloadFromFileId(connId, fileId)

	// notify result
	CWmNewMessageFileNotify(connId, chatId, msgId, filePath, fileStatus, action)

	return 0
}

func WmSendReaction(connId int, chatId string, senderId string, msgId string, emoji string) int {

	LOG_TRACE("send reaction " + strconv.Itoa(connId) + ", " + chatId + ", " + msgId + ", \"" + emoji + "\"")

	// sanity check arg
	if connId == -1 {
		LOG_WARNING("invalid connId")
		return -1
	}

	// get client
	client := GetClient(connId)
	if client == nil {
		LOG_WARNING("client is nil")
		return -1
	}

	// send reaction
	chatJid, _ := types.ParseJID(chatId)
	senderJid, _ := types.ParseJID(senderId)
	_, sendErr :=
		client.SendMessage(context.Background(), chatJid, client.BuildReaction(chatJid, senderJid, msgId, emoji))

	if sendErr != nil {
		LOG_WARNING(fmt.Sprintf("send reaction error %#v", sendErr))
		return -1
	} else {
		LOG_TRACE(fmt.Sprintf("send reaction ok"))
		fromMe := true //messageInfo.IsFromMe
		CWmNewMessageReactionNotify(connId, chatId, msgId, senderId, emoji, BoolToInt(fromMe))
	}

	return 0
}

func selectedPollOptions(state *PollState, indexes string) ([]string, error) {
	if state == nil {
		return nil, fmt.Errorf("poll options unavailable")
	}
	// An empty selection is WhatsApp's encrypted vote-withdrawal payload.
	if indexes == "" {
		return []string{}, nil
	}
	parts := strings.Split(indexes, ",")
	if (!state.KnownLimit && len(parts) > 1) ||
		(state.KnownLimit && state.MaxChoices > 0 && len(parts) > state.MaxChoices) {
		return nil, fmt.Errorf("too many poll choices")
	}
	options := make([]string, 0, len(parts))
	seen := make(map[int]bool)
	for _, part := range parts {
		index, err := strconv.Atoi(part)
		if err != nil || index < 0 || index >= len(state.Options) || seen[index] {
			return nil, fmt.Errorf("invalid poll choice")
		}
		seen[index] = true
		options = append(options, state.Options[index])
	}
	return options, nil
}

func WmVotePoll(connId int, chatID, msgID, optionIndexes string) int {
	client := GetClient(connId)
	if client == nil || msgID == "" {
		return -1
	}
	mx.Lock()
	state := pollStates[connId][pollStateKey(chatID, msgID)]
	options, selectErr := selectedPollOptions(state, optionIndexes)
	if selectErr != nil {
		mx.Unlock()
		LOG_WARNING(fmt.Sprintf("poll choice unavailable: %v", selectErr))
		return -1
	}
	rawSenderID := state.RawSenderID
	if rawSenderID == "" {
		rawSenderID = state.SenderID
	}
	isOutgoing := state.FromMe
	mx.Unlock()
	chat, err := types.ParseJID(chatID)
	if err != nil {
		LOG_WARNING(fmt.Sprintf("invalid poll chat: %v", err))
		return -1
	}
	sender, err := types.ParseJID(rawSenderID)
	if err != nil {
		LOG_WARNING(fmt.Sprintf("invalid poll sender: %v", err))
		return -1
	}
	info := types.MessageInfo{
		MessageSource: types.MessageSource{
			Chat: chat, Sender: sender, IsFromMe: isOutgoing,
			IsGroup: chat.Server == types.GroupServer,
		},
		ID: msgID,
	}
	ctx := context.Background()
	vote, err := client.BuildPollVote(ctx, &info, options)
	if err != nil {
		LOG_WARNING(fmt.Sprintf("build poll vote failed: %v", err))
		return -1
	}
	if _, err = client.SendMessage(ctx, chat, vote); err != nil {
		LOG_WARNING(fmt.Sprintf("send poll vote failed: %v", err))
		return -1
	}
	updatedText := ""
	updatedSender := ""
	updatedTime := 0
	updatedFromMe := false
	updatedIsRead := false
	mx.Lock()
	if current := pollStates[connId][pollStateKey(chatID, msgID)]; current != nil && client.Store.ID != nil {
		self := StrFromJid(*client.Store.ID)
		hashes := whatsmeow.HashPollOptions(options)
		setRecordedPollVote(current, self, hashes, time.Now().UnixMilli())
		savePollCache(connId)
		updatedText = formatPollState(current)
		updatedSender, updatedTime = current.SenderID, current.TimeSent
		updatedFromMe, updatedIsRead = current.FromMe, current.IsRead
	}
	mx.Unlock()
	if updatedText != "" {
		CWmNewMessagesNotify(connId, chatID, msgID, updatedSender, updatedText,
			BoolToInt(updatedFromMe), "", "", "", FileStatusNone, updatedTime, BoolToInt(updatedIsRead), BoolToInt(true))
	}
	return 0
}

func WmGetPollVotes(connId int, chatID, msgID string) string {
	client := GetClient(connId)
	replayPendingPollVotes(connId, client, pollStateKey(chatID, msgID))
	mx.Lock()
	defer mx.Unlock()
	state := pollStates[connId][pollStateKey(chatID, msgID)]
	if state == nil {
		if pollStoreBlocked[connId] {
			return `{"status":"missing","note":"Saved poll data could not be loaded. The original private poll cache was preserved; repair or restore it before restarting."}`
		}
		return `{"status":"missing"}`
	}
	if normalizeRecordedPollVoters(state, func(raw string) string { return canonicalPollVoterID(clients[connId], raw) }) {
		savePollCache(connId)
	}
	hashes := make(map[string]int, len(state.Options))
	for i, option := range state.Options {
		hashes[fmt.Sprintf("%x", whatsmeow.HashPollOptions([]string{option})[0])] = i
	}
	type vote struct {
		Option int    `json:"option"`
		UserID string `json:"user_id"`
	}
	output := struct {
		Status   string   `json:"status"`
		Options  []string `json:"options"`
		Selected []int    `json:"selected"`
		Max      int      `json:"max_choices"`
		Votes    []vote   `json:"votes"`
		Summary  string   `json:"summary"`
	}{Status: "available", Options: append([]string{}, state.Options...), Selected: []int{}, Max: 1, Votes: []vote{}}
	if state.HiddenVoters {
		output.Status = "hidden"
	}
	if state.KnownLimit {
		output.Max = state.MaxChoices
		if output.Max == 0 {
			output.Max = len(state.Options)
		}
	}
	counts := make([]int, len(state.Options))
	total := 0
	unmatched := 0
	voters := make([]string, 0, len(state.Votes))
	for voter := range state.Votes {
		voters = append(voters, voter)
	}
	sort.Strings(voters)
	for _, voter := range voters {
		choices := state.Votes[voter]
		recognized := false
		displayID := voter
		if client := clients[connId]; IsSelfUser(client, voter) {
			displayID = "You"
		}
		for _, choice := range choices {
			if option, ok := hashes[choice]; ok {
				recognized = true
				counts[option]++
				if displayID == "You" {
					output.Selected = append(output.Selected, option)
				}
				if !state.HiddenVoters {
					output.Votes = append(output.Votes, vote{option, displayID})
				}
			}
		}
		if recognized {
			total++
		} else if len(choices) > 0 {
			unmatched++
		}
	}
	for i, count := range counts {
		output.Options[i] += fmt.Sprintf(" (%d recorded votes)", count)
	}
	output.Summary = fmt.Sprintf("%d recorded voters; history may be incomplete", total)
	if unmatched > 0 {
		output.Summary += fmt.Sprintf("; %d supplied voters have unavailable poll choices", unmatched)
	}
	if pollStoreBlocked[connId] {
		output.Summary += "; old poll cache could not be read and was preserved"
	} else if pollStoreWriteErrors[connId] {
		output.Summary += "; cache save failed, new data may not survive restart"
	}
	for _, update := range pendingPollVotes[connId] {
		if update.key == pollStateKey(chatID, msgID) {
			output.Summary += "; some supplied votes await their original poll/secret"
			break
		}
	}
	data, err := json.Marshal(output)
	if err != nil {
		return `{"status":"missing"}`
	}
	return string(data)
}

// Preserve the quote snapshot rather than replacing it with the source message.
func replyQuoteText(msg *waE2E.Message) string {
	var ci *waE2E.ContextInfo
	switch {
	case msg.GetExtendedTextMessage() != nil:
		ci = msg.GetExtendedTextMessage().GetContextInfo()
	case msg.GetImageMessage() != nil:
		ci = msg.GetImageMessage().GetContextInfo()
	case msg.GetVideoMessage() != nil:
		ci = msg.GetVideoMessage().GetContextInfo()
	case msg.GetAudioMessage() != nil:
		ci = msg.GetAudioMessage().GetContextInfo()
	case msg.GetDocumentMessage() != nil:
		ci = msg.GetDocumentMessage().GetContextInfo()
	case msg.GetStickerMessage() != nil:
		ci = msg.GetStickerMessage().GetContextInfo()
	}
	q := ci.GetQuotedMessage()
	if q.GetConversation() != "" {
		return q.GetConversation()
	}
	if q.GetExtendedTextMessage() != nil {
		return q.GetExtendedTextMessage().GetText()
	}
	if q.GetImageMessage() != nil {
		return q.GetImageMessage().GetCaption()
	}
	if q.GetVideoMessage() != nil {
		return q.GetVideoMessage().GetCaption()
	}
	return q.GetDocumentMessage().GetCaption()
}

// Keep the exact quote snapshot in the outgoing protobuf. Referencing a source
// ID does not guarantee that another WhatsApp client renders this snapshot.
func replyContext(id, text, sender string) waE2E.ContextInfo {
	if id == "" {
		return waE2E.ContextInfo{}
	}
	sender = strings.Replace(sender, "@c.us", "@s.whatsapp.net", 1)
	return waE2E.ContextInfo{QuotedMessage: &waE2E.Message{Conversation: &text}, StanzaID: &id, Participant: &sender}
}
