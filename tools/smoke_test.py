"""Smoke test for Explorer Plus. Usage: python -I tools/smoke_test.py <exe> <workdir>

Builds a scratch folder under <workdir>, drives the app through window messages and
checks results on disk / in the UI. Screenshots land in <workdir>/shots, with the results
(results.json: tools/smoke_ci.py, which runs this on GitHub, reads them). Exit code 1 when a
check failed that blocks a release; the ones that only warn (check's `needs`) don't count.
"""
import json, os, sys, time, shutil, struct, subprocess, atexit, threading, ctypes, ctypes.wintypes as W
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import winauto
from winauto import App, menu_items, u, children, cls, text, clipboard_text, send, WM_KEYDOWN, WM_SETTEXT

# command IDs from the app's own resource.h (a renumbered command can't quietly become
# another one here)
R = winauto.RES
sys.stdout.reconfigure(errors='backslashreplace')      # (a name the console can't show doesn't end the run)
GB_NONE, GB_TYPE = 1, 4                     # appstate.h: enum GroupBy
IDM = dict(NEWFOLDER=R['IDM_FILE_NEWFOLDER'], NEWTAB=R['IDM_FILE_NEWTAB'], CLOSETAB=R['IDM_FILE_CLOSETAB'],
           COPY=R['IDM_EDIT_COPY'], PASTE=R['IDM_EDIT_PASTE'], SELALL=R['IDM_EDIT_SELALL'],
           SELNONE=R['IDM_EDIT_SELNONE'], DELETE=R['IDM_EDIT_DELETE'], RENAME=R['IDM_EDIT_RENAME'],
           DETAILS=R['IDM_VIEW_DETAILS'], TILES=R['IDM_VIEW_TILES'], LARGE=R['IDM_VIEW_LARGE'],
           MEDIUM=R['IDM_VIEW_MEDIUM'], LIST=R['IDM_VIEW_LIST'], HIDDEN=R['IDM_VIEW_HIDDEN'],
           BACK=R['IDM_NAV_BACK'], FWD=R['IDM_NAV_FORWARD'], UP=R['IDM_NAV_UP'], REFRESH=R['IDM_NAV_REFRESH'],
           INVERT=R['IDM_EDIT_INVERT'], NEW_MENU=R['IDM_NEW_MENU'], COPY_PATH=R['IDM_COPY_PATH'],
           NEW_WINDOW=R['IDM_NEW_WINDOW'], FOCUS_ADDRESS=R['IDM_FOCUS_ADDRESS'],
           GROUP_NONE=R['IDM_GROUP_BASE'] + GB_NONE, GROUP_TYPE=R['IDM_GROUP_BASE'] + GB_TYPE,
           XLARGE=R['IDM_VIEW_XLARGE'], CHECKBOXES=R['IDM_VIEW_CHECKBOXES'], EXTENSIONS=R['IDM_VIEW_EXTENSIONS'],
           PREVIEW=R['IDM_VIEW_PREVIEWPANE'], COMPACT=R['IDM_VIEW_COMPACT'], TOOLS_MENU=R['IDM_TOOLS_MENU'],
           CMDBAR=R['IDM_VIEW_CMDBAR'], FOLDERSIZES=R['IDM_VIEW_FOLDERSIZES'], SORT_COL=R['IDM_SORT_COL_BASE'],
           VIEW_MENU=R['IDM_VIEW_MENU'], MORE_MENU=R['IDM_MORE_MENU'], APPLY_ALL=R['IDM_VIEW_APPLY_ALL'],
           RESET_ALL=R['IDM_VIEW_RESET_ALL'], TEXT_LARGER=R['IDM_TEXT_LARGER'], TEXT_SMALLER=R['IDM_TEXT_SMALLER'],
           TEXT_RESET=R['IDM_TEXT_RESET'], TREE_DELETE=R['IDM_TREE_DELETE'], DUALPANE=R['IDM_VIEW_DUALPANE'],
           SORT_NAME=R['IDM_SORT_NAME'], SORT_DESC=R['IDM_SORT_DESC'])
LV_VIEW_DETAILS, LV_VIEW_LIST, LV_VIEW_TILE = 1, 3, 4
LVM_GETVIEW, TVM_GETITEMHEIGHT = 0x108F, 0x111C

exe, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
# the test deletes <workdir>\testdata and recycles files in it: never a drive root, a
# profile or system folder, or a folder that already holds something else
home = os.path.abspath(os.path.expanduser('~'))
protected = {os.path.normcase(p) for p in (home, os.path.dirname(home), os.environ.get('SystemRoot', r'C:\Windows'),
                                           os.environ.get('ProgramFiles', r'C:\Program Files'))}
if (os.path.dirname(work) == work or os.path.normcase(work) in protected
        or (os.path.isdir(work) and [n for n in os.listdir(work)
                                     if n not in ('testdata', 'shots') and not n.startswith('settings.ini')])):
    sys.exit('refusing to use %s as the scratch folder: give a new or empty folder' % work)
data = os.path.join(work, 'testdata')
shots = os.path.join(work, 'shots')
shutil.rmtree(data, ignore_errors=True)
os.makedirs(os.path.join(data, 'sub'))
os.makedirs(os.path.join(data, '.dotdir'))        # like .git: once showed a file icon in the tree
os.makedirs(shots, exist_ok=True)
# the app's event log (navigation, watcher, tree), kept with the screenshots: what a
# failure on a CI runner went through
events = os.path.join(shots, 'events.log')
if os.path.exists(events):
    os.remove(events)
os.environ['EXPLORERPLUS_PERF'] = events
for n in ('a.txt', 'b.txt'):
    with open(os.path.join(data, n), 'w') as f:
        f.write('hello ' + n)
wall = r'C:\Windows\Web\Wallpaper\Windows\img0.jpg'
if os.path.exists(wall):
    shutil.copy(wall, os.path.join(data, 'photo.jpg'))
else:   # Server / trimmed images: the checks only need a big .jpg without a preview handler
    with open(os.path.join(data, 'photo.jpg'), 'wb') as f:
        f.write(b'\xff\xd8\xff\xe0' + bytes(256 * 1024))

# the test copies paths to the clipboard: put back the text that was there (other
# formats can't be restored) and never leave an app instance running, whatever happens
saved_clip = clipboard_text()
def cleanup():
    for a in winauto.started:
        if a.proc.poll() is None:
            a.proc.kill()
    winauto.set_clipboard_text(saved_clip)
atexit.register(cleanup)

# `needs`: what the check depends on besides the app: MOUSE (the real pointer), SCREEN (its
# pixels) or SOUND (an audio device). Something else on the desktop can get in their way, so
# such a check only warns; every other one blocks a release when it fails.
MOUSE, SCREEN, SOUND = 'the real mouse', "the screen's pixels", 'a sound device'
results = []
def check(name, ok, detail='', needs=None):
    results.append(dict(name=name, ok=bool(ok), detail=str(detail) if detail else '', needs=needs))
    print(('PASS ' if ok else 'WARN ' if needs else 'FAIL ') + name + (('  [' + str(detail) + ']') if detail else ''))

# a check that couldn't run here (the desktop got in the way): a note locally; on CI (GitHub
# sets CI=true), where a check that never runs would pass unnoticed, it counts as not passed
def skip(name, why, needs=None):
    if os.environ.get('CI'):
        check(name, False, 'skipped: ' + why, needs)
    else:
        print('SKIP ' + name + '  [' + why + ']')

# the results as a file, however the run ends: `finished` only when it got to the last line
results_json = os.path.join(shots, 'results.json')
if os.path.exists(results_json):
    os.remove(results_json)
outcome = dict(finished=False, error='')
def write_results():
    with open(results_json, 'w', encoding='utf-8') as f:
        json.dump(dict(outcome, checks=results), f, indent=1)
atexit.register(write_results)
def crashed(kind, e, tb):
    outcome['error'] = '%s: %s (line %s)' % (kind.__name__, e, tb.tb_lineno if tb else '?')
    sys.__excepthook__(kind, e, tb)
sys.excepthook = crashed
def abort(why):
    outcome['error'] = 'aborting: ' + why
    app.close()
    sys.exit(outcome['error'])

# the whole run has a deadline: a hung app (or a wait that never ends) fails the run with
# a message, before the CI step's own timeout kills it without one
deadline = int(os.environ.get('SMOKE_DEADLINE', '480'))
def watchdog():
    print('FAIL watchdog: the smoke test still ran after %d s; stopping it' % deadline, flush=True)
    try:
        outcome['error'] = 'still running after %d s, stopped' % deadline
        write_results()
        cleanup()
    finally:
        os._exit(3)
timer = threading.Timer(deadline, watchdog)
timer.daemon = True
timer.start()

def wait_for(pred, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.1)
    return pred()

ini = os.path.join(work, 'settings.ini')
if os.path.exists(ini):
    os.remove(ini)
# promote a classic menu item every machine has into the compact menu (UTF-16 INI);
# file name extensions on whatever Windows does (fresh images hide them): the checks
# find items by their full file name
with open(ini, 'w', encoding='utf-16') as f:
    f.write('[contextmenu]\npromote1=Send to|%SystemRoot%\\System32\\shell32.dll,4\n'
            'hide1=Create shortcut\n'
            '[prefs]\nshowExtensions=1\n')
uni = os.path.join(data, 'Stažené = [x]; 50%')     # non-ASCII + INI-hostile characters
os.makedirs(uni)

# every window here has the size it gets on a GitHub runner (its screen is 1024 x 768, less the
# taskbar), scaled to this display: what doesn't fit there fails on a PC too, before a push
RUNNER_SIZE = (1024, 720)
def open_app(*args, settings):
    return App(exe, *args, settings=settings, size=RUNNER_SIZE)

app = open_app(data, settings=ini)          # opens the scratch folder as the active tab
rc = W.RECT()
u.GetWindowRect(app.hwnd, ctypes.byref(rc))
print('window %d x %d at %d dpi' % (rc.right - rc.left, rc.bottom - rc.top, u.GetDpiForWindow(app.hwnd)))
app.wait_idle(2)
app.screenshot(os.path.join(shots, '00_start.png'))
check('command-line folder opens', 'testdata' in app.title(), app.title())
if 'testdata' not in app.title():
    abort('not in the scratch folder, refusing to run file operations elsewhere')
app.go(os.path.join(data, 'sub'))
check('navigate via address bar', app.title().startswith('sub'), app.title())
app.go('..')
check('relative ".." in address bar', 'testdata' in app.title(), app.title())
expected = len(os.listdir(data))
check('lists folder', wait_for(lambda: app.item_count() == expected), (app.item_count(), expected))
app.screenshot(os.path.join(shots, '01_details.png'))

# the window (and so the taskbar button) carries the exe's own icon, not a folder
def class_icon(hwnd=None):
    u.GetClassLongPtrW.restype = ctypes.c_void_p
    u.GetClassLongPtrW.argtypes = [W.HWND, ctypes.c_int]
    return u.GetClassLongPtrW(hwnd or app.hwnd, -14)                 # GCLP_HICON
def icon_size(hicon):
    # the window's icon has the DPI's size (LoadIconMetric): compare at that size, so
    # neither image is scaled
    info = ctypes.create_string_buffer(32)                           # ICONINFO
    if not hicon or not u.GetIconInfo(ctypes.c_void_p(hicon), info):
        return 32
    mask, color = struct.unpack_from('<QQ', info, 16)
    bm = ctypes.create_string_buffer(32)                             # BITMAP
    ctypes.windll.gdi32.GetObjectW(ctypes.c_void_p(color or mask), 32, bm)
    for h in (color, mask):
        if h: ctypes.windll.gdi32.DeleteObject(ctypes.c_void_p(h))
    return struct.unpack_from('<i', bm, 4)[0] or 32
def exe_icon(size, res=1):                                           # 1: IDI_APP, 2: IDI_PLAYER
    k = ctypes.windll.kernel32
    k.LoadLibraryExW.restype = ctypes.c_void_p
    k.LoadLibraryExW.argtypes = [W.LPCWSTR, W.HANDLE, W.DWORD]
    u.LoadImageW.restype = ctypes.c_void_p
    u.LoadImageW.argtypes = [ctypes.c_void_p, ctypes.c_void_p, W.UINT, ctypes.c_int, ctypes.c_int, W.UINT]
    mod = k.LoadLibraryExW(exe, None, 0x20 | 0x2)                    # AS_IMAGE_RESOURCE | AS_DATAFILE
    return u.LoadImageW(mod, res, 1, size, size, 0) if mod else None
def folder_icon():
    info = ctypes.create_string_buffer(544)                          # SHSTOCKICONINFO
    struct.pack_into('<I', info, 0, 544)
    ctypes.windll.shell32.SHGetStockIconInfo(3, 0x100, info)         # SIID_FOLDER, SHGSI_ICON
    return struct.unpack_from('<Q', info, 8)[0]
mine = class_icon()
isz = icon_size(mine)
own, folder = exe_icon(isz), folder_icon()
if mine and own and folder:
    px = winauto.icon_pixels(mine, isz)
    d_own = winauto.pixel_distance(px, winauto.icon_pixels(own, isz))
    d_folder = winauto.pixel_distance(px, winauto.icon_pixels(folder, isz))
    check('window icon is the exe icon (taskbar)', d_own < 8 and d_own < d_folder, (round(d_own, 1), round(d_folder, 1)))
else:
    check('window icon is the exe icon (taskbar)', False, (mine, own, folder))

# navigation pane: every folder node has a folder icon (index 0 is the system list's
# generic file icon; startup races once left .git-like folders with it)
# (the tree opens the current folder's ancestors, not the folder: the visit to "sub" opened
# it only when its sync got there before the "..", not on a slow CI start)
wait_for(lambda: app.tree_item(app.tree_caret())[0] == 'testdata', 5)
send(app.tree, 0x1102, 0x0002, app.tree_caret())                    # TVM_EXPAND (TVE_EXPAND) testdata
wait_for(lambda: any(app.tree_item(h)[0] == '.dotdir' for h in app.tree_nodes()), 5)
nodes = [app.tree_item(h) for h in app.tree_nodes()]
bad = [(t, i) for t, i in nodes if t and i <= 0]
check('no tree node has the generic file icon (the scratch folder\'s .dotdir among them)',
      any(t == '.dotdir' for t, _ in nodes) and not bad, bad or [t for t, _ in nodes])

# List view rows keep the Details row spacing (were packed edge to edge)
def row_h(i=0):
    r = app.item_rect(i, 0)
    return r[3] - r[1]
details_h = row_h()
app.command(IDM['LIST']); time.sleep(0.8)
list_h = row_h()
check('List view rows are spaced like Details', list_h >= details_h - 1 and list_h > 20, (list_h, details_h))
app.screenshot(os.path.join(shots, '01_list.png'))
app.command(IDM['DETAILS']); time.sleep(0.5)

# a double-click on empty space below the items goes up a level
rc = W.RECT()
u.GetClientRect(app.list, ctypes.byref(rc))
pt = ((rc.bottom - 8) << 16) | 60
last = app.item_rect(app.item_count() - 1, 0)
if last[3] < rc.bottom - 8:
    u.PostMessageW(app.list, 0x0203, 1, pt); u.PostMessageW(app.list, 0x0202, 0, pt)   # DBLCLK, UP
    check('double-click on empty list space goes up',
          wait_for(lambda: app.title().startswith(os.path.basename(work)), 3), app.title())
else:
    check('double-click on empty list space goes up', False, 'no empty space below the items')
app.go(data)
r = app.item_rect(app.select_name('sub'), 0)
pt = (((r[1] + r[3]) // 2) << 16) | (r[0] + 30)
u.PostMessageW(app.list, 0x0203, 1, pt); u.PostMessageW(app.list, 0x0202, 0, pt)
check('double-click on an item still opens it', wait_for(lambda: app.title().startswith('sub'), 3), app.title())
app.go(data)

app.command(IDM['MEDIUM'])
time.sleep(2)
app.screenshot(os.path.join(shots, '02_medium.png'))
app.command(IDM['TILES'])
time.sleep(1)
app.screenshot(os.path.join(shots, '03_tiles.png'))
# a tile's lines under the name are its Type / Size sub-items (sub-item 0 is the name
# again: it showed the title twice until the tile was hovered)
tile_row = next((i for i in range(app.item_count()) if app.item_text(i) == 'a.txt'), 0)
tcols = app.tile_columns(tile_row)
check('tiles show type / size under the name, not the name again', tcols and 0 not in tcols, tcols)
app.command(IDM['DETAILS'])

# select all / invert: must not deadlock
app.command(IDM['SELALL'])
check('select all', wait_for(lambda: app.selected_count() == expected), app.selected_count())
app.command(IDM['INVERT'])
check('invert selection (no deadlock)', wait_for(lambda: app.selected_count() == 0), app.selected_count())

# copy + paste in the same folder -> "a - Copy.txt"
picked_one = app.select_name('a.txt') >= 0 and app.selected_count() == 1
clip_before = u.GetClipboardSequenceNumber()
app.command(IDM['COPY'])
copied = wait_for(lambda: u.GetClipboardSequenceNumber() != clip_before, 3)
app.command(IDM['PASTE'])
pasted = wait_for(lambda: os.path.exists(os.path.join(data, 'a - Copy.txt')), 8)
check('copy/paste creates "a - Copy.txt"', picked_one and pasted,
      'selected: %s, on the clipboard: %s, pasted: %s, %s' % (picked_one, copied, pasted, os.listdir(data)))

# Win11 compact context menu (flyout) on the selection
app.select_name('b.txt')
fly = app.open_context_flyout()
entries = app.flyout_entries(fly) if fly else []
check('compact context menu opens', bool(fly) and entries[-1:] == ['Customize this menu...'], entries)
check('a hidden entry is left out of the compact menu', 'Create shortcut' not in entries, entries)
check('compact menu lists Open / Properties', 'Open' in entries and 'Properties' in entries, entries)
check('a promoted classic item is listed', 'Send to' in entries, entries)
if fly:
    app.screenshot(os.path.join(shots, '04_flyout.png'))
    u.PostMessageW(fly, WM_KEYDOWN, 0x1B, 0)      # Esc
check('Esc closes the compact menu', wait_for(lambda: app.flyout() is None, 3))
# "Customize this menu...": the menu's entries as a checklist, the hidden one unticked. Cancel
# changes nothing; ticking it and OK drops its rule; unticking it and OK hides it again.
def ini_text():
    return open(ini, 'rb').read().decode('utf-16', 'replace')
def customize(change, button):
    """Opens the checklist on b.txt, `change(lv, rows)`, presses `button`: its rows or []."""
    app.select_name('b.txt')
    dlg = app.open_customize()
    if not dlg:
        return []
    lv = next((c for c in children(dlg) if cls(c) == 'SysListView32'), None)
    rows = app.checklist(lv) if lv else []
    if lv and change:
        change(lv, [t for t, _ in rows])
    b = next((c for c in children(dlg) if cls(c) == 'Button' and text(c).replace('&', '') == button), None)
    if b:
        send(b, 0x00F5, 0, 0)                                        # BM_CLICK
    wait_for(lambda: not u.IsWindow(dlg), 3)
    return rows
def tick(name, on):
    return lambda lv, names: name in names and app.set_ticked(lv, names.index(name), on)
before = ini_text()
rows = customize(tick('Properties', False), 'Cancel')
check('Customize this menu... opens the checklist of the menu\'s entries',
      {'Properties', 'Open', 'Create shortcut', 'Send to'} <= {t for t, _ in rows}, rows)
check('... the hidden entry unticked, the rest ticked',
      rows and all(on == (t != 'Create shortcut') for t, on in rows if t != 'Dividing line'), rows)
check('... with the menu\'s dividing lines, which have no tick box',
      any(t == 'Dividing line' and not on for t, on in rows), rows)
def menu_section(text):                                                # ([contextmenu]: the rest may be saved any time)
    lines, on = [], False
    for l in text.splitlines():
        if l.startswith('['): on = l.strip().lower() == '[contextmenu]'
        elif on: lines.append(l)
    return lines
check('... Cancel changes nothing', menu_section(ini_text()) == menu_section(before), ini_text())
customize(tick('Create shortcut', True), 'OK')
check('ticked and OK: its hide rule goes', 'Create shortcut' not in ini_text() and 'hide1=' not in ini_text(), ini_text())
fly = app.open_context_flyout()
check('... and the compact menu shows it again', 'Create shortcut' in (app.flyout_entries(fly) if fly else []))
app.close_menus()
customize(tick('Create shortcut', False), 'OK')
check('unticked and OK: hidden again', 'hide1=' in ini_text(), ini_text())
fly = app.open_context_flyout()
entries = app.flyout_entries(fly) if fly else []
check('... and the compact menu leaves it out', fly and 'Create shortcut' not in entries and 'Properties' in entries, entries)
app.close_menus()
# the order: "Properties" moved to the top of the entries (Move up until it can't), a dividing
# line added under it; OK writes the order lines and the compact menu follows them. Reset order
# puts the built-in order back: no order lines left.
def select_row(lv, i):
    k = ctypes.windll.kernel32
    hp, mem = app._remote(128)
    try:
        item = struct.pack('<IiiII', 0, i, 0, 3, 3) + bytes(68)      # LVIS_SELECTED | LVIS_FOCUSED
        k.WriteProcessMemory(hp, mem, item, len(item), None)
        send(lv, 0x102B, i, mem)                                    # LVM_SETITEMSTATE
    finally:
        k.VirtualFreeEx(hp, mem, 0, 0x8000)
        k.CloseHandle(hp)
def press(lv, name):
    b = next((c for c in children(u.GetParent(lv)) if cls(c) == 'Button' and text(c).replace('&', '') == name), None)
    if not b or not u.IsWindowEnabled(b):
        return False
    send(b, 0x00F5, 0, 0)                                           # BM_CLICK
    return True
def to_top(lv, names):
    select_row(lv, names.index('Properties'))
    for _ in range(len(names)):
        if not press(lv, 'Move up'):
            break
    rows = [t for t, _ in app.checklist(lv)]
    select_row(lv, rows.index('Properties') + 1)
    press(lv, 'Add divider')
customize(to_top, 'OK')
check('moved and OK: the order written', 'order1=properties' in ini_text() and 'order2=-' in ini_text(), ini_text())
check('... the icon row, left as it was, not', 'row1=' not in ini_text(), ini_text())
fly = app.open_context_flyout()
entries = [e for e in (app.flyout_entries(fly) if fly else [])]
pi = entries.index('Properties') if 'Properties' in entries else -1
check('... the compact menu follows it: Properties above Open, a line under it',
      0 <= pi < entries.index('Open') and entries[pi + 1] == '-' if 'Open' in entries else False, entries)
app.close_menus()
rows = customize(None, 'Cancel')
names = [t for t, _ in rows]
check('... the checklist shows the order', 'Properties' in names and names[names.index('Properties') + 1] == 'Dividing line', rows)
customize(lambda lv, names: press(lv, 'Reset order'), 'OK')
check('Reset order and OK: the order lines go', 'order1=' not in ini_text() and 'row1=' not in ini_text(), ini_text())
fly = app.open_context_flyout()
entries = app.flyout_entries(fly) if fly else []
check('... the compact menu as built again', 'Open' in entries and 'Properties' in entries and
      entries.index('Open') < entries.index('Properties'), entries)
app.close_menus()
# access key: "Copy &as path" puts the quoted path on the clipboard. (The menu closes when
# another program takes the foreground, as menus do: someone using the desktop meanwhile
# gets the try repeated.)
want_path = '"%s"' % os.path.join(data, 'a.txt')
def copy_as_path_by_key():
    app.select_name('a.txt')
    fly = app.open_context_flyout()
    if fly:
        u.PostMessageW(fly, 0x0102, ord('a'), 0)   # WM_CHAR
    ok = wait_for(lambda: clipboard_text() == want_path, 5 if fly else 0)
    app.close_menus()
    return ok
check('compact menu access key runs the verb', any(copy_as_path_by_key() for _ in range(3)), clipboard_text())
app.close_menus()

# A PC whose security software checks every registry access builds a menu slowly: the compact
# menu doesn't wait for it (a window of its own, each menu built 1.5 s late)
# (file name extensions shown, as in settings.ini above: a fresh image hides them, and then
# a.txt is listed as "a" and select_name can't find it)
slow_ini = os.path.join(work, 'slowmenu.ini')
with open(slow_ini, 'w', encoding='utf-16') as f:
    f.write('[prefs]\nshowExtensions=1\n')
os.environ.update(EXPLORERPLUS_TEST='1', EXPLORERPLUS_MENU_DELAY='1500')
slow = open_app(data, settings=slow_ini)
del os.environ['EXPLORERPLUS_MENU_DELAY'], os.environ['EXPLORERPLUS_TEST']
time.sleep(2)
slow.select_name('a.txt')
t0 = time.time()
fly = slow.open_context_flyout()
shown_after = time.time() - t0
first = slow.flyout_entries(fly) if fly else []
check('slow PC: the compact menu shows before its menu is built',
      bool(fly) and shown_after < 1.2 and 'Open' not in first and 'Customize this menu...' in first, (shown_after, first))
check('slow PC: ... and takes its entries when they come',
      bool(fly) and wait_for(lambda: 'Open' in slow.flyout_entries(fly), 5), slow.flyout_entries(fly) if fly else [])
slow.close_menus()
time.sleep(2)                                         # (the dismissed menu's build out of the way)
slow.select_name('b.txt')
fly = slow.open_context_flyout()
entries = slow.flyout_entries(fly) if fly else []
check('slow PC: the next .txt menu shows the remembered entries at once', 'Open' in entries, entries)
if fly:
    u.PostMessageW(fly, 0x0102, ord('a'), 0)          # WM_CHAR: Copy as path, before the menu is built
want_b = '"%s"' % os.path.join(data, 'b.txt')
check('slow PC: an entry chosen early runs once the menu is built',
      bool(fly) and wait_for(lambda: clipboard_text() == want_b, 6), clipboard_text())
slow.close_menus()
slow.close()
# a real click on another file while the compact menu is open closes the menu and
# selects that file: one click, not one to close the menu and another to select
u.WindowFromPoint.argtypes = [W.POINT]
u.WindowFromPoint.restype = W.HWND
def uncovered_row(but):
    """(row, screen point on its name) of a row the open menu leaves free, or (-1, None). Looked
    up with the menu open: on a small screen it covers most of them, and a click that lands in
    it runs an entry."""
    rows = [(i, app.item_rect(i, 2)) for i in range(app.item_count()) if i != but]    # LVIR_LABEL
    for at in (lambda l, r: l + 8, lambda l, r: (l + r) // 2, lambda l, r: r - 8):
        for i, (l, t, r, b) in rows:
            p = W.POINT(at(l, r), (t + b) // 2)
            u.ClientToScreen(app.list, ctypes.byref(p))
            if (u.WindowFromPoint(p) or 0) == app.list:
                return i, p
    return -1, None
def picked():
    return send(app.list, 0x100C, -1, 0x0002)             # LVM_GETNEXTITEM, LVNI_SELECTED
cursor = W.POINT()
u.GetCursorPos(ctypes.byref(cursor))                                # (put back: menus opened by
ib = app.select_name('b.txt')                                       # keyboard later must not be hovered)
fly = app.open_context_flyout()
ia, pt = uncovered_row(ib) if fly else (-1, None)
ONE_CLICK = 'one click beside the compact menu closes it and selects the file there'
KEEPS_TEXT = 'a selected row keeps its text when the pointer comes back over it'
if pt:
    u.SetCursorPos(pt.x, pt.y)
    time.sleep(0.2)
    if (u.WindowFromPoint(pt) or 0) == app.list:                       # (still: never a click on another window)
        u.mouse_event(0x0002, 0, 0, 0, 0); time.sleep(0.05)           # MOUSEEVENTF_LEFTDOWN
        u.mouse_event(0x0004, 0, 0, 0, 0)                              # MOUSEEVENTF_LEFTUP
    check(ONE_CLICK, wait_for(lambda: app.flyout() is None and app.selected_count() == 1 and picked() == ia, 3),
          (app.flyout(), app.selected_count(), picked(), ia, (pt.x, pt.y)), needs=MOUSE)
else:
    skip(ONE_CLICK, 'no row is free beside the menu' if fly else 'no menu', needs=MOUSE)
app.close_menus()
# the pointer glides off the selected row and back: the row keeps its text (a hover
# once had the control custom-draw the row off-screen, and our highlight then
# covered the row's text on screen until the next repaint)
def glide(x0, y0, x1, y1):
    for k in range(1, 26):
        u.SetCursorPos(x0 + (x1 - x0) * k // 25, y0 + (y1 - y0) * k // 25); time.sleep(0.012)
if pt and picked() == ia:
    kept = []
    rc = W.RECT()
    u.GetWindowRect(app.list, ctypes.byref(rc))
    for dx, dy in ((150, 90), (300, 0), (40, 160)):                  # (to the side where the list has room)
        x1 = pt.x + (dx if pt.x + dx < rc.right else -dx)
        y1 = pt.y + (dy if pt.y + dy < rc.bottom else -dy)
        glide(pt.x, pt.y, x1, y1); time.sleep(0.3)
        glide(x1, y1, pt.x, pt.y); time.sleep(0.8)
        kept.append(app.row_has_text(ia))
    check(KEEPS_TEXT, all(kept), kept, needs=SCREEN)
else:
    skip(KEEPS_TEXT, 'the row was not selected', needs=SCREEN)
u.SetCursorPos(cursor.x, cursor.y)
# background flyout: View / Sort by / Group by / New, with our own submenus
app.command(IDM['SELNONE'])
fly = app.open_context_flyout()
entries = app.flyout_entries(fly) if fly else []
check('background compact menu', all(s in entries for s in ('View', 'Sort by', 'Group by', 'New', 'Customize this menu...')),
      entries)
app.close_menus()
# its View submenu: Down to "View", Right opens it as a classic popup; choosing List
# applies and closes the flyout
fly = app.open_context_flyout()
sub_items = []
if fly:
    # promoted items (Open in Terminal, ...) may come first; separators aren't stops
    stops = [s for s in app.flyout_entries(fly) if s != '-']
    for _ in range(stops.index('View') + 1 if 'View' in stops else 1):
        u.PostMessageW(fly, WM_KEYDOWN, 0x28, 0)  # Down
    u.PostMessageW(fly, WM_KEYDOWN, 0x27, 0)      # Right
    menu = None
    for _ in range(12):
        time.sleep(0.25)
        menu = next((h for h in winauto.top_windows(app.proc.pid) if cls(h) == '#32768' and u.IsWindowVisible(h)), None)
        if menu: break
    sub_items = menu_items(send(menu, 0x01E1, 0, 0)) if menu else []
    pick = next((i for i, s in enumerate(sub_items) if s.replace('&', '').startswith('List')), -1)
    if pick >= 0:
        send(menu, 0x01E5, pick, 0)      # MN_SELECTITEM
        u.PostMessageW(menu, WM_KEYDOWN, 0x0D, 0)
check('compact menu View submenu chooses a view',
      wait_for(lambda: app.flyout() is None and send(app.list, 0x108F, 0, 0) == 3, 4), sub_items)
app.close_menus()
app.command(IDM['DETAILS'])
# opened by the keyboard under a resting pointer: the entry under it isn't hovered (its
# submenu once opened by itself after the hover delay, and the arrow keys started there)
def classic_menu():
    return next((h for h in winauto.top_windows(app.proc.pid) if cls(h) == '#32768' and u.IsWindowVisible(h)), None)
fly = app.open_context_flyout()
if fly:
    rc = W.RECT()
    u.GetWindowRect(fly, ctypes.byref(rc))
    app.close_menus()
    cursor = W.POINT()
    u.GetCursorPos(ctypes.byref(cursor))
    u.SetCursorPos((rc.left + rc.right) // 2, rc.top + (rc.bottom - rc.top) * 2 // 3)   # (a submenu entry: New)
    fly = app.open_context_flyout()
    time.sleep(1.0)                                                 # past the hover delay
    check('compact menu under a resting pointer opens no submenu', fly and classic_menu() is None,
          menu_items(send(classic_menu(), 0x01E1, 0, 0)) if classic_menu() else None, needs=MOUSE)
    app.close_menus(); app.close_menus()
    u.SetCursorPos(cursor.x, cursor.y)
else:
    skip('compact menu under a resting pointer opens no submenu', 'no flyout', needs=MOUSE)
check('no menu left open', app.flyout() is None)

# the command bar row is folded into the nav row's "..." by default
def cmdbar_visible():
    return any(cls(c) == 'ExplorerPlusCmdBar' and u.IsWindowVisible(c) for c in children(app.hwnd))
check('command bar hidden by default', not cmdbar_visible())
u.PostMessageW(app.hwnd, 0x0111, IDM['TOOLS_MENU'], 0)
fly = None
for _ in range(20):
    time.sleep(0.25)
    fly = app.flyout()
    if fly: break
entries = app.flyout_entries(fly) if fly else []
check('"..." lists the command bar commands', all(s in entries for s in ('New', 'Sort', 'View', 'Show command bar')), entries)
check('"..." lists our own options: Dual pane, Folder sizes, Text size',
      all(s in entries for s in ('Dual pane', 'Folder sizes', 'Text size')), entries)
if fly:
    u.PostMessageW(fly, 0x0102, ord('b'), 0)       # "Show command &bar"
check('"Show command bar" brings the row back', wait_for(cmdbar_visible, 3))
def open_popup(cmd):
    """Post a command that shows a classic popup menu: (menu window, item texts)."""
    u.PostMessageW(app.hwnd, 0x0111, cmd, 0)
    for _ in range(20):
        time.sleep(0.25)
        menu = next((h for h in winauto.top_windows(app.proc.pid) if cls(h) == '#32768' and u.IsWindowVisible(h)), None)
        if menu:
            return menu, menu_items(send(menu, 0x01E1, 0, 0))
    return None, []
def choose(menu, items, label):
    idx = next((i for i, s in enumerate(items) if s.replace('&', '').split('\t')[0] == label), -1)
    if menu and idx >= 0:
        send(menu, 0x01E5, idx, 0)                       # MN_SELECTITEM
        u.PostMessageW(menu, WM_KEYDOWN, 0x0D, 0)
    else:
        app.close_menus()
    return idx >= 0
menu, items = open_popup(IDM['VIEW_MENU'])
clean = [s.replace('&', '').split('\t')[0] for s in items]
check('View menu offers Apply / Reset all folders (our own options are in "...")',
      all(s in clean for s in ('Apply this view to all folders', 'Reset all folders')) and 'Text size' not in clean, clean)
app.close_menus()
menu, items = open_popup(IDM['MORE_MENU'])
clean = [s.replace('&', '').split('\t')[0] for s in items]
check('the bar\'s "..." menu has Dual pane, Folder sizes, Text size',
      all(s in clean for s in ('Dual pane', 'Folder sizes', 'Text size')), clean)
check('the bar\'s "..." menu has "Hide command bar"', choose(menu, items, 'Hide command bar'), items)
check('"Hide command bar" hides the row', wait_for(lambda: not cmdbar_visible(), 3))

# classic context menu (Shift): the full menu, hidden entries too
app.select_name('b.txt')
mw, hm = app.open_classic_context_menu()
items = menu_items(hm) if hm else []
check('item context menu opens', bool(items), items)
if mw:
    app.screenshot(os.path.join(shots, '04_ctxmenu.png'))
send_to = [i for i, s in enumerate(items) if s.startswith('Send to')]
check('menu has Send to / Properties', send_to and any('Properties' in s for s in items))
check('the classic menu has the entry the compact one hides', any(s.replace('&', '') == 'Create shortcut' for s in items), items)
app.close_menus()

# new folder: created, selected and put into rename mode
app.command(IDM['NEWFOLDER'])
check('new folder created', wait_for(lambda: os.path.isdir(os.path.join(data, 'New folder')), 5))
def label_edit():
    for c in children(app.list):
        if cls(c) == 'Edit' and u.IsWindowVisible(c):
            return c
    return None
ed = None
wait_for(lambda: label_edit() is not None, 4)
ed = label_edit()
check('new folder enters rename mode', ed is not None)
if ed:
    buf = ctypes.create_unicode_buffer('renamed dir')
    send(ed, WM_SETTEXT, 0, ctypes.addressof(buf))
    send(ed, WM_KEYDOWN, 0x0D, 0)
    check('rename via label edit', wait_for(lambda: os.path.isdir(os.path.join(data, 'renamed dir')), 6),
          os.listdir(data))

# F2 rename of a file
app.select_name('b.txt')
app.command(IDM['RENAME'])
wait_for(lambda: label_edit() is not None, 3)
ed = label_edit()
check('F2 opens rename box', ed is not None)
if ed:
    buf = ctypes.create_unicode_buffer('c.txt')
    send(ed, WM_SETTEXT, 0, ctypes.addressof(buf))
    send(ed, WM_KEYDOWN, 0x0D, 0)
    check('file renamed b.txt -> c.txt',
          wait_for(lambda: os.path.isfile(os.path.join(data, 'c.txt')) and
                   not os.path.exists(os.path.join(data, 'b.txt')), 6), os.listdir(data))

# Copy path: quoted full path of the selection as clipboard text
time.sleep(1)
app.select_name('a.txt')
app.command(IDM['COPY_PATH'])
check('copy path puts the quoted path on the clipboard',
      clipboard_text() == '"%s"' % os.path.join(data, 'a.txt'), clipboard_text())

# command bar "New" menu: Windows' ShellNew entries; the new item enters rename mode
u.PostMessageW(app.hwnd, 0x0111, IDM['NEW_MENU'], 0)
menu = None
for _ in range(20):
    time.sleep(0.25)
    menu = next((h for h in winauto.top_windows(app.proc.pid) if cls(h) == '#32768' and u.IsWindowVisible(h)), None)
    if menu:
        break
new_items = menu_items(send(menu, 0x01E1, 0, 0)) if menu else []
# the ShellNew types depend on the machine's registrations; Folder is always there
check('New menu lists the shell New items', 'Folder' in new_items, new_items)
pick = next((s for s in new_items if 'Text Document' in s), 'Folder')
idx = new_items.index(pick) if pick in new_items else -1
if menu and idx >= 0:
    before = set(os.listdir(data))
    real = [i for i, s in enumerate(new_items) if s]           # arrow keys skip separators
    for _ in range(real.index(idx) + 1):
        u.PostMessageW(menu, WM_KEYDOWN, 0x28, 0)                # VK_DOWN
        time.sleep(0.05)
    u.PostMessageW(menu, WM_KEYDOWN, 0x0D, 0)
    created = lambda: sorted(set(os.listdir(data)) - before)
    check('New > %s creates the item' % pick, wait_for(lambda: bool(created()), 6), created())
    check('new item enters rename mode', wait_for(lambda: label_edit() is not None, 4))
    ed = label_edit()
    if ed:
        send(ed, WM_KEYDOWN, 0x1B, 0)                 # Esc: keep the name
    time.sleep(0.5)
    for n in created():
        pth = os.path.join(data, n)
        (os.rmdir if os.path.isdir(pth) else os.remove)(pth)
else:
    app.close_menus()
# address bar: Ctrl+L switches the breadcrumb to an edit box with the path
app.command(IDM['FOCUS_ADDRESS'])
check('Ctrl+L shows the address edit with the path',
      wait_for(lambda: u.IsWindowVisible(app.addr_edit) and app.address_text() == data, 2), app.address_text())
send(app.addr_edit, WM_KEYDOWN, 0x1B, 0)
check('Esc returns to the breadcrumb', wait_for(lambda: not u.IsWindowVisible(app.addr_edit), 2))

# F6 / Tab move the keyboard focus around the panes in screen order: tab strip, navigation
# buttons, address bar (editing), search box, command bar (when shown), navigation pane,
# file list
class GUITHREADINFO(ctypes.Structure):
    _fields_ = [('cbSize', W.DWORD), ('flags', W.DWORD), ('hwndActive', W.HWND), ('hwndFocus', W.HWND),
                ('hwndCapture', W.HWND), ('hwndMenuOwner', W.HWND), ('hwndMoveSize', W.HWND),
                ('hwndCaret', W.HWND), ('rcCaret', W.RECT)]
def focused():
    gi = GUITHREADINFO(cbSize=ctypes.sizeof(GUITHREADINFO))
    tid = u.GetWindowThreadProcessId(app.hwnd, None)
    return gi.hwndFocus if u.GetGUIThreadInfo(tid, ctypes.byref(gi)) else None
search = winauto.child_by_id(app.hwnd, App.IDC_SEARCH)
if focused() and focused() == app.list:
    seen = []
    u.FindWindowExW.restype = W.HWND
    strip = u.FindWindowExW(app.hwnd, None, 'ExplorerPlusTabStrip', None)
    navbtns = u.FindWindowExW(app.hwnd, None, 'ExplorerPlusNavBar', None)
    cmdbar = u.FindWindowExW(app.hwnd, None, 'ExplorerPlusCmdBar', None)
    order = [(0x75, strip), (0x75, navbtns), (0x75, app.addr_edit), (0x75, search)]   # F6 x4
    if cmdbar and u.IsWindowVisible(cmdbar):
        order.append((0x09, cmdbar))
    order += [(0x09, app.tree), (0x09, app.list)]                                      # Tab
    for key, want in order:
        u.PostMessageW(focused(), WM_KEYDOWN, key, 0)
        wait_for(lambda: focused() == want, 2)
        seen.append(cls(focused()) if focused() else None)
        if focused() != want:
            break
    check('F6 / Tab cycle the focus: tabs, buttons, address, search, commands, navigation pane, list',
          len(seen) == len(order) and focused() == app.list, seen)
    check('... and leaving the address bar ends its edit', not u.IsWindowVisible(app.addr_edit))
else:
    skip('F6 / Tab cycle the focus: tabs, buttons, address, search, commands, navigation pane, list',
         'the list does not have the focus (%s)' % focused())

# Ctrl+N opens a second window on the same folder (separate process)
before = set(winauto.windows_of_class('ExplorerPlusMainWnd'))
app.command(IDM['NEW_WINDOW'])
other = []
wait_for(lambda: other.extend(set(winauto.windows_of_class('ExplorerPlusMainWnd')) - before) or bool(other), 8)
check('Ctrl+N opens a new window on the folder', other and 'testdata' in text(other[0]),
      [text(h) for h in other])
for h in other:
    u.PostMessageW(h, 0x0010, 0, 0)

# navigation pane: the current folder is selected in the tree; F2 there renames it
app.go(os.path.join(data, 'sub'), 2.0)
TVM_GETNEXTITEM, TVM_EDITLABELW, TVM_ENDEDITLABELNOW, TVGN_CARET = 0x110A, 0x1141, 0x1116, 0x0009
def tree_rename_box():
    # the label edit shows the caret item's name: only rename when it is the scratch
    # 'sub' (the tree sync is deferred, the caret may still be on its parent; slow on CI)
    for _ in range(30):
        sel = send(app.tree, TVM_GETNEXTITEM, TVGN_CARET, 0)
        if sel:
            send(app.tree, TVM_EDITLABELW, 0, sel)
            ed = next((c for c in children(app.tree) if cls(c) == 'Edit' and u.IsWindowVisible(c)), None)
            if ed and text(ed) == 'sub':
                return ed
            print('  tree caret:', text(ed) if ed else None)
            if ed:
                send(app.tree, TVM_ENDEDITLABELNOW, 1, 0)   # cancel
        time.sleep(0.5)
    return None
ed = tree_rename_box()
check('tree selects the current folder and F2 opens a rename box', ed is not None)
if ed:
    buf = ctypes.create_unicode_buffer('sub2')
    send(ed, WM_SETTEXT, 0, ctypes.addressof(buf))
    send(ed, WM_KEYDOWN, 0x0D, 0)
    check('tree rename renames the folder on disk',
          wait_for(lambda: os.path.isdir(os.path.join(data, 'sub2')), 6), os.listdir(data))
    check('renaming the current folder follows it',
          wait_for(lambda: app.title().startswith('sub2'), 4) and
          app.address_text().endswith('sub2'), (app.title(), app.address_text()))
app.go(data, 1.5)
if os.path.isdir(os.path.join(data, 'sub2')):
    os.rename(os.path.join(data, 'sub2'), os.path.join(data, 'sub'))
time.sleep(1)

# watcher: a file created behind the app's back appears (debounced refresh)
with open(os.path.join(data, 'external.txt'), 'w') as f:
    f.write('x')
check('external change auto-refreshes',
      wait_for(lambda: app.item_count() == len(os.listdir(data)), 6), (app.item_count(), len(os.listdir(data))))

# delete to recycle bin
app.select_name('c.txt')
u.PostMessageW(app.hwnd, 0x0111, IDM['DELETE'], 0)   # posted: may raise a confirmation
def confirm_and_gone():
    for h in winauto.top_windows(app.proc.pid):
        if cls(h) == '#32770' and u.IsWindowVisible(h) and 'Delete' in text(h):
            u.PostMessageW(h, 0x0111, 6, 0)      # IDYES
    return not os.path.exists(os.path.join(data, 'c.txt'))
check('delete moves file to recycle bin', wait_for(confirm_and_gone, 8))

# search: a recursive name search of the folder, shown as its own location
needle = os.path.join(data, 'sub', 'needle.txt')
with open(needle, 'w') as f:
    f.write('x')
app.search('needle')
check('search finds a file in a subfolder',
      wait_for(lambda: app.title().startswith('Search Results in testdata') and app.item_count() == 1, 15),
      (app.title(), app.item_count()))
app.screenshot(os.path.join(shots, '07_search.png'))
hdr = send(app.list, 0x101F, 0, 0)                     # LVM_GETHEADER
ncols = send(hdr, 0x1200, 0, 0)                         # HDM_GETITEMCOUNT
check('results show where each item is (Folder column)',
      ncols == 5 and app.item_text(0, 4) == os.path.join(data, 'sub'), (ncols, app.item_text(0, 4)))
txts = sum(1 for _, _, fs in os.walk(data) for n in fs if n.lower().endswith('.txt'))
app.search('*.txt')
check('wildcard search (refined in place)', wait_for(lambda: app.item_count() == txts, 15), (app.item_count(), txts))
send(app.search_box, WM_KEYDOWN, 0x1B, 0)
check('Esc returns to the searched folder and clears the box',
      wait_for(lambda: app.title().startswith('testdata') and not text(app.search_box), 5),
      (app.title(), text(app.search_box)))
app.command(IDM['FWD'])
check('Forward reopens the results with their query',
      wait_for(lambda: app.title().startswith('Search Results') and text(app.search_box) == '*.txt', 3),
      (app.title(), text(app.search_box)))
app.command(IDM['BACK']); time.sleep(1)
os.remove(needle)

# navigation: up to the drive, This PC, Desktop and back
app.go('C:\\')
check('navigate C:\\', '(C:)' in app.title(), app.title())
app.command(IDM['UP'])
wait_for(lambda: 'This PC' in app.title() or 'Tento' in app.title(), 5)
this_pc = app.title()
check('Up from C:\\ -> This PC', 'This PC' in this_pc or 'Tento' in this_pc, this_pc)
wait_for(lambda: send(app.list, 0x10AF, 0, 0), 3)                  # (LVM_ISGROUPVIEWENABLED: the tiles are in)
LVM_GETVIEW, LVM_GETGROUPCOUNT, LVM_ISGROUPVIEWENABLED = 0x108F, 0x1098, 0x10AF
check('This PC shows grouped drive tiles',
      send(app.list, LVM_GETVIEW, 0, 0) == 4 and send(app.list, LVM_ISGROUPVIEWENABLED, 0, 0)
      and send(app.list, LVM_GETGROUPCOUNT, 0, 0) >= 1,
      (send(app.list, LVM_GETVIEW, 0, 0), send(app.list, LVM_GETGROUPCOUNT, 0, 0)))
app.screenshot(os.path.join(shots, '04_thispc.png'))
# a press on the first group's chevron collapses it without selecting its items
LVM_GETGROUPSTATE = 0x105C
dpi = u.GetDpiForWindow(app.hwnd)
pt = ((12 * dpi // 96) << 16) | (14 * dpi // 96)
u.PostMessageW(app.list, 0x0201, 1, pt); u.PostMessageW(app.list, 0x0202, 0, pt)   # posted: no drag loop
check('group chevron collapses the group',
      wait_for(lambda: send(app.list, LVM_GETGROUPSTATE, 0, 1) == 1, 2) and app.selected_count() == 0,
      (send(app.list, LVM_GETGROUPSTATE, 0, 1), app.selected_count()))
app.command(IDM['REFRESH']); time.sleep(1.5)
check('a collapsed group stays collapsed across a refresh', send(app.list, LVM_GETGROUPSTATE, 0, 1) == 1)
app.command(IDM['UP']); time.sleep(2)
check('Up to Desktop lists items', wait_for(lambda: app.item_count() > 0, 5), (app.title(), app.item_count()))
desktop = app.title()
app.screenshot(os.path.join(shots, '05_desktop.png'))
app.command(IDM['BACK'])
check('Back returns to This PC', wait_for(lambda: app.title() == this_pc, 5), app.title())
app.command(IDM['FWD'])
check('Forward goes to the Desktop again', wait_for(lambda: app.title() == desktop != this_pc, 5), (app.title(), desktop))
app.go('C:\\does\\not\\exist', 1.5, post=True)
errs = [h for h in __import__('winauto').top_windows(app.proc.pid) if cls(h) == '#32770' and u.IsWindowVisible(h)]
err_texts = [text(c) for h in errs for c in children(h) if cls(c) == 'Static' and text(c)]
check('bad path shows an error instead of an empty folder',
      any("can't find" in s and 'does\\not\\exist' in s for s in err_texts), err_texts)
for h in errs:
    u.PostMessageW(h, 0x0010, 0, 0)
time.sleep(0.5)

# an unreachable UNC path resolves off the UI thread; navigating away supersedes it
app.go(r'\\no-such-host-explorerplus\share', 0.1, post=True)
res = W.DWORD_PTR() if hasattr(W, 'DWORD_PTR') else ctypes.c_size_t()
t0 = time.time()
alive = u.SendMessageTimeoutW(app.hwnd, 0, 0, 0, 0x0002, 1000, ctypes.byref(res))  # WM_NULL, SMTO_ABORTIFHUNG
check('UI responsive while a UNC path resolves', alive and time.time() - t0 < 1.0)
app.go(data, 1.0)
time.sleep(6)
stale = [h for h in __import__('winauto').top_windows(app.proc.pid) if cls(h) == '#32770' and u.IsWindowVisible(h)]
check('superseded typed path does not navigate or pop up', not stale and 'testdata' in app.title(), app.title())
for h in stale:
    u.PostMessageW(h, 0x0010, 0, 0)

app.command(IDM['NEWTAB']); time.sleep(1.5)
app.screenshot(os.path.join(shots, '06_tabs.png'))
app.command(IDM['CLOSETAB']); time.sleep(0.5)

# another instance holding the settings lock: the tab save waits (never writes over it),
# then a retry saves the tab set once the lock is free
k32 = ctypes.windll.kernel32
k32.CreateMutexW.restype = W.HANDLE
def ini_bytes():
    try:
        with open(ini, 'rb') as f:
            return f.read()
    except OSError:                                                 # (being replaced this moment)
        return None
time.sleep(2.5)                                                     # (the tab save above done)
ini_before = ini_bytes()
lock = k32.CreateMutexW(None, False, 'Local\\ExplorerPlus.Settings')
if ini_before and lock and k32.WaitForSingleObject(lock, 5000) == 0:
    app.command(IDM['NEWTAB'])
    time.sleep(6.5)                                                 # saved at +2 s, gives up at +5 s
    check('settings locked by another instance: file untouched', ini_bytes() == ini_before)
    k32.ReleaseMutex(lock)
    check('lock released: the tab save is retried',
          wait_for(lambda: ini_bytes() not in (None, ini_before), 8))
    app.command(IDM['CLOSETAB']); time.sleep(0.5)
else:
    skip('settings locked by another instance: file untouched', 'mutex not acquired')
if lock:
    k32.CloseHandle(lock)

# per-folder view memory survives a restart, even for a non-ASCII, INI-hostile name
app.go(uni)
check('non-ASCII folder opens', app.title().startswith('Stažené'), app.title())
app.command(IDM['LIST']); time.sleep(0.5)
app.go(data)

# Group by Type: one group per type, and it is remembered for this folder only
app.command(IDM['GROUP_TYPE']); time.sleep(0.8)
types = {'File folder'} | {os.path.splitext(n)[1].lower() for n in os.listdir(data)
                           if os.path.isfile(os.path.join(data, n))}
check('Group by Type groups the listing',
      send(app.list, LVM_ISGROUPVIEWENABLED, 0, 0) and
      send(app.list, LVM_GETGROUPCOUNT, 0, 0) == len(types),
      (send(app.list, LVM_GETGROUPCOUNT, 0, 0), sorted(types)))
app.go(os.path.join(data, 'sub2' if os.path.isdir(os.path.join(data, 'sub2')) else 'sub'))
check('grouping is per folder', not send(app.list, LVM_ISGROUPVIEWENABLED, 0, 0))
app.go(data)

# column chooser: header right-click > Date created adds a column, remembered per folder
HDM_GETITEMCOUNT, LVM_GETHEADER = 0x1200, 0x101F
def header_count():
    return send(send(app.list, LVM_GETHEADER, 0, 0), HDM_GETITEMCOUNT, 0, 0)
def choose_column(title):
    hdr = send(app.list, LVM_GETHEADER, 0, 0)
    u.PostMessageW(hdr, 0x0204, 2, (5 << 16) | 40); u.PostMessageW(hdr, 0x0205, 0, (5 << 16) | 40)
    menu = None
    for _ in range(20):
        time.sleep(0.25)
        menu = next((h for h in winauto.top_windows(app.proc.pid) if cls(h) == '#32768' and u.IsWindowVisible(h)), None)
        if menu: break
    items = menu_items(send(menu, 0x01E1, 0, 0)) if menu else []
    if title not in items:
        if menu: app.close_menus()
        return items
    send(menu, 0x01E5, items.index(title), 0)    # MN_SELECTITEM
    u.PostMessageW(menu, WM_KEYDOWN, 0x0D, 0)
    time.sleep(1.5)
    return items
before = header_count()
items = choose_column('Date created')
check('header menu offers columns', 'Date created' in items and 'Name' in items, items)
check('choosing a column adds it', header_count() == before + 1, (before, header_count()))
cols_before_restart = header_count()

app.close()
check('exits cleanly', app.proc.returncode == 0, app.proc.returncode)

app = open_app(uni, settings=ini)
app.wait_idle(1.5)
check('per-folder view restored after restart (List)', send(app.list, LVM_GETVIEW, 0, 0) == 3,
      send(app.list, LVM_GETVIEW, 0, 0))
app.go(data)
check('Group by restored after restart', send(app.list, LVM_ISGROUPVIEWENABLED, 0, 0))
check('chosen columns restored after restart', header_count() == cols_before_restart,
      (header_count(), cols_before_restart))
choose_column('Date created')
check('unchecking a column removes it', header_count() == cols_before_restart - 1, header_count())
app.go('shell:RecycleBinFolder')
rb = [send(send(app.list, LVM_GETHEADER, 0, 0), HDM_GETITEMCOUNT, 0, 0)]
check('Recycle Bin shows its own columns', rb[0] >= 5, rb)
app.go(data)
app.command(IDM['GROUP_NONE']); time.sleep(0.8)
check('Group by (None) ungroups', not send(app.list, LVM_ISGROUPVIEWENABLED, 0, 0))

# Sort menu entries are the folder's columns: Size sorts largest first, Name back again
def row_of(name):
    return next((i for i in range(app.item_count()) if app.item_text(i) == name), -1)
app.command(IDM['SORT_COL'] + 3)                                   # Name, Date modified, Type, Size
check('Sort by Size (largest first)', wait_for(lambda: 0 <= row_of('photo.jpg') < row_of('external.txt'), 3),
      (row_of('photo.jpg'), row_of('external.txt')))
app.command(IDM['SORT_COL'] + 0)
check('Sort by Name', wait_for(lambda: 0 <= row_of('external.txt') < row_of('photo.jpg'), 3),
      (row_of('external.txt'), row_of('photo.jpg')))

# folder sizes (on by default): a subfolder's Size is everything under it, every level
sized = os.path.join(data, 'sized')
os.makedirs(os.path.join(sized, 'deep', 'deeper'))
with open(os.path.join(sized, 'top.bin'), 'wb') as f:
    f.write(bytes(1000))
with open(os.path.join(sized, 'deep', 'deeper', 'low.bin'), 'wb') as f:
    f.write(bytes(300000))
def byte_size(n):                                                   # as the app formats it: KB, like Explorer
    buf = ctypes.create_unicode_buffer(64)
    ctypes.windll.shlwapi.StrFormatKBSizeW(ctypes.c_longlong(n), buf, 64)
    return buf.value
def size_of(name):
    i = row_of(name)
    return app.item_text(i, 3) if i >= 0 else None                  # Name, Date modified, Type, Size
app.command(IDM['REFRESH'])
check('folder size in the Size column', wait_for(lambda: size_of('sized') == byte_size(301000), 5),
      (size_of('sized'), byte_size(301000)))
app.command(IDM['FOLDERSIZES']); time.sleep(0.5)
check('Folder sizes off: no folder size', size_of('sized') == '', size_of('sized'))
app.command(IDM['FOLDERSIZES'])
check('Folder sizes on again', wait_for(lambda: size_of('sized') == byte_size(301000), 5), size_of('sized'))
# a junction is not followed, not even as the folder whose size is asked for
sized_link = os.path.join(data, 'sized-link')
if subprocess.run(['cmd', '/c', 'mklink', '/J', sized_link, sized], capture_output=True).returncode == 0:
    wait_for(lambda: row_of('sized-link') >= 0, 5)
    time.sleep(1.5)
    check('junction: no folder size', size_of('sized-link') == '', size_of('sized-link'))
    os.rmdir(sized_link)                                            # (the junction, not its target)
else:
    skip('junction: no folder size', 'mklink /J failed')
# a file removed deep inside: the size follows by itself (the cache from a moment ago
# waits a few seconds); a file added and F5 at once: the size is walked again, not reused
os.remove(os.path.join(sized, 'deep', 'deeper', 'low.bin'))
check('a file removed deep inside a folder updates its size', wait_for(lambda: size_of('sized') == byte_size(1000), 10),
      (size_of('sized'), byte_size(1000)))
with open(os.path.join(sized, 'deep', 'deeper', 'new.bin'), 'wb') as f:
    f.write(bytes(500000))
app.command(IDM['REFRESH'])
check('F5 walks the folder sizes again', wait_for(lambda: size_of('sized') == byte_size(501000), 1.2),
      (size_of('sized'), byte_size(501000)))
shutil.rmtree(sized)
check('removed folder leaves the list', wait_for(lambda: row_of('sized') < 0, 5))

# view modes: Extra large / Medium icons are icon views
app.command(IDM['XLARGE']); time.sleep(1.5)
app.screenshot(os.path.join(shots, '08_xlarge.png'))
app.command(IDM['DETAILS']); time.sleep(0.5)

# item check boxes: a press on an item's box adds just that item to the selection
LVM_GETEXTENDEDLISTVIEWSTYLE, LVM_GETITEMRECT = 0x1037, 0x100E
app.command(IDM['CHECKBOXES']); time.sleep(0.5)
app.select_name('photo.jpg')
r = app.item_rect(row_of('external.txt'), 1)                       # LVIR_ICON
box = (((r[1] + r[3]) // 2) << 16) | max(1, r[0] - 8)
u.PostMessageW(app.list, 0x0201, 1, box); u.PostMessageW(app.list, 0x0202, 0, box)
check('check box adds to the selection', wait_for(lambda: app.selected_count() == 2, 2), app.selected_count())
app.screenshot(os.path.join(shots, '09_checkboxes.png'))
u.PostMessageW(app.list, 0x0201, 1, box); u.PostMessageW(app.list, 0x0202, 0, box)
check('check box again removes it', wait_for(lambda: app.selected_count() == 1, 2), app.selected_count())
app.command(IDM['CHECKBOXES']); time.sleep(0.3)

# Compact view (starts as Windows' own setting): toggling changes the Details row
# spacing and the navigation pane's along with it, toggling back restores them
def row_h():
    r = app.item_rect(0, 0)
    return r[3] - r[1]
def tree_h():
    return send(app.tree, TVM_GETITEMHEIGHT, 0, 0)
first, tfirst = row_h(), tree_h()
app.command(IDM['COMPACT']); time.sleep(0.5)
second, tsecond = row_h(), tree_h()
check('Compact view changes the Details row spacing', 0 < min(first, second) and first != second, (first, second))
check('... and the navigation pane\'s, the same way',
      0 < min(tfirst, tsecond) and (tfirst < tsecond) == (first < second) and tfirst != tsecond, (tfirst, tsecond))
app.command(IDM['COMPACT']); time.sleep(0.5)
check('Compact view toggled back restores the spacing', row_h() == first and tree_h() == tfirst, (row_h(), tree_h()))

# Preview pane: a text file shows through its shell preview handler (a window in the host)
app.command(IDM['PREVIEW']); time.sleep(0.5)
app.select_name('external.txt')
def preview_window():
    hosts = [c for c in children(app.hwnd) if cls(c) == 'ExplorerPlusPreviewHost']
    return any(u.IsWindowVisible(h) and children(h) for h in hosts)
check('Preview pane shows a text file through its preview handler', wait_for(preview_window, 8))
app.screenshot(os.path.join(shots, '10_preview.png'))
app.select_name('photo.jpg')
check('a file without a preview handler drops the handler', wait_for(lambda: not preview_window(), 5))
app.command(IDM['PREVIEW']); time.sleep(0.5)

# File name extensions off: "a.txt" lists as "a"; renaming keeps the hidden extension
app.command(IDM['EXTENSIONS'])
check('extensions hidden', wait_for(lambda: row_of('a') >= 0 and row_of('a.txt') < 0, 5),
      [app.item_text(i) for i in range(app.item_count())])
app.select_name('a')
app.command(IDM['RENAME'])
wait_for(lambda: label_edit() is not None, 3)
ed = label_edit()
if ed:
    buf = ctypes.create_unicode_buffer('z')
    send(ed, WM_SETTEXT, 0, ctypes.addressof(buf))
    send(ed, WM_KEYDOWN, 0x0D, 0)
check('rename with the extension hidden keeps it', wait_for(lambda: os.path.isfile(os.path.join(data, 'z.txt')), 6),
      os.listdir(data))
app.command(IDM['EXTENSIONS'])
check('extensions shown again', wait_for(lambda: row_of('z.txt') >= 0, 5), [app.item_text(i) for i in range(app.item_count())])

# Windows hides a shortcut's extension whatever the setting: a rename keeps it
lnk = os.path.join(data, 'shortcut.lnk')
subprocess.run(['powershell', '-NoProfile', '-Command',
                '$s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:LNK); '
                '$s.TargetPath = $env:TARGET; $s.Save()'],
               env=dict(os.environ, LNK=lnk, TARGET=os.path.join(data, 'z.txt')), check=False)
app.command(IDM['REFRESH'])
wait_for(lambda: row_of('shortcut') >= 0, 5)
app.select_name('shortcut')
app.command(IDM['RENAME'])
wait_for(lambda: label_edit() is not None, 3)
ed = label_edit()
if ed:
    buf = ctypes.create_unicode_buffer('link')
    send(ed, WM_SETTEXT, 0, ctypes.addressof(buf))
    send(ed, WM_KEYDOWN, 0x0D, 0)
check('renaming a shortcut keeps its hidden .lnk', wait_for(lambda: os.path.isfile(os.path.join(data, 'link.lnk')), 6),
      os.listdir(data))

def dialogs():
    return [h for h in winauto.top_windows(app.proc.pid) if cls(h) == '#32770' and u.IsWindowVisible(h)]
def view():
    return send(app.list, LVM_GETVIEW, 0, 0)

# View > Apply this view to all folders: a folder never opened before gets this
# folder's view and columns; Reset all folders brings every folder back to Details
app.command(IDM['DETAILS']); time.sleep(0.5)
base_cols = header_count()
choose_column('Date created')
applied_cols = header_count()
app.command(IDM['LIST']); time.sleep(0.5)
app.command(IDM['APPLY_ALL']); time.sleep(0.5)
fresh = os.path.join(data, 'fresh')
os.makedirs(fresh)
app.go(fresh)
check('Apply to all folders: a new folder opens in that view', view() == LV_VIEW_LIST, view())
check('Apply to all folders: a new folder gets those columns', header_count() == applied_cols, (header_count(), applied_cols))
app.go(os.path.join(data, 'sub'))
check('Apply to all folders: folders with their own view follow too', view() == LV_VIEW_LIST, view())
app.command(IDM['RESET_ALL'])
check('Reset all folders: back to Details', wait_for(lambda: view() == LV_VIEW_DETAILS, 3), view())
app.go(fresh)
check('Reset all folders: default columns again', view() == LV_VIEW_DETAILS and header_count() == base_cols,
      (view(), header_count(), base_cols))
app.go(data)

# text size: list and tree rows grow, the menu limits hold, the size survives a restart
rows0, tree0 = row_h(), send(app.tree, TVM_GETITEMHEIGHT, 0, 0)
app.command(IDM['TEXT_LARGER']); app.command(IDM['TEXT_LARGER']); time.sleep(0.5)
rows1, tree1 = row_h(), send(app.tree, TVM_GETITEMHEIGHT, 0, 0)
check('Larger text grows list and tree rows', rows1 > rows0 and tree1 > tree0, (rows0, rows1, tree0, tree1))
app.screenshot(os.path.join(shots, '11_text_larger.png'))
app.command(IDM['TEXT_SMALLER']); time.sleep(0.3)
check('Smaller text shrinks them again', rows0 < row_h() < rows1, (rows0, row_h(), rows1))
app.command(IDM['TEXT_LARGER']); time.sleep(0.3)

# a folder in the profile, inside the hidden AppData: the tree walks there under This PC
# (the path's own pidl goes by way of the user's folder) and shows AppData on the way
# (%LOCALAPPDATA%\Temp, not %TEMP%: on CI that is D:\a\_temp, and the check never ran)
local = os.environ.get('LOCALAPPDATA', '')
temp = os.path.join(local, 'Temp')
if not os.path.isdir(temp):
    temp = local
if temp and os.path.isdir(temp) and temp.lower().startswith(os.path.expanduser('~').lower() + '\\appdata\\'):
    app.go(temp, 2.0)
    check('the tree follows into a folder inside the hidden AppData',
          wait_for(lambda: app.tree_item(app.tree_caret())[0].lower() == os.path.basename(temp).lower(), 8),
          app.tree_item(app.tree_caret()))
    app.go(data)
else:
    skip('the tree follows into a folder inside the hidden AppData', 'no folder in the profile\'s AppData: %r' % local)

# deleting the open folder in the navigation pane opens the next folder, no error
for n in ('del1', 'del2'):
    os.makedirs(os.path.join(data, n))
app.go(os.path.join(data, 'del1'), 2.0)
caret_ok = wait_for(lambda: app.tree_item(app.tree_caret())[0] == 'del1', 8)
check('the tree selects a folder created while the app runs', caret_ok, app.tree_item(app.tree_caret()))
if not caret_ok:                                                     # never delete the wrong node
    abort('the tree is not on the scratch folder')
u.PostMessageW(app.tree, WM_KEYDOWN, 0x2E, 0)                        # Del in the tree (TVN_KEYDOWN)
errors, seen = [], set()
def tree_delete_done():
    for h in dialogs():
        if 'Delete' in text(h):                                      # recycle confirmation: Yes
            seen.add(text(h))
            for c in children(h):
                if cls(c) == 'Button' and u.GetDlgCtrlID(c) == 6:
                    u.PostMessageW(c, 0x00F5, 0, 0)                  # BM_CLICK
        else:
            errors.append(text(h)); u.PostMessageW(h, 0x0010, 0, 0)
    return not os.path.exists(os.path.join(data, 'del1')) and app.title().startswith('del2')
check('tree Delete removes the open folder and opens the next one', wait_for(tree_delete_done, 10),
      (os.path.exists(os.path.join(data, 'del1')), app.title(), seen))
time.sleep(1.5)
errors += [text(h) for h in dialogs()]
check('tree Delete shows no "Location is not available"', not errors, errors)

# the open folder removed behind the app's back: it goes to the parent, no error
os.rmdir(os.path.join(data, 'del2'))
check('a folder deleted externally leaves for its parent', wait_for(lambda: app.title().startswith('testdata'), 6), app.title())
time.sleep(1.5)
errors = [text(h) for h in dialogs()]
check('... without an error dialog', not errors, errors)
for h in dialogs():
    u.PostMessageW(h, 0x0010, 0, 0)

# a big folder deleted in the list leaves the navigation pane too (the shell reports it
# as one "folder updated", not "folder removed")
big = os.path.join(data, 'bigdir')
for i in range(2000):
    d = os.path.join(big, 'd%d' % (i // 50))
    os.makedirs(d, exist_ok=True)
    open(os.path.join(d, '%d.txt' % i), 'w').close()
def big_in_tree():
    return any(app.tree_item(h)[0] == 'bigdir' for h in app.tree_nodes())
send(app.tree, 0x1102, 0x0002, app.tree_caret())                    # TVM_EXPAND (TVE_EXPAND)
check('the tree shows a big folder made while the app runs', wait_for(big_in_tree, 8))
wait_for(lambda: row_of('bigdir') >= 0, 5)
app.select_name('bigdir')
u.PostMessageW(app.hwnd, 0x0111, IDM['DELETE'], 0)
def big_gone():
    for h in dialogs():
        if 'Delete' in text(h):
            u.PostMessageW(h, 0x0111, 6, 0)                          # IDYES
    return not os.path.exists(big)
check('a big folder deleted in the list goes from the tree',
      wait_for(big_gone, 15) and wait_for(lambda: not big_in_tree(), 5),
      ('on disk' if os.path.exists(big) else 'gone from disk', 'in tree' if big_in_tree() else 'gone from tree'))

# the sort order: chosen in the list, kept across a restart
app.go(data)
app.command(IDM['SORT_NAME']); time.sleep(0.3)
first_asc = app.item_text(0)
app.command(IDM['SORT_DESC']); time.sleep(0.5)
first_desc = app.item_text(0)
check('Sort > Descending reverses the list', first_desc and first_desc != first_asc, (first_asc, first_desc))

# the navigation pane per tab: a folder opened in one tab stays closed in another
def tree_shows(name):
    return any(app.tree_item(h)[0] == name for h in app.tree_nodes())
wait_for(lambda: app.tree_item(app.tree_caret())[0] == 'testdata', 5)
send(app.tree, 0x1102, 0x0002, app.tree_caret())                    # TVM_EXPAND (TVE_EXPAND) testdata
check('the tree opens the folder', wait_for(lambda: tree_shows('sub'), 5))
app.command(IDM['NEWTAB']); time.sleep(1.0)
check('a new tab has its own navigation pane (the folder closed)',
      wait_for(lambda: app.tree_item(app.tree_caret())[0] == 'testdata', 5) and not tree_shows('sub'))
app.command(IDM['CLOSETAB']); time.sleep(1.0)
check('back in the first tab the folder is open again', wait_for(lambda: tree_shows('sub'), 5))

# dual pane: a second list beside the first, with its own folder; the tab keeps the layout
dual = os.path.join(data, 'dualdir')
os.makedirs(dual)
for n in ('x1.txt', 'x2.txt', 'x3.txt'):
    open(os.path.join(dual, n), 'w').close()
time.sleep(1.0)
list2 = winauto.child_by_id(app.hwnd, R['IDC_LIST2'])                # (made the first time it shows)
def count2():
    return send(list2, 0x1004, 0, 0)                                  # LVM_GETITEMCOUNT
check('one list by default', not list2 or not u.IsWindowVisible(list2))
app.command(IDM['DUALPANE'])
wait_for(lambda: winauto.child_by_id(app.hwnd, R['IDC_LIST2']), 5)
list2 = winauto.child_by_id(app.hwnd, R['IDC_LIST2'])
check('Dual pane shows a second list on the same folder',
      wait_for(lambda: u.IsWindowVisible(list2) and count2() == app.item_count(), 5), (count2(), app.item_count()))
check('... with the focus in it', wait_for(lambda: focused() == list2, 3), focused())
app.screenshot(os.path.join(shots, '12_dual.png'))
n_data = app.item_count()
app.go(dual)
check('the address bar opens a folder in the active (second) list',
      wait_for(lambda: count2() == len(os.listdir(dual)), 5) and app.item_count() == n_data,
      (count2(), app.item_count()))
check('the title follows the active list', app.title().startswith('dualdir'), app.title())
def caption_point(lst):                                              # the caption row above a list
    r = W.RECT(); u.GetWindowRect(lst, ctypes.byref(r))
    p = W.POINT(r.left + 40, r.top - 8); u.ScreenToClient(app.hwnd, ctypes.byref(p))
    return (p.y << 16) | (p.x & 0xFFFF)
lp = caption_point(app.list)
u.PostMessageW(app.hwnd, 0x0201, 1, lp); u.PostMessageW(app.hwnd, 0x0202, 0, lp)     # click the first caption
check('a click on the first list\'s caption makes it the active one',
      wait_for(lambda: app.title().startswith('testdata') and focused() == app.list, 3), (app.title(), focused()))
app.go(os.path.join(data, 'sub'))
app.command(IDM['BACK']); time.sleep(0.8)
check('Back goes back in the active list only', app.title().startswith('testdata') and app.item_count() == n_data
      and count2() == len(os.listdir(dual)), (app.title(), app.item_count(), count2()))
app.command(IDM['NEWTAB']); time.sleep(1.0)
check('a new tab has one list', not u.IsWindowVisible(list2))
app.command(IDM['CLOSETAB']); time.sleep(1.0)
check('the dual-pane tab shows both lists again', wait_for(lambda: u.IsWindowVisible(list2) and count2() > 0, 5)
      and count2() == len(os.listdir(dual)), count2())

# set sizes don't drift: a splitter grabbed anywhere in its gap and let go where it was stays
# put, a drag moves it by the mouse's distance, and splitters and column widths come back
# the same after a restart. Real input (a captured mouse follows the real pointer: posted
# moves would race it), each press only on our own window, the pointer put back after.
def client_edge(h, right):
    r = W.RECT(); u.GetWindowRect(h, ctypes.byref(r))
    p = W.POINT(r.right if right else r.left, r.top); u.ScreenToClient(app.hwnd, ctypes.byref(p))
    return p.x
def splitter_edges():
    return (client_edge(app.tree, True), client_edge(app.list, True))
def column_widths(lst):
    hdr = send(lst, 0x101F, 0, 0)                                       # LVM_GETHEADER
    return [send(lst, 0x101D, i, 0) for i in range(send(hdr, 0x1200, 0, 0))]   # LVM_GETCOLUMNWIDTH
def glide_to(x1, y1, steps=10):
    c = W.POINT(); u.GetCursorPos(ctypes.byref(c))
    for k in range(1, steps + 1):
        u.SetCursorPos(c.x + (x1 - c.x) * k // steps, c.y + (y1 - c.y) * k // steps); time.sleep(0.012)
def splitter_drag(x, dx):
    """press in the main window at client x (the lists' middle height), a 2 px wiggle, then
    to x + dx and let go; False when something else covers the point"""
    r = W.RECT(); u.GetWindowRect(app.list, ctypes.byref(r))
    p = W.POINT(x, 0); u.ClientToScreen(app.hwnd, ctypes.byref(p))
    sx, sy = p.x, (r.top + r.bottom) // 2
    glide_to(sx, sy)
    if (u.WindowFromPoint(W.POINT(sx, sy)) or 0) != app.hwnd:
        return False
    u.mouse_event(0x0002, 0, 0, 0, 0); time.sleep(0.05)                # MOUSEEVENTF_LEFTDOWN
    glide_to(sx - 2, sy, 3); glide_to(sx + dx, sy, 8); time.sleep(0.05)
    u.mouse_event(0x0004, 0, 0, 0, 0); time.sleep(0.15)                # MOUSEEVENTF_LEFTUP
    return True
pointer = W.POINT(); u.GetCursorPos(ctypes.byref(pointer))
edges0 = splitter_edges()
ok = all(splitter_drag(client_edge(app.list, False) - 1, 0) and        # the tree's gap, its far side
         splitter_drag(client_edge(list2, False) - 1, 0)               # between the lists, its far side
         for _ in range(3))
edges1 = splitter_edges()
if ok:
    check('splitters grabbed and let go where they were stay put', edges1 == edges0, (edges0, edges1), needs=MOUSE)
    ok = splitter_drag(client_edge(app.tree, True) + 2, 37)
    edges_t = splitter_edges()                                         # (the lists' divider keeps its share)
    ok = ok and splitter_drag(client_edge(app.list, True) + 2, -29)
    edges1 = splitter_edges()
    if ok:
        check('a splitter drag moves it by the mouse\'s distance',
              abs(edges_t[0] - edges0[0] - 37) <= 1 and abs(edges1[1] - edges_t[1] + 29) <= 1,
              (edges0, edges_t, edges1), needs=MOUSE)
        # written within seconds, not only at exit (a crash keeps it)
        def splitter_saved():
            try:
                return next((l.split('=', 1)[1] for l in ini_text().splitlines() if l.startswith('splitter=')), None)
            except OSError:                                                  # (being replaced this moment)
                return None
        tree96 = round((edges1[0]) * 96 / u.GetDpiForWindow(app.hwnd))
        check('the splitter dragged is in the settings file within seconds',
              wait_for(lambda: splitter_saved() is not None and abs(int(splitter_saved()) - tree96) <= 1, 5),
              (splitter_saved(), tree96), needs=MOUSE)
if not ok:
    skip('splitters stay put / follow the mouse', 'the window is covered', needs=MOUSE)
# a column sized to fit (a double-click on its divider in the header): only that column
# changes, and it comes back exactly so, not a pixel short (its text cut)
def header_point(lst, x):
    """(header, screen point) at x of a list's header (its client pixels). A list scrolls sideways
    as far as it must for that: half of a small window is narrower than the Name column."""
    h = send(lst, 0x101F, 0, 0)                                         # LVM_GETHEADER
    r = W.RECT(); u.GetWindowRect(lst, ctypes.byref(r))
    p = W.POINT(x, 8); u.ClientToScreen(h, ctypes.byref(p))
    over = p.x - (r.right - 12) if p.x > r.right - 12 else p.x - (r.left + 12) if p.x < r.left + 12 else 0
    if over:
        send(lst, 0x1014, over, 0); time.sleep(0.2)                     # LVM_SCROLL (as far as it goes)
        p = W.POINT(x, 8); u.ClientToScreen(h, ctypes.byref(p))
    return h, p
w0 = column_widths(app.list)
hdr, p = header_point(app.list, w0[0] - 1)                              # Name's divider
glide_to(p.x, p.y)
if (u.WindowFromPoint(p) or 0) == hdr:
    for _ in range(2):
        u.mouse_event(0x0002, 0, 0, 0, 0); time.sleep(0.03); u.mouse_event(0x0004, 0, 0, 0, 0); time.sleep(0.03)
    time.sleep(0.5)
    w1 = column_widths(app.list)
    check('a column sized to fit changes only that column',
          w1[1:] == w0[1:] and w1[0] != w0[0],
          (w0, w1), needs=MOUSE)
else:
    skip('a column sized to fit changes only that column', 'the header is covered at %s' % ((p.x, p.y),), needs=MOUSE)

# both lists on one folder: a column resized or moved in one is so in the other, and a save from
# the other keeps it (its own older set once won); Name can't be moved from the front
_k32 = ctypes.windll.kernel32
_k32.OpenProcess.restype = W.HANDLE
_k32.VirtualAllocEx.restype = ctypes.c_void_p
_k32.VirtualAllocEx.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_size_t, W.DWORD, W.DWORD]
_k32.VirtualFreeEx.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_size_t, W.DWORD]
_k32.ReadProcessMemory.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
def column_order(lst):
    n = send(send(lst, 0x101F, 0, 0), 0x1200, 0, 0)
    hp = _k32.OpenProcess(0x0008 | 0x0010 | 0x0020, False, app.proc.pid)
    mem = _k32.VirtualAllocEx(hp, None, 4096, 0x3000, 0x04)
    send(lst, 0x103B, n, mem)                                          # LVM_GETCOLUMNORDERARRAY
    buf = ctypes.create_string_buffer(4 * n)
    _k32.ReadProcessMemory(hp, mem, buf, 4 * n, None)
    _k32.VirtualFreeEx(hp, mem, 0, 0x8000)
    _k32.CloseHandle(hp)
    return list(struct.unpack('<%di' % n, buf.raw))
def shown_widths(lst):                                                 # in display order
    w = column_widths(lst)
    return [w[i] for i in column_order(lst)]
def header_drag(lst, x0, x1):
    """a press on the list's header at x0 (header client), dragged to x1 and let go; False when
    something else is at that point"""
    h, a = header_point(lst, x0)
    b = W.POINT(x1, 8); u.ClientToScreen(h, ctypes.byref(b))
    glide_to(a.x, a.y)
    if (u.WindowFromPoint(a) or 0) != h:
        return False
    u.mouse_event(0x0002, 0, 0, 0, 0); time.sleep(0.05)
    glide_to(a.x + (5 if b.x > a.x else -5), a.y, 3); glide_to(b.x, b.y, 12); time.sleep(0.05)
    u.mouse_event(0x0004, 0, 0, 0, 0); time.sleep(0.6)
    return True
lp = caption_point(app.list)
u.PostMessageW(app.hwnd, 0x0201, 1, lp); u.PostMessageW(app.hwnd, 0x0202, 0, lp)     # the first list active
time.sleep(0.3)
app.go(dual)
if wait_for(lambda: app.item_count() == len(os.listdir(dual)) and count2() == len(os.listdir(dual)), 5):
    sw = shown_widths(app.list)
    # Name narrower by about half (the next columns then in view in a list half the window wide)
    ok = header_drag(app.list, sw[0] - 2, max(sw[0] // 2, 90))
    if ok:
        check('both lists on one folder: a column resized in one is so in the other',
              wait_for(lambda: shown_widths(app.list) == shown_widths(list2) and shown_widths(app.list) != sw, 3),
              (sw, shown_widths(app.list), shown_widths(list2)), needs=MOUSE)
        # (the second column narrowed too: the third's header then in view, to be moved)
        ok = len(sw) >= 3 and header_drag(app.list, sum(shown_widths(app.list)[:2]) - 2, shown_widths(app.list)[0] + 70)
        o, sw = column_order(app.list), shown_widths(app.list)
        ok = ok and header_drag(app.list, sw[0] + sw[1] + min(sw[2], 120) // 2, sw[0] + 8)
        if ok:
            check('... a column moved in one is so in the other',
                  wait_for(lambda: column_order(app.list) == column_order(list2) and column_order(app.list) != o, 3),
                  (o, column_order(app.list), column_order(list2)), needs=MOUSE)
            o, sw = column_order(app.list), shown_widths(app.list)
            ok = header_drag(app.list, sw[0] + sw[1] // 2, 4)
            check('... a column dropped before Name is refused', ok and column_order(app.list) == o,
                  (o, column_order(app.list)), needs=MOUSE)
            d2 = shown_widths(list2)
            ok = header_drag(list2, d2[0] - 2, d2[0] - 19)
            check('... a resize in the other list keeps the first one\'s order and widths',
                  ok and wait_for(lambda: shown_widths(app.list) == shown_widths(list2)
                                  and column_order(app.list) == column_order(list2) == o, 3),
                  (shown_widths(app.list), shown_widths(list2), column_order(app.list), column_order(list2), o), needs=MOUSE)
    if not ok:
        skip('both lists on one folder: columns kept in step', 'the header is covered', needs=MOUSE)
    lp = caption_point(app.list)                                       # (a press on the second list's
    u.PostMessageW(app.hwnd, 0x0201, 1, lp); u.PostMessageW(app.hwnd, 0x0202, 0, lp)     # header made it active)
    wait_for(lambda: focused() == app.list, 3)
    app.command(IDM['BACK'])
else:
    check('both lists on one folder', False, (app.item_count(), count2()))
check('... Back: the first list on its own folder again', wait_for(lambda: app.item_count() == n_data, 5),
      (app.item_count(), n_data))
# a column is as wide in every folder: set in one, the other list (another folder) and a
# folder further in show it so (each folder's own widths once differed a little: "drift")
w_name = column_widths(app.list)[0]
if header_drag(app.list, w_name - 2, w_name + 22):
    w_set = column_widths(app.list)[0]
    check('a column set in one folder is as wide in the other list\'s folder',
          w_set != w_name and wait_for(lambda: column_widths(list2)[0] == w_set, 3),
          (w_name, w_set, column_widths(list2)[0]), needs=MOUSE)
    app.go(os.path.join(data, 'sub'))
    check('... and in a folder further in', wait_for(lambda: app.title().startswith('sub'), 3)
          and column_widths(app.list)[0] == w_set, (app.title(), column_widths(app.list)[0], w_set), needs=MOUSE)
    app.command(IDM['BACK'])
    check('... and back in its own folder', wait_for(lambda: app.item_count() == n_data, 5)
          and column_widths(app.list)[0] == w_set, (app.item_count(), column_widths(app.list)[0], w_set), needs=MOUSE)
else:
    skip('a column is as wide in every folder', 'the header is covered', needs=MOUSE)
u.SetCursorPos(pointer.x, pointer.y)
widths_before_restart = column_widths(app.list)
dual_before_restart = shown_widths(list2)

# the navigation pane scrolled away from the current folder: it comes back there after a restart
def tree_top():
    h = send(app.tree, 0x110A, 0x0005, 0)                            # TVGN_FIRSTVISIBLE
    return app.tree_item(h)[0] if h else None
for _ in range(6):
    send(app.tree, 0x0115, 0, 0)                                       # WM_VSCROLL SB_LINEUP
time.sleep(0.3)
top_before_restart = tree_top()

app.close()
check('exits cleanly after the second run', app.proc.returncode == 0, app.proc.returncode)
app = open_app(data, settings=ini)
app.wait_idle(2)
list2 = winauto.child_by_id(app.hwnd, R['IDC_LIST2'])
check('text size remembered after restart', row_h() == rows1, (row_h(), rows1))
check('the splitters are where they were after restart',
      wait_for(lambda: u.IsWindowVisible(list2) and splitter_edges() == edges1, 5), (edges1, splitter_edges()))
check('the column widths are as they were after restart',
      wait_for(lambda: column_widths(app.list) == widths_before_restart, 3),
      (widths_before_restart, column_widths(app.list)))
check('... and the second list\'s columns (set from both lists) too',
      wait_for(lambda: u.IsWindowVisible(list2) and shown_widths(list2) == dual_before_restart, 3),
      (dual_before_restart, shown_widths(list2)))
app.command(IDM['TEXT_RESET']); time.sleep(0.5)
check('Reset text size', row_h() == rows0, (row_h(), rows0))
check('the sort order is remembered after restart', wait_for(lambda: app.item_text(0) == first_desc, 3),
      (app.item_text(0), first_desc))
check('the dual-pane layout and its folders are remembered after restart',
      wait_for(lambda: u.IsWindowVisible(list2) and count2() == len(os.listdir(dual)), 5),
      (u.IsWindowVisible(list2), count2()))
check("the tab's navigation pane is remembered after restart (the folder open)",
      wait_for(lambda: tree_shows('sub'), 5))
check('... and scrolled where it was', wait_for(lambda: tree_top() == top_before_restart, 5),
      (tree_top(), top_before_restart))
app.command(IDM['DUALPANE'])
check('Dual pane off: one list again', wait_for(lambda: not u.IsWindowVisible(list2), 3))
app.close()

# Default file manager: folders opened anywhere in Windows open here. Its registry keys go to a
# key of the test's own under HKCU (EXPLORERPLUS_TEST_REGISTRY), where the shell never looks.
# Settings of its own.
import winreg
HKCU = winreg.HKEY_CURRENT_USER
sandbox = r'Software\ExplorerPlusTest\smoke-%d' % os.getpid()
def reg_delete_tree(path):
    try:
        with winreg.OpenKey(HKCU, path) as k:
            subs = [winreg.EnumKey(k, i) for i in range(winreg.QueryInfoKey(k)[0])]
        for s in subs:
            reg_delete_tree(path + '\\' + s)
        winreg.DeleteKey(HKCU, path)
    except OSError:
        pass
def reg_sandbox_cleanup():
    reg_delete_tree(sandbox)
    try:
        winreg.DeleteKey(HKCU, r'Software\ExplorerPlusTest')          # (when no other run's is in it)
    except OSError:
        pass
atexit.register(reg_sandbox_cleanup)
def reg_value(key, name=''):
    try:
        with winreg.OpenKey(HKCU, sandbox + '\\' + key) as k:
            return winreg.QueryValueEx(k, name)[0]
    except OSError:
        return None
def reg_contents(path=''):
    """(keys, values) under the test key, relative to it."""
    keys, values = [], []
    try:
        with winreg.OpenKey(HKCU, sandbox + ('\\' + path if path else '')) as k:
            nk, nv, _ = winreg.QueryInfoKey(k)
            values = [(path, winreg.EnumValue(k, i)[0]) for i in range(nv)]
            subs = [winreg.EnumKey(k, i) for i in range(nk)]
    except OSError:
        return keys, values
    for s in subs:
        p = path + '\\' + s if path else s
        keys.append(p)
        sk, sv = reg_contents(p)
        keys += sk
        values += sv
    return keys, values
FOLDER_CMDS = [r'Software\Classes\%s\shell\%s\command' % (t, v) for t in ('Directory', 'Drive') for v in ('open', 'explore')]
WIN_E = r'Software\Classes\CLSID\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\shell\OpenNewWindow\command'
def same_exe(cmd, want):
    return bool(cmd) and cmd.lower() == want.lower()
ini_folders = ini + '.folders'
if os.path.exists(ini_folders):
    os.remove(ini_folders)
reg_delete_tree(sandbox)
def folders_app(*args):
    os.environ['EXPLORERPLUS_TEST_REGISTRY'] = sandbox
    try:
        return open_app(*args, settings=ini_folders)
    finally:
        del os.environ['EXPLORERPLUS_TEST_REGISTRY']
app = folders_app(data)
app.wait_idle(1.5)
def folders_dialog():
    return next((h for h in dialogs() if text(h) == 'Default file manager'), None)
u.PostMessageW(app.hwnd, 0x0111, IDM['TOOLS_MENU'], 0)
fly = app.flyout() if wait_for(lambda: app.flyout() is not None, 5) else None
entries = app.flyout_entries(fly) if fly else []
check('"..." offers Default file manager', 'Default file manager' in entries, entries)
if fly:
    u.PostMessageW(fly, 0x0102, ord('m'), 0)                         # "Default file &manager"
dlg = folders_dialog() if wait_for(lambda: folders_dialog() is not None, 5) else None
check('Default file manager asks before it changes anything', dlg and reg_contents()[1] == [], reg_contents())
if dlg:
    u.PostMessageW(dlg, 0x0111, 1, 0)                                 # OK
cmd = '"%s" "%%1"' % exe
wait_for(lambda: reg_value(r'Software\ExplorerPlus\Folders', 'Command'), 5)
got = [reg_value(k) for k in FOLDER_CMDS]
check('turned on: folders and drives open with Explorer Plus', all(same_exe(c, cmd) for c in got) and
      all(reg_value(k, 'DelegateExecute') == '' for k in FOLDER_CMDS) and
      reg_value(r'Software\Classes\Directory\shell') == 'open' and reg_value(r'Software\Classes\Drive\shell') == 'open', got)
check('... Win+E too', same_exe(reg_value(WIN_E), '"%s"' % exe), reg_value(WIN_E))
check('... Folder left alone (Control Panel, Recycle Bin stay File Explorer\'s), Explore not in menus',
      not any(k.startswith(r'Software\Classes\Folder') for k in reg_contents()[0]) and
      reg_value(r'Software\Classes\Directory\shell\explore', 'ProgrammaticAccessOnly') == '', reg_contents()[0])
# the exe moved (a new version unzipped elsewhere): the next start points it all at itself
gone = os.path.join(work, 'moved', 'explorer-plus.exe')
for k in FOLDER_CMDS + [WIN_E, r'Software\ExplorerPlus\Folders']:
    name = 'Command' if k.endswith('Folders') else ''
    v = reg_value(k, name)
    if v:
        with winreg.OpenKey(HKCU, sandbox + '\\' + k, 0, winreg.KEY_SET_VALUE) as hk:
            winreg.SetValueEx(hk, name, 0, winreg.REG_SZ, v.lower().replace(exe.lower(), gone))
app2 = folders_app('--new-window', data)
check('an exe moved since: the folders open with this one',
      wait_for(lambda: all(same_exe(reg_value(k), cmd) for k in FOLDER_CMDS) and same_exe(reg_value(WIN_E), '"%s"' % exe), 8),
      [reg_value(k) for k in FOLDER_CMDS + [WIN_E]])
app2.close()
# a folder opened (from Windows, or the command line) while the window is open: a tab there
app.go(os.path.join(data, '.dotdir'))
app.go(data)                                                         # (the tab's Back: .dotdir)
before = set(winauto.windows_of_class('ExplorerPlusMainWnd'))
started = subprocess.Popen([exe, os.path.join(data, 'sub')], env=dict(os.environ, EXPLORERPLUS_SETTINGS=ini_folders))
check('a folder started while the window is open is a tab there, not another window',
      wait_for(lambda: started.poll() is not None, 10) and started.returncode == 0 and
      wait_for(lambda: app.title().startswith('sub'), 5) and set(winauto.windows_of_class('ExplorerPlusMainWnd')) == before,
      (started.poll(), app.title()))
started = subprocess.Popen([exe, data], env=dict(os.environ, EXPLORERPLUS_SETTINGS=ini_folders))
check('... one already open: back to its tab', wait_for(lambda: started.poll() is not None, 10) and
      wait_for(lambda: 'testdata' in app.title(), 5) and set(winauto.windows_of_class('ExplorerPlusMainWnd')) == before,
      (started.poll(), app.title()))
app.command(IDM['BACK'])
check('... the same tab, its history with it', wait_for(lambda: app.title().startswith('.dotdir'), 3), app.title())
u.PostMessageW(app.hwnd, 0x0111, R['IDM_DEFAULT_FOLDERS'], 0)                 # off: nothing asked
wait_for(lambda: reg_value(r'Software\ExplorerPlus\Folders', 'Command') is None, 5)
keys, values = reg_contents()
check('turned off: nothing of it left', values == [] and set(keys) <= {'Software', r'Software\Classes'} and
      folders_dialog() is None, (keys, values))
app.close()
check('exits cleanly after Default file manager', app.proc.returncode == 0, app.proc.returncode)
reg_sandbox_cleanup()

# the media player: Play / Queue in Explorer Plus in the compact menu, the player window and its
# queue. Whether anything is heard isn't checked (a runner may have no audio device, or no
# Media Foundation at all): the state is printed only. Settings of its own.
import wave, zlib
media = os.path.join(data, 'media')
os.makedirs(media)
for n, secs in (('one.wav', 2), ('two.wav', 1)):
    with wave.open(os.path.join(media, n), 'wb') as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000)
        w.writeframes(bytes(2 * 8000 * secs))
with open(os.path.join(media, 'notes.txt'), 'w') as f:
    f.write('not media')
ini_player = ini + '.player'
if os.path.exists(ini_player):
    os.remove(ini_player)
queues_ini = os.path.join(os.path.dirname(ini_player), 'Player', 'queues.ini')   # (the queues kept, a run before)
if os.path.exists(queues_ini):
    os.remove(queues_ini)
# extensions shown, as in the main settings above: a fresh image hides them, and then the
# list's names would be "one", not "one.wav"
with open(ini_player, 'w', encoding='utf-16') as f:
    f.write('[prefs]\nshowExtensions=1\n')
app = open_app(media, settings=ini_player)
app.wait_idle(2)
def player():
    return next((h for h in winauto.top_windows(app.proc.pid) if cls(h).startswith('ExplorerPlusPlayer')
                 and u.IsWindowVisible(h)), None)
def queue_rows():
    p = player()
    q = next((c for c in children(p) if cls(c) == 'SysListView32'), None) if p else None
    return send(q, 0x1004, 0, 0) if q else -1                         # LVM_GETITEMCOUNT
def player_state():
    p = player()
    b = next((c for c in children(p) if cls(c) == 'ExplorerPlusPlayerBar'), None) if p else None
    return text(b) if b else None
def media_entry(name, entry):
    """Choose `entry` in the compact menu of `name` by keyboard; the menu's entries."""
    idx = app.select_name(name)
    # (a name not in the list opens the folder's menu instead, and the checks would pass vacuously)
    check('"%s" is in the list' % name, idx >= 0, idx)
    fly = app.open_context_flyout()
    stops = [s for s in app.flyout_entries(fly) if s != '-'] if fly else []
    if entry and entry in stops:
        for _ in range(stops.index(entry) + 1):
            u.PostMessageW(fly, WM_KEYDOWN, 0x28, 0)                    # Down
        u.PostMessageW(fly, WM_KEYDOWN, 0x0D, 0)                        # Enter
    else:
        app.close_menus()
    return stops
PLAY, QUEUE = 'Play in Explorer Plus', 'Queue in Explorer Plus'   # (never a media app's own "Play")
entries = media_entry('notes.txt', None)
check('no Play for a file that isn\'t media', entries and PLAY not in entries, entries)
# Edit in Explorer Plus on any file; one that isn't text (a silent WAV: zeros): the Notepad comes
# up and says so (its box was once owned by the window still cloaked: both unseen, the app stuck)
def shown(pred):
    for h in winauto.top_windows(app.proc.pid):
        v = ctypes.c_uint(0)
        ctypes.windll.dwmapi.DwmGetWindowAttribute(h, 14, ctypes.byref(v), 4)     # DWMWA_CLOAKED
        if pred(h) and u.IsWindowVisible(h) and not v.value:
            return h
notepad_wnd = lambda: shown(lambda h: 'Notepad' in cls(h))
msg_box = lambda: shown(lambda h: cls(h) == '#32770')
entries = media_entry('one.wav', 'Edit in Explorer Plus')
check('Edit in Explorer Plus on a file that isn\'t text: the Notepad and its box are on screen',
      'Edit in Explorer Plus' in entries and wait_for(lambda: notepad_wnd() and msg_box(), 5), (entries, notepad_wnd(), msg_box()))
box = msg_box()
ok = next((c for c in children(box) if text(c) == 'OK'), None) if box else None
if ok:
    u.PostMessageW(ok, 0x00F5, 0, 0)                                       # BM_CLICK
if notepad_wnd():
    wait_for(lambda: msg_box() is None, 3)
    u.PostMessageW(notepad_wnd(), 0x0010, 0, 0)                            # WM_CLOSE
check('...and both close', wait_for(lambda: notepad_wnd() is None and msg_box() is None, 5), (notepad_wnd(), msg_box()))
entries = media_entry('one.wav', PLAY)
check('the compact menu of a sound file offers Play / Queue in Explorer Plus',
      PLAY in entries and QUEUE in entries, entries)
check('Play opens the player with the file in its queue', wait_for(lambda: queue_rows() == 1, 5), queue_rows())
print('     player: %s' % player_state())
# its taskbar button tells it's the player: the player's icon, not the file windows' one
p = player()
pi = class_icon(p) if p else None
psz = icon_size(pi)
if pi:
    ppx = winauto.icon_pixels(pi, psz)
    d_player = winauto.pixel_distance(ppx, winauto.icon_pixels(exe_icon(psz, 2), psz))
    d_app = winauto.pixel_distance(ppx, winauto.icon_pixels(exe_icon(psz, 1), psz))
    check('the player\'s window has the player icon', d_player < 8 and d_player < d_app, (round(d_player, 1), round(d_app, 1)))
else:
    check('the player\'s window has the player icon', False, pi)
media_entry('two.wav', QUEUE)
check('Queue appends to it', wait_for(lambda: queue_rows() == 2, 5), queue_rows())
app.go(data)
entries = media_entry('sub', None)
check('a folder without media offers no Play', entries and PLAY not in entries, entries)
entries = media_entry('media', QUEUE)
check('a folder with media offers Queue: its files join the queue',
      QUEUE in entries and wait_for(lambda: queue_rows() == 4, 5), (entries, queue_rows()))
# visualizations: V the next one after the spectrogram, in a window of its own over the sound's
# panel (drawn on the GPU; without one Windows' software renderer); the choice remembered
def vis_shown():
    p = player()
    v = next((c for c in children(p) if cls(c) == 'ExplorerPlusVisual'), None) if p else None
    return bool(v and u.IsWindowVisible(v))
p = player()
if p:
    u.PostMessageW(p, WM_KEYDOWN, 0x56, 0)                                 # V
    u.PostMessageW(p, 0x0101, 0x56, 0xC0000000)
check('V shows a visualization over the sound\'s panel', wait_for(vis_shown, 5), player_state(), needs=SOUND)
# pictures: View in Explorer Plus shows the folder's pictures from the one chosen; Right: the next
pics = os.path.join(data, 'pics')
os.makedirs(pics)
def tiny_png(path, rgb):
    raw = b''.join(b'\0' + bytes(rgb) * 8 for _ in range(8))
    def chunk(tag, d):
        return struct.pack('>I', len(d)) + tag + d + struct.pack('>I', zlib.crc32(tag + d) & 0xFFFFFFFF)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 8, 8, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b''))
for n, rgb in (('a.png', (200, 0, 0)), ('b.png', (0, 200, 0)), ('c.png', (0, 0, 200))):
    tiny_png(os.path.join(pics, n), rgb)
with open(os.path.join(pics, 'readme.txt'), 'w') as f:
    f.write('not a picture')
app.go(pics)
app.wait_idle(2)
VIEW = 'View in Explorer Plus'
entries = media_entry('b.png', VIEW)
check('the compact menu of a picture offers View / Queue in Explorer Plus', VIEW in entries and QUEUE in entries, entries)
check('View shows the folder\'s pictures from the one chosen',
      wait_for(lambda: queue_rows() == 3 and (player_state() or '').startswith('Picture') and '2 of 3' in player_state(), 5),
      (queue_rows(), player_state()), needs=SOUND)
check('a picture hides the visualization', wait_for(lambda: not vis_shown(), 5), needs=SOUND)
p = player()
if p:
    u.PostMessageW(p, WM_KEYDOWN, 0x27, 0)                                 # Right
    u.PostMessageW(p, 0x0101, 0x27, 0xC0000000)
check('Right shows the next picture', wait_for(lambda: '3 of 3' in (player_state() or ''), 5), player_state(), needs=SOUND)
p = player()
if p:
    u.PostMessageW(p, 0x0010, 0, 0)                                      # WM_CLOSE
check('the player closes, the app stays', wait_for(lambda: player() is None, 5) and app.proc.poll() is None)

# the picture editor: Edit picture in the compact menu; Resize (its dialog: pixels or percent,
# the aspect ratio kept) written by Save, undone as one step; Open brings another picture up in
# an editor of its own. Its toolbar's commands come as WM_COMMAND (IDM_EDITOR_*).
def editors():
    return [h for h in winauto.top_windows(app.proc.pid) if cls(h) == 'ExplorerPlusEditor' and u.IsWindowVisible(h)]
def editor_titled(name):
    return next((h for h in editors() if text(h).lstrip('*').startswith(name + ' - ')), None)
def png_size(path):
    with open(path, 'rb') as f:
        head = f.read(24)
    return struct.unpack('>II', head[16:24]) if head[12:16] == b'IHDR' else None
def editor_cmd(h, name):
    u.PostMessageW(h, 0x0111, R[name], 0)                                  # WM_COMMAND
a_png = os.path.join(pics, 'a.png')
entries = media_entry('a.png', 'Edit picture')
ed = wait_for(lambda: editor_titled('a.png'), 5) and editor_titled('a.png')
check('Edit picture opens the picture editor', 'Edit picture' in entries and ed, (entries, [text(h) for h in editors()]))
if ed:
    editor_cmd(ed, 'IDM_EDITOR_RESIZE')
    rs = wait_for(lambda: shown(lambda h: cls(h) == 'ExplorerPlusResize'), 5) and shown(lambda h: cls(h) == 'ExplorerPlusResize')
    wbox, hbox = (winauto.child_by_id(rs, i) for i in (103, 104)) if rs else (None, None)
    check('Resize shows the picture\'s size', rs and text(wbox) == '8' and text(hbox) == '8',
          (rs, wbox and text(wbox), hbox and text(hbox)))
    if rs:
        # (closed under its dialog, the editor once went while the dialog still used it)
        u.PostMessageW(ed, 0x0010, 0, 0)                                   # WM_CLOSE
        time.sleep(0.5)
        check('...the editor stays while its Resize dialog is up', u.IsWindow(ed) and u.IsWindow(rs) and app.proc.poll() is None)
        buf = ctypes.create_unicode_buffer('20')
        send(wbox, WM_SETTEXT, 0, ctypes.addressof(buf))
        check('...the height follows the width (the aspect ratio kept)', text(hbox) == '20', text(hbox))
        send(winauto.child_by_id(rs, 102), 0x00F5, 0, 0)                   # BM_CLICK: Percent
        check('...Percent shows the same size in percent', (text(wbox), text(hbox)) == ('250', '250'),
              (text(wbox), text(hbox)))
        buf = ctypes.create_unicode_buffer('200')
        send(wbox, WM_SETTEXT, 0, ctypes.addressof(buf))
        u.PostMessageW(winauto.child_by_id(rs, 1), 0x00F5, 0, 0)          # OK
    check('...OK closes it, the picture changed', wait_for(lambda: not shown(lambda h: cls(h) == 'ExplorerPlusResize')
                                                         and text(ed).startswith('*a.png'), 5), text(ed))
    editor_cmd(ed, 'IDM_EDITOR_SAVE')
    check('Save writes the picture at its new size',
          wait_for(lambda: not text(ed).startswith('*') and png_size(a_png) == (16, 16), 5), (text(ed), png_size(a_png)))
    editor_cmd(ed, 'IDM_EDITOR_UNDO')
    wait_for(lambda: text(ed).startswith('*'), 3)
    editor_cmd(ed, 'IDM_EDITOR_SAVE')
    check('Undo takes the resize back (saved: its own size again)',
          wait_for(lambda: not text(ed).startswith('*') and png_size(a_png) == (8, 8), 5), (text(ed), png_size(a_png)))
    # Open: the Open dialog, its file name box given c.png
    editor_cmd(ed, 'IDM_EDITOR_OPEN')
    od = wait_for(lambda: shown(lambda h: cls(h) == '#32770' and text(h) == 'Open picture'), 15) and \
        shown(lambda h: cls(h) == '#32770' and text(h) == 'Open picture')
    name_box = next((c for c in children(od) if cls(c) == 'Edit' and u.GetDlgCtrlID(c) == 1148), None) if od else None
    check('Open shows the Open dialog', od and name_box, (od, name_box))
    if name_box:
        buf = ctypes.create_unicode_buffer(os.path.join(pics, 'c.png'))
        send(name_box, WM_SETTEXT, 0, ctypes.addressof(buf))
        u.PostMessageW(winauto.child_by_id(od, 1), 0x00F5, 0, 0)          # Open
    elif od:
        u.PostMessageW(od, 0x0010, 0, 0)
    check('...the picture chosen opens in an editor of its own',
          wait_for(lambda: editor_titled('c.png') and editor_titled('a.png'), 10), [text(h) for h in editors()])
for h in editors():
    u.PostMessageW(h, 0x0010, 0, 0)                                        # WM_CLOSE (saved: nothing asked)
check('...the editors close, the app stays', wait_for(lambda: not editors(), 5) and app.proc.poll() is None,
      [text(h) for h in editors()])
app.close()
check('exits cleanly after the player', app.proc.returncode == 0, app.proc.returncode)
raw = open(ini_player, 'rb').read() if os.path.exists(ini_player) else b''
saved = raw.decode('utf-16', 'replace') if raw[:2] == b'\xff\xfe' else raw.decode('utf-8', 'replace')
check('the player\'s place is saved', 'playerW=' in saved)
check('the visualization chosen is remembered', 'playerVisual=1' in saved)
kept = open(queues_ini, 'rb').read().decode('utf-16', 'replace') if os.path.exists(queues_ini) else ''
sound_queue, separator, picture_queue = kept.partition('[queue2]')
def kept_paths(section):
    pairs = (line.split('=', 1) for line in section.splitlines() if '=' in line)
    return [os.path.basename(value.split('\t', 1)[0]) for key, value in pairs if key.isdigit()]
# (View, as Play, opens a temporary tab: not kept unless the user keeps it)
check('View starts a temporary tab and preserves the earlier queue',
      not separator and '[queue1]' in sound_queue
      and sorted(kept_paths(sound_queue)) == ['one.wav', 'one.wav', 'two.wav', 'two.wav'],
      kept[:800])

failed = [c for c in results if not c['ok'] and not c['needs']]
warned = [c for c in results if not c['ok'] and c['needs']]
if failed and os.path.exists(events):
    keys = ('process.start', 'nav.', 'tree.delete', 'tree.rename', 'tree.select', 'watch.full', 'watch.dir', 'enum.start')
    print('\nevents (%s):' % events)
    with open(events, encoding='utf-8-sig', errors='replace') as f:
        for line in f:
            if any(k in line for k in keys):
                print('  ' + line.rstrip())
print('\n%d/%d passed' % (len(results) - len(failed) - len(warned), len(results)))
for c in failed + warned:
    print('  %s %s' % ('WARN' if c['needs'] else 'FAIL', c['name']) + (' (needs %s)' % c['needs'] if c['needs'] else ''))
outcome['finished'] = True
sys.exit(1 if failed else 0)
