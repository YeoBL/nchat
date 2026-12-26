"""Current-status UI checks using temporary synthetic contacts and real PTYs."""
import argparse
import contextlib
import curses
import fcntl
import importlib.machinery
import importlib.util
import hashlib
import io
import json
import os
from pathlib import Path
import pty
import re
import select
import signal
import sqlite3
import struct
import subprocess
import sys
import tempfile
import termios
import time
from unittest.mock import patch

sys.dont_write_bytecode = True
SCRIPT = Path(__file__).with_name('nchat-presence')
loader = importlib.machinery.SourceFileLoader('presence_current', str(SCRIPT))
spec = importlib.util.spec_from_loader(loader.name, loader)
app = importlib.util.module_from_spec(spec)
loader.exec_module(app)


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def teardown_check():
    """A failed terminal restoration step must not mask the viewer error."""
    error = ValueError('synthetic viewer failure')
    window = Window([], 80)
    for failed in ('keypad', 'echo', 'nocbreak', 'endwin'):
        calls = []

        def record(name):
            calls.append(name)
            if name == failed:
                raise curses.error('synthetic restoration failure')

        def fail(_):
            raise error

        with patch.object(window, 'keypad', side_effect=lambda enabled: None if enabled else record('keypad')), \
             patch.object(curses, 'initscr', return_value=window), patch.object(curses, 'noecho'), \
             patch.object(curses, 'cbreak'), patch.object(curses, 'echo', side_effect=lambda: record('echo')), \
             patch.object(curses, 'nocbreak', side_effect=lambda: record('nocbreak')), \
             patch.object(curses, 'endwin', side_effect=lambda: record('endwin')):
            try:
                app.run_screen(fail)
            except ValueError as original:
                check(original is error, 'Restoration replaced the viewer exception')
            else:
                check(False, 'Restoration swallowed the viewer exception')
        check(calls == ['keypad', 'echo', 'nocbreak', 'endwin'], 'Restoration skipped a step: %r' % calls)


class Clock:
    """A monotonic clock the key script can move forward."""
    def __init__(self): self.value = 1000.0
    def __call__(self): return self.value
    def after(self, seconds, key):
        def step():
            self.value += seconds
            return key
        return step


def frame_text(frame):
    return '\n'.join(value[0] for _, value in sorted(frame.items()))


MATCH_LABELS = (' · Phone/account match', ' · Single service', ' · Linked by you')


def panel_row(frame):
    """Row of the selected person's details heading (bold, after the list)."""
    return next((y for y, (text, attribute) in sorted(frame.items())
                 if y >= 4 and attribute & curses.A_BOLD and (
                     any(label in text for label in MATCH_LABELS)
                     or any(label.strip(' ·') in frame.get(y + 1, ('', 0))[0] for label in MATCH_LABELS))), None)


def panel_title(frame):
    row = panel_row(frame)
    return '' if row is None else frame[row][0]


def note_line(frame):
    """The dimmed note line of the list screen."""
    return next((text for _, (text, attribute) in sorted(frame.items()) if attribute & curses.A_DIM), '')


class Window:
    def __init__(self, keys, width, height=24):
        self.keys = iter(keys)
        self.width = width
        self.height = height
        self.frames = []
        self.lines = {}
        self.parts = {}
        self.part_frames = []

    def keypad(self, _): pass
    def timeout(self, _): pass
    def getmaxyx(self): return self.height, self.width
    def erase(self): self.lines, self.parts = {}, {}
    def addstr(self, y, x, text, attribute):
        # Segments drawn further along a row extend its text; parts keeps each one.
        if x and y in self.lines:
            self.lines[y] = (self.lines[y][0] + text, self.lines[y][1])
        else:
            self.lines[y] = (text, attribute)
        self.parts.setdefault(y, []).append((text, attribute))
    def refresh(self):
        self.frames.append(dict(self.lines))
        self.part_frames.append({y: list(parts) for y, parts in self.parts.items()})
    def get_wch(self):
        key = next(self.keys)
        if callable(key):
            key = key()
        if isinstance(key, Exception):
            raise key
        return key


COLOUR_PARAMETERS = set(range(30, 39)) | set(range(40, 49)) | set(range(90, 98)) | set(range(100, 108))


def check_no_colour(output):
    """Only bold, dim and reverse: no SGR sets a colour (39/49 reset to the
    terminal's own defaults and are allowed)."""
    for match in re.finditer(rb'\x1b\[([0-9;]*)m', bytes(output)):
        parameters = {int(value) for value in match.group(1).split(b';') if value}
        check(not parameters & COLOUR_PARAMETERS,
              'Terminal output sets a colour: %r' % match.group(0))


def vocabulary_checks():
    """Every status value of the approved table, at a fixed local noon so
    today/yesterday/year logic is independent of when and where tests run."""
    noon = app.datetime.datetime(2026, 12, 27, 12, 0)
    now = int(noon.timestamp() * 1000)
    local = lambda *parts: int(app.datetime.datetime(*parts).timestamp() * 1000)
    minute = 60_000

    def item(ts=None, hidden=False, **record):
        value = None if ts is None else dict(dict(ts=ts, u='x', on=0, seen=-1, recent=0), **record)
        return dict(record=value, hidden=hidden, identifier='1001', checked_ts=ts or 0)

    fresh, stale = now - 2 * minute, now - 18 * minute
    table = [
        (item(fresh, on=1), 'Reported online · 2m ago'),
        (item(now - 30_000, on=1), 'Reported online · just now'),
        (item(now + 30_000, on=1), 'Reported online · just now'),   # within the 60 s tolerance
        (item(stale, on=1), 'Was online · 18m ago'),
        (item(now - 3 * 3600_000, on=1), 'Was online · 3h ago'),
        (item(now + 120_000, on=1), 'Clock mismatch'),
        (item(now + 120_000, seen=local(2026, 12, 27, 0, 51)), 'Clock mismatch'),
        (item(fresh, seen=local(2026, 12, 27, 0, 51)), 'Last seen today 00:51'),
        (item(fresh, seen=local(2026, 12, 25, 23, 35)), 'Last seen 25 Dec 23:35'),
        (item(stale, seen=local(2026, 12, 25, 23, 35)), 'Last seen 25 Dec 23:35 · stale'),
        (item(fresh, seen=local(2026, 12, 26, 23, 35)), 'Last seen yesterday 23:35'),
        (item(stale, seen=local(2026, 12, 26, 23, 35)), 'Last seen yesterday · stale'),
        (item(fresh, seen=local(2025, 11, 22, 2, 13)), 'Last seen 22 Nov 2025 02:13'),
        (item(stale, seen=local(2025, 11, 22, 2, 13)), 'Last seen 22 Nov 2025 · stale'),
        (item(fresh, recent=1), 'Seen recently'),
        (item(stale, recent=1), 'Seen recently · stale'),
        (item(fresh, seen=2), 'Within a week'),
        (item(stale, seen=1), 'Within a month · stale'),
        (item(fresh, seen=-1), 'Unavailable'),
        (item(stale, seen=0), 'Unavailable'),
        (item(fresh, hidden=True, on=1), 'Unavailable'),
        (item(), 'No report'),
        (None, '—'),
    ]
    for value, expected in table:
        label = app.status_label(value, now)
        check(label == expected, 'Status label %r, expected %r' % (label, expected))
        check(app.text_cells(label) <= 30, 'Status label exceeds 30 cells: %r' % label)
        detail = app.status_detail('Telegram', value, now, 100)
        check('seen Seen' not in detail and 'seen —' not in detail and not re.search('· report (just|[0-9])', detail),
              'Details panel mixes poll and platform times: %r' % detail)
    # Narrow cells drop the time before "stale", and "stale" before clipping.
    old = item(stale, seen=local(2026, 12, 25, 23, 35))
    check(app.status_label(old, now, 24) == 'Last seen 25 Dec · stale', 'Time was not dropped before stale')
    check(app.status_label(old, now, 20) == 'Last seen 25 Dec', 'Stale was not dropped last')
    check(app.status_label(old, now, 10).endswith('…'), 'A too-narrow cell is not clipped visibly')
    yesterday = dict(item(stale, seen=local(2026, 12, 26, 23, 35)), service='Telegram')
    person = dict(name='Synthetic contact', manual=False, members=[yesterday])
    panel = app.panel_lines(person, now, 215)
    check(any('Last seen yesterday 23:35 · stale · Checked 18m ago' in text for text, _ in panel),
          'The wide panel dropped the platform time: %r' % panel)
    check(app.service_summary(person, 'Telegram', now, 70) == 'Last seen yesterday · stale',
          'The list cell did not keep its 30-cell limit')
    detail = app.status_detail('WhatsApp', item(now - 4 * minute, seen=local(2026, 12, 27, 0, 51)), now, 100)
    check(detail == 'WhatsApp 1001 · Last seen today 00:51 · Checked 4m ago', 'Panel wording: %r' % detail)
    detail = app.status_detail('Telegram', item(fresh, on=1), now, 100)
    check(detail == 'Telegram 1001 · Reported online · Checked 2m ago', 'Panel wording: %r' % detail)
    detail = app.status_detail('Telegram', dict(item(stale, seen=-1), hidden=True, checked_ts=fresh), now, 100)
    check(detail.endswith('Unavailable · Checked 2m ago'), 'Hidden panel ignores the marker time: %r' % detail)
    check('Checked' not in app.status_detail('Telegram', item(), now, 100), 'No report claims a check')
    check('(' in app.status_detail('Telegram', item(fresh, on=1), now, 120), 'Wide panel lacks the report time')
    check(app.people_count(1) == '1 person' and app.people_count(2) == '2 people', 'People count grammar')


def help_checks(args, people, person):
    """F1 and ? open help from every screen; ? and q type while searching."""
    help_text = '\n'.join(text for text, _ in app.help_lines(99))
    for needed in ('Reported online', 'Was online', 'Last seen', 'Seen recently', 'Within a week',
                   'Within a month', 'stale', 'Clock mismatch', 'Unavailable', 'No report', '—',
                   '5 minutes', 'No end observed', 'End unknown', '*', '~', 'Checked',
                   'm · u', 'Link to the same person', 'unlink', 'All → Telegram → WhatsApp'):
        check(needed in help_text, 'Help does not explain %r' % needed)
    check(len(app.help_lines(99)) + 1 <= 30, 'Help does not fit one 100x30 screen')
    for width in (26, 40, 60, 100, 216):
        check(all(app.text_cells(text) <= width - 1 for text, _ in app.help_lines(width - 1)),
              'Help crosses the edge at %d columns' % width)
    for opener in (curses.KEY_F1, '?'):
        for closer in ('\x1b', 'q', curses.KEY_F1, '?'):
            window = Window([opener, closer, 'q'], 100, 30)
            with patch.object(curses, 'curs_set'):
                app.browse_current(window, args)
            texts = [frame_text(frame) for frame in window.frames]
            check('HELP · nchat-presence' in texts[1] and 'Latest reported status' in texts[2],
                  'Help did not open with %r or close with %r' % (opener, closer))
            check('Esc Close' in texts[1] and not any('↑↓ Scroll' in text for text in texts[1:2]),
                  'Help at 100x30 is not one screen')
    # While typing, ? and q are text, and F1 still opens help.
    window = Window(['/', '?', 'q', curses.KEY_F1, '\x1b', '\n', 'q'], 80)
    with patch.object(curses, 'curs_set'), patch.object(app, 'browse_person'):
        app.browse_current(window, args)
    texts = [frame_text(frame) for frame in window.frames]
    check('?q_' in texts[3] and 'HELP' in texts[4] and '?q_' in texts[5],
          'Search does not type ? and q, or F1 loses the query')
    for opener in (curses.KEY_F1, '?'):
        window = Window([opener, 'q', 'q'], 80, 24)
        with patch.object(app, 'person_intervals', return_value=[]):
            app.browse_person(window, args, person)
        check('HELP' in frame_text(window.frames[1]) and 'Online activity' in frame_text(window.frames[2]),
              'Help does not open from history with %r' % opener)
    window = Window(['?', curses.KEY_F1, '\x1b', '\x1b'], 80, 24)
    check(app.pick_person_link(window, person, people) is None, 'Picker help broke cancelling')
    texts = [frame_text(frame) for frame in window.frames]
    check('?_' in texts[1] and 'HELP' in texts[2] and '?_' in texts[3], 'Picker ? is not text or F1 lacks help')
    show = Window(['j', 'G', 'q'], 40, 12)
    app.show_help(show)
    check('↑↓ Scroll' in frame_text(show.frames[0]) and show.frames[0] != show.frames[1],
          'Help does not scroll on a small screen')
    # Footers adapt but always keep Help and Quit/Back.
    for width in (26, 30, 40, 60, 80, 100, 140, 216):
        lines = app.footer_lines([('Enter History', 1), ('/ Find', 1), ('Tab Service', 3), ('m Link', 2),
                                  ('u Unlink', 2), ('r Refresh', 5), ('PgUp/PgDn Page', 6), ('g/G Ends', 7),
                                  ('F1 Help', 0), ('q Quit', 0)], width - 1)
        check(len(lines) <= 2 and all(app.text_cells(line) <= width - 1 for line in lines)
              and 'F1 Help' in ' '.join(lines) and 'q Quit' in ' '.join(lines), 'Footer at %d: %r' % (width, lines))
        for height in (12, 24):
            window = Window(['q'], width, height)
            with patch.object(app, 'person_intervals', return_value=[]):
                app.browse_person(window, args, person)
            text = frame_text(window.frames[0])
            check(width < 26 or height < 12 or ('F1 Help' in text and 'q/Esc Back' in text), 'History footer at %d' % width)
            window = Window(['\x1b'], width, height)
            app.pick_person_link(window, person, people)
            text = frame_text(window.frames[0])
            check('F1 Help' in text and 'Esc Back' in text, 'Picker footer at %d: %r' % (width, text))
    # Tab cycles All → Telegram → WhatsApp → All.
    window = Window(['\t', '\t', '\t', 'q'], 100)
    with patch.object(curses, 'curs_set'):
        app.browse_current(window, args)
    labels = [frame[2][0].split(' · ')[0].strip() for frame in window.frames]
    check(labels == ['ALL PEOPLE', 'WITH TELEGRAM', 'WITH WHATSAPP', 'ALL PEOPLE'], 'Tab order: %r' % labels)


def cli_checks(args):
    """CLI help, the bare-pattern shortcut and the legacy commands' format."""
    def run(*argv):
        return subprocess.run([sys.executable, str(SCRIPT), *argv, '--dir', args.dir, '--appdir', args.appdir],
                              capture_output=True, text=True, timeout=10)
    help_text = run('--help').stdout
    check(help_text.startswith('usage: nchat-presence [current] [PATTERN]'), 'Usage line is wrong')
    for needed in ('Enter history', 'm link', 'u unlink', 'F1 or ? help', 'nchat-presence current <name>',
                   "show '<name>' --since 'YYYY-MM-DD HH:MM' --no-heartbeats -n 30"):
        check(needed in help_text, '--help does not mention %r' % needed)
    bare, explicit = run('alex'), run('current', 'alex')
    check(bare.returncode == 0 and bare.stdout == explicit.stdout and 'Alex' in bare.stdout,
          'A bare pattern does not behave like current PATTERN')
    two = run('alex', 'smith')
    check(two.returncode == 2 and "current 'alex smith'" in two.stderr, 'Two bare words lack a helpful error')
    # The assistant skill parses these; their format must not change.
    shown = run('show', 'jamie', '--since', '2000-01-01 00:00', '--no-heartbeats', '-n', '30')
    check(shown.returncode == 0 and shown.stdout and all(
        re.match(r'^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d [+-]\d{4}  (hb |   ) Jamie <100> (online|offline|seen)', line)
        for line in shown.stdout.splitlines()), 'Legacy show output changed: %r' % shown.stdout)
    listed = run('list')
    check(listed.returncode == 0 and re.search(r'Telegram_fixture +Jamie <100> +\d{4}-.*samples, \d+ online, \d+ heartbeats\)',
                                               listed.stdout), 'Legacy list output changed')
    summary = run('summary', 'jamie')
    check(summary.returncode == 0 and 'Telegram_fixture / Jamie <100>' in summary.stdout
          and '  last state   : ' in summary.stdout, 'Legacy summary output changed')
    check(run('show').returncode == 1, 'show without a pattern no longer fails')


def layout_checks(args):
    """Panel under the list, proportional columns, cards before cut values."""
    now = int(app.datetime.datetime(2026, 12, 27, 12, 0).timestamp() * 1000)
    minute = 60_000

    def member(service, uid, ts, **record):
        value = dict(dict(ts=ts, u=uid, on=0, seen=-1, recent=0), **record)
        return dict(key=(service + '_layout', uid), record=value, hidden=False, identifier=uid,
                    service=service, name=uid, phone='', named=True, checked_ts=ts)

    longest = int(app.datetime.datetime(2026, 12, 25, 23, 35).timestamp() * 1000)
    people_long = [
        dict(name='Person %d with a rather long synthetic name' % index, manual=False,
             members=[member('Telegram', '10%d' % index, now - 18 * minute, seen=longest),
                      member('WhatsApp', '9000000000%d@lid' % index, now - 2 * minute, on=1)])
        for index in range(3)]
    for person in people_long:
        person['key'] = tuple(item['key'] for item in person['members'])
    check(app.status_label(people_long[0]['members'][0], now) == 'Last seen 25 Dec 23:35 · stale',
          'Layout fixture lost its 30-cell value')
    kind, sizes = app.list_layout(people_long, 215, now)
    check(kind == 'table' and sizes[0] == 60 and abs(sizes[1] - sizes[2]) <= 1
          and sum(sizes) + 8 == 215, 'Wide columns are not 60 cells of name and an equal split: %r' % (sizes,))
    kind, sizes = app.list_layout(people_long, 99, now)
    check(kind == 'table' and sizes[0] == 29 and min(sizes[1:]) >= 30, 'Columns at 100: %r' % (sizes,))
    check(app.list_layout(people_long, 79, now)[0] == 'cards', 'An 80-column table would cut 30-cell values')
    for width in range(40, 217):
        lines = app.current_lines(people_long, width - 1, now)
        for text, _, _ in lines:
            values = text.split('│')[1:] if '│' in text else ([text] if text.startswith('    ') else [])
            check(all('…' not in value for value in values), 'A status value is cut at %d: %r' % (width, text))
            check(app.text_cells(text) <= width - 1, 'A row crosses the edge at %d' % width)
        for index, (text, _) in enumerate(app.panel_lines(people_long[0], now, width - 1)):
            check(app.text_cells(text) <= width - 1 and (index == 0 or '…' not in text),
                  'Panel cut at %d: %r' % (width, text))
    # A short list keeps the panel right under it and the footer at the bottom.
    with patch.object(app, 'current_people', return_value=people_long), \
         patch.object(app.time, 'time', return_value=now / 1000):
        for width, height in ((216, 64), (100, 30), (60, 20), (40, 20)):
            window = Window(['q'], width, height)
            app.browse_current(window, args)
            frame = window.frames[0]
            rows = [y for y in frame if 4 <= y < panel_row(frame)]
            check(panel_row(frame) == max(rows) + 2, 'The panel is not directly under the list at %dx%d' % (width, height))
            check('q Quit' in frame[height - 1][0], 'The footer is not anchored at the bottom at %dx%d' % (width, height))
            check(all('…' not in frame.get(y, ('', 0))[0] for y in (0, 1, 2, height - 1, height - 2, height - 3)),
                  'List header, note or footer is clipped at %dx%d' % (width, height))
    for width in (40, 60, 100):
        for skipped in (False, True):
            def intervals(*_):
                if skipped:
                    app.warn('synthetic malformed line', 'skipped')
                return []
            window = Window(['q'], width, 20)
            with patch.object(app, 'person_intervals', side_effect=intervals):
                app.browse_person(window, args, people_long[0])
            header = [window.frames[0][y][0] for y in (0, 1, 2)]
            check(all('…' not in text for text in header[1:]) and (not skipped or 'skipped' in header[2]),
                  'History header is clipped at %d: %r' % (width, header))


def picker_checks():
    """Readable candidates with their service, likely names first, IDs only to disambiguate."""
    def person(name, uid, service='WhatsApp', named=True):
        item = dict(key=(service + 'Md_pick', uid), service=service, name=name, identifier=uid,
                    phone='', named=named, record=None, hidden=False)
        return dict(name=name, key=(item['key'],), members=[item], manual=False)
    source = person('Alex Example', '1001', 'Telegram')
    people = [person(*values) for values in (
        ('Bob Other', '900000000001@lid'), ('Harper F.', '900000000002@lid'), ('Harper F.', '900000000003@lid'),
        ('Zed Alex Example Jr', '900000000004@lid'), ('Alex E.', '900000000005@lid'),
        ('Alex Example', '900000000006@lid'), ('Al', '900000000007@lid'), ('+15550100077', '15550100077', 'WhatsApp', False))]
    window = Window(['\x1b'], 100, 30)
    app.pick_person_link(window, source, people)
    frame, parts = window.frames[0], window.part_frames[0]
    rows = [frame[y][0] for y in range(4, 4 + len(people))]
    check([row.split(' · ', 1)[1].split('  ')[0] for row in rows] ==
          ['Alex Example', 'Alex E.', 'Zed Alex Example Jr', '+15550100077', 'Al', 'Bob Other', 'Harper F.', 'Harper F.'],
          'Picker does not rank exact, prefix and substring name matches first: %r' % rows)
    check(all(row[2:].startswith('WhatsApp · ') for row in rows), 'Picker rows lack the service')
    check(rows[0].startswith('› '), 'Picker selection is not marked')
    check('Link Alex Example (Telegram)' in frame[0][0] and 'on WhatsApp' in frame[1][0], 'Picker heading is vague')
    for y in range(4, 4 + len(people)):
        segments = parts[y]
        harper = 'Harper F.' in segments[0][0]
        check(('@lid' in ''.join(text for text, _ in segments)) == harper,
              'Raw IDs are shown when not needed, or hidden when names collide: %r' % segments)
        if harper:
            check(segments[-1][1] & curses.A_DIM and '@lid' in segments[-1][0], 'Disambiguating ID is not dimmed')
    # Typed text ranks names starting with it first, and IDs still match.
    window = Window(list('har') + ['\x1b'], 100, 30)
    app.pick_person_link(window, source, people)
    check('Harper F.' in window.frames[3][4][0] and 'Harper F.' in window.frames[3][5][0], 'Typed prefix is not ranked first')
    window = Window(list('900000000005') + ['\n'], 100, 30)
    check(app.pick_person_link(window, source, people)['name'] == 'Alex E.', 'Picker cannot find a candidate by ID')
    check(app.name_rank(['Dana P.'], ['Dana Placeholder']) == 1 and app.name_rank(['Al'], ['Alex']) == 3,
          'Name ranking treats punctuation or very short names wrongly')
    for width in (26, 40, 60):
        window = Window(['\x1b'], width, 20)
        app.pick_person_link(window, source, people)
        check(all(app.text_cells(text) <= width - 1 for text, _ in window.frames[0].values()), 'Picker overflows at %d' % width)


def terminal_check(args, width, interrupt=False, linking=False, history_query='jamie'):
    child, master = pty.fork()
    if child == 0:
        os.environ['TERM'] = 'xterm-256color'
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack('HHHH', 24, width, 0, 0))
        command = [sys.executable, str(SCRIPT)]
        if width >= 94:
            command.append('current')
        os.execv(sys.executable, command + ['--dir', args.dir, '--appdir', args.appdir])
    output = bytearray()
    finished = False
    try:
        def read_for(seconds):
            deadline = time.monotonic() + seconds
            while time.monotonic() < deadline:
                if select.select([master], [], [], .02)[0]:
                    try:
                        output.extend(os.read(master, 65536))
                    except OSError:
                        break
        deadline = time.monotonic() + 2
        while b'Latest reported status' not in output and time.monotonic() < deadline:
            read_for(.05)
        check(b'Latest reported status' in output, 'Normal CLI did not open the status screen')
        help_start = len(output)
        os.write(master, b'\x1bOP')  # F1 as the terminal sends it
        deadline = time.monotonic() + 2
        while b'HELP' not in output[help_start:] and time.monotonic() < deadline:
            read_for(.03)
        check(b'HELP' in output[help_start:], 'F1 from a real terminal does not open help')
        os.write(master, b'\x1b')
        read_for(.15)
        if linking:
            preference = Path(args.appdir) / 'presence-contact-links.json'
            os.write(master, b'm')
            read_for(.1)
            os.write(master, b'\x1b')
            read_for(.15)
            check(not preference.exists(), 'Native link cancellation saved preferences')
            os.write(master, b'm\n')
            deadline = time.monotonic() + 2
            while not preference.exists() and time.monotonic() < deadline:
                read_for(.03)
            check(preference.exists() and json.loads(preference.read_text())['links'],
                  'Native Link did not reach the preference writer')
            os.write(master, b'u')
            deadline = time.monotonic() + 2
            while json.loads(preference.read_text())['links'] and time.monotonic() < deadline:
                read_for(.03)
            check(not json.loads(preference.read_text())['links'], 'Native Unlink failed')
        history_start = len(output)
        os.write(master, ('/' + history_query + '\n\n').encode())
        deadline = time.monotonic() + 2
        while b'Online activity' not in output[history_start:] and time.monotonic() < deadline:
            read_for(.03)
        history = output[history_start:]
        check(b'Online activity' in history and b'DURATION' in history and b'SERVICE' in history,
              'Native history view misses the contact, date table or service heading')
        check((b'Unknown' if history_query == 'alex' else b'No end observed') in history
              and b'Telegram' in history, 'Native history view hides missing starts/ends or full service names')
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 40, 0, 0))
        os.kill(child, signal.SIGWINCH)
        read_for(.1)
        os.write(master, b'q')
        read_for(.1)
        for keys in [b'j', b'\t', b'/jamie\n', b'\x1b', b'r', b'\x1b[6~']:
            os.write(master, keys)
            read_for(.08)
        fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack('HHHH', 12, 40, 0, 0))
        os.kill(child, signal.SIGWINCH)
        read_for(.1)
        os.write(master, b'\x03' if interrupt else b'q')
        for _ in range(60):
            read_for(.03)
            pid, status = os.waitpid(child, os.WNOHANG)
            if pid:
                finished = True
                check(os.waitstatus_to_exitcode(status) == 0, 'Native terminal UI exited with an error')
                break
        check(finished, 'Native terminal UI did not respond to q')
        check(b'Traceback' not in output, 'Native terminal UI raised an exception')
        check_no_colour(output)
    finally:
        if not finished:
            os.kill(child, signal.SIGKILL)
            os.waitpid(child, 0)
        os.close(master)


def terminal_live_check():
    with tempfile.TemporaryDirectory(prefix='nchat-live-ui-') as temporary:
        directory = Path(temporary) / 'presence'
        directory.mkdir()
        path = directory / ('history.' + 'Telegram_live'.encode().hex() + '.jsonl')
        base = int(time.time() * 1000) - 120_000
        path.write_text(json.dumps(dict(ts=base, u='100', on=0, seen=base)) + '\n')
        child, master = pty.fork()
        if child == 0:
            os.environ['TERM'] = 'xterm-256color'
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 120, 0, 0))
            os.execv(sys.executable, [sys.executable, str(SCRIPT), '--no-names', '--dir', str(directory)])
        output, finished = bytearray(), False
        try:
            def wait_for(text, start=0):
                deadline = time.monotonic() + 4
                while time.monotonic() < deadline:
                    if text in output[start:]:
                        return
                    if select.select([master], [], [], .05)[0]:
                        output.extend(os.read(master, 65536))
                check(False, 'Live terminal did not display ' + repr(text))

            wait_for(b'Latest reported status')
            checkpoint = len(output)
            with path.open('a') as stream:
                stream.write(json.dumps(dict(ts=base + 60_000, u='100', on=1, seen=-1)) + '\n')
            wait_for(b'Reported online', checkpoint)  # No key press or refresh command.
            os.write(master, b'\n')
            wait_for(b'Online activity')
            checkpoint = len(output)
            end = base + 61_000
            with path.open('a') as stream:
                stream.write(json.dumps(dict(ts=end, u='100', on=0, seen=end)) + '\n')
            wait_for(app.short_time(end, end).encode(), checkpoint)
            os.write(master, b'qq')
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                if select.select([master], [], [], .05)[0]:
                    try:
                        output.extend(os.read(master, 65536))
                    except OSError:
                        pass
                pid, status = os.waitpid(child, os.WNOHANG)
                if pid:
                    finished = True
                    check(os.waitstatus_to_exitcode(status) == 0, 'Live terminal failed to exit')
                    break
            check(finished and b'Traceback' not in output, 'Live terminal failed')
            check_no_colour(output)
        finally:
            if not finished:
                os.kill(child, signal.SIGKILL)
                os.waitpid(child, 0)
            os.close(master)


teardown_check()
with tempfile.TemporaryDirectory(prefix='nchat-current-ui-') as temporary:
    root = Path(temporary)
    directory = root / 'presence'
    directory.mkdir()
    now = int(time.time() * 1000)
    profiles = {
        'Telegram_fixture': [('100', 'Jamie'), ('101', 'Alex'), ('102', '李伟 🇸🇬'), ('103', 'Hidden')],
        'WhatsAppMd_fixture': [('123@s.whatsapp.net', 'Alex'), ('456@lid', 'Fresh'), ('789@lid', 'Recent')],
    }
    for profile, contacts in profiles.items():
        folder = root / 'history' / profile
        folder.mkdir(parents=True)
        with sqlite3.connect(folder / 'db.sqlite') as connection:
            connection.execute('CREATE TABLE contacts2 (id TEXT, name TEXT, phone TEXT)')
            connection.executemany('INSERT INTO contacts2 VALUES (?, ?, ?)', [(uid, name, '') for uid, name in contacts])
        records = []
        for index, (uid, name) in enumerate(contacts):
            record = dict(ts=now - 30_000, u=uid, on=0, seen=now - 3_600_000, recent=0)
            if name == 'Fresh': record.update(on=1, seen=-1)
            if name == 'Recent': record.update(seen=-1, recent=1)
            if name == 'Jamie': record.update(ts=now - 900_000, on=1, seen=-1)
            records.append(record)
            if name == 'Jamie': records.append(dict(record, ts=now, hb=1))
            if name == 'Hidden': records.append(dict(ts=now - 10_000, u=uid, mark='hidden'))
        (directory / ('history.' + profile.encode().hex() + '.jsonl')).write_text(
            ''.join(json.dumps(record) + '\n' for record in records))
    args = argparse.Namespace(dir=str(directory), appdir=str(root), profile=None,
                              no_names=False, pattern='', plain=True)
    contacts = app.current_contacts(args)
    people = app.current_people(args)
    by_name = {item['name']: item for item in contacts}
    check(len(contacts) == 7, 'Accounts or duplicate names were merged')
    check(app.status_label(by_name['Jamie'], now) == 'Was online · 15m ago', 'Heartbeat renewed stale online status')
    check(by_name['Jamie']['record']['ts'] == now - 900_000, 'Report age uses a heartbeat timestamp')
    check(app.status_label(by_name['Fresh'], now) == 'Reported online · just now', 'Fresh online report missing')
    boundary = dict(by_name['Fresh'], record=dict(by_name['Fresh']['record'], ts=now - 300_000))
    check(app.status_label(boundary, now).startswith('Reported online'), 'Five-minute boundary changed')
    boundary['record']['ts'] -= 1
    check(app.status_label(boundary, now).startswith('Was online'), 'Expired online report remains fresh')
    check(app.status_label(by_name['Hidden'], now) == 'Unavailable', 'Hidden record exposed old state')
    check(app.status_label(by_name['Recent'], now) == 'Seen recently', 'Coarse status became offline')
    check(app.report_age(now + 120_000, now) == 'Clock mismatch', 'Future timestamps treated as fresh')
    future = dict(by_name['Jamie'], record=dict(by_name['Jamie']['record'], ts=now + 120_000, on=0))
    check(app.status_label(future, now) == 'Clock mismatch', 'Future offline sample claims a current state')
    check(app.report_age(now - 90_000, now) == '1m ago', 'Report age is unreadable')
    vocabulary_checks()
    check(len(app.current_rows(people, 'alex', 'All')) == 2, 'Same-name people were silently joined')
    check(len(app.current_rows(people, 'alex', 'Telegram')) == 1, 'Service filter leaks rows')
    for width in (1, 12, 26, 40, 80, 120):
        for text, _, _ in app.current_lines(people, width, now):
            clipped = app.fit_screen(text, width)
            check(sum(max(0, app._libc.wcwidth(char)) for char in clipped) <= width, 'Row exceeds terminal width')
    check('\x1b' not in app.screen_text('Bad\x1b[31m'), 'Contact name can inject terminal controls')
    check('\u202e' not in app.screen_text('\u202eName'), 'Bidi control can reorder the interface')
    check(app.fit_screen('李伟 and a long name', 6).endswith('…'), 'Wide names are not clipped safely')
    check(app.screen_text('👍🏻 🇸🇬') == '👍 SG', 'Emoji can desynchronise terminal cell widths')
    with contextlib.redirect_stdout(io.StringIO()) as output:
        app.print_current(args)
    text = output.getvalue()
    check('WHATSAPP' in text and 'TELEGRAM' in text and 'Jamie' in text, 'Grouped plain view missing names')
    check('samples' not in text and 'heartbeats' not in text and '@s.whatsapp.net' not in text, 'Current rows contain historical clutter')
    check('Latest reported status' in text and 'Was online' in text and 'Reported online' in text
          and 'Unconfirmed' not in text and 'Old ·' not in text, 'Plain output keeps the old vocabulary')
    for width in (40, 80, 120):
        keys = ['j', '\t', '/', 'j', 'a', 'm', 'i', 'e', '\n', '\x1b', 'G', 'g', 'r', curses.KEY_NPAGE, 'q']
        window = Window(keys, width)
        with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
            app.browse_current(window, args)
        frames = ['\n'.join(value[0] for _, value in sorted(frame.items())) for frame in window.frames]
        check('WITH TELEGRAM' in frames[2] and 'Jamie' in frames[2] and 'Fresh' not in frames[2],
              'Tab does not move to the first service column (Telegram)')
        check(any('jamie_' in frame for frame in frames), 'Search does not update as typed')
        check(any('Auto-refresh · ' in frame for frame in frames), 'Auto-refresh indicator missing')
        check(not any('Live' in frame for frame in frames), 'The list still claims to be live')
        check(any('Alex' in frame and '123' in frame for frame in frames), 'Selected identity detail missing')
        for frame in window.frames:
            footer = frame.get(22, ('', 0))[0] + '\n' + frame[23][0]
            if 'SEARCH name/number' in frame[2][0]:
                check('Enter Apply · Esc Cancel' in footer and 'q Quit' not in footer and 'F1 Help' in footer,
                      'Typing a search still advertises q Quit: %r' % footer)
            else:
                check('q Quit' in footer and 'F1 Help' in footer, 'Quit or Help is clipped or absent: %r' % footer)
            for text, _ in frame.values():
                check(sum(max(0, app._libc.wcwidth(char)) for char in text) < width,
                      'Rendered frame crosses the terminal edge')
        check(any(attribute & curses.A_REVERSE for _, attribute in window.frames[0].values()),
              'Selection disappears without colour')
    for width, height in [(26, 10), (40, 12), (40, 13), (80, 16), (120, 40), (20, 6)]:
        window = Window(['G', 'r', 'q'], width, height)
        with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
            app.browse_current(window, args)
        check(any('q Quit' in value[0] for value in window.frames[-1].values()),
              'Small terminal cannot discover exit')
        if len(window.frames[1]) > 1:   # not the one-line small-screen message
            check(people[-1]['name'].split()[0] in panel_title(window.frames[1]), 'Last-contact navigation lost selection at %dx%d: %s' % (width, height, frame_text(window.frames[1])))
    for width in range(26, 130, 3):
        window = Window(['q'], width)
        with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
            app.browse_current(window, args)
        heading, first_row = window.frames[0][3][0], window.frames[0][4][0]
        check(('│' in heading) == ('│' in first_row), 'Column heading and row layout disagree at %d columns' % width)
    window = Window(['/', 'q', 'q', '\n', '\x1b', 'q'], 80)
    with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
        app.browse_current(window, args)
    check(any('qq_' in frame[2][0] for frame in window.frames), 'Typing q in search exits the browser')
    window = Window(['\t', '/', 'x', '\x1b', '\x1b', 'q'], 80)
    with patch.object(curses, 'curs_set'):
        app.browse_current(window, argparse.Namespace(**dict(vars(args), pattern='Alex')))
    check('Alexx_' in window.frames[3][2][0], 'Search did not preview the edited query')
    check('WITH TELEGRAM · Find Alex' in window.frames[4][2][0]
          and 'Alex' in panel_title(window.frames[4]), 'Esc did not restore the applied search')
    check('ALL PEOPLE' in window.frames[5][2][0] and 'Find Alex' not in window.frames[5][2][0],
          'A second Esc did not clear the search and service filters')
    alex_tg = next(item for item in contacts if item['key'] == ('Telegram_fixture', '101'))
    alex_wa = next(item for item in contacts if item['key'] == ('WhatsAppMd_fixture', '123@s.whatsapp.net'))
    alex_person = {'name': 'Alex',
                   'key': (alex_tg['key'], alex_wa['key']),
                   'members': [alex_tg, alex_wa], 'manual': False}
    # Online intervals: exact end, unknown end, hidden end, open run, rollback.
    t0 = now - 3_600_000
    sequence = [
        dict(ts=t0, u='x', on=1, seen=-1, recent=0),
        dict(ts=t0 + 900_000, u='x', on=0, seen=t0 + 840_000, recent=0),
        dict(ts=t0 + 1_800_000, u='x', on=1, seen=-1, recent=0),
        dict(ts=t0 + 1_900_000, u='x', on=0, seen=-1, recent=0),
        dict(ts=t0 + 2_700_000, u='x', on=1, seen=-1, recent=0),
        dict(ts=t0 + 2_800_000, u='x', mark='hidden'),
        dict(ts=t0 + 3_600_000, u='x', on=1, seen=-1, recent=0),
        dict(ts=t0 + 3_600_000, u='x', on=1, seen=-1, recent=0, hb=1),
    ]
    intervals = app.online_intervals(sequence)
    check(len(intervals) == 4, 'Interval derivation misses or invents sessions')
    check(intervals[0]['end_kind'] == 'exact' and intervals[0]['end_ts'] == t0 + 840_000,
          'Exact seen timestamp not used as the interval end')
    check(intervals[1]['end_kind'] == 'unknown' and intervals[1]['closed_at'] == t0 + 1_900_000,
          'Offline without seen does not close with unknown end')
    check(intervals[2]['end_kind'] == 'hidden', 'Hidden marker does not close the run')
    check(intervals[3]['end_kind'] == 'open', 'Trailing online run is not marked open')
    check(app.duration_text(t0, t0 + 900_000) == '~15m', 'Duration is not an estimate of the interval')
    check(app.duration_text(t0, None) == '?', 'Unknown end must not invent a duration')
    rolled = app.online_intervals([
        dict(ts=t0 + 4_000_000, u='x', on=1, seen=-1, recent=0),
        dict(ts=t0 - 10, u='x', on=1, seen=-1, recent=0),
    ])
    check(len(rolled) == 2 and rolled[0]['end_kind'] == 'unknown',
          'Backward timestamp jump must break the run')
    # A restart or missed transition can leave an exact last-seen report
    # with no observed online start. It still belongs in the activity view.
    reports = app.online_intervals([
        dict(ts=t0, u='x', on=0, seen=t0 - 600_000),
        dict(ts=t0 + 1000, u='x', on=0, seen=t0 - 600_000),
        dict(ts=t0 + 2000, u='x', on=1, seen=-1),
        dict(ts=t0 + 4000, u='x', on=0, seen=t0 + 3500),
        dict(ts=t0 + 5000, u='x', on=0, seen=t0 + 3000),
        dict(ts=t0 + 6000, u='x', on=0, seen=t0 + 3500),
        dict(ts=t0 + 10_000, u='x', on=0, seen=t0 + 9000),
        dict(ts=t0 + 11_000, u='x', on=0, seen=t0 + 9000, hb=1),
        dict(ts=t0 + 12_000, u='x', on=0, seen=t0 + 11_000, hb=1),
        dict(ts=t0 + 13_000, u='x', on=0, seen=1),
        dict(ts=t0 + 14_000, u='x', on=0, seen=2),
        dict(ts=t0 + 15_000, u='x', on=0, seen=t0 + 99_000),
    ])
    points = [item for item in reports if item['end_kind'] == 'last_seen']
    check(len(reports) == 3 and len(points) == 2, 'Repeated or covered last-seen values became extra sessions')
    check([item['end_ts'] for item in points] == [t0 - 600_000, t0 + 9000],
          'A later last-seen report was lost, or a coarse/future/heartbeat value became activity')
    check(all(item['start_ts'] is None and item['last_online_ts'] is None for item in points),
          'A last-seen report invented an online start')
    check(app.duration_text(None, t0) == '?', 'Missing starts produce an invented duration')
    for width in (25, 39, 65, 66, 79, 119):
        lines = app.interval_lines(dict(points[-1], service='WhatsApp'), width, now)
        text = '\n'.join(lines)
        check(lines[0].startswith('* ') and 'Unknown' in text and 'WhatsApp' in text,
              'Last-seen row lacks its marker, unknown start/duration or service')
        check(app.short_time(t0 + 9000, now) in text and '~' not in text,
              'Last-seen row omits the reported time or fabricates an estimated duration')
        check(all(sum(max(0, app._libc.wcwidth(char)) for char in line) <= width for line in lines),
              'Last-seen row crosses the terminal edge')
    hidden_gap = app.online_intervals([
        dict(ts=t0, u='x', on=1, seen=-1),
        dict(ts=t0 + 100_000, u='x', mark='hidden'),
        dict(ts=t0 + 101_000, u='x', on=0, seen=t0 + 90_000),
    ])
    check(len(hidden_gap) == 2 and hidden_gap[-1]['end_kind'] == 'last_seen',
          'An unobserved hidden gap incorrectly swallowed a later last-seen report')
    # Merged activity is ordered by the actual period start or last-seen time.
    alex_intervals = app.person_intervals(alex_person, args)
    check(alex_intervals == sorted(alex_intervals, key=lambda item: item['start_ts'] or item['end_ts'], reverse=True),
          'Merged intervals are not newest first')
    check('Alex' in app.history_header(alex_person, now, 80)
          and 'Online activity' in app.history_header(alex_person, now, 80),
          'History header misses the contact or its purpose')
    for width in (25, 39, 59, 65, 66, 79, 119):
        lines = app.interval_lines(dict(start_ts=t0, end_ts=t0 + 900_000,
                                       end_kind='exact', service='WhatsApp'), width, now)
        check(all(sum(max(0, app._libc.wcwidth(char)) for char in line) <= width for line in lines),
              'History crosses the terminal width')
        text = '\n'.join(lines)
        check('~15m' in text and 'WhatsApp' in text and ('→' in text or '│' in text),
              'History lost its service, range or duration')
        check(len(lines) == (1 if width >= 66 else 3), 'History layout switches at the wrong width')
    midnight = int(app.datetime.datetime(2026, 11, 10).timestamp() * 1000)
    crossing = dict(start_ts=midnight - 3000, end_ts=midnight + 6000,
                    end_kind='exact', service='Telegram')
    wide = app.interval_lines(crossing, 79, midnight)
    check(all(value in wide[0] for value in ('09 Nov 2026', '23:59:57', '10 Nov 00:00:06', '~9s', 'Telegram')),
          'Dates, seconds or midnight crossing are ambiguous')
    check('+1' not in wide[0] and '+2' not in wide[0], 'Relative day offsets remain in history')
    narrow = app.interval_lines(crossing, 25, midnight)
    check('00:00:06' in narrow[1] and 'ends 10 Nov' in narrow[2], 'Narrow midnight crossing loses the end date')
    missing = app.interval_lines(dict(crossing, end_ts=None, end_kind='open'), 79, midnight)
    check('No end observed' in missing[0] and 'Unknown' in missing[0] and 'open?' not in missing[0],
          'Open interval implies a live online claim or an estimated duration')
    for kind in ('unknown', 'hidden'):
        lost = app.interval_lines(dict(crossing, end_ts=None, end_kind=kind), 79, midnight)
        check('End unknown' in lost[0] and 'No end observed' not in lost[0], 'A lost interval end looks open')
        lost = app.interval_lines(dict(crossing, end_ts=None, end_kind=kind), 30, midnight)
        check('→ End unknown' in lost[1], 'Narrow history hides a lost interval end')
    point_person = dict(alex_person, name='Last-seen fixture')
    window = Window(['q'], 80, 24)
    with patch.object(app, 'person_intervals', return_value=[dict(points[-1], service='WhatsApp')]):
        app.browse_person(window, args, point_person)
    frame = '\n'.join(value[0] for _, value in sorted(window.frames[0].items()))
    check('last-seen reports' in frame and 'Unknown' in frame and '* = last-seen report' in frame,
          'Activity screen does not explain its new last-seen rows')
    window = Window(['j', 'G', 'r', 'q'], 80, 24)
    synthetic = [
        dict(start_ts=t0, end_ts=t0 + 900_000, end_kind='exact', service='WhatsApp'),
        dict(start_ts=t0 - 7_200_000, end_ts=None, end_kind='open', service='Telegram'),
    ]
    with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False), \
         patch.object(app, 'person_intervals', return_value=synthetic):
        app.browse_person(window, args, alex_person)
    frames = ['\n'.join(value[0] for _, value in sorted(frame.items())) for frame in window.frames]
    check('Online periods' in frames[0], 'Person table missing its heading')
    check(any('DATE' in frame and 'START' in frame and 'DURATION' in frame and 'SERVICE' in frame
              for frame in frames), 'Wide table lacks meaningful column headings')
    check(any('~15m' in frame and 'No end observed' in frame and 'WhatsApp' in frame for frame in frames),
          'History rows hide known durations or unknown ends')
    check('~ = estimated duration' in frames[-1] and 'q/Esc Back' in frames[-1]
          and 'of 2 entries' in frames[-1], 'History lacks interpretation, position or exit controls')
    for width, height in ((26, 12), (40, 24), (66, 24), (67, 24), (120, 30), (20, 8)):
        window = Window(['G', 'r', 'q'], width, height)
        many = [dict(crossing, start_ts=crossing['start_ts'] - index * 3600_000) for index in range(30)]
        with patch.object(app, 'person_intervals', return_value=many):
            app.browse_person(window, args, alex_person)
        for frame in window.frames:
            check(all(sum(max(0, app._libc.wcwidth(char)) for char in text) < width
                      for text, _ in frame.values()), 'History overflows after resize or paging')
        if width >= 26 and height >= 12:
            check('of 30 entries' in window.frames[1][height - 4][0], 'History position is missing')
            check(window.frames[1][height - 4][0] == window.frames[2][height - 4][0],
                  'Reload jumps away from the viewed history')
            check('q/Esc Back' in window.frames[-1][height - 1][0], 'History exit control is clipped')
        else:
            check('q Back' in window.frames[-1][0][0], 'Tiny history view cannot be exited')
    window = Window(['\n', 'q', 'q'], 80, 24)
    with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
        app.browse_current(window, args)
    frames = ['\n'.join(value[0] for _, value in sorted(frame.items())) for frame in window.frames]
    check(any('Online periods' in frame for frame in frames), 'Enter does not open the online table')
    check('Latest reported status' in frames[-1], 'Back from the table does not restore the list')
    check('Auto-refresh · updated' in frames[1], 'History does not say it refreshes automatically')
    # No colour at all, NO_COLOR or not: the screens never touch colour
    # state (the real-terminal checks also scan the output for colour SGR).
    for environment in ({'NO_COLOR': '1'}, {}):
        colour_calls = {name: patch.object(curses, name, side_effect=AssertionError(name + ' called'))
                        for name in ('start_color', 'use_default_colors', 'init_pair', 'color_pair')}
        with patch.dict(os.environ, environment), patch.object(curses, 'curs_set'), \
             contextlib.ExitStack() as stack:
            for patcher in colour_calls.values():
                stack.enter_context(patcher)
            app.browse_current(Window(['\n', 'q', 'q'], 80), args)
            app.pick_person_link(Window(['\x1b'], 80), alex_person, people)
    window = Window(['j', 'r', 'q'], 80)
    with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
        app.browse_current(window, args)
    check(panel_title(window.frames[1]) == panel_title(window.frames[2]) != '', 'Refresh moved the selected contact')
    window = Window(['r', 'q'], 80)
    loads = iter([contacts, OSError('synthetic refresh failure')])
    def fail_refresh(_):
        value = next(loads)
        if isinstance(value, Exception): raise value
        return value
    with patch.object(app, 'current_contacts', side_effect=fail_refresh), patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
        app.browse_current(window, args)
    check('retry' in note_line(window.frames[1]), 'Refresh failure has no recovery action')
    check('Alex' in panel_title(window.frames[1]), 'Refresh failure destroyed the last good view')
    # A dead terminal fails input instantly; a timeout takes the full second.
    for screen in ('list', 'history', 'picker'):
        window = Window([curses.error('hung up')] * 40, 80)
        try:
            with patch.object(curses, 'curs_set'):
                if screen == 'list':
                    app.browse_current(window, args)
                elif screen == 'history':
                    app.browse_person(window, args, alex_person)
                else:
                    app.pick_person_link(window, alex_person, people)
            check(False, 'Instant input failures did not end the %s screen' % screen)
        except app.TerminalLost:
            pass
        check(len(window.frames) < 40, 'The %s screen redrew after its terminal was lost' % screen)
    window = Window([curses.error('timeout')] * 40 + ['q'], 80)
    with patch.object(curses, 'curs_set'), patch.object(app.time, 'monotonic', side_effect=iter(range(0, 100000, 1))):
        app.browse_current(window, args)  # Slow timeouts are normal idle ticks.
    # While the terminal is too small, only resize, Back and quit work.
    window = Window(['\n', 'j', '/', 'x', curses.KEY_RESIZE, 'q'], 80, 8)
    with patch.object(curses, 'curs_set'), patch.object(app, 'browse_person') as history:
        app.browse_current(window, args)
    check(not history.called, 'Enter opened history behind the Enlarge terminal screen')
    check(all('Enlarge terminal' in frame[0][0] and len(frame) == 1 for frame in window.frames),
          'Keys changed the screen while it was too small')
    window = Window(['j', 'G', 'r', 'R', '\n', 'q'], 80, 8)
    with patch.object(app, 'person_intervals', return_value=[]) as reload:
        app.browse_person(window, args, alex_person)
    check(reload.call_count == 1, 'Refresh worked behind the Enlarge terminal screen')
    check(all(frame[0][0].startswith('q Back') and len(frame) == 1 for frame in window.frames),
          'History keys changed the screen while it was too small')
    window = Window(['a', '\n', 'x', '\x1b'], 80, 6)
    check(app.pick_person_link(window, alex_person, people) is None, 'Enter linked behind the Enlarge terminal screen')
    check(all('Enlarge terminal' in frame[0][0] for frame in window.frames), 'Small picker is not explained')
    # A permanently malformed line gives a stable note and no reparse loop.
    with tempfile.TemporaryDirectory(prefix='nchat-skipped-') as skipped_root:
        skipped_dir = Path(skipped_root) / 'presence'
        skipped_dir.mkdir()
        (skipped_dir / ('history.' + 'Telegram_skip'.encode().hex() + '.jsonl')).write_bytes(
            (json.dumps(dict(ts=now - 30_000, u='100', on=0, seen=now - 60_000)) + '\n'
             + '{"ts": "not a number", "u": "100"}\n').encode() + b'\xff\xfe\n')
        skipped_args = argparse.Namespace(**dict(vars(args), dir=str(skipped_dir), appdir=skipped_root))
        clock = Clock()
        window = Window([clock.after(1.5, curses.KEY_RESIZE)] * 4 + ['q'], 80)
        real_people = app.current_people
        with patch.object(app, 'current_people', side_effect=real_people) as reloads, \
             patch.object(app.time, 'monotonic', clock), patch.object(curses, 'curs_set'):
            app.browse_current(window, skipped_args)
        notes = [note_line(frame) for frame in window.frames]
        check(reloads.call_count == 1, 'A malformed line makes the viewer reparse every second')
        check(all('Some records were skipped' in note and 'retry' not in note for note in notes),
              'A malformed line does not give a stable skipped-records note: %r' % notes[-1])
        window = Window(['q'], 80)
        with patch.object(app.time, 'monotonic', Clock()):
            app.browse_person(window, skipped_args, app.current_people(skipped_args)[0])
        check('Some records were skipped' in window.frames[0][2][0] and 'retry' not in window.frames[0][2][0],
              'History does not report skipped records stably')
    # Action notes stay readable through error refreshes, then clear.
    clock = Clock()
    window = Window(['u', clock.after(1, curses.KEY_RESIZE), clock.after(1, 'k'),
                     clock.after(2, curses.KEY_RESIZE), clock.after(0.5, 'k'),
                     'u', clock.after(9, curses.KEY_RESIZE), 'q'], 80)
    with patch.object(app, 'current_people', return_value=people), \
         patch.object(app, 'presence_revision', side_effect=[('first',)] + [OSError('synthetic read failure')] * 50), \
         patch.object(app.time, 'monotonic', clock), patch.object(curses, 'curs_set'):
        app.browse_current(window, args)
    notes = [note_line(frame) for frame in window.frames]
    action = 'no manual links'
    check('retry' in notes[-1], 'Read failure is not reported')
    check(all(action in note for note in notes[1:5]),
          'An action note vanished within its minimum lifetime during error refreshes: %r' % notes[1:5])
    check(action not in notes[5] and 'retry' in notes[5], 'A stale action note stayed after a later key')
    check(action in notes[6] and action not in notes[7], 'An action note never expires by itself')
    help_checks(args, people, alex_person)
    layout_checks(args)
    picker_checks()
    # Idle ticks inspect metadata but do not reparse unchanged history.
    window = Window([curses.KEY_RESIZE, curses.KEY_RESIZE, 'q'], 120)
    with patch.object(app, 'current_people', return_value=people) as reloads, \
         patch.object(app, 'presence_revision', return_value=('unchanged',)), \
         patch.object(app.time, 'monotonic', side_effect=iter(range(1000))), \
         patch.object(curses, 'curs_set'):
        app.browse_current(window, args)
    check(reloads.call_count == 1, 'Idle refresh repeatedly reparses unchanged files')
    window = Window([curses.KEY_RESIZE, curses.KEY_RESIZE, 'q'], 120)
    with patch.object(app, 'current_people', return_value=people) as reloads, \
         patch.object(app, 'presence_revision', side_effect=[('same',), OSError('temporary read failure'), ('same',)]), \
         patch.object(app.time, 'monotonic', side_effect=iter(range(1000))), \
         patch.object(curses, 'curs_set'):
        app.browse_current(window, args)
    check(reloads.call_count == 2 and note_line(window.frames[2]) == ' ' + app.IDLE_NOTE,
          'Automatic retry needs another file change to recover after a temporary read failure')
    inserted = dict(people[0], key=(('Telegram_new', '9000'),), name='A new person')
    window = Window(['j', 'q'], 120)
    with patch.object(app, 'current_people', side_effect=[people, [inserted] + people]), \
         patch.object(app, 'presence_revision', side_effect=[('old',), ('new',)]), \
         patch.object(app.time, 'monotonic', side_effect=iter(range(1000))), \
         patch.object(curses, 'curs_set'):
        app.browse_current(window, args)
    check(people[1]['name'] in panel_title(window.frames[1]), 'Automatic updates change the selected person')
    window = Window(['j', 'q'], 120)
    many = [dict(crossing, start_ts=crossing['start_ts'] - index * 3600_000) for index in range(30)]
    inserted = dict(crossing, start_ts=crossing['start_ts'] + 3600_000)
    with patch.object(app, 'person_intervals', side_effect=[many, [inserted] + many]), \
         patch.object(app, 'presence_revision', side_effect=[('old',), ('new',)]), \
         patch.object(app.time, 'monotonic', side_effect=iter(range(1000))):
        app.browse_person(window, args, alex_person)
    check('3–17 of 31' in window.frames[1][20][0], 'New history rows move the viewed period')
    revision = app.presence_revision(args)
    preference = root / 'presence-contact-links.json'
    preference.write_text('{"version":1,"links":[]}')
    check(app.presence_revision(args) != revision, 'Link replacement is invisible to automatic refresh')
    preference.unlink()
    database = root / 'history' / 'Telegram_fixture' / 'db.sqlite'
    wal = Path(str(database) + '-wal')
    wal.write_bytes(b'synthetic WAL metadata change')
    check(app.presence_revision(args) != revision, 'Contact WAL changes are invisible to automatic refresh')
    wal.unlink()

    empty_args = argparse.Namespace(**dict(vars(args), dir=str(root / 'missing')))
    with contextlib.redirect_stdout(io.StringIO()) as output:
        app.print_current(empty_args)
    check('No status reports available yet' in output.getvalue(), 'First-use empty state is missing')
    no_match = argparse.Namespace(**dict(vars(args), pattern='absent-name'))
    with contextlib.redirect_stdout(io.StringIO()) as output:
        app.print_current(no_match)
    check('No contacts match' in output.getvalue(), 'Empty search feedback is missing')
    result = subprocess.run([sys.executable, str(SCRIPT), '--dir', args.dir, '--appdir', args.appdir],
                            capture_output=True, text=True, timeout=3)
    check(result.returncode == 0 and 'TELEGRAM' in result.stdout and '\x1b' not in result.stdout,
          'Piped default output needs a terminal or includes ANSI controls')
    cli_checks(args)
    # A larger cache still keeps only one state per contact while ignoring re-affirmations.
    path = directory / ('history.' + 'Telegram_fixture'.encode().hex() + '.jsonl')
    with path.open('a') as stream:
        stream.write((json.dumps(dict(ts=now, u='100', on=1, seen=-1, hb=1)) + '\n') * 10000)
    started = time.monotonic()
    check(len(app.current_people(args)) == 7, 'Latest-state memory grows with historical sample count')
    elapsed = time.monotonic() - started
    check(elapsed < 2, 'Small local-cache refresh exceeded 2 seconds')
    before = {str(path): hashlib.sha256(path.read_bytes()).digest() for path in root.rglob('*') if path.is_file()}
    terminal_check(args, 80)
    terminal_check(args, 120)
    terminal_check(args, 80, history_query='alex')
    terminal_check(args, 80, interrupt=True)
    after = {str(path): hashlib.sha256(path.read_bytes()).digest() for path in root.rglob('*') if path.is_file()}
    check(before == after, 'Current-status browsing modified source data')

    # Cross-service people retain each platform's latest state independently.
    telegram = dict(by_name['Jamie'], phone='447700900123')
    whatsapp = dict(by_name['Fresh'], phone='447700900123')
    with patch.object(app, 'current_contacts', return_value=[telegram, whatsapp]):
        combined = app.current_people(args)
    check(len(combined) == 1 and len(combined[0]['members']) == 2, 'A matching phone did not produce one person')
    check(app.service_contact(combined[0], 'Telegram')['record']['on'] == 1,
          'Telegram observation was overwritten by WhatsApp')
    check('Was online' in app.service_summary(combined[0], 'Telegram', now, 40)
          and 'Reported online' in app.service_summary(combined[0], 'WhatsApp', now, 40),
          'Service columns conflate stale and fresh online reports')
    # One row with two service columns once both values fit whole; cards before that.
    for width, rows in ((44, 3), (64, 3), (79, 1), (120, 1), (215, 1)):
        paired = app.current_lines(combined, width, now)
        check(len(paired) == rows and all('…' not in text for text, _, _ in paired),
              'Wrong layout or cut values at %d columns: %r' % (width, paired))
        check(rows == 3 or paired[0][0].count('│') == 2, 'Wide view is not one row with two service columns')
    check('—' in app.service_summary(people[0], 'WhatsApp', now, 30), 'Missing service is shown as offline')
    for value in ['+44••••123', '+44∙∙123', '12345678@lid', '1234', '++447700900123']:
        check(not app.contact_phone(value), 'Masked or opaque identifier became a matching phone')
    check(app.contact_phone('+44 (7700) 900-123') == '447700900123', 'Phone punctuation prevents matching')
    check(app.contact_phone('00447700900123') == '447700900123', 'International prefix prevents matching')
    same_names = [dict(telegram, phone='', name='Alex Smith'), dict(whatsapp, phone='', name='Alex Smith')]
    link_args = argparse.Namespace(**dict(vars(args), appdir=str(root / 'link-preferences')))
    with patch.object(app, 'current_contacts', return_value=same_names):
        check(len(app.current_people(link_args)) == 2, 'An identical name silently merged two identities')
        window = Window(['m', '\x1b', 'q'], 80)
        with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
            app.browse_current(window, link_args)
        link_path = Path(link_args.appdir) / 'presence-contact-links.json'
        check(not link_path.exists(), 'Cancelling the link picker saved a link')
        window = Window(['m', '\n', 'q'], 80)
        with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
            app.browse_current(window, link_args)
        linked = app.current_people(link_args)
        check(len(linked) == 1 and linked[0]['manual'], 'Confirmed picker selection was not saved')
        check(link_path.stat().st_mode & 0o777 == 0o600, 'Manual identity preferences are not private')
        check(any('Contacts linked locally' in note_line(frame) for frame in window.frames), 'Link completion feedback missing')
        with contextlib.redirect_stdout(io.StringIO()) as output:
            app.print_current(link_args)
        check(output.getvalue().count('Alex Smith') == 1, 'Plain output repeats a confirmed person')
        already_linked = app.current_people(link_args)
        new_contact = dict(telegram, key=('Telegram_fixture', 'new-person'), name='Different person', phone='')
        source = dict(already_linked[0], name='Different person', members=[new_contact], key=(new_contact['key'],))
        window = Window(['\x1b'], 80)
        chosen = app.pick_person_link(window, source, already_linked)
        check(chosen is None and 'No unpaired match' in window.frames[0][4][0],
              'Picker offers an already paired person and hides the conflicting service')
        before_conflict = link_path.read_bytes()
        for pair in ((new_contact['key'], whatsapp['key']), (whatsapp['key'], new_contact['key'])):
            try:
                app.save_contact_link(link_args, pair=pair)
                check(False, 'A second same-account identity was silently linked to the same counterpart')
            except ValueError:
                pass
        check(link_path.read_bytes() == before_conflict, 'Rejected duplicate matching changed preferences')
        previous = link_path.read_bytes()
        try:
            app.save_contact_link(link_args, pair=(('Telegram_fixture', '\x00bad'), whatsapp['key']))
            check(False, 'Malformed identity was saved')
        except ValueError:
            pass
        check(link_path.read_bytes() == previous, 'Invalid identity changed saved links')
        with patch.object(app.os, 'replace', side_effect=OSError('synthetic write failure')):
            try:
                app.save_contact_link(link_args, remove=linked[0]['key'])
                check(False, 'Failed preference write returned success')
            except OSError:
                pass
        check(link_path.read_bytes() == previous, 'Failed link save lost existing preferences')
        check(not list(Path(link_args.appdir).glob('.presence-contact-links-*')), 'Failed save left temporary copies')
        window = Window(['u', 'q'], 80)
        with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
            app.browse_current(window, link_args)
        check(len(app.current_people(link_args)) == 2 and app.read_contact_links(link_args) == [],
              'Unlink did not restore separate rows')
    pair_one = (telegram['key'], whatsapp['key'])
    pair_two = (('Telegram_fixture', 'another'), ('WhatsAppMd_fixture', 'second@lid'))
    code = ('import runpy,sys,types,json; '
            'm=runpy.run_path(sys.argv[1]); '
            'm["save_contact_link"](types.SimpleNamespace(appdir=sys.argv[2]), '
            'pair=tuple(tuple(x) for x in json.loads(sys.argv[3])))')
    writers = [subprocess.Popen([sys.executable, '-c', code, str(SCRIPT), link_args.appdir, json.dumps(pair)])
               for pair in (pair_one, pair_two)]
    check(all(writer.wait(timeout=5) == 0 for writer in writers), 'Concurrent preference writer failed')
    check(len(app.read_contact_links(link_args)) == 2, 'Concurrent writers lost a link')
    broken = argparse.Namespace(**dict(vars(link_args), appdir=str(root / 'bad-links')))
    Path(broken.appdir).mkdir(mode=0o700)
    damaged = Path(broken.appdir) / 'presence-contact-links.json'
    damaged.write_text('invalid-json')
    damaged.chmod(0o600)
    with patch.object(app, 'current_contacts', return_value=[telegram, whatsapp]), contextlib.redirect_stderr(io.StringIO()):
        check(len(app.current_people(broken)) == 1, 'Broken manual links prevent automatic matching')
    try:
        app.save_contact_link(broken, pair=pair_one)
        check(False, 'Malformed preferences were silently overwritten')
    except ValueError:
        pass
    check(damaged.read_text() == 'invalid-json', 'Malformed preference recovery destroyed the file')
    phone_root = root / 'phone-cache'
    phone_presence = phone_root / 'presence'
    phone_presence.mkdir(parents=True)
    fixtures = [
        ('Telegram_phone', '313030', 'Alex Doe', '+44 (7700) 900-123', 0),
        ('WhatsAppMd_phone', '987654321@lid', 'A.D.', '447700900123', 0),
        ('WhatsAppMd_second', '447700900123@s.whatsapp.net', '', '', 1),
    ]
    for profile, uid, name, phone, online in fixtures:
        folder = phone_root / 'history' / profile
        folder.mkdir(parents=True)
        with sqlite3.connect(folder / 'db.sqlite') as connection:
            connection.execute('CREATE TABLE contacts2 (id TEXT, name TEXT, phone TEXT)')
            connection.execute('INSERT INTO contacts2 VALUES (?, ?, ?)', (uid, name, phone))
        record = dict(ts=now - (1000 if online else 30_000), u=uid, on=online, seen=now - 60_000)
        (phone_presence / ('history.' + profile.encode().hex() + '.jsonl')).write_text(json.dumps(record) + '\n')
    phone_args = argparse.Namespace(**dict(vars(args), appdir=str(phone_root), dir=str(phone_presence)))
    phone_people = app.current_people(phone_args)
    check(len(phone_people) == 1 and len(phone_people[0]['members']) == 3,
          'Real cache phone lookup did not join Telegram, WhatsApp LID and phone identities')
    check(phone_people[0]['name'] == 'Alex Doe', 'A numeric fallback replaced a known full name')
    check(app.service_contact(phone_people[0], 'WhatsApp')['record']['on'] == 1,
          'Multiple account records discarded the newest service report')
    check(len(app.current_rows(phone_people, 'a.d.', 'All')) == 1, 'Search lost an alias on the second service')
    check(len(app.current_rows(phone_people, '+44 (7700) 900-123', 'All')) == 1,
          'Formatted phone search does not match cached phone metadata')
    window = Window(['\x06', 'j', 'a', 'm', 'i', 'e', curses.KEY_DOWN, 'q'], 80)
    with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
        app.browse_current(window, args)
    check(any('SEARCH name/number' in frame[2][0] for frame in window.frames), 'Ctrl+F does not focus labelled search')
    check(any('jamie_' in frame[2][0] for frame in window.frames), 'Ctrl+F search does not update')
    # A saved counterpart can exist in the address book without a presence sample.
    cached = phone_root / 'history' / 'WhatsAppMd_phone' / 'db.sqlite'
    with sqlite3.connect(cached) as connection:
        connection.execute('ALTER TABLE contacts2 ADD COLUMN isSelf INTEGER DEFAULT 0')
        connection.executemany('INSERT INTO contacts2 VALUES (?, ?, ?, ?)', [
            ('555555555@lid', 'Quinn Search', '+44 7700 900124', 0),
            ('777777777@lid', 'Myself', '+44 7700 900125', 1),
            ('123456789@g.us', 'Group title', '', 0),
        ])
    all_cached = app.current_people(phone_args, include_cached=True)
    check(any(person['name'] == 'Quinn Search' for person in all_cached), 'Picker omits an unsampled cached contact')
    check(not any(person['name'] in ('Myself', 'Group title') for person in all_cached), 'Picker includes self or group contacts')
    source = dict(phone_people[0], members=[app.service_contact(phone_people[0], 'Telegram')])
    for query in ('quinn', '+44 (7700) 900124'):
        window = Window(list(query) + ['\n'], 80)
        chosen = app.pick_person_link(window, source, all_cached)
        check(chosen and chosen['name'] == 'Quinn Search', 'Typing a name/number needs extra focus or a second Enter')
    window = Window(['q', '\x1b'], 80)
    check(app.pick_person_link(window, source, all_cached) is None, 'Escape cannot cancel typed picker search')
    check(any('q_' in frame[2][0] for frame in window.frames), 'Typing q in the picker cancels instead of searching')
    target = next(person for person in all_cached if person['name'] == 'Quinn Search')
    app.save_contact_link(phone_args, pair=(by_name['Jamie']['key'], target['members'][0]['key']))
    with patch.object(app, 'current_contacts', return_value=[by_name['Jamie']]):
        hydrated = app.current_people(phone_args)
    counterpart = app.service_contact(hydrated[0], 'WhatsApp')
    check(counterpart and counterpart['record'] is None and app.status_label(counterpart, now) == 'No report',
          'Linked unsampled contact is missing or claims an observation')
    with contextlib.redirect_stdout(io.StringIO()) as output:
        app.print_current(phone_args)
    check(output.getvalue().count('Alex Doe') == 1, 'Normal plain entry repeats a matched person')
    with patch.object(app, 'current_contacts', return_value=[
        dict(contacts[0], key=('Telegram_pages', str(index)), identifier=str(index),
             name='Person%02d' % index, phone='') for index in range(30)]):
        # 24 rows: 13 table rows fit above the panel; cards fit 4 people.
        for width, expected in [(80, 'Person13'), (40, 'Person04')]:
            window = Window([curses.KEY_NPAGE, 'q'], width)
            with patch.object(curses, 'curs_set'), patch.object(curses, 'has_colors', return_value=False):
                app.browse_current(window, args)
            check(expected in panel_title(window.frames[1]), 'Paging uses physical lines instead of people')
            rows = [y for y, (text, _) in window.frames[1].items() if 4 <= y < panel_row(window.frames[1])]
            check(panel_row(window.frames[1]) == max(rows) + 2 and not window.frames[1].get(max(rows) + 1, ('', 0))[0].strip(),
                  'A full list does not leave room for the panel after one blank line')
    terminal_check(args, 80, linking=True)

def hang_up_check(guard_only=False):
    """Closing the terminal ends the viewer even when SIGHUP is ignored."""
    with tempfile.TemporaryDirectory(prefix='nchat-hangup-') as temporary:
        directory = Path(temporary) / 'presence'
        directory.mkdir()
        path = directory / ('history.' + 'Telegram_hup'.encode().hex() + '.jsonl')
        path.write_text(json.dumps(dict(ts=int(time.time() * 1000), u='100', on=1, seen=-1)) + '\n')
        command = [sys.executable, str(SCRIPT), '--no-names', '--dir', str(directory)]
        if guard_only:  # Disable the SIGHUP handler to exercise the input guard alone.
            command = [sys.executable, '-c',
                       'import runpy,sys,signal; signal.signal = lambda *a: None; '
                       'sys.argv = sys.argv[1:]; runpy.run_path(sys.argv[0], run_name="__main__")'] + command[1:]
        child, master = pty.fork()
        if child == 0:
            os.environ['TERM'] = 'xterm-256color'
            signal.signal(signal.SIGHUP, signal.SIG_IGN)  # As a detached Screen session can.
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 100, 0, 0))
            os.execv(sys.executable, command)
        output = bytearray()
        deadline = time.monotonic() + 4
        while b'Latest' not in output and time.monotonic() < deadline:
            if select.select([master], [], [], .05)[0]:
                output.extend(os.read(master, 65536))
        check(b'Latest' in output, 'Hang-up fixture did not open the viewer')
        os.close(master)
        started = time.monotonic()
        status = None
        while time.monotonic() - started < 4:
            pid, status = os.waitpid(child, os.WNOHANG)
            if pid:
                break
            time.sleep(.05)
        else:
            os.kill(child, signal.SIGKILL)
            os.waitpid(child, 0)
            check(False, 'Viewer kept running after its terminal hung up' + (' (input guard)' if guard_only else ''))
        check(os.waitstatus_to_exitcode(status) == 0, 'Viewer did not exit cleanly after hang-up: %r' % status)
        return time.monotonic() - started


terminal_live_check()
hang_up_times = [hang_up_check(), hang_up_check(guard_only=True)]
print('PASS: status and open history reload new records while idle in a real terminal')
print('PASS: paired service columns, phone matching, manual link/cancel/unlink, private atomic/concurrent preferences, freshness, names, navigation, resize and legacy current-view checks; synthetic data only')
print('PASS: viewer exits after terminal hang-up with SIGHUP ignored (handler %.2fs, input guard %.2fs)' % tuple(hang_up_times))
print('Synthetic 10,000-record refresh: %.3fs; source files unchanged' % elapsed)
