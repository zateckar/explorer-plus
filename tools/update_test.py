"""Update test for Explorer Plus. Usage: python -I tools/update_test.py <exe> <workdir>

A copy of the exe under <workdir> finds a newer release on a server of this script's
(127.0.0.1), downloads it, swaps itself and starts again. The "newer" exe is the same one
with another version number in its resource. Settings, tabs and folders are scratch ones;
the user's mouse and keyboard are never touched. Screenshots land in <workdir>/shots.
"""
import os, sys, time, json, subprocess, shutil, struct, hashlib, zipfile, threading, ctypes, ctypes.wintypes as W, atexit
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import winauto
from winauto import App, u, cls, text, top_windows, children, send, RES

exe, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
if os.path.isdir(work) and [n for n in os.listdir(work) if n not in ('app', 'data', 'shots', 'settings.ini', 'Sync')]:
    sys.exit('refusing to use %s as the scratch folder: give a new or empty folder' % work)
appdir, data, shots, ini = (os.path.join(work, n) for n in ('app', 'data', 'shots', 'settings.ini'))
for d in (appdir, data):
    shutil.rmtree(d, ignore_errors=True)
for d in (appdir, data, shots):
    os.makedirs(d, exist_ok=True)
if os.path.exists(ini):
    os.remove(ini)
target = os.path.join(appdir, 'explorer-plus.exe')
shutil.copy(exe, target)
with open(os.path.join(appdir, 'README.md'), 'w') as f:
    f.write("the user's own")

NEW = (2099, 1, 2, 3)
TAG = 'v%d.%d.%d.%d' % NEW
ZIP = 'explorer-plus-%d.%d.%d.%d-win-x64.zip' % NEW
new = bytearray(open(exe, 'rb').read())
at = new.index(struct.pack('<II', 0xFEEF04BD, 0x00010000))          # VS_FIXEDFILEINFO
struct.pack_into('<II', new, at + 8, NEW[0] << 16 | NEW[1], NEW[2] << 16 | NEW[3])
zpath = os.path.join(data, 'release.bin')
with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED) as z:
    z.writestr('explorer-plus.exe', bytes(new))
    z.writestr('README.md', 'ours')
    z.writestr('LICENSE', 'x')
blob = open(zpath, 'rb').read()
os.remove(zpath)
good = hashlib.sha256(blob).hexdigest()

mode = dict(digest='0' * 64, limited=False)      # (first: a checksum that doesn't match)
asked = []


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def answer(self, code, body=b'', **headers):
        self.send_response(code)
        for k, v in headers.items():
            self.send_header(k, v)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        asked.append(self.path)
        if self.path == '/api/releases/latest':
            if mode['limited']:
                return self.answer(403, b'{"message":"API rate limit exceeded"}')
            return self.answer(200, json.dumps(dict(
                tag_name=TAG, html_url=base + '/web/releases/tag/' + TAG,
                body='### Columns: one width per column in every folder\n\ntext\n\n### Passwords: review fixes\n',
                assets=[dict(name=ZIP, size=len(blob), digest='sha256:' + mode['digest'],
                             browser_download_url=base + '/web/releases/download/%s/%s' % (TAG, ZIP))])).encode())
        if self.path == '/web/releases/latest':
            return self.answer(302, Location=base + '/web/releases/tag/' + TAG)
        if self.path.endswith('/SHA256SUMS.txt'):
            return self.answer(200, ('%s  %s\n' % (good, ZIP)).encode())
        if self.path.endswith('/' + ZIP):
            return self.answer(302, Location=base + '/files/x')     # (as GitHub does)
        if self.path == '/files/x':
            return self.answer(200, blob)
        self.answer(404)


server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
base = 'http://127.0.0.1:%d' % server.server_port
threading.Thread(target=server.serve_forever, daemon=True).start()
os.environ.update(EXPLORERPLUS_TEST='1', EXPLORERPLUS_UPDATE_URL=base)

k = ctypes.WinDLL('kernel32')
k.OpenProcess.restype = W.HANDLE
k.OpenProcess.argtypes = [W.DWORD, W.BOOL, W.DWORD]
k.QueryFullProcessImageNameW.argtypes = [W.HANDLE, W.DWORD, W.LPWSTR, ctypes.POINTER(W.DWORD)]
k.TerminateProcess.argtypes = [W.HANDLE, W.UINT]
k.CloseHandle.argtypes = [W.HANDLE]


def ours(kill=False):
    """{pid: main window} of the processes run from the scratch folder (no others)."""
    out = {}
    for h in top_windows():
        if cls(h) != 'ExplorerPlusMainWnd':
            continue
        pid = W.DWORD()
        u.GetWindowThreadProcessId(h, ctypes.byref(pid))
        p = k.OpenProcess(0x1000 | (1 if kill else 0), False, pid.value)
        buf, n = ctypes.create_unicode_buffer(1024), W.DWORD(1024)
        if p and k.QueryFullProcessImageNameW(p, 0, buf, ctypes.byref(n)) and \
                os.path.normcase(os.path.dirname(buf.value)) == os.path.normcase(appdir):
            out[pid.value] = h
            if kill:
                k.TerminateProcess(p, 1)
        if p:
            k.CloseHandle(p)
    return out


def cleanup():
    for a in winauto.started:
        if a.proc.poll() is None:
            a.proc.kill()
    ours(kill=True)


def agent_cli(cmd):
    """One request to the sync agent of these scratch settings (never the user's own)."""
    return subprocess.run([target, '--sync-cli', cmd], env=dict(os.environ, EXPLORERPLUS_SETTINGS=ini),
                          stdout=subprocess.DEVNULL, timeout=60).returncode


atexit.register(lambda: agent_cli('quit'))
atexit.register(cleanup)
failed = 0


def check(name, ok, detail=''):
    global failed
    failed += not ok
    print(('PASS ' if ok else 'FAIL ') + name + ('  [%s]' % (detail,) if detail != '' else ''), flush=True)
    return ok


def wait(f, t=20):
    end = time.time() + t
    while time.time() < end:
        v = f()
        if v:
            return v
        time.sleep(0.1)
    return None


def navbar_width(h):
    r = W.RECT()
    u.GetWindowRect(u.FindWindowExW(h, None, 'ExplorerPlusNavBar', None), ctypes.byref(r))
    return r.right - r.left


def form(pid):
    return next((h for h in top_windows(pid) if cls(h) == 'ExplorerPlusSyncForm' and u.IsWindowVisible(h)), None)


def shot(h, name):
    class Shown:
        hwnd = h
    App.screenshot(Shown, os.path.join(shots, name + '.png'))


def usable(dlg, bid):
    b = u.GetDlgItem(dlg, bid)
    return b and u.IsWindowVisible(b) and u.IsWindowEnabled(b)


agent = subprocess.Popen([target, '--sync', '--headless'], env=dict(os.environ, EXPLORERPLUS_SETTINGS=ini))
check('a sync agent runs', wait(lambda: agent_cli('ping') == 0))
app = App(target, data, settings=ini)
before = navbar_width(app.hwnd)
check('the newer version is noticed', wait(lambda: navbar_width(app.hwnd) > before), asked)
check('nothing is downloaded unasked', not any(ZIP in p for p in asked))
shot(app.hwnd, 'main')
check('and kept in the settings', wait(lambda: '2099.1.2.3' in open(ini, encoding='utf-16').read()))

u.PostMessageW(app.hwnd, 0x0111, RES['IDM_UPDATE'], 0)
dlg = wait(lambda: form(app.proc.pid))
check('the update window offers it', dlg and wait(lambda: usable(dlg, 1)))
shot(dlg, 'offer')

# a download that isn't what the release says
u.PostMessageW(dlg, 0x0111, 1, 0)
wait(lambda: '/files/x' in asked)
time.sleep(0.5)
check('a wrong checksum: offered again, nothing changed', wait(lambda: usable(dlg, 1)) and sorted(os.listdir(appdir)) == ['README.md', 'explorer-plus.exe']
      and open(target, 'rb').read() == open(exe, 'rb').read(), os.listdir(appdir))
shot(dlg, 'refused')
u.PostMessageW(dlg, 0x0111, 2, 0)
check('the window closes', wait(lambda: not form(app.proc.pid)))

# GitHub's API limit reached: the release found through its page, the checksum in SHA256SUMS.txt
mode['limited'] = True
u.PostMessageW(app.hwnd, 0x0111, RES['IDM_UPDATE'], 0)
dlg = wait(lambda: form(app.proc.pid))
check('found without the API', dlg and wait(lambda: usable(dlg, 1)), asked[-2:])
u.PostMessageW(dlg, 0x0111, 1, 0)
try:
    app.proc.wait(30)
except Exception:
    shot(dlg, 'stuck')
check('the old version ends', app.proc.poll() == 0, app.proc.poll())
check('the old sync agent ended, a new one answers', agent.poll() is not None and agent_cli('ping') == 0, agent.poll())
check('the new exe is in place', open(target, 'rb').read() == bytes(new))
check("the user's README.md is left alone", open(os.path.join(appdir, 'README.md')).read() == "the user's own")
now = wait(ours)
check('the new version starts', now and app.proc.pid not in now)
if now:
    h = list(now.values())[0]
    def address():
        return [text(c) for c in children(u.GetDlgItem(h, RES['IDC_ADDRESS'])) if cls(c) == 'Edit']
    check('with the tab as it was', wait(lambda: data in address()), address())
    shot(h, 'after')
    check('the old exe is cleaned up', wait(lambda: sorted(os.listdir(appdir)) == ['README.md', 'explorer-plus.exe'], 15), os.listdir(appdir))
    u.PostMessageW(h, 0x0010, 0, 0)
    check('and it closes', wait(lambda: not ours()))
tmp = [n for n in os.listdir(os.environ['TEMP']) if n.startswith('explorer-plus-update-')]
check('no temporary files left', not tmp, tmp)
print('%s' % ('FAILED: %d' % failed if failed else 'all passed'))
sys.exit(1 if failed else 0)
