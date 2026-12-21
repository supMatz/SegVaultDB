#!/bin/sh
# Rigenera le icone degli eseguibili da assets/images/segvaultDB-icon.png (serve ImageMagick):
# assets/images/segvault.ico (Windows, in segvault.exe tramite src/platform/app_icon.rc)
# src/platform/app_icon.h (Linux, _NET_WM_ICON della finestra; logo disegnato nell'app)
# e src/server/app_icon_png.h (favicon e logo delle pagine web, PNG 32 px in base64).
set -e
cd "$(dirname "$0")/.."
src=assets/images/segvaultDB-icon.png
magick "$src" -define icon:auto-resize=256,128,64,48,32,24,16 assets/images/segvault.ico
out=src/platform/app_icon.h
{
  echo "// Generato da tools/app_icon.sh: icona per _NET_WM_ICON (larghezza, altezza, pixel ARGB) per ogni misura"
  echo "static const unsigned int APP_ICON[] = {"
  for s in 32 64 128; do
    echo "$s, $s,"
    magick "$src" -resize ${s}x${s} -depth 8 RGBA:- | od -An -v -tu1 -w4 |
      awk '{ printf "0x%02x%02x%02x%02xu,", $4, $1, $2, $3; if (NR % 8 == 0) printf "\n" }'
  done
  echo "};"
} > "$out"
magick "$src" -resize 32x32 -strip PNG32:- | base64 -w0 |
  awk '{ print "// Generato da tools/app_icon.sh: PNG 32 px in base64 per favicon e logo delle pagine"; printf "#define APP_ICON_PNG \"data:image/png;base64,%s\"\n", $0 }' > src/server/app_icon_png.h
