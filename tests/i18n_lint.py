#!/usr/bin/env python3
"""P4.15: every English text the GUI shows has an Italian entry in src/app/i18n_it.inc.

Looks at the literals passed to the calls that put text on screen:
  - tr("...") anywhere in the GUI sources;
  - set_status / label_* / button_* / menu_add (they call tr() when they draw);
  - platform_draw_text_ex / ui_text_clipped / platform_measure_text_ex, which draw bytes as they are: a literal there
    must be inside tr().
Prints each missing text with file:line and exits 1. Usage: tests/i18n_lint.py [--list] (from the repository root).
"""
import glob, re, sys

SOURCES = sorted(glob.glob("src/widgets/*.c")) + ["src/main.c"]
TR_AT_DRAW = ("set_status", "label_create", "label_set_text", "button_create", "button_set_label", "menu_add",
              "line_edit_create", "mk", "make_le",  # placeholder: line_edit draws tr()
              # local helpers that call tr() themselves
              "button", "field", "bw", "draw_button", "btn_w", "draw_empty", "set_msg", "stat_tile", "link_btn", "link_w")
RAW_DRAW = ("platform_draw_text_ex", "platform_draw_text", "ui_text_clipped", "platform_measure_text_ex",
            "text_w", "tw", "text_center", "text_at", "card_label")  # the last ones: local helpers that draw as they are
# the same in Italian: names, units, SQL words, symbols
SAME = {"SegVault", "SQL", "UTF-8", "PK", "FK", "PHP", "MySQL", "Redis", "HTTP", "HTTPS", "CSV", "JSON", "OK", "NULL",
        "AUTO_INCREMENT", "TLS", "WAL", "Ctrl+Enter", "Esc", "F5", "ms", "KB", "MB", "GB", "localhost", "XAMPP",
        "Laragon", "UniServerZ", "Mailpit", "phpMyAdmin", "Adminer", "WordPress", "Laravel", "Node", "null", "true", "false",
        "DEFAULT", "MMMMMMMMMM", "admin", "UML", "ER"}

# arrays of texts that are passed to tr() by index
TR_ARRAYS = ("icon_names", "BTN_LABEL")
LIT = re.compile(r'"((?:[^"\\\n]|\\.)*)"')


def unescape(s):
    out, i = bytearray(), 0
    while i < len(s):
        c = s[i]
        if c != "\\":
            out += c.encode()
            i += 1
            continue
        n = s[i + 1]
        if n == "x":
            j = i + 2
            while j < len(s) and j < i + 4 and s[j] in "0123456789abcdefABCDEF":
                j += 1
            out.append(int(s[i + 2:j], 16))
            i = j
        elif n in "01234567":
            j = i + 1
            while j < len(s) and j < i + 4 and s[j] in "01234567":
                j += 1
            out.append(int(s[i + 1:j], 8))
            i = j
        else:
            out += {"n": b"\n", "t": b"\t", "r": b"\r", "\\": b"\\", '"': b'"', "'": b"'", "0": b"\0"}.get(n, n.encode())
            i += 2
    return out.decode("utf-8", "replace")


def strip_comments(src):
    # keep string literals, blank comments to spaces (same length, so offsets and line numbers stay right)
    out, i, n = [], 0, len(src)
    while i < n:
        if src.startswith("//", i):
            j = src.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif src.startswith("/*", i):
            j = src.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", src[i:j]))
            i = j
        elif src[i] == '"':
            m = LIT.match(src, i)
            if not m:
                out.append(src[i]); i += 1; continue
            out.append(m.group(0)); i = m.end()
        elif src[i] == "'":
            j = i + 1
            while j < n and src[j] != "'":
                j += 2 if src[j] == "\\" else 1
            out.append(src[i:j + 1]); i = j + 1
        else:
            out.append(src[i]); i += 1
    return "".join(out)


def args_end(src, i):
    """i just after '(': index of the matching ')'."""
    depth = 1
    while i < len(src) and depth:
        c = src[i]
        if c == '"':
            m = LIT.match(src, i)
            i = m.end() if m else i + 1
            continue
        if c == "'":
            i += 1
            while i < len(src) and src[i] != "'":
                i += 2 if src[i] == "\\" else 1
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
        i += 1
    return i - 1


def literals(src, a, b):
    """Adjacent literals joined, with their start offset, between a and b."""
    res, i = [], a
    while True:
        m = LIT.search(src, i, b)
        if not m:
            return res
        start, text, j = m.start(), unescape(m.group(1)), m.end()
        while True:
            k = j
            while k < b and src[k] in " \t\r\n":
                k += 1
            m2 = LIT.match(src, k) if k < b else None
            if not m2:
                break
            text += unescape(m2.group(1)); j = m2.end()
        res.append((start, text)); i = j


def wants(text):
    t = text.strip()
    return bool(re.search(r"[A-Za-z]{2}", re.sub(r"%[-+ #0-9.*]*(?:ll|l|z)?[a-zA-Z]", "", t))) and t not in SAME


def in_tr(src, pos):
    k = pos - 1
    while k >= 0 and src[k] in " \t\r\n":
        k -= 1
    return k >= 2 and src[k] == "(" and re.search(r"\btr$", src[max(0, k - 3):k]) is not None


def catalog():
    keys = set()
    src = strip_comments(open("src/app/i18n_it.inc", encoding="utf-8").read())
    for m in re.finditer(r"\{\s*", src):
        lits = literals(src, m.end(), src.find("}", m.end()))
        if lits:
            keys.add(lits[0][1])
    return keys


def main():
    keys, missing = catalog(), []
    call = re.compile(r"\b(tr|%s|%s)\s*\(" % ("|".join(TR_AT_DRAW), "|".join(RAW_DRAW)))
    for path in SOURCES:
        src = strip_comments(open(path, encoding="utf-8").read())
        for m in call.finditer(src):
            name, a = m.group(1), m.end()
            b = args_end(src, a)
            for pos, text in literals(src, a, b):
                if not wants(text):
                    continue
                if name in RAW_DRAW and in_tr(src, pos):
                    continue  # the tr() call is checked on its own
                if name in RAW_DRAW:
                    missing.append((path, src.count("\n", 0, pos) + 1, "not inside tr()", text))
                elif text not in keys:
                    missing.append((path, src.count("\n", 0, pos) + 1, "no Italian entry", text))
        for m in re.finditer(r"\b(?:%s)\s*\[\s*\]\s*=\s*\{" % "|".join(TR_ARRAYS), src):
            for pos, text in literals(src, m.end(), src.find("}", m.end())):
                if wants(text) and text not in keys:
                    missing.append((path, src.count("\n", 0, pos) + 1, "no Italian entry", text))
    seen = set()
    for path, line, why, text in missing:
        if (why, text) in seen and "--list" in sys.argv:
            continue
        seen.add((why, text))
        print("%s:%d: %s: %r" % (path, line, why, text))
    if missing:
        print("i18n_lint: %d texts to translate (src/app/i18n_it.inc)" % len(missing))
        return 1
    print("OK: every GUI text checked has an Italian entry")
    return 0


if __name__ == "__main__":
    sys.exit(main())
