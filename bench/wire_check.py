#!/usr/bin/env python3
# P4: SegVault contro MariaDB sul protocollo MySQL (righe JSON di bench_wire --json), come rapporto per scenario.
# Il rapporto (SegVault / MariaDB, più alto = meglio) regge le macchine diverse della CI meglio dei valori assoluti.
#   wire_check.py SV.jsonl MARIA.jsonl [--baseline F] [--tolerance 0.15] [--save F]
# Stampa una tabella markdown; con --baseline esce con 1 se un rapporto scende oltre la tolleranza (file assente: passa).
import json, os, sys


def load(path):
    out = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line.startswith("{"):
                r = json.loads(line)
                out[r["name"]] = r
    return out


def ratios(sv, ma):
    return {n: sv[n]["value"] / ma[n]["value"] for n in sv if n in ma and ma[n]["value"] > 0}


def check(cur, base, tol):
    """scenari il cui rapporto è sceso oltre tol rispetto a base"""
    return [n for n in cur if n in base and cur[n] < base[n] * (1 - tol)]


def main(argv):
    args, opts = [], {}
    it = iter(argv)
    for a in it:
        if a.startswith("--"):
            opts[a] = next(it)
        else:
            args.append(a)
    sv, ma = load(args[0]), load(args[1])
    cur = ratios(sv, ma)
    tol = float(opts.get("--tolerance", "0.15"))
    base = {}
    if "--baseline" in opts and os.path.exists(opts["--baseline"]):
        with open(opts["--baseline"]) as f:
            base = json.load(f)
    print("| scenario | unit | SegVault | MariaDB | ratio | baseline |")
    print("|---|---|---:|---:|---:|---:|")
    for n in sorted(cur):
        b = f"{base[n]:.2f}" if n in base else "-"
        print(f"| {n} | {sv[n]['unit']} | {sv[n]['value']:.0f} | {ma[n]['value']:.0f} | {cur[n]:.2f} | {b} |")
    if "--save" in opts:
        with open(opts["--save"], "w") as f:
            json.dump({n: round(v, 3) for n, v in sorted(cur.items())}, f, indent=1)
            f.write("\n")
    bad = check(cur, base, tol)
    for n in bad:
        print(f"\nREGRESSION {n}: ratio {cur[n]:.2f} < baseline {base[n]:.2f} - {tol:.0%}")
    return 1 if bad else 0


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--self-test":
        assert check({"a": 0.84, "b": 1.0}, {"a": 1.0, "b": 1.0, "c": 2.0}, 0.15) == ["a"]
        assert check({"a": 0.86}, {"a": 1.0}, 0.15) == []
        print("ok")
        sys.exit(0)
    sys.exit(main(sys.argv[1:]))
