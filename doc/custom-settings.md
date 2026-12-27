# Optional personal-fork settings

These are portable examples, not an account export. Merge only the settings you
want into your own configuration; do not replace a whole existing file.

In `app.conf`:

```ini
message_delete=3
```

This retains messages already received by this installation and marks them as
deleted. It applies to WhatsApp and, in this fork, Telegram. It cannot restore
content deleted before nchat received it. It also retains Secret Chat deletions
in nchat's ordinary local cache; do not assume self-destructing content is erased.

In `ui.conf`, after installing the optional helpers and adding their bin
directory to `PATH`:

```ini
attachment_open_command=nchat-image '%1'
thumbnail_command=nchat-thumbnails
muted_notify_unread=1
terminal_bell_inactive=0
```

With `nchat-image`, Ctrl-V opens video notes and other detected videos in
QuickTime Player, avoiding the macOS Quick Look video-player crash. Images keep
the terminal viewer and its `P` shortcut for Preview; audio/documents and the
missing-terminal-renderer fallback keep their existing Quick Look handling.
Updating this standalone helper takes effect on the next open without restarting
nchat. Playback still depends on the file being complete and its codec supported.

The last two lines reproduce this fork's optional terminal-notification
preferences; the menu-bar companion still excludes muted chats. Native recording
and on-device transcription use helper apps in the configuration directory's
`helpers/` folder, or the `record_app` / `transcribe_app` overrides in `ui.conf`.
These overrides name complete `.app` directories, not executable commands.
The old `transcribe_command` key is ignored by the current transcription path.
Alt-Shift-t starts a job without waiting in a tools dialog; close tools to keep
chatting, then use **F2 → Transcription status** for progress, full results or
errors. Completed text also appears in **Search saved audio transcripts**.

Build the helpers with `sh utils/build-menubar.sh`,
`sh utils/build-recorder.sh` and `sh utils/build-transcriber.sh`. Then run
`sh utils/install-macos-helpers.sh --dry-run` to review installation destinations.
Installation preserves existing files and does not change your nchat or Kitty
configuration. This means a normal install does **not** upgrade older helpers.
To review an upgrade, use `sh utils/install-macos-helpers.sh --upgrade --dry-run`.
Only unchanged files managed by this installer can be upgraded automatically;
each replacement is backed up privately. Older unmanaged files or local edits
are kept until you inspect their differences and explicitly name that target,
for example `--upgrade --replace-reviewed nchat-peek`. Repeat
`--replace-reviewed NAME` for each separately reviewed helper or app bundle.
Never use this option to discard custom helper code without reviewing it.
Use repeatable `--only NAME` to limit installation or upgrades to those targets;
for example `--upgrade --only nchat-peek --replace-reviewed nchat-peek`.
Verified backups are stored under
`$NCHAT_HELPER_PREFIX/.nchat-helper-install/backups` (normally
`~/.local/.nchat-helper-install/backups`); keep the printed backup path for
manual recovery. Python 3 is required by the installer and cached-chat browser.

The installer reuses an existing `/Applications/nchat Unread.app` by default;
otherwise the menu-bar app goes to `~/Applications`. Set
`NCHAT_APPLICATIONS_DIR` to choose explicitly. `NCHAT_HELPER_PREFIX`,
`NCHAT_CONFIG_DIR` and `NCHAT_KITTY_CONFIG_DIR` override the other destinations.
Installation does not start or restart apps, grant media permissions, or alter
Kitty mappings. Review `utils/kitty-nchat.conf` separately before opting in to its
key/mouse mappings and narrowly restricted badge authorization.

The menu-bar companion accepts `--history-root /path/to/nchat/history` for a
nondefault profile location. Account credentials, databases, cached media and
private drafts must remain outside Git.

### Start nchat at macOS login

The optional `local.nchat.screen` LaunchAgent starts the usual `nchat` command in
a detached Screen session called `nchat` when you log in to macOS. Attach with
`screen -r nchat`. The launcher leaves an existing session alone and keeps its
new Screen window open at a shell if nchat exits.

Run these commands from the repository root when using the default helper
prefix (`~/.local`).

```sh
sh utils/install-macos-helpers.sh --only nchat-start
mkdir -p ~/Library/LaunchAgents
install -m 644 utils/local.nchat.screen.plist ~/Library/LaunchAgents/local.nchat.screen.plist
launchctl bootstrap "gui/$(id -u)" ~/Library/LaunchAgents/local.nchat.screen.plist
```

### Favourite unread messages

The menu-bar icon turns amber while the widget shows unread messages from a
favourite chat. Manage WhatsApp chats in its built-in Favorites list. For
Telegram, use Settings → Chat Folders to create a folder called `Favorites`
or `Favourites` and add the chats you want highlighted. nchat picks up folder
and list updates automatically while connected. The widget's existing unread
filters still apply, including for muted chats.

Otherwise the icon colour shows where the unread messages come from: a soft
green bubble when they are all from WhatsApp, a light blue bubble when they
are all from Telegram and a double bubble, one green and one blue, when both
have unread messages. It stays plain when nothing is unread, when nchat is
offline or when the cache can't be read. In light appearance the same colours
are darker so they stay visible on a pale menu bar.

## Join and leave events

Telegram and WhatsApp membership entries (`[Joined]`, `[Left]`, `[Added …]`,
`[Removed …]`) stay visible in history but do not create the chat-list `*`.
The newest conversation message determines that marker, so a later membership
entry does not hide an earlier unread message. This applies automatically,
including chat lists restored from the message cache; no setting or shortcut is
needed. Filtering the display does not mark the events read on either service.
Existing sound, desktop and widget suppression for membership events remains.

## Continuous presence polling

While nchat runs, a background poller samples the online/last-seen status of
the most recent private contacts of each account and keeps a local activity
history. In `ui.conf`:

```ini
presence_poll_enabled=1
presence_poll_interval=120
presence_poll_fast_interval=5
presence_poll_telegram_interval=5
presence_poll_count=50
presence_poll_count_telegram=-1
presence_poll_count_whatsapp=-1
presence_poll_heartbeat_sec=300
presence_poll_hidden_detect_sec=172800
```

- `presence_poll_enabled` (1/0) turns the poller on or off.
- `presence_poll_interval` is the seconds between polls of the least-recent
  contact (floored at 10; default 120) and `presence_poll_fast_interval` is
  the seconds between polls of the most-recent contact (floored at 5,
  clamped to the slow interval). Every contact in between gets an
  exponentially interpolated interval by rank, so neighbouring ranks differ
  far less at the fast end than at the slow end. Each poll has a random
  phase and +/-20% jitter and requests are dispatched in small bounded
  batches; overdue work is re-phased after pauses. A contact promoted up
  the ranking (for example by a new message) has its next poll brought
  forward into the faster cadence.
- `presence_poll_telegram_interval`: Telegram ignores the gradient and
  polls every contact at this one flat cadence (default 5 s).
- `presence_poll_count` sets the default number of recent private chats
  selected per account (50). Groups, self chats, status/newsletter IDs and
  protocols without background presence support are excluded.
- `presence_poll_count_telegram` and `presence_poll_count_whatsapp` override
  that limit for each account on their respective services when set to 0 or
  more. Omit either setting or set it to `-1` to inherit `presence_poll_count`.
  Other protocols always use the global limit. An effective count of 0
  disables background polling for that account, including matched contacts.
  For example, `presence_poll_count=0` with `presence_poll_count_telegram=200`
  and the default WhatsApp setting polls only Telegram, provided
  `presence_poll_enabled=1`.
- A higher Telegram count adds local TDLib cache reads. WhatsApp uses a
  server-side subscription for each known address. A contact with a linked
  phone-number JID and `@lid` JID takes one slot in the recent-chat limit.
  nchat subscribes to both addresses when it knows the pair. A contact with
  only a LID is subscribed using that LID.
- Cross-service selection uses complete phone numbers and the existing saved
  matches in `presence-contact-links.json`, with the same matching rules as
  the presence viewer. Edit manual matches with `m` in `nchat-presence`.
  Matched counterparts on enabled accounts can extend the final tracked set
  beyond the recent-chat limits.
  Matching and recent-chat changes refresh within about one second. A person's
  most recent selected conversation determines their polling priority on both
  services. Known private contacts can be sampled even without a conversation
  on that service. Each service retains its own visibility and hidden-status
  handling, and requests keep the existing dispatch limits.
- `presence_poll_heartbeat_sec` re-records the last known status of a contact
  this often (`"hb":1` lines). Heartbeat lines are cached re-affirmations of
  the most recent genuine observation: they prove the poller kept running,
  not that the status was freshly confirmed at that moment.
- `presence_poll_hidden_detect_sec` sets the observation window (default 2
  days). Contacts with no observable online or last-seen data by then are
  marked hidden and leave the regular polling schedule. Set it to 0 to
  disable new hidden marks. Eligible time accrues while a contact is selected
  and the account can receive presence, capped at five minutes per gap.
  Selected hidden WhatsApp contacts get an initial probe within their normal
  interval when available, then a recheck roughly every 30 minutes. A genuine
  online or last-seen observation clears the mark for that history ID and
  resumes regular polling. To re-detect everyone from scratch, stop nchat
  and delete the contents of `~/.config/nchat/presence/`.

The history is stored under `~/.config/nchat/presence/` as one JSONL file per
account (`history.<hex-encoded-profile>.jsonl`) plus a small state file.
Writes happen on a private background thread with fsync, partial-append
rollback and crash-tail repair, so slow storage does not stall the
interface; the state file is read once at startup (or on the next poller
enable) and checkpointed on clean shutdown, which waits for pending writes.
If the pending backlog ever overflows its hard cap (a persistently failing
disk), records are dropped — oldest non-marker records first, per profile —
and the loss is reported in the log.
Each sample line is
`{"ts":<ms>,"u":"<userId>","on":0|1,"seen":<ms|-1>,"recent":0|1}` where `seen`
values 1 and 2 mean Telegram's coarse "last month"/"last week" status, 0 is
reserved, and -1 means unknown or hidden; heartbeat re-affirmations add
`"hb":1`. Lines with `"mark":"hidden"` record when a contact was skipped.
WhatsApp observations and heartbeats use the phone-number JID when the
mapping is known and the `@lid` JID otherwise. Existing history keeps its
original IDs, so a contact with older LID records can have a separate row in
`nchat-presence list`. The CLI reads literal and hex-encoded WhatsApp JIDs.
Only genuine service observations are recorded, never guesses derived from
the UI display state. Telegram sampling reads TDLib's local user cache (an
offline read — no per-user server request); the server-side freshness comes
from the single `contacts.getStatuses` request TDLib already issues on
login/online-privacy/contact-sync events plus status pushes while online.
WhatsApp samples come from presence subscriptions, so WhatsApp data only
flows while this installation is online (see `online_status_share`). The
files stay on this machine and are never uploaded.

With `online_status_share=1`, the default `presence_keep_available=1` keeps
WhatsApp announced available while nchat is unfocused or running in a detached
Screen. While connected, nchat refreshes that announcement after five minutes
without another availability announcement. After a successful availability
write, including on reconnect, the background poller brings forward its next
WhatsApp subscriptions within a five-second scheduling window using its usual
dispatch limits. It then returns to the configured polling intervals. TRACE
logs record availability refreshes and subscription requests. A history
heartbeat repeats the last observation and can continue during a delivery gap.

Telegram still follows `online_status_dynamic`. WhatsApp can hold back phone
notifications while this installation is available, and contacts can see you
online whenever nchat runs. Set `presence_keep_available=0` to follow
`online_status_dynamic` for WhatsApp as well. This restores focus-based
availability when dynamic status is enabled and disables the extra refreshes.
`online_status_share=0` disables availability announcements. Quitting nchat
still announces offline when status sharing is enabled.

### Latest reported status screen

Run `nchat-presence` or `nchat-presence current` for one row per person;
`nchat-presence <name>` opens the same view filtered by name. It has
separate Telegram and WhatsApp columns. Matching complete phone numbers join
automatically, as do the same service identity across accounts. Each column
keeps its own status and timestamps. A dash means that service has no contact in
the current view. The selected-person panel shows both service identities and
their report details. The header shows when the local cache was read. Both the
status list and open activity history check for local updates every second.
They reload changed files automatically while preserving your search, selected
person and the history period you are viewing. Temporary read errors retry
automatically. An already-running viewer needs one reopen after an upgrade.
The header says **Auto-refresh**. Cached heartbeats do not renew freshness.
The list, details, history and `--plain` use these labels:

| Report | Label |
|---|---|
| Online report at most five minutes old / older | `Reported online · … ago` / `Was online · … ago` |
| Report more than a minute in the future | `Clock mismatch` |
| Exact last seen | `Last seen today …` or `Last seen <date> …` |
| Telegram coarse status | `Seen recently`, `Within a week` or `Within a month` |
| Old offline or coarse report | ` · stale` appended |
| Hidden / linked without samples / no contact on service | `Unavailable` / `No report` / `—` |
| History open interval / lost end | `No end observed` / `End unknown` |

The details under the list distinguish **Checked** (poll time) from **Last seen**
(the service report). Flags render as country letters, with emoji
modifiers and joiners simplified for stable terminal columns.

Use arrows or j/k to select, Tab to cycle All/Telegram/WhatsApp, and /, Ctrl+F
or f to search names, aliases or numbers. Formatted numbers with spaces, plus
signs, parentheses and hyphens work. Results filter as you type. Enter finishes
the query and arrow/page keys immediately navigate its results. Esc cancels
search, r reads the cache again and q quits. F1 or ? opens help outside text
entry. Page Up/Page Down and g/G move through longer lists.
Tab filters people who have the selected service while preserving both columns.
Press **Enter** on a selected contact to open their online activity, newest
first. The wide table shows a full date, start/end times including seconds,
estimated duration and full service name. Cross-midnight ends include their
own date. Narrow windows show the same details in compact cards. Open or lost
end times say **No end observed** or **End unknown**, and their duration is
**Unknown**. Exact last-seen reports outside observed online periods are also shown, marked with `*`.
Their reported time appears in the End column, with Unknown start and duration.
This includes activity reported after a logging gap, such as a computer restart.
Repeated timestamps and reports covered by an observed period are suppressed.
The `~` prefix marks an estimated duration. Online periods begin at the first observed online
sample, so their actual start may be earlier. The footer shows your position in
the history. Arrow/page keys and g/G navigate, r reloads while preserving your
position, and q or Esc returns to contacts. The legacy `show` command prints the
underlying samples.
The list uses proportional columns when values fit and compact person cards
when they do not. `--plain` prints the paired-column snapshot and is
selected automatically for piped output. `NO_COLOR=1` requests monochrome.
The screen updates displayed ages between automatic refreshes.

When phone metadata is missing, select a person and press **m**. Choose their
contact on the other service by typing their name or number immediately. Use
arrows to choose and press Enter once to link, or Escape to cancel. The picker
shows each contact’s service and name, includes cached private contacts without
presence observations, excludes self/group identities, and places matching names first. People already paired
with the source service are excluded. A conflicting second link to the same
account is rejected under the preference lock. Use u to unlink before changing
a match. A linked counterpart
without an observation shows **No report**. Name equality alone leaves identities separate until this
confirmation. Search matches all linked aliases, identifiers and full cached numbers. Press **u** to
remove a selected person's manual links. Automatic phone/account matches still
apply. Multiple accounts retain their records, with the newest genuine report
chosen for each service column.

Confirmed display links are stored privately in
`<config>/presence-contact-links.json` with mode `0600`, using a lock and atomic
replacement. These private preferences group display rows and supply matched contacts to
the core presence poller. Link and Unlink update that file. Browsing and refresh read the existing cache and reports. Invalid saved
preferences preserve the automatic view and display a warning, and a failed save
retains the previous file.

The weighted review and its checks are in
[nchat presence UI scorecard](nchat-presence-ui-review.md).

Read the history with the explicit legacy `nchat-presence` commands:
`nchat-presence list [pattern]` shows every tracked contact with its latest
state; `nchat-presence summary [pattern]` summarizes one contact (first
sample, last record, last state, genuine online events, heartbeat count,
hidden mark); and `nchat-presence show <pattern>` prints the most recent
history rows (the last 200 by default; `--all` removes the cap; hidden
markers share the budget). Patterns match user ids/numbers and, when the
local cache is readable, display names (case-insensitive); `--no-names`
skips the cache lookup, `--profile` filters by account,
`--dir`/`--appdir` override the locations, `--since`/`--until` take
`YYYY-MM-DD [HH:MM]` (applied to markers too), and
`--no-heartbeats`/`--online-only` filter rows. Timestamps carry a numeric
UTC offset. Heartbeat rows re-affirm the last genuine observation and are
never counted as new online events; a contact is shown as skipped only
while its hidden mark is not followed by any observable sample, and the
samples are historical records — they cannot establish that someone is
online right now. WhatsApp contacts are matched by their full JID
(`<number>@s.whatsapp.net`) or a substring of it; display names resolve
through the cache's phone column only for complete, unmasked numbers
(masked entries stay ids). The helper only reads the local files; it never
contacts any service.

## Menu-bar unread widget

The widget pins ★ favourites above other chats, newest first within each group.
Its tooltip starts with the icon colour and its meaning. Relative ages update
while the popover is open. The single-line header shows the unread count,
**offline** or **unavailable**.

The caption **Previewing sends no read receipts** appears below the last
unread chat, even when only cached chats are available offline. It stays
hidden when the list is empty or a preview is loading or unavailable.

Expand a chat to use **Message…** or **Mark as read…**. Mark as read asks for
confirmation, sends read receipts even when nchat's F7 receipts are off, and
processes more than 100 captured messages in batches of 100. Telegram may
also mark older messages read. A failed or incomplete batch is reported.
**Dismiss** hides the displayed messages locally; **Undo** restores the IDs
from that dismissal for 10 seconds. New messages remain eligible to appear.

In the composer, ⌘↩ sends, ⌥⌘↩ sends and dismisses, and ⌃⌘↩ sends and
marks read after acceptance without another confirmation. The latter also sends
read receipts when F7 is off. Enter inserts a newline. Cut, Paste and Undo are
available in the composer. Quit asks for confirmation when drafts exist.
Accepted sends are not proof of delivery; service and connectivity limits apply.

## Read-only chat peek

Run `nchat-peek` to choose a cached chat; there is no launch key. The picker and viewer state that previewing sends no read receipts; the viewer
shows **Preview · no read receipts**. In the viewer, Esc or q returns to
the picker with its query and selection restored; Esc in the picker exits and
Ctrl+C exits. F1 or ? opens help, and F9 jumps to the newest message.

Use / to find text in the current chat. Search covers unwrapped message headers,
quotes and text, highlights matches and fills in the last query. n/N move to the
next/previous match and indicate when the search wraps. Enter applies a search;
Esc cancels it. Cached content and explicit downloads remain subject to service
availability.

### Complete emoji in Kitty and GNU Screen

Install `nchat_emoji.py` and `nchat_terminal_auth.py` alongside the existing
`nchat_badge.py` and `nchat_badge_auth.py` helpers in Kitty's configuration
folder. The macOS helper installer includes all four. In `kitty.conf`, use
`allow_remote_control password` and
`remote_control_password "" nchat_terminal_auth.py`, then reload Kitty's
configuration before restarting nchat. The helper accepts bounded glyph
painting in the originating window and the existing badge operation.

When Kitty's window environment and the rendering helper are present, nchat
reserves display columns using complete emoji sequences and paints the original
Unicode in those cells. Joined emoji, flags, keycaps, skin tones and combining
accents keep their source text and wrapping boundaries. Screen receives ASCII
metadata and simple cell placeholders, avoiding its joined-emoji width errors.
A bounded repaint restores glyphs after a Screen redisplay or reattachment.

This path is tested with Kitty 0.48.2 and GNU Screen 5.0.2 on macOS. Other
terminals retain the existing compatibility rendering. `NCHAT_FULL_EMOJI=0`
disables Kitty glyph painting for troubleshooting. `NCHAT_KITTY_CONFIG_DIR`
selects an alternative helper folder. This covers emoji sequences and combining
accents, rather than being a general complex-script shaping engine.

### Group mentions

Press Option+2 in a group chat, type a member's name to filter, then press
Enter to insert the mention. Consecutive selections are separated by spaces,
and the cursor is ready for the message text. The same picker works while
editing a group message. Names with spaces use the configured bracketed form.
Sending and editing resolve adjacent legacy mentions such as
`@Nora@Robin` as separate recipients. Phone-number display fallbacks use the
same member lookup as the picker.

## Selected chat and message highlighting

The installed monochrome configuration uses a white selection background with
dark text. Set these existing entries in `~/.config/nchat/color.conf` to restore
this appearance after changing themes.

```ini
list_attr_selected=reverse
history_text_attr_selected=reverse
history_name_attr_selected=reverse
```

The chat setting highlights the full selected row. The history settings apply to
the selected message as a rectangular block from its heading through its final
text or reaction row, including internal blank lines and space beside images.
Thumbnail placements refresh when selection changes. Message highlighting appears
while message-selection mode is active. Restart nchat after changing these settings,
using the same Screen session and window. Shut it down before editing because
nchat saves its loaded colour configuration during shutdown.

## History navigation and image movement

| Action | Configured shortcut |
|---|---|
| Jump to the original message the selected message replies to | Option+Q |
| Return to the latest message in the chat | End, usually Fn+Right on a Mac keyboard |

Fast up/down input drains in batches while the UI continues servicing incoming
updates. The bundled thumbnail helper moves existing image placements immediately.
Images on screen reuse their loaded data. Images leaving the view release their
terminal resources, and newly visible images load once. Text retains its normal
terminal redraw path.

## Edit reply quote

Select the message you want to reply to, then press **Option+Shift+Q**
(`edit_reply_quote`). Edit the quote, press Enter to apply, then type and send
your reply normally. Escape cancels the editor. Applying an empty quote restores
the original. Deselecting/sending clears the override; selecting a different
message does not reuse it. Edited WhatsApp quotes are standalone snapshots in the native reply bubble, without a jump link to the original; Telegram requires
an exact excerpt and sends its UTF-16 position through TDLib. The original
message is never edited. Unsaved quote overrides are session-only. This shortcut
is for the terminal composer, not the menu-bar widget or already-sent replies.


The original-ID approach was reproduced as ineffective in the official WhatsApp
Mac client. The snapshot approach was visually verified in Self chat on
27 November 2026. Normal replies, including quotes left unchanged in the editor,
keep the original link. Other WhatsApp clients have not been independently
checked. The editor can be reopened before sending; it still tracks the actual
selected source internally.


## WhatsApp View Once

Select a View Once message in terminal nchat and press **Ctrl+V**. If WhatsApp
has not supplied an attachment, nchat directs you to the WhatsApp phone app,
where the message may still be available. These rows have a phone-only label in
the history. Existing delivered attachment references still require an explicit
open and previews remain hidden. The phone handoff cannot recover a missing or
expired attachment.

## Keyboard and interface (26 December 2026)

- **F1 command palette.** Every command in plain words with its live key.
  Type to search (synonyms work: "seen" finds read receipts), Enter runs.
  The unfiltered list starts on a hint row, so F1 then Enter does nothing, and
  Right never runs a command. Message commands say when they need a selected
  message and stay put if chosen without one. Titles follow the mode (Reply to
  selected message, Save edit, Cancel edit). Send, Quit and, when
  `confirm_deletion=0`, Delete ask before running from the palette.
- **Help bar.** A few plain-word hints per mode, always ending in
  `F1 All commands` on every page.
- **Escape** (`escape=KEY_ESC` in `key.conf`) closes dialogs, cancels editing
  and leaves message selection without touching the draft.
  `escape_delay_ms=50` in `ui.conf` separates a lone Escape from Option keys.
- **Line start/end on a MacBook.** GNU Screen takes Ctrl+A, so
  `begin_line_alt=KEY_CTRLB` adds Ctrl+B. `utils/kitty-nchat.conf` maps
  Cmd+Left/Right to Ctrl+B/Ctrl+E, Option+Left/Right to word moves and
  Cmd+Backspace to delete to line start. Home/End (Fn+Left/Right on a
  MacBook) only move within the line and never scroll the history. F9
  (`history_newest_alt`) and Option+> (`history_newest`) jump to the newest
  message; Option+< (`history_oldest`) loads the full history and jumps to the
  oldest. The help bar shows ^B, ^E and F9.
- **Mode indicator.** The status bar starts with `[SELECT]` or `[EDIT]`,
  followed by who ^X replies to (`↳ Reply to NAME: “snippet”`, with
  `(edited quote)` before the snippet) or `✎ Editing your message`. All four
  message-box rows stay free for typing. `entry_mode_hint=0` hides the
  reply/edit text.
- **Read receipts.** F7 (`toggle_read_receipts`) switches between sending
  receipts (default) and not sending them; the choice is saved as
  `read_receipts` in `ui.conf`. With receipts off nothing is marked read by
  viewing, and F8 (`mark_read`) marks the loaded unread messages in the current
  chat read. The status bar shows `[RECEIPTS OFF]`, or
  `[RECEIPTS OFF: F8 marks loaded messages read]` when the chat has unread
  messages.
- **Chat list.** `list_width_auto=1` sizes the list to about a seventh of the
  terminal (14–32 columns, never below `list_width`); Option+, / Option+. switch
  it off. Rows show the last-activity time (`list_show_time`), a W/T service
  marker with several accounts (`list_service_marker`), bold unread chats and
  dim muted chats. No unread counts until unread state is reliable.
- **Top bar.** With several accounts it reads e.g.
  `nchat  WhatsApp Online · Telegram Syncing`, right after the app name.
  Offline or connecting accounts come first and are drawn inverted. Narrow
  terminals fall back to `WA`/`TG` (`top_status_per_account=0` restores one
  word at the right).
- **History.** Date rows between days (`history_date_divider`) and a
  `New messages` row above the first message that was unread when the chat
  opened (`history_unread_divider`). They reuse the existing gap row.
