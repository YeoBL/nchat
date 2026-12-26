#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "strutil.h"
#include "uikeyconfig.h"
#include "uilistdialog.h"

// One searchable list of everything nchat can do, in plain words, with the
// key currently bound to it. It doubles as the key reference: F1, type a few
// letters, read the key or press Enter to run the command.
struct UiCommand
{
  std::string action;      // key.conf action name
  std::string title;       // plain-English name
  std::string keywords;    // synonyms for filtering, not displayed
  bool needsSelection;     // acts on the selected message
};

inline const std::vector<UiCommand>& UiCommands()
{
  static const std::vector<UiCommand> commands =
  {
    // Writing
    { "send_msg", "Send message", "send reply post save", false },
    { "begin_line_alt", "Start of line (also Cmd-Left in Kitty)", "home beginning cursor", false },
    { "end_line", "End of line (also Cmd-Right in Kitty)", "end cursor", false },
    { "backward_word", "Word left (also Option-Left in Kitty)", "move cursor", false },
    { "forward_word", "Word right (also Option-Right in Kitty)", "move cursor", false },
    { "delete_line_before_cursor", "Delete to start of line", "kill clear", false },
    { "delete_line_after_cursor", "Delete to end of line", "kill clear", false },
    { "backward_kill_word", "Delete previous word", "kill", false },
    { "cancel", "Clear message box (press again to restore)", "undo erase draft cancel", false },
    { "select_emoji", "Insert emoji", "smiley emoticon", false },
    { "select_mention", "Mention someone (groups)", "at tag @", false },
    { "transfer", "Send a file or photo", "attach upload image picture", false },
    { "paste", "Paste", "clipboard image", false },
    { "copy", "Copy (selected message or message box)", "clipboard", false },
    { "cut", "Cut message box text", "clipboard", false },
    { "ext_edit", "Write in external editor", "vim editor long", false },
    { "spell", "Spell check", "aspell typo", false },
    { "auto_compose", "Suggest a reply (auto compose)", "ai draft", false },

    // Selected message
    { "select_message", "Select a message (Up from the start of the box)", "choose highlight reply", false },
    { "react", "React to message", "emoji like reaction", true },
    { "view_reactions", "Who reacted", "reactions list", true },
    { "message_info", "Read receipts / message info", "seen delivered read who info", true },
    { "edit_msg", "Edit message", "change fix", true },
    { "delete_msg", "Delete message", "remove unsend", true },
    { "forward_msg", "Forward message", "share send to", true },
    { "open", "Open attachment or photo", "view image video file", true },
    { "save", "Save attachment", "download", true },
    { "open_link", "Open link", "url browser web", true },
    { "open_msg", "View whole message in pager", "long read less", true },
    { "jump_quoted", "Jump to the message being replied to", "quote reply original", true },
    { "edit_reply_quote", "Edit reply quote", "quote", true },
    { "poll", "Poll: vote or see results", "vote survey", true },
    { "transcribe", "Transcribe voice message", "audio speech text", true },
    { "pin", "Pin message / pin chat", "pinned", false },
    { "bulk_select", "Select many messages", "multi bulk", false },

    // Chats and history
    { "goto_chat", "Go to chat", "switch find open", false },
    { "next_chat", "Next chat", "tab", false },
    { "prev_chat", "Previous chat", "back", false },
    { "unread_chat", "Next unread chat", "new jump", false },
    { "select_contact", "Open chat with a contact", "address book new", false },
    { "find", "Find in this chat", "search", false },
    { "find_next", "Find next", "search again", false },
    { "global_search", "Search all chats", "find everywhere", false },
    { "history_newest_alt", "Newest message", "latest bottom end jump", false },
    { "history_oldest", "Load full history and jump to oldest", "oldest top beginning first", false },
    { "prev_page", "Page up", "scroll", false },
    { "next_page", "Page down", "scroll", false },
    { "jump_pinned", "Jump to pinned message", "pin", false },
    { "folders", "Folders", "groups lists filter", false },
    { "bookmarks", "Saved messages (bookmarks)", "bookmark star", false },
    { "attachments", "Cached files and media", "attachments photos downloads", false },
    { "archive_chat", "Archive / unarchive chat", "hide", false },
    { "delete_chat", "Delete or leave chat", "remove exit", false },
    { "ext_call", "Call", "phone voice video", false },

    // Read receipts
    { "toggle_read_receipts", "Read receipts on/off (now: %receipts%)", "seen privacy blue ticks", false },
    { "mark_read", "Mark loaded unread messages read", "seen receipts chat", false },

    // View and app
    { "client_actions", "Tools: record, accounts, topics, more", "menu actions voice video record", false },
    { "toggle_help", "Show / hide help bar", "keys", false },
    { "toggle_list", "Show / hide chat list", "sidebar", false },
    { "toggle_top", "Show / hide top bar", "header", false },
    { "toggle_emoji", "Emoji: pictures / text codes", "smiley", false },
    { "decrease_list_width", "Narrower chat list", "width", false },
    { "increase_list_width", "Wider chat list", "width", false },
    { "escape", "Cancel / back", "close exit", false },
    { "quit", "Quit nchat", "exit close", false },
  };
  return commands;
}

// Titles for commands whose effect depends on the mode, so the palette says
// what Enter will actually do right now.
inline std::string UiCommandTitle(const UiCommand& p_Command, bool p_SelectActive, bool p_EditActive)
{
  const std::string& action = p_Command.action;
  if (action == "send_msg")
  {
    if (p_EditActive) return "Save edit";
    if (p_SelectActive) return "Reply to selected message";
  }
  else if (action == "cancel")
  {
    if (p_EditActive) return "Cancel edit";
    if (p_SelectActive) return "Leave message selection";
  }
  else if (action == "copy")
  {
    return p_SelectActive ? "Copy selected message" : "Copy message box text";
  }
  else if (action == "pin")
  {
    return p_SelectActive ? "Pin selected message" : "Pin chat";
  }

  return p_Command.title;
}

// Commands that send, delete or quit ask before running from the palette.
inline bool UiCommandNeedsConfirm(const std::string& p_Action)
{
  return (p_Action == "send_msg") || (p_Action == "delete_msg") || (p_Action == "delete_chat") ||
         (p_Action == "quit");
}

class UiCommandPalette : public UiListDialog
{
public:
  UiCommandPalette(const UiDialogParams& p_Params, bool p_SelectActive, bool p_ReadReceipts,
                   bool p_EditActive = false)
    : UiListDialog(p_Params, false /*p_ShadeHidden*/)
    , m_SelectActive(p_SelectActive)
    , m_EditActive(p_EditActive)
    , m_ReadReceipts(p_ReadReceipts)
  {
    UpdateList();
  }

  std::string GetSelectedAction() const { return m_SelectedAction; }

  // Filter words must all match the title, keywords, action or key name.
  static bool Matches(const UiCommand& p_Command, const std::string& p_Key, const std::string& p_Filter)
  {
    const std::string haystack =
      StrUtil::ToLower(p_Command.title + " " + p_Command.keywords + " " + p_Command.action + " " + p_Key);
    for (const auto& word : StrUtil::Split(StrUtil::ToLower(p_Filter), ' '))
    {
      if (!word.empty() && (haystack.find(word) == std::string::npos)) return false;
    }

    return true;
  }

protected:
  // Only a deliberate Enter on an available command runs it. The first row of
  // the unfiltered list is a hint, so F1 then Enter does nothing.
  void OnSelect() override
  {
    if ((m_Index < 0) || (m_Index >= (int)m_Actions.size())) return;
    if (m_Actions.at(m_Index).empty() || !m_Available.at(m_Index)) return;

    m_SelectedAction = m_Actions.at(m_Index);
    m_Result = true;
    m_Running = false;
  }

  void OnBack() override {}
  bool OnTimer() override { return false; }
  bool RightSelects() const override { return false; }

  void UpdateList() override
  {
    m_Index = 0;
    m_Items.clear();
    m_Actions.clear();
    m_Available.clear();
    const std::string filter = StrUtil::ToString(m_FilterStr);

    if (filter.empty())
    {
      m_Items.push_back(StrUtil::TrimPadWString(
        L"Type to search \x00B7 \x2191\x2193 choose \x00B7 Enter runs \x00B7 Esc closes", m_W));
      m_Actions.push_back("");
      m_Available.push_back(false);
    }

    // Best matches first: the title starts with the filter, then every word is
    // in the title, then keyword matches. Within each, commands that work right
    // now come before message commands that need a selection.
    struct Row { int rank; std::wstring item; std::string action; bool available; };
    std::vector<Row> rows;
    const std::string lowerFilter = StrUtil::ToLower(filter);
    for (const auto& baseCommand : UiCommands())
    {
      UiCommand command = baseCommand;
      command.title = UiCommandTitle(baseCommand, m_SelectActive, m_EditActive);
      const bool available = !command.needsSelection || m_SelectActive;
      const std::string key = KeyFor(command.action);
      if (key.empty() && (command.action != "toggle_top")) continue;
      if (!Matches(command, key, filter)) continue;

      const std::string lowerTitle = StrUtil::ToLower(command.title);
      int rank = 2;
      if (!lowerFilter.empty() && (lowerTitle.rfind(lowerFilter, 0) == 0)) rank = 0;
      else if (Matches(UiCommand{ "", command.title, "", false }, "", filter)) rank = 1;
      rank = (rank * 2) + (available ? 0 : 1);

      std::string title = command.title;
      StrUtil::ReplaceString(title, "%receipts%", m_ReadReceipts ? "on" : "off");
      if (!available) title += " (select a message first)";

      const std::wstring wkey = StrUtil::ToWString(key);
      const int keyW = std::max(8, StrUtil::WStringWidth(wkey) + 1);
      const int titleW = std::max(1, m_W - keyW);
      rows.push_back({ rank, StrUtil::TrimPadWString(StrUtil::ToWString(title), titleW) +
                       StrUtil::TrimPadWString(wkey, keyW), command.action, available });
    }

    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.rank < b.rank; });
    for (const auto& row : rows)
    {
      m_Items.push_back(row.item);
      m_Actions.push_back(row.action);
      m_Available.push_back(row.available);
    }
  }

private:
  static std::string KeyFor(const std::string& p_Action)
  {
    if (p_Action == "select_message") return UiKeyConfig::GetKeyDisplay("up");
    return UiKeyConfig::GetKeyDisplay(p_Action);
  }

  bool m_SelectActive = false;
  bool m_EditActive = false;
  bool m_ReadReceipts = true;
  std::string m_SelectedAction;
  std::vector<std::string> m_Actions;
  std::vector<bool> m_Available;
};
