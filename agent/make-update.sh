#!/bin/bash
# Build a signed PiNDI software update package for the web interface (System -> Software update).
# The NDI SDK archive is left out: devices keep the SDK they have.
#   bash make-update.sh            -> pindi-update-<version>.tar.gz
#
# Devices only install packages signed with the private key whose public half (update-key.pub) they
# were installed with. The private key stays on this computer, outside the repository:
#   PINDI_SIGNING_KEY (default ~/.pindi/update-signing-key.pem), made on the first run.
# Back it up: without it, devices can only be updated by running install.sh on them.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
KEY=${PINDI_SIGNING_KEY:-$HOME/.pindi/update-signing-key.pem}
if [ ! -f "$KEY" ]; then
    if [ -f update-key.pub ]; then
        echo "The signing key $KEY is missing, but update-key.pub exists: restore the key from your backup" >&2
        echo "(or delete update-key.pub to start a new key pair; installed devices then need install.sh)." >&2
        exit 1
    fi
    mkdir -p "$(dirname "$KEY")"
    (umask 077 && openssl genpkey -algorithm ed25519 -out "$KEY")
    openssl pkey -in "$KEY" -pubout -out update-key.pub
    echo "New signing key: $KEY (back it up). Its public key is in update-key.pub: commit that."
fi
if [ "$(openssl pkey -in "$KEY" -pubout | tr -d '\r')" != "$(tr -d '\r' < update-key.pub)" ]; then
    echo "$KEY is not the key for update-key.pub: devices would refuse the package." >&2
    exit 1
fi

VERSION=$(tr -d '\r\n' < VERSION)
OUT="pindi-update-$VERSION.tar.gz"
FILES=(VERSION README.md install.sh uninstall.sh pindi.conf Splash.jpg update-key.pub
       pindi-recorder.c pindi-web.py pindi-usb.sh 90-pindi-*.rules
       pindi.service pindi-sender.service pindi-web.service pindi-webd.service pindi-guard.service
       pindi-netlog.service pindi-recorder.service pindi-usb@.service pindi-bt-remote.service)
# Folders of source files go in as one archive, sources.tar, which install.sh unpacks: devices take packages of
# at most 200 files.
SOURCE_DIRS=(player sender web)
SOURCES=()
for d in player sender; do SOURCES+=("$d"/*.[ch] "$d/Makefile"); done
SOURCES+=(web/*.py web/static/*)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
PKG="$TMP/pindi-$VERSION"
mkdir "$PKG"
cp --parents "${FILES[@]}" "${SOURCES[@]}" "$PKG/"
# PiNDI 1.9 and earlier refuse a package without pindi-player.c and pindi-sender.c (one file each then).
for p in player sender; do
    echo "/* Built from $p/. This file only lets PiNDI 1.9 and earlier accept the package. */" > "$PKG/pindi-$p.c"
    FILES+=("pindi-$p.c")
done
sed -i 's/\r$//' "$PKG/"*.{sh,c,py,service,conf,pub,rules} "${SOURCES[@]/#/$PKG/}" "$PKG/VERSION"
(cd "$PKG" && tar cf sources.tar --owner=0 --group=0 "${SOURCES[@]}" && rm -r "${SOURCE_DIRS[@]}")
FILES+=(sources.tar)
# Every file's hash, signed: the device checks both before it runs anything from the package.
(cd "$PKG" && sha256sum "${FILES[@]}" > SHA256SUMS)
openssl pkeyutl -sign -inkey "$KEY" -rawin -in "$PKG/SHA256SUMS" -out "$PKG/SHA256SUMS.sig"
tar czf "$OUT" -C "$TMP" "pindi-$VERSION"
echo "$OUT ($(du -k "$OUT" | cut -f1) KB, signed)"
