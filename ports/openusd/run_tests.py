"""Run OpenUSD's registered tests on the target with its own testWrapper.py.
usage: run_tests.py ROOT [NAME-FILTER]   (ROOT holds install/, testWrapper.py, tests.json)
Writes ROOT/results.tsv (name, status, seconds) and one log per test in ROOT/logs/."""
import json, os, subprocess, sys, time

root = sys.argv[1]
flt = sys.argv[2] if len(sys.argv) > 2 else ''
tests = [t for t in json.load(open(os.path.join(root, 'tests.json'))) if flt in t['name']]
os.makedirs(os.path.join(root, 'logs'), exist_ok=True)
env = dict(os.environ)
env['LD_LIBRARY_PATH'] = os.path.join(root, 'install', 'lib')
env['PXR_CTEST_RUN_ID'] = 'qnx'
res = []
for t in tests:
    t0 = time.time()
    with open(os.path.join(root, 'logs', t['name'] + '.log'), 'w') as log:
        try:
            p = subprocess.run([sys.executable, os.path.join(root, 'testWrapper.py')] + t['args'],
                               stdout=log, stderr=subprocess.STDOUT, env=env, timeout=600,
                               cwd=root)
            st = 'pass' if p.returncode == 0 else f'FAIL({p.returncode})'
        except subprocess.TimeoutExpired:
            st = 'TIMEOUT'
    dt = time.time() - t0
    res.append((t['name'], st, dt))
    print(f'{st:10s} {dt:6.1f}s {t["name"]}', flush=True)
with open(os.path.join(root, 'results.tsv'), 'w') as f:
    for r in res:
        f.write(f'{r[0]}\t{r[1]}\t{r[2]:.1f}\n')
n = sum(1 for r in res if r[1] == 'pass')
print(f'{n} of {len(res)} passed')
