#!/usr/bin/env python3
"""Prepara docs/release-notes-TAG.md per il corpo di una release GitHub.

GitHub mostra ogni a capo come un a capo vero: le righe spezzate a 120 colonne
vengono riunite, e il link relativo al CHANGELOG diventa assoluto.
Uso: release_notes.py FILE TAG OWNER/REPO > corpo.md
"""
import re
import sys

path, tag, repo = sys.argv[1:4]
out = []
for line in open(path, encoding="utf-8").read().split("\n"):
    s = line.strip()
    starts_block = s == "" or s.startswith("#") or re.match(r"^(- |\d+\. )", s)
    if out and not starts_block and out[-1].strip() and not out[-1].lstrip().startswith("#"):
        out[-1] = out[-1].rstrip() + " " + s
    else:
        out.append(line)
text = "\n".join(out).replace("(../CHANGELOG.md)", f"(https://github.com/{repo}/blob/{tag}/CHANGELOG.md)")
sys.stdout.write(text)
