#!/usr/bin/env python3
"""Checks tests/test_decimal.c output with Python's decimal module and MySQL's rules (P1.9).

Each line is  op|a|b|k|result .  Expected values:
  + -   exact, scale = max(scale a, scale b)
  *     exact, scale = scale a + scale b (at most 30)
  /     rounded half away from zero to scale a + 4 (div_precision_increment); integer / integer stays a
        double in SegVault (printed with 15 significant digits), a deliberate difference from MySQL
  ROUND(a, k)   half away from zero to k digits
  <     1 or 0
  SUM   the exact sum of three DECIMAL(30, 8) values, scale 8
  % MOD remainder with the sign of the dividend (truncated division), scale = max(scale a, scale b); b = 0: NULL
  DIV   truncated quotient as an integer; outside 64 bits: the BIGINT error; b = 0: NULL
  FLOOR CEIL ABS CAST(a AS DECIMAL(40, k))   exact
"""
import sys
from decimal import Decimal, ROUND_HALF_UP, ROUND_FLOOR, ROUND_CEILING, getcontext

getcontext().prec = 200


def scale(t):
    return len(t.split(".")[1]) if "." in t else 0


def fixed(d, sc):
    q = d.quantize(Decimal(1).scaleb(-sc), rounding=ROUND_HALF_UP)
    s = format(q, "f")
    if s.startswith("-") and Decimal(s) == 0:
        s = s[1:]
    return s


INT64 = (-(1 << 63), (1 << 63) - 1)


def expected(op, a, b, k):
    A = Decimal(a)
    if op == "ROUND":                       # un intero resta intero (ROUND(150, 2) = 150), un decimale ha k cifre
        return a if "." not in a else fixed(A, k)
    if op == "SUM":
        vals = [Decimal(x) for x in [a] + b.split(";")]
        return fixed(sum(fixed_d(v, 8) for v in vals), 8)
    if op in ("FLOOR", "CEIL"):
        return str(int(A.to_integral_value(rounding=ROUND_FLOOR if op == "FLOOR" else ROUND_CEILING)))
    if op == "ABS":
        return fixed(abs(A), scale(a))
    if op == "CAST":
        return fixed(A, k)
    B = Decimal(b)
    if op in ("%", "MOD"):
        if B == 0:
            return "NULL"
        r = A - B * (A / B).to_integral_value(rounding="ROUND_DOWN")
        return fixed(r, max(scale(a), scale(b)))
    if op == "DIV":
        if B == 0:
            return "NULL"
        q = int((A / B).to_integral_value(rounding="ROUND_DOWN"))
        if not INT64[0] <= q <= INT64[1]:
            return "ERR BIGINT value is out of range in 'DIV'"
        return str(q)
    if "." not in a and "." not in b and op in "+-*":   # due interi: aritmetica a 64 bit, oltre è un errore (come MySQL)
        r = int(a) + int(b) if op == "+" else int(a) - int(b) if op == "-" else int(a) * int(b)
        if not INT64[0] <= r <= INT64[1]:
            return "ERR Integer result out of range (64 bit)"
    if op == "<":
        return "1" if A < B else "0"
    if op == "+":
        return fixed(A + B, max(scale(a), scale(b)))
    if op == "-":
        return fixed(A - B, max(scale(a), scale(b)))
    if op == "*":
        return fixed(A * B, min(scale(a) + scale(b), 30))
    if op == "/":
        # anche due interi: DECIMAL con scala 0 + 4, come MySQL (CR-M14; prima SegVault restava nel double)
        return fixed(A / B, min(scale(a) + 4, 30))
    raise ValueError(op)


def fixed_d(v, sc):
    return v.quantize(Decimal(1).scaleb(-sc), rounding=ROUND_HALF_UP)


def main(path):
    bad = n = 0
    with open(path) as f:
        for line in f:
            op, a, b, k, got = line.rstrip("\n").split("|", 4)
            n += 1
            want = expected(op, a, b, int(k))
            if got != want:
                bad += 1
                if bad <= 10:
                    print(f"DIFF {op}: a={a} b={b} k={k}: got {got}, expected {want}")
    if bad:
        print(f"decimal: {bad} of {n} expressions differ from Python's decimal")
        return 1
    print(f"OK: {n}/{n} decimal expressions match Python's decimal (MySQL scale rules)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
