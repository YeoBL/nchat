// uimodel.cpp
//
// Copyright (c) 2019-2026 Kristofer Berggren
// All rights reserved.
//
// nchat is distributed under the MIT license, see LICENSE for details.

#include "uimodel.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <sstream>
#include <iomanip>
#include <thread>
#include <future>
#include <atomic>

#include <ncurses.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "appconfig.h"
#include "cacheutil.h"
#include "messagecache.h"
#include "apputil.h"
#include "clipboard.h"
#include "composescript.h"
#include "fileutil.h"
#include "log.h"
#include "numutil.h"
#include "protocolutil.h"
#include "sethelp.h"
#include "status.h"
#include "strutil.h"
#include "sysutil.h"
#include "terminalbadge.h"
#include "terminalfocus.h"
#include "timeutil.h"
#include "uidialog.h"
#include "uiattachmentlistdialog.h"
#include "uiclientactiondialog.h"
#include "uicommandpalette.h"
#include "featuremedia.h"
#include "featureutil.h"
#include "presencecontacts.h"
#include "uichatlistdialog.h"
#include "uiconfig.h"
#include "uicontactlistdialog.h"
#include "uigroupmemberlistdialog.h"
#include "uicontroller.h"
#include "uiemojilistdialog.h"
#include "uifilelistdialog.h"
#include "uikeyconfig.h"
#include "uikeyinput.h"
#include "uimessagedialog.h"
#include "uimessageinfodialog.h"
#include "uipolldialog.h"
#include "uireactioninfodialog.h"
#include "uitextinputdialog.h"
#include "uiview.h"

// ---------------------------------------------------------------------
// UiModel::Impl
// ---------------------------------------------------------------------

const std::pair<std::string, std::string> UiModel::Impl::s_ChatNone;

// Monotonic clock source for presence poll scheduling. Record timestamps in
// the history keep using the wall clock; only scheduling and the eligible
// observation window use this, so sleeps and clock steps cannot stall polls
// or fast-forward hidden detection.
static int64_t SteadyTimeMSec()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count();
}

static constexpr int64_t PresenceAvailabilityIntervalMs = 5 * 60 * 1000;

static size_t GetPresencePollCount(const std::string& p_ProfileId)
{
  const auto service = PresenceContacts::Service(p_ProfileId);
  std::string overrideCount;
  if (service == "Telegram") overrideCount = UiConfig::GetStr("presence_poll_count_telegram");
  if (service == "WhatsApp") overrideCount = UiConfig::GetStr("presence_poll_count_whatsapp");

  // IsInteger accepts only digits, preserving the distinction between 0 and -1.
  if (StrUtil::IsInteger(overrideCount)) return static_cast<size_t>(StrUtil::ToInteger(overrideCount));
  return static_cast<size_t>(std::max(0, UiConfig::GetNum("presence_poll_count")));
}

static bool HasIdSuffix(const std::string& p_Id, const std::string& p_Suffix)
{
  return p_Id.size() >= p_Suffix.size() &&
    p_Id.compare(p_Id.size() - p_Suffix.size(), p_Suffix.size(), p_Suffix) == 0;
}

UiModel::Impl::Impl(UiModel* p_UiModel)
{
  m_DeferInitialChat = std::getenv("NCHAT_NO_AUTO_SELECT") != nullptr;
  // An attached Screen process can be running in an unfocused terminal and
  // Kitty only reports changes. Wait for focus or actual input on startup.
  m_TerminalActive = !InGnuScreen();
#ifdef __APPLE__
  if (InGnuScreen()) m_ScreenFocusTerminal = ScreenAttachedTty();
#endif
  m_View = std::make_shared<UiView>(p_UiModel);
  // Initialization reads the (small) state file synchronously, so it is
  // skipped when the poller is disabled; the timer retry covers enabling
  // later.
  if (UiConfig::GetNum("presence_poll_enabled") != 0 &&
      !m_PresencePoller.Init(FileUtil::GetApplicationDir() + "/presence"))
  {
    LOG_WARNING("presence poller init failed: %s", m_PresencePoller.GetError().c_str());
    // Do not re-log the same failure on the next timer tick.
    m_NextPresenceInitRetryMs = SteadyTimeMSec() + 60000;
  }
}

UiModel::Impl::~Impl()
{
}

void UiModel::Impl::Init()
{
  m_View->Init();
  m_NextBadgeSyncMs = 0;
  m_ReadReceipts = UiConfig::GetBool("read_receipts");
}

void UiModel::Impl::Cleanup()
{
  SetEditMessageActive(false);
  for (const auto& profile : m_EntryStr)
    for (const auto& chat : profile.second)
    {
      m_LocalFeatures.SetDraft({profile.first, chat.first}, StrUtil::ToString(chat.second), false);
    }
  if (!m_LocalFeatures.Flush()) LOG_WARNING("draft save failed: %s", m_LocalFeatures.GetError().c_str());
  if (m_PresencePoller.IsInitialized())
  {
    m_PresencePoller.Shutdown();
    if (!m_PresencePoller.GetError().empty())
    {
      LOG_WARNING("presence poller shutdown: %s", m_PresencePoller.GetError().c_str());
    }
    const size_t dropped = m_PresencePoller.TakeDroppedLineCount();
    if (dropped > 0)
    {
      LOG_WARNING("presence history overflow: dropped %zu oldest sample lines", dropped);
    }
  }
  m_View->ClearTerminalBadge();
}

void UiModel::Impl::EnsureDraft()
{
  // Every composer/chat-navigation path passes here. A sent-message edit belongs
  // to its original chat, never to whichever chat a tool opens afterwards.
  if (m_EditMessageActive && m_EditMessageChat != m_CurrentChat) SetEditMessageActive(false);
  if (m_CurrentChat == s_ChatNone || !m_LoadedDrafts.insert(m_CurrentChat).second) return;
  std::wstring& entry = m_EntryStr[m_CurrentChat.first][m_CurrentChat.second];
  if (entry.empty()) entry = StrUtil::ToWString(m_LocalFeatures.GetDraft(m_CurrentChat));
  m_EntryPos[m_CurrentChat.first][m_CurrentChat.second] = static_cast<int>(entry.size());
}

void UiModel::Impl::AnyUserKeyInput()
{
  if (InGnuScreen()) SetTerminalActive(true);
  m_DeferInitialChat = false;
  // set current chat upon any user interaction
  if (SetCurrentChatIndexIfNotSet())
  {
    LOG_TRACE("set current chat on key input");
  }

  if (m_HomeFetchAll)
  {
    LOG_TRACE("home fetch stopped");
    m_HomeFetchAll = false;
  }
}

void UiModel::Impl::TerminalResize()
{
  SetHelpOffset(0);
  ReinitView();
}

void UiModel::Impl::TerminalControlPause()
{
  m_TermLines = LINES;
  m_TermCols = COLS;
  SetTerminalFocusReporting(false);
  endwin();
}

void UiModel::Impl::TerminalControlResume()
{
  refresh();
  wint_t key = 0;
  while (UiKeyInput::GetWch(&key) != ERR)
  {
    // Discard any remaining input
  }
  SetTerminalFocusReporting(true);

  // check if terminal was resized while controlled by external program
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0)
  {
    if (ws.ws_row != m_TermLines || ws.ws_col != m_TermCols)
    {
      resizeterm(ws.ws_row, ws.ws_col);
      TerminalResize();
    }
  }
}

void UiModel::Impl::OnKeyDecreaseListWidth()
{
  AnyUserKeyInput();
  m_View->DecreaseListWidth();
  ReinitView();
}

void UiModel::Impl::OnKeyIncreaseListWidth()
{
  AnyUserKeyInput();
  m_View->IncreaseListWidth();
  ReinitView();
}

void UiModel::Impl::OnKeyToggleHelp()
{
  AnyUserKeyInput();
  m_View->SetHelpEnabled(!m_View->GetHelpEnabled());
  ReinitView();
}

void UiModel::Impl::OnKeyToggleList()
{
  AnyUserKeyInput();
  m_View->SetListEnabled(!m_View->GetListEnabled());
  ReinitView();
}

void UiModel::Impl::OnKeyToggleTop()
{
  AnyUserKeyInput();
  m_View->SetTopEnabled(!m_View->GetTopEnabled());
  ReinitView();
}

void UiModel::Impl::OnKeyToggleEmoji()
{
  AnyUserKeyInput();
  m_View->SetEmojiEnabled(!m_View->GetEmojiEnabled());
  EntryConvertEmojiEnabled();
  UpdateList();
  UpdateStatus();
  UpdateHistory();
  UpdateEntry();
}

void UiModel::Impl::OnKeySendMsg()
{
  AnyUserKeyInput();
  bool editMessageActive = GetEditMessageActive();
  if (editMessageActive)
  {
    SaveEditMessage();
  }
  else
  {
    SendMessage();
  }
}

void UiModel::Impl::SendMessage()
{
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  std::wstring& entryStr = m_EntryStr[profileId][chatId];
  int& entryPos = m_EntryPos[profileId][chatId];

  if (entryStr.empty()) return;

  std::shared_ptr<SendMessageRequest> sendMessageRequest = std::make_shared<SendMessageRequest>();
  sendMessageRequest->chatId = chatId;
  sendMessageRequest->chatMessage.text = EntryStrToSendStr(entryStr);
  sendMessageRequest->chatMessage.mentions = ParseMentions(profileId, chatId,
                                                           sendMessageRequest->chatMessage.text);

  if (GetSelectMessageActive())
  {
    AddQuoteFromSelectedMessage(sendMessageRequest->chatMessage);
    SetSelectMessageActive(false);
  }

  SendProtocolRequest(profileId, sendMessageRequest);

  entryStr.clear();
  entryPos = 0;

  UpdateEntry();
  ResetMessageOffset();
  SetHistoryInteraction(true);
}

void UiModel::Impl::OnKeyOtherCommandsHelp()
{
  AnyUserKeyInput();
  SetHelpOffset(GetHelpOffset() + 1);
  m_View->Draw();
}

void UiModel::Impl::EntryKeyHandler(wint_t p_Key)
{
  AnyUserKeyInput();

  static wint_t keyDown = UiKeyConfig::GetKey("down");
  static wint_t keyUp = UiKeyConfig::GetKey("up");
  static wint_t keyLeft = UiKeyConfig::GetKey("left");
  static wint_t keyRight = UiKeyConfig::GetKey("right");
  static wint_t keyBackspace = UiKeyConfig::GetKey("backspace");
  static wint_t keyBackspaceAlt = UiKeyConfig::GetKey("backspace_alt");
  static wint_t keyDelete = UiKeyConfig::GetKey("delete");
  static wint_t keyDeleteLineAfterCursor = UiKeyConfig::GetKey("delete_line_after_cursor");
  static wint_t keyDeleteLineBeforeCursor = UiKeyConfig::GetKey("delete_line_before_cursor");
  static wint_t keyBeginLine = UiKeyConfig::GetKey("begin_line");
  static wint_t keyBeginLineAlt = UiKeyConfig::GetKey("begin_line_alt");
  static wint_t keyEndLine = UiKeyConfig::GetKey("end_line");
  static wint_t keyBackwardWord = UiKeyConfig::GetKey("backward_word");
  static wint_t keyForwardWord = UiKeyConfig::GetKey("forward_word");
  static wint_t keyBackwardKillWord = UiKeyConfig::GetKey("backward_kill_word");
  static wint_t keyKillWord = UiKeyConfig::GetKey("kill_word");
  static wint_t keyClear = UiKeyConfig::GetKey("clear");
  static wint_t keyLinebreak = UiKeyConfig::GetKey("linebreak");
  static wint_t keyTab = UiKeyConfig::GetKey("tab");

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  int& entryPos = m_EntryPos[profileId][chatId];
  std::wstring& entryStr = m_EntryStr[profileId][chatId];

  const int messageCount = m_Messages[profileId][chatId].size();
  int& messageOffset = m_MessageOffset[profileId][chatId];

  if (p_Key == keyUp)
  {
    if (GetSelectMessageActive() && !GetEditMessageActive())
    {
      messageOffset = std::min(messageOffset + 1, messageCount - 1);
      RequestMessagesCurrentChat();
      UpdateStatus();
    }
    else
    {
      if ((entryPos == 0) && (messageCount > 0) && !GetEditMessageActive())
      {
        SetSelectMessageActive(true);
      }
      else
      {
        int cx = 0;
        int cy = 0;
        int width = m_View->GetEntryWidth();
        std::vector<std::wstring> lines =
          StrUtil::WordWrap(entryStr, width, false, false, false, 2, entryPos, cy, cx);
        if (cy > 0)
        {
          int stepsBack = 0;
          int prevLineLen = lines.at(cy - 1).size();
          if (prevLineLen > cx)
          {
            stepsBack = prevLineLen + 1;
          }
          else
          {
            stepsBack = cx + 1;
          }

          stepsBack = std::min(stepsBack, width);
          entryPos = NumUtil::Bound(0, entryPos - stepsBack, (int)entryStr.size());

          if ((entryPos < (int)entryStr.size()) && (entryStr.at(entryPos) == (wchar_t)EMOJI_PAD))
          {
            entryPos = NumUtil::Bound(0, entryPos - 1, (int)entryStr.size());
          }
        }
        else
        {
          entryPos = 0;
        }
      }
    }

    UpdateHistory();
  }
  else if (p_Key == keyDown)
  {
    if (GetSelectMessageActive() && !GetEditMessageActive())
    {
      if (messageOffset > 0)
      {
        messageOffset = messageOffset - 1;
        UpdateStatus();
      }
      else
      {
        SetSelectMessageActive(false);
      }
    }
    else
    {
      if (entryPos < (int)entryStr.size())
      {
        int cx = 0;
        int cy = 0;
        int width = m_View->GetEntryWidth();
        std::vector<std::wstring> lines =
          StrUtil::WordWrap(entryStr, width, false, false, false, 2, entryPos, cy, cx);

        int stepsForward = (int)lines.at(cy).size() - cx + 1;
        if ((cy + 1) < (int)lines.size())
        {
          if ((int)lines.at(cy + 1).size() > cx)
          {
            stepsForward += cx;
          }
          else
          {
            stepsForward += lines.at(cy + 1).size();
          }
        }

        stepsForward = std::min(stepsForward, width);
        entryPos = NumUtil::Bound(0, entryPos + stepsForward, (int)entryStr.size());

        if ((entryPos < (int)entryStr.size()) && (entryStr.at(entryPos) == (wchar_t)EMOJI_PAD))
        {
          entryPos = NumUtil::Bound(0, entryPos - 1, (int)entryStr.size());
        }
      }
    }

    UpdateHistory();
  }
  else if (p_Key == keyLeft)
  {
    entryPos = NumUtil::Bound(0, entryPos - 1, (int)entryStr.size());
    if ((entryPos < (int)entryStr.size()) && (entryStr.at(entryPos) == (wchar_t)EMOJI_PAD))
    {
      entryPos = NumUtil::Bound(0, entryPos - 1, (int)entryStr.size());
    }
  }
  else if (p_Key == keyRight)
  {
    entryPos = NumUtil::Bound(0, entryPos + 1, (int)entryStr.size());
    if ((entryPos < (int)entryStr.size()) && (entryStr.at(entryPos) == (wchar_t)EMOJI_PAD))
    {
      entryPos = NumUtil::Bound(0, entryPos + 1, (int)entryStr.size());
    }
  }
  else if ((p_Key == keyBackspace) || (p_Key == keyBackspaceAlt))
  {
    if (entryPos > 0)
    {
      bool wasPad = (entryStr.at(entryPos - 1) == (wchar_t)EMOJI_PAD);
      entryStr.erase(--entryPos, 1);
      if (wasPad)
      {
        entryStr.erase(--entryPos, 1);
      }
      SetTyping(profileId, chatId, true);
    }
  }
  else if (p_Key == keyDelete)
  {
    if (entryPos < (int)entryStr.size())
    {
      entryStr.erase(entryPos, 1);
      if ((entryPos < (int)entryStr.size()) && (entryStr.at(entryPos) == (wchar_t)EMOJI_PAD))
      {
        entryStr.erase(entryPos, 1);
      }
      SetTyping(profileId, chatId, true);
    }
  }
  else if (p_Key == keyDeleteLineAfterCursor)
  {
    StrUtil::DeleteToNextMatch(entryStr, entryPos, 0, L"\n");
    SetTyping(profileId, chatId, true);
  }
  else if (p_Key == keyDeleteLineBeforeCursor)
  {
    StrUtil::DeleteToPrevMatch(entryStr, entryPos, -1, L"\n");
    SetTyping(profileId, chatId, true);
  }
  else if ((p_Key == keyBeginLine) || (p_Key == keyBeginLineAlt))
  {
    StrUtil::JumpToPrevMatch(entryStr, entryPos, -1, L"\n");
  }
  else if (p_Key == keyEndLine)
  {
    StrUtil::JumpToNextMatch(entryStr, entryPos, 0, L"\n");
  }
  else if (p_Key == keyBackwardWord)
  {
    StrUtil::JumpToPrevMatch(entryStr, entryPos, -2, L" \n");
  }
  else if (p_Key == keyForwardWord)
  {
    StrUtil::JumpToNextMatch(entryStr, entryPos, 1, L" \n");
  }
  else if (p_Key == keyBackwardKillWord)
  {
    StrUtil::DeleteToPrevMatch(entryStr, entryPos, -1, L" \n");
    SetTyping(profileId, chatId, true);
  }
  else if (p_Key == keyKillWord)
  {
    StrUtil::DeleteToNextMatch(entryStr, entryPos, 0, L" \n");
    SetTyping(profileId, chatId, true);
  }
  else if (p_Key == keyClear)
  {
    Clear(true /*p_AllowUndo*/);
    SetTyping(profileId, chatId, true);
  }
  else if (p_Key == keyLinebreak)
  {
    wint_t keyLF = 0xA;
    entryStr.insert(entryPos++, 1, keyLF);
    SetTyping(profileId, chatId, true);
  }
  else if (p_Key == keyTab)
  {
    static const int tabSize = UiConfig::GetNum("tab_size");
    wint_t keySpace = 0x20;
    for (int i = 0; i < tabSize; ++i)
    {
      entryStr.insert(entryPos++, 1, keySpace);
    }

    SetTyping(profileId, chatId, true);
  }
  else if (UiKeyConfig::IsTextKey(p_Key))
  {
    entryStr.insert(entryPos++, 1, p_Key);
    if (p_Key > 0xff)
    {
      if (StrUtil::WStringWidth(std::wstring(1, p_Key)) > 1)
      {
        entryStr.insert(entryPos++, std::wstring(1, (wchar_t)EMOJI_PAD));
      }
    }

    SetTyping(profileId, chatId, true);
  }
  else
  {
    return;
  }

  UpdateEntry();
}

void UiModel::Impl::SetTyping(const std::string& p_ProfileId, const std::string& p_ChatId, bool p_IsTyping)
{
  static const bool typingStatusShare = UiConfig::GetBool("typing_status_share");
  if (!typingStatusShare) return;

  static std::string lastProfileId;
  static std::string lastChatId;
  static bool lastIsTyping = false;
  static int64_t lastTypeTime = 0;
  static int64_t lastSendTime = 0;

  if (!p_IsTyping && !lastIsTyping)
  {
    return;
  }

  const int64_t nowTime = TimeUtil::GetCurrentTimeMSec();
  if (((nowTime - lastTypeTime) > 3000) && !p_IsTyping && lastIsTyping)
  {
    LOG_TRACE("send stop typing %s", lastChatId.c_str());

    std::shared_ptr<SendTypingRequest> sendTypingRequest = std::make_shared<SendTypingRequest>();
    sendTypingRequest->chatId = lastChatId;
    sendTypingRequest->isTyping = false;
    SendProtocolRequest(lastProfileId, sendTypingRequest);

    lastProfileId = "";
    lastChatId = "";
    lastIsTyping = false;
    return;
  }

  if (p_IsTyping)
  {
    if ((p_ProfileId == lastProfileId) && (p_ChatId == lastChatId) && (p_IsTyping == lastIsTyping))
    {
      if (HasProtocolFeature(p_ProfileId, FeatureTypingTimeout) && ((nowTime - lastSendTime) > 2500))
      {
        LOG_TRACE("send typing %s refresh", p_ChatId.c_str());

        std::shared_ptr<SendTypingRequest> sendTypingRequest = std::make_shared<SendTypingRequest>();
        sendTypingRequest->chatId = p_ChatId;
        sendTypingRequest->isTyping = true;
        SendProtocolRequest(p_ProfileId, sendTypingRequest);
        lastSendTime = nowTime;
      }
      else
      {
        LOG_TRACE("no typing update");
      }
    }
    else
    {
      if (!lastProfileId.empty() && !lastChatId.empty() && lastIsTyping)
      {
        LOG_TRACE("send stop typing %s", lastChatId.c_str());

        std::shared_ptr<SendTypingRequest> sendTypingRequest = std::make_shared<SendTypingRequest>();
        sendTypingRequest->chatId = lastChatId;
        sendTypingRequest->isTyping = false;
        SendProtocolRequest(lastProfileId, sendTypingRequest);
      }

      LOG_TRACE("send typing %s", p_ChatId.c_str());

      std::shared_ptr<SendTypingRequest> sendTypingRequest = std::make_shared<SendTypingRequest>();
      sendTypingRequest->chatId = p_ChatId;
      sendTypingRequest->isTyping = true;
      SendProtocolRequest(p_ProfileId, sendTypingRequest);
      lastSendTime = nowTime;

      lastProfileId = p_ProfileId;
      lastChatId = p_ChatId;
      lastIsTyping = p_IsTyping;
    }

    lastTypeTime = nowTime;
  }
}

void UiModel::Impl::OnKeyNextChat()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return;

  if (m_ChatVec.empty()) return;

  ++m_CurrentChatIndex;
  if (m_CurrentChatIndex >= (int)m_ChatVec.size())
  {
    m_CurrentChatIndex = 0;
  }

  m_CurrentChat = m_ChatVec.at(m_CurrentChatIndex);
  OnCurrentChatChanged();
  SetSelectMessageActive(false);
}

void UiModel::Impl::OnKeyPrevChat()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return;

  if (m_ChatVec.empty()) return;

  --m_CurrentChatIndex;
  if (m_CurrentChatIndex < 0)
  {
    m_CurrentChatIndex = m_ChatVec.size() - 1;
  }

  m_CurrentChat = m_ChatVec.at(m_CurrentChatIndex);
  OnCurrentChatChanged();
  SetSelectMessageActive(false);
}

void UiModel::Impl::OnKeyUnreadChat()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return;

  if (m_ChatVec.empty()) return;

  std::vector<int> unreadVec;
  bool unreadIsSelected = false;

  for (size_t i = 0; i < m_ChatVec.size(); ++i)
  {
    const std::pair<std::string, std::string>& chat = m_ChatVec.at(i);
    const bool isUnread = GetChatIsUnread(chat.first, chat.second);
    if (isUnread)
    {
      unreadVec.push_back(i);
      if (m_CurrentChatIndex == (int)i)
      {
        unreadIsSelected = true;
      }
    }
  }

  if (!unreadVec.empty())
  {
    if (!unreadIsSelected)
    {
      m_CurrentChatIndex = unreadVec.at(0);
    }
    else if (unreadVec.size() > 1)
    {
      auto it = std::find(unreadVec.begin(), unreadVec.end(), m_CurrentChatIndex);
      if (it != unreadVec.end())
      {
        size_t idx = std::distance(unreadVec.begin(), it);
        ++idx;
        if (idx >= unreadVec.size())
        {
          idx = 0;
        }

        m_CurrentChatIndex = unreadVec.at(idx);
      }
    }

    m_CurrentChat = m_ChatVec.at(m_CurrentChatIndex);
    OnCurrentChatChanged();
    SetSelectMessageActive(false);
  }
}

void UiModel::Impl::OnKeyPrevPage()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return;

  int historyShowCount = m_View->GetHistoryShowCount();
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;

  const int messageCount = m_Messages[profileId][chatId].size();
  int& messageOffset = m_MessageOffset[profileId][chatId];
  std::stack<int>& messageOffsetStack = m_MessageOffsetStack[profileId][chatId];

  int addOffset = std::min(historyShowCount, std::max(messageCount - messageOffset - 1, 0));
  LOG_TRACE("count %d offset %d addoffset %d", messageCount, messageOffset, addOffset);
  if (addOffset > 0)
  {
    messageOffsetStack.push(addOffset);
    messageOffset += addOffset;
    RequestMessagesCurrentChat();
    UpdateHistory();
  }

  SetSelectMessageActive(false);
}

void UiModel::Impl::OnKeyNextPage()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return;

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;

  int& messageOffset = m_MessageOffset[profileId][chatId];
  std::stack<int>& messageOffsetStack = m_MessageOffsetStack[profileId][chatId];

  int decOffset = 0;
  if (!messageOffsetStack.empty())
  {
    decOffset = messageOffsetStack.top();
    messageOffsetStack.pop();
  }
  else if (messageOffset > 0)
  {
    decOffset = messageOffset;
  }

  if (decOffset > 0)
  {
    messageOffset = std::max((messageOffset - decOffset), 0);
    UpdateHistory();
  }
  else
  {
    SetHistoryInteraction(true);
  }

  SetSelectMessageActive(false);
}

bool UiModel::Impl::MoveEntryToLineEdge(bool p_Start)
{
  // Moves to the start or end of the current line of the draft. Returns false
  // when the cursor is already there; nothing else happens then.
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  int& entryPos = m_EntryPos[profileId][chatId];
  std::wstring& entryStr = m_EntryStr[profileId][chatId];

  int target = entryPos;
  if (p_Start)
  {
    StrUtil::JumpToPrevMatch(entryStr, target, -1, L"\n");
  }
  else
  {
    StrUtil::JumpToNextMatch(entryStr, target, 0, L"\n");
  }

  if (target == entryPos) return false;

  AnyUserKeyInput();
  entryPos = target;
  UpdateEntry();
  return true;
}

bool UiModel::Impl::OnKeyHomeFetchCache()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return false;

  static const bool homeFetchAll = UiConfig::GetBool("home_fetch_all");
  if (homeFetchAll)
  {
    m_HomeFetchAll = true;
    LOG_TRACE("home fetch start");
  }

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;

  bool& fetchedAllCache = m_FetchedAllCache[profileId][chatId];
  if (!fetchedAllCache)
  {
    fetchedAllCache = true;
    std::string fromId = GetLastMessageId(profileId, chatId);
    int limit = std::numeric_limits<int>::max();
    LOG_DEBUG("fetch all");
    std::shared_ptr<GetMessagesRequest> getMessagesRequest = std::make_shared<GetMessagesRequest>();
    getMessagesRequest->chatId = chatId;
    getMessagesRequest->fromMsgId = fromId;
    getMessagesRequest->limit = limit;
    LOG_TRACE("request messages from %s limit %d", fromId.c_str(), limit);
    SendProtocolRequest(m_CurrentChat.first, getMessagesRequest);
    return true;
  }

  return false;
}

void UiModel::Impl::OnKeyHomeFetchNext()
{
  if (GetEditMessageActive()) return;

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;

  const int messageCount = m_Messages[profileId][chatId].size();
  int& messageOffset = m_MessageOffset[profileId][chatId];
  std::stack<int>& messageOffsetStack = m_MessageOffsetStack[profileId][chatId];

  int addOffset = std::max(messageCount - messageOffset - 1, 0);
  LOG_TRACE("count %d offset %d addoffset %d", messageCount, messageOffset, addOffset);
  if (addOffset > 0)
  {
    for (int i = 0; i < addOffset; ++i)
    {
      messageOffsetStack.push(1); // @todo: consider building a nicer stack for page down from home
    }

    messageOffset += addOffset;
    RequestMessagesCurrentChat();
    UpdateHistory();
  }

  SetSelectMessageActive(false);
}

void UiModel::Impl::HomeFetchNext(const std::string& p_ProfileId, const std::string& p_ChatId, int p_MsgCount)
{
  if (m_HomeFetchAll)
  {
    if ((p_ProfileId == m_CurrentChat.first) && (p_ChatId == m_CurrentChat.second))
    {
      if (p_MsgCount > 0)
      {
        const int messageCount = m_Messages[p_ProfileId][p_ChatId].size();
        int& messageOffset = m_MessageOffset[p_ProfileId][p_ChatId];
        std::stack<int>& messageOffsetStack = m_MessageOffsetStack[p_ProfileId][p_ChatId];

        if ((p_MsgCount == 1) && ((messageCount % 8) != 0))
        {
          LOG_TRACE("home fetch skip");
          return;
        }

        int addOffset = std::max(messageCount - messageOffset - 1, 0);
        if (addOffset > 0)
        {
          for (int i = 0; i < addOffset; ++i)
          {
            messageOffsetStack.push(1);
          }

          messageOffset += addOffset;
        }

        LOG_TRACE("home fetch offset + %d = %d", addOffset, messageOffset);
        RequestMessagesCurrentChat();
        UpdateHistory();
      }
      else
      {
        LOG_TRACE("home fetch complete");
        m_HomeFetchAll = false;
      }
    }
  }
}

void UiModel::Impl::OnKeyEnd()
{
  AnyUserKeyInput();

  if (GetEditMessageActive()) return;

  ResetMessageOffset();

  SetHistoryInteraction(true);
  SetSelectMessageActive(false);
}

void UiModel::Impl::ResetMessageOffset()
{
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;

  int& messageOffset = m_MessageOffset[profileId][chatId];
  std::stack<int>& messageOffsetStack = m_MessageOffsetStack[profileId][chatId];

  messageOffset = 0;
  while (!messageOffsetStack.empty())
  {
    messageOffsetStack.pop();
  }

  UpdateHistory();
}

void UiModel::Impl::MarkRead(const std::string& p_ProfileId, const std::string& p_ChatId, const std::string& p_MsgId,
                             bool p_WasUnread)
{
  // Modal tools may redraw the covered history on focus/resize. Seeing that
  // background redraw is not an instruction to read the hidden conversation.
  if (m_ListDialogActive || m_MessageDialogActive || m_FileListDialogActive) return;

  // Receipts off: nothing is marked read until the user asks for it.
  if (!m_ReadReceipts && !m_ExplicitMarkRead) return;

  // Generally only mark read if message was unread, except if protocol needs to know every view
  const bool markReadEveryView = HasProtocolFeature(p_ProfileId, FeatureMarkReadEveryView);
  if (!markReadEveryView && !p_WasUnread) return;

  // mark_read_on_view must be enabled (default), or user has performed view end of history action; page down, end, etc
  static const bool markReadOnView = UiConfig::GetBool("mark_read_on_view");
  if (!markReadOnView && !m_HistoryInteraction && !m_ExplicitMarkRead) return;

  // Terminal must be active (default), unless mark_read_when_inactive is enabled
  static const bool markReadWhenInactive = UiConfig::GetBool("mark_read_when_inactive");
  if (!(m_TerminalActive || markReadWhenInactive || m_ExplicitMarkRead)) return;

  // Current chat must be set (default), unless mark_read_any_chat is enabled
  static const bool markReadAnyChat = UiConfig::GetBool("mark_read_any_chat");
  if ((m_CurrentChatIndex < 0) || markReadAnyChat) return;

  std::string senderId;
  std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  auto mit = messages.find(p_MsgId);
  if (mit != messages.end())
  {
    if (p_WasUnread)
    {
      mit->second.isRead = true;
      m_Notifications.Read({p_ProfileId, p_ChatId}, p_MsgId);
    }
    senderId = mit->second.senderId;
  }

  std::shared_ptr<MarkMessageReadRequest> markMessageReadRequest = std::make_shared<MarkMessageReadRequest>();
  markMessageReadRequest->chatId = p_ChatId;
  markMessageReadRequest->msgId = p_MsgId;
  markMessageReadRequest->senderId = senderId;
  SendProtocolRequest(p_ProfileId, markMessageReadRequest);

  UpdateChatInfoIsUnread(p_ProfileId, p_ChatId);

  UpdateList();
}

void UiModel::Impl::OnStatusUpdate(uint32_t p_Status)
{
  if (!m_Running) return;

  const bool isOnline = (p_Status & Status::FlagOnline);

  // Ignore first transition to online status
  static bool wasEverOnline = false;
  if (!wasEverOnline)
  {
    if (isOnline)
    {
      LOG_TRACE("status online");
      wasEverOnline = true;
      m_LastSyncMessageTime = TimeUtil::GetCurrentTimeMSec();
    }

    return;
  }

  // Notify on online status change
  static bool lastOnline = true;
  if (isOnline != lastOnline)
  {
    static const bool desktopNotifyConnectivity = UiConfig::GetBool("desktop_notify_connectivity");
    if (desktopNotifyConnectivity)
    {
      DesktopNotify("Connection", isOnline ? "Online" : "Offline");
    }

    LOG_TRACE("status %s", isOnline ? "online" : "offline");

    lastOnline = isOnline;
  }
}

void UiModel::Impl::DownloadAttachment(const std::string& p_ProfileId, const std::string& p_ChatId,
                                       const std::string& p_MsgId, const std::string& p_FileId,
                                       DownloadFileAction p_DownloadFileAction)
{
  std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  auto mit = messages.find(p_MsgId);
  if ((p_DownloadFileAction == DownloadFileActionNone || p_DownloadFileAction == DownloadFileActionCacheOnly) &&
      mit != messages.end() && ProtocolUtil::IsViewOnce(mit->second)) return;

  std::shared_ptr<DownloadFileRequest> downloadFileRequest = std::make_shared<DownloadFileRequest>();
  downloadFileRequest->chatId = p_ChatId;
  downloadFileRequest->msgId = p_MsgId;
  downloadFileRequest->fileId = p_FileId;
  downloadFileRequest->downloadFileAction = p_DownloadFileAction;

  SendProtocolRequest(p_ProfileId, downloadFileRequest);

  mit = messages.find(p_MsgId);
  if (mit == messages.end()) return;

  if (mit->second.fileInfo.empty())
  {
    LOG_WARNING("message has no attachment");
    return;
  }

  FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(mit->second.fileInfo);
  fileInfo.fileStatus = FileStatusDownloading;
  mit->second.fileInfo = ProtocolUtil::FileInfoToHex(fileInfo);
}

void UiModel::Impl::OnKeyDeleteMsg()
{
  AnyUserKeyInput();

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  int& messageOffset = m_MessageOffset[profileId][chatId];

  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end())
  {
    LOG_WARNING("error finding message id to delete");
    return;
  }

  std::string senderId;
  bool alreadyDeleted = false;
  const std::string msgId = *it;
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
  auto mit = messages.find(msgId);
  if (mit != messages.end())
  {
    senderId = mit->second.senderId;
    alreadyDeleted = mit->second.isDeleted;
  }
  else
  {
    LOG_WARNING("error finding message");
  }

  if (alreadyDeleted)
  {
    // Message already marked deleted (by other user). Skip protocol-level delete and remove locally only.
    MessageCache::DeleteOneMessage(profileId, chatId, msgId);

    std::shared_ptr<DeleteMessageNotify> deleteMessageNotify = std::make_shared<DeleteMessageNotify>(profileId);
    deleteMessageNotify->success = true;
    deleteMessageNotify->chatId = chatId;
    deleteMessageNotify->msgId = msgId;
    deleteMessageNotify->isOutgoing = true;
    MessageHandler(deleteMessageNotify);
    return;
  }

  std::shared_ptr<DeleteMessageRequest> deleteMessageRequest = std::make_shared<DeleteMessageRequest>();
  deleteMessageRequest->chatId = chatId;
  deleteMessageRequest->senderId = senderId;
  deleteMessageRequest->msgId = msgId;
  SendProtocolRequest(profileId, deleteMessageRequest);
}

void UiModel::Impl::OnKeyDeleteChat()
{
  AnyUserKeyInput();

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;

  std::shared_ptr<DeleteChatRequest> deleteChatRequest = std::make_shared<DeleteChatRequest>();
  deleteChatRequest->chatId = chatId;
  SendProtocolRequest(profileId, deleteChatRequest);
}

void UiModel::Impl::OnKeyArchiveChat()
{
  AnyUserKeyInput();

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;

  bool isArchived = m_ChatInfos[profileId][chatId].isArchived;
  std::shared_ptr<ArchiveChatRequest> archiveChatRequest = std::make_shared<ArchiveChatRequest>();
  archiveChatRequest->chatId = chatId;
  archiveChatRequest->isArchived = !isArchived;
  SendProtocolRequest(profileId, archiveChatRequest);
}

void UiModel::Impl::OnKeyPinChat()
{
  AnyUserKeyInput();

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;

  bool isPinned = m_ChatInfos[profileId][chatId].isPinned;
  std::shared_ptr<PinChatRequest> pinChatRequest = std::make_shared<PinChatRequest>();
  pinChatRequest->chatId = chatId;
  pinChatRequest->isPinned = !isPinned;
  SendProtocolRequest(profileId, pinChatRequest);
}

void UiModel::Impl::OnKeyPinMsg()
{
  AnyUserKeyInput();

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const int messageOffset = m_MessageOffset[profileId][chatId];

  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end())
  {
    LOG_WARNING("error finding message id to pin");
    return;
  }

  const std::string msgId = *it;
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
  auto mit = messages.find(msgId);
  if (mit == messages.end())
  {
    LOG_WARNING("error finding message");
    return;
  }

  std::shared_ptr<PinMessageRequest> pinMessageRequest = std::make_shared<PinMessageRequest>();
  pinMessageRequest->chatId = chatId;
  pinMessageRequest->senderId = mit->second.senderId;
  pinMessageRequest->msgId = msgId;
  pinMessageRequest->isPinned = !mit->second.isPinned;
  SendProtocolRequest(profileId, pinMessageRequest);
}

void UiModel::Impl::OnKeyOpenMsg()
{
  AnyUserKeyInput();

  if (!GetSelectMessageActive() || GetEditMessageActive()) return;

  static const std::string openCmd = []()
  {
    std::string messageOpenCommand = UiConfig::GetStr("message_open_command");
    if (messageOpenCommand.empty())
    {
      messageOpenCommand = std::string(getenv("PAGER") ? getenv("PAGER") : "less");
    }

    return messageOpenCommand;
  }();

  const std::string profileId = m_CurrentChat.first;
  const std::string chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const int messageOffset = m_MessageOffset[profileId][chatId];
  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end()) return;

  const std::string messageId = *it;
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
  const ChatMessage& chatMessage = messages.at(messageId);

  TerminalControlPause();
  std::string tempPath = FileUtil::GetTempDir() + "/view.txt";
  FileUtil::WriteFile(tempPath, chatMessage.text);

  const std::string cmd = openCmd + " " + tempPath;
  LOG_DEBUG("launching external pager: %s", cmd.c_str());
  int rv = SysUtil::System(cmd);
  if (rv == 0)
  {
    LOG_DEBUG("external pager exited successfully");
  }
  else
  {
    LOG_WARNING("external pager exited with %d", rv);
  }

  FileUtil::RmFile(tempPath);
  TerminalControlResume();
}

bool UiModel::Impl::GetMessageAttachmentPath(std::string& p_FilePath, DownloadFileAction p_DownloadFileAction,
                                             bool* p_PhoneOnly)
{
  if (!GetSelectMessageActive()) return false;

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const int messageOffset = m_MessageOffset[profileId][chatId];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];

  if (messageOffset < 0 || messageOffset >= static_cast<int>(messageVec.size())) return false;
  const std::string& msgId = messageVec[messageOffset];
  auto mit = messages.find(msgId);
  if (mit == messages.end())
  {
    LOG_WARNING("error finding message");
    return false;
  }

  if (ProtocolUtil::IsWhatsAppViewOncePhoneOnly(profileId, mit->second))
  {
    if (p_PhoneOnly != nullptr) *p_PhoneOnly = true;
    return false;
  }

  if (mit->second.fileInfo.empty())
  {
    LOG_WARNING("message has no attachment");
    return false;
  }

  FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(mit->second.fileInfo);
  if (UiModel::Impl::IsAttachmentDownloaded(fileInfo))
  {
    p_FilePath = fileInfo.filePath;
    return true;
  }
  else if (UiModel::Impl::IsAttachmentDownloadable(fileInfo))
  {
    DownloadAttachment(profileId, chatId, msgId, fileInfo.fileId, p_DownloadFileAction);
    UpdateHistory();
    LOG_DEBUG("message attachment %s download started", fileInfo.fileId.c_str());
  }

  return false;
}

void UiModel::Impl::OnKeyTranscribe(std::string p_FilePath, std::map<std::string, std::string> p_Context)
{
  if (p_FilePath.empty() && !GetMessageAttachmentPath(p_FilePath, DownloadFileActionTranscribe)) return;
  if (p_Context.empty())
  {
    p_Context["profile"] = m_CurrentChat.first;
    p_Context["chatId"] = m_CurrentChat.second;
    const auto& ids = m_MessageVec[m_CurrentChat.first][m_CurrentChat.second];
    const int offset = m_MessageOffset[m_CurrentChat.first][m_CurrentChat.second];
    if (offset >= 0 && offset < static_cast<int>(ids.size())) p_Context["msgId"] = ids[offset];
  }
  m_PendingTranscription = p_FilePath;
  m_PendingTranscriptionContext = std::move(p_Context);
}

std::string UiModel::Impl::TakePendingTranscription(std::map<std::string, std::string>& p_Context)
{
  if (m_ListDialogActive || m_MessageDialogActive || m_FileListDialogActive) return "";
  const auto path = m_PendingTranscription;
  m_PendingTranscription.clear();
  p_Context = std::move(m_PendingTranscriptionContext);
  return path;
}

void UiModel::Impl::OpenLink(const std::string& p_Url)
{
  static const std::string cmdTemplate = []()
  {
    std::string linkOpenCommand = UiConfig::GetStr("link_open_command");
    if (linkOpenCommand.empty())
    {
#if defined(__APPLE__)
      linkOpenCommand = "open '%1' &";
#else
      linkOpenCommand = "xdg-open >/dev/null 2>&1 '%1' &";
#endif
    }

    return linkOpenCommand;
  }();

  std::string cmd = cmdTemplate;
  StrUtil::ReplaceString(cmd, "%1", StrUtil::EscapeSingleQuote(p_Url));

  RunProgram(cmd);
}

void UiModel::Impl::OpenAttachment(const std::string& p_Path)
{
  static const std::string cmdTemplate = []()
  {
    std::string attachmentOpenCommand = UiConfig::GetStr("attachment_open_command");
    if (attachmentOpenCommand.empty())
    {
#if defined(__APPLE__)
      attachmentOpenCommand = "open '%1' &";
#else
      attachmentOpenCommand = "xdg-open >/dev/null 2>&1 '%1' &";
#endif
    }

    return attachmentOpenCommand;
  }();

  std::string cmd = cmdTemplate;
  StrUtil::ReplaceString(cmd, "%1", StrUtil::EscapeSingleQuote(p_Path));

  RunProgram(cmd);
}

// Used when taking over terminal is disallowed or when output needs to be captured
bool UiModel::Impl::RunCommand(const std::string& p_Cmd, std::string* p_StdOut /*= nullptr*/)
{
  return SysUtil::RunCommand(p_Cmd, p_StdOut);
}

// Used when taking over terminal is allowed
void UiModel::Impl::RunProgram(const std::string& p_Cmd)
{
  bool isBackground = (p_Cmd.back() == '&');

  if (!isBackground)
  {
    TerminalControlPause();
  }

  // run command
  LOG_TRACE("cmd \"%s\" start", p_Cmd.c_str());
  int rv = SysUtil::System(p_Cmd);
  if (rv != 0)
  {
    LOG_WARNING("cmd \"%s\" failed (%d)", p_Cmd.c_str(), rv);
  }

  if (!isBackground)
  {
    TerminalControlResume();
  }
}

void UiModel::Impl::OnKeyOpenLink()
{
  AnyUserKeyInput();

  if (!GetSelectMessageActive()) return;

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const int messageOffset = m_MessageOffset[profileId][chatId];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];

  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end())
  {
    LOG_WARNING("error finding message id");
    return;
  }

  std::string msgId = *it;
  auto mit = messages.find(msgId);
  if (mit == messages.end())
  {
    LOG_WARNING("error finding message");
    return;
  }

  std::vector<std::string> msgUrls = StrUtil::ExtractUrlsFromStr(mit->second.text);
  const std::string linkChatId = mit->second.link;
  if (!linkChatId.empty())
  {
    LOG_DEBUG("create chat %s", linkChatId.c_str());
    std::shared_ptr<CreateChatRequest> createChatRequest = std::make_shared<CreateChatRequest>();
    createChatRequest->userId = linkChatId;
    SendProtocolRequest(profileId, createChatRequest);
    SetSelectMessageActive(false);
  }
  else if (!msgUrls.empty())
  {
    for (const auto& msgUrl : msgUrls)
    {
      LOG_DEBUG("open url %s", msgUrl.c_str());
      OpenLink(msgUrl);
    }
  }
  else
  {
    LOG_WARNING("message does not contain a link");
  }
}

std::string UiModel::Impl::OnKeySaveAttachment(std::string p_FilePath /*= std::string()*/)
{
  AnyUserKeyInput();
  if (p_FilePath.empty())
  {
    // user-triggered call
    if (!GetMessageAttachmentPath(p_FilePath, DownloadFileActionSave)) return "";
  }
  else
  {
    // protocol-triggered call
    LOG_TRACE("download file action save %s", p_FilePath.c_str());
  }

  std::string srcFileName = FileUtil::BaseName(p_FilePath);
  std::string downloadsDir = FileUtil::GetDownloadsDir();
  std::string dstFileName = srcFileName;
  int i = 1;
  while (FileUtil::Exists(downloadsDir + "/" + dstFileName))
  {
    dstFileName = FileUtil::RemoveFileExt(srcFileName) + "_" + std::to_string(i++) +
      FileUtil::GetFileExt(srcFileName);
  }

  std::string dstFilePath = downloadsDir + "/" + dstFileName;
  FileUtil::CopyFile(p_FilePath, dstFilePath);
  return dstFilePath;
}

void UiModel::Impl::TransferFile(const std::vector<std::string>& p_FilePaths)
{
  AnyUserKeyInput();

  if (!p_FilePaths.empty())
  {
    std::string profileId = m_CurrentChat.first;
    std::string chatId = m_CurrentChat.second;

    for (auto it = p_FilePaths.begin(); it != p_FilePaths.end(); ++it)
    {
      const std::string& filePath = *it;

      FileInfo fileInfo;
      fileInfo.filePath = filePath;
      fileInfo.fileType = FileUtil::GetMimeType(filePath);

      std::shared_ptr<SendMessageRequest> sendMessageRequest =
        std::make_shared<SendMessageRequest>();
      sendMessageRequest->chatId = chatId;
      sendMessageRequest->chatMessage.fileInfo = ProtocolUtil::FileInfoToHex(fileInfo);

      static const bool transferSendCaption = UiConfig::GetBool("transfer_send_caption");
      if (transferSendCaption)
      {
        // add caption to first file
        if (it == p_FilePaths.begin())
        {
          std::wstring& entryStr = m_EntryStr[profileId][chatId];
          int& entryPos = m_EntryPos[profileId][chatId];

          sendMessageRequest->chatMessage.text = EntryStrToSendStr(entryStr);

          entryStr.clear();
          entryPos = 0;

          UpdateEntry();
        }
      }

      if (GetSelectMessageActive())
      {
        // add quote for first file
        if (it == p_FilePaths.begin())
        {
          AddQuoteFromSelectedMessage(sendMessageRequest->chatMessage);
          SetSelectMessageActive(false);
        }
      }

      SendProtocolRequest(profileId, sendMessageRequest);
    }
  }

  ReinitView();
  ResetMessageOffset();
  SetHistoryInteraction(true);
}

void UiModel::Impl::InsertEmoji(const std::wstring& p_Emoji)
{
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  int& entryPos = m_EntryPos[profileId][chatId];
  std::wstring& entryStr = m_EntryStr[profileId][chatId];

  entryStr.insert(entryPos, p_Emoji);
  entryPos += p_Emoji.size();

  if (m_View->GetEmojiEnabled() && (StrUtil::WStringWidth(p_Emoji) > 1))
  {
    entryStr.insert(entryPos, std::wstring(1, (wchar_t)EMOJI_PAD));
    entryPos += 1;
  }

  SetTyping(profileId, chatId, true);
  UpdateEntry();

  ReinitView();
}

void UiModel::Impl::InsertText(const std::wstring& p_Text)
{
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  int& entryPos = m_EntryPos[profileId][chatId];
  std::wstring& entryStr = m_EntryStr[profileId][chatId];

  entryStr.insert(entryPos, p_Text);
  entryPos += p_Text.size();

  SetTyping(profileId, chatId, true);
  UpdateEntry();

  ReinitView();
}

void UiModel::Impl::ReplaceDraft(const std::string& p_Text)
{
  SetEditMessageActive(false);
  std::string text = p_Text;
  SanitizeEntryStr(text);
  const auto entry = StrUtil::ToWString(text);
  if (GetEntryStr() != entry)
  {
    GetEntryStr() = entry;
    GetEntryPos() = static_cast<int>(entry.size());
  }
  UpdateEntry();
}

void UiModel::Impl::RequestGroupMembers(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  auto it = m_GroupMembers.find(p_ProfileId);
  if (it != m_GroupMembers.end() && it->second.count(p_ChatId))
  {
    return;
  }

  auto pit = m_Protocols.find(p_ProfileId);
  if (pit != m_Protocols.end())
  {
    auto request = std::make_shared<GetGroupMembersRequest>();
    request->chatId = p_ChatId;
    pit->second->SendRequest(request);
  }
}

std::vector<std::string> UiModel::Impl::GetGroupMembers(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  auto it = m_GroupMembers.find(p_ProfileId);
  if (it != m_GroupMembers.end())
  {
    auto it2 = it->second.find(p_ChatId);
    if (it2 != it->second.end())
    {
      return it2->second;
    }
  }
  // Fallback: synchronous fetch from MessageCache (member IDs + contact names)
  std::vector<ContactInfo> contactInfos = MessageCache::FetchGroupMembersSync(p_ProfileId, p_ChatId);
  if (!contactInfos.empty())
  {
    std::vector<std::string> memberIds;
    for (const auto& ci : contactInfos)
    {
      memberIds.push_back(ci.id);
      if (!ci.name.empty() && m_ContactInfos[p_ProfileId].find(ci.id) == m_ContactInfos[p_ProfileId].end())
      {
        m_ContactInfos[p_ProfileId][ci.id] = ci;
      }
    }
    m_GroupMembers[p_ProfileId][p_ChatId] = memberIds;
    m_GroupMembersUpdateTime = TimeUtil::GetCurrentTimeMSec();
    return memberIds;
  }
  return std::vector<std::string>();
}

bool UiModel::Impl::GetChatInfoIsGroup(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  auto it = m_Protocols.find(p_ProfileId);
  if (it != m_Protocols.end())
  {
    return it->second->IsGroupChat(p_ChatId);
  }
  return false;
}

std::map<std::string, std::string> UiModel::Impl::ParseMentions(const std::string& p_ProfileId,
                                                                const std::string& p_ChatId,
                                                                const std::string& p_Text)
{
  std::map<std::string, std::string> mentions;

  std::vector<std::string> memberIds = GetGroupMembers(p_ProfileId, p_ChatId);
  if (memberIds.empty()) return mentions;

  // Build name -> memberId map
  std::map<std::string, std::string> nameMemberMap;
  for (const auto& memberId : memberIds)
  {
    auto cit = m_ContactInfos.find(p_ProfileId);
    if (cit != m_ContactInfos.end())
    {
      auto cit2 = cit->second.find(memberId);
      if (cit2 != cit->second.end())
      {
        if (!cit2->second.name.empty()) nameMemberMap[cit2->second.name] = memberId;
        const auto name = GetContactListName(p_ProfileId, memberId, false, true);
        if (!name.empty()) nameMemberMap[name] = memberId;
      }
    }
  }

  if (nameMemberMap.empty()) return mentions;

  // Scan text for @[Name With Spaces] and @Name patterns
  size_t pos = 0;
  while (pos < p_Text.size())
  {
    if (p_Text[pos] == '@')
    {
      if ((pos + 1 < p_Text.size()) && p_Text[pos + 1] == '[')
      {
        // Bracket-quoted mention: @[Name With Spaces]
        size_t closePos = p_Text.find(']', pos + 2);
        if (closePos != std::string::npos)
        {
          std::string name = p_Text.substr(pos + 2, closePos - pos - 2);
          auto it = nameMemberMap.find(name);
          if (it != nameMemberMap.end())
          {
            mentions[name] = it->second;
          }
          pos = closePos + 1;
          continue;
        }
      }

      // Simple mention: @Word
      size_t end = pos + 1;
      while (end < p_Text.size() && p_Text[end] != ' ' && p_Text[end] != '\n' &&
             p_Text[end] != '\t' && p_Text[end] != '@')
      {
        ++end;
      }

      if (end > pos + 1)
      {
        std::string name = p_Text.substr(pos + 1, end - pos - 1);
        auto it = nameMemberMap.find(name);
        if (it == nameMemberMap.end())
        {
          // Trim trailing punctuation (e.g. @Name, or @Name.) and retry
          while (!name.empty() && (name.back() == '.' || name.back() == ',' ||
                                   name.back() == '!' || name.back() == '?' ||
                                   name.back() == ':' || name.back() == ';'))
          {
            name.pop_back();
          }
          it = nameMemberMap.find(name);
        }
        if (it != nameMemberMap.end())
        {
          mentions[name] = it->second;
        }
      }

      pos = end;
    }
    else
    {
      ++pos;
    }
  }

  return mentions;
}

void UiModel::Impl::OpenCreateChat(const std::pair<std::string, std::string>& p_Chat)
{
  std::string profileId = p_Chat.first;
  std::string userId = p_Chat.second;

  LOG_TRACE("selected %s contact %s", profileId.c_str(), userId.c_str());

  std::unordered_map<std::string, ChatInfo>& profileChatInfos = m_ChatInfos[profileId];
  if (profileChatInfos.count(userId))
  {
    if (profileChatInfos[userId].isArchived)
    {
      std::shared_ptr<ArchiveChatRequest> archiveChatRequest = std::make_shared<ArchiveChatRequest>();
      archiveChatRequest->chatId = userId;
      archiveChatRequest->isArchived = false;
      SendProtocolRequest(profileId, archiveChatRequest);
    }

    m_CurrentChatIndex = 0;
    m_CurrentChat.first = profileId;
    m_CurrentChat.second = userId;
    SortChats();
    OnCurrentChatChanged();
    SetSelectMessageActive(false);
  }
  else
  {
    LOG_TRACE("create chat %s", userId.c_str());
    std::shared_ptr<CreateChatRequest> createChatRequest = std::make_shared<CreateChatRequest>();
    createChatRequest->userId = userId;
    SendProtocolRequest(profileId, createChatRequest);
  }

  ReinitView();
}

void UiModel::Impl::FetchCachedMessage(const std::string& p_ProfileId, const std::string& p_ChatId,
                                       const std::string& p_MsgId)
{
  static std::map<std::string, std::map<std::string, std::set<std::string>>> fetchedCache;
  std::set<std::string>& msgIdFetchedCache = fetchedCache[p_ProfileId][p_ChatId];
  if (msgIdFetchedCache.find(p_MsgId) != msgIdFetchedCache.end())
  {
    return;
  }
  else
  {
    std::shared_ptr<GetMessageRequest> getMessageRequest = std::make_shared<GetMessageRequest>();
    getMessageRequest->chatId = p_ChatId;
    getMessageRequest->msgId = p_MsgId;
    getMessageRequest->cached = true;
    LOG_TRACE("request message %s in %s", p_MsgId.c_str(), p_ChatId.c_str());
    SendProtocolRequest(p_ProfileId, getMessageRequest);

    msgIdFetchedCache.insert(p_MsgId);
  }
}

void UiModel::Impl::MessageHandler(std::shared_ptr<ServiceMessage> p_ServiceMessage)
{
  const std::string profileId = p_ServiceMessage->profileId;
  switch (p_ServiceMessage->GetMessageType())
  {
    case ConnectNotifyType:
      {
        std::shared_ptr<ConnectNotify> connectNotify = std::static_pointer_cast<ConnectNotify>(p_ServiceMessage);
        LOG_TRACE("connect notify %d", connectNotify->success);
        if (connectNotify->isReconnect)
        {
          if (connectNotify->success)
          {
            SetStatusOnline(profileId, AnnounceOnline(profileId));
          }
          break;
        }
        if (!HasProtocolFeature(profileId, FeatureAutoGetChatsOnLogin))
        {
          std::shared_ptr<GetChatsRequest> getChatsRequest = std::make_shared<GetChatsRequest>();
          LOG_TRACE("get chats");
          SendProtocolRequest(profileId, getChatsRequest);
        }

        if (!HasProtocolFeature(profileId, FeatureAutoGetContactsOnLogin))
        {
          std::shared_ptr<GetContactsRequest> getContactsRequest = std::make_shared<GetContactsRequest>();
          LOG_TRACE("get contacts");
          SendProtocolRequest(profileId, getContactsRequest);
        }

        if (connectNotify->success)
        {
          SetStatusOnline(profileId, AnnounceOnline(profileId));
        }

        m_ConnectTime[profileId] = TimeUtil::GetCurrentTimeMSec();
        LOG_TRACE("connect time %lld", m_ConnectTime[profileId]);
      }
      break;

    case NewContactsNotifyType:
      {
        std::shared_ptr<NewContactsNotify> newContactsNotify = std::static_pointer_cast<NewContactsNotify>(
          p_ServiceMessage);
        const bool fullSync = newContactsNotify->fullSync;
        if (fullSync)
        {
          m_ContactInfos[profileId].clear();
        }

        const std::vector<ContactInfo>& contactInfos = newContactsNotify->contactInfos;
        for (auto& contactInfo : contactInfos)
        {
          LOG_TRACE("NewContacts %s", contactInfo.id.c_str());
          m_ContactInfos[profileId][contactInfo.id] = contactInfo;
        }

        m_ContactInfosUpdateTime = TimeUtil::GetCurrentTimeMSec();

        UpdateList();
        UpdateStatus();
        UpdateHistory();
      }
      break;

    case NewChatsNotifyType:
      {
        std::shared_ptr<NewChatsNotify> newChatsNotify = std::static_pointer_cast<NewChatsNotify>(p_ServiceMessage);
        if (newChatsNotify->success)
        {
          LOG_TRACE("new chats %d", newChatsNotify->chatInfos.size());
          for (auto& chatInfo : newChatsNotify->chatInfos)
          {
            LOG_TRACE("new chats %s", chatInfo.id.c_str());
            if (IsChatForceHidden(chatInfo.id)) continue;

            if (IsChatForceMuted(chatInfo.id))
            {
              chatInfo.isMuted = true;
            }

            m_ChatInfos[profileId][chatInfo.id] = chatInfo;

            if (chatInfo.isArchived)
              m_Notifications.RemoveChat({profileId, chatInfo.id});
            else if (chatInfo.isMuted && !UiConfig::GetBool("muted_notify_unread"))
              m_Notifications.RemoveChat({profileId, chatInfo.id}, true /*preserveMentions*/);

            if (chatInfo.isArchived || m_LeftChats[profileId].count(chatInfo.id)) continue;

            for (const auto& message : m_Messages[profileId][chatInfo.id])
              QueueTerminalNotification(profileId, chatInfo.id, message.second);

            if (m_ChatSet[profileId].insert(chatInfo.id).second)
            {
              m_ChatVec.push_back(std::make_pair(profileId, chatInfo.id));
            }

            UpdateChatInfoLastMessageTime(profileId, chatInfo.id);
            UpdateChatInfoIsUnread(profileId, chatInfo.id);
          }

          SortChats();
          UpdateList();
          UpdateStatus();
        }
      }
      break;

    case NewMessagesNotifyType:
      {
        std::shared_ptr<NewMessagesNotify> newMessagesNotify = std::static_pointer_cast<NewMessagesNotify>(
          p_ServiceMessage);
        if (newMessagesNotify->success)
        {
          bool hasNewMessage = false;
          const std::string& chatId = newMessagesNotify->chatId;
          const bool historical = newMessagesNotify->historical;
          if (IsChatForceHidden(chatId)) return;
          if (m_LeftChats[profileId].count(chatId)) return;
          if (!historical && m_ChatInfos[profileId].count(chatId) && m_ChatInfos[profileId][chatId].isArchived) return;

          std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
          std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
          const std::vector<ChatMessage>& chatMessages = newMessagesNotify->chatMessages;
          const std::string& fromMsgId = newMessagesNotify->fromMsgId;

          if (!newMessagesNotify->cached)
          {
            LOG_TRACE("new messages %s count %d from %s", chatId.c_str(), chatMessages.size(), fromMsgId.c_str());
          }
          else
          {
            LOG_TRACE("new cached messages %s count %d from %s", chatId.c_str(), chatMessages.size(),
                      fromMsgId.c_str());
          }

          std::string& oldestMessageId = m_OldestMessageId[profileId][chatId];
          int64_t& oldestMessageTime = m_OldestMessageTime[profileId][chatId];

          if (!historical && !newMessagesNotify->cached)
          {
            // A sent message ends its sender's typing; WhatsApp often omits
            // the explicit paused event.
            bool typingCleared = false;
            for (const auto& incoming : chatMessages)
            {
              if (!incoming.isOutgoing) typingCleared |= ClearTyping(profileId, chatId, incoming.senderId);
            }
            if (typingCleared) UpdateStatus();
          }

          std::set<std::string> deletionCandidates;
          for (const auto& incoming : chatMessages)
          {
            const auto previous = messages.find(incoming.id);
            if (!incoming.isDeleted && (previous == messages.end() || !previous->second.isDeleted))
              deletionCandidates.insert(incoming.id);
          }
          // One cache lookup per batch also covers history evicted from the UI.
          const auto deleted = MessageCache::GetDeletedMessageOverlays(profileId, chatId, deletionCandidates);
          for (auto chatMessage : chatMessages)
          {
            const auto previous = messages.find(chatMessage.id);
            if (previous != messages.end() && previous->second.isDeleted && !chatMessage.isDeleted)
              continue; // Stale provider/cache history must not revive a retained deletion.

            const auto overlay = deleted.find(chatMessage.id);
            if (!chatMessage.isDeleted && overlay != deleted.end())
            {
              chatMessage.isDeleted = true;
              chatMessage.isRead = overlay->second.isRead;
              chatMessage.text = overlay->second.text;
              chatMessage.fileInfo = overlay->second.fileInfo;
            }

            if (previous != messages.end())
            {
              CacheUtil::PreserveEditedContent(previous->second, chatMessage);
              if (newMessagesNotify->contentUpdate)
              {
                chatMessage.isRead = previous->second.isRead;
                chatMessage.timeSent = previous->second.timeSent;
              }
            }

            if (historical && previous != messages.end())
            {
              // A partial phone snapshot is not newer read/download state than
              // the live UI, even when its cache write happened first.
              if (!chatMessage.isDeleted) chatMessage.isRead = previous->second.isRead;
              chatMessage.timeSent = previous->second.timeSent;
              if (!chatMessage.isDeleted && !previous->second.fileInfo.empty())
                chatMessage.fileInfo = previous->second.fileInfo;
            }
            if (!historical)
            {
              if (!chatMessage.isOutgoing && m_Notifications.IsRead({profileId, chatId}, chatMessage.id))
                chatMessage.isRead = true;
              if (!chatMessage.isOutgoing && chatMessage.isRead)
                m_Notifications.Read({profileId, chatId}, chatMessage.id, "", chatMessage.timeSent);
            }
            hasNewMessage = true;
            if (messages.insert({ chatMessage.id, chatMessage }).second)
            {
              messageVec.push_back(chatMessage.id);
            }
            else
            {
              messages[chatMessage.id] = chatMessage;
            }

            if (!historical) QueueTerminalNotification(profileId, chatId, chatMessage);

            if (newMessagesNotify->sequence)
            {
              int64_t messageTime = chatMessage.timeSent;
              if ((messageTime < oldestMessageTime) || (oldestMessageTime == 0))
              {
                oldestMessageTime = messageTime;
                oldestMessageId = chatMessage.id;
                LOG_TRACE("oldest %s at %lld", oldestMessageId.c_str(), oldestMessageTime);
              }
            }
          }

          if (hasNewMessage)
          {
            std::string currentMessageId;
            int& messageOffset = m_MessageOffset[profileId][chatId];
            if ((profileId == m_CurrentChat.first) && (chatId == m_CurrentChat.second))
            {
              if (GetSelectMessageActive() && (messageOffset < (int)messageVec.size()))
              {
                currentMessageId = messageVec[messageOffset];
              }
            }

            // *INDENT-OFF*
            std::sort(messageVec.begin(), messageVec.end(),
                      [&](const std::string& lhs, const std::string& rhs) -> bool
            {
              return messages.at(lhs).timeSent > messages.at(rhs).timeSent;
            });
            // *INDENT-ON*

            if ((profileId == m_CurrentChat.first) && (chatId == m_CurrentChat.second))
            {
              if (!currentMessageId.empty())
              {
                auto it = std::find(messageVec.begin(), messageVec.end(), currentMessageId);
                if (it != messageVec.end())
                {
                  messageOffset = it - messageVec.begin();
                }
              }

              if (!historical && !newMessagesNotify->cached)
              {
                RequestMessagesCurrentChat();
              }

              UpdateHistory();
            }

            if (!historical) SetHistoryInteraction(false);
          }

          if (!historical)
          {
            const std::pair<std::string, std::string>& nextChat = GetNextChat();
            if ((profileId == nextChat.first) && (chatId == nextChat.second))
            {
              if (!newMessagesNotify->cached)
              {
                RequestMessagesNextChat();
              }
            }

            std::unordered_map<std::string, ChatInfo>& chatInfos = m_ChatInfos[profileId];
            if (!chatInfos.count(chatId))
            {
              LOG_TRACE("new message in unknown chat, get chat %s", chatId.c_str());
              std::shared_ptr<GetChatsRequest> getChatsRequest = std::make_shared<GetChatsRequest>();
              getChatsRequest->chatIds.insert(chatId);
              SendProtocolRequest(profileId, getChatsRequest);
            }

            UpdateChatInfoLastMessageTime(profileId, chatId);
            UpdateChatInfoIsUnread(profileId, chatId);
            SortChats();
            UpdateList();
            HomeFetchNext(profileId, chatId, (int)chatMessages.size());
          }
        }
      }
      break;

    case SendMessageNotifyType:
      {
        std::shared_ptr<SendMessageNotify> sendMessageNotify = std::static_pointer_cast<SendMessageNotify>(
          p_ServiceMessage);
        LOG_TRACE(sendMessageNotify->success ? "send ok" : "send failed");
      }
      break;

    case MarkMessageReadNotifyType:
      {
        std::shared_ptr<MarkMessageReadNotify> markMessageReadNotify = std::static_pointer_cast<MarkMessageReadNotify>(
          p_ServiceMessage);
        LOG_TRACE(markMessageReadNotify->success ? "mark read ok" : "mark read failed");
        if (markMessageReadNotify->success)
          m_Notifications.Read({profileId, markMessageReadNotify->chatId}, markMessageReadNotify->msgId);
      }
      break;

    case DeleteMessageNotifyType:
      {
        std::shared_ptr<DeleteMessageNotify> deleteMessageNotify = std::static_pointer_cast<DeleteMessageNotify>(
          p_ServiceMessage);
        LOG_TRACE(deleteMessageNotify->success ? "delete ok" : "delete failed");
        if (deleteMessageNotify->success)
        {
          std::string chatId = deleteMessageNotify->chatId;
          std::string msgId = deleteMessageNotify->msgId;

          m_Notifications.Remove({profileId, chatId}, msgId);

          std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
          messageVec.erase(std::remove(messageVec.begin(), messageVec.end(), msgId), messageVec.end());

          std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
          messages.erase(msgId);

          if (GetSelectMessageActive())
          {
            int& messageOffset = m_MessageOffset[profileId][chatId];
            if (messageVec.empty())
            {
              messageOffset = 0;
              SetSelectMessageActive(false);
            }
            else
            {
              if ((messageOffset + 1) > (int)messageVec.size())
              {
                messageOffset = (int)messageVec.size() - 1;
              }
            }
          }

          UpdateChatInfoLastMessageTime(profileId, chatId);
          UpdateChatInfoIsUnread(profileId, chatId);
          SortChats();
          UpdateList();
          UpdateHistory();
        }
      }
      break;

    case SendTypingNotifyType:
      {
        std::shared_ptr<SendTypingNotify> sendTypingNotify =
          std::static_pointer_cast<SendTypingNotify>(p_ServiceMessage);
        LOG_TRACE(sendTypingNotify->success ? "send typing ok" : "send typing failed");
      }
      break;

    case SetStatusNotifyType:
      {
        std::shared_ptr<SetStatusNotify> setStatusNotify = std::static_pointer_cast<SetStatusNotify>(p_ServiceMessage);
        LOG_TRACE(setStatusNotify->success ? "set status ok" : "set status failed");
        if (setStatusNotify->success && setStatusNotify->isOnline &&
            m_NextPresenceAvailabilityMs.count(profileId) &&
            UiConfig::GetNum("presence_poll_enabled") != 0 && GetPresencePollCount(profileId) > 0)
        {
          LOG_TRACE("renew presence subscriptions after available: %s", profileId.c_str());
          m_PresencePoller.RefreshSubscriptions(profileId);
        }
      }
      break;

    case NewMessageStatusNotifyType:
      {
        std::shared_ptr<NewMessageStatusNotify> newMessageStatusNotify =
          std::static_pointer_cast<NewMessageStatusNotify>(p_ServiceMessage);
        std::string chatId = newMessageStatusNotify->chatId;
        std::string msgId = newMessageStatusNotify->msgId;
        bool isRead = newMessageStatusNotify->isRead;
        LOG_TRACE("new read status %s is %s", msgId.c_str(), (isRead ? "read" : "unread"));
        const auto terminalBellChat = std::make_pair(profileId, chatId);
        const std::string& readThroughId = newMessageStatusNotify->readThroughId;
        if (isRead)
        {
          m_Notifications.Read(terminalBellChat, msgId, readThroughId);
          LOG_DEBUG("notification read: pending chats %zu", m_Notifications.PendingChats());
        }
        std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
        if (msgId.empty())
        {
          for (auto& messageEntry : messages)
          {
            ChatMessage& message = messageEntry.second;
            if (!message.isOutgoing && (readThroughId.empty() ||
                message.id.size() < readThroughId.size() ||
                (message.id.size() == readThroughId.size() && message.id <= readThroughId)))
            {
              message.isRead = isRead;
              if (isRead) m_Notifications.Read({profileId, chatId}, message.id);
            }
          }
        }
        else
        {
          auto mit = messages.find(msgId);
          if (mit != messages.end())
          {
            mit->second.isRead = isRead;
          }
        }

        UpdateChatInfoIsUnread(profileId, chatId);
        UpdateHistory();
        UpdateList();
      }
      break;

    case NewMessageIsPinnedNotifyType:
      {
        std::shared_ptr<NewMessageIsPinnedNotify> newMessageIsPinnedNotify =
          std::static_pointer_cast<NewMessageIsPinnedNotify>(p_ServiceMessage);
        std::string chatId = newMessageIsPinnedNotify->chatId;
        std::string msgId = newMessageIsPinnedNotify->msgId;
        bool isPinned = newMessageIsPinnedNotify->isPinned;
        LOG_TRACE("new pin status %s is %s", msgId.c_str(), (isPinned ? "pinned" : "unpinned"));
        std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
        auto mit = messages.find(msgId);
        if (mit != messages.end())
        {
          mit->second.isPinned = isPinned;
        }

        UpdateHistory();
      }
      break;

    case NewMessageFileNotifyType:
      {
        std::shared_ptr<NewMessageFileNotify> newMessageFileNotify = std::static_pointer_cast<NewMessageFileNotify>(
          p_ServiceMessage);
        std::string chatId = newMessageFileNotify->chatId;
        std::string msgId = newMessageFileNotify->msgId;
        std::string fileInfoStr = newMessageFileNotify->fileInfo;
        DownloadFileAction downloadFileAction = newMessageFileNotify->downloadFileAction;
        LOG_TRACE("new file info for %s is %s", msgId.c_str(), fileInfoStr.c_str());
        std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
        auto mit = messages.find(msgId);
        std::vector<ChatMessage> cachedMessages;
        const ChatMessage* previous = mit != messages.end() ? &mit->second : nullptr;
        if (!previous && MessageCache::GetOneMessage(profileId, chatId, msgId, cachedMessages))
          previous = &cachedMessages.front();
        // A redacted deletion has deliberately removed its attachment. Late
        // downloads must not restore it or open/save/transcribe it as a side effect.
        if (previous && previous->isDeleted && previous->fileInfo.empty()) break;
        if (mit != messages.end())
        {
          mit->second.fileInfo = fileInfoStr;
        }

        // MessageCache receives this notification separately. Avoid any UI
        // redraw that could mark a currently selected message as read.
        if (downloadFileAction == DownloadFileActionCacheOnly) break;

        if (downloadFileAction == DownloadFileActionOpen)
        {
          FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(fileInfoStr);
          if (UiModel::Impl::IsAttachmentDownloaded(fileInfo))
          {
            OpenAttachment(fileInfo.filePath);
          }
        }
        else if (downloadFileAction == DownloadFileActionSave)
        {
          FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(fileInfoStr);
          if (!fileInfo.filePath.empty())
          {
            OnKeySaveAttachment(fileInfo.filePath);
          }
        }
        else if (downloadFileAction == DownloadFileActionTranscribe)
        {
          FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(fileInfoStr);
          if (UiModel::Impl::IsAttachmentDownloaded(fileInfo))
            OnKeyTranscribe(fileInfo.filePath, {{"profile", profileId}, {"chatId", chatId}, {"msgId", msgId}});
        }

        UpdateHistory();
      }
      break;

    case NewMessageReactionsNotifyType:
      {
        std::shared_ptr<NewMessageReactionsNotify> newMessageReactionsNotify =
          std::static_pointer_cast<NewMessageReactionsNotify>(p_ServiceMessage);
        if (!newMessageReactionsNotify->reactions.needConsolidationWithCache)
        {
          std::string chatId = newMessageReactionsNotify->chatId;
          std::string msgId = newMessageReactionsNotify->msgId;

          LOG_TRACE("new reactions for %s in %s count %d", msgId.c_str(), chatId.c_str(),
                    newMessageReactionsNotify->reactions.emojiCounts.size());
          std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
          auto mit = messages.find(msgId);
          if (mit != messages.end())
          {
            mit->second.reactions = newMessageReactionsNotify->reactions;
          }

          UpdateHistory();
        }
      }
      break;

    case ReceiveTypingNotifyType:
      {
        std::shared_ptr<ReceiveTypingNotify> receiveTypingNotify = std::static_pointer_cast<ReceiveTypingNotify>(
          p_ServiceMessage);
        bool isTyping = receiveTypingNotify->isTyping;
        std::string chatId = receiveTypingNotify->chatId;
        std::string userId = receiveTypingNotify->userId;
        LOG_TRACE("received user %s in chat %s is %s", userId.c_str(), chatId.c_str(), (isTyping ? "typing" : "idle"));
        if (isTyping)
        {
          m_UsersTyping[profileId][chatId].insert(userId);
          m_TypingSeenMs[std::make_tuple(profileId, chatId, userId)] = SteadyTimeMSec();
        }
        else
        {
          ClearTyping(profileId, chatId, userId);
        }
        UpdateStatus();
      }
      break;

    case ReceiveStatusNotifyType:
      {
        std::shared_ptr<ReceiveStatusNotify> receiveStatusNotify = std::static_pointer_cast<ReceiveStatusNotify>(
          p_ServiceMessage);
        std::string userId = receiveStatusNotify->userId;
        std::string aliasId = receiveStatusNotify->aliasId;
        if (!aliasId.empty())
        {
          auto& phone = m_PresenceAliasPhones[profileId][aliasId];
          const auto number = userId.substr(0, userId.find('@'));
          if (phone != number)
          {
            phone = number;
            m_NextPresenceSelectionMs = 0;
          }
        }
        else if (PresenceContacts::Service(profileId) == "WhatsApp" && HasIdSuffix(userId, "@lid"))
        {
          const auto phone = PresenceContacts::Phone(GetPresenceContactPhone(profileId, userId));
          if (!phone.empty())
          {
            aliasId = userId;
            userId = phone + "@s.whatsapp.net";
          }
        }
        bool isOnline = receiveStatusNotify->isOnline;
        int64_t timeSeen = receiveStatusNotify->timeSeen;
        bool recently = receiveStatusNotify->recently;
        LOG_TRACE("received user %s is %s seen %lld", userId.c_str(),
                  (isOnline ? "online" : "away"), timeSeen);
        auto updateUserStatus = [&](const std::string& id)
        {
          m_UserOnline[profileId][id] = isOnline;
          m_UserRecently[profileId][id] = recently;
          if (timeSeen != -1)
          {
            m_UserTimeSeen[profileId][id] = timeSeen;
          }
          else if (!isOnline)
          {
            // A hidden timestamp must invalidate the last shared value.
            m_UserTimeSeen[profileId].erase(id);
          }
        };
        updateUserStatus(userId);
        if (!aliasId.empty()) updateUserStatus(aliasId);
        if (UiConfig::GetNum("presence_poll_enabled") != 0 && GetPresencePollCount(profileId) > 0)
        {
          m_PresencePoller.RecordStatus(SteadyTimeMSec(), TimeUtil::GetCurrentTimeMSec(),
                                        profileId, userId, isOnline, timeSeen, recently, aliasId);
        }
        UpdateStatus();
      }
      break;

    case CreateChatNotifyType:
      {
        std::shared_ptr<CreateChatNotify> createChatNotify =
          std::static_pointer_cast<CreateChatNotify>(p_ServiceMessage);
        if (createChatNotify->success)
        {
          const ChatInfo& chatInfo = createChatNotify->chatInfo;
          LOG_TRACE("chat created %s", chatInfo.id.c_str());

          m_ChatInfos[profileId][chatInfo.id] = chatInfo;
          if (m_ChatSet[profileId].insert(chatInfo.id).second)
          {
            m_ChatVec.push_back(std::make_pair(profileId, chatInfo.id));
          }

          m_CurrentChatIndex = 0;
          m_CurrentChat.first = profileId;
          m_CurrentChat.second = chatInfo.id;
          SortChats();
          OnCurrentChatChanged();
          SetSelectMessageActive(false);
        }
      }
      break;

    case DeleteChatNotifyType:
      {
        std::shared_ptr<DeleteChatNotify> deleteChatNotify = std::static_pointer_cast<DeleteChatNotify>(
          p_ServiceMessage);
        if (deleteChatNotify->success)
        {
          std::string chatId = deleteChatNotify->chatId;
          m_Notifications.Read({profileId, chatId}, "");
          LOG_TRACE("chat deleted %s", chatId.c_str());

          for (auto it = m_ChatVec.begin(); it != m_ChatVec.end(); /* incremented in loop */)
          {
            if ((it->first == profileId) && (it->second == chatId))
            {
              m_ChatSet[profileId].erase(it->second);
              it = m_ChatVec.erase(it);
            }
            else
            {
              ++it;
            }
          }

          m_ChatInfos[profileId].erase(chatId);

          if ((m_CurrentChat.first == profileId) && (m_CurrentChat.second == chatId))
          {
            m_CurrentChat = m_ChatVec.at(NumUtil::Bound(0, m_CurrentChatIndex, ((int)m_ChatVec.size() - 1)));
            SortChats();
            OnCurrentChatChanged();
            SetSelectMessageActive(false);
          }
          else
          {
            SortChats();
            OnCurrentChatChanged();
          }
        }
      }
      break;

    case UpdateMuteNotifyType:
      {
        std::shared_ptr<UpdateMuteNotify> updateMuteNotify = std::static_pointer_cast<UpdateMuteNotify>(
          p_ServiceMessage);
        bool isMuted = updateMuteNotify->isMuted;
        std::string chatId = updateMuteNotify->chatId;
        LOG_TRACE("mute notify %s is %s", chatId.c_str(), (isMuted ? "muted" : "unmuted"));
        if (!m_ChatInfos[profileId].count(chatId))
        {
          // Channel browsing can learn authoritative mute state before a
          // channel enters the chat list. Keep only that metadata so a later
          // explicit Open chat does not invent an unmuted default.
          const std::string suffix = "@newsletter";
          if (profileId.rfind("WhatsApp", 0) == 0 && chatId.size() > suffix.size() &&
              chatId.compare(chatId.size() - suffix.size(), suffix.size(), suffix) == 0)
          {
            auto& info = m_ChatInfos[profileId][chatId];
            info.id = chatId; info.isMuted = isMuted;
          }
          break;
        }

        m_ChatInfos[profileId][chatId].isMuted = isMuted;
        if (isMuted && !UiConfig::GetBool("muted_notify_unread"))
          m_Notifications.RemoveChat({profileId, chatId}, true /*preserveMentions*/);
        UpdateChatInfoLastMessageTime(profileId, chatId);
        SortChats();
        UpdateList();
        UpdateStatus();
      }
      break;

    case UpdatePinNotifyType:
      {
        std::shared_ptr<UpdatePinNotify> updatePinNotify = std::static_pointer_cast<UpdatePinNotify>(
          p_ServiceMessage);
        std::string chatId = updatePinNotify->chatId;
        bool isPinned = updatePinNotify->isPinned;
        int64_t lastMessageTime = updatePinNotify->timePinned;
        LOG_TRACE("pin notify %s is %s", chatId.c_str(), (isPinned ? "pinned" : "unpinned"));
        if (!m_ChatInfos[profileId].count(chatId)) break;

        m_ChatInfos[profileId][chatId].isPinned = isPinned;
        if (isPinned)
        {
          m_ChatInfos[profileId][chatId].lastMessageTime = lastMessageTime;
        }
        UpdateChatInfoLastMessageTime(profileId, chatId);
        SortChats();
        UpdateList();
        UpdateStatus();
      }
      break;

    case UpdateMembershipNotifyType:
      {
        auto notify = std::static_pointer_cast<UpdateMembershipNotify>(p_ServiceMessage);
        const auto chat = std::make_pair(profileId, notify->chatId);
        if (!notify->isMember)
        {
          m_LeftChats[profileId].insert(notify->chatId);
          m_Notifications.RemoveChat(chat);
        }
        else
        {
          const bool rejoined = m_LeftChats[profileId].erase(notify->chatId) != 0;
          auto info = m_ChatInfos[profileId].find(notify->chatId);
          if (rejoined && info != m_ChatInfos[profileId].end() && !info->second.isArchived &&
              !IsChatForceHidden(notify->chatId) && m_ChatSet[profileId].insert(notify->chatId).second)
            m_ChatVec.push_back(chat);
        }
        SortChats();
        UpdateList();
        UpdateStatus();
        UpdateHistory();
      }
      break;

    case UpdateArchivedNotifyType:
      {
        std::shared_ptr<UpdateArchivedNotify> updateArchivedNotify = std::static_pointer_cast<UpdateArchivedNotify>(
          p_ServiceMessage);
        std::string chatId = updateArchivedNotify->chatId;
        bool isArchived = updateArchivedNotify->isArchived;
        LOG_TRACE("archived notify %s is %s", chatId.c_str(), (isArchived ? "archived" : "unarchived"));
        if (!m_ChatInfos[profileId].count(chatId)) break;

        m_ChatInfos[profileId][chatId].isArchived = isArchived;
        if (isArchived)
        {
          m_Notifications.RemoveChat({profileId, chatId});
          m_ChatSet[profileId].erase(chatId);
          m_ChatVec.erase(
            std::remove(m_ChatVec.begin(), m_ChatVec.end(), std::make_pair(profileId, chatId)),
            m_ChatVec.end());

          if ((m_CurrentChat.first == profileId) && (m_CurrentChat.second == chatId))
          {
            if (!m_ChatVec.empty())
            {
              m_CurrentChat = m_ChatVec.at(NumUtil::Bound(0, m_CurrentChatIndex, ((int)m_ChatVec.size() - 1)));
            }
            else
            {
              m_CurrentChat = s_ChatNone;
            }
            SortChats();
            OnCurrentChatChanged();
            SetSelectMessageActive(false);
          }
        }
        else
        {
          if (m_ChatSet[profileId].insert(chatId).second)
          {
            m_ChatVec.push_back(std::make_pair(profileId, chatId));
          }

          // request fresh chat details to get correct lastMessageTime
          std::shared_ptr<GetChatsRequest> getChatsRequest = std::make_shared<GetChatsRequest>();
          getChatsRequest->chatIds.insert(chatId);
          SendProtocolRequest(profileId, getChatsRequest);

          // fetch messages so they're available when user selects this chat
          RequestMessages(profileId, chatId);
        }
        SortChats();
        UpdateList();
        UpdateStatus();
      }
      break;

    case NewGroupMembersNotifyType:
      {
        LOG_INFO("NewGroupMembersNotifyType received");

        std::shared_ptr<NewGroupMembersNotify> notify =
          std::static_pointer_cast<NewGroupMembersNotify>(p_ServiceMessage);
        std::string chatId = notify->chatId;

        // Update contacts (names may be new), preserving isSelf flag
        for (auto& ci : notify->contactInfos)
        {
          if (!ci.name.empty())
          {
            auto existIt = m_ContactInfos[profileId].find(ci.id);
            if (existIt != m_ContactInfos[profileId].end())
            {
              ci.isSelf = existIt->second.isSelf;
            }
            m_ContactInfos[profileId][ci.id] = ci;
          }
        }
        m_ContactInfosUpdateTime = TimeUtil::GetCurrentTimeMSec();

        // Update runtime cache
        std::vector<std::string> memberIds;
        for (auto& ci : notify->contactInfos)
        {
          memberIds.push_back(ci.id);
        }
        m_GroupMembers[profileId][chatId] = memberIds;
        m_GroupMembersUpdateTime = TimeUtil::GetCurrentTimeMSec();
      }
      break;

    case ProtocolUiControlNotifyType:
      {
        std::shared_ptr<ProtocolUiControlNotify> protocolUiControlNotify =
          std::static_pointer_cast<ProtocolUiControlNotify>(p_ServiceMessage);
        SetProtocolUiControl(profileId, protocolUiControlNotify->isTakeControl);
      }
      break;

    case RequestAppExitNotifyType:
      {
        std::shared_ptr<RequestAppExitNotify> requestAppExitNotify =
          std::static_pointer_cast<RequestAppExitNotify>(p_ServiceMessage);
        Quit();
      }
      break;

    case AvailableReactionsNotifyType:
      {
        std::shared_ptr<AvailableReactionsNotify> availableReactionsNotify =
          std::static_pointer_cast<AvailableReactionsNotify>(p_ServiceMessage);
        std::string chatId = availableReactionsNotify->chatId;
        // ignore msgId for now
        m_AvailableReactions[profileId][chatId] = availableReactionsNotify->emojis;
        m_AvailableReactionsPending[profileId][chatId] = false;
        LOG_TRACE("available reactions notify %s count %d", chatId.c_str(), availableReactionsNotify->emojis.size());
      }
      break;

    case FindMessageNotifyType:
      {
        SetFindMessageActive(false);
        std::shared_ptr<FindMessageNotify> findMessageNotify =
          std::static_pointer_cast<FindMessageNotify>(p_ServiceMessage);
        bool success = findMessageNotify->success;
        std::string chatId = findMessageNotify->chatId;
        std::string msgId = findMessageNotify->msgId;
        LOG_TRACE("find message notify %s %s", (success ? "found" : "not found"), msgId.c_str());
        if (!msgId.empty())
        {
          const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
          int& messageOffset = m_MessageOffset[profileId][chatId];
          std::stack<int>& messageOffsetStack = m_MessageOffsetStack[profileId][chatId];

          auto it = std::find(messageVec.begin(), messageVec.end(), msgId);
          if (it != messageVec.end())
          {
            int newMessageOffset = std::distance(messageVec.begin(), it);
            int addOffset = newMessageOffset - messageOffset;
            if (addOffset > 0)
            {
              messageOffsetStack.push(addOffset);
            }

            SetSelectMessageActive(true);
            messageOffset = newMessageOffset;
            RequestMessagesCurrentChat();
            UpdateHistory();
          }
          else
          {
            LOG_WARNING("message %s not available in ui", msgId.c_str());
          }
        }
        else
        {
          m_TriggerTerminalBell = true;
        }
      }
      break;

    default:
      LOG_DEBUG("unknown service message %d", p_ServiceMessage->GetMessageType());
      break;
  }
}

void UiModel::Impl::AddProtocol(std::shared_ptr<Protocol> p_Protocol)
{
  const std::string profileId = p_Protocol->GetProfileId();
  m_Protocols[profileId] = p_Protocol;
}

std::unordered_map<std::string, std::shared_ptr<Protocol>> UiModel::Impl::GetProtocols()
{
  return m_Protocols;
}

bool UiModel::Impl::Process()
{
  if (m_TriggerTerminalBell)
  {
    m_TriggerTerminalBell = false;
    // Search failures are not unread messages and must not set a Dock badge.
    LOG_DEBUG("search returned no message");
  }

#ifdef __APPLE__
  const bool bell = m_Notifications.TakeBell();
  const bool clear = m_Notifications.TakeClear();
  const int64_t badgeNow = TimeUtil::GetCurrentTimeMSec();
  if (bell || clear || (m_NextBadgeSyncMs >= 0 && badgeNow >= m_NextBadgeSyncMs))
  {
    const bool active = m_Notifications.PendingChats() > 0;
    const bool applied = m_View->SyncTerminalBadge(active);
    if (bell || clear)
      LOG_DEBUG("notification badge desired=%d acknowledged=%d pending chats=%zu", active, applied,
                m_Notifications.PendingChats());
    // Kitty can clear its badge on focus without reading any chat. Reconcile
    // while we own an unread badge, and retry failed writes (including clears).
    m_NextBadgeSyncMs = (active || !applied) ? badgeNow + 2000 : -1;
  }
#else
  if (m_Notifications.TakeBell()) m_View->TerminalBell();
  if (m_Notifications.TakeClear()) m_View->ClearTerminalBadge();
#endif

  ProcessTimers();

  SetTyping("", "", false);
  m_View->Draw();
  return m_Running;
}

void UiModel::Impl::ProcessTimers()
{
  static int64_t lastTimeMs = TimeUtil::GetCurrentTimeMSec();
  int64_t nowTimeMs = TimeUtil::GetCurrentTimeMSec();
  int64_t elapsedMs = nowTimeMs - lastTimeMs;
  if (m_DraftChangedMs && nowTimeMs - m_DraftChangedMs >= 1000)
  {
    if (!m_LocalFeatures.Flush())
    {
      LOG_WARNING("draft save failed: %s", m_LocalFeatures.GetError().c_str());
      m_DraftChangedMs = nowTimeMs + 9000;
    }
    else m_DraftChangedMs = 0;
  }

  if (elapsedMs > 200)
  {
    lastTimeMs = nowTimeMs;

    static const int autoSelectChatTimeoutSec = UiConfig::GetNum("auto_select_chat_timeout_sec");
    if (!IsCurrentChatSet() && (autoSelectChatTimeoutSec != 0) && (m_LastSyncMessageTime != 0))
    {
      int64_t elapsedSinceLastSyncMessageSec = (nowTimeMs - m_LastSyncMessageTime) / 1000;
      if (elapsedSinceLastSyncMessageSec >= autoSelectChatTimeoutSec)
      {
        if (SetCurrentChatIndexIfNotSet())
        {
          LOG_TRACE("set current chat on old msg sync timeout");
        }
      }
    }
  }

#ifdef __APPLE__
  const auto focusCheckMs = SteadyTimeMSec();
  if (InGnuScreen() && focusCheckMs >= m_NextScreenFocusCheckMs)
  {
    m_NextScreenFocusCheckMs = focusCheckMs + 1000;
    const auto terminal = ScreenAttachedTty();
    if (terminal != m_ScreenFocusTerminal)
    {
      m_ScreenFocusTerminal = terminal;
      SetTerminalActive(false);
      // Passthrough modes belong to the outer terminal and are lost when it
      // changes. The next focus event or keystroke will establish activity.
      if (!terminal.empty()) SetTerminalFocusReporting(true);
    }
  }
#endif

  {
    const int64_t steadyNowMs = SteadyTimeMSec();
    if (steadyNowMs >= m_NextTypingExpiryMs)
    {
      m_NextTypingExpiryMs = steadyNowMs + 1000;
      ExpireTyping(steadyNowMs);
    }
  }

  // The presence poller uses monotonic time internally, so it must not be
  // gated by the wall-clock 200 ms window above (a backwards clock step
  // would stall polling). Its own scheduling is cheap at the UI tick rate.
  RefreshPresenceAvailability(SteadyTimeMSec());
  ProcessPresencePoll();
}

void UiModel::Impl::RefreshPresenceAvailability(int64_t p_SteadyMs)
{
  if (m_NextPresenceAvailabilityMs.empty() || !m_Running ||
      !UiConfig::GetBool("online_status_share") || !UiConfig::GetBool("presence_keep_available"))
  {
    return;
  }

  for (auto& refresh : m_NextPresenceAvailabilityMs)
  {
    const std::string& profileId = refresh.first;
    // The timer tracks requested availability. Go may set FlagAway on a
    // failed send, so allow a retry if the account is still meant to be available.
    if (p_SteadyMs >= refresh.second && AnnounceOnline(profileId) &&
        (Status::GetProfileFlags(profileId) & Status::FlagOnline))
    {
      refresh.second = p_SteadyMs + PresenceAvailabilityIntervalMs;
      LOG_TRACE("refresh presence availability: %s", profileId.c_str());
      SendStatusOnline(profileId, true);
    }
  }
}

std::string UiModel::Impl::GetPresenceContactPhone(const std::string& p_ProfileId, const std::string& p_UserId) const
{
  if (PresenceContacts::Service(p_ProfileId) == "WhatsApp")
  {
    if (HasIdSuffix(p_UserId, "@s.whatsapp.net")) return p_UserId.substr(0, p_UserId.find('@'));
    const auto aliases = m_PresenceAliasPhones.find(p_ProfileId);
    if (aliases != m_PresenceAliasPhones.end())
    {
      const auto alias = aliases->second.find(p_UserId);
      if (alias != aliases->second.end()) return alias->second;
    }
  }
  const auto book = m_ContactInfos.find(p_ProfileId);
  if (book == m_ContactInfos.end()) return "";
  const auto contact = book->second.find(p_UserId);
  return contact == book->second.end() ? "" : contact->second.phone;
}

void UiModel::Impl::SelectPresenceContacts()
{
  std::map<std::string, size_t> counts;
  for (const auto& profile : m_Protocols)
    if (profile.second->HasFeature(FeatureBackgroundPresencePoll))
      counts.emplace(profile.first, GetPresencePollCount(profile.first));
  if (std::none_of(counts.begin(), counts.end(), [](const auto& profile) { return profile.second > 0; }))
  {
    m_PresenceContacts.clear();
    return;
  }

  std::vector<PresenceContacts::Contact> contacts;
  for (const auto& profile : counts)
  {
    const auto& profileId = profile.first;
    const auto selfId = m_Protocols.at(profileId)->GetSelfId();
    const auto book = m_ContactInfos.find(profileId);
    auto eligible = [&](const std::string& id) {
      if (id == selfId || GetChatInfoIsGroup(profileId, id) ||
          HasIdSuffix(id, "@newsletter") || HasIdSuffix(id, "@broadcast")) return false;
      return book == m_ContactInfos.end() || !book->second.count(id) || !book->second.at(id).isSelf;
    };
    std::set<std::string> present;
    const auto chats = m_ChatInfos.find(profileId);
    if (chats != m_ChatInfos.end())
      for (const auto& chat : chats->second)
        if (eligible(chat.first))
        {
          contacts.push_back({{profileId, chat.first}, GetPresenceContactPhone(profileId, chat.first),
                              chat.second.lastMessageTime, true});
          present.insert(chat.first);
        }
    // A matched private contact can be queried even when this account has
    // no conversation with them. Never create or open a chat to do so.
    if (book != m_ContactInfos.end())
      for (const auto& contact : book->second)
        if (!present.count(contact.first) && PresenceContacts::PrivateId({profileId, contact.first}) &&
            eligible(contact.first))
          contacts.push_back({{profileId, contact.first}, GetPresenceContactPhone(profileId, contact.first), 0, false});
  }
  std::string error;
  const auto links = PresenceContacts::ReadLinks(FileUtil::GetApplicationDir() + "/presence-contact-links.json", error);
  if (!error.empty() && error != m_PresenceLinksError) LOG_WARNING("%s; using automatic presence matches", error.c_str());
  m_PresenceLinksError = error;
  m_PresenceContacts = PresenceContacts::Select(std::move(contacts), counts, links);
}

void UiModel::Impl::ProcessPresencePoll()
{
  const int64_t steadyMs = SteadyTimeMSec();
  const int64_t nowMs = TimeUtil::GetCurrentTimeMSec();

  if (!m_PresencePoller.IsInitialized())
  {
    // Retry initialization periodically while the poller is enabled; the
    // poller stays inert until the state file can be read safely.
    if (UiConfig::GetNum("presence_poll_enabled") != 0 &&
        steadyMs >= m_NextPresenceInitRetryMs)
    {
      m_NextPresenceInitRetryMs = steadyMs + 60000;
      if (!m_PresencePoller.Init(FileUtil::GetApplicationDir() + "/presence"))
      {
        LOG_WARNING("presence poller init failed: %s", m_PresencePoller.GetError().c_str());
      }
    }
    return;
  }

  if (UiConfig::GetNum("presence_poll_enabled") == 0)
  {
    return;
  }

  const int64_t pollIntervalSec = std::max<int64_t>(10, UiConfig::GetNum("presence_poll_interval"));
  const int64_t pollIntervalMs = pollIntervalSec * 1000;
  const int64_t fastIntervalSec = std::max<int64_t>(5, UiConfig::GetNum("presence_poll_fast_interval"));
  const int64_t fastIntervalMs = fastIntervalSec * 1000;
  // Telegram sampling is a local TDLib cache read with no per-user server
  // request (server freshness comes from TDLib's single contacts.getStatuses
  // plus status pushes), so every Telegram contact polls at one flat,
  // frequent cadence instead of the WhatsApp gradient.
  const int64_t telegramIntervalSec =
    std::max<int64_t>(5, UiConfig::GetNum("presence_poll_telegram_interval"));
  const int64_t telegramIntervalMs = telegramIntervalSec * 1000;
  // Rebuild the shared contact graph at most once per second. Scheduling
  // still ticks normally, including disconnect and hidden-status handling.
  if (steadyMs >= m_NextPresenceSelectionMs)
  {
    m_NextPresenceSelectionMs = steadyMs + 1000;
    SelectPresenceContacts();
  }
  const int64_t hiddenDetectMs =
    1000 * std::max<int64_t>(0, UiConfig::GetNum("presence_poll_hidden_detect_sec"));
  const int64_t heartbeatSec =
    std::max<int64_t>(pollIntervalSec, UiConfig::GetNum("presence_poll_heartbeat_sec"));
  const int64_t heartbeatMs = heartbeatSec * 1000;

  for (const auto& profile : m_Protocols)
  {
    const std::string& profileId = profile.first;
    if (!profile.second->HasFeature(FeatureBackgroundPresencePoll))
    {
      continue; // protocol cannot sample presence in the background
    }
    // Presence can only be observed while the account is connected. For
    // WhatsApp, presence additionally requires that this installation has
    // announced availability (online_status_share) and is not announced
    // away; Telegram's cached statuses remain usable regardless of the local
    // online option, so only transport readiness is required there.
    const uint32_t profileFlags = Status::GetProfileFlags(profileId);
    bool canObserve = (profileFlags & Status::FlagOnline) != 0;
    if (profile.second->HasFeature(FeaturePresenceRequiresOnline))
    {
      canObserve = canObserve && !(profileFlags & Status::FlagAway) &&
        (UiConfig::GetNum("online_status_share") != 0);
    }
    const auto selected = m_PresenceContacts.find(profileId);
    const std::vector<std::string> empty;
    const auto& orderedIds = selected == m_PresenceContacts.end() ? empty : selected->second;

    // WhatsApp uses the exponential gradient; Telegram polls everyone at
    // one flat cadence (a local cache read per contact, no server request).
    int64_t profileSlowMs = pollIntervalMs;
    int64_t profileFastMs = fastIntervalMs;
    if (StrUtil::GetProtocolName(profileId) == "Telegram")
    {
      profileSlowMs = telegramIntervalMs;
      profileFastMs = telegramIntervalMs;
    }

    // A silent WhatsApp subscription doesn't establish privacy. Recheck
    // hidden contacts at a low rate so they can recover without opening a chat.
    const int64_t hiddenRecheckMs = PresenceContacts::Service(profileId) == "WhatsApp" ? 30 * 60 * 1000 : 0;
    const std::vector<std::string> due =
      m_PresencePoller.Tick(steadyMs, nowMs, profileId, orderedIds, profileSlowMs,
                            profileFastMs, hiddenDetectMs, canObserve, hiddenRecheckMs);

    for (const std::string& userId : due)
    {
      // Dispatch only while the account can actually receive presence;
      // an announced-unavailable WhatsApp session must not keep renewing
      // subscriptions that cannot deliver anything.
      if (!canObserve)
      {
        continue;
      }

      // Re-affirm the last genuine observation so the history keeps proving
      // continued observation. This runs only while the account can
      // actually observe; heartbeats during outages would overstate
      // observation. Display-state guesses are never recorded, so this
      // does nothing for users with no observation yet.
      m_PresencePoller.RecordHeartbeat(steadyMs, nowMs, profileId, userId, heartbeatMs);

      std::shared_ptr<GetPresenceRequest> request = std::make_shared<GetPresenceRequest>();
      request->userId = userId;
      SendProtocolRequest(profileId, request);
    }
  }

  // Hand pending data to the persistence worker at most once per second;
  // durability failures surface asynchronously through TakeWorkerError.
  if (m_PresencePoller.HasPending() && steadyMs - m_LastPresenceFlushMs >= 1000)
  {
    m_LastPresenceFlushMs = steadyMs;
    m_PresencePoller.Flush();
  }

  {
    std::string workerError;
    if (m_PresencePoller.TakeWorkerError(workerError))
    {
      LOG_WARNING("presence poller save failed: %s", workerError.c_str());
    }
    const size_t dropped = m_PresencePoller.TakeDroppedLineCount();
    if (dropped > 0)
    {
      LOG_WARNING("presence history overflow: dropped %zu oldest sample lines", dropped);
    }
  }
}

void UiModel::Impl::SortChats()
{
  const bool currentLeft = m_LeftChats[m_CurrentChat.first].count(m_CurrentChat.second) != 0;
  m_ChatVec.erase(std::remove_if(m_ChatVec.begin(), m_ChatVec.end(), [&](const auto& chat) {
    if (!m_LeftChats[chat.first].count(chat.second)) return false;
    m_ChatSet[chat.first].erase(chat.second);
    return true;
  }), m_ChatVec.end());
  static const bool mutedPositionByTimestamp = UiConfig::GetBool("muted_position_by_timestamp");
  std::sort(m_ChatVec.begin(), m_ChatVec.end(),
            [&](const std::pair<std::string, std::string>& lhs, const std::pair<std::string, std::string>& rhs) -> bool
  {
    const ChatInfo& lhsChatInfo = m_ChatInfos[lhs.first][lhs.second];
    const ChatInfo& rhsChatInfo = m_ChatInfos[rhs.first][rhs.second];

    // pinned are listed first
    if (lhsChatInfo.isPinned > rhsChatInfo.isPinned) return true;
    if (lhsChatInfo.isPinned < rhsChatInfo.isPinned) return false;

    if (!mutedPositionByTimestamp)
    {
      // non-muted are listed first
      if (lhsChatInfo.isMuted < rhsChatInfo.isMuted) return true;
      if (lhsChatInfo.isMuted > rhsChatInfo.isMuted) return false;
    }

    // greater (=newer) message time are listed first
    if (lhsChatInfo.lastMessageTime > rhsChatInfo.lastMessageTime) return true;
    if (lhsChatInfo.lastMessageTime < rhsChatInfo.lastMessageTime) return false;

    // lower chat ids are listed first
    if (lhsChatInfo.id < rhsChatInfo.id) return true;
    if (lhsChatInfo.id > rhsChatInfo.id) return false;

    return false;
  });

  if (currentLeft)
  {
    // Do not automatically open/read an unrelated chat after a remote leave.
    m_CurrentChat = s_ChatNone;
    m_CurrentChatIndex = -1;
    SetSelectMessageActive(false);
    return;
  }

  if (!m_ChatVec.empty())
  {
    if (m_CurrentChatIndex == -1)
    {
      m_CurrentChat = m_ChatVec.at(0);
      OnCurrentChatChanged();
    }
    else
    {
      for (size_t i = 0; i < m_ChatVec.size(); ++i)
      {
        if (m_ChatVec.at(i) == m_CurrentChat)
        {
          m_CurrentChatIndex = i;
        }
      }
    }
  }
}

std::string UiModel::Impl::GetLastMessageId(const std::string& p_ProfileId, const std::string& p_ChatId,
                                            bool p_SkipMembership)
{
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  const std::vector<std::string>& messageVec = m_MessageVec[p_ProfileId][p_ChatId];
  if (messageVec.empty()) return std::string();

  std::string lastMessageId;
  for (const auto& messageId : messageVec)
  {
    auto messageIt = messages.find(messageId);
    if (messageIt == messages.end()) continue;

    const ChatMessage& lastChatMessage = messageIt->second;
    if (p_SkipMembership && NotificationState::IsMembershipEvent(lastChatMessage.text)) continue;
    if (lastChatMessage.timeSent != std::numeric_limits<int64_t>::max()) // skip sponsored messages
    {
      lastMessageId = messageId;
      break;
    }
  }

  return lastMessageId;
}

void UiModel::Impl::UpdateChatInfoLastMessageTime(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  const std::string lastMessageId = GetLastMessageId(p_ProfileId, p_ChatId);
  if (lastMessageId.empty()) return;

  const int64_t lastMessageTimeSent = messages.at(lastMessageId).timeSent;
  std::unordered_map<std::string, ChatInfo>& profileChatInfos = m_ChatInfos[p_ProfileId];
  if (profileChatInfos.count(p_ChatId))
  {
    if (!profileChatInfos[p_ChatId].isPinned)
    {
      profileChatInfos[p_ChatId].lastMessageTime = lastMessageTimeSent;
    }
  }

  // If message is received after connection time, ensure current chat is set
  if ((m_ConnectTime.count(p_ProfileId) > 0) && (lastMessageTimeSent > m_ConnectTime[p_ProfileId]))
  {
    if (SetCurrentChatIndexIfNotSet())
    {
      LOG_TRACE("set current chat on new msg %lld", lastMessageTimeSent);
    }
  }
  else
  {
    if (!IsCurrentChatSet() && (m_LastSyncMessageTime != 0))
    {
      m_LastSyncMessageTime = TimeUtil::GetCurrentTimeMSec();
    }

    if (m_CurrentChatIndex < 0)
    {
      LOG_TRACE("dont set current chat on old msg %lld", lastMessageTimeSent);
    }
  }
}

void UiModel::Impl::UpdateChatInfoIsUnread(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  const std::string latestMessageId = GetLastMessageId(p_ProfileId, p_ChatId);
  if (latestMessageId.empty()) return;

  // Membership rows stay visible and keep the chat's activity time, but cannot
  // create unread attention or hide an earlier unread conversation message.
  const std::string lastMessageId = GetLastMessageId(p_ProfileId, p_ChatId, true);
  if (lastMessageId.empty())
  {
    auto chat = m_ChatInfos[p_ProfileId].find(p_ChatId);
    if (chat != m_ChatInfos[p_ProfileId].end()) chat->second.isUnread = false;
    return;
  }

  bool isRead = true;
  const ChatMessage& chatMessage = messages.at(lastMessageId);
  isRead = chatMessage.isOutgoing ? true : chatMessage.isRead;

  bool isUnread = !isRead;
  bool hasMention = chatMessage.hasMention;
  std::unordered_map<std::string, ChatInfo>& profileChatInfos = m_ChatInfos[p_ProfileId];
  if (profileChatInfos.count(p_ChatId))
  {
    if (profileChatInfos[p_ChatId].isArchived)
    {
      profileChatInfos[p_ChatId].isUnread = isUnread;
      return;
    }

    static const bool mutedNotifyUnread = UiConfig::GetBool("muted_notify_unread");
    if (mutedNotifyUnread || !profileChatInfos[p_ChatId].isMuted || hasMention)
    {
      static const bool notifyEveryUnread = UiConfig::GetBool("notify_every_unread");
      if (isUnread && (!profileChatInfos[p_ChatId].isUnread || notifyEveryUnread))
      {
        const bool receivedAfterConnect = (m_ConnectTime.count(p_ProfileId) > 0) &&
          (chatMessage.timeSent > m_ConnectTime[p_ProfileId]);
        if (receivedAfterConnect && lastMessageId == latestMessageId)
        {
          QueueTerminalNotification(p_ProfileId, p_ChatId, chatMessage);

          bool desktopNotify = false;
          if (m_TerminalActive)
          {
            const bool isCurrentChat = IsCurrentChat(p_ProfileId, p_ChatId);
            if (isCurrentChat)
            {
              static const bool desktopNotifyActiveCurrent = UiConfig::GetBool("desktop_notify_active_current");
              desktopNotify = desktopNotifyActiveCurrent;
            }
            else
            {
              static const bool desktopNotifyActiveNoncurrent = UiConfig::GetBool("desktop_notify_active_noncurrent");
              desktopNotify = desktopNotifyActiveNoncurrent;
            }
          }
          else
          {
            static const bool desktopNotifyInactive = UiConfig::GetBool("desktop_notify_inactive");
            desktopNotify = desktopNotifyInactive;
          }

          if (desktopNotify)
          {
            const std::string name = ((chatMessage.senderId == p_ChatId)
              ? GetContactName(p_ProfileId, chatMessage.senderId)
              : GetContactName(p_ProfileId, p_ChatId) + " - " + GetContactName(p_ProfileId, chatMessage.senderId))
              + GetProfileSuffix(p_ProfileId);
            DesktopNotify(name, chatMessage.text);
          }
        }
      }
    }

    profileChatInfos[p_ChatId].isUnread = isUnread;
  }
}

void UiModel::Impl::QueueTerminalNotification(const std::string& p_ProfileId, const std::string& p_ChatId,
                                            const ChatMessage& p_Message)
{
  if (m_LeftChats[p_ProfileId].count(p_ChatId)) return;
  if (p_Message.isOutgoing || p_Message.isRead || p_Message.isDeleted ||
      NotificationState::IsMembershipEvent(p_Message.text)) return;
  const auto connected = m_ConnectTime.find(p_ProfileId);
  if (connected == m_ConnectTime.end() || p_Message.timeSent <= connected->second) return;
  const auto chat = m_ChatInfos[p_ProfileId].find(p_ChatId);
  if (chat == m_ChatInfos[p_ProfileId].end() || chat->second.isArchived) return;
  static const bool mutedNotify = UiConfig::GetBool("muted_notify_unread");
  static const bool everyUnread = UiConfig::GetBool("notify_every_unread");
  if ((!mutedNotify && chat->second.isMuted && !p_Message.hasMention) ||
      (!everyUnread && chat->second.isUnread)) return;
  static const bool active = UiConfig::GetBool("terminal_bell_active");
  static const bool inactive = UiConfig::GetBool("terminal_bell_inactive");
  if ((m_TerminalActive ? active : inactive) &&
      m_Notifications.Add({p_ProfileId, p_ChatId}, p_Message.id, p_Message.timeSent, p_Message.hasMention))
    LOG_DEBUG("notification queued: pending chats %zu", m_Notifications.PendingChats());
}

static std::string ContactDisplayName(const ContactInfo& p_ContactInfo)
{
  if (!p_ContactInfo.phone.empty() &&
      (p_ContactInfo.name.empty() || p_ContactInfo.name.find("•") != std::string::npos))
    return "+" + p_ContactInfo.phone;
  return p_ContactInfo.name;
}

std::string UiModel::Impl::GetContactName(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const ContactInfo& contactInfo = m_ContactInfos[p_ProfileId][p_ChatId];
  const std::string chatName = ContactDisplayName(contactInfo);
  if (contactInfo.isSelf)
  {
    return "You";
  }
  else if (chatName.empty())
  {
    return p_ChatId;
  }

  return chatName;
}

std::string UiModel::Impl::GetContactNameIncludingSelf(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const ContactInfo& contactInfo = m_ContactInfos[p_ProfileId][p_ChatId];
  const std::string chatName = ContactDisplayName(contactInfo);
  if (chatName.empty())
  {
    if (contactInfo.isSelf)
    {
      return "You";
    }
    else
    {
      return p_ChatId;
    }
  }

  return chatName;
}

std::string UiModel::Impl::GetContactListName(const std::string& p_ProfileId, const std::string& p_ChatId,
                                              bool p_AllowId, bool p_AllowAlias)
{
  const ContactInfo& contactInfo = m_ContactInfos[p_ProfileId][p_ChatId];
  const std::string chatName = ContactDisplayName(contactInfo);
  if (!p_AllowAlias && contactInfo.isAlias)
  {
    return "";
  }
  else if (contactInfo.isSelf)
  {
    return "Saved Messages";
  }
  else if (p_AllowId && chatName.empty())
  {
    return p_ChatId;
  }

  return chatName;
}

std::string UiModel::Impl::GetContactPhone(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const ContactInfo& contactInfo = m_ContactInfos[p_ProfileId][p_ChatId];
  return contactInfo.phone.empty() ? "" : "+" + contactInfo.phone;
}

bool UiModel::Impl::IsContactSelf(const std::string& p_ProfileId, const std::string& p_ContactId)
{
  return m_ContactInfos[p_ProfileId][p_ContactId].isSelf;
}

int64_t UiModel::Impl::GetLastMessageTime(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const ChatInfo& chatInfo = m_ChatInfos[p_ProfileId][p_ChatId];
  return chatInfo.lastMessageTime;
}

bool UiModel::Impl::GetChatIsUnread(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  const ChatInfo& chatInfo = m_ChatInfos[p_ProfileId][p_ChatId];
  static const bool mutedIndicateUnread = UiConfig::GetBool("muted_indicate_unread");
  const bool indicateUnread = chatInfo.isUnread && (mutedIndicateUnread || !chatInfo.isMuted);
  return indicateUnread; // @todo: handle isUnreadMention
}

std::string UiModel::Impl::GetChatStatus(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  std::string chatStatus;
  const std::set<std::string>& usersTyping = m_UsersTyping[p_ProfileId][p_ChatId];
  const ContactInfo& contactInfo = m_ContactInfos[p_ProfileId][p_ChatId];
  const ChatInfo& chatInfo = m_ChatInfos[p_ProfileId][p_ChatId];

  if (!usersTyping.empty())
  {
    if (usersTyping.size() > 1)
    {
      std::vector<std::string> userIds = ToVector(usersTyping);
      std::vector<std::string> userNames;
      for (auto& userId : userIds)
      {
        userNames.push_back(GetContactName(p_ProfileId, userId));
      }

      std::string userNamesJoined = StrUtil::Join(userNames, ", ");
      chatStatus = userNamesJoined + " are typing";
    }
    else
    {
      std::string userId = *usersTyping.begin();
      if (userId == p_ChatId)
      {
        chatStatus = "typing";
      }
      else
      {
        std::string userName = GetContactName(p_ProfileId, userId);
        chatStatus = userName + " is typing";
      }
    }
  }
  else if (m_UserOnline[p_ProfileId].count(p_ChatId) && !contactInfo.isSelf)
  {
    if (m_UserOnline[p_ProfileId][p_ChatId])
    {
      chatStatus = "online";
    }
    else
    {
      const bool recently = m_UserRecently[p_ProfileId].count(p_ChatId) &&
        m_UserRecently[p_ProfileId][p_ChatId];
      int64_t timeSeen = m_UserTimeSeen[p_ProfileId].count(p_ChatId) ? m_UserTimeSeen[p_ProfileId][p_ChatId] : -1;
      if (recently)
      {
        chatStatus = "seen recently";
      }
      else
      {
        switch (timeSeen)
        {
          case TimeSeenNone:
            chatStatus = HasProtocolFeature(p_ProfileId, FeaturePresenceRequiresOnline)
              ? "last seen unavailable" : "away";
            break;

          case TimeSeenLastMonth:
            chatStatus = "seen last month";
            break;

          case TimeSeenLastWeek:
            chatStatus = "seen last week";
            break;

          default:
            chatStatus = (HasProtocolFeature(p_ProfileId, FeaturePresenceRequiresOnline) ? "last seen " : "seen ") +
              TimeUtil::GetTimeString(timeSeen, false /* p_IsExport */);
            break;
        }
      }
    }
  }
  else
  {
    chatStatus = "";
  }

  if (chatInfo.isMuted)
  {
    if (chatStatus.empty())
    {
      chatStatus = "muted";
    }
    else
    {
      chatStatus = chatStatus + ", muted";
    }
  }

  if (chatInfo.isPinned)
  {
    if (chatStatus.empty())
    {
      chatStatus = "pinned";
    }
    else
    {
      chatStatus = chatStatus + ", pinned";
    }
  }

  if (chatStatus.empty())
  {
    return "";
  }
  else
  {
    return " (" + chatStatus + ")";
  }
}

void UiModel::Impl::OnCurrentChatChanged()
{
  EnsureDraft();
  LOG_TRACE("current chat %s %s", m_CurrentChat.first.c_str(), m_CurrentChat.second.c_str());
  SetHistoryInteraction(false);
  UpdateList();
  UpdateStatus();
  UpdateHistory();
  UpdateHelp();
  UpdateEntry();
  RequestMessagesCurrentChat();
  RequestMessagesNextChat();
  RequestUserStatusCurrentChat();
  RequestUserStatusNextChat();
  ProtocolSetCurrentChat();
}

void UiModel::Impl::RequestMessagesCurrentChat()
{
  if (m_CurrentChat == s_ChatNone) return;

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;
  RequestMessages(profileId, chatId);
}

void UiModel::Impl::RequestMessagesNextChat()
{
  const std::pair<std::string, std::string>& nextChat = GetNextChat();
  if (nextChat == s_ChatNone) return;

  const std::string& profileId = nextChat.first;
  const std::string& chatId = nextChat.second;
  RequestMessages(profileId, chatId);
}

void UiModel::Impl::RequestMessages(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  std::unordered_set<std::string>& msgFromIdsRequested = m_MsgFromIdsRequested[p_ProfileId][p_ChatId];
  const std::string& oldestMessageId = m_OldestMessageId[p_ProfileId][p_ChatId];
  std::string fromId = (msgFromIdsRequested.empty() || oldestMessageId.empty()) ? "" : oldestMessageId;

  int historySize = 0;
  if (!oldestMessageId.empty())
  {
    const std::vector<std::string>& messageVec = m_MessageVec[p_ProfileId][p_ChatId];
    historySize = messageVec.size();
    for (auto msgIt = messageVec.rbegin(); msgIt != messageVec.rend(); ++msgIt)
    {
      if (*msgIt == oldestMessageId)
      {
        break;
      }

      --historySize;
    }
  }

  int messageOffset = m_MessageOffset[p_ProfileId][p_ChatId];
  const int maxHistory = m_HomeFetchAll ? 8 : (((GetHistoryLines() * 2) / 3) + 1);
  const int limit = std::max(0, (messageOffset + 1 + maxHistory - historySize));
  if (limit == 0)
  {
    LOG_TRACE("no message to request %d + %d - %d >= %d",
              messageOffset, maxHistory, historySize, limit);
    return;
  }

  if (msgFromIdsRequested.find(fromId) != msgFromIdsRequested.end())
  {
    LOG_TRACE("get messages from %s already requested", fromId.c_str());
    return;
  }
  else
  {
    msgFromIdsRequested.insert(fromId);
  }

  const int minLimit = 12; // hack: up to 10 tgchat messages may share same timestamp
  std::shared_ptr<GetMessagesRequest> getMessagesRequest = std::make_shared<GetMessagesRequest>();
  getMessagesRequest->chatId = p_ChatId;
  getMessagesRequest->fromMsgId = fromId;
  getMessagesRequest->limit = std::max(limit, minLimit);
  LOG_TRACE("request messages in %s from %s limit %d", p_ChatId.c_str(), fromId.c_str(), getMessagesRequest->limit);
  SendProtocolRequest(p_ProfileId, getMessagesRequest);
}

void UiModel::Impl::RequestUserStatusCurrentChat()
{
  if (m_CurrentChat == s_ChatNone) return;

  RequestUserStatus(m_CurrentChat);
}

void UiModel::Impl::RequestUserStatusNextChat()
{
  const std::pair<std::string, std::string>& nextChat = GetNextChat();
  if (nextChat == s_ChatNone) return;
  // WhatsApp subscriptions are refreshed for the visible chat, not prefetched
  // for the next contact every time the user switches chats.
  if (HasProtocolFeature(nextChat.first, FeaturePresenceRequiresOnline)) return;

  RequestUserStatus(nextChat);
}

void UiModel::Impl::RequestUserStatus(const std::pair<std::string, std::string>& p_Chat)
{
  if (p_Chat == s_ChatNone || !m_Protocols.count(p_Chat.first)) return;
  // WhatsApp subscriptions can expire or be lost while offline. Always renew
  // on opening a chat; a lifetime one-shot guard permanently suppressed retries.
  if (!HasProtocolFeature(p_Chat.first, FeaturePresenceRequiresOnline))
  {
    if (!m_RequestedUserStatuses.insert(p_Chat).second) return;
  }

  const std::string& profileId = p_Chat.first;
  const std::string& chatId = p_Chat.second;

  std::shared_ptr<GetStatusRequest> getStatusRequest = std::make_shared<GetStatusRequest>();
  getStatusRequest->userId = chatId;
  LOG_TRACE("get status %s", chatId.c_str());
  SendProtocolRequest(profileId, getStatusRequest);
}

void UiModel::Impl::ProtocolSetCurrentChat()
{
  static std::pair<std::string, std::string> lastCurrentChat;
  if (lastCurrentChat != m_CurrentChat)
  {
    lastCurrentChat = m_CurrentChat;

    const std::string& profileId = m_CurrentChat.first;
    const std::string& chatId = m_CurrentChat.second;
    std::shared_ptr<SetCurrentChatRequest> setCurrentChatRequest = std::make_shared<SetCurrentChatRequest>();
    setCurrentChatRequest->chatId = chatId;
    LOG_TRACE("notify current chat %s", chatId.c_str());
    SendProtocolRequest(profileId, setCurrentChatRequest);
  }
}

void UiModel::Impl::ExpireTyping(int64_t p_SteadyNowMs)
{
  // Typing events are refreshed while someone keeps typing; a missed stop
  // event must not leave an indicator stuck, so expire stale entries.
  static const int64_t typingExpiryMs = 20000;
  std::vector<std::tuple<std::string, std::string, std::string>> expired;
  for (const auto& seen : m_TypingSeenMs)
  {
    if (p_SteadyNowMs - seen.second >= typingExpiryMs) expired.push_back(seen.first);
  }
  for (const auto& key : expired)
  {
    ClearTyping(std::get<0>(key), std::get<1>(key), std::get<2>(key));
  }
  if (!expired.empty()) UpdateStatus();
}

bool UiModel::Impl::ClearTyping(const std::string& p_ProfileId, const std::string& p_ChatId,
                                const std::string& p_UserId)
{
  m_TypingSeenMs.erase(std::make_tuple(p_ProfileId, p_ChatId, p_UserId));
  auto profileIt = m_UsersTyping.find(p_ProfileId);
  if (profileIt == m_UsersTyping.end()) return false;
  auto chatIt = profileIt->second.find(p_ChatId);
  return (chatIt != profileIt->second.end()) && (chatIt->second.erase(p_UserId) > 0);
}

bool UiModel::Impl::AnnounceOnline(const std::string& p_ProfileId)
{
  // WhatsApp only delivers contact presence to an installation announced
  // available, so presence history needs it to stay available while nchat is
  // unfocused. This can hold back phone notifications; presence_keep_available=0
  // restores focus-following availability. Quitting still announces offline.
  return !UiConfig::GetBool("online_status_dynamic") || m_TerminalActive ||
    (UiConfig::GetBool("presence_keep_available") &&
     HasProtocolFeature(p_ProfileId, FeaturePresenceRequiresOnline));
}

void UiModel::Impl::SetStatusOnline(const std::string& p_ProfileId, bool p_IsOnline)
{
  const bool requiresOnline = HasProtocolFeature(p_ProfileId, FeaturePresenceRequiresOnline);
  if (!UiConfig::GetBool("online_status_share"))
  {
    // No announce is ever sent with sharing off, so a WhatsApp away flag
    // set at connect would stay stuck for the whole session; keep the
    // display truthful instead.
    m_NextPresenceAvailabilityMs.erase(p_ProfileId);
    if (requiresOnline)
    {
      Status::Clear(p_ProfileId, Status::FlagAway);
    }
    return;
  }

  if (p_IsOnline && requiresOnline && UiConfig::GetBool("presence_keep_available"))
  {
    m_NextPresenceAvailabilityMs[p_ProfileId] = SteadyTimeMSec() + PresenceAvailabilityIntervalMs;
  }
  else
  {
    m_NextPresenceAvailabilityMs.erase(p_ProfileId);
  }
  SendStatusOnline(p_ProfileId, p_IsOnline);

  if (p_IsOnline && requiresOnline && m_CurrentChat.first == p_ProfileId)
    RequestUserStatusCurrentChat(); // Queue after available, including focus/reconnect.

  if (!p_IsOnline && requiresOnline)
  {
    // For protocols that only deliver contact presence while we are marked online,
    // announcing offline (going away) stops further presence updates, so any typing
    // or online indicator we last received would get stuck showing. Reset that stale
    // live activity for this profile. (Protocols that keep streaming presence while
    // offline, e.g. Telegram, must not do this or they would show stale data.)
    bool statusChanged = false;

    auto typingIt = m_UsersTyping.find(p_ProfileId);
    if ((typingIt != m_UsersTyping.end()) && !typingIt->second.empty())
    {
      typingIt->second.clear();
      statusChanged = true;
    }

    // Clear online flags so the chat status degrades from "online" to "away" / "seen
    // ..." rather than a stale "online" we can no longer confirm.
    auto onlineIt = m_UserOnline.find(p_ProfileId);
    if (onlineIt != m_UserOnline.end())
    {
      for (auto& userOnline : onlineIt->second)
      {
        if (userOnline.second)
        {
          userOnline.second = false;
          statusChanged = true;

          // Losing our own connection/focus does not establish when a peer
          // went offline. Preserve only the timestamp actually supplied.
        }
      }
    }

    if (statusChanged)
    {
      UpdateStatus();
    }
  }
}

void UiModel::Impl::SendStatusOnline(const std::string& p_ProfileId, bool p_IsOnline)
{
  auto request = std::make_shared<SetStatusRequest>();
  request->isOnline = p_IsOnline;
  LOG_TRACE("set status %s online %d", p_ProfileId.c_str(), (int)p_IsOnline);
  SendProtocolRequest(p_ProfileId, request);
}

int UiModel::Impl::GetHistoryLines()
{
  return m_View->GetHistoryLines();
}

void UiModel::Impl::RequestContacts()
{
  for (auto& protocol : m_Protocols)
  {
    LOG_TRACE("get contacts %s", protocol.first.c_str());
    std::shared_ptr<GetContactsRequest> getContactsRequest = std::make_shared<GetContactsRequest>();
    protocol.second->SendRequest(getContactsRequest);
  }
}

int UiModel::Impl::GetScreenWidth()
{
  return m_View->GetScreenWidth();
}

int UiModel::Impl::GetScreenHeight()
{
  return m_View->GetScreenHeight();
}

void UiModel::Impl::SetRunning(bool p_Running)
{
  m_Running = p_Running;
}

void UiModel::Impl::ReinitView()
{
  m_View->Init();
}

void UiModel::Impl::UpdateList()
{
  m_View->SetListDirty(true);
  m_View->SetEntryDirty(true);
}

void UiModel::Impl::UpdateStatus()
{
  m_View->SetStatusDirty(true);
  m_View->SetEntryDirty(true);
}

void UiModel::Impl::UpdateHistory()
{
  m_View->SetHistoryDirty(true);
  m_View->SetEntryDirty(true);
}

void UiModel::Impl::UpdateHelp()
{
  m_View->SetHelpDirty(true);
  m_View->SetEntryDirty(true);
}

void UiModel::Impl::UpdateEntry()
{
  EnsureDraft();
  if (!m_EditMessageActive && m_CurrentChat != s_ChatNone)
  {
    const auto text = StrUtil::ToString(m_EntryStr[m_CurrentChat.first][m_CurrentChat.second]);
    if (m_LocalFeatures.GetDraft(m_CurrentChat) != text)
    {
      m_LocalFeatures.SetDraft(m_CurrentChat, text, false);
      m_DraftChangedMs = TimeUtil::GetCurrentTimeMSec();
    }
  }
  m_View->SetEntryDirty(true);
}

std::wstring& UiModel::Impl::GetEntryStr()
{
  EnsureDraft();
  return m_EntryStr[m_CurrentChat.first][m_CurrentChat.second];
}

int& UiModel::Impl::GetEntryPos()
{
  return m_EntryPos[m_CurrentChat.first][m_CurrentChat.second];
}

std::vector<std::pair<std::string, std::string>>& UiModel::Impl::GetChatVec()
{
  return m_ChatVec;
}

std::vector<std::pair<std::string, std::string>>& UiModel::Impl::GetChatVecLock()
{
  return GetChatVec();
}

std::unordered_map<std::string, std::unordered_map<std::string, ContactInfo>> UiModel::Impl::GetContactInfos()
{
  return m_ContactInfos;
}

int64_t UiModel::Impl::GetContactInfosUpdateTime()
{
  return m_ContactInfosUpdateTime;
}

int64_t UiModel::Impl::GetGroupMembersUpdateTime()
{
  return m_GroupMembersUpdateTime;
}

std::pair<std::string, std::string>& UiModel::Impl::GetCurrentChat()
{
  return m_CurrentChat;
}

bool UiModel::Impl::IsCurrentChat(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  return ((p_ProfileId == m_CurrentChat.first) && (p_ChatId == m_CurrentChat.second));
}

int& UiModel::Impl::GetCurrentChatIndex()
{
  return m_CurrentChatIndex;
}

std::unordered_map<std::string, ChatMessage>& UiModel::Impl::GetMessages(const std::string& p_ProfileId,
                                                                         const std::string& p_ChatId)
{
  return m_Messages[p_ProfileId][p_ChatId];
}

std::vector<std::string>& UiModel::Impl::GetMessageVec(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  return m_MessageVec[p_ProfileId][p_ChatId];
}

int& UiModel::Impl::GetMessageOffset(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  return m_MessageOffset[p_ProfileId][p_ChatId];
}

bool UiModel::Impl::GetSelectMessageActive()
{
  return m_SelectMessageActive;
}

void UiModel::Impl::SetSelectMessageActive(bool p_SelectMessageActive)
{
  m_SelectMessageActive = p_SelectMessageActive;
  if (!p_SelectMessageActive) m_ReplyQuotes.erase(m_CurrentChat);
  SetHelpOffset(0);
  UpdateHelp();
  UpdateStatus();
}

std::string UiModel::Impl::GetModeTag()
{
  std::string tag;
  if (GetEditMessageActive()) tag = "[EDIT]";
  else if (GetSelectMessageActive()) tag = "[SELECT]";

  if (!m_ReadReceipts)
  {
    const std::string markRead = UiKeyConfig::GetKeyDisplay("mark_read");
    const bool unread = HasUnreadIncoming(m_CurrentChat.first, m_CurrentChat.second);
    if (!tag.empty()) tag += " ";
    tag += (unread && !markRead.empty()) ? "[RECEIPTS OFF: " + markRead + " marks loaded messages read]" : "[RECEIPTS OFF]";
  }

  return tag;
}

bool UiModel::Impl::HasUnreadIncoming(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  for (const auto& message : m_Messages[p_ProfileId][p_ChatId])
  {
    if (!message.second.isOutgoing && !message.second.isRead) return true;
  }

  return false;
}

void UiModel::Impl::OnKeyToggleReadReceipts()
{
  AnyUserKeyInput();
  m_ReadReceipts = !m_ReadReceipts;
  UiConfig::SetBool("read_receipts", m_ReadReceipts);
  // Turning receipts back on marks what is on screen, as it always did.
  UpdateHistory();
  UpdateStatus();
  UpdateHelp();
}

void UiModel::Impl::OnKeyMarkRead()
{
  AnyUserKeyInput();
  const std::string profileId = m_CurrentChat.first;
  const std::string chatId = m_CurrentChat.second;
  if (profileId.empty() || chatId.empty()) return;

  std::vector<std::string> unreadIds;
  for (const auto& message : m_Messages[profileId][chatId])
  {
    if (!message.second.isOutgoing && !message.second.isRead) unreadIds.push_back(message.first);
  }

  m_ExplicitMarkRead = true;
  for (const auto& msgId : unreadIds)
  {
    MarkRead(profileId, chatId, msgId, true /*p_WasUnread*/);
  }
  m_ExplicitMarkRead = false;

  UpdateHistory();
  UpdateStatus();
}

std::string UiModel::Impl::GetModeContext(int p_SnippetW)
{
  // Shown in the status bar while replying or editing; the help bar has the keys.
  static const bool modeHint = UiConfig::GetBool("entry_mode_hint");
  if (!modeHint) return "";
  if (!GetEditMessageActive() && !GetSelectMessageActive()) return "";

  if (GetEditMessageActive())
  {
    return "\xe2\x9c\x8e Editing your message";
  }

  ChatMessage reply;
  AddQuoteFromSelectedMessage(reply);
  if (reply.quotedId.empty() && reply.quotedText.empty()) return "";

  const std::string& profileId = m_CurrentChat.first;
  std::string sender = "you";
  const auto protocol = m_Protocols.find(profileId);
  const std::string selfId = (protocol != m_Protocols.end() && protocol->second) ? protocol->second->GetSelfId() : "";
  if (!reply.quotedSender.empty() && !IsContactSelf(profileId, reply.quotedSender) &&
      (reply.quotedSender != selfId))
  {
    sender = GetContactListName(profileId, reply.quotedSender, true /*p_AllowId*/, true /*p_AllowAlias*/);
  }

  std::string text = reply.quotedText.substr(0, reply.quotedText.find('\n'));
  if (text.empty()) text = "message";
  text = StrUtil::ToString(StrUtil::TrimWString(StrUtil::ToWString(text), std::max(4, p_SnippetW)));
  // "(edited quote)" comes before the snippet so trimming can't hide it.
  const bool customQuote = (m_ReplyQuotes.find(m_CurrentChat) != m_ReplyQuotes.end());
  return "\xe2\x86\xb3 Reply to " + sender + (customQuote ? " (edited quote)" : "") + ": \xe2\x80\x9c" + text +
    "\xe2\x80\x9d";
}

bool UiModel::Impl::GetListDialogActive()
{
  return m_ListDialogActive;
}

void UiModel::Impl::SetListDialogActive(bool p_ListDialogActive)
{
  m_ListDialogActive = p_ListDialogActive;
  SetHelpOffset(0);
  UpdateHelp();
}

bool UiModel::Impl::GetFileListDialogActive()
{
  return m_FileListDialogActive;
}

void UiModel::Impl::SetFileListDialogActive(bool p_FileListDialogActive)
{
  m_FileListDialogActive = p_FileListDialogActive;
  SetHelpOffset(0);
  UpdateHelp();
}

bool UiModel::Impl::GetMessageDialogActive()
{
  return m_MessageDialogActive;
}

void UiModel::Impl::SetMessageDialogActive(bool p_MessageDialogActive)
{
  m_MessageDialogActive = p_MessageDialogActive;
  SetHelpOffset(0);
  UpdateHelp();
}

bool UiModel::Impl::GetEditMessageActive()
{
  return m_EditMessageActive;
}

void UiModel::Impl::SetEditMessageActive(bool p_EditMessageActive)
{
  if (!p_EditMessageActive && m_EditMessageActive)
  {
    m_EntryStr[m_EditMessageChat.first][m_EditMessageChat.second] = std::move(m_EditDraft);
    m_EntryPos[m_EditMessageChat.first][m_EditMessageChat.second] = m_EditDraftPos;
  }
  m_EditMessageActive = p_EditMessageActive;
  if (!m_EditMessageActive)
  {
    m_EditMessageId.clear();
    m_EditMessageChat = s_ChatNone;
    m_EditDraft.clear();
    m_EditDraftPos = 0;
  }

  SetHelpOffset(0);
  UpdateHelp();
  UpdateStatus();
}

bool UiModel::Impl::GetFindMessageActive()
{
  return m_FindMessageActive;
}

void UiModel::Impl::SetFindMessageActive(bool p_FindMessageActive)
{
  m_FindMessageActive = p_FindMessageActive;
}

void UiModel::Impl::SetHelpOffset(int p_HelpOffset)
{
  m_HelpOffset = p_HelpOffset;
  UpdateHelp();
}

int UiModel::Impl::GetHelpOffset()
{
  return m_HelpOffset;
}

bool UiModel::Impl::GetEmojiEnabled()
{
  return m_View->GetEmojiEnabled();
}

bool UiModel::Impl::GetEmojiEnabledLock()
{
  return GetEmojiEnabled();
}

bool UiModel::Impl::IsCurrentChatSet()
{
  return (m_CurrentChatIndex >= 0);
}

bool UiModel::Impl::SetCurrentChatIndexIfNotSet()
{
  // Detached sync startup waits for a real user key before opening any chat.
  if (m_DeferInitialChat) return false;
  if ((m_CurrentChatIndex >= 0) || (m_ChatVec.empty())) return false;

  m_CurrentChatIndex = 0;
  m_CurrentChat = m_ChatVec.at(m_CurrentChatIndex);
  EnsureDraft();

  UpdateHistory();
  return true;
}

void UiModel::Impl::SetTerminalActive(bool p_TerminalActive)
{
  if (p_TerminalActive != m_TerminalActive)
  {
    m_TerminalActive = p_TerminalActive;
    LOG_TRACE("set terminal active %d", m_TerminalActive);

    static const bool onlineStatusDynamic = UiConfig::GetBool("online_status_dynamic");
    if (onlineStatusDynamic)
    {
      for (auto& protocol : m_Protocols)
      {
        const std::string& profileId = protocol.first;
        SetStatusOnline(profileId, AnnounceOnline(profileId));
      }
    }

    if (m_TerminalActive)
    {
      UpdateHistory(); // refresh history as we may need to mark messages as read
    }
  }
}

void UiModel::Impl::DesktopNotify(const std::string& p_Name, const std::string& p_Text)
{
  static const bool desktopNotifyEnabled = UiConfig::GetBool("desktop_notify_enabled");
  if (!desktopNotifyEnabled) return;

  static const std::string cmdTemplate = [this]()
  {
    std::string desktopNotifyCommand = UiConfig::GetStr("desktop_notify_command");
    if (desktopNotifyCommand.empty())
    {
#if defined(__APPLE__)
      const std::string command = "osascript";
#else
      const std::string command = "notify-send";
#endif
      std::string output;
      if (RunCommand("which " + command + " | head -1", &output))
      {
        if (!output.empty())
        {
          if (output.find("/osascript") != std::string::npos)
          {
            desktopNotifyCommand = "osascript -e 'display notification \"%1: %2\" with title \"nchat\"'";
          }
          else if (output.find("/notify-send") != std::string::npos)
          {
            desktopNotifyCommand = "notify-send 'nchat' '%1: %2'";
          }
        }
      }

      if (desktopNotifyCommand.empty())
      {
        LOG_WARNING("command '%s' not found", command.c_str());
      }
    }

    return desktopNotifyCommand;
  }();

  if (cmdTemplate.empty()) return;

  // clean up sender name and text
  std::string name = p_Name;
  std::string text = p_Text;
  name.erase(remove_if(name.begin(), name.end(),
                       [](char c) { return ((c == '\'') || (c == '%') || (c == '"')); }),
             name.end());
  text.erase(remove_if(text.begin(), text.end(),
                       [](char c) { return ((c == '\'') || (c == '%') || (c == '"')); }),
             text.end());

  // insert sender name and text into command
  std::string cmd = cmdTemplate;
  StrUtil::ReplaceString(cmd, "%1", name);
  StrUtil::ReplaceString(cmd, "%2", text);

  // run command
  RunCommand(cmd);
}

void UiModel::Impl::SetHistoryInteraction(bool p_HistoryInteraction)
{
  static const bool markReadOnView = UiConfig::GetBool("mark_read_on_view");
  if (!markReadOnView && !m_HistoryInteraction && p_HistoryInteraction)
  {
    UpdateHistory();
  }

  m_HistoryInteraction = p_HistoryInteraction;
}

bool UiModel::Impl::IsAttachmentDownloaded(const FileInfo& p_FileInfo)
{
  if (p_FileInfo.fileStatus == FileStatusNone)
  {
    LOG_WARNING("message attachment has invalid status");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusDownloading)
  {
    LOG_DEBUG("message attachment is downloading");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusDownloadFailed)
  {
    LOG_WARNING("message attachment download failed");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusNotDownloaded)
  {
    LOG_DEBUG("message attachment is not downloaded");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusDownloaded)
  {
    std::string filePath = p_FileInfo.filePath;
    if (filePath.empty())
    {
      LOG_WARNING("message attachment %s empty path", filePath.c_str());
      return false;
    }
    else if (filePath.at(0) != '/')
    {
      LOG_WARNING("message attachment %s is not an absolute path", filePath.c_str());
      return false;
    }
    else if (!FileUtil::Exists(filePath))
    {
      LOG_WARNING("message attachment %s does not exist", filePath.c_str());
      return false;
    }
    else
    {
      LOG_DEBUG("message attachment %s exists", filePath.c_str());
      return true;
    }
  }

  LOG_WARNING("message attachment unexpected state");
  return false;
}

bool UiModel::Impl::IsAttachmentDownloadable(const FileInfo& p_FileInfo)
{
  const bool hasFileId = !p_FileInfo.fileId.empty();

  if (p_FileInfo.fileStatus == FileStatusNone)
  {
    LOG_WARNING("message attachment has invalid status");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusDownloading)
  {
    LOG_DEBUG("message attachment is already downloading");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusDownloadFailed)
  {
    LOG_WARNING("message attachment download failed");
    return false;
  }
  else if (p_FileInfo.fileStatus == FileStatusNotDownloaded)
  {
    LOG_DEBUG("message attachment is not downloaded %d", hasFileId);
    return hasFileId;
  }
  else if (p_FileInfo.fileStatus == FileStatusDownloaded)
  {
    std::string filePath = p_FileInfo.filePath;
    if (filePath.empty())
    {
      LOG_WARNING("message attachment %s empty path %d", filePath.c_str(), hasFileId);
      return hasFileId;
    }
    else if (filePath.at(0) != '/')
    {
      LOG_WARNING("message attachment %s is not an absolute path %d", filePath.c_str(), hasFileId);
      return hasFileId;
    }
    else if (!FileUtil::Exists(filePath))
    {
      LOG_WARNING("message attachment %s does not exist %d", filePath.c_str(), hasFileId);
      return hasFileId;
    }
    else
    {
      LOG_WARNING("message attachment %s exists", filePath.c_str());
      return false;
    }
  }

  LOG_WARNING("message attachment unexpected state");
  return false;
}

void UiModel::Impl::SanitizeEntryStr(std::string& p_Str)
{
  static const int tabSize = UiConfig::GetNum("tab_size");
  StrUtil::ReplaceString(p_Str, "\t", std::string(tabSize, ' '));
}

std::string UiModel::Impl::GetSelectedMessageText()
{
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const int messageOffset = m_MessageOffset[profileId][chatId];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];

  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end())
  {
    LOG_WARNING("error finding message id");
    return "";
  }

  std::string msgId = *it;
  auto mit = messages.find(msgId);
  if (mit == messages.end())
  {
    LOG_WARNING("error finding message");
    return "";
  }

  return mit->second.text;
}

void UiModel::Impl::Cut()
{
  AnyUserKeyInput();

  {
    std::string profileId = m_CurrentChat.first;
    std::string chatId = m_CurrentChat.second;
    int& entryPos = m_EntryPos[profileId][chatId];
    std::wstring& entryStr = m_EntryStr[profileId][chatId];

    std::string text = StrUtil::ToString(entryStr);
    Clipboard::SetText(text);

    entryStr.clear();
    entryPos = 0;

    SetTyping(profileId, chatId, true);
    UpdateEntry();
  }
}

void UiModel::Impl::Copy()
{
  AnyUserKeyInput();

  if (GetSelectMessageActive())
  {
    std::string text = UiModel::Impl::GetSelectedMessageText();
    Clipboard::SetText(text);
  }
  else
  {
    std::string profileId = m_CurrentChat.first;
    std::string chatId = m_CurrentChat.second;
    std::wstring& entryStr = m_EntryStr[profileId][chatId];

    std::string text = StrUtil::ToString(entryStr);
    Clipboard::SetText(text);
  }
}

void UiModel::Impl::Paste()
{
  AnyUserKeyInput();

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  int& entryPos = m_EntryPos[profileId][chatId];
  std::wstring& entryStr = m_EntryStr[profileId][chatId];

  std::string text = Clipboard::GetText();
  text = StrUtil::Textize(text);
  if (m_View->GetEmojiEnabled())
  {
    text = StrUtil::Emojize(text, true /*p_Pad*/);
  }

  SanitizeEntryStr(text);
  std::wstring wtext = StrUtil::ToWString(text);
  entryStr.insert(entryPos, wtext);
  entryPos += wtext.size();

  SetTyping(profileId, chatId, true);
  UpdateEntry();
}

void UiModel::Impl::Clear(bool p_AllowUndo)
{
  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  int& entryPos = m_EntryPos[profileId][chatId];
  std::wstring& entryStr = m_EntryStr[profileId][chatId];

  static const bool undoClearInputEnabled = (UiConfig::GetNum("undo_clear_input") == 1);
  if (undoClearInputEnabled && p_AllowUndo)
  {
    if (entryStr.empty())
    {
      if (!m_EntryStrCleared[profileId][chatId].empty())
      {
        entryStr = m_EntryStrCleared[profileId][chatId];
        entryPos = m_EntryPosCleared[profileId][chatId];
        m_EntryStrCleared[profileId][chatId].clear();
      }
    }
    else
    {
      m_EntryStrCleared[profileId][chatId] = entryStr;
      m_EntryPosCleared[profileId][chatId] = entryPos;
      entryStr.clear();
      entryPos = 0;
    }
  }
  else
  {
    entryStr.clear();
    entryPos = 0;
  }

  UpdateEntry();
}

bool UiModel::Impl::PreEditMsg(std::string& p_ProfileId, std::string& p_ChatId, std::string& p_MsgId,
                               std::string& p_MsgDialogText)
{
  p_ProfileId = m_CurrentChat.first;
  const bool nativePermissions = HasProtocolFeature(p_ProfileId, FeatureEditMessagePermissions);
  if (!HasProtocolFeature(p_ProfileId, FeatureEditMessagesWithinTwoDays) &&
      !HasProtocolFeature(p_ProfileId, FeatureEditMessagesWithinFifteenMins) && !nativePermissions)
  {
    p_MsgDialogText = "Protocol does not support editing.";
    return false;
  }

  p_ChatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[p_ProfileId][p_ChatId];
  const int messageOffset = m_MessageOffset[p_ProfileId][p_ChatId];
  if (messageOffset < 0 || messageOffset >= static_cast<int>(messageVec.size()))
  {
    LOG_WARNING("error finding message id");
    return false;
  }

  p_MsgId = messageVec[messageOffset];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  const auto message = messages.find(p_MsgId);
  if (message == messages.end() || message->second.isDeleted)
  {
    p_MsgDialogText = "This message is no longer available to edit.";
    return false;
  }
  const ChatMessage& chatMessage = message->second;
  if (!chatMessage.isOutgoing && !nativePermissions)
  {
    p_MsgDialogText = "Received messages cannot be edited.";
    return false;
  }

  const time_t timeNow = time(NULL);
  const time_t timeSent = (time_t)(chatMessage.timeSent / 1000);
  const time_t messageAgeSec = timeNow - timeSent;
  static const time_t twoDaysSec = 48 * 3600;
  static const time_t fifteenMinsSec = 15 * 60;

  if (!nativePermissions && HasProtocolFeature(p_ProfileId, FeatureEditMessagesWithinTwoDays) &&
      (messageAgeSec >= twoDaysSec))
  {
    p_MsgDialogText = "Messages older than 48 hours cannot be edited.";
    return false;
  }
  else if (!nativePermissions && HasProtocolFeature(p_ProfileId, FeatureEditMessagesWithinFifteenMins) &&
           (messageAgeSec >= fifteenMinsSec))
  {
    p_MsgDialogText = "Messages older than 15 minutes cannot be edited.";
    return false;
  }

  return true;
}

void UiModel::Impl::StartEditMsg(const std::string& p_ProfileId, const std::string& p_ChatId,
                                 const std::string& p_MsgId)
{
  AnyUserKeyInput();
  if (GetEditMessageActive() || m_CurrentChat != std::make_pair(p_ProfileId, p_ChatId)) return;
  const auto& messages = m_Messages[p_ProfileId][p_ChatId];
  const auto message = messages.find(p_MsgId);
  if (message == messages.end() || message->second.isDeleted ||
      (!message->second.isOutgoing && !HasProtocolFeature(p_ProfileId, FeatureEditMessagePermissions))) return;
  EnsureDraft();
  m_EditMessageChat = m_CurrentChat;
  m_EditDraft = m_EntryStr[p_ProfileId][p_ChatId];
  m_EditDraftPos = m_EntryPos[p_ProfileId][p_ChatId];
  m_EditMessageId = p_MsgId;
  SetEditMessageActive(true);

  std::string text = message->second.text;
  text = StrUtil::Textize(text);
  if (m_View->GetEmojiEnabled())
  {
    text = StrUtil::Emojize(text, true /*p_Pad*/);
  }

  int& entryPos = m_EntryPos[p_ProfileId][p_ChatId];
  std::wstring& entryStr = m_EntryStr[p_ProfileId][p_ChatId];

  std::wstring wtext = StrUtil::ToWString(text);
  entryStr = wtext;
  entryPos = wtext.size();

  UpdateEntry();
}

void UiModel::Impl::SaveEditMessage()
{
  if (!GetEditMessageActive()) return;

  if (m_CurrentChat != m_EditMessageChat)
  {
    LOG_WARNING("discard edit after chat changed");
    SetEditMessageActive(false);
    UpdateEntry();
    return;
  }

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  std::wstring& entryStr = m_EntryStr[profileId][chatId];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
  const auto message = messages.find(m_EditMessageId);
  if (message == messages.end() || message->second.isDeleted ||
      (!message->second.isOutgoing && !HasProtocolFeature(profileId, FeatureEditMessagePermissions)))
  {
    LOG_WARNING("discard edit for unavailable message %s", m_EditMessageId.c_str());
    SetEditMessageActive(false);
    UpdateEntry();
    return;
  }
  const ChatMessage& chatMessage = message->second;

  if (entryStr.empty()) return;

  std::shared_ptr<EditMessageRequest> editMessageRequest =
    std::make_shared<EditMessageRequest>();
  editMessageRequest->chatId = chatId;
  editMessageRequest->msgId = m_EditMessageId;

  // copy original message (time sent, quote id, etc)
  editMessageRequest->chatMessage = chatMessage;

  // prepare a new FileInfo struct if original message has a file
  if (!chatMessage.fileInfo.empty())
  {
    FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(chatMessage.fileInfo);
    fileInfo.fileType = FileUtil::GetMimeType(fileInfo.filePath);
    editMessageRequest->chatMessage.fileInfo = ProtocolUtil::FileInfoToHex(fileInfo);
  }

  // update text content
  editMessageRequest->chatMessage.text = EntryStrToSendStr(entryStr);
  editMessageRequest->chatMessage.mentions = ParseMentions(profileId, chatId,
                                                           editMessageRequest->chatMessage.text);
  SendProtocolRequest(profileId, editMessageRequest);

  SetEditMessageActive(false);
  UpdateEntry();
}

void UiModel::Impl::OnKeyCancel()
{
  AnyUserKeyInput();
  if (GetEditMessageActive())
  {
    SetEditMessageActive(false);
    UpdateEntry();
    return;
  }

  // Leaving message selection is the expected meaning of cancel there; clearing
  // the draft from select mode lost text the user could not see being typed.
  if (GetSelectMessageActive())
  {
    LeaveSelectMessage();
    return;
  }

  Clear(true /*p_AllowUndo*/);
}

void UiModel::Impl::OnKeyEscape()
{
  AnyUserKeyInput();
  // Cancel the innermost state only. Escape never clears or sends a draft.
  if (GetEditMessageActive())
  {
    SetEditMessageActive(false);
    UpdateEntry();
  }
  else if (GetSelectMessageActive())
  {
    LeaveSelectMessage();
  }
}

void UiModel::Impl::SelectNewestMessage()
{
  if (GetEditMessageActive()) return;
  if (m_Messages[m_CurrentChat.first][m_CurrentChat.second].empty()) return;

  ResetMessageOffset();
  SetSelectMessageActive(true);
  UpdateHistory();
}

void UiModel::Impl::LeaveSelectMessage()
{
  ResetMessageOffset();
  SetSelectMessageActive(false);
  UpdateHistory();
  UpdateEntry();
}

std::string UiModel::Impl::EntryStrToSendStr(const std::wstring& p_EntryStr)
{
  std::string str;
  if (m_View->GetEmojiEnabled())
  {
    std::wstring wstr = p_EntryStr;
    wstr.erase(std::remove(wstr.begin(), wstr.end(), EMOJI_PAD), wstr.end());
    str = StrUtil::ToString(wstr);
  }
  else
  {
    std::wstring wstr = p_EntryStr;
    str = StrUtil::Emojize(StrUtil::ToString(wstr));
  }

  return str;
}

void UiModel::Impl::OnKeySpell()
{
  AnyUserKeyInput();

  static const std::string cmd = [this]()
  {
    std::string spellCheckCommand = UiConfig::GetStr("spell_check_command");
    if (spellCheckCommand.empty())
    {
      std::string output;
      if (RunCommand("which aspell ispell | head -1", &output))
      {
        if (!output.empty())
        {
          if (output.find("/aspell") != std::string::npos)
          {
            spellCheckCommand = "aspell -c";
          }
          else if (output.find("/ispell") != std::string::npos)
          {
            spellCheckCommand = "ispell -o -x";
          }
        }
      }

      if (spellCheckCommand.empty())
      {
        LOG_WARNING("command 'aspell' or 'ispell' not found");
      }
    }

    return spellCheckCommand;
  }();

  if (!cmd.empty())
  {
    CallExternalEdit(cmd);
  }
}

void UiModel::Impl::OnKeyExtEdit()
{
  AnyUserKeyInput();
  static const std::string editorCmd = []()
  {
    std::string messageEditCommand = UiConfig::GetStr("message_edit_command");
    if (messageEditCommand.empty())
    {
      messageEditCommand = std::string(getenv("EDITOR") ? getenv("EDITOR") : "nano");
    }

    return messageEditCommand;
  }();

  CallExternalEdit(editorCmd);
}

void UiModel::Impl::CallExternalEdit(const std::string& p_EditorCmd)
{

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;
  std::wstring& entryStr = m_EntryStr[profileId][chatId];
  int& entryPos = m_EntryPos[profileId][chatId];

  TerminalControlPause();
  std::string tempPath = FileUtil::GetTempDir() + "/compose.md";
  std::string composeStr = StrUtil::ToString(entryStr);
  FileUtil::WriteFile(tempPath, composeStr);
  const std::string cmd = p_EditorCmd + " " + tempPath;
  LOG_DEBUG("launching external editor: %s", cmd.c_str());
  int rv = SysUtil::System(cmd);
  if (rv == 0)
  {
    LOG_DEBUG("external editor exited successfully");
    std::string str = FileUtil::ReadFile(tempPath);

    // trim trailing linebreak
    if (!str.empty() && str.back() == '\n')
    {
      str = str.substr(0, str.length() - 1);
    }

    entryStr = StrUtil::ToWString(str);
    entryPos = (int)entryStr.size();
  }
  else
  {
    LOG_WARNING("external editor exited with %d", rv);
  }

  FileUtil::RmFile(tempPath);
  TerminalControlResume();
  UpdateEntry();
}

const std::pair<std::string, std::string>& UiModel::Impl::GetNextChat()
{
  if (m_ChatVec.empty()) return s_ChatNone;

  const int chatIndex = std::max(m_CurrentChatIndex, 0);
  int nextChatIndex = chatIndex + 1;
  if (nextChatIndex >= (int)m_ChatVec.size())
  {
    nextChatIndex = 0;
  }

  const std::pair<std::string, std::string>& nextChat = m_ChatVec.at(nextChatIndex);
  return nextChat;
}

std::string UiModel::Impl::PreExtCall()
{
  AnyUserKeyInput();
  const std::string phone = GetContactPhone(m_CurrentChat.first, m_CurrentChat.second);
  return phone;
}

void UiModel::Impl::StartExtCall(const std::string& p_Phone)
{
  static const std::string cmdTemplate = []()
  {
    std::string callCommand = UiConfig::GetStr("call_command");
    if (callCommand.empty())
    {
#if defined(__APPLE__)
      callCommand = "open 'tel://%1' &";
#else
      callCommand = "xdg-open >/dev/null 2>&1 'tel://%1' &";
#endif
    }

    return callCommand;
  }();

  std::string cmd = cmdTemplate;
  StrUtil::ReplaceString(cmd, "%1", StrUtil::EscapeSingleQuote(p_Phone));

  RunProgram(cmd);
}

void UiModel::Impl::SendProtocolRequest(const std::string& p_ProfileId, std::shared_ptr<RequestMessage> p_Request)
{
  if (!m_Protocols.count(p_ProfileId))
  {
    LOG_WARNING("no profile \"%s\"", p_ProfileId.c_str());
    return;
  }

  m_Protocols[p_ProfileId]->SendRequest(p_Request);
}

bool UiModel::Impl::HasProtocolFeature(const std::string& p_ProfileId, ProtocolFeature p_ProtocolFeature)
{
  if (!m_Protocols.count(p_ProfileId))
  {
    LOG_WARNING("no profile \"%s\"", p_ProfileId.c_str());
    return false;
  }

  return m_Protocols[p_ProfileId]->HasFeature(p_ProtocolFeature);
}

std::string UiModel::Impl::GetSelfId(const std::string& p_ProfileId)
{
  if (!m_Protocols.count(p_ProfileId))
  {
    LOG_WARNING("no profile \"%s\"", p_ProfileId.c_str());
    return "";
  }

  return m_Protocols[p_ProfileId]->GetSelfId();
}

bool UiModel::Impl::IsMultipleProfiles()
{
  static bool isMultipleProfiles = (m_Protocols.size() > 1);
  return isMultipleProfiles;
}

std::string UiModel::Impl::GetProfileDisplayName(const std::string& p_ProfileId)
{
  static std::map<std::string, std::string> s_DisplayNames = [&]()
  {
    std::map<std::string, int> protocolCount;
    for (const auto& protocol : m_Protocols)
    {
      protocolCount[StrUtil::GetProtocolName(protocol.first)]++;
    }

    std::map<std::string, std::string> displayNames;
    for (const auto& protocol : m_Protocols)
    {
      std::string displayName = protocol.second->GetProfileDisplayName();
      if (displayName.empty())
      {
        std::string protocolName = StrUtil::GetProtocolName(protocol.first);
        if (protocolCount[protocolName] > 1)
        {
          // use full profile name
          displayName = protocol.first;
        }
        else
        {
          // use only protocol name
          displayName = protocolName;
        }
      }

      displayNames[protocol.first] = displayName;
    }

    return displayNames;
  }();

  return s_DisplayNames[p_ProfileId];
}

std::string UiModel::Impl::GetProfileSuffix(const std::string& p_ProfileId)
{
  return IsMultipleProfiles() ? " @ " + GetProfileDisplayName(p_ProfileId) : "";
}

void UiModel::Impl::OnKeyQuit()
{
  AnyUserKeyInput();
  Quit();
}

void UiModel::Impl::Quit()
{
  m_Running = false;
}

void UiModel::Impl::EntryConvertEmojiEnabled()
{
  const bool emojiEnabled = GetEmojiEnabled();
  const auto convert = [emojiEnabled](std::wstring text)
  {
    if (!emojiEnabled)
    {
      text.erase(std::remove(text.begin(), text.end(), EMOJI_PAD), text.end());
      return StrUtil::ToWString(StrUtil::Textize(StrUtil::ToString(text)));
    }
    return StrUtil::ToWString(StrUtil::Emojize(StrUtil::ToString(text), true));
  };
  const auto convertEntry = [&convert](std::wstring& text, int& pos)
  {
    const auto prefix = convert(text.substr(0, NumUtil::Bound(0, pos, static_cast<int>(text.size()))));
    text = convert(text);
    pos = static_cast<int>(std::min(prefix.size(), text.size()));
  };
  convertEntry(m_EntryStr[m_CurrentChat.first][m_CurrentChat.second],
    m_EntryPos[m_CurrentChat.first][m_CurrentChat.second]);
  if (m_EditMessageActive) convertEntry(m_EditDraft, m_EditDraftPos);
}

void UiModel::Impl::SetProtocolUiControl(const std::string& p_ProfileId, bool& p_IsTakeControl)
{
  if (p_IsTakeControl)
  {
    if (m_ProtocolUiControl.empty())
    {
      m_ProtocolUiControl = p_ProfileId;
      LOG_TRACE("set protocol ui control ok \"%s\"", m_ProtocolUiControl.c_str());
    }
    else if (m_ProtocolUiControl == p_ProfileId)
    {
      LOG_TRACE("set protocol ui control ok duplicate \"%s\"", m_ProtocolUiControl.c_str());
    }
    else
    {
      p_IsTakeControl = false; // indicate failure to caller, as no point waiting under lock
      LOG_TRACE("set protocol ui control failed, owned by \"%s\"", m_ProtocolUiControl.c_str());
    }
  }
  else
  {
    if (m_ProtocolUiControl == p_ProfileId)
    {
      m_ProtocolUiControl.clear();
      LOG_TRACE("set protocol ui control cleared ok");
    }
    else
    {
      LOG_WARNING("set protocol ui control invalid state \"%s\" != \"%s\"",
                  m_ProtocolUiControl.c_str(), p_ProfileId.c_str());
    }
  }
}

bool UiModel::Impl::IsProtocolUiControlActive()
{
  return !m_ProtocolUiControl.empty();
}

void UiModel::Impl::HandleProtocolUiControlStart()
{
  LOG_TRACE("handle protocol ui control start");
  endwin();
}

void UiModel::Impl::HandleProtocolUiControlEnd()
{
  LOG_TRACE("handle protocol ui control end");
  refresh();

  wint_t key = 0;
  while (UiKeyInput::GetWch(&key) != ERR)
  {
    // Discard any remaining input
  }
}

bool UiModel::Impl::PreReact(std::string& p_ProfileId, std::string& p_ChatId, std::string& p_SenderId,
                             std::string& p_MsgId, std::string& p_SelfEmoji, bool& p_HasLimitedReactions)
{
  p_ProfileId = m_CurrentChat.first;
  p_ChatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[p_ProfileId][p_ChatId];
  const int messageOffset = m_MessageOffset[p_ProfileId][p_ChatId];
  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end()) return false;

  p_MsgId = *it;
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[p_ProfileId][p_ChatId];
  auto mit = messages.find(p_MsgId);
  if (mit == messages.end())
  {
    LOG_WARNING("message %s missing", p_MsgId.c_str());
    return false;
  }
  else
  {
    p_SenderId = mit->second.senderId;
    auto sit = mit->second.reactions.senderEmojis.find(s_ReactionsSelfId);
    if (sit != mit->second.reactions.senderEmojis.end())
    {
      p_SelfEmoji = sit->second;
    }
  }

  p_HasLimitedReactions = HasProtocolFeature(p_ProfileId, FeatureLimitedReactions);
  if (p_HasLimitedReactions)
  {
    LOG_TRACE("request available reactions");
    m_AvailableReactionsPending[p_ProfileId][p_ChatId] = true;
    std::shared_ptr<GetAvailableReactionsRequest> getAvailableReactionsRequest =
      std::make_shared<GetAvailableReactionsRequest>();
    getAvailableReactionsRequest->chatId = p_ChatId;
    getAvailableReactionsRequest->msgId = p_MsgId;
    SendProtocolRequest(p_ProfileId, getAvailableReactionsRequest);
  }

  return true;
}

void UiModel::Impl::SetReact(const std::string& p_ProfileId, const std::string& p_ChatId, const std::string& p_SenderId,
                             const std::string& p_MsgId, const std::string& p_SelfEmoji, const std::string& p_Emoji)
{
  if (p_Emoji != p_SelfEmoji)
  {
    std::shared_ptr<SendReactionRequest> sendReactionRequest = std::make_shared<SendReactionRequest>();
    sendReactionRequest->chatId = p_ChatId;
    sendReactionRequest->senderId = p_SenderId;
    sendReactionRequest->msgId = p_MsgId;
    sendReactionRequest->emoji = p_Emoji;
    sendReactionRequest->prevEmoji = p_SelfEmoji;
    SendProtocolRequest(p_ProfileId, sendReactionRequest);

    UpdateHistory();
  }

  ReinitView();
}

void UiModel::Impl::GetAvailableEmojis(std::set<std::string>& p_AvailableEmojis, bool& p_Pending)
{

  std::string profileId = m_CurrentChat.first;
  std::string chatId = m_CurrentChat.second;

  p_AvailableEmojis.clear();
  p_Pending = m_AvailableReactionsPending[profileId][chatId];
  auto it = m_AvailableReactions[profileId].find(chatId);
  if (it != m_AvailableReactions[profileId].end())
  {
    p_AvailableEmojis = it->second;
  }

  LOG_DEBUG("get available reactions %d pending %d", p_AvailableEmojis.size(), p_Pending);
}

void UiModel::Impl::OnKeyJumpQuoted()
{
  AnyUserKeyInput();

  if (!GetSelectMessageActive() || GetEditMessageActive()) return;

  std::string quotedId;
  const std::string profileId = m_CurrentChat.first;
  const std::string chatId = m_CurrentChat.second;
  std::string& oldestMessageId = m_OldestMessageId[profileId][chatId];

  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  int& messageOffset = m_MessageOffset[profileId][chatId];
  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end()) return;

  std::string msgId = *it;
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];
  auto mit = messages.find(msgId);
  if (mit == messages.end())
  {
    LOG_WARNING("message %s not fetched by ui", msgId.c_str());
    return;
  }
  else
  {
    quotedId = mit->second.quotedId;
  }

  if (quotedId.empty())
  {
    LOG_WARNING("message %s has no quoted message", msgId.c_str());
    return;
  }

  std::shared_ptr<FindMessageRequest> findMessageRequest = std::make_shared<FindMessageRequest>();
  findMessageRequest->chatId = chatId;
  findMessageRequest->lastMsgId = oldestMessageId;
  findMessageRequest->findMsgId = quotedId;
  SendProtocolRequest(profileId, findMessageRequest);
}

void UiModel::Impl::OnKeyJumpPinned()
{
  AnyUserKeyInput();

  const std::string profileId = m_CurrentChat.first;
  const std::string chatId = m_CurrentChat.second;
  std::string& oldestMessageId = m_OldestMessageId[profileId][chatId];

  std::string fromMsgId;
  if (GetSelectMessageActive())
  {
    const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
    const int messageOffset = m_MessageOffset[profileId][chatId];
    auto it = std::next(messageVec.begin(), messageOffset);
    if (it != messageVec.end())
    {
      fromMsgId = *it;
    }
  }

  std::shared_ptr<FindMessageRequest> findMessageRequest = std::make_shared<FindMessageRequest>();
  findMessageRequest->chatId = chatId;
  findMessageRequest->fromMsgId = fromMsgId;
  findMessageRequest->lastMsgId = oldestMessageId;
  findMessageRequest->findPinned = true;
  SendProtocolRequest(profileId, findMessageRequest);
}

void UiModel::Impl::Find(const std::string& p_FindText)
{
  if (!p_FindText.empty())
  {
    PerformFindNext(p_FindText);
  }

  ReinitView();
}

void UiModel::Impl::PerformFindNext(const std::string& p_FindText)
{
  const std::string profileId = m_CurrentChat.first;
  const std::string chatId = m_CurrentChat.second;
  std::string& oldestMessageId = m_OldestMessageId[profileId][chatId];

  std::string fromMsgId;
  if (GetSelectMessageActive())
  {
    const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
    const int messageOffset = m_MessageOffset[profileId][chatId];
    auto it = std::next(messageVec.begin(), messageOffset);
    if (it != messageVec.end())
    {
      fromMsgId = *it;
    }
  }

  std::shared_ptr<FindMessageRequest> findMessageRequest = std::make_shared<FindMessageRequest>();
  findMessageRequest->chatId = chatId;
  findMessageRequest->fromMsgId = fromMsgId;
  findMessageRequest->lastMsgId = oldestMessageId;
  findMessageRequest->findText = p_FindText;
  SendProtocolRequest(profileId, findMessageRequest);
}

void UiModel::Impl::ForwardMessage(const std::pair<std::string, std::string>& p_Chat)
{
  PerformForwardMessage(p_Chat);
  ReinitView();
}

void UiModel::Impl::PerformForwardMessage(const std::pair<std::string, std::string>& p_Chat)
{
  ChatMessage message;
  std::string profileId;
  std::string chatId;

  {
    profileId = m_CurrentChat.first;
    chatId = m_CurrentChat.second;
    const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
    const int messageOffset = m_MessageOffset[profileId][chatId];
    const std::unordered_map<std::string, ChatMessage>& messages =
      m_Messages[profileId][chatId];

    auto it = std::next(messageVec.begin(), messageOffset);
    if (it == messageVec.end())
    {
      LOG_WARNING("error finding selected message id");
      return;
    }

    auto msg = messages.find(*it);
    if (msg == messages.end())
    {
      LOG_WARNING("error finding selected message content");
      return;
    }

    message = msg->second;
  }

  // switch current chat to recipient
  bool found = false;
  for (size_t i = 0; i < m_ChatVec.size(); ++i)
  {
    if (m_ChatVec.at(i) == p_Chat)
    {
      m_CurrentChatIndex = i;
      m_CurrentChat = m_ChatVec.at(m_CurrentChatIndex);
      found = true;
      break;
    }
  }

  if (found)
  {
    // fetch recipient messages before send, to avoid fetching outgoing message with temporary id
    OnCurrentChatChanged();
  }
  else
  {
    LOG_WARNING("recipient %s %s not found", p_Chat.first.c_str(), p_Chat.second.c_str());
    return;
  }

  std::shared_ptr<SendMessageRequest> sendMessageRequest =
    std::make_shared<SendMessageRequest>();

  // prepare a new FileInfo struct if original message has a file
  if (!message.fileInfo.empty())
  {
    FileInfo fileInfo = ProtocolUtil::FileInfoFromHex(message.fileInfo);
    fileInfo.fileType = FileUtil::GetMimeType(fileInfo.filePath);
    sendMessageRequest->chatMessage.fileInfo = ProtocolUtil::FileInfoToHex(fileInfo);
  }

  // copy text and use selected chat
  sendMessageRequest->chatMessage.text = message.text;
  sendMessageRequest->chatId = p_Chat.second;

  SendProtocolRequest(p_Chat.first, sendMessageRequest);

  // reset message offset and selection mode
  m_MessageOffset[profileId][chatId] = 0;
  SetSelectMessageActive(false);
}

bool UiModel::Impl::IsChatForceHidden(const std::string& p_ChatId)
{
  static const bool statusBroadcastHidden = (UiConfig::GetNum("status_broadcast") == 0);
  return statusBroadcastHidden && (p_ChatId == "status@broadcast");
}

bool UiModel::Impl::IsChatForceMuted(const std::string& p_ChatId)
{
  static const bool statusBroadcastMuted = (UiConfig::GetNum("status_broadcast") == 1);
  return statusBroadcastMuted && (p_ChatId == "status@broadcast");
}

void UiModel::Impl::GotoChat(const std::pair<std::string, std::string>& p_Chat, bool p_AllowNew)
{
  if (p_AllowNew && std::find(m_ChatVec.begin(), m_ChatVec.end(), p_Chat) == m_ChatVec.end())
  {
    m_ChatVec.push_back(p_Chat);
    m_ChatSet[p_Chat.first].insert(p_Chat.second);
    m_ChatInfos[p_Chat.first][p_Chat.second].id = p_Chat.second;
  }
  // switch current chat
  bool found = false;
  for (size_t i = 0; i < m_ChatVec.size(); ++i)
  {
    if (m_ChatVec.at(i) == p_Chat)
    {
      m_CurrentChatIndex = i;
      m_CurrentChat = m_ChatVec.at(m_CurrentChatIndex);
      found = true;
      break;
    }
  }

  if (found)
  {
    OnCurrentChatChanged();
  }
  else
  {
    LOG_WARNING("chat %s %s not found", p_Chat.first.c_str(), p_Chat.second.c_str());
  }

  ReinitView();
}

void UiModel::Impl::AddQuoteFromSelectedMessage(ChatMessage& p_ChatMessage, bool p_ApplyCustom)
{
  const std::string profileId = m_CurrentChat.first;
  const std::string chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const int messageOffset = m_MessageOffset[profileId][chatId];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];

  if (messageOffset < 0 || messageOffset >= (int)messageVec.size()) return;
  auto it = std::next(messageVec.begin(), messageOffset);
  if (it == messageVec.end())
  {
    LOG_WARNING("error finding selected message id");
    return;
  }

  auto msg = messages.find(*it);
  if (msg == messages.end())
  {
    LOG_WARNING("error finding selected message content");
    return;
  }

  p_ChatMessage.quotedId = msg->second.id;
  p_ChatMessage.quotedText = msg->second.text;
  p_ChatMessage.quotedSender = msg->second.senderId;
  const auto custom = m_ReplyQuotes.find(m_CurrentChat);
  if (p_ApplyCustom && custom != m_ReplyQuotes.end() && custom->second.first == msg->second.id)
  {
    const auto& text = custom->second.second;
    const auto pos = msg->second.text.find(text);
    if (profileId.rfind("Telegram", 0) == 0 && pos == std::string::npos) return;
    p_ChatMessage.quotedText = text;
    // A real source ID makes official WhatsApp clients prefer its cached text.
    // An explicit edited quote is a standalone snapshot, not a navigable reply.
    if (profileId.rfind("WhatsApp", 0) == 0 && text != msg->second.text)
      p_ChatMessage.quotedId = ProtocolUtil::QuoteSnapshotId();
    if (profileId.rfind("Telegram", 0) == 0)
    {
      p_ChatMessage.quotedOffset = 0;
      for (wchar_t ch : StrUtil::ToWString(msg->second.text.substr(0, pos)))
        p_ChatMessage.quotedOffset += ch > 0xffff ? 2 : 1;
    }
  }
}

void UiModel::Impl::Draw()
{
  m_View->Draw();
}

bool UiModel::Impl::AutoCompose()
{
  AnyUserKeyInput();

  const std::string& profileId = m_CurrentChat.first;
  const std::string& chatId = m_CurrentChat.second;
  const std::vector<std::string>& messageVec = m_MessageVec[profileId][chatId];
  const std::unordered_map<std::string, ChatMessage>& messages = m_Messages[profileId][chatId];

  const int messageOffset = GetSelectMessageActive() ? m_MessageOffset[profileId][chatId] : 0;
  const int editOffset = GetEditMessageActive() ? 1 : 0;
  const int offset = messageOffset + editOffset;

  auto it = std::next(messageVec.begin(), offset);
  if (it == messageVec.end())
  {
    LOG_WARNING("end of message history");
    return false;
  }

  std::string historyStr;
  static const int autoComposeHistoryCount = UiConfig::GetNum("auto_compose_history_count");
  for (int i = 0; (i < autoComposeHistoryCount) && (it != messageVec.end()); ++i, ++it)
  {
    auto msgIt = messages.find(*it);
    if (msgIt == messages.end())
    {
      LOG_WARNING("error finding message");
      continue;
    }

    const ChatMessage& msg = msgIt->second;
    std::string text = msg.text;
    StrUtil::ReplaceString(text, "\n", " ");
    if (text.empty())
    {
      LOG_TRACE("skip empty msg text");
      continue;
    }

    std::string name = GetContactNameIncludingSelf(profileId, msg.senderId);
    StrUtil::ReplaceString(name, ":", "");
    StrUtil::ReplaceString(name, "\n", " ");
    if (name.empty())
    {
      LOG_TRACE("skip empty sender name");
      continue;
    }

    std::string line = name + ": " + text + "\n";
    historyStr = line + historyStr;
  }

  if (historyStr.empty())
  {
    LOG_WARNING("no message history extracted");
    return false;
  }

  std::string selfName = GetContactNameIncludingSelf(profileId, GetSelfId(profileId));
  StrUtil::ReplaceString(selfName, ":", "");
  StrUtil::ReplaceString(selfName, "\n", " ");
  historyStr += selfName + ":\n";

  std::string tempPath = FileUtil::GetTempDir() + "/history.txt";
  FileUtil::WriteFile(tempPath, historyStr);

  static const std::string autoComposeCommand = UiConfig::GetStr("auto_compose_command");
  std::string cmd = autoComposeCommand;
  if (cmd.empty())
  {
    // use bundled compose script, extracted on each use as the temp dir is transient
    const std::string scriptPath = FileUtil::GetTempDir() + "/compose";
    FileUtil::WriteFile(scriptPath, std::string((const char*)ComposeScript, sizeof(ComposeScript)));
    cmd = "python3 '" + scriptPath + "' -c '%1'";
  }

  std::string str;
  StrUtil::ReplaceString(cmd, "%1", tempPath);
  const bool rv = RunCommand(cmd, &str);
  if (rv)
  {
    int& entryPos = m_EntryPos[profileId][chatId];
    std::wstring& entryStr = m_EntryStr[profileId][chatId];

    if (!m_View->GetEmojiEnabled())
    {
      str = StrUtil::Textize(str);
    }

    entryStr = StrUtil::ToWString(str);
    entryPos = (int)entryStr.size();
  }

  FileUtil::RmFile(tempPath);
  UpdateEntry();
  return rv;
}

// ---------------------------------------------------------------------
// UiModel
// ---------------------------------------------------------------------

UiModel::UiModel()
  : m_Impl(this)
{
}

UiModel::~UiModel()
{
}

void UiModel::Init()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().Init();
}

void UiModel::Cleanup()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().Cleanup();
}

void UiModel::ReinitView()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().ReinitView();
}

void UiModel::AddProtocol(std::shared_ptr<Protocol> p_Protocol)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().AddProtocol(p_Protocol);
}

std::unordered_map<std::string, std::shared_ptr<Protocol>> UiModel::GetProtocols()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetProtocols();
}

bool UiModel::IsMultipleProfiles()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().IsMultipleProfiles();
}

void UiModel::Draw()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().Draw();
}

void UiModel::KeyHandler(wint_t p_Key)
{
  static wint_t keyPrevPage = UiKeyConfig::GetKey("prev_page");
  static wint_t keyNextPage = UiKeyConfig::GetKey("next_page");
  static wint_t keyEnd = UiKeyConfig::GetKey("end");
  static wint_t keyHome = UiKeyConfig::GetKey("home");
  static wint_t keyHistoryOldest = UiKeyConfig::GetKey("history_oldest");
  static wint_t keyHistoryNewest = UiKeyConfig::GetKey("history_newest");
  static wint_t keyHistoryNewestAlt = UiKeyConfig::GetKey("history_newest_alt");

  static wint_t keySendMsg = UiKeyConfig::GetKey("send_msg");
  static wint_t keyNextChat = UiKeyConfig::GetKey("next_chat");
  static wint_t keyPrevChat = UiKeyConfig::GetKey("prev_chat");
  static wint_t keyUnreadChat = UiKeyConfig::GetKey("unread_chat");

  static wint_t keyQuit = UiKeyConfig::GetKey("quit");
  static wint_t keySelectEmoji = UiKeyConfig::GetKey("select_emoji");
  static wint_t keySelectContact = UiKeyConfig::GetKey("select_contact");
  static wint_t keyTransfer = UiKeyConfig::GetKey("transfer");
  static wint_t keyDeleteMsg = UiKeyConfig::GetKey("delete_msg");
  static wint_t keyDeleteChat = UiKeyConfig::GetKey("delete_chat");
  static wint_t keyArchiveChat = UiKeyConfig::GetKey("archive_chat");
  static wint_t keyPin = UiKeyConfig::GetKey("pin");
  static wint_t keyEditMsg = UiKeyConfig::GetKey("edit_msg");
  static wint_t keyCancel = UiKeyConfig::GetKey("cancel");
  static wint_t keyEscape = UiKeyConfig::GetKey("escape");
  static wint_t keyToggleReadReceipts = UiKeyConfig::GetKey("toggle_read_receipts");
  static wint_t keyCommandPalette = UiKeyConfig::GetKey("command_palette");
  static wint_t keyMarkRead = UiKeyConfig::GetKey("mark_read");

  static wint_t keyOpen = UiKeyConfig::GetKey("open");
  static wint_t keyOpenLink = UiKeyConfig::GetKey("open_link");
  static wint_t keyOpenMsg = UiKeyConfig::GetKey("open_msg");
  static wint_t keySave = UiKeyConfig::GetKey("save");

  static wint_t keyCut = UiKeyConfig::GetKey("cut");
  static wint_t keyCopy = UiKeyConfig::GetKey("copy");
  static wint_t keyPaste = UiKeyConfig::GetKey("paste");

  static wint_t keyReact = UiKeyConfig::GetKey("react");
  static wint_t keyViewReactions = UiKeyConfig::GetKey("view_reactions");
  static wint_t keyMessageInfo = UiKeyConfig::GetKey("message_info");
  static wint_t keyPoll = UiKeyConfig::GetKey("poll");
  static wint_t keyAttachments = UiKeyConfig::GetKey("attachments");
  static wint_t keyClientActions = UiKeyConfig::GetKey("client_actions");
  static wint_t keyGlobalSearch = UiKeyConfig::GetKey("global_search");
  static wint_t keyFolders = UiKeyConfig::GetKey("folders");
  static wint_t keyBookmarks = UiKeyConfig::GetKey("bookmarks");
  static wint_t keyBulkSelect = UiKeyConfig::GetKey("bulk_select");
  static wint_t keyTranscribe = UiKeyConfig::GetKey("transcribe");
  static wint_t keySpell = UiKeyConfig::GetKey("spell");

  static wint_t keyEditReplyQuote = UiKeyConfig::GetKey("edit_reply_quote");
  static wint_t keyJumpQuoted = UiKeyConfig::GetKey("jump_quoted");
  static wint_t keyJumpPinned = UiKeyConfig::GetKey("jump_pinned");
  static wint_t keyFind = UiKeyConfig::GetKey("find");
  static wint_t keyFindNext = UiKeyConfig::GetKey("find_next");

  static wint_t keyForwardMsg = UiKeyConfig::GetKey("forward_msg");
  static wint_t keyGotoChat = UiKeyConfig::GetKey("goto_chat");

  static wint_t keyToggleList = UiKeyConfig::GetKey("toggle_list");
  static wint_t keyToggleTop = UiKeyConfig::GetKey("toggle_top");
  static wint_t keyToggleHelp = UiKeyConfig::GetKey("toggle_help");
  static wint_t keyToggleEmoji = UiKeyConfig::GetKey("toggle_emoji");

  static wint_t keyDecreaseListWidth = UiKeyConfig::GetKey("decrease_list_width");
  static wint_t keyIncreaseListWidth = UiKeyConfig::GetKey("increase_list_width");

  static wint_t keyExtEdit = UiKeyConfig::GetKey("ext_edit");
  static wint_t keyExtCall = UiKeyConfig::GetKey("ext_call");

  static wint_t keyOtherCommandsHelp = UiKeyConfig::GetKey("other_commands_help");
  static wint_t keyTerminalFocusIn = UiKeyConfig::GetKey("terminal_focus_in");
  static wint_t keyTerminalFocusOut = UiKeyConfig::GetKey("terminal_focus_out");
  static wint_t keyTerminalResize = UiKeyConfig::GetKey("terminal_resize");

  static wint_t keyAutoCompose = UiKeyConfig::GetKey("auto_compose");
  static wint_t keySelectMention = UiKeyConfig::GetKey("select_mention");

  if (p_Key == keyTerminalResize)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().TerminalResize();
  }
  else if (p_Key == keyTerminalFocusIn)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().SetTerminalActive(true);
  }
  else if (p_Key == keyTerminalFocusOut)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().SetTerminalActive(false);
  }
  else if (p_Key == keyToggleHelp)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyToggleHelp();
  }
  else if (p_Key == keyToggleList)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyToggleList();
  }
  else if (p_Key == keyToggleTop)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyToggleTop();
  }
  else if (p_Key == keyToggleEmoji)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyToggleEmoji();
  }
  else if (p_Key == keyNextChat)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyNextChat();
  }
  else if (p_Key == keyPrevChat)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyPrevChat();
  }
  else if (p_Key == keyUnreadChat)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyUnreadChat();
  }
  else if (p_Key == keyPrevPage)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyPrevPage();
  }
  else if (p_Key == keyNextPage)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyNextPage();
  }
  else if ((p_Key == keyHome) || (p_Key == keyEnd))
  {
    // Home/End (Fn-Left/Right on a MacBook) only ever move within the message
    // being typed. History jumps have their own keys: F9, Option-< and Option->.
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().MoveEntryToLineEdge(p_Key == keyHome);
  }
  else if (p_Key == keyHistoryOldest)
  {
    OnKeyHistoryOldest();
  }
  else if ((p_Key == keyHistoryNewest) || (p_Key == keyHistoryNewestAlt))
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyEnd();
  }
  else if (p_Key == keyQuit)
  {
    OnKeyQuit();
  }
  else if (p_Key == keySendMsg)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeySendMsg();
  }
  else if (p_Key == keyExtEdit)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyExtEdit();
  }
  else if (p_Key == keyDeleteMsg)
  {
    OnKeyDeleteMsg();
  }
  else if (p_Key == keyDeleteChat)
  {
    OnKeyDeleteChat();
  }
  else if (p_Key == keyArchiveChat)
  {
    OnKeyArchiveChat();
  }
  else if (p_Key == keyPin)
  {
    OnKeyPin();
  }
  else if (p_Key == keyOpen)
  {
    OnKeyOpenAttachment();
  }
  else if (p_Key == keyOpenLink)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyOpenLink();
  }
  else if (p_Key == keySave)
  {
    OnKeySaveAttachment();
  }
  else if (p_Key == keyTransfer)
  {
    OnKeyTransfer();
  }
  else if (p_Key == keySelectEmoji)
  {
    OnKeySelectEmoji();
  }
  else if (p_Key == keySelectContact)
  {
    OnKeySelectContact();
  }
  else if (p_Key == keyOtherCommandsHelp)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyOtherCommandsHelp();
  }
  else if (p_Key == keyCut)
  {
    OnKeyCut();
  }
  else if (p_Key == keyCopy)
  {
    OnKeyCopy();
  }
  else if (p_Key == keyPaste)
  {
    OnKeyPaste();
  }
  else if (p_Key == keyMessageInfo)
  {
    OnKeyMessageInfo();
  }
  else if (p_Key == keyPoll)
  {
    OnKeyPoll();
  }
  else if (p_Key == keyAttachments)
  {
    OnKeyAttachments();
  }
  else if (p_Key == keyClientActions)
  {
    OnKeyClientActions();
  }
  else if (p_Key == keyGlobalSearch) OnKeyClientActions("local.search");
  else if (p_Key == keyFolders) OnKeyClientActions("local.folders");
  else if (p_Key == keyBookmarks) OnKeyClientActions("local.bookmarks");
  else if (p_Key == keyBulkSelect) OnKeyClientActions("local.bulk");
  else if (p_Key == keyTranscribe)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyTranscribe();
  }
  else if (p_Key == keyReact)
  {
    OnKeyReact();
  }
  else if (p_Key == keyViewReactions)
  {
    OnKeyViewReactions();
  }
  else if (p_Key == keySpell)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeySpell();
  }
  else if (p_Key == keyEditMsg)
  {
    OnKeyEditMsg();
  }
  else if (p_Key == keyCancel)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyCancel();
  }
  else if (p_Key == keyEscape)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyEscape();
  }
  else if (p_Key == keyCommandPalette)
  {
    OnKeyCommandPalette();
  }
  else if (p_Key == keyToggleReadReceipts)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyToggleReadReceipts();
  }
  else if (p_Key == keyMarkRead)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyMarkRead();
  }
  else if (p_Key == keyDecreaseListWidth)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyDecreaseListWidth();
  }
  else if (p_Key == keyIncreaseListWidth)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyIncreaseListWidth();
  }
  else if (p_Key == keyOpenMsg)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyOpenMsg();
  }
  else if (p_Key == keyExtCall)
  {
    OnKeyExtCall();
  }
  else if (p_Key == keyEditReplyQuote)
  {
    OnKeyEditReplyQuote();
  }
  else if (p_Key == keyJumpQuoted)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyJumpQuoted();
  }
  else if (p_Key == keyJumpPinned)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyJumpPinned();
  }
  else if (p_Key == keyFind)
  {
    OnKeyFind();
  }
  else if (p_Key == keyFindNext)
  {
    OnKeyFindNext();
  }
  else if (p_Key == keyForwardMsg)
  {
    OnKeyForwardMsg();
  }
  else if (p_Key == keyGotoChat)
  {
    OnKeyGotoChat();
  }
  else if (p_Key == keySelectMention)
  {
    OnKeySelectMention();
  }
  else if (p_Key == keyAutoCompose)
  {
    OnKeyAutoCompose();
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().EntryKeyHandler(p_Key);
  }
}

void UiModel::OnKeyCommandPalette()
{
  bool selectActive = false;
  bool editActive = false;
  bool readReceipts = true;
  bool draftEmpty = true;
  std::string chatName;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().AnyUserKeyInput();
    editActive = GetImpl().GetEditMessageActive();
    selectActive = GetImpl().GetSelectMessageActive() && !editActive;
    readReceipts = GetImpl().m_ReadReceipts;
    const auto& chat = GetImpl().m_CurrentChat;
    draftEmpty = GetImpl().m_EntryStr[chat.first][chat.second].empty();
    chatName = GetImpl().GetContactListName(chat.first, chat.second, true /*p_AllowId*/, true /*p_AllowAlias*/);
  }

  // Open modal dialog without model mutex held
  std::string action;
  {
    UiDialogParams params(this, "Commands and keys: type to search, Enter runs", 0.8, 0.8);
    UiCommandPalette dialog(params, selectActive, readReceipts, editActive);
    if (dialog.Run())
    {
      action = dialog.GetSelectedAction();
    }
  }

  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }

  if (action.empty()) return;

  // Sending, deleting and quitting from the palette always ask first, so a
  // stray Enter can never send a draft. Deletion already asks when
  // confirm_deletion is on; don't ask twice.
  static const bool confirmDeletion = UiConfig::GetBool("confirm_deletion");
  if (UiCommandNeedsConfirm(action))
  {
    std::string question;
    if (action == "send_msg")
    {
      if (!draftEmpty)
      {
        question = editActive ? "Save this edit?" :
          (selectActive ? "Send this reply to " : "Send this message to ") + chatName + "?";
      }
    }
    else if (action == "quit")
    {
      // While syncing, quitting already asks.
      if (!(Status::Get(Status::FlagSyncing) & Status::FlagSyncing)) question = "Quit nchat?";
    }
    else if (!confirmDeletion)
    {
      question = (action == "delete_msg") ? "Delete the selected message?" : "Delete or leave this chat?";
    }

    if (!question.empty() && !MessageDialog("Confirmation", question, 0.5, 5)) return;
  }

  if (action == "toggle_top")
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyToggleTop();
    return;
  }

  if (action == "select_message")
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().SelectNewestMessage();
    return;
  }

  const int key = UiKeyConfig::GetKey(action);
  if ((key > 0) && (key != UiKeyConfig::GetKey("command_palette")))
  {
    KeyHandler(key);
  }
}

void UiModel::OnKeyHistoryOldest()
{
  bool performedFetchAllCache = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    performedFetchAllCache = GetImpl().OnKeyHomeFetchCache();
  }

  if (performedFetchAllCache)
  {
    TimeUtil::Sleep(0.2); // @todo: wait for request completion, with timeout
  }

  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyHomeFetchNext();
  }
}

void UiModel::MessageHandler(std::shared_ptr<ServiceMessage> p_ServiceMessage)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().MessageHandler(p_ServiceMessage);
}

bool UiModel::Process()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  if (GetImpl().IsProtocolUiControlActive())
  {
    GetImpl().HandleProtocolUiControlStart();

    while (GetImpl().IsProtocolUiControlActive())
    {
      lock.unlock();
      TimeUtil::Sleep(0.050); // match GetKey timeout
      lock.lock();
    }

    GetImpl().HandleProtocolUiControlEnd();
  }

  const bool running = GetImpl().Process();
  std::map<std::string, std::string> transcriptionContext;
  const auto transcription = running ? GetImpl().TakePendingTranscription(transcriptionContext) : "";
  lock.unlock();
  if (!transcription.empty())
  {
    transcriptionContext["path"] = transcription;
    OnKeyClientActions("local.transcribe", transcriptionContext);
  }
  return running;
}

void UiModel::RequestContacts()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().RequestContacts();
}

int UiModel::GetScreenWidth()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetScreenWidth();
}

int UiModel::GetScreenHeight()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetScreenHeight();
}

void UiModel::GetAvailableEmojis(std::set<std::string>& p_AvailableEmojis, bool& p_Pending)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().GetAvailableEmojis(p_AvailableEmojis, p_Pending);
}

std::vector<std::pair<std::string, std::string>> UiModel::GetChatVec()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetChatVec();
}

std::string UiModel::GetContactListName(const std::string& p_ProfileId, const std::string& p_ChatId, bool p_AllowId,
                                        bool p_AllowAlias)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetContactListName(p_ProfileId, p_ChatId, p_AllowId, p_AllowAlias);
}

bool UiModel::IsContactSelf(const std::string& p_ProfileId, const std::string& p_ContactId)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().IsContactSelf(p_ProfileId, p_ContactId);
}

std::unordered_map<std::string, std::unordered_map<std::string, ContactInfo>> UiModel::GetContactInfos()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetContactInfos();
}

std::string UiModel::GetProfileDisplayName(const std::string& p_ProfileId)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetProfileDisplayName(p_ProfileId);
}

std::string UiModel::GetProfileSuffix(const std::string& p_ProfileId)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetProfileSuffix(p_ProfileId);
}

int64_t UiModel::GetContactInfosUpdateTime()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetContactInfosUpdateTime();
}

int64_t UiModel::GetGroupMembersUpdateTime()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetGroupMembersUpdateTime();
}

void UiModel::RequestGroupMembers(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().RequestGroupMembers(p_ProfileId, p_ChatId);
}

std::vector<std::string> UiModel::GetGroupMembers(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetGroupMembers(p_ProfileId, p_ChatId);
}

bool UiModel::GetEmojiEnabled()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetEmojiEnabled();
}

int UiModel::GetHelpOffset()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  return GetImpl().GetHelpOffset();
}

void UiModel::SetHelpOffset(int p_HelpOffset)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().SetHelpOffset(p_HelpOffset);
}

void UiModel::SetMessageDialogActive(bool p_MessageDialogActive)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().SetMessageDialogActive(p_MessageDialogActive);
}

void UiModel::SetListDialogActive(bool p_ListDialogActive)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().SetListDialogActive(p_ListDialogActive);
}

void UiModel::SetFileListDialogActive(bool p_FileListDialogActive)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().SetFileListDialogActive(p_FileListDialogActive);
}

void UiModel::SetStatusOnline(const std::string& p_ProfileId, bool p_IsOnline)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().SetStatusOnline(p_ProfileId, p_IsOnline);
}

void UiModel::SetTerminalActive(bool p_TerminalActive)
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().SetTerminalActive(p_TerminalActive);
}

ChatInfo UiModel::GetChatInfoLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  const auto& profileChats = GetImpl().m_ChatInfos[p_ProfileId];
  const auto it = profileChats.find(p_ChatId);
  return (it != profileChats.end()) ? it->second : ChatInfo();
}

bool UiModel::GetChatIsUnreadLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetChatIsUnread(p_ProfileId, p_ChatId);
}

std::string UiModel::GetChatStatusLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetChatStatus(p_ProfileId, p_ChatId);
}

std::vector<std::pair<std::string, std::string>>& UiModel::GetChatVecLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetChatVec();
}

std::string UiModel::GetContactListNameLocked(const std::string& p_ProfileId, const std::string& p_ChatId,
                                              bool p_AllowId, bool p_AllowAlias)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetContactListName(p_ProfileId, p_ChatId, p_AllowId, p_AllowAlias);
}

std::string UiModel::GetContactNameLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetContactName(p_ProfileId, p_ChatId);
}

std::string UiModel::GetContactPhoneLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetContactPhone(p_ProfileId, p_ChatId);
}

int UiModel::GetCurrentChatIndexLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetCurrentChatIndex();
}

std::pair<std::string, std::string>& UiModel::GetCurrentChatLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetCurrentChat();
}

bool UiModel::GetEditMessageActiveLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetEditMessageActive();
}

bool UiModel::GetEmojiEnabledLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetEmojiEnabled();
}

int UiModel::GetEntryPosLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetEntryPos();
}

std::wstring UiModel::GetEntryStrLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetEntryStr();
}

int UiModel::GetHelpOffsetLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetHelpOffset();
}

int64_t UiModel::GetLastMessageTimeLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetLastMessageTime(p_ProfileId, p_ChatId);
}

bool UiModel::GetListDialogActiveLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetListDialogActive();
}

bool UiModel::GetFileListDialogActiveLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetFileListDialogActive();
}

bool UiModel::GetMessageDialogActiveLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetMessageDialogActive();
}

int UiModel::GetMessageOffsetLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetMessageOffset(p_ProfileId, p_ChatId);
}

std::unordered_map<std::string, ChatMessage>& UiModel::GetMessagesLocked(const std::string& p_ProfileId,
                                                                         const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetMessages(p_ProfileId, p_ChatId);
}

std::vector<std::string>& UiModel::GetMessageVecLocked(const std::string& p_ProfileId, const std::string& p_ChatId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetMessageVec(p_ProfileId, p_ChatId);
}

std::string UiModel::GetProfileDisplayNameLocked(const std::string& p_ProfileId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetProfileDisplayName(p_ProfileId);
}

std::string UiModel::GetProfileSuffixLocked(const std::string& p_ProfileId)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetProfileSuffix(p_ProfileId);
}

bool UiModel::GetSelectMessageActiveLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetSelectMessageActive();
}

std::string UiModel::GetModeTagLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetModeTag();
}

std::string UiModel::GetModeContextLocked(int p_SnippetW)
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().GetModeContext(p_SnippetW);
}

void UiModel::DownloadAttachmentLocked(const std::string& p_ProfileId, const std::string& p_ChatId,
                                       const std::string& p_MsgId,
                                       const std::string& p_FileId, DownloadFileAction p_DownloadFileAction)
{
  nc_assert(m_ModelMutex.owns_lock());
  GetImpl().DownloadAttachment(p_ProfileId, p_ChatId, p_MsgId, p_FileId, p_DownloadFileAction);
}

void UiModel::FetchCachedMessageLocked(const std::string& p_ProfileId, const std::string& p_ChatId,
                                       const std::string& p_MsgId)
{
  nc_assert(m_ModelMutex.owns_lock());
  GetImpl().FetchCachedMessage(p_ProfileId, p_ChatId, p_MsgId);
}

bool UiModel::IsMultipleProfilesLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  return GetImpl().IsMultipleProfiles();
}

std::vector<std::string> UiModel::GetProfileIdsLocked()
{
  nc_assert(m_ModelMutex.owns_lock());
  std::vector<std::string> profileIds;
  for (const auto& protocol : GetImpl().m_Protocols)
  {
    profileIds.push_back(protocol.first);
  }

  std::sort(profileIds.begin(), profileIds.end());
  return profileIds;
}

void UiModel::MarkReadLocked(const std::string& p_ProfileId, const std::string& p_ChatId, const std::string& p_MsgId,
                             bool p_WasUnread)
{
  nc_assert(m_ModelMutex.owns_lock());
  GetImpl().MarkRead(p_ProfileId, p_ChatId, p_MsgId, p_WasUnread);
}

void UiModel::OnStatusUpdateLocked(uint32_t p_Status)
{
  nc_assert(m_ModelMutex.owns_lock());
  GetImpl().OnStatusUpdate(p_Status);
}

void UiModel::OnKeyGotoChat()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetEditMessageActive()) return;
  }

  // Open modal dialog without model mutex held
  UiDialogParams params(this, "Go to Chat", 0.75, 0.65);
  UiChatListDialog dialog(params);
  if (dialog.Run())
  {
    UiChatListItem selectedChatListItem = dialog.GetSelectedChatItem();
    std::pair<std::string, std::string> newCurrentChat =
      std::make_pair(selectedChatListItem.profileId, selectedChatListItem.chatId);

    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().GotoChat(newCurrentChat);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }
}

std::vector<std::string> UiModel::SelectFile()
{
  std::vector<std::string> filePaths;
  static const std::string filePickerCommand = UiConfig::GetStr("file_picker_command");
  if (!filePickerCommand.empty())
  {
    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      GetImpl().TerminalControlPause();
    }
    std::string outPath = FileUtil::GetTempDir() + "/filepicker.txt";
    std::string cmd = "2>&1 " + filePickerCommand;
    StrUtil::ReplaceString(cmd, "%1", outPath);

    // run command
    LOG_TRACE("cmd \"%s\" start", cmd.c_str());
    int rv = SysUtil::System(cmd);
    if (rv == 0)
    {
      std::string filesStr = FileUtil::ReadFile(outPath);
      if (!filesStr.empty())
      {
        filePaths = StrUtil::Split(filesStr, '\n');
        std::set<std::string> filePathsSet = ToSet(filePaths); // hack to handle nnn's duplicate results
        filePathsSet.erase(""); // remove empty element
        filePaths = ToVector(filePathsSet);
      }
    }
    else
    {
      LOG_WARNING("cmd \"%s\" failed (%d)", cmd.c_str(), rv);
    }

    FileUtil::RmFile(outPath);

    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      GetImpl().TerminalControlResume();
    }
  }
  else
  {
    static std::string currentDir;
    static const bool filePickerPersistDir = UiConfig::GetBool("file_picker_persist_dir");
    if (!filePickerPersistDir || currentDir.empty())
    {
      currentDir = FileUtil::GetCurrentWorkingDir();
    }

    UiDialogParams params(this, "Send File", 0.75, 0.65);
    UiFileListDialog dialog(params, currentDir);
    if (dialog.Run())
    {
      std::string filePath = dialog.GetSelectedPath();
      filePaths = std::vector<std::string>({ filePath });
      currentDir = dialog.GetCurrentDir();
    }
  }

  return filePaths;
}

void UiModel::OnKeyTransfer()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetEditMessageActive()) return;
  }

  // Open modal dialog without model mutex held
  std::vector<std::string> filePaths = SelectFile();

  // Perform transfer
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().TransferFile(filePaths);
}

void UiModel::OnKeySelectEmoji()
{
  // Open modal dialog without model mutex held
  UiDialogParams params(this, "Insert Emoji", 0.75, 0.65);
  UiEmojiListDialog dialog(params);
  if (dialog.Run())
  {
    const std::wstring emoji = dialog.GetSelectedEmoji(GetEmojiEnabled());
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().InsertEmoji(emoji);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }
}

void UiModel::OnKeySelectContact()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetEditMessageActive()) return;
  }

  // Open modal dialog without model mutex held
  UiDialogParams params(this, "Open Chat", 0.75, 0.65);
  UiContactListDialog dialog(params);
  if (dialog.Run())
  {
    UiContactListItem selectedContact = dialog.GetSelectedContactItem();
    std::string profileId = selectedContact.profileId;
    std::string userId = selectedContact.contactId;
    std::pair<std::string, std::string> newChat = std::make_pair(profileId, userId);
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OpenCreateChat(newChat);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }
}

void UiModel::OnKeySelectMention()
{
  std::string profileId;
  std::string chatId;
  bool isGroup = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    profileId = GetImpl().GetCurrentChat().first;
    chatId = GetImpl().GetCurrentChat().second;
    isGroup = GetImpl().GetChatInfoIsGroup(profileId, chatId);
  }

  if (!isGroup)
  {
    MessageDialog("Warning", "Mentions only supported in group chats.", 0.7, 5);
    return;
  }

  // Open modal dialog without model mutex held
  UiDialogParams params(this, "Mention", 0.75, 0.65);
  UiGroupMemberListDialog dialog(params, profileId, chatId);
  if (dialog.Run())
  {
    UiGroupMemberListItem item = dialog.GetSelectedItem();
    std::string contactName;
    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      contactName = GetImpl().GetContactListName(profileId, item.memberId, false /*p_AllowId*/,
                                                 false /*p_AllowAlias*/);
    }

    if (contactName.empty())
    {
      contactName = item.name;
    }

    bool hasSpace = (contactName.find(' ') != std::string::npos);
    static const bool mentionsQuoted = AppConfig::GetBool("mentions_quoted");
    std::string mentionText;
    if (mentionsQuoted && hasSpace)
    {
      mentionText = "@[" + contactName + "]";
    }
    else
    {
      mentionText = "@" + contactName;
    }

    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& model = GetImpl();
    const auto& entry = model.GetEntryStr();
    const int position = model.GetEntryPos();
    // Delimit consecutive selections and leave the cursor ready for prose.
    std::wstring insertion = StrUtil::ToWString(mentionText) + L" ";
    if (position > 0 && !std::iswspace(entry[position - 1])) insertion.insert(0, L" ");
    model.InsertText(insertion);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }
}

void UiModel::OnKeyMessageInfo()
{
  auto request = std::make_shared<GetMessageReceiptsRequest>();
  std::shared_ptr<Protocol> protocol;
  std::string profile;
  bool outgoing = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& model = GetImpl();
    if (!model.GetSelectMessageActive() || model.GetEditMessageActive()) return;
    auto chat = model.GetCurrentChat();
    auto& ids = model.GetMessageVec(chat.first, chat.second);
    int offset = model.GetMessageOffset(chat.first, chat.second);
    if (offset < 0 || offset >= (int)ids.size()) return;
    auto& messages = model.GetMessages(chat.first, chat.second);
    auto it = messages.find(ids[offset]);
    if (it == messages.end() || it->second.isDeleted) return;
    outgoing = it->second.isOutgoing;
    profile = chat.first;
    request->chatId = chat.second; request->msgId = it->second.id;
    auto protocols = model.GetProtocols();
    auto found = protocols.find(profile);
    if (found != protocols.end()) protocol = found->second;
  }
  if (!outgoing)
  {
    MessageDialog("Message Info", "Select a message you sent to see receipt details.", 0.75, 5);
    return;
  }
  if (!protocol) return;
  UiDialogParams params(this, "Message Info", 0.85, 0.75);
  UiMessageInfoDialog dialog(params, profile, protocol, request);
  dialog.Run();
}

void UiModel::OnKeyViewReactions()
{
  auto request = std::make_shared<GetMessageReactionsRequest>();
  std::shared_ptr<Protocol> protocol;
  std::string profile;
  Reactions reactions;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& model = GetImpl();
    if (!model.GetSelectMessageActive() || model.GetEditMessageActive()) return;
    auto chat = model.GetCurrentChat();
    auto& ids = model.GetMessageVec(chat.first, chat.second);
    int offset = model.GetMessageOffset(chat.first, chat.second);
    if (offset < 0 || offset >= (int)ids.size()) return;
    auto& messages = model.GetMessages(chat.first, chat.second);
    auto it = messages.find(ids[offset]);
    if (it == messages.end() || it->second.isDeleted) return;
    profile = chat.first;
    reactions = it->second.reactions;
    request->chatId = chat.second;
    request->msgId = it->second.id;
    auto protocols = model.GetProtocols();
    auto found = protocols.find(profile);
    if (found != protocols.end()) protocol = found->second;
  }
  if (!protocol) return;
  UiDialogParams params(this, "Reactions", 0.75, 0.65);
  UiReactionInfoDialog dialog(params, profile, reactions, protocol, request);
  dialog.Run();
}

void UiModel::OnKeyPoll()
{
  auto request = std::make_shared<VotePollRequest>();
  std::shared_ptr<Protocol> protocol;
  std::string profile;
  std::string text;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& model = GetImpl();
    if (!model.GetSelectMessageActive() || model.GetEditMessageActive()) return;
    const auto chat = model.GetCurrentChat();
    profile = chat.first;
    auto& ids = model.GetMessageVec(chat.first, chat.second);
    const int offset = model.GetMessageOffset(chat.first, chat.second);
    if (offset < 0 || offset >= static_cast<int>(ids.size())) return;
    auto& messages = model.GetMessages(chat.first, chat.second);
    const auto foundMessage = messages.find(ids[offset]);
    if (foundMessage == messages.end() || foundMessage->second.isDeleted) return;
    const auto& message = foundMessage->second;
    text = message.text;
    request->chatId = chat.second;
    request->msgId = message.id;
    request->senderId = message.senderId;
    request->isOutgoing = message.isOutgoing;
    auto protocols = model.GetProtocols();
    auto foundProtocol = protocols.find(chat.first);
    if (foundProtocol != protocols.end()) protocol = foundProtocol->second;
  }
  if (text.rfind("[Poll] ", 0) != 0 || text.find("\n• ") == std::string::npos)
  {
    MessageDialog("Poll", "Select a poll message to vote.", 0.6, 5);
    return;
  }
  if (!protocol) return;
  UiDialogParams params(this, "Poll", 0.75, 0.5);
  UiPollDialog dialog(params, protocol, request, profile, text);
  dialog.Run();
}

void UiModel::OnKeyOpenAttachment()
{
  bool phoneOnly = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& model = GetImpl();
    model.AnyUserKeyInput();
    std::string filePath;
    if (model.GetMessageAttachmentPath(filePath, DownloadFileActionOpen, &phoneOnly))
      model.OpenAttachment(filePath);
  }
  if (phoneOnly)
    MessageDialog("View Once", "WhatsApp did not deliver the media to nchat.\n"
      "Open it in WhatsApp on your phone if it is still available.", 0.8, 7);
}

void UiModel::OnKeyAttachments()
{
  UiDialogParams params(this, "Cached attachments", 0.85, 0.75);
  UiAttachmentListDialog dialog(params);
  if (!dialog.Run()) return;
  const auto attachment = dialog.Selected();
  const auto file = ProtocolUtil::FileInfoFromHex(attachment.fileInfo);
  if (IsAttachmentDownloaded(file))
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OpenAttachment(file.filePath);
  }
  else if (IsAttachmentDownloadable(file))
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().DownloadAttachment(attachment.profileId, attachment.chatId, attachment.msgId,
      file.fileId, DownloadFileActionOpen);
  }
  else MessageDialog("Attachment", "This file is no longer available to download.", 0.6, 5);
}

void UiModel::OnKeyClientActions(const std::string& p_Operation,
                                std::map<std::string, std::string> p_Params)
{
  using Params = std::map<std::string, std::string>;
  using FeatureUtil::Value;
  LocalFeatures::Chat chat;
  std::shared_ptr<Protocol> protocol;
  std::vector<ChatMessage> bulkMessages;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& model = GetImpl();
    chat = model.GetCurrentChat();
    if (model.GetCurrentChatIndex() < 0) chat = {};
    const auto profiles = model.GetProtocols();
    if (!Value(p_Params, "profile").empty()) chat.first = Value(p_Params, "profile");
    if (!Value(p_Params, "chatId").empty()) chat.second = Value(p_Params, "chatId");
    auto found = profiles.find(chat.first);
    // A blank startup may choose the sole account, but never an arbitrary
    // account when several are loaded or when an explicit profile is missing.
    if (found == profiles.end() && chat.first.empty() && profiles.size() == 1) found = profiles.begin();
    if (found != profiles.end()) { protocol = found->second; chat.first = found->first; }
    p_Params["profile"] = chat.first;
    p_Params["chatId"] = chat.second;
    p_Params["chatName"] = model.GetContactListName(chat.first, chat.second, true, true) + " · " +
      model.GetProfileDisplayName(chat.first);
    p_Params["draft"] = chat == model.GetCurrentChat() ? StrUtil::ToString(model.GetEntryStr()) : "";
    auto& messages = model.GetMessages(chat.first, chat.second);
    const auto& ids = model.GetMessageVec(chat.first, chat.second);
    int selected = chat == model.GetCurrentChat() && model.GetSelectMessageActive() ?
      model.GetMessageOffset(chat.first, chat.second) : -1;
    if (!Value(p_Params, "msgId").empty())
    {
      const auto foundId = std::find(ids.begin(), ids.end(), Value(p_Params, "msgId"));
      selected = foundId == ids.end() ? -1 : static_cast<int>(std::distance(ids.begin(), foundId));
    }
    for (const auto& id : ids)
    {
      const auto message = messages.find(id);
      if (message != messages.end()) bulkMessages.push_back(message->second);
    }
    if (selected >= 0 && selected < static_cast<int>(ids.size()))
    {
      const auto message = messages.find(ids[selected]);
      if (message != messages.end())
      {
        p_Params["msgId"] = message->second.id;
        p_Params["senderId"] = message->second.senderId;
        p_Params["timeSent"] = std::to_string(message->second.timeSent);
        p_Params["isOutgoing"] = message->second.isOutgoing ? "1" : "0";
        p_Params["text"] = message->second.text;
        p_Params["fileInfo"] = message->second.fileInfo;
      }
    }
  }
  const Params context = p_Params;
  auto selected = std::make_shared<std::set<std::string>>();
  const auto makeItem = [context](ClientActionResult& page, const std::string& title,
    const std::string& operation, const Params& values = Params(), const std::string& detail = "",
    const std::vector<ClientActionField>& fields = std::vector<ClientActionField>(), bool confirm = false)
  {
    ClientActionItem item;
    item.title = title; item.operation = operation; item.params = context;
    for (const auto& value : values) item.params[value.first] = value.second;
    if (operation == "local.message") item.params["_focusText"] = "1";
    if (operation == "local.bulk.toggle" || operation == "local.bulk.all" || operation == "local.bulk.none" ||
        operation == "local.bulk.delete" || operation == "local.folder.toggle") item.params["_replacePage"] = "1";
    item.detail = detail; item.fields = fields; item.confirm = confirm;
    page.items.push_back(std::move(item));
  };
  auto dispatch = [this, context, chat, protocol, bulkMessages, selected, makeItem](
    const std::string& operation, const Params& values, std::function<void(ClientActionResult)> done) -> bool
  {
    if (operation.rfind("local.", 0) != 0)
    {
      // Account selection changes only this request's destination. It never
      // selects a conversation or falls back to a different loaded account.
      const auto profiles = GetProtocols();
      const auto service = profiles.find(Value(values, "profile"));
      if (service == profiles.end())
      {
        ClientActionResult result;
        result.success = false; result.title = "Account unavailable";
        result.text = "Choose a loaded account in Tools → Choose account.";
        done(std::move(result));
      }
      else
      {
        auto request = std::make_shared<ClientActionRequest>();
        request->operation = operation; request->params = values; request->onResult = std::move(done);
        service->second->SendRequest(request);
      }
      return true;
    }
    if (operation == "local.whatsapp.history")
    {
      ClientActionResult result;
      result.title = "Recover message details";
      result.success = false;
      const auto profile = Value(values, "profile");
      const auto targetChat = Value(values, "chatId");
      const auto targetId = Value(values, "msgId");
      const auto profiles = GetProtocols();
      const auto service = profiles.find(profile);
      if (profile.rfind("WhatsApp", 0) != 0 || service == profiles.end())
      {
        result.text = "This WhatsApp account is not loaded. Connect it before requesting message recovery.";
        done(std::move(result));
        return true;
      }
      std::vector<ChatMessage> targets;
      if (targetChat.empty() || targetId.empty() ||
          !MessageCache::GetOneMessage(profile, targetChat, targetId, targets) || targets.empty())
      {
        result.text = "The selected message is no longer available in this account's local cache.";
        done(std::move(result));
        return true;
      }
      const auto& target = targets.front();
      const int64_t selectedTime = target.timeSent;
      ChatMessage anchor;
      // WhatsApp returns messages BEFORE an anchor, not including it. Use a
      // real later cached message, never an invented ID or the selected ID.
      // Ignore the cache's subsecond tie-breaker: provider timestamps are seconds.
      if (selectedTime < 1000 ||
          selectedTime > INT64_MAX - 999 ||
          !MessageCache::FindNewerMessage(profile, targetChat, selectedTime / 1000 * 1000 + 999, anchor))
      {
        result.text = "No later cached message is available as an anchor. Load a newer message in this chat and retry. WhatsApp only supplies history before an anchor; complete receipt and voter recovery is not guaranteed.";
        done(std::move(result));
        return true;
      }
      auto request = std::make_shared<ClientActionRequest>();
      request->operation = "history_request";
      request->params = values;
      request->params["profile"] = profile;
      request->params["chatId"] = targetChat;
      request->params["targetMsgId"] = target.id;
      request->params["targetTimeSent"] = std::to_string(selectedTime);
      request->params["msgId"] = anchor.id;
      request->params["timeSent"] = std::to_string(anchor.timeSent);
      request->params["isOutgoing"] = anchor.isOutgoing ? "1" : "0";
      request->params["senderId"] = anchor.senderId;
      request->onResult = std::move(done);
      service->second->SendRequest(request);
      return true;
    }
    if (operation == "local.record.voice" || operation == "local.record.video")
    {
      FeatureMedia::Record(operation == "local.record.video", values, done);
      return true;
    }
    if (operation == "local.transcribe")
    {
      done(FeatureMedia::StartTranscription(values));
      return true;
    }
    if (operation == "local.transcription.status")
    {
      done(FeatureMedia::TranscriptionStatus(values));
      return true;
    }
    if (operation == "local.preview")
    {
      ClientActionResult result;
      result.title = "Preview";
      const auto path = Value(values, "path");
      result.success = !path.empty() && FileUtil::Exists(path);
      if (result.success)
      {
        std::unique_lock<owned_mutex> lock(m_ModelMutex);
        GetImpl().OpenAttachment(path);
        result.text = "Use Back to return to your recording or transcript.";
      }
      else result.text = "The file is no longer available on this computer.";
      done(std::move(result));
      return true;
    }
    ClientActionResult page;
    page.title = "Tools";
    if (operation == "local.menu")
    {
      const auto profiles = GetProtocols();
      page.title = chat.first.empty() ? "Tools" : "Tools · " + GetProfileDisplayName(chat.first);
      makeItem(page, "Search messages across chats", "local.search.run", {{"_quickForm", "1"}},
        "Search cached history without marking it read", {{"query", "Message contains (blank shows recent messages)", ""}});
      makeItem(page, "Chat folders", "local.folders", {}, "Local lists, shared across your nchat accounts");
      makeItem(page, "Saved messages / bookmarks", "local.bookmarks", {}, "Local bookmarks; nothing is sent to the service");
      makeItem(page, "Search saved audio transcripts", "local.transcripts", {{"_quickForm", "1"}}, "Search on-device transcripts without uploading audio",
        {{"query", "Transcript contains (blank shows recent transcripts)", ""}});
      makeItem(page, "Transcription status", "local.transcription.status", {}, "Check running jobs, completed transcripts and errors");
      if (profiles.size() > 1 || !protocol)
        makeItem(page, "Choose account", "local.accounts", {}, "Open account tools without opening or reading a chat");
      if (protocol)
        makeItem(page, "Account tools", "menu", {}, "Topics, threads, stories, polls and service-specific actions");
      if (!chat.second.empty())
      {
        makeItem(page, "Select multiple messages", "local.bulk", {}, "Copy, bookmark, forward or delete loaded messages");
        makeItem(page, "Record a voice message", "local.record.voice", {}, "Review the recording before sending");
        makeItem(page, "Record a video note", "local.record.video", {}, "Review the recording before sending");
      }
      if (!Value(context, "msgId").empty())
      {
        makeItem(page, "Bookmark / unbookmark selected message", "local.bookmark.toggle");
        if (!Value(context, "fileInfo").empty())
        {
          const auto file = ProtocolUtil::FileInfoFromHex(Value(context, "fileInfo"));
          if (IsAttachmentDownloaded(file))
            makeItem(page, "Transcribe selected audio / video", "local.transcribe", {{"path", file.filePath}},
              "On-device speech recognition; the first use asks for permission");
        }
      }
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      if (!GetImpl().GetLocalFeatures().GetError().empty()) page.text = GetImpl().GetLocalFeatures().GetError();
    }
    else if (operation == "local.accounts")
    {
      page.title = "Choose account";
      page.text = "Choose an account's tools. Your current chat will not change.";
      const auto profiles = GetProtocols();
      std::vector<std::pair<std::string, std::string>> choices;
      for (const auto& profile : profiles)
      {
        auto name = profile.second->GetProfileDisplayName();
        if (name.empty()) name = GetProfileDisplayName(profile.first);
        if (name.empty()) name = StrUtil::GetProtocolName(profile.first);
        if (name == "WhatsAppMd") name = "WhatsApp";
        choices.push_back({name, profile.first});
      }
      std::sort(choices.begin(), choices.end());
      for (const auto& profile : choices)
      {
        Params account = {{"profile", profile.second}};
        if (profile.second != Value(context, "profile"))
          for (const auto& key : {"chatId", "chatName", "msgId", "senderId", "timeSent", "isOutgoing", "text", "fileInfo", "draft"})
            account[key] = "";
        makeItem(page, profile.first, "menu", account, "Account tools · " + profile.second);
      }
      if (choices.empty()) page.text = "No accounts are loaded. Connect an account to use its tools.";
    }
    else if (operation == "local.transcripts") page = FeatureMedia::SearchTranscripts(Value(values, "query"));
    else if (operation == "local.search.filters")
    {
      page.title = "Search filters";
      page.text = "Search: " + Value(values, "query") + "\nChoose only the filters you need, then Apply filters.";
      Params filters = values;
      filters["_replacePage"] = "1";
      filters["_quickForm"] = "1";
      for (const auto& field : std::vector<ClientActionField>{
        {"sender", "Sender name, number or ID", Value(values, "sender")},
        {"type", "Type: all, text, image, video, audio, file, poll, link, deleted", Value(values, "type")},
        {"from", "From date YYYY-MM-DD", Value(values, "from")},
        {"to", "Through date YYYY-MM-DD", Value(values, "to")}})
      {
        const std::string label = field.key == "sender" ? "Sender" : field.key == "type" ? "Message type" :
          field.key == "from" ? "From date" : "Through date";
        makeItem(page, label + ": " + (field.value.empty() ? "Any" : field.value),
          "local.search.filters", filters, "Blank removes this filter.", {field});
      }
      filters["scope"] = Value(values, "scope") == "chat" ? "" : "chat";
      makeItem(page, "Search in: " + std::string(Value(values, "scope") == "chat" ? "This chat" : "All chats"),
        "local.search.filters", filters, "Select to switch between this chat and all chats.");
      makeItem(page, "Apply filters", "local.search.run", values);
      filters = values;
      for (const auto& key : {"scope", "sender", "type", "from", "to"}) filters[key] = "";
      makeItem(page, "Clear filters and search", "local.search.run", filters);
    }
    else if (operation == "local.search.run")
    {
      MessageCache::SearchQuery query;
      query.text = Value(values, "query"); query.sender = Value(values, "sender");
      query.type = Value(values, "type").empty() ? "all" : StrUtil::ToLower(Value(values, "type"));
      if (Value(values, "scope") == "chat") { query.profileId = chat.first; query.chatId = chat.second; }
      // Keep controls visible above long result lists, including empty/invalid
      // searches, so adding a filter never requires paging through matches.
      makeItem(page, "Filters (optional)", "local.search.filters", values);
      Params edit = values;
      edit["_quickForm"] = "1";
      edit["_replacePage"] = "1";
      makeItem(page, "Edit search", "local.search.run", edit, "Keep the current filters.",
        {{"query", "Message contains (blank shows recent messages)", Value(values, "query")}});
      Params clear = values;
      for (const auto& key : {"scope", "sender", "type", "from", "to"}) clear[key] = "";
      clear["_replacePage"] = "1";
      makeItem(page, "Clear filters", "local.search.run", clear, "Keep the search text and search all chats.");
      const std::set<std::string> types = {"all", "text", "attachment", "image", "video", "audio", "file", "poll", "link", "deleted"};
      if (!types.count(query.type) || !FeatureUtil::DateBound(Value(values, "from"), false, query.fromTime) ||
          !FeatureUtil::DateBound(Value(values, "to"), true, query.toTime) ||
          (query.fromTime && query.toTime && query.fromTime > query.toTime))
      {
        page.success = false; page.text = "Check the message type and dates (YYYY-MM-DD, with From before Through).";
      }
      else
      {
        const auto results = MessageCache::SearchMessages(query);
        page.title = "Search results · " + std::to_string(results.size());
        page.text = "Search: " + query.text + "\n" +
          (results.size() == static_cast<size_t>(query.limit) ? "Showing the newest 200 matches. Narrow the search for more." : "Select a message to read its full cached text.");
        for (const auto& result : results)
          makeItem(page, result.chatName + " · " + result.senderName, "local.message",
            {{"profile", result.profileId}, {"chatId", result.chatId}, {"msgId", result.message.id},
             {"text", result.message.text}, {"timeSent", std::to_string(result.message.timeSent)},
             {"fileInfo", result.message.fileInfo}},
            TimeUtil::GetTimeString(result.message.timeSent, true) + " · " + result.message.text);
      }
    }
    else if (operation == "local.message")
    {
      page.title = "Message preview"; page.text = Value(values, "text");
      if (!Value(values, "profile").empty() && !Value(values, "chatId").empty())
        makeItem(page, "Open chat", "navigate", values, "Opening the chat uses your normal mark-as-read setting.");
      makeItem(page, "Copy message", "local.copy", values);
      if (!Value(values, "msgId").empty() && !Value(values, "chatId").empty())
        makeItem(page, "Bookmark / unbookmark", "local.bookmark.toggle", values);
      if (Value(values, "profile").rfind("WhatsApp", 0) == 0 &&
          !Value(values, "msgId").empty() && !Value(values, "chatId").empty())
        makeItem(page, "Recover message details", "local.whatsapp.history", values,
          "Ask your phone for supplied receipts and poll votes without opening or reading this chat; recovery is not guaranteed.", {}, true);
      if (!Value(values, "path").empty() && FileUtil::Exists(Value(values, "path"))) page.filePath = Value(values, "path");
      if (!Value(values, "fileInfo").empty())
      {
        const auto file = ProtocolUtil::FileInfoFromHex(Value(values, "fileInfo"));
        if (IsAttachmentDownloaded(file)) page.filePath = file.filePath;
      }
    }
    else if (operation == "local.copy")
    {
      Clipboard::SetText(Value(values, "text")); page.title = "Copied"; page.text = "Text copied to the clipboard.";
    }
    else if (operation == "local.folders" || operation == "local.folder.create" || operation == "local.folder.delete")
    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      auto& local = GetImpl().GetLocalFeatures();
      if (operation == "local.folder.create") page.success = local.CreateFolder(Value(values, "folder"));
      if (operation == "local.folder.delete") page.success = local.DeleteFolder(Value(values, "folder"));
      page.title = "Chat folders";
      makeItem(page, "Create folder", "local.folder.create", {}, "Folders are local to nchat.", {{"folder", "Folder name", ""}});
      for (const auto& folder : local.GetFolders())
        makeItem(page, folder, "local.folder", {{"folder", folder}}, std::to_string(local.GetFolderChats(folder).size()) + " chats");
      if (!page.success) page.text = local.GetError().empty() ? "Choose a non-empty, unique folder name." : local.GetError();
    }
    else if (operation == "local.folder" || operation == "local.folder.toggle")
    {
      const auto folder = Value(values, "folder");
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      auto& local = GetImpl().GetLocalFeatures();
      if (operation == "local.folder.toggle") page.success = local.SetFolder(chat, folder, !local.InFolder(chat, folder));
      page.title = folder;
      if (!chat.second.empty()) makeItem(page, local.InFolder(chat, folder) ? "Remove current chat from folder" : "Add current chat to folder",
        "local.folder.toggle", {{"folder", folder}}, Value(context, "chatName"));
      for (const auto& member : local.GetFolderChats(folder))
        makeItem(page, GetImpl().GetContactListName(member.first, member.second, true, true), "navigate",
          {{"profile", member.first}, {"chatId", member.second}});
      makeItem(page, "Delete folder", "local.folder.delete", {{"folder", folder}}, "This removes only the folder, not any chat or message.", {}, true);
      if (!page.success) page.text = local.GetError();
    }
    else if (operation == "local.bookmarks" || operation == "local.bookmark.toggle")
    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      auto& local = GetImpl().GetLocalFeatures();
      const LocalFeatures::Chat source{Value(values, "profile"), Value(values, "chatId")};
      if (operation == "local.bookmark.toggle")
      {
        const auto id = Value(values, "msgId");
        const auto timeText = Value(values, "timeSent");
        const int64_t time = StrUtil::IsInteger(timeText) ? std::strtoll(timeText.c_str(), nullptr, 10) : 0;
        page.success = local.IsBookmarked(source, id) ? local.RemoveBookmark(source, id) : local.SetBookmark(source, id, Value(values, "text"), time);
      }
      page.title = "Saved messages / bookmarks";
      page.text = "Local bookmarks remain on this computer only.";
      auto bookmarks = local.GetBookmarks();
      std::sort(bookmarks.begin(), bookmarks.end(), [](const LocalFeatures::Bookmark& a, const LocalFeatures::Bookmark& b) { return a.time > b.time; });
      for (const auto& bookmark : bookmarks)
        makeItem(page, GetImpl().GetContactListName(bookmark.chat.first, bookmark.chat.second, true, true), "local.message",
          {{"profile", bookmark.chat.first}, {"chatId", bookmark.chat.second}, {"msgId", bookmark.msgId},
           {"text", bookmark.text}, {"timeSent", std::to_string(bookmark.time)}, {"fileInfo", ""}}, bookmark.text);
      if (!page.success) page.text = local.GetError();
    }
    else if (operation == "local.bulk" || operation == "local.bulk.toggle" || operation == "local.bulk.all" || operation == "local.bulk.none")
    {
      if (operation == "local.bulk.toggle")
      {
        const auto id = Value(values, "msgId");
        if (!selected->erase(id)) selected->insert(id);
      }
      if (operation == "local.bulk.all") for (const auto& message : bulkMessages) selected->insert(message.id);
      if (operation == "local.bulk.none") selected->clear();
      page.title = "Selected messages · " + std::to_string(selected->size());
      page.text = "Choose a message to toggle its selection. Only loaded messages appear here.";
      makeItem(page, "Select all loaded messages", "local.bulk.all");
      makeItem(page, "Clear selection", "local.bulk.none");
      if (!selected->empty())
      {
        makeItem(page, "Copy selected messages", "local.bulk.copy");
        makeItem(page, "Bookmark selected messages", "local.bulk.bookmark");
        makeItem(page, "Forward selected messages…", "local.bulk.destinations");
        makeItem(page, "Delete selected messages…", "local.bulk.delete", {},
          "Delete " + std::to_string(selected->size()) + " messages in " + Value(context, "chatName") +
          " using nchat's normal deletion action. This cannot be undone.", {}, true);
      }
      for (const auto& message : bulkMessages)
        makeItem(page, std::string(selected->count(message.id) ? "[✓] " : "[ ] ") + TimeUtil::GetTimeString(message.timeSent, true),
          "local.bulk.toggle", {{"msgId", message.id}}, message.text);
    }
    else if (operation == "local.bulk.destinations" || operation == "local.forward")
    {
      if (operation == "local.forward" && !Value(context, "msgId").empty()) selected->insert(Value(context, "msgId"));
      page.title = "Forward " + std::to_string(selected->size()) + " messages to…";
      std::string ids;
      // Oldest first preserves message order and native Telegram albums.
      for (auto message = bulkMessages.rbegin(); message != bulkMessages.rend(); ++message)
        if (selected->count(message->id)) ids += (ids.empty() ? "" : "\n") + message->id;
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      for (const auto& destination : GetImpl().GetChatVec())
        if (destination.first == chat.first)
          makeItem(page, GetImpl().GetContactListName(destination.first, destination.second, true, true), "forward_messages",
            {{"sourceChatId", chat.second}, {"chatId", destination.second}, {"messageIds", ids}},
            "Forward " + std::to_string(selected->size()) + " messages to " +
            GetImpl().GetContactListName(destination.first, destination.second, true, true) + " · " +
            GetImpl().GetProfileDisplayName(destination.first), {}, true);
    }
    else if (operation == "local.bulk.copy" || operation == "local.bulk.bookmark" || operation == "local.bulk.delete")
    {
      std::string text;
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      bool success = true;
      for (auto message = bulkMessages.rbegin(); message != bulkMessages.rend(); ++message)
      {
        if (!selected->count(message->id)) continue;
        if (operation == "local.bulk.copy") text += TimeUtil::GetTimeString(message->timeSent, true) + "\n" + message->text + "\n\n";
        if (operation == "local.bulk.bookmark") success = GetImpl().GetLocalFeatures().SetBookmark(chat, message->id, message->text, message->timeSent) && success;
        if (operation == "local.bulk.delete")
        {
          if (message->isDeleted)
          {
            MessageCache::DeleteOneMessage(chat.first, chat.second, message->id);
            auto notification = std::make_shared<DeleteMessageNotify>(chat.first);
            notification->success = true; notification->chatId = chat.second;
            notification->msgId = message->id; notification->isOutgoing = true;
            GetImpl().MessageHandler(notification);
          }
          else
          {
            auto request = std::make_shared<DeleteMessageRequest>();
            request->chatId = chat.second; request->msgId = message->id; request->senderId = message->senderId;
            protocol->SendRequest(request);
          }
        }
      }
      page.success = success;
      if (operation == "local.bulk.copy") { Clipboard::SetText(text); page.text = "Selected messages copied."; }
      if (operation == "local.bulk.bookmark") page.text = success ? "Selected messages bookmarked locally." : GetImpl().GetLocalFeatures().GetError();
      if (operation == "local.bulk.delete") page.text = "Deletion requests submitted. Failed requests will be reported by the service; unavailable or protected messages may remain.";
      if (operation == "local.bulk.delete") selected->clear();
      page.title = "Selected messages";
    }
    else { page.success = false; page.text = "This action is not available."; }
    done(std::move(page));
    return true;
  };
  const auto openFile = [this](const std::string& path)
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OpenAttachment(path);
  };
  const auto openAction = [this, chat](const ClientActionItem& item) -> bool
  {
    if (item.operation == "navigate" || item.operation == "open_chat")
    {
      const auto profile = FeatureUtil::Value(item.params, "profile");
      const auto id = FeatureUtil::Value(item.params, "chatId");
      if (id.empty()) return false;
      const auto destinationProfile = profile.empty() ? chat.first : profile;
      if (!GetProtocols().count(destinationProfile))
      { MessageDialog("Chat", "This account is not loaded. The cached preview is still available.", 0.75, 5); return true; }
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      GetImpl().GotoChat({destinationProfile, id}, true);
      return true;
    }
    if (item.operation == "local.compose")
    {
      const auto profile = FeatureUtil::Value(item.params, "profile");
      const auto id = FeatureUtil::Value(item.params, "chatId");
      const auto destinationProfile = profile.empty() ? chat.first : profile;
      if (!GetProtocols().count(destinationProfile))
      { MessageDialog("Draft", "This account is not loaded.", 0.65, 5); return true; }
      const LocalFeatures::Chat destination{destinationProfile, id.empty() ? chat.second : id};
      std::string text = FeatureUtil::Value(item.params, "text");
      Impl::SanitizeEntryStr(text);
      std::string existing;
      {
        std::unique_lock<owned_mutex> lock(m_ModelMutex);
        existing = GetImpl().GetLocalFeatures().GetDraft(destination);
      }
      if (!existing.empty() && existing != text &&
          !MessageDialog("Replace draft?", "This chat already has an unsent draft.\n"
            "Replace it with the selected draft?\n\nEnter: replace | Ctrl-C: keep existing draft", 0.8, 8))
        return true;
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      GetImpl().GotoChat(destination, true);
      GetImpl().ReplaceDraft(text);
      return true;
    }
    if (item.operation == "openUrl" || item.operation == "open_url")
    {
      const auto url = FeatureUtil::Value(item.params, "url");
      if (!FeatureUtil::SafeUrl(url)) { MessageDialog("Link", "Only web and Telegram links can be opened here.", 0.7, 5); return true; }
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      GetImpl().OpenLink(url);
      return true;
    }
    return false;
  };
  std::string operation = p_Operation;
  if (operation == "local.search")
  {
    UiDialogParams params(this, "Search messages", 0.8, 0.55);
    ClientActionUi::FieldDialog dialog(params,
      {"query", "Message contains (blank shows recent messages)", Value(p_Params, "query")});
    if (!dialog.Run()) { ReinitView(); return; }
    p_Params["query"] = dialog.Value();
    operation = "local.search.run";
  }
  UiClientActionDialog::RunActions(this, protocol, "nchat tools", operation, p_Params, openFile, dispatch, openAction);
}

void UiModel::OnKeyReact()
{
  // Pre-req
  std::string profileId;
  std::string chatId;
  std::string senderId;
  std::string msgId;
  std::string selfEmoji;
  bool hasLimitedReactions = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (!GetImpl().GetSelectMessageActive() || GetImpl().GetEditMessageActive()) return;

    bool messageExists = GetImpl().PreReact(profileId, chatId, senderId, msgId, selfEmoji, hasLimitedReactions);
    if (!messageExists) return;
  }

  // Open modal dialog without model mutex held
  UiDialogParams params(this, "Set Reaction", 0.75, 0.65);
  UiEmojiListDialog dialog(params, selfEmoji, true /*p_HasNone*/, hasLimitedReactions);
  if (dialog.Run())
  {
    std::string emoji = StrUtil::ToString(dialog.GetSelectedEmoji(true /*p_EmojiEnabled*/));
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().SetReact(profileId, chatId, senderId, msgId, selfEmoji, emoji);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }
}

void UiModel::OnKeyEditReplyQuote()
{
  std::pair<std::string, std::string> chat;
  ChatMessage original;
  std::string initial;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    auto& impl = GetImpl();
    if (!impl.GetSelectMessageActive() || impl.GetEditMessageActive()) return;
    chat = impl.m_CurrentChat;
    ChatMessage selected; impl.AddQuoteFromSelectedMessage(selected, false);
    const auto id = selected.quotedId;
    const auto message = impl.m_Messages[chat.first][chat.second].find(id);
    if (message == impl.m_Messages[chat.first][chat.second].end()) return;
    original = message->second;
    const auto custom = impl.m_ReplyQuotes.find(chat);
    initial = custom != impl.m_ReplyQuotes.end() && custom->second.first == original.id ?
      custom->second.second : original.text;
  }
  if (chat.first.rfind("Telegram", 0) != 0 && chat.first.rfind("WhatsApp", 0) != 0)
  { MessageDialog("Reply quote", "Custom reply quotes are supported for Telegram and WhatsApp.", 0.8, 5); return; }
  const auto title = chat.first.rfind("WhatsApp", 0) == 0 ?
    "Custom quote — snapshot; no jump to original" :
    "Reply quote — empty resets; Enter applies; Escape cancels";
  UiDialogParams params(this, title, 0.9, 5);
  UiTextInputDialog dialog(params, "Quote: ", initial);
  if (!dialog.Run()) { ReinitView(); return; }
  const auto text = dialog.GetInput();
  if (!text.empty() && chat.first.rfind("Telegram", 0) == 0 && original.text.find(text) == std::string::npos)
  { MessageDialog("Reply quote", "Telegram quotes must be an exact excerpt of the original message.", 0.8, 5); return; }
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  auto& impl = GetImpl();
  ChatMessage selected;
  if (impl.GetSelectMessageActive()) impl.AddQuoteFromSelectedMessage(selected, false);
  if (impl.m_CurrentChat == chat && impl.GetSelectMessageActive() && selected.quotedId == original.id)
  {
    if (text.empty()) impl.m_ReplyQuotes.erase(chat);
    else impl.m_ReplyQuotes[chat] = {original.id, text};
  }
  impl.ReinitView();
}

void UiModel::OnKeyFind()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetEditMessageActive()) return;

    GetImpl().SetFindMessageActive(true);
  }

  // Open modal dialog without model mutex held
  UiDialogParams params(this, "Find", 0.5, 5);
  UiTextInputDialog textInputDialog(params, "Text: ", m_FindText);
  if (textInputDialog.Run())
  {
    m_FindText = textInputDialog.GetInput();
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().Find(m_FindText);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().ReinitView();
  }
}

void UiModel::OnKeyFindNext()
{
  if (m_FindText.empty())
  {
    OnKeyFind();
    return;
  }

  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetEditMessageActive() || GetImpl().GetFindMessageActive()) return;

    GetImpl().SetFindMessageActive(true);
  }

  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().Find(m_FindText);
  }
}

void UiModel::OnKeyForwardMsg()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (!GetImpl().GetSelectMessageActive() || GetImpl().GetEditMessageActive()) return;
  }

  OnKeyClientActions("local.forward");
}

bool UiModel::MessageDialog(const std::string& p_Title, const std::string& p_Text, float p_WReq, float p_HReq)
{
  UiDialogParams params(this, p_Title, p_WReq, p_HReq);
  UiMessageDialog messageDialog(params, p_Text);
  bool rv = messageDialog.Run();
  ReinitView();
  return rv;
}

void UiModel::OnKeyDeleteMsg()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (!GetImpl().GetSelectMessageActive() || GetImpl().GetEditMessageActive()) return;
  }

  // Open modal dialog without model mutex held
  static const bool confirmDeletion = UiConfig::GetBool("confirm_deletion");
  if (confirmDeletion)
  {
    if (!MessageDialog("Confirmation", "Confirm message deletion?", 0.5, 5))
    {
      return;
    }
  }

  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().OnKeyDeleteMsg();
}

void UiModel::OnKeyDeleteChat()
{
  // Pre-req
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetSelectMessageActive() || GetImpl().GetEditMessageActive()) return;
  }

  // Open modal dialog without model mutex held
  static const bool confirmDeletion = UiConfig::GetBool("confirm_deletion");
  if (confirmDeletion)
  {
    if (!MessageDialog("Confirmation", "Confirm chat deletion?", 0.5, 5))
    {
      return;
    }
  }

  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().OnKeyDeleteChat();
}

void UiModel::OnKeyArchiveChat()
{
  bool hasFeature = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetSelectMessageActive() || GetImpl().GetEditMessageActive()) return;

    const std::string& profileId = GetImpl().GetCurrentChat().first;
    hasFeature = GetImpl().HasProtocolFeature(profileId, FeatureArchiveChat);
  }

  if (!hasFeature)
  {
    MessageDialog("Warning", "Protocol does not support archiving.", 0.7, 5);
    return;
  }

  // Open modal dialog without model mutex held
  static const bool confirmArchiving = UiConfig::GetBool("confirm_archiving");
  if (confirmArchiving)
  {
    if (!MessageDialog("Confirmation", "Confirm chat archiving?", 0.5, 5))
    {
      return;
    }
  }

  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().OnKeyArchiveChat();
}

void UiModel::OnKeyPin()
{
  bool pinMessage = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (GetImpl().GetEditMessageActive()) return;

    pinMessage = GetImpl().GetSelectMessageActive();
  }

  if (pinMessage)
  {
    bool hasFeature = false;
    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      const std::string& profileId = GetImpl().GetCurrentChat().first;
      hasFeature = GetImpl().HasProtocolFeature(profileId, FeaturePinMessage);
    }

    if (!hasFeature)
    {
      MessageDialog("Warning", "Protocol does not support message pinning.", 0.7, 5);
      return;
    }

    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyPinMsg();
  }
  else
  {
    bool hasFeature = false;
    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      const std::string& profileId = GetImpl().GetCurrentChat().first;
      hasFeature = GetImpl().HasProtocolFeature(profileId, FeaturePinChat);
    }

    if (!hasFeature)
    {
      MessageDialog("Warning", "Protocol does not support chat pinning.", 0.7, 5);
      return;
    }

    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().OnKeyPinChat();
  }
}

void UiModel::OnKeySaveAttachment()
{
  std::string dstFilePath;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    dstFilePath = GetImpl().OnKeySaveAttachment();
  }

  // Open modal dialog without model mutex held
  if (!dstFilePath.empty())
  {
    MessageDialog("Notification", "File saved in\n" + dstFilePath, 0.8, 6);
  }
}

void UiModel::OnKeyEditMsg()
{
  // Pre-req
  bool isAllowed = false;
  std::string profileId;
  std::string chatId;
  std::string msgId;
  std::string msgDialogText;
  std::shared_ptr<Protocol> permissionProtocol;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    if (!GetImpl().GetSelectMessageActive() || GetImpl().GetEditMessageActive()) return;

    isAllowed = GetImpl().PreEditMsg(profileId, chatId, msgId, msgDialogText);
    if (isAllowed && GetImpl().HasProtocolFeature(profileId, FeatureEditMessagePermissions))
      permissionProtocol = GetImpl().GetProtocols().at(profileId);
  }

  if (permissionProtocol)
  {
    auto promise = std::make_shared<std::promise<std::pair<bool, std::string>>>();
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto result = promise->get_future();
    auto request = std::make_shared<GetMessageEditabilityRequest>();
    request->chatId = chatId; request->msgId = msgId;
    request->onResult = [promise, done](bool allowed, std::string reason)
    {
      if (!done->exchange(true)) promise->set_value({allowed, std::move(reason)});
    };
    // No model lock while TDLib checks the message. Late callbacks own only
    // this promise and cannot reopen an editor or touch a destroyed model.
    permissionProtocol->SendRequest(request);
    if (result.wait_for(std::chrono::seconds(5)) == std::future_status::ready)
    {
      auto permission = result.get();
      isAllowed = permission.first;
      msgDialogText = permission.second;
    }
    else
    {
      isAllowed = false;
      msgDialogText = "Edit permission check timed out. Check the connection and retry.";
    }
  }

  // Open modal dialog without model mutex held
  if (!isAllowed)
  {
    if (!msgDialogText.empty())
    {
      float wReq = (msgDialogText.size() < 40) ? 0.7 : 0.8;
      MessageDialog("Warning", msgDialogText, wReq, 5);
    }
    return;
  }

  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().StartEditMsg(profileId, chatId, msgId);
}

void UiModel::OnKeyQuit()
{
  if (Status::Get(Status::FlagSyncing) & Status::FlagSyncing)
  {
    if (!MessageDialog("Confirmation", "Syncing in progress, confirm exit?", 0.75, 5))
    {
      return;
    }
  }

  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().OnKeyQuit();
}

void UiModel::OnKeyExtCall()
{
  std::string phone;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    phone = GetImpl().PreExtCall();
  }

  if (phone.empty())
  {
    MessageDialog("Warning", "Contact phone number unknown.", 0.7, 5);
    return;
  }

  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().StartExtCall(phone);
}

void UiModel::OnKeyAutoCompose()
{
  static const bool autoComposeEnabled = [&]()
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    return UiConfig::GetBool("auto_compose_enabled");
  }();

  if (!autoComposeEnabled)
  {
    MessageDialog("Warning", "Auto-compose not enabled.", 0.7, 5);
    return;
  }

  bool rv = false;
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    rv = GetImpl().AutoCompose();
  }

  if (!rv)
  {
    MessageDialog("Warning", "Auto-compose failed.", 0.7, 5);
  }
}

void UiModel::OnKeyCut()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().Cut();
}

void UiModel::OnKeyCopy()
{
  std::unique_lock<owned_mutex> lock(m_ModelMutex);
  GetImpl().Copy();
}

void UiModel::OnKeyPaste()
{
  if (Clipboard::HasImage())
  {
    // Open modal dialog without model mutex held
    static const bool confirmSendPastedImage = UiConfig::GetBool("confirm_send_pasted_image");
    if (confirmSendPastedImage)
    {
      if (!MessageDialog("Confirmation", "Send pasted image?", 0.5, 5))
      {
        return;
      }
    }

    static int index = 0;
    ++index;
    const std::string tempPath = FileUtil::GetTempDir() + "/clipboard-" + std::to_string(index) + ".png";
    if (!Clipboard::GetImage(tempPath))
    {
      MessageDialog("Warning", "Failed getting clipboard image.", 0.7, 5);
      return;
    }

    const std::vector<std::string> tempPaths = { tempPath };

    {
      std::unique_lock<owned_mutex> lock(m_ModelMutex);
      GetImpl().TransferFile(tempPaths);
    }

    // Delete temp clipboard images after some time, allowing for it to be sent async
    FileUtil::RmFilesByAge(FileUtil::GetTempDir(), "clipboard-*.png", 60);
  }
  else
  {
    std::unique_lock<owned_mutex> lock(m_ModelMutex);
    GetImpl().Paste();
  }
}

bool UiModel::IsAttachmentDownloaded(const FileInfo& p_FileInfo)
{
  return UiModel::Impl::IsAttachmentDownloaded(p_FileInfo);
}

bool UiModel::IsAttachmentDownloadable(const FileInfo& p_FileInfo)
{
  return UiModel::Impl::IsAttachmentDownloadable(p_FileInfo);
}
