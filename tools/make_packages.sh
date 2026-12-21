#!/bin/sh
# PD3: pacchetti per i gestori dei sistemi, dagli eseguibili di `make dist` (chiamato da `make packages`).
#   dist/segvault-server_V_amd64.deb, dist/segvault_V_amd64.deb      (dpkg-deb, o ar + tar se manca)
#   dist/segvault-server-V-1.x86_64.rpm, dist/segvault-V-1.x86_64.rpm (solo se c'è rpmbuild)
#   dist/segvault.scoop.json, dist/winget-manifests.zip               (manifest con l'hash dello zip di Windows)
# segvault-server: solo il server e il servizio systemd, nessuna libreria grafica. segvault: l'app, dipende dal server.
set -eu
V=${1:?versione}
REPO=${REPO:-supMatz/SegVaultDB}
D=$(pwd)/dist
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
[ -x "$D/segvault-server" ] && [ -x "$D/segvault" ] || { echo "make dist prima" >&2; exit 1; }

# ── albero dei file installati ──
tree_server() {
    install -Dm755 "$D/segvault-server" "$1/usr/bin/segvault-server"
    install -Dm644 packaging/linux/segvault.service "$1/usr/lib/systemd/system/segvault.service"
    install -Dm644 LICENSE "$1/usr/share/doc/segvault-server/copyright"
}
tree_app() {
    install -Dm755 "$D/segvault" "$1/usr/bin/segvault"
    install -Dm644 packaging/linux/segvault.desktop "$1/usr/share/applications/segvault.desktop"
    install -Dm644 assets/images/segvaultDB-icon.png "$1/usr/share/pixmaps/segvault.png"
    install -Dm644 LICENSE "$1/usr/share/doc/segvault/copyright"
}

# ── deb ──
deb() { # nome dipendenze descrizione funzione-albero
    r="$W/deb-$1"
    mkdir -p "$r/DEBIAN"
    $4 "$r"
    size=$(du -sk "$r" | cut -f1)
    sed '/^$/d' > "$r/DEBIAN/control" <<EOF               # senza Recommends resterebbe una riga vuota: due paragrafi
Package: $1
Version: $V
Architecture: amd64
Maintainer: SegVaultDB <https://github.com/$REPO>
Installed-Size: $size
Depends: $2
$( [ "$1" = segvault-server ] && echo "Recommends: libssl3 | libssl3t64" )
Section: database
Priority: optional
Homepage: https://github.com/$REPO
Description: $3
EOF
    if [ "$1" = segvault-server ]; then
        printf '#!/bin/sh\nset -e\nif [ -d /run/systemd/system ]; then systemctl daemon-reload || true; fi\necho "SegVault: sudo systemctl enable --now segvault"\n' > "$r/DEBIAN/postinst"
        printf '#!/bin/sh\nset -e\nif [ "$1" = remove ] && [ -d /run/systemd/system ]; then systemctl stop segvault || true; fi\n' > "$r/DEBIAN/prerm"
        chmod 755 "$r/DEBIAN/postinst" "$r/DEBIAN/prerm"
    fi
    out="$D/${1}_${V}_amd64.deb"
    if command -v dpkg-deb >/dev/null; then
        dpkg-deb --root-owner-group -Zgzip --build "$r" "$out" >/dev/null
    else                                                   # stesso formato: ar con debian-binary, control, data
        (cd "$r/DEBIAN" && tar --owner=0 --group=0 -czf "$W/control.tar.gz" ./*)
        (cd "$r" && tar --owner=0 --group=0 --exclude=./DEBIAN -czf "$W/data.tar.gz" .)
        printf '2.0\n' > "$W/debian-binary"
        rm -f "$out"
        (cd "$W" && ar rcD "$out" debian-binary control.tar.gz data.tar.gz)
    fi
}
deb segvault-server "libc6 (>= 2.38)" "SQL database server compatible with the MySQL protocol, with an HTTP/JSON API" tree_server
deb segvault "segvault-server (= $V), libc6 (>= 2.38), libx11-6, libxft2, libxrender1, libfontconfig1" \
    "SegVault desktop app: database editor and local web server" tree_app

# ── rpm (le dipendenze dalle librerie le trova rpmbuild) ──
if command -v rpmbuild >/dev/null; then
    for p in segvault-server segvault; do
        r="$W/rpm-$p"
        if [ $p = segvault-server ]; then tree_server "$r"; req=""; sum="SQL database server compatible with the MySQL protocol"
        else tree_app "$r"; req="Requires: segvault-server = $V"; sum="SegVault desktop app: database editor and local web server"; fi
        files=$(cd "$r" && find . -type f | sed 's/^\.//')
        cat > "$W/$p.spec" <<EOF
Name: $p
Version: $V
Release: 1
Summary: $sum
License: MIT
URL: https://github.com/$REPO
$req
%define debug_package %{nil}
%description
$sum.
%install
mkdir -p %{buildroot} && cp -a $r/. %{buildroot}/
%files
$files
EOF
        if [ $p = segvault-server ]; then printf '%%post\nsystemctl daemon-reload >/dev/null 2>&1 || :\n%%preun\nif [ $1 -eq 0 ]; then systemctl stop segvault >/dev/null 2>&1 || :; fi\n' >> "$W/$p.spec"; fi
        rpmbuild -bb --quiet --define "_topdir $W/rpmtop" --define "_build_id_links none" "$W/$p.spec"
        cp "$W"/rpmtop/RPMS/x86_64/$p-$V-1.x86_64.rpm "$D/"
    done
else
    echo "rpmbuild non c'è: niente rpm" >&2
fi

# ── Scoop e winget: lo zip di Windows della release, con il suo hash ──
ZIP="SegVault-$V-windows-x86_64"
URL="https://github.com/$REPO/releases/download/v$V/$ZIP.zip"
H=$(sha256sum "$D/$ZIP.zip" | cut -d' ' -f1)
cat > "$D/segvault.scoop.json" <<EOF
{
    "version": "$V",
    "description": "SQL database compatible with MySQL, with a desktop app and a local web server",
    "homepage": "https://github.com/$REPO",
    "license": "MIT",
    "url": "$URL",
    "hash": "$H",
    "extract_dir": "$ZIP",
    "bin": ["segvault.exe", "segvault-server.exe"],
    "shortcuts": [["segvault.exe", "SegVault"]],
    "checkver": "github",
    "autoupdate": {
        "url": "https://github.com/$REPO/releases/download/v\$version/SegVault-\$version-windows-x86_64.zip",
        "extract_dir": "SegVault-\$version-windows-x86_64"
    }
}
EOF
m="$W/winget/manifests/s/SegVault/SegVault/$V"
mkdir -p "$m"
hdr="PackageIdentifier: SegVault.SegVault
PackageVersion: $V"
printf '%s\nDefaultLocale: en-US\nManifestType: version\nManifestVersion: 1.6.0\n' "$hdr" > "$m/SegVault.SegVault.yaml"
cat > "$m/SegVault.SegVault.installer.yaml" <<EOF
$hdr
InstallerType: zip
NestedInstallerType: portable
NestedInstallerFiles:
  - RelativeFilePath: $ZIP\\segvault.exe
    PortableCommandAlias: segvault
  - RelativeFilePath: $ZIP\\segvault-server.exe
    PortableCommandAlias: segvault-server
Installers:
  - Architecture: x64
    InstallerUrl: $URL
    InstallerSha256: $(echo "$H" | tr a-f A-F)
ManifestType: installer
ManifestVersion: 1.6.0
EOF
cat > "$m/SegVault.SegVault.locale.en-US.yaml" <<EOF
$hdr
PackageLocale: en-US
Publisher: SegVaultDB
PackageName: SegVault
License: MIT
ShortDescription: SQL database compatible with MySQL, with a desktop app and a local web server
PackageUrl: https://github.com/$REPO
ManifestType: defaultLocale
ManifestVersion: 1.6.0
EOF
rm -f "$D/winget-manifests.zip"
(cd "$W/winget" && bsdtar -a -cf "$D/winget-manifests.zip" manifests)

cd "$D" && ls ./*.deb ./*.rpm segvault.scoop.json winget-manifests.zip 2>/dev/null | sed 's|^\./||' | xargs sha256sum >> SHA256SUMS
echo "=== pacchetti in dist/ ==="
