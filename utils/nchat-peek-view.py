#!/usr/bin/env python3
"""Read cached conversations without opening chats or sending read receipts."""
import argparse
import contextlib
from datetime import datetime
import curses
import ctypes
import fcntl
import json
import os
import re
from pathlib import Path
import secrets
import shutil
import signal
import sqlite3
import stat
import struct
import subprocess
import sys
import termios
import tempfile
import time

def config_root(value=None, environ=None):
    environ = os.environ if environ is None else environ
    root = value or environ.get('NCHAT_CONFIG_DIR')
    if not root:
        home = Path(environ.get('HOME') or Path.home())
        legacy = home / '.nchat'
        root = legacy if legacy.is_dir() else Path(environ.get('XDG_CONFIG_HOME') or (home / '.config')) / 'nchat'
    return Path(root).expanduser().resolve()


def find_helper(name, environ_name=None):
    override = os.environ.get(environ_name, '') if environ_name else ''
    if override:
        return override
    here = Path(__file__).resolve().parent
    for candidate in (here / name, here.parent / 'bin' / name):
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    return shutil.which(name)


THUMBNAILS = find_helper('nchat-thumbnails', 'NCHAT_THUMBNAILS')
IMAGES = {'.jpg', '.jpeg', '.png', '.gif', '.webp', '.heic', '.avif', '.bmp', '.tif', '.tiff'}
DOWNLOAD_QUEUE = None  # Set from the chosen config directory in main().
libc = ctypes.CDLL(None)
libc.wcwidth.argtypes = [ctypes.c_wchar]
libc.wcwidth.restype = ctypes.c_int


def clean(text):
    # Never interpret a cached message as terminal commands.
    return ''.join(c for c in str(text) if c in '\n\t' or (ord(c) >= 32 and not 127 <= ord(c) < 160)).expandtabs(4)


def cell_width(c):
    return max(0, libc.wcwidth(c))


def wrap_spans(text, width):
    """Split one paragraph into (start, end) spans of at most `width` cells.
    Lines break after a word; only a word wider than the line (a long URL,
    say) is cut. Spaces at a break are dropped from both rows."""
    width = max(1, width)
    spans, i, n = [], 0, len(text)
    while True:
        size, j, cut = 0, i, None
        while j < n:
            w = cell_width(text[j])
            if size + w > width and j > i:
                break
            if text[j] == ' ' and j > i and text[j-1] != ' ':
                cut = j
            size += w
            j += 1
        if j >= n:
            spans.append((i, n))
            return spans
        if text[j] == ' ':
            cut = j
        if cut is None or not text[i:cut].strip():
            cut = j
        spans.append((i, cut))
        i = cut
        while i < n and text[i] == ' ':
            i += 1
        if i >= n:
            return spans


def wrap(text, width):
    return [paragraph[a:b].rstrip(' ') for paragraph in clean(text).split('\n')
            for a, b in wrap_spans(paragraph, width)]


def is_view_once(info, text=''):
    fields = info.strip().split(',')
    if len(fields) > 4 and fields[4] == '31':
        return True
    # Legacy transcripts prepend a sender/date line; the protocol label still
    # starts its own unquoted message line.
    return any(line.lstrip().startswith(('[View once]', '[View-once '))
               for line in str(text).splitlines())


def message_is_view_once(message):
    return is_view_once(message.get('fileInfo', ''), message.get('text', ''))


def view_once_label(message):
    text = message.get('text', '')
    return ('View-once photo' if is_image_reference(message.get('fileInfo', '')) or
            '[View-once photo]' in text or re.search(r'\[View once\]\s*\[Photo\]', text)
            else 'View-once attachment')


VIEW_ONCE_TAG = re.compile(r'^(\s*)\[View[ -]once[^\]\n]*\](?:\s*\[(?:Photo|Video|Voice note|Audio|Sticker|GIF|File|Document)\])?\s*')


def strip_view_once(text):
    """Drop the protocol's '[View once] [Photo]' tag; the viewer prints its own label."""
    lines = [VIEW_ONCE_TAG.sub(r'\1', line, count=1) for line in text.split('\n')]
    return '\n'.join(line for line in lines if line.strip()).strip('\n')


def inline_image_path(message):
    return None if message_is_view_once(message) else image_path(message.get('fileInfo', ''))


def image_path(info):
    if is_view_once(info):
        return None
    try:
        fields = info.strip().split(',')
        path = Path(bytes.fromhex(fields[2]).decode('utf-8'))
        if path.is_absolute() and path.is_file() and path.suffix.lower() in IMAGES:
            return str(path)
    except (IndexError, ValueError, UnicodeError, OSError):
        pass
    return None


def cached_file(info):
    try:
        path = Path(bytes.fromhex(info.strip().split(',')[2]).decode('utf-8'))
        return path if path.is_absolute() and path.is_file() else None
    except (IndexError, ValueError, UnicodeError, OSError):
        return None


def is_image_reference(info):
    try:
        fields = info.strip().split(',')
        path = bytes.fromhex(fields[2]).decode('utf-8')
        mime = bytes.fromhex(fields[3]).decode('utf-8')
        return (Path(path).suffix.lower() in IMAGES or Path(path).name.lower() in ('[photo]','[sticker]')
                or mime.startswith('image/'))
    except (IndexError, ValueError, UnicodeError):
        return False


def refresh_attachment(message):
    if message_is_view_once(message):
        return False
    database = message.get('database')
    if not database:
        return False
    with contextlib.closing(open_cache(Path(database))) as db:
        row = db.execute('SELECT fileInfo FROM messages WHERE chatId=? AND id=?',
                         (message['chatId'], message['msgId'])).fetchone()
    if row and row[0]:
        message['fileInfo'] = row[0]
    return not message_is_view_once(message) and bool(cached_file(message.get('fileInfo','')))


def queue_download(message, queue=None):
    if message_is_view_once(message):
        raise ValueError('View-once media is hidden. Press Ctrl+V in nchat to view.')
    queue = Path(queue or DOWNLOAD_QUEUE or config_root() / 'peek-downloads')
    for key in ('database', 'profileId', 'chatId', 'msgId'):
        if not message.get(key):
            raise ValueError('Reopen nchat-peek to enable downloads for this transcript.')
    try:
        st = queue.lstat()
        if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
            raise ValueError('Download queue permissions must be private (0700).')
        pid = int((queue/'server').read_text())
        os.kill(pid, 0)
    except (FileNotFoundError, ProcessLookupError):
        raise ValueError('Start the updated nchat with the same configuration directory, then press d again.') from None
    if refresh_attachment(message):
        return None
    if message_is_view_once(message):
        raise ValueError('View-once media is hidden. Press Ctrl+V in nchat to view.')
    if not is_image_reference(message.get('fileInfo','')):
        raise ValueError('This attachment is not identified as an image in the cache.')
    try:
        file_id = bytes.fromhex(message['fileInfo'].strip().split(',')[1])
    except (ValueError, IndexError):
        file_id = b''
    if not file_id:
        raise ValueError('No download reference is available for this attachment.')
    data = ''.join(str(message[key]).encode().hex()+'\n' for key in ('profileId','chatId','msgId'))
    if len(data) > 8192:
        raise ValueError('Attachment reference is too long.')
    request = queue/(secrets.token_hex(16)+'.request')
    fd, temporary = tempfile.mkstemp(prefix='.pending-', dir=queue)
    try:
        with os.fdopen(fd, 'w') as f:
            f.write(data)
        os.replace(temporary, request)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    return request


def dimensions(paths):
    sizes = {}
    if not shutil.which('sips'):
        return sizes
    paths = sorted(set(paths))
    original_paths = {str(Path(p).resolve()): p for p in paths}
    for start in range(0, len(paths), 64):
        result = subprocess.run(['/usr/bin/sips', '-g', 'pixelWidth', '-g', 'pixelHeight', '-g', 'orientation',
                                 *paths[start:start+64]], capture_output=True, text=True, timeout=30)
        current = None
        values = {}
        for line in result.stdout.splitlines():
            if line.startswith('/'):
                current = original_paths.get(str(Path(line.strip()).resolve()), line.strip())
                values[current] = {}
            elif current and ':' in line:
                key, value = line.strip().split(':', 1)
                if value.strip().isdigit():
                    values[current][key] = int(value)
        for path, data in values.items():
            w, h = data.get('pixelWidth', 0), data.get('pixelHeight', 0)
            if data.get('orientation', 1) in (5, 6, 7, 8):
                w, h = h, w
            if w > 0 and h > 0:
                sizes[path] = (w, h)
    return sizes


def image_box(size, columns, rows, cell_ratio=0.5):
    w, h = size
    cols = min(64, max(1, columns - 4))
    height = max(1, round(cols * cell_ratio * h / w))
    # Half the transcript area at most, so text stays readable around it.
    limit = max(1, min(32, (rows - 2) // 2))
    if height > limit:
        height = limit
        cols = max(1, round(height / cell_ratio * w / h))
    return cols, height


class Row:
    """One transcript row. Rows wrapped from a searchable message field name it
    in `src` ('header', 'quote' or 'body'); `off` is where the row's text starts
    in that field, after a `pfx`-character display prefix such as '  > '."""
    __slots__ = ('text', 'kind', 'msg', 'src', 'off', 'pfx', 'styles')

    def __init__(self, text, kind, msg=None, src=None, off=0, pfx=0, styles=()):
        self.text, self.kind, self.msg, self.src = text, kind, msg, src
        self.off, self.pfx, self.styles = off, pfx, list(styles)

    def __repr__(self):
        return 'Row(%r, %r)' % (self.text, self.kind)


def add_text(rows, text, width, msg, src, kind, prefix='', styles=()):
    """Wrap `text` at words and append its rows. `styles` are (start, end, kind)
    ranges in `text`; each row keeps the part that lands on it."""
    pos, room = 0, max(1, width - text_width(prefix))
    for paragraph in text.split('\n'):
        for start, end in wrap_spans(paragraph, room):
            shown = paragraph[start:end].rstrip(' ')
            a, b = pos + start, pos + start + len(shown)
            row_styles = [(len(prefix) + max(s, a) - a, len(prefix) + min(e, b) - a, k)
                          for s, e, k in styles if max(s, a) < min(e, b)]
            rows.append(Row(prefix + shown, kind, msg, src, a, len(prefix), row_styles))
        pos += len(paragraph) + 1


def date_label(milliseconds):
    when = datetime.fromtimestamp(int(milliseconds)/1000)
    return '── %s %d %s ──' % (when.strftime('%a'), when.day, when.strftime('%b %Y'))


def header_text(message):
    """'HH:MM  Sender (edited)' with the time dim and the sender bold."""
    stamp = local_time(message.get('timeSent'), '%H:%M')
    sender = clean(message.get('sender') or 'Unknown').replace('\n', ' ')
    text = stamp + '  ' + sender
    styles = [(0, len(stamp), 'dim'), (len(stamp) + 2, len(text), 'bold')]
    if message.get('edited'):
        styles.append((len(text), len(text) + 9, 'dim'))
        text += ' (edited)'
    return text, styles


IMAGE_PLACEHOLDER = '[image — scroll to bring it fully into view]'


def layout(messages, sizes, columns, rows, ratio):
    """Transcript rows plus image placements (first row, path, columns, rows)."""
    if not messages:
        return [Row('No cached messages in this chat', 'note')], []
    out, placements = [], []
    width = max(1, columns - 2)
    last_day = None
    for i, message in enumerate(messages):
        message['_start'] = len(out)
        sources = message['_src'] = {}
        if 'sender' in message:
            day = local_time(message.get('timeSent'), '%Y-%m-%d')
            if day != last_day and day != 'Unknown time':
                out.append(Row(date_label(message['timeSent']), 'date', i))
                last_day = day
            message['_header'] = len(out)
            header, styles = header_text(message)
            sources['header'] = header
            add_text(out, header, width, i, 'header', 'header', styles=styles)
            if message.get('quote'):
                sources['quote'] = clean(message['quote']).rstrip()
                add_text(out, sources['quote'], width, i, 'quote', 'quote', prefix='  > ')
        else:
            message['_header'] = len(out)  # legacy transcript: the header is in the text
        hidden = message_is_view_once(message)
        body = clean(message.get('text', '')).rstrip()
        if hidden:
            body = strip_view_once(body)
        if body:
            sources['body'] = body
            add_text(out, body, width, i, 'body', 'normal')
        path = inline_image_path(message)
        if hidden:
            out.append(Row(view_once_label(message), 'note', i))
            out.append(Row('Hidden · Ctrl+V in nchat to view', 'note', i))
        elif path in sizes:
            cols, height = image_box(sizes[path], columns, rows, ratio)
            placements.append((len(out), path, cols, height))
            out.extend(Row('', 'image', i) for _ in range(height))
        elif message.get('fileInfo'):
            if cached_file(message['fileInfo']):
                note = '[downloaded attachment; this format cannot be previewed inline]'
            elif is_image_reference(message['fileInfo']):
                note = '[image not cached — press d to download without opening the chat]'
            else:
                note = '[attachment not cached; inline preview supports images]'
            add_text(out, note, width, i, None, 'note')
        if not hidden and message.get('_download_state'):
            add_text(out, clean(message['_download_state']), width, i, None, 'state')
        out.append(Row('', 'blank', i))
        message['_end'] = len(out)
    return out, placements


def screen_rows(lines, placements, top, page):
    """(row index, text) for each transcript row on screen, and the images
    that fit completely. An image area is blank while its image is drawn;
    only a partly visible one shows the placeholder, on its first visible row."""
    view = [(r, lines[r].text) for r in range(top, min(len(lines), top + page))]
    shown = []
    for start, path, w, h in placements:
        if start + h <= top or start >= top + page:
            continue
        if top <= start and start + h <= top + page:
            shown.append((path, 0, start - top + 1, w, h))
        else:
            first = max(start, top)
            view[first - top] = (first, IMAGE_PLACEHOLDER)
    return view, shown


def row_runs(row, text, marks=(), current=None):
    """Split a row into (text, flags) runs. Flags: bold, dim, match, current."""
    if text != row.text:
        return [(text, frozenset({'dim'}))] if text else []
    base = {'date': 'dim', 'quote': 'dim', 'note': 'dim'}.get(row.kind)
    flags = [{base} if base else set() for _ in text]
    for s, e, kind in row.styles:
        for j in range(s, min(e, len(text))):
            flags[j] = {kind}
    for s, e, index in marks:
        for j in range(s, min(e, len(text))):
            flags[j] = (flags[j] - {'dim'}) | {'match'} | ({'current'} if index == current else set())
    runs = []
    for c, f in zip(text, flags):
        f = frozenset(f)
        if runs and runs[-1][1] == f:
            runs[-1][0] += c
        else:
            runs.append([c, f])
    return [(t, f) for t, f in runs]


def find_matches(messages, lines, query):
    """Search each message's unwrapped header, quote and text, so a phrase
    split by wrapping still matches. Returns (first row of each match, marks),
    where marks maps a row to (start, end, match number) spans in its text."""
    if not query:
        return [], {}
    pattern = re.compile(re.escape(query), re.IGNORECASE)
    sources = {}
    for r, row in enumerate(lines):
        if row.src:
            sources.setdefault((row.msg, row.src), []).append(r)
    found, marks = [], {}
    for (msg, src), row_ids in sources.items():  # in row order
        for match in pattern.finditer(messages[msg]['_src'][src]):
            start, end = match.span()
            first = None
            for r in row_ids:
                row = lines[r]
                a, b = max(start, row.off), min(end, row.off + len(row.text) - row.pfx)
                if a < b:
                    marks.setdefault(r, []).append((row.pfx + a - row.off, row.pfx + b - row.off, len(found)))
                    first = r if first is None else first
            if first is not None:
                found.append(first)
    return found, marks


def reflow_top(anchor, lines, messages):
    """Find the row containing the old top row's source offset after reflow."""
    if anchor.msg is None:
        return 0
    message = messages[anchor.msg]
    start = message['_start']
    candidates = (i for i in range(start, message['_end'])
                  if lines[i].src == anchor.src and lines[i].kind == anchor.kind and lines[i].off <= anchor.off)
    return max(candidates, key=lambda i: lines[i].off, default=start)


def match_top(lines, messages, row, page):
    """Keep the match visible with its sender and date when they fit."""
    msg = lines[row].msg
    top = row
    if msg is not None:
        message = messages[msg]
        if row - message['_start'] < page:
            top = message['_start']
        elif row - message['_header'] < page:
            top = message['_header']
        else:
            top = row - min(1, page - 1)
    return max(0, min(top, len(lines) - page))


def step_match(current, count, direction):
    """(new index, wrapped) for n (+1, newer) or N (-1, older)."""
    if current is None:
        return (0, False) if direction > 0 else (count - 1, False)
    new = (current + direction) % count
    return new, (new < current) if direction > 0 else (new > current)


def match_note(current, count, wrapped=False):
    return 'Match %d/%d' % (current + 1, count) + (' · wrapped' if wrapped else '')


def position_text(lines, top, page, total):
    """('Messages 25–31 of 31', '25–31/31') for the messages on screen."""
    seen = [r.msg for r in lines[top:top+page] if r.msg is not None and r.kind not in ('blank', 'date')]
    if not seen:
        return ('', '')
    a, b = min(seen) + 1, max(seen) + 1
    if a == b:
        return ('Message %d of %d' % (a, total), '%d/%d' % (a, total))
    return ('Messages %d–%d of %d' % (a, b, total), '%d–%d/%d' % (a, b, total))


def render_images(placements):
    if not THUMBNAILS:
        return False
    args = [THUMBNAILS]
    for path, x, y, w, h in placements:
        args.extend((path, str(x), str(y), str(w), str(h)))
    try:
        subprocess.run(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=30 if placements else 2, check=True)
    except (OSError, subprocess.SubprocessError):
        return False
    return True


def draw_images(win, placements):
    available = [image for image in placements if os.path.isfile(image[0])]
    if available and not render_images(available):
        # The batch renderer may have drawn some images before failing.
        render_images([])
        available = []
    if len(available) < len(placements):
        for image in placements:
            if image not in available:
                put(win, image[2], '[image unavailable]', curses.A_DIM)
        win.refresh()


def cell_ratio():
    try:
        rows, cols, xp, yp = struct.unpack('HHHH', fcntl.ioctl(0, termios.TIOCGWINSZ, b'\0'*8))
        if min(rows, cols, xp, yp) > 0:
            return (xp / cols) / (yp / rows)
    except (OSError, ZeroDivisionError):
        pass
    return 0.5


def text_width(text):
    return sum(cell_width(c) for c in text)


def clip(text, width, ellipsis=''):
    """Cut text to at most `width` cells, ending with `ellipsis` when cut."""
    if text_width(text) <= width:
        return text
    room, out, size = width - text_width(ellipsis), '', 0
    for c in text:
        if size + cell_width(c) > room:
            break
        out += c
        size += cell_width(c)
    return out + ellipsis if room >= 0 else ''


READ_ONLY = 'Preview · no read receipts'


def title_text(name, service, width, position=''):
    """Viewer title: '<chat> · <Service> — Preview · no read receipts', with
    the position (long, short) right-aligned when it fits."""
    width = max(1, width - 1)
    base = name + (' · ' + service if service else '')
    long, short = (position, position) if isinstance(position, str) else position
    full, brief = ' — ' + READ_ONLY, ' — Preview'
    for tail, pos in ((full, long), (full, short), (full, ''), (brief, short), (brief, '')):
        left = base + tail
        if text_width(left) + (2 + text_width(pos) if pos else 0) <= width:
            return left + (' ' * (width - text_width(left) - text_width(pos)) + pos if pos else '')
    return clip(base, width - len(' — Preview'), '…') + ' — Preview'


FLAG_ATTRS = {'bold': 'A_BOLD', 'dim': 'A_DIM', 'match': 'A_REVERSE', 'current': 'A_UNDERLINE'}


def draw_row(win, y, runs):
    width, x = win.getmaxyx()[1] - 1, 0
    for text, flags in runs:
        text = clip(text, width - x)
        if not text:
            break
        attr = 0
        for flag in flags:
            attr |= getattr(curses, FLAG_ATTRS[flag])
        if 'current' in flags:
            attr |= curses.A_BOLD
        with contextlib.suppress(curses.error):
            win.addstr(y, x, text, attr)
        x += text_width(text)


def put(win, y, text, attr=0):
    # Leave the final column unused to prevent physical terminal autowrap.
    clipped = clip(text, max(1, win.getmaxyx()[1]-1))
    try:
        win.addstr(y, 0, clipped, attr)
    except curses.error:
        pass  # A resize may arrive between getmaxyx and addstr.


# Viewer keys. Enter deliberately does nothing: in the picker it opens a chat,
# so it must not also scroll here. Ctrl-C is handled as KeyboardInterrupt.
def key_action(key):
    if key in ('q', '\x1b'):
        return 'back'
    if key == '\x03':
        return 'quit'
    return {curses.KEY_UP: 'up', 'k': 'up', curses.KEY_DOWN: 'down', 'j': 'down',
            curses.KEY_PPAGE: 'page-up', 'b': 'page-up', curses.KEY_NPAGE: 'page-down', ' ': 'page-down',
            'g': 'oldest', curses.KEY_HOME: 'oldest',
            'G': 'newest', curses.KEY_END: 'newest', curses.KEY_F9: 'newest',
            'd': 'download', '/': 'find', 'n': 'next', 'N': 'previous'}.get(key)


HELP_KEYS_TOGGLE = ('?', curses.KEY_F1)


def edit_prompt(entered, key):
    """One key in the Find prompt: (new text, None | 'apply' | 'cancel')."""
    if key in ('\n', '\r', curses.KEY_ENTER):
        return entered, 'apply'
    if key == '\x1b':
        return entered, 'cancel'
    if key in ('\x7f', '\b', curses.KEY_BACKSPACE):
        return entered[:-1], None
    if key == '\x15':  # Ctrl-U clears the prompt
        return '', None
    if isinstance(key, str) and key.isprintable() and len(entered) < 200:
        return entered + key, None
    return entered, None


def set_escdelay():
    # Esc goes back, so it must not wait ncurses' default second for a sequence.
    if hasattr(curses, 'set_escdelay') and 'ESCDELAY' not in os.environ:
        with contextlib.suppress(curses.error):
            curses.set_escdelay(50)


MIN_COLUMNS, MIN_ROWS = 40, 10
INPUT_TIMEOUT_MS = 50


class TerminalLost(Exception):
    """The controlling terminal hung up or stopped delivering input."""


def hang_up(signum, frame):
    raise TerminalLost()


def footer_keys(back='Back', searching=False):
    end = 'F1 Help · Esc/q ' + back
    if searching:  # keep n/N for as long as possible while a search is active
        return ['↑↓ Scroll · PgUp/PgDn Page · g/G Oldest/newest · / Find · n/N Next/prev · d Download · ' + end,
                '↑↓ Scroll · / Find · n/N Next/prev · d Download · ' + end,
                '/ Find · n/N Next/prev · ' + end,
                'n/N Next/prev · ' + end,
                end]
    return ['↑↓ Scroll · PgUp/PgDn Page · g/G Oldest/newest · / Find · n/N Next/prev · d Download · ' + end,
            '↑↓ Scroll · / Find · n/N Next/prev · d Download · ' + end,
            '↑↓ Scroll · / Find · d Download · ' + end,
            '/ Find · ' + end,
            end]


def footer_text(width, note='', back='Back', searching=False):
    """Footer for `width` columns: keys shrink, but Help and Back always stay."""
    width = max(1, width - 1)
    choices = footer_keys(back, searching)
    if not note:
        return next((keys for keys in choices if text_width(keys) <= width), choices[-1])
    for keys in choices:
        if text_width(note) + 2 + text_width(keys) <= width:
            return note + ' ' * (width - text_width(note) - text_width(keys)) + keys
    keys = choices[-1]
    return clip(note, max(0, width - 2 - text_width(keys)), '…') + '  ' + keys


HELP_KEYS = [
    ('↑ ↓  j k', 'Scroll one line'),
    ('PgUp PgDn  b Space', 'Scroll one page'),
    ('g  Home', 'Oldest message'),
    ('G  End  F9', 'Newest message'),
    ('/', 'Find in this chat; the last search is filled in'),
    ('n  N', 'Next (newer) / previous (older) match'),
    ('d', 'Download the image in view through nchat; it carries on if you go back'),
    ('F1  ?', 'Show or close this help'),
    ('Esc  q', '{back}'),
    ('Ctrl-C', 'Quit nchat-peek'),
]


def help_lines(width, back='Back'):
    """Help overlay text, wrapped for `width` columns."""
    width = max(1, width - 1)
    back_text = 'Back to the chat list' if back == 'Back' else 'Quit nchat-peek'
    heading = 'nchat-peek keys · ' + READ_ONLY
    out = [heading] if text_width(heading) <= width else ['nchat-peek keys', READ_ONLY]
    out += [
            *wrap('Reading here never opens the chat in nchat, marks it read or sends receipts.', width), '']
    column = 20 if width >= 56 else 0
    for keys, text in HELP_KEYS:
        text = text.format(back=back_text)
        if column:
            for n, line in enumerate(wrap(text, width - column)):
                out.append((keys if n == 0 else '').ljust(column) + line)
        else:
            out.append(keys)
            out.extend('    ' + line for line in wrap(text, width - 4))
    if back == 'Back':
        out += ['', *wrap('Chat list: type to search · Enter Open · Esc Quit', width)]
    return out


def viewer(win, title, messages, sizes, back='Back'):
    set_escdelay()
    with contextlib.suppress(curses.error):
        curses.curs_set(0)
    curses.start_color()
    curses.init_pair(1, curses.COLOR_WHITE, curses.COLOR_BLACK)
    win.bkgd(' ', curses.color_pair(1))
    win.keypad(True)
    win.timeout(INPUT_TIMEOUT_MS)
    rows, cols = win.getmaxyx()
    lines, images = layout(messages, sizes, cols, rows, cell_ratio())
    top = max(0, len(lines) - max(1, rows-2))
    mode = 'read'  # or 'help' or 'find'
    help_top = 0
    matches, marks, current = [], {}, None
    query, entered, note = '', '', ''
    dirty, shown, pending = True, False, []
    due = 0
    downloads = {}
    last_download_poll = 0
    input_failures = 0
    while True:
        rows, cols = win.getmaxyx()
        page = max(1, rows-2)
        small = rows < MIN_ROWS or cols < MIN_COLUMNS
        now = time.monotonic()
        if downloads and now-last_download_poll >= 0.5:
            last_download_poll = now
            reveal = None
            for index, (request, deadline) in list(downloads.items()):
                message = messages[index]
                try:
                    complete = refresh_attachment(message)
                except (OSError, sqlite3.Error):
                    complete = False
                if message_is_view_once(message):
                    request.unlink(missing_ok=True)
                    del downloads[index]
                    message['_download_state'] = ''
                    dirty = True
                    continue
                if complete:
                    if message['_start'] < top+page and message['_end'] > top:
                        reveal = index
                    path = inline_image_path(message)
                    if path:
                        sizes.update(dimensions([path]))
                    message['_download_state'] = ''
                    del downloads[index]
                    dirty = True
                elif now >= deadline:
                    message['_download_state'] = 'Download timed out or media expired. Press d to retry.'
                    request.unlink(missing_ok=True)
                    del downloads[index]
                    dirty = True
            if dirty:
                lines, images = layout(messages, sizes, cols, rows, cell_ratio())
                matches, marks = find_matches(messages, lines, query)
                if reveal is not None:
                    top = max(0, min(messages[reveal]['_start'], len(lines)-page))
        if dirty:
            render_images([])
            shown = False
            win.erase()
            pending = []
            top = max(0, min(top, max(0, len(lines)-page)))
            if current is not None and current >= len(matches):
                current = None
            cursor = None
            if small:
                put(win, 0, 'Enlarge terminal · Esc ' + back, curses.A_REVERSE)
            elif mode == 'help':
                guide = help_lines(cols, back)
                help_page = rows - 1
                help_top = max(0, min(help_top, len(guide) - help_page))
                for y, line in enumerate(guide[help_top:help_top + help_page]):
                    put(win, y, line, curses.A_BOLD if line.startswith('nchat-peek keys') else 0)
                more = ('↑' if help_top > 0 else '') + ('↓' if help_top + help_page < len(guide) else '')
                hint = '↑↓/PgUp/PgDn · More ' + more + ' · Esc Close' if more else 'Esc/q/F1/? Close help'
                put(win, rows-1, hint, curses.A_REVERSE)
            else:
                put(win, 0, title_text(*title, cols, position_text(lines, top, page, len(messages))),
                    curses.A_REVERSE)
                view, pending = screen_rows(lines, images, top, page)
                for y, (r, text) in enumerate(view, 1):
                    if y < rows-1:
                        draw_row(win, y, row_runs(lines[r], text, marks.get(r, ()), current))
                if mode == 'find':
                    prompt = 'Find: '
                    hint = '  Enter Find · Esc Cancel'
                    room = cols - 1 - text_width(prompt) - 1
                    if text_width(prompt + entered + hint) <= cols - 1:
                        room -= text_width(hint)
                    shown_query = entered
                    while text_width(shown_query) > room and shown_query:
                        shown_query = shown_query[1:]
                    line = prompt + shown_query
                    cursor = text_width(line)
                    if text_width(line + ' ' + hint) <= cols - 1:
                        line += ' ' * (cols - 1 - text_width(line) - text_width(hint)) + hint
                    put(win, rows-1, line, curses.A_REVERSE)
                else:
                    put(win, rows-1, footer_text(cols, note, back, bool(query)), curses.A_REVERSE)
            with contextlib.suppress(curses.error):
                curses.curs_set(1 if cursor is not None else 0)
                if cursor is not None:
                    win.move(rows-1, min(cursor, cols-1))
            win.refresh()
            due = time.monotonic() + 0.5
            dirty = False
        if not shown and pending and time.monotonic() >= due:
            draw_images(win, pending)
            shown = True
        started = time.monotonic()
        try:
            key = win.get_wch()
        except curses.error:
            # Curses reports a timeout and a dead terminal with the same
            # error. A sustained run of immediate failures means EOF.
            if time.monotonic() - started < INPUT_TIMEOUT_MS / 2000:
                input_failures += 1
                if input_failures >= 20:
                    raise TerminalLost()
            else:
                input_failures = 0
            continue
        input_failures = 0
        dirty = True
        if key == curses.KEY_RESIZE:
            anchor = lines[top]
            match_in_view = current is not None and top <= matches[current] < top + page
            new_rows, new_cols = win.getmaxyx()
            lines, images = layout(messages, sizes, new_cols, new_rows, cell_ratio())
            new_page = max(1, new_rows - 2)
            top = min(reflow_top(anchor, lines, messages), max(0, len(lines) - new_page))
            # Query results stay in source order, so the current match keeps
            # its index and gets a new row when we rebuild the highlights.
            matches, marks = find_matches(messages, lines, query)
            if match_in_view and current < len(matches) and not top <= matches[current] < top + new_page:
                top = match_top(lines, messages, matches[current], new_page)
            continue
        action = key_action(key)
        if action == 'quit':
            raise KeyboardInterrupt
        if small:
            # Only resizing or leaving work until the terminal is big enough.
            if action == 'back':
                return
            continue
        if mode == 'help':
            if key in HELP_KEYS_TOGGLE or action == 'back':
                mode = 'read'
            elif action in ('up', 'down'):
                help_top += 1 if action == 'down' else -1
            elif action in ('page-up', 'page-down'):
                help_top += rows - 1 if action == 'page-down' else 1 - rows
            continue
        if mode == 'find':
            entered, done = edit_prompt(entered, key)
            if done == 'cancel':
                mode = 'read'
            if done != 'apply':
                continue
            mode, query = 'read', entered.strip() and entered
            matches, marks = find_matches(messages, lines, query)
            if not query:
                current = None  # an empty search clears the highlights
                continue
            if not matches:
                current, note = None, 'No match: ' + query
                continue
            # Start from the newest match on screen or above it.
            above = [n for n, r in enumerate(matches) if r < top + page]
            current = above[-1] if above else 0
            top = match_top(lines, messages, matches[current], page)
            note = match_note(current, len(matches))
            continue
        note = ''
        if key in HELP_KEYS_TOGGLE:
            mode, help_top = 'help', 0
            continue
        if action == 'back':
            # Requests already queued stay with nchat, which finishes them in
            # the background; the next preview of this chat shows the image.
            # The "Downloading" notes belong to this view and end with it.
            return
        if action == 'up':
            top -= 1
        elif action == 'down':
            top += 1
        elif action == 'page-up':
            top -= page
        elif action == 'page-down':
            top += page
        elif action == 'oldest':
            top = 0
        elif action == 'newest':
            top = len(lines)-page
        elif action == 'download':
            candidates = [(i,m) for i,m in enumerate(messages) if i not in downloads
                          and not message_is_view_once(m)
                          and is_image_reference(m.get('fileInfo','')) and not cached_file(m['fileInfo'])
                          and m['_start'] < top+page and m['_end'] > top]
            if not candidates:
                note = ('Hidden · Ctrl+V in nchat to view' if any(message_is_view_once(m)
                        and m['_start'] < top+page and m['_end'] > top for m in messages) else
                        'No uncached image in view. Scroll to an image first.')
            else:
                index, message = candidates[0]
                try:
                    request = queue_download(message)
                    if request:
                        downloads[index] = (request,time.monotonic()+45)
                        message['_download_state'] = 'Downloading via nchat — you can keep scrolling.'
                    else:
                        path = inline_image_path(message)
                        if path:
                            sizes.update(dimensions([path]))
                    lines, images = layout(messages, sizes, cols, rows, cell_ratio())
                    matches, marks = find_matches(messages, lines, query)
                except (ValueError, OSError, sqlite3.Error) as error:
                    note = str(error)
        elif action == 'find':
            mode, entered = 'find', query  # the last search is filled in
        elif action in ('next', 'previous') and query:
            if not matches:
                note = 'No match: ' + query
            else:
                current, wrapped = step_match(current, len(matches), 1 if action == 'next' else -1)
                top = match_top(lines, messages, matches[current], page)
                note = match_note(current, len(matches), wrapped)


def open_cache(database):
    # Both the main cache and any contact database are opened read-only.
    db = sqlite3.connect(Path(database).resolve().as_uri()+'?mode=ro', uri=True, timeout=1)
    db.row_factory = sqlite3.Row
    return db


def setup_contacts(db, root, profile):
    fallback = 'CREATE TEMP VIEW resolved_contacts AS SELECT id,name FROM contacts2'
    session = root / 'profiles' / profile / 'session.db'
    if profile.startswith('WhatsAppMd_') and session.is_file():
        try:
            db.execute('ATTACH DATABASE ? AS wa', (session.resolve().as_uri()+'?mode=ro',))
            db.execute("""
                CREATE TEMP VIEW resolved_contacts AS
                WITH candidates AS (
                  SELECT id,name,0 AS priority FROM contacts2
                  WHERE trim(COALESCE(name,'')) <> '' AND name <> id
                    AND name <> replace(id,'@s.whatsapp.net','')
                    AND name <> replace(id,'@lid','')
                  UNION ALL
                  SELECT their_jid,
                    COALESCE(NULLIF(full_name,''),NULLIF(first_name,''),
                             NULLIF(push_name,''),NULLIF(business_name,'')),1
                  FROM wa.whatsmeow_contacts
                ), aliases AS (
                  SELECT lid||'@lid' AS id,pn||'@s.whatsapp.net' AS other
                  FROM wa.whatsmeow_lid_map
                  UNION ALL
                  SELECT pn||'@s.whatsapp.net',lid||'@lid'
                  FROM wa.whatsmeow_lid_map
                ), expanded AS (
                  SELECT id,name,priority FROM candidates
                  UNION ALL
                  SELECT a.id,c.name,c.priority+2 FROM aliases a
                  JOIN candidates c ON c.id=a.other
                ), ranked AS (
                  SELECT id,name,row_number() OVER (PARTITION BY id ORDER BY priority,name) AS rn
                  FROM expanded WHERE trim(COALESCE(name,'')) <> ''
                ) SELECT id,name FROM ranked WHERE rn=1
            """)
            db.execute('SELECT * FROM resolved_contacts LIMIT 1').fetchone()
            return
        except sqlite3.Error:
            db.execute('DROP VIEW IF EXISTS temp.resolved_contacts')
    db.execute(fallback)


def local_time(milliseconds, fmt):
    try:
        return datetime.fromtimestamp(int(milliseconds)/1000).strftime(fmt)
    except (OSError, OverflowError, TypeError, ValueError):
        return 'Unknown time'


SERVICE_NAMES = {'WhatsAppMd': 'WhatsApp', 'WhatsApp': 'WhatsApp', 'Telegram': 'Telegram', 'Signal': 'Signal'}


def service_labels(profiles):
    """Readable service per profile, plus a short account label when one
    service has several accounts (the profile suffix, or its last 4 digits)."""
    names = {p: SERVICE_NAMES.get(p.split('_', 1)[0], p.split('_', 1)[0]) for p in profiles}
    labels = {}
    for profile, name in names.items():
        if sum(other == name for other in names.values()) < 2:
            labels[profile] = name
            continue
        suffix = profile.split('_', 1)[1] if '_' in profile else profile
        digits = re.sub(r'\D', '', suffix)
        short = '…' + digits[-4:] if re.fullmatch(r'\+?[\d ]{5,}', suffix) else clip(suffix, 12, '…')
        labels[profile] = name + ' ' + short
    clashes = [profile for profile, label in labels.items() if list(labels.values()).count(label) > 1]
    for profile in clashes:
        labels[profile] = names[profile] + ' ' + profile.split('_', 1)[-1]
    return labels


def read_chats(root):
    chats = []
    for database in sorted((root / 'history').glob('*/db.sqlite')):
        try:
            with contextlib.closing(open_cache(database)) as db:
                profile = database.parent.name
                setup_contacts(db, root, profile)
                rows = db.execute("""
                    WITH latest AS (
                      SELECT chatId,MAX(CAST(timeSent AS INTEGER)) AS timeSent
                      FROM messages WHERE chatId IS NOT NULL AND chatId <> ''
                      GROUP BY chatId
                    ), chat_ids AS (
                      SELECT id FROM chats2
                      UNION
                      SELECT chatId FROM latest
                    )
                    SELECT ch.id,COALESCE(NULLIF(c.name,''),ch.id) AS name,
                           COALESCE(latest.timeSent,0) AS timeSent
                    FROM chat_ids ch LEFT JOIN resolved_contacts c ON c.id=ch.id
                    LEFT JOIN latest ON latest.chatId=ch.id
                """)
                for row in rows:
                    chats.append(dict(database=str(database.resolve()),profileId=profile,
                                      chatId=row['id'],
                                      name=row['name'],timeSent=int(row['timeSent'] or 0)))
        except sqlite3.Error as error:
            print('Could not read a conversation cache: '+str(error),file=sys.stderr)
    labels = service_labels({chat['profileId'] for chat in chats})
    for chat in chats:
        chat['service'] = labels[chat['profileId']]
    return sorted(chats,key=lambda chat: chat['timeSent'],reverse=True)


def read_messages(chat, root):
    messages = []
    with contextlib.closing(open_cache(Path(chat['database']))) as db:
        setup_contacts(db,root,chat['profileId'])
        columns = {row['name'] for row in db.execute('PRAGMA table_info(messages)')}
        # Old upstream caches lack these flags; never migrate a cache while browsing.
        flags = ','.join(('COALESCE(m.'+name+',0)' if name in columns else '0')+' AS '+name
                         for name in ('isEdited','isDeleted'))
        rows = db.execute("""
            SELECT m.id,m.senderId,COALESCE(m.text,'') AS text,
                   COALESCE(m.quotedText,'') AS quotedText,COALESCE(m.fileInfo,'') AS fileInfo,
                   m.timeSent,m.isOutgoing,COALESCE(NULLIF(sender.name,''),m.senderId,'Unknown') AS sender,
                   """+flags+"""
            FROM messages m LEFT JOIN resolved_contacts sender ON sender.id=m.senderId
            WHERE m.chatId=? ORDER BY CAST(m.timeSent AS INTEGER),m.id
        """,(chat['chatId'],))
        for row in rows:
            body = row['text'] or ('' if row['fileInfo'] else '[empty message]')
            if row['isDeleted']:
                body = (body + ' [deleted]').lstrip()
            messages.append(dict(sender='You' if row['isOutgoing'] else row['sender'],
                                 timeSent=row['timeSent'],edited=bool(row['isEdited']),
                                 quote=row['quotedText'],text=body,fileInfo=row['fileInfo'],
                                 database=chat['database'],profileId=chat['profileId'],
                                 chatId=chat['chatId'],msgId=row['id']))
    return messages


FZF_FIELDS = ['--delimiter=\t', '--with-nth=2..', '--no-sort']


def chat_key(chat):
    return (chat['database'], chat['chatId'])


def picker_position(listing, query, index):
    """1-based row of listing[index] in fzf's filtered list, or None."""
    if not query:
        return index + 1
    result = subprocess.run(['fzf', '--filter='+query, *FZF_FIELDS], input='\n'.join(listing),
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=False)
    wanted = str(index)+'\t'
    for row, line in enumerate(result.stdout.splitlines(), 1):
        if line.startswith(wanted):
            return row
    return None


def picker_header(columns):
    keys = 'Type to search · Enter Open · Esc Quit'
    if text_width(keys + ' · ' + READ_ONLY) <= columns - 6:
        return keys + ' · Preview, no read receipts'
    return 'Enter Open · Esc Quit\n' + READ_ONLY


def list_date(milliseconds, now=None):
    if not milliseconds:
        return 'No messages'
    try:
        when = datetime.fromtimestamp(int(milliseconds)/1000)
    except (OSError, OverflowError, TypeError, ValueError):
        return 'Unknown'
    now = now or datetime.now()
    if when.year == now.year:
        return '%2d %s' % (when.day, when.strftime('%b %H:%M'))
    return '%2d %s' % (when.day, when.strftime('%b %Y'))


def picker_rows(chats, now=None):
    # Service and date first, padded, so a long name never hides the date.
    width = max([text_width(chat['service']) for chat in chats] + [1])
    rows = []
    for index, chat in enumerate(chats):
        name = clean(str(chat['name']).replace('\t',' ').replace('\n',' '))
        service = chat['service'] + ' ' * (width - text_width(chat['service']))
        rows.append(str(index)+'\t'+service+'  '+'%-12s' % list_date(chat['timeSent'], now)+'  '+name)
    return rows


def pick_chat(root, query, last=None):
    """Return (chat, query) for the chosen chat, or None when the user leaves."""
    if not shutil.which('fzf'):
        raise ValueError('Install fzf to choose a cached conversation.')
    chats = read_chats(root)
    if not chats:
        raise ValueError('No cached nchat conversations found in '+str(root))
    listing = picker_rows(chats)
    command = ['fzf','--height=85%','--reverse','--border','--border-label= nchat-peek ',*FZF_FIELDS,
               '--prompt=Chat > ','--header='+picker_header(shutil.get_terminal_size().columns),
               '--query='+query,
               '--print-query','--bind=enter:accept-non-empty']
    # Coming back from a chat: put the cursor on it again under the same query.
    previous = next((i for i, chat in enumerate(chats) if chat_key(chat) == last), None)
    position = picker_position(listing, query, previous) if previous is not None else None
    if position:
        command.append('--bind=load:pos(%d)' % position)
    if last is not None:
        # fzf draws inline, so wipe the chat that was just closed.
        print('\033[H\033[2J', end='', flush=True)
    result = subprocess.run(command, input='\n'.join(listing), text=True, stdout=subprocess.PIPE)
    if result.returncode in (1,130):
        return None
    if result.returncode:
        raise ValueError('The conversation picker failed.')
    typed, _, chosen = result.stdout.partition('\n')
    return chats[int(chosen.split('\t',1)[0])], typed


def browse(root, query, pick=pick_chat, view=None):
    """Picker and viewer round trip: leaving a chat returns to the picker."""
    view = view or view_chat
    last = None
    while True:
        chosen = pick(root, query, last)
        if chosen is None:
            return
        chat, query = chosen
        last = chat_key(chat)
        view(chat, root)


def clear_images():
    # The viewer shares the terminal image store with nchat. Invalidate
    # retained placements after clearing it so fzf and nchat start clean.
    render_images([])
    clear_helper = find_helper('nchat-image-clear')
    if clear_helper:
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            subprocess.run([clear_helper], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=2, check=False)


def show(title, messages, back='Back'):
    paths = [path for m in messages if (path := inline_image_path(m))]
    if paths:
        print('Loading cached images…', flush=True)
    sizes = dimensions(paths)
    try:
        win = curses.initscr()
        try:
            curses.noecho()
            curses.cbreak()
            viewer(win, title, messages, sizes, back)
        finally:
            # Restoring a hung-up terminal can fail too. Try every step.
            with contextlib.suppress(curses.error):
                win.keypad(False)
            with contextlib.suppress(curses.error):
                curses.echo()
            with contextlib.suppress(curses.error):
                curses.nocbreak()
            with contextlib.suppress(curses.error):
                curses.endwin()
    finally:
        clear_images()


def view_chat(chat, root):
    show((clean(chat['name']), chat['service']), read_messages(chat, root))


def round_trip_self_test():
    # Viewer keys: Esc and q go back, Enter is inert, F9 jumps to the newest message.
    assert key_action('q') == key_action('\x1b') == 'back'
    assert key_action('\x03') == 'quit'
    assert key_action('\n') is None and key_action(curses.KEY_ENTER) is None
    assert key_action(curses.KEY_F9) == key_action('G') == key_action(curses.KEY_END) == 'newest'
    assert key_action(' ') == 'page-down' and key_action('b') == 'page-up'
    assert '\x1b' in HELP_KEYS_TOGGLE + ('q', '\x1b') and curses.KEY_F1 in HELP_KEYS_TOGGLE
    assert edit_prompt('abc', '\n') == ('abc', 'apply') == edit_prompt('abc', curses.KEY_ENTER)
    assert edit_prompt('abc', '\r') == ('abc', 'apply')
    assert edit_prompt('abc', '\x1b') == ('abc', 'cancel')
    assert edit_prompt('abc', '\x7f') == edit_prompt('abc', curses.KEY_BACKSPACE) == ('ab', None)
    assert edit_prompt('abc', '\x15') == ('', None) and edit_prompt('ab', 'c') == ('abc', None)
    assert edit_prompt('ab', curses.KEY_F9) == ('ab', None) and edit_prompt('ab', '\x07') == ('ab', None)
    assert key_action('j') == key_action(curses.KEY_DOWN) == 'down'
    # The loop returns to the picker with the last query and the chat just viewed.
    chat_a = {'database':'/a','chatId':'1','name':'A','service':'WhatsApp'}
    chat_b = {'database':'/b','chatId':'1','name':'B','service':'Telegram'}
    picks, views = [], []
    answers = iter([(chat_a,'sam'), (chat_b,'sample b'), None])
    browse('root', 'initial', pick=lambda root, query, last: picks.append((query, last)) or next(answers),
           view=lambda chat, root: views.append(chat['name']))
    assert picks == [('initial',None), ('sam',('/a','1')), ('sample b',('/b','1'))]
    assert views == ['A', 'B']
    # Ctrl-C in a viewer ends the whole program, not just the chat.
    picks.clear()
    def interrupted(chat, root):
        raise KeyboardInterrupt
    try:
        browse('root', '', pick=lambda root, query, last: picks.append(query) or (chat_a, 'x'), view=interrupted)
    except KeyboardInterrupt:
        pass
    else:
        raise AssertionError('Ctrl-C must leave nchat-peek')
    assert picks == ['']
    listing = ['0\tWhatsApp\tSample alpha\t2026', '1\tTelegram\tSample beta\t2026',
               '2\tWhatsApp\tSample alpha two\t2026']
    assert picker_position(listing, '', 1) == 2
    if shutil.which('fzf'):
        assert picker_position(listing, 'alpha', 2) == 2
        assert picker_position(listing, 'alpha', 1) is None


def labels_self_test():
    assert service_labels(['WhatsAppMd_+6590001234', 'Telegram_+447000111222']) == {
        'WhatsAppMd_+6590001234': 'WhatsApp', 'Telegram_+447000111222': 'Telegram'}
    assert service_labels(['WhatsAppMd_+6590001234', 'WhatsAppMd_+6590005678', 'Telegram_x']) == {
        'WhatsAppMd_+6590001234': 'WhatsApp …1234', 'WhatsAppMd_+6590005678': 'WhatsApp …5678',
        'Telegram_x': 'Telegram'}
    # Same last digits: fall back to the whole suffix.
    assert set(service_labels(['Telegram_+4411112222', 'Telegram_+6511112222']).values()) == {
        'Telegram +4411112222', 'Telegram +6511112222'}
    assert service_labels(['Telegram_work', 'Telegram_home'])['Telegram_work'] == 'Telegram work'
    assert title_text('Sample group', 'WhatsApp', 80) == 'Sample group · WhatsApp — Preview · no read receipts'
    wide = title_text('Sample group', 'WhatsApp', 100, 'Messages 2–9 of 9')
    assert wide.startswith('Sample group · WhatsApp — Preview · no read receipts ') and wide.endswith('Messages 2–9 of 9')
    assert text_width(wide) == 99
    assert title_text('Sample group', 'WhatsApp', 40) == 'Sample group · WhatsApp — Preview'
    narrow = title_text('A very long synthetic group name here', 'WhatsApp', 40)
    assert narrow.endswith('… — Preview') and text_width(narrow) <= 39
    assert picker_header(100) == 'Type to search · Enter Open · Esc Quit · Preview, no read receipts'
    assert picker_header(60) == 'Enter Open · Esc Quit\nPreview · no read receipts'
    now = datetime(2026, 12, 27, 12)
    rows = picker_rows([{'service':'WhatsApp …1234','name':'Group\tname','timeSent':
                         int(datetime(2026, 12, 7, 9, 5).timestamp()*1000)},
                        {'service':'Telegram','name':'Old','timeSent':int(datetime(2025, 3, 1).timestamp()*1000)},
                        {'service':'Telegram','name':'Empty','timeSent':0}], now)
    assert rows == ['0\tWhatsApp …1234   7 Dec 09:05  Group name', '1\tTelegram         1 Mar 2025   Old',
                    '2\tTelegram        No messages   Empty']


def footer_self_test():
    seen = set()
    for width in range(MIN_COLUMNS, 220):
        text = footer_text(width)
        assert text_width(text) <= width - 1 and text.endswith('F1 Help · Esc/q Back'), (width, text)
        seen.add(text)
        noted = footer_text(width, 'Match 3/12 · wrapped')
        assert text_width(noted) <= width - 1 and noted.endswith('F1 Help · Esc/q Back'), (width, noted)
        assert noted.startswith('Match 3') or width < 46, (width, noted)
    assert seen == set(footer_keys()[:-1]), seen
    assert footer_text(25) == 'F1 Help · Esc/q Back'
    assert footer_text(100) == '↑↓ Scroll · / Find · n/N Next/prev · d Download · F1 Help · Esc/q Back'
    assert footer_text(60) == '↑↓ Scroll · / Find · d Download · F1 Help · Esc/q Back'
    assert footer_text(40) == '/ Find · F1 Help · Esc/q Back'
    assert footer_text(80, 'No match: zzz') == 'No match: zzz' + ' ' * 12 + '↑↓ Scroll · / Find · d Download · F1 Help · Esc/q Back'
    long_note = footer_text(40, 'Start the updated nchat with the same configuration directory')
    assert long_note.endswith('…  F1 Help · Esc/q Back') and text_width(long_note) == 39
    assert footer_text(60, back='Quit').endswith('Esc/q Quit')
    text = footer_text(60, 'Match 1/2 · wrapped', searching=True)
    assert text.startswith('Match 1/2 · wrapped  ') and text.endswith('  n/N Next/prev · F1 Help · Esc/q Back')
    assert text_width(text) == 59
    assert footer_text(100, 'Match 3/12', searching=True).endswith('/ Find · n/N Next/prev · d Download · F1 Help · Esc/q Back')
    for width in range(MIN_COLUMNS, 220):
        text = footer_text(width, 'Match 10/12 · wrapped', searching=True)
        assert text_width(text) <= width - 1 and text.endswith('F1 Help · Esc/q Back'), (width, text)
    for width in (MIN_COLUMNS, 60, 100, 216):
        lines = help_lines(width)
        assert all(text_width(line) <= width - 1 for line in lines), width
        text = '\n'.join(lines)
        for needed in ('F9', 'F1', 'Esc', 'Ctrl-C', 'n  N', 'PgUp', 'Back to the chat list', READ_ONLY):
            assert needed in text, (width, needed)
    assert 'Quit nchat-peek' in '\n'.join(help_lines(80, 'Quit')) and 'Chat list' not in '\n'.join(help_lines(80, 'Quit'))


def reading_self_test():
    # Word wrap: break between words, cut only words longer than the row.
    assert wrap('hello world', 7) == ['hello', 'world']
    assert wrap('one two three four', 9) == ['one two', 'three', 'four']
    assert wrap('see https://example.invalid/abc', 10) == ['see', 'https://ex', 'ample.inva', 'lid/abc']
    assert wrap('  > keep the indent', 40) == ['  > keep the indent']
    assert wrap('', 5) == [''] and wrap('a\n\nb', 5) == ['a', '', 'b']
    assert wrap('wide 漢字漢字', 6) == ['wide', '漢字漢', '字']
    assert all(text_width(line) <= 13 for line in wrap('x ' * 40 + 'y' * 50, 13))
    day1 = int(datetime(2026, 12, 26, 9, 5).timestamp() * 1000)
    day2 = int(datetime(2026, 12, 27, 18, 30).timestamp() * 1000)
    chat = [dict(sender='Sender One', timeSent=day1, text='First synthetic message'),
            dict(sender='Sender Two', timeSent=day1 + 60000, edited=True, quote='First synthetic message',
                 text='A reply long enough to wrap onto a second row here'),
            dict(sender='You', timeSent=day2, text='Next day [deleted]')]
    lines, placements = layout(chat, {}, 40, 24, 0.5)
    texts = [row.text for row in lines]
    assert texts == ['── Sat 26 Dec 2026 ──', '09:05  Sender One', 'First synthetic message', '',
                     '09:06  Sender Two (edited)', '  > First synthetic message',
                     'A reply long enough to wrap onto a', 'second row here', '',
                     '── Sun 27 Dec 2026 ──', '18:30  You', 'Next day [deleted]', ''], texts
    header = lines[4]
    assert row_runs(header, header.text) == [('09:06', frozenset({'dim'})), ('  ', frozenset()),
                                             ('Sender Two', frozenset({'bold'})), (' (edited)', frozenset({'dim'}))]
    assert row_runs(lines[0], lines[0].text) == [(lines[0].text, frozenset({'dim'}))]
    assert lines[5].kind == 'quote' and row_runs(lines[5], lines[5].text) == [(lines[5].text, frozenset({'dim'}))]
    assert chat[1]['_header'] == 4 and chat[2]['_start'] == 9
    assert position_text(lines, 0, 13, 3) == ('Messages 1–3 of 3', '1–3/3')
    assert position_text(lines, 4, 4, 3) == ('Message 2 of 3', '2/3')
    assert position_text(lines, 8, 3, 3) == ('Message 3 of 3', '3/3')  # blank and date rows don't count
    assert position_text(lines, 8, 2, 3) == ('', '')
    assert layout([], {}, 80, 24, 0.5)[0][0].text == 'No cached messages in this chat'
    # Images: at most half the transcript area, and no placeholder text beside a drawn image.
    assert image_box((100, 100), 100, 30) == (28, 14)
    assert image_box((40, 160), 60, 20) == (4, 9)
    photo = dict(sender='Sender One', timeSent=day1, text='', fileInfo='0,00,'+b'/x.png'.hex()+','+b'image/png'.hex())
    lines, placements = [Row('above', 'body', 0)], [(1, '/x.png', 4, 3)]
    lines += [Row('', 'image', 0) for _ in range(3)] + [Row('below', 'body', 0)]
    view, shown = screen_rows(lines, placements, 0, 5)
    assert [text for _, text in view] == ['above', '', '', '', 'below'] and shown == [('/x.png', 0, 2, 4, 3)]
    view, shown = screen_rows(lines, placements, 2, 3)
    assert [text for _, text in view] == [IMAGE_PLACEHOLDER, '', 'below'] and not shown
    view, shown = screen_rows(lines, placements, 0, 3)
    assert [text for _, text in view] == ['above', IMAGE_PLACEHOLDER, ''] and not shown
    assert row_runs(lines[1], IMAGE_PLACEHOLDER) == [(IMAGE_PLACEHOLDER, frozenset({'dim'}))]
    assert row_runs(lines[1], '') == []
    # Placeholders wrap instead of being cut at narrow widths.
    lines, _ = layout([photo], {}, 40, 20, 0.5)
    assert [row.text for row in lines][2:4] == ['[image not cached — press d to', 'download without opening the chat]']
    assert all(text_width(row.text) <= 38 for row in lines)
    assert strip_view_once('[View once] [Photo]') == ''
    assert strip_view_once('[View once] [Photo] caption') == 'caption'
    assert strip_view_once('[2000-01-01 00:00:00] Sender\n[View-once photo]') == '[2000-01-01 00:00:00] Sender'
    assert title_text('Group', 'Telegram', 70, ('Messages 25–31 of 31', '25–31/31')).endswith('Messages 25–31 of 31')
    assert title_text('Group', 'Telegram', 60, ('Messages 25–31 of 31', '25–31/31')).endswith('receipts      25–31/31')
    assert title_text('Sample Group Alpha', 'WhatsApp …1234', 60, ('Messages 25–31 of 31', '25–31/31')) == \
        'Sample Group Alpha · WhatsApp …1234 — Preview' + ' ' * 6 + '25–31/31'


def search_self_test():
    day = int(datetime(2026, 12, 26, 9, 5).timestamp() * 1000)
    chat = [dict(sender='Sender One', timeSent=day, text='A wrapping boundary test sits here'),
            dict(sender='Sender Two', timeSent=day + 60000, quote='quoted boundary', text='nothing'),
            dict(sender='Boundary Fan', timeSent=day + 120000, text='Last BOUNDARY')]
    # At 20 columns "wrapping boundary test" is split over two rows.
    lines, _ = layout(chat, {}, 22, 24, 0.5)
    texts = [row.text for row in lines]
    assert texts[2:4] == ['A wrapping boundary', 'test sits here'], texts
    found, marks = find_matches(chat, lines, 'boundary test')
    assert found == [2], found
    assert marks[2] == [(11, 19, 0)] and marks[3] == [(0, 4, 0)], marks
    found, marks = find_matches(chat, lines, 'boundary')
    # Body, quote (after its '  > ' prefix), sender name and a different case all match.
    assert len(found) == 4 and found == sorted(found)
    quote_row = found[1]
    assert lines[quote_row].text == '  > quoted boundary' and marks[quote_row] == [(11, 19, 1)]
    assert lines[found[2]].kind == 'header' and marks[found[2]] == [(7, 15, 2)]
    assert lines[found[3]].text == 'Last BOUNDARY'
    runs = row_runs(lines[2], lines[2].text, marks[2], current=0)
    assert ('boundary', frozenset({'match', 'current'})) in runs and ('A wrapping ', frozenset()) in runs
    runs = row_runs(lines[quote_row], lines[quote_row].text, marks[quote_row], current=0)
    assert ('boundary', frozenset({'match'})) in runs and ('  > quoted ', frozenset({'dim'})) in runs
    header = found[2]
    runs = row_runs(lines[header], lines[header].text, marks[header], current=2)
    assert runs[-2:] == [('Boundary', frozenset({'bold', 'match', 'current'})), (' Fan', frozenset({'bold'}))], runs
    assert find_matches(chat, lines, '') == ([], {}) and find_matches(chat, lines, 'zzz') == ([], {})
    assert find_matches(chat, lines, 'a.b') == ([], {})  # literal text, not a pattern
    # A match keeps its message's header (and date line) on screen.
    assert match_top(lines, chat, 3, 5) == chat[0]['_start'] == 0
    edge_chat = [dict(sender='Sender', timeSent=day, text='line\n' * 6 + 'needle\n' + 'more\n' * 8)]
    lines, _ = layout(edge_chat, {}, 40, 10, 0.5)
    row = find_matches(edge_chat, lines, 'needle')[0][0]
    assert row == 8 and edge_chat[0]['_header'] == 1
    assert match_top(lines, edge_chat, row, 8) == 1, 'The date displaced the sender'
    long_chat = [dict(sender='S', timeSent=day, text='\n'.join(['line %d' % n for n in range(30)] + ['needle'] +
                                                                ['more %d' % n for n in range(30)]))]
    lines, _ = layout(long_chat, {}, 40, 24, 0.5)
    row = find_matches(long_chat, lines, 'needle')[0][0]
    assert match_top(lines, long_chat, row, 10) == row - 1
    assert match_top(lines, long_chat, 3, 10) == 0
    # n/N step through matches and report wrapping.
    assert step_match(None, 3, 1) == (0, False) and step_match(None, 3, -1) == (2, False)
    assert step_match(0, 3, 1) == (1, False) and step_match(2, 3, 1) == (0, True)
    assert step_match(1, 3, -1) == (0, False) and step_match(0, 3, -1) == (2, True)
    assert match_note(2, 12) == 'Match 3/12' and match_note(0, 12, True) == 'Match 1/12 · wrapped'


class ViewerTestWindow:
    """Collect frames from the viewer and feed it a scripted key sequence."""

    def __init__(self, keys, rows=24, cols=80):
        self.keys = iter(keys)
        self.size = rows, cols
        self.frames = []
        self.lines = {}

    def bkgd(self, *args): pass
    def keypad(self, *args): pass
    def timeout(self, *args): pass
    def move(self, *args): pass
    def getmaxyx(self): return self.size
    def erase(self): self.lines = {}
    def refresh(self): self.frames.append(self.lines.copy())

    def addstr(self, y, x, text, attr):
        self.lines[y] = (self.lines.get(y, '') if x else '') + text

    def get_wch(self):
        key = next(self.keys)
        return key(self) if callable(key) else key

    def run(self, messages, sizes=None, **overrides):
        from unittest.mock import DEFAULT, patch

        setup = {'THUMBNAILS': None, 'cell_ratio': lambda: 0.5, **overrides}
        with patch.multiple(curses, curs_set=DEFAULT, start_color=DEFAULT, init_pair=DEFAULT,
                            color_pair=DEFAULT), patch.dict(globals(), setup):
            viewer(self, ('Synthetic chat', 'Telegram'), messages, sizes or {})


def image_failure_self_test(root):
    from types import SimpleNamespace
    from unittest.mock import patch

    photo = root / 'vanishing.png'
    photo.touch()  # The renderer sees a disappearing file; it needn't decode it.
    info = '0,00,%s,%s' % (str(photo).encode().hex(), b'image/png'.hex())
    messages = [dict(text='Transcript stays open', fileInfo=info)]
    now = 0

    def wait_for_render(_):
        nonlocal now
        now += 1
        raise curses.error('timeout')

    def run_renderer(args, **kwargs):
        if str(photo) in args:
            photo.unlink()
            raise subprocess.CalledProcessError(1, args)

    window = ViewerTestWindow([wait_for_render, 'q'])
    with patch.object(subprocess, 'run', side_effect=run_renderer):
        window.run(messages, {str(photo): (100, 100)}, time=SimpleNamespace(monotonic=lambda: now),
                   THUMBNAILS='synthetic-renderer')
    assert any('image unavailable' in line for line in window.frames[-1].values()), window.frames[-1]
    assert 'Transcript stays open' in window.frames[-1].values()


def resize_self_test():
    def narrow(window):
        window.size = window.size[0], 40
        return curses.KEY_RESIZE

    day = int(datetime(2026, 12, 26, 9, 5).timestamp() * 1000)
    messages = [dict(sender='Sender %d' % i, timeSent=day,
                     text=' '.join('m%03d-%02d' % (i, word) for word in range(28))) for i in range(100)]
    lines, _ = layout(messages, {}, 120, 12, 0.5)
    target = next(i for i, row in enumerate(lines) if row.msg == 94 and row.src == 'body' and row.off > 0)
    word = lines[target].text.split()[0]
    window = ViewerTestWindow(['k'] * (len(lines) - 10 - target) + [narrow, 'q'], 12, 120)
    window.run(messages)
    assert window.frames[-2][1].startswith(word), window.frames[-2]
    assert word in window.frames[-1][1].split(), window.frames[-1]

    messages = [dict(sender='First', timeSent=day, text='word ' * 100 + 'needle first\n' + 'more\n' * 20),
                dict(sender='Second', timeSent=day, text='needle second')]
    window = ViewerTestWindow(['g', '/', *'needle', '\n', narrow, 'n', 'q'], 10, 120)
    window.run(messages)
    for frame in window.frames[-3:-1]:
        assert any('needle first' in text for text in frame.values()), frame
        assert 'Match 1/2' in frame[9], frame
    assert any('needle second' in text for text in window.frames[-1].values()), window.frames[-1]
    assert 'Match 2/2' in window.frames[-1][9], window.frames[-1]


def help_scroll_self_test():
    window = ViewerTestWindow(['?', curses.KEY_DOWN, curses.KEY_UP,
                               curses.KEY_NPAGE, curses.KEY_PPAGE, 'q', 'q'], 24, 40)
    window.run([dict(text='Synthetic transcript')])
    initial, down, up, page_down, page_up, closed = window.frames[1:]
    assert 'More ↓' in initial[23] and 'Esc Close' in initial[23], initial
    assert down[0] != initial[0] and up == initial, (down, up)
    assert 'More ↑' in page_down[23] and page_up == initial, (page_down, page_up)
    assert {'Ctrl-C', '    Back to the chat list'} <= set(page_down.values()), page_down
    assert 'Synthetic transcript' in closed.values(), closed


def hang_up_self_test(root):
    import pty
    import select

    transcript = root / 'hangup-transcript'
    transcript.write_text('Synthetic title\nInstructions\n\n' + json.dumps({'text': 'Hang-up fixture ready'}) + '\n')
    for guard_only in (False, True):
        command = [sys.executable, str(Path(__file__).resolve()), '--config-dir', str(root), str(transcript)]
        if guard_only:
            # Keep SIGHUP ignored to exercise the input guard independently.
            command[1:1] = ['-c', 'import runpy, signal, sys; signal.signal = lambda *args: None; '
                                  'sys.argv = sys.argv[1:]; runpy.run_path(sys.argv[0], run_name="__main__")']
        child, master = pty.fork()
        if child == 0:
            try:
                os.environ.pop('STY', None)
                os.environ.update(TERM='xterm-256color', NCHAT_THUMBNAILS='/usr/bin/true', XDG_CACHE_HOME=str(root))
                signal.signal(signal.SIGHUP, signal.SIG_IGN)
                fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 80, 0, 0))
                os.execv(sys.executable, command)
            finally:
                os._exit(127)
        reaped = False
        try:
            output = bytearray()
            deadline = time.monotonic() + 4
            while b'Hang-up fixture ready' not in output and time.monotonic() < deadline:
                if select.select([master], [], [], .05)[0]:
                    chunk = os.read(master, 65536)
                    if not chunk:
                        break
                    output.extend(chunk)
            assert b'Hang-up fixture ready' in output, bytes(output)
            if guard_only:
                os.close(master)
                master = None
            else:
                # A live PTY isolates the handler from input failures.
                os.kill(child, signal.SIGHUP)
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline:
                pid, status = os.waitpid(child, os.WNOHANG)
                if pid:
                    reaped = True
                    assert os.waitstatus_to_exitcode(status) == 0, status
                    break
                if master is None:
                    time.sleep(.05)
                elif select.select([master], [], [], .05)[0]:
                    # The live terminal must consume curses' restoration output.
                    with contextlib.suppress(OSError):
                        os.read(master, 65536)
            assert reaped, 'Peek kept running after ' + ('PTY hang-up' if guard_only else 'SIGHUP')
        finally:
            if master is not None:
                os.close(master)
            if not reaped:
                with contextlib.suppress(ProcessLookupError):
                    os.kill(child, signal.SIGKILL)
                os.waitpid(child, 0)


def self_test():
    assert config_root('/tmp/nchat-example') == Path('/tmp/nchat-example').resolve()
    assert config_root(environ={'HOME':'/tmp/nchat-peek-nonexistent-home',
                               'XDG_CONFIG_HOME':'/tmp/nchat-xdg'}) == Path('/tmp/nchat-xdg/nchat').resolve()
    assert config_root(environ={'NCHAT_CONFIG_DIR':'/tmp/nchat-custom'}) == Path('/tmp/nchat-custom').resolve()
    assert clean('a\x1b[31m\x07b') == 'a[31mb'
    assert wrap('abcdef',3) == ['abc','def']
    assert image_box((100,100),80,24) == (22,11)
    with tempfile.TemporaryDirectory(prefix='nchat-peek-test-') as directory:
        root = Path(directory).resolve()
        hang_up_self_test(root)
        image_failure_self_test(root)
        fake_home = root / 'home'
        fake_home.mkdir()
        env = {'HOME':str(fake_home),'XDG_CONFIG_HOME':str(root / 'xdg')}
        assert config_root(environ=env) == root / 'xdg' / 'nchat'
        (fake_home / '.nchat').mkdir()
        assert config_root(environ=env) == fake_home / '.nchat'
        assert config_root(str(root / 'explicit'),env) == root / 'explicit'
        assert config_root(environ={**env,'NCHAT_CONFIG_DIR':str(root / 'env')}) == root / 'env'
        profile = 'WhatsAppMd_test'
        database = root / 'history' / profile / 'db.sqlite'
        database.parent.mkdir(parents=True)
        with sqlite3.connect(database) as db:
            # Current logical cache schema, deliberately without obsolete fileType.
            db.executescript("""
                CREATE TABLE chats2(id TEXT,isMuted INT,isPinned INT,lastMessageTime INT,isArchived INT);
                CREATE TABLE contacts2(id TEXT,name TEXT,phone TEXT,isSelf INT,isAlias INT);
                CREATE TABLE messages(chatId TEXT,id TEXT,senderId TEXT,text TEXT,quotedId TEXT,
                    quotedText TEXT,quotedSender TEXT,fileInfo TEXT,timeSent INT,isOutgoing INT,
                    isRead INT,isEdited INT,isDeleted INT,isPinned INT,reactions BLOB,isSequence INT);
                INSERT INTO chats2(id) VALUES ('chat'),('indexed-empty');
                INSERT INTO contacts2(id,name) VALUES ('chat','Sample group'),('100@lid','100'),
                    ('history-only','Sample direct chat'),('contact-only','Sample contact');
                INSERT INTO messages(chatId,id,senderId,text,timeSent,isOutgoing)
                    VALUES ('history-only','direct','history-only','Cached direct message',999000,0);
            """)
            info = '0,'+b'image-id'.hex()+','+b'/missing-image.png'.hex()+','+b'image/png'.hex()
            db.execute('INSERT INTO messages(chatId,id,senderId,text,quotedText,fileInfo,timeSent,'
                       'isOutgoing,isEdited,isDeleted) VALUES (?,?,?,?,?,?,?,?,?,?)',
                       ('chat','message','100@lid','Synthetic message','A quote',info,1000000,0,1,1))
        session = root / 'profiles' / profile / 'session.db'
        session.parent.mkdir(parents=True)
        with sqlite3.connect(session) as db:
            db.executescript("""
                CREATE TABLE whatsmeow_contacts(their_jid TEXT,full_name TEXT,first_name TEXT,
                    push_name TEXT,business_name TEXT);
                CREATE TABLE whatsmeow_lid_map(lid TEXT,pn TEXT);
                INSERT INTO whatsmeow_contacts VALUES ('200@s.whatsapp.net','Sample Sender','','','');
                INSERT INTO whatsmeow_lid_map VALUES ('100','200');
            """)
        chats = read_chats(root)
        assert [chat['chatId'] for chat in chats] == ['chat', 'history-only', 'indexed-empty']
        assert chats[0]['service'] == 'WhatsApp'
        assert chats[0]['name'] == 'Sample group'
        assert chats[1]['name'] == 'Sample direct chat'
        assert 'Cached direct message' in read_messages(chats[1],root)[0]['text']
        messages = read_messages(chats[0],root)
        assert len(messages) == 1 and messages[0]['sender'] == 'Sample Sender'
        assert messages[0]['edited'] and messages[0]['text'] == 'Synthetic message [deleted]'
        assert messages[0]['quote'] == 'A quote'
        # Bound ids remain safe, and older caches work without custom columns.
        legacy = root / 'history' / 'Telegram_test' / 'db.sqlite'
        legacy.parent.mkdir(parents=True)
        with sqlite3.connect(legacy) as db:
            db.executescript("""
                CREATE TABLE chats2(id TEXT);
                CREATE TABLE contacts2(id TEXT,name TEXT);
                CREATE TABLE messages(chatId TEXT,id TEXT,senderId TEXT,text TEXT,
                    quotedText TEXT,fileInfo TEXT,timeSent INT,isOutgoing INT);
            """)
            db.execute('INSERT INTO chats2 VALUES (?)',("chat'quoted",))
            db.execute('INSERT INTO contacts2 VALUES (?,?)',("chat'quoted",'Old group'))
            db.execute('INSERT INTO messages VALUES (?,?,?,?,?,?,?,?)',
                       ("chat'quoted",'old','sender','Legacy text','','',2000000,1))
        legacy_chat = next(chat for chat in read_chats(root) if chat['profileId'] == 'Telegram_test')
        assert read_messages(legacy_chat,root)[0]['sender'] == 'You'
        assert is_image_reference(info) and not cached_file(info)
        assert not refresh_attachment(messages[0])
        photo = root / 'synthetic-cached-photo.png'
        photo.write_bytes(b'Synthetic path fixture; never decode this file')
        cached_info = '0,'+b'image-id'.hex()+','+str(photo).encode().hex()+','+b'image/png'.hex()
        protected = [
            {'text':'Flagged cached photo', 'fileInfo':cached_info+',31\n'},
            {'text':'Flagged uncached photo', 'fileInfo':info+',31'},
            {'text':'[2000-01-01 00:00:00] Sender\n[View once] [Photo]', 'fileInfo':cached_info},
            {'text':'[View-once photo]', 'fileInfo':cached_info},
        ]
        for message in protected:
            assert message_is_view_once(message) and inline_image_path(message) is None
            lines, placements = layout([message], {str(photo):(100,100)}, 80, 24, 0.5)
            texts = [row.text for row in lines]
            assert not placements and 'View-once photo' in texts
            assert 'Hidden · Ctrl+V in nchat to view' in texts
            # One label only: the protocol's own "[View once] [Photo]" tag is not repeated.
            assert not any('View once' in text or '[View-once' in text for text in texts), texts
            try:
                queue_download(message, root / 'must-not-create')
            except ValueError as error:
                assert 'Ctrl+V in nchat' in str(error)
            else:
                raise AssertionError('View-once media must never enter the peek download bridge')
        assert not (root / 'must-not-create').exists()
        voice = {'text':'[View-once voice note]', 'fileInfo':''}
        assert message_is_view_once(voice)
        lines, placements = layout([voice], {}, 80, 24, 0.5)
        assert not placements and 'View-once attachment' in [row.text for row in lines]
        normal = {'text':'Normal photo', 'fileInfo':cached_info}
        assert not message_is_view_once(normal) and inline_image_path(normal) == str(photo)
        assert layout([normal], {str(photo):(100,100)}, 80, 24, 0.5)[1]
        assert not is_view_once(cached_info+',30') and image_path(cached_info+',31') is None
        with contextlib.closing(open_cache(database)) as db:
            try:
                db.execute('DELETE FROM messages')
            except sqlite3.OperationalError:
                pass
            else:
                raise AssertionError('Cache must be read-only')
        queue = root / 'queue'
        queue.mkdir(mode=0o700)
        (queue / 'server').write_text(str(os.getpid()))
        request = queue_download(messages[0],queue)
        assert request.read_text().splitlines() == [messages[0][key].encode().hex()
                                                  for key in ('profileId','chatId','msgId')]
        assert stat.S_IMODE(request.stat().st_mode) == 0o600
        before_requests = set(queue.glob('*.request'))
        with sqlite3.connect(database) as db:
            db.execute('UPDATE messages SET fileInfo=? WHERE id=?', (info+',31','message'))
        try:
            queue_download(messages[0],queue)
        except ValueError as error:
            assert 'Ctrl+V in nchat' in str(error)
        else:
            raise AssertionError('A newly refreshed view-once flag must prevent a queued download')
        assert set(queue.glob('*.request')) == before_requests
        with sqlite3.connect(database) as db:
            db.execute('UPDATE messages SET fileInfo=? WHERE id=?', (info,'message'))
        messages[0]['fileInfo'] = info
        queue.chmod(0o755)
        try:
            queue_download(messages[0],queue)
        except ValueError as error:
            assert 'private' in str(error)
        else:
            raise AssertionError('An unprotected queue must be rejected')
    round_trip_self_test()
    labels_self_test()
    footer_self_test()
    reading_self_test()
    search_self_test()
    resize_self_test()
    help_scroll_self_test()
    print('nchat-peek self-test passed (synthetic data only; view-once cached/uncached/legacy previews and downloads hidden)')


def main():
    global DOWNLOAD_QUEUE
    parser = argparse.ArgumentParser(
        prog='nchat-peek', usage='nchat-peek [--config-dir DIR] [search words]',
        description='Preview cached nchat chats without opening them or sending read receipts. '
                    'Pick a chat, read it, and press Esc or q to go back to the list.')
    parser.add_argument('--config-dir','--config','--confdir','-d',dest='config_dir',
                        help='nchat config directory (default: NCHAT_CONFIG_DIR, legacy ~/.nchat, or XDG_CONFIG_HOME/nchat)')
    parser.add_argument('--pick',action='store_true',help=argparse.SUPPRESS)  # set by the nchat-peek wrapper
    parser.add_argument('--self-test',action='store_true',help='test synthetic data without opening your cache')
    parser.add_argument('inputs',nargs='*',metavar='search words',help='start the chat list with this search')
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    signal.signal(signal.SIGHUP, hang_up)
    root = config_root(args.config_dir)
    DOWNLOAD_QUEUE = root / 'peek-downloads'
    if args.pick:
        browse(root, ' '.join(args.inputs))
        return
    if len(args.inputs) != 1:
        parser.error('provide a transcript or use --pick')
    with open(args.inputs[0]) as f:
        title = (clean(next(f).strip()), '')
        next(f)  # previous pager instructions
        next(f)  # blank line
        messages = [json.loads(line) for line in f if line.strip()]
    show(title, messages, back='Quit')


if __name__ == '__main__':
    try:
        main()
    except (KeyboardInterrupt, TerminalLost):
        pass
    except (OSError, ValueError, sqlite3.Error, subprocess.SubprocessError) as error:
        print('nchat-peek: '+str(error),file=sys.stderr)
        sys.exit(1)
