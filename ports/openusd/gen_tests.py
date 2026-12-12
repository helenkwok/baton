"""Turn the CTest files of a cross-built OpenUSD tree into a run list for the target.
usage: gen_tests.py BUILD_DIR HOST_INSTALL TARGET_ROOT > tests.json
Each entry: name, argv for testWrapper.py (paths moved from HOST_INSTALL to TARGET_ROOT/install)."""
import json, os, re, sys

build, host_install, root = sys.argv[1:4]
ADD = re.compile(r'^add_test\(\[=\[(.+?)\]=\] (.*)\)$')
ARG = re.compile(r'"((?:[^"\\]|\\.)*)"')
tests = []
for d, _, files in os.walk(build):
    if 'CTestTestfile.cmake' not in files:
        continue
    for line in open(os.path.join(d, 'CTestTestfile.cmake'), encoding='utf-8'):
        m = ADD.match(line.strip())
        if not m:
            continue
        args = ARG.findall(m.group(2))
        assert args[1].endswith('testWrapper.py'), args[:2]
        out = []
        for a in args[2:]:
            if a.startswith('--failures-dir='):
                a = f'--failures-dir={root}/failed/{m.group(1)}'
            a = a.replace(host_install, f'{root}/install')
            out.append(a)
        tests.append({'name': m.group(1), 'args': out})
tests.sort(key=lambda t: t['name'])
json.dump(tests, sys.stdout, indent=0)
print(f'{len(tests)} tests', file=sys.stderr)
