"""Run from a built checkout on Linux. All outputs go under build/."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
EXTC = ROOT / 'build/extc'
CASES = {
    'promote': ('5000000 20261013',
        'rounds=5000000 promoted=32768 walksum=1205267343 sum=22475419752 tailv=373\n'
        'table=65536 short=9 every=10 walkcap=8'),
    'sizeratio': ('80000000 20261013',
        'ops=80000000 kept=1024 livebytes=81920 sum=3199999960000000\n'
        'classes=4 sizes=32..128 slots=1024'),
    'chase': ('1048576 20261013 4000000',
        'nodes=1048576 edges=4194304 walk=4000000 churn=62500 sum=1987545638 tailv=990\n'
        'outdeg=4 cap=1048576 churn_every=256 churn=4'),
    'cycleratio': ('16000000 20261013 100',
        'groups=16000000 made=72857601 evicted=15999744 dropnodes=72856439 sum=36389349014\n'
        'f=100 window=256 kmin=3 kmax=6 rings=16000000'),
}


def memory():
    src = HERE / 'memory'
    sp.run(['javac', '-d', '.', *sorted(src.glob('*.java'))], check=True)
    for case, (args, expected) in CASES.items():
        print(case, flush=True)
        def source(ext):
            return src / (case + '.' + ext)
        sp.run([EXTC, 'build', '-O2', source('extc'), '-o', 'native'], check=True)
        sp.run(['g++', '-O2', '-std=c++17', '-D' + case.upper() + '_CAREFUL',
                source('cpp'), '-o', 'cpp'], check=True)
        sp.run(['rustc', '-O', '--edition=2021', '--cfg', 'careful',
                source('rs'), '-o', 'rust'], check=True)
        sp.run(['go', 'build', '-o', 'golang', source('go')], check=True)
        js = source('js').read_text().rstrip()
        if not js.endswith('main();'):
            raise ValueError('Missing JS entry point')
        Path('hot.js').write_text(js[:-7] + """
for (let round = 0; round < 4; ++round) {
    const start = process.hrtime.bigint();
    main();
    console.error("MS " + Number(process.hrtime.bigint() - start) / 1e6);
}
""")
        for lang, cmd in [('extC', ['./native']), ('C++', ['./cpp']), ('Rust', ['./rust']),
                          ('Go', ['./golang']), ('Java', ['java', '-cp', '.', 'Hot', case]),
                          ('Node.js', ['node', 'hot.js'])]:
            jit = lang in ('Java', 'Node.js')
            times, rss = [], []
            for i in range(1 if jit else 4):
                start = time.perf_counter()
                run = sp.run(['/usr/bin/time', '-f', '%M', '-o', 'rss', *cmd, *args.split()],
                             capture_output=True, text=True, check=True)
                elapsed = (time.perf_counter() - start) * 1000
                if run.stdout != (expected + '\n') * (4 if jit else 1):
                    raise ValueError((case, lang, run.stdout))
                if jit:
                    times = [float(x) for x in re.findall(r'^MS (\S+)', run.stderr, re.M)][1:]
                elif i:
                    times.append(elapsed)
                if jit or i:
                    rss.append(int(Path('rss').read_text()) / 1024)
            if len(times) != 3:
                raise ValueError(run.stderr)
            yield dict(case=case, lang=lang, ms=times, mib=rss)


def comptime():
    for n in (100, 10000, 100000, 1000000):
        print(n, flush=True)
        for ext in ('cpp', 'extc'):
            path = Path('fib.' + ext)
            path.write_text((HERE / 'comptime' / path).read_text().replace('fib(1000000)', f'fib({n})'))
        a, b = 0, 1
        for _ in range(n):
            a, b = b, (a+b) % (1 << 64)
        base = [EXTC, 'build', '-O2', 'fib.extc', '-o', 'fib']
        cmds = {'extC uncached': base + ['--no-comptime-cache'],
                'extC cached': base + ['--comptime-cache=cache']}
        for cc, flags in [('g++', ['-fconstexpr-loop-limit=1100000',
                                   '-fconstexpr-ops-limit=100000000']),
                          ('clang++', ['-fconstexpr-steps=10000000'])]:
            for kind in ('constexpr', 'consteval'):
                cmds[cc + ' ' + kind] = [cc, '-std=c++20', '-O2', '-DKIND=' + kind,
                                          *flags, 'fib.cpp', '-o', 'fib']
        times = {k: [] for k in cmds}
        for i in range(4):
            for lang in (list(cmds) if i % 2 == 0 else reversed(cmds)):
                start = time.perf_counter()
                sp.run(cmds[lang], check=True)
                elapsed = (time.perf_counter() - start) * 1000
                if sp.check_output(['./fib']).decode() != f'{a}\n':
                    raise ValueError((n, lang))
                if i:
                    times[lang].append(elapsed)
        for lang in cmds:
            yield dict(case=str(n), lang=lang, ms=times[lang])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('suite', choices=['comptime', 'memory'])
    suite = parser.parse_args().suite
    for key in list(os.environ):
        if key.startswith(('EXTC_', 'GOGC', 'GOMEMLIMIT', 'GOMAXPROCS', 'GODEBUG',
                           'NODE_OPTIONS', 'JAVA_TOOL_OPTIONS', '_JAVA_OPTIONS',
                           'JDK_JAVA_OPTIONS', 'JS_MODE')):
            del os.environ[key]
    os.environ['CC'] = 'gcc'
    out = Path(tempfile.mkdtemp(prefix=suite + '-', dir=ROOT / 'build'))
    print(out, flush=True)
    with tempfile.TemporaryDirectory(dir=out) as temp:
        os.chdir(temp)
        data = list(comptime() if suite == 'comptime' else memory())
        os.chdir(out)
    (out / (suite + '.json')).write_text(json.dumps(data, indent=2) + '\n')
    sp.run([sys.executable, HERE / "chart.py", out / (suite + ".json")], check=True)
