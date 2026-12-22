#!/bin/sh
# Rigenera le icone degli eseguibili da assets/images/segvaultDB-icon.png (serve ImageMagick):
# assets/images/segvault.ico (Windows, in segvault.exe tramite src/platform/app_icon.rc)
# src/platform/app_icon.h (Linux, _NET_WM_ICON della finestra; logo disegnato nell'app)
# e src/server/app_icon_png.h (favicon e logo delle pagine web, PNG 32 px in base64).
set -e
cd "$(dirname "$0")/.."
src=assets/images/segvaultDB-icon.png
# ogni misura come PNG dentro l'ICO (Vista e successivi): 110 KB invece dei 372 KB delle bitmap di magick
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
for s in 256 128 64 48 32 24 16; do magick "$src" -resize ${s}x${s} -strip PNG32:"$tmp/$s.png"; done
python3 - "$tmp" assets/images/segvault.ico <<'PY'
import struct, sys
d, out = sys.argv[1], sys.argv[2]
sizes = [256, 128, 64, 48, 32, 24, 16]
pngs = [open(f"{d}/{s}.png", "rb").read() for s in sizes]
head = struct.pack("<HHH", 0, 1, len(sizes))
off = 6 + 16 * len(sizes)
for s, b in zip(sizes, pngs):
    head += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(b), off)
    off += len(b)
open(out, "wb").write(head + b"".join(pngs))
PY
out=src/platform/app_icon.h
{
  echo "// Generato da tools/app_icon.sh: icona per _NET_WM_ICON (larghezza, altezza, pixel ARGB) per ogni misura"
  echo "// una sola copia nell'eseguibile: la definisce fonts_embed.c (APP_ICON_DEFINE), gli altri la dichiarano"
  echo "#define APP_ICON_N $(( (2 + 32*32) + (2 + 64*64) + (2 + 128*128) ))"
  echo "#ifndef APP_ICON_DEFINE"
  echo "extern const unsigned int APP_ICON[APP_ICON_N];"
  echo "#else"
  echo "const unsigned int APP_ICON[APP_ICON_N] = {"
  for s in 32 64 128; do
    echo "$s, $s,"
    magick "$src" -resize ${s}x${s} -depth 8 RGBA:- | od -An -v -tu1 -w4 |
      awk '{ printf "0x%02x%02x%02x%02xu,", $4, $1, $2, $3; if (NR % 8 == 0) printf "\n" }'
  done
  echo "};"
  echo "#endif"
} > "$out"
magick "$src" -resize 32x32 -strip PNG32:- | base64 -w0 |
  awk '{ print "// Generato da tools/app_icon.sh: PNG 32 px in base64 per favicon e logo delle pagine"; printf "#define APP_ICON_PNG \"data:image/png;base64,%s\"\n", $0 }' > src/server/app_icon_png.h
