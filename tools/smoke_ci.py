"""The smoke test as the build on GitHub runs it. Usage: python -I tools/smoke_ci.py <exe> <workdir>

Runs tools/smoke_test.py, and once more when a check that blocks a release failed. Exit code 1
only for such a check that passed in neither run (one never reached counts as not passed). The
checks that only warn (smoke_test.py: `needs`) never fail the build. What failed or warned goes
to the top of the build's page (GITHUB_STEP_SUMMARY and an annotation), with the details.
Each run has a folder of its own, <workdir>/run1 and run2: the first one's screenshots stay.
"""
import html, json, os, subprocess, sys

SMOKE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'smoke_test.py')
RUNS = 2
RUN_SECONDS = '360'                          # one run (about 3 minutes on a runner); both fit the step's timeout
TO_THE_END = 'the test runs to its end'


def run_once(exe, folder):
    """The checks of one run: [{name, ok, detail, needs}], whether it got to its end the last."""
    path = os.path.join(folder, 'shots', 'results.json')
    if os.path.exists(path):
        os.remove(path)                      # (an earlier run's never stands for this one)
    env = dict(os.environ)
    env.setdefault('SMOKE_DEADLINE', RUN_SECONDS)
    code = subprocess.run([sys.executable, '-I', '-u', SMOKE, exe, folder], env=env).returncode
    try:
        with open(path, encoding='utf-8') as f:
            got = json.load(f)
    except (OSError, ValueError):
        got = dict(finished=False, error='it left no results', checks=[])
    checks = got['checks']
    # a run that ends badly without a failed check to show for it is a failure too
    good = got['finished'] and (code == 0 or any(not c['ok'] and not c['needs'] for c in checks))
    why = '' if good else '%s (exit code %d)' % (got['error'] or 'it stopped early', code)
    return checks + [dict(name=TO_THE_END, ok=good, detail=why, needs=None)]


def judge(runs):
    """(failed, warned, unsteady): checks that block and passed in no run, checks that only warn
    and passed in no run, and checks that failed in one run and passed in another. Each is
    (name, detail of the last failure, needs)."""
    seen = {}                                # name -> [needs, passed in some run, last failure's detail or None]
    for checks in runs:
        now = {}                             # (a name can come more than once in a run: all of them count)
        for c in checks:
            ok, detail = now.get(c['name'], (True, None))[:2]
            now[c['name']] = (ok and c['ok'], detail if c['ok'] else c['detail'], c['needs'])
        for name, (ok, detail, needs) in now.items():
            s = seen.setdefault(name, [needs, False, None])
            s[1] = s[1] or ok
            if not ok:
                s[2] = detail or ''
    bad = [(n, detail, needs, passed) for n, (needs, passed, detail) in seen.items() if detail is not None]
    return ([b[:3] for b in bad if not b[3] and not b[2]],
            [b[:3] for b in bad if not b[3] and b[2]],
            [b[:3] for b in bad if b[3]])


def summary(failed, warned, unsteady, runs):
    """(headline, Markdown for the build's page)"""
    def count(n, what):
        return '%d %s%s' % (n, what, '' if n == 1 else 's')
    if failed:
        head = 'Smoke test failed: %s in %s' % (count(len(failed), 'check'), count(runs, 'run'))
    else:
        head = 'Smoke test passed' + (' on the second run' if runs > 1 else '')
        if warned:
            head += ', ' + count(len(warned), 'warning')
    out = ['### ' + head, '']
    rows = [('Failed', *x) for x in failed] + [('Warning', *x) for x in warned] + [('Failed once', *x) for x in unsteady]
    if rows:
        out += ['| | Check | Details |', '|---|---|---|']
        for kind, name, detail, needs in rows:
            if needs:
                kind += ' (needs %s)' % needs
            name = html.escape(' '.join(name.split()), quote=False).replace('|', '\\|')
            detail = ' '.join(detail.split()).replace('`', "'").replace('|', '\\|')
            if len(detail) > 300:
                detail = detail[:300].rstrip('\\') + '...'
            out.append('| %s | %s | %s |' % (kind, name, '`%s`' % detail if detail else ''))
        out.append('')
        if warned or unsteady:
            out += ['Warnings and checks that failed once don\'t hold a release back.', '']
        out += ['Screenshots and each run\'s event log: the `smoke-shots` artifact.', '']
    return head, '\n'.join(out)


def append_to(variable, s):
    path = os.environ.get(variable)
    if path:
        with open(path, 'a', encoding='utf-8') as f:
            f.write(s + '\n')


def main(exe, work):
    sys.stdout.reconfigure(errors='backslashreplace')
    runs = []
    for n in range(1, RUNS + 1):
        print('--- smoke test, run %d of at most %d' % (n, RUNS), flush=True)
        runs.append(run_once(exe, os.path.join(work, 'run%d' % n)))
        if not any(not c['ok'] and not c['needs'] for c in runs[-1]):
            break
    failed, warned, unsteady = judge(runs)
    head, page = summary(failed, warned, unsteady, len(runs))
    append_to('GITHUB_STEP_SUMMARY', page)
    if failed or warned or unsteady:
        append_to('GITHUB_OUTPUT', 'shots=true')
    print('\n' + head)
    for kind, rows in (('failed', failed), ('warning', warned), ('failed once', unsteady)):
        for name, detail, needs in rows:
            print('  %s: %s%s' % (kind, name, '  [%s]' % detail if detail else ''))
    if os.environ.get('GITHUB_ACTIONS') and (failed or warned or unsteady):
        names = '; '.join(x[0] for x in failed + warned + unsteady)
        line = (head + ': ' + names).replace('%', '%25').replace('\r', '%0D').replace('\n', '%0A')
        print('::%s title=Smoke test::%s' % ('error' if failed else 'warning', line))
    return 1 if failed else 0


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])))
