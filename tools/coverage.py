#!/usr/bin/env python3
"""T1: copertura delle righe di src/ dai .gcda di una build --coverage (make coverage), senza gcovr né lcov.

    tools/coverage.py build-cov                 rapporto per file, dal meno coperto
    tools/coverage.py build-cov --save FILE     scrive il baseline (percentuale per file e totale)
    tools/coverage.py build-cov --check FILE    esce con 1 se il totale scende di oltre 0,5 punti dal baseline
    tools/coverage.py build-cov --missed SRC    righe mai eseguite di un file (es. src/query/eval_mysql.c)

Una riga è coperta se un qualsiasi test l'ha eseguita (lo stesso .c compilato in più test si fonde).
"""
import json, os, subprocess, sys


def collect(root):
    gcdas = [os.path.join(d, f) for d, _, fs in os.walk(root) for f in fs if f.endswith('.gcda')]
    lines = {}  # file -> {riga: eseguita}
    for i in range(0, len(gcdas), 200):
        out = subprocess.run(['gcov', '-i', '-t'] + [os.path.relpath(g, root) for g in gcdas[i:i + 200]],
                             cwd=root, capture_output=True, text=True).stdout
        for doc in out.splitlines():
            for f in json.loads(doc)['files']:
                if not f['file'].startswith('src/'): continue
                seen = lines.setdefault(f['file'], {})
                for ln in f['lines']:
                    seen[ln['line_number']] = seen.get(ln['line_number'], False) or ln['count'] > 0
    return lines


def pct(hit, tot): return round(100.0 * hit / tot, 1) if tot else 100.0


def main():
    a = sys.argv[1:]
    root = a[0] if a and not a[0].startswith('--') else 'build-cov'
    lines = collect(root)
    if '--missed' in a:
        src = a[a.index('--missed') + 1]
        miss = sorted(n for n, ok in lines.get(src, {}).items() if not ok)
        runs = []  # intervalli consecutivi: 12-15 20 31-40
        for n in miss:
            if runs and n == runs[-1][1] + 1: runs[-1][1] = n
            else: runs.append([n, n])
        print(' '.join(f'{x}' if x == y else f'{x}-{y}' for x, y in runs) or 'tutto coperto')
        return
    cov = {f: (sum(v.values()), len(v)) for f, v in lines.items() if v}
    if not cov: sys.exit(f'{root}: nessun .gcda (prima make coverage)')
    hit, tot = sum(h for h, _ in cov.values()), sum(t for _, t in cov.values())
    for f, (h, t) in sorted(cov.items(), key=lambda kv: pct(*kv[1])):
        print(f'{pct(h, t):5.1f} %  {h:6d}/{t:<6d}  {f}')
    total = pct(hit, tot)
    print(f'totale: {total} % ({hit}/{tot} righe, {len(cov)} file)')
    if '--save' in a:
        json.dump({'total': total, 'files': {f: pct(*v) for f, v in sorted(cov.items())}},
                  open(a[a.index('--save') + 1], 'w'), indent=1)
    if '--check' in a:
        base = json.load(open(a[a.index('--check') + 1]))
        drops = [(f, p, pct(*cov[f])) for f, p in base['files'].items() if f in cov and pct(*cov[f]) < p - 5]
        for f, was, now in drops: print(f'giù: {f} {was} -> {now} %')
        if total < base['total'] - 0.5:
            sys.exit(f'copertura totale {total} % sotto il baseline {base["total"]} % (TODO.md T1)')


if __name__ == '__main__':
    main()
