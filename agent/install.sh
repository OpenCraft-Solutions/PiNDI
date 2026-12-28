#!/bin/bash
# Self-heal Windows (CRLF) line endings; this line works even with CRLF. Run as: bash install.sh
if grep -q $'\r' "$0"; then sed -i 's/\r$//' "$0"; exec bash "$0" "$@"; fi #
# PiNDI installer for Raspberry Pi OS Lite (Pi 3, 4 and 5; 32 or 64 bit), or Debian 13 on an x86 PC (a
# mini-PC as a mixer: NDI in and out). See README.md.
#
#   cd /home/pindi && bash install.sh [--accept-ndi-license] [--skip-upgrade] [--offline] [--no-reboot]
#
# Safe to run again (e.g. after changing Splash.jpg or the player in player/).
# --offline: no upgrade, and no need for internet access (used by the web interface's software
# update); packages this version adds are installed only if the package server answers. Without Install_NDI_SDK_v6_Linux.tar.gz next to this
# script, the NDI SDK that is already installed is kept.
set -Eeuo pipefail

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$(id -u)" -ne 0 ]; then
    exec sudo bash "$0" "$@"
fi

ACCEPT_NDI=0
UPGRADE=1
REBOOT=1
OFFLINE=0
for arg in "$@"; do
    case "$arg" in
        --accept-ndi-license) ACCEPT_NDI=1 ;;
        --skip-upgrade) UPGRADE=0 ;;
        --no-reboot) REBOOT=0 ;;
        --offline) OFFLINE=1 ;;
        *) echo "Unknown option: $arg" >&2; exit 1 ;;
    esac
done

step() { echo; echo "==> $*"; }

# Every program, script and unit file is replaced through put: atomically (a power cut leaves the old or
# the new file, never half of one), keeping the old one in $PREV. If the installation fails, the previous
# version's files come back; after a successful one they stay in /var/lib/pindi/previous.
PREV=/var/lib/pindi/previous.new
rm -rf "$PREV"
install -d -m 700 "$PREV"
keep() { # keep DEST: if the installation fails, it comes back as it is now (or is removed if it doesn't exist)
    local dest=$1
    if [ -e "$dest" ] && [ ! -e "$PREV$dest" ]; then
        install -d "$PREV$(dirname "$dest")"
        cp -a "$dest" "$PREV$dest"
    elif [ ! -e "$dest" ]; then
        echo "$dest" >> "$PREV/.added"
    fi
}
put() { # put SRC DEST MODE
    local dest=$2
    keep "$dest"
    install -m "$3" "$1" "$dest.pindi-new"
    mv -f "$dest.pindi-new" "$dest"
}
rollback() {
    trap - ERR
    echo "Installation failed: putting the previous version's files back." >&2
    (cd "$PREV" && find . -type f ! -name .added ! -name .added-dirs) | while IFS= read -r f; do
        f=${f#.}
        cp -a "$PREV$f" "$f.pindi-new" && mv -f "$f.pindi-new" "$f"
    done
    if [ -f "$PREV/.added" ]; then
        while IFS= read -r f; do rm -f "$f"; done < "$PREV/.added"
    fi
    if [ -f "$PREV/.added-dirs" ]; then
        while IFS= read -r d; do rm -rf "$d"; done < "$PREV/.added-dirs"
    fi
    systemctl daemon-reload || true
    sync
}
trap rollback ERR

# An update package carries the folders of source files as one archive (make-update.sh).
if [ -f "$SRC/sources.tar" ]; then
    tar xf "$SRC/sources.tar" -C "$SRC" --no-same-owner
fi

# Files edited on Windows get CRLF line endings; normalise the ones we use.
sed -i 's/\r$//' "$SRC"/player/*.[ch] "$SRC/pindi.service" "$SRC/pindi.conf" \
    "$SRC/pindi-web.py" "$SRC"/web/*.py "$SRC"/web/static/* "$SRC/pindi-web.service" "$SRC/pindi-webd.service" \
    "$SRC"/sender/*.[ch] \
    "$SRC/pindi-sender.service" "$SRC/pindi-guard.service" "$SRC/pindi-recorder.c" "$SRC/pindi-recorder.service" \
    "$SRC/pindi-netlog.service" "$SRC/pindi-bt-remote.service" "$SRC/pindi-usb@.service" "$SRC/pindi-usb.sh" \
    "$SRC/90-pindi-usb.rules" \
    "$SRC/90-pindi-deck.rules" "$SRC/90-pindi-keyboard.rules"

# (A redirection from a missing file would set off the ERR trap even after ||: a PC has no device tree.)
MODEL=""
if [ -r /proc/device-tree/model ]; then MODEL=$(tr -d '\0' < /proc/device-tree/model); fi
# A Raspberry Pi, or a PC: a PC has no config.txt or cmdline.txt (its boot loader is its own), no camera
# connectors, and no serial number in a device tree.
PI=0
case "$MODEL" in "Raspberry Pi"*|*"Compute Module"*) PI=1 ;; esac
if [ "$PI" -eq 0 ]; then
    MODEL="PC:"
    for f in /sys/class/dmi/id/sys_vendor /sys/class/dmi/id/product_name; do # not on every machine
        if [ -r "$f" ]; then MODEL="$MODEL $(cat "$f")"; fi
    done
fi
echo "Model: $MODEL"

# The boot partition: recognised by its mount, not by config.txt (which may be missing or damaged).
BOOT=/boot/firmware
mountpoint -q "$BOOT" || [ -f "$BOOT/config.txt" ] || BOOT=/boot

# ---------------------------------------------------------------- NDI license
if [ "$ACCEPT_NDI" -ne 1 ]; then
    echo "This installs the NDI SDK runtime, which is subject to the NDI SDK License"
    echo "Agreement (https://ndi.video/sdk/). The full text is copied to"
    echo "/usr/local/share/doc/ndi/ during installation."
    read -r -p "Type y to accept the NDI SDK license and continue: " REPLY
    [ "$REPLY" = "y" ] || [ "$REPLY" = "Y" ] || { echo "Aborted."; exit 1; }
fi

# ---------------------------------------------------------------- packages
# A PC may have its name servers only in /etc/resolv.conf (Debian's installer writes them there for a static
# address); installing systemd-resolved points that file at resolved, which doesn't know them. Kept as its
# fallback servers (used only when the network names none).
PC_DNS=""
if [ "$PI" -eq 0 ] && [ -f /etc/resolv.conf ] && [ ! -L /etc/resolv.conf ]; then
    PC_DNS=$(awk '$1 == "nameserver" && $2 !~ /^127\./ && $2 != "::1" { print $2 }' /etc/resolv.conf | tr '\n' ' ')
elif [ "$PI" -eq 0 ]; then # installed before: the servers kept then
    PC_DNS=$(sed -n 's/^FallbackDNS=//p' /etc/systemd/resolved.conf.d/pindi.conf 2>/dev/null || true)
fi
PACKAGES=(gcc libc6-dev pkg-config
    libdrm-dev libfreetype-dev libjpeg-dev libturbojpeg0-dev libasound2-dev
    v4l-utils
    fonts-dejavu-core
    avahi-daemon libavahi-client3
    systemd-resolved
    python3 libpam-runtime
    iw wpasupplicant  # web interface: Wi-Fi connection, its status (network, signal) and the network scan
    openssl)  # web interface: HTTPS certificate, update signatures
# The NDI Advanced SDK decodes NDI|HX (H.264/HEVC) with FFmpeg 7's libavcodec, loaded at run time.
if [ -f "$SRC/Install_NDI_Advanced_SDK_v6_Linux.tar.gz" ]; then
    PACKAGES+=(libavcodec61)
fi
# Installed when apt is used; not required (a software update adds them when it can): boards without
# a hardware H.264 decoder (Pi 5) decode H.264 RTP and SRT streams with libavcodec, also loaded at run
# time; SRT streams need libsrt (1.5 in Bookworm and Trixie, 1.4 in Bullseye). A PC has none either.
OPTIONAL_PACKAGES=()
OPTIONAL_WHY=()
if [ "$PI" -eq 0 ] || grep -qE "Raspberry Pi (5|500)|Compute Module 5" /proc/device-tree/model 2>/dev/null; then
    OPTIONAL_PACKAGES+=("libavcodec61|libavcodec62|libavcodec60|libavcodec59")  # the OS release's: 59 in Bookworm
    OPTIONAL_WHY+=("H.264 RTP and SRT streams can't be shown on this device")
fi
# Displays that show only RGB (most PC graphics cards): the card itself converts and scales the video, through
# Mesa. The player is built with its headers, and loads the libraries at run time.
if [ "$PI" -eq 0 ]; then
    for p in libgbm-dev libegl-dev libgles-dev libegl1 libegl-mesa0 libgl1-mesa-dri; do
        OPTIONAL_PACKAGES+=("$p")
        OPTIONAL_WHY+=("the graphics card can't draw the video, the CPU does")
    done
fi
OPTIONAL_PACKAGES+=("libsrt1.5-gnutls|libsrt1.4-gnutls")
OPTIONAL_WHY+=("SRT streams can't be sent or received")
# HDMI-CEC to a captured device (the TVs' remotes control it): the sender runs libCEC's cec-client.
OPTIONAL_PACKAGES+=("cec-utils")
OPTIONAL_WHY+=("the TVs' remotes can't control a captured device (USB-CEC adapter)")
# A Bluetooth remote for a captured device (pindi-bt-remote): BlueZ, which Raspberry Pi OS has already (the web
# interface talks to it over D-Bus itself, so an update without internet access needs nothing more).
OPTIONAL_PACKAGES+=("bluez")
OPTIONAL_WHY+=("the TVs' remotes can't control a captured device as a Bluetooth remote")
# rfkill: pindi-bt-remote unblocks Bluetooth before it starts (Raspberry Pi OS blocks a radio it sees for the first
# time, and a PC's own settings may have blocked it). Raspberry Pi OS has it; Debian on a PC may not.
OPTIONAL_PACKAGES+=("rfkill")
OPTIONAL_WHY+=("Bluetooth stays off if something blocked it (rfkill)")
# A PC's Bluetooth is often a USB adapter whose chip needs firmware from Debian's non-free-firmware section (a Pi's
# own Bluetooth firmware comes with Raspberry Pi OS): Realtek (the most common USB adapters, e.g. RTL8761B),
# Intel (in the Wi-Fi package: Intel's Bluetooth comes on its Wi-Fi cards) and Qualcomm Atheros. Without it the
# adapter shows up, but BlueZ can't use it.
if [ "$PI" -eq 0 ]; then
    for p in firmware-realtek firmware-iwlwifi firmware-atheros; do
        OPTIONAL_PACKAGES+=("$p")
        OPTIONAL_WHY+=("some Bluetooth adapters don't work (their firmware, $p, is in Debian's non-free-firmware section)")
    done
fi
# Recording to a USB drive: its file system is checked (and repaired) before it is mounted.
OPTIONAL_PACKAGES+=("exfatprogs" "dosfstools")
OPTIONAL_WHY+=("exFAT recording drives are not checked before use" "FAT32 recording drives are not checked before use")
installed() { dpkg-query -W -f='${Status}' "$1" 2>/dev/null | grep -q "install ok installed"; }
export DEBIAN_FRONTEND=noninteractive
APT_OPTS=(-y -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold)
# One of OPTIONAL_PACKAGES (its alternatives a|b: the first this release has), or a message saying what is lost.
add_optional() {
    local pkg="" p
    for p in ${OPTIONAL_PACKAGES[$1]//|/ }; do
        if apt-cache show "$p" >/dev/null 2>&1; then pkg=$p; break; fi
    done
    if [ -z "$pkg" ] || ! apt-get "${APT_OPTS[@]}" install --no-install-recommends "$pkg"; then
        echo "Could not install ${pkg:-${OPTIONAL_PACKAGES[$1]}}: ${OPTIONAL_WHY[$1]}." >&2
    fi
}
if [ "$OFFLINE" -eq 1 ]; then
    # A software update: nothing is upgraded, and it works without internet access. A version that needs a
    # package the device doesn't have yet gets it when the package server answers (the downloads are time
    # limited; an installation that started is never cut short).
    step "Checking packages (offline)"
    MISSING=()
    for p in "${PACKAGES[@]}"; do
        installed "$p" || MISSING+=("$p")
    done
    MISSING_OPTIONAL=()
    for i in "${!OPTIONAL_PACKAGES[@]}"; do
        have=0
        for p in ${OPTIONAL_PACKAGES[$i]//|/ }; do
            if installed "$p"; then have=1; break; fi
        done
        [ "$have" -eq 1 ] || MISSING_OPTIONAL+=("$i")
    done
    if [ "${#MISSING[@]}" -gt 0 ] || [ "${#MISSING_OPTIONAL[@]}" -gt 0 ]; then
        echo "Not installed yet: ${MISSING[*]} $(for i in "${MISSING_OPTIONAL[@]}"; do printf '%s ' "${OPTIONAL_PACKAGES[$i]}"; done)"
        NET_OPTS=(-o Acquire::http::Timeout=20 -o Acquire::https::Timeout=20 -o Acquire::Retries=1
                  -o DPkg::Lock::Timeout=120)
        APT_OPTS+=("${NET_OPTS[@]}")
        if timeout 180 apt-get "${NET_OPTS[@]}" update; then
            if [ "${#MISSING[@]}" -gt 0 ]; then
                apt-get "${APT_OPTS[@]}" install --no-install-recommends "${MISSING[@]}" || true
            fi
            for i in "${MISSING_OPTIONAL[@]}"; do add_optional "$i"; done
        else
            echo "The package server doesn't answer: the packages above are not installed." >&2
        fi
        STILL=()
        for p in "${MISSING[@]}"; do
            installed "$p" || STILL+=("$p")
        done
        if [ "${#STILL[@]}" -gt 0 ]; then
            echo "Missing packages: ${STILL[*]}" >&2
            echo "This version needs them: install it again while the device has internet access." >&2
            exit 1
        fi
    fi
else
    step "Installing packages"
    apt-get update
    if [ "$UPGRADE" -eq 1 ]; then
        apt-get "${APT_OPTS[@]}" full-upgrade
    fi
    apt-get "${APT_OPTS[@]}" install --no-install-recommends "${PACKAGES[@]}"
    for i in "${!OPTIONAL_PACKAGES[@]}"; do # one at a time: one that is missing doesn't stop the others
        add_optional "$i"
    done
fi

# ---------------------------------------------------------------- NDI runtime
step "Installing NDI SDK runtime"
case "$(dpkg --print-architecture)" in
    arm64) NDI_ARCH=aarch64-rpi4-linux-gnueabi ;;
    armhf)
        case "$(uname -m)-$MODEL" in
            armv6*) NDI_ARCH=arm-rpi1-linux-gnueabihf ;;
            *"Pi 4"*|*"Pi 400"*|*"Pi 5"*|*"Pi 500"*|*"Compute Module 4"*|*"Compute Module 5"*)
                NDI_ARCH=arm-rpi4-linux-gnueabihf ;;
            *) NDI_ARCH=arm-rpi3-linux-gnueabihf ;;
        esac ;;
    amd64) NDI_ARCH=x86_64-linux-gnu ;;
    *) echo "Unsupported architecture $(dpkg --print-architecture)" >&2; exit 1 ;;
esac

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
# The NDI Advanced SDK (Install_NDI_Advanced_SDK_v6_Linux.tar.gz) is used when present.
NDI_KIND=""
for kind in Advanced_SDK SDK; do
    if [ -f "$SRC/Install_NDI_${kind}_v6_Linux.tar.gz" ]; then NDI_KIND=$kind; break; fi
done
if [ -z "$NDI_KIND" ] && [ -e /usr/local/lib/libndi.so ] &&
   [ -f /usr/local/include/ndi/Processing.NDI.Lib.h ]; then
    echo "No NDI SDK archive here: keeping the installed one ($(readlink /usr/local/lib/libndi.so))"
else
[ -n "$NDI_KIND" ] || { echo "Install_NDI_SDK_v6_Linux.tar.gz is missing" >&2; exit 1; }
NDI_TGZ="$SRC/Install_NDI_${NDI_KIND}_v6_Linux.tar.gz"
if [ "$NDI_KIND" = Advanced_SDK ]; then
    NDI_DIR="NDI Advanced SDK for Linux"; NDI_LICENSE="NDI Advanced License Agreement.txt"
else
    NDI_DIR="NDI SDK for Linux"; NDI_LICENSE="NDI SDK License Agreement.txt"
fi
# NDI publishes no checksums. Its SHA-256 is shown so it can be compared with a known-good copy; with
# <archive>.sha256 next to it (from "sha256sum <archive>"), a different file is refused.
echo "SDK archive SHA-256: $(sha256sum "$NDI_TGZ" | cut -d' ' -f1)"
if [ -f "$NDI_TGZ.sha256" ]; then
    (cd "$SRC" && sha256sum -c --status "$NDI_TGZ.sha256") ||
        { echo "$NDI_TGZ does not match $NDI_TGZ.sha256" >&2; exit 1; }
fi
# The vendor script is an interactive self-extractor; unpack its payload directly. It is
# streamed from the archive, not written out: /tmp is in RAM and the Advanced one is 350 MB.
LINE=$( (tar xzOf "$NDI_TGZ" || true) | awk '/^__NDI_ARCHIVE_BEGIN__/ { print NR + 1; exit 0; }')
tar xzOf "$NDI_TGZ" | tail -n +"$LINE" | tar xz -C "$TMP" \
    "$NDI_DIR/include" \
    "$NDI_DIR/lib/$NDI_ARCH" \
    "$NDI_DIR/$NDI_LICENSE" \
    "$NDI_DIR/licenses" \
    "$NDI_DIR/Version.txt"
SDK="$TMP/$NDI_DIR"
echo "$(cat "$SDK/Version.txt") ($NDI_ARCH, ${NDI_KIND//_/ })"

# libndi.so.6.x.y (standard) or libndi_advanced.so.6.x.y; both names point at it.
LIB=$(cd "$SDK/lib/$NDI_ARCH" && ls libndi*.so.*.*.* | head -n 1)
MAJOR=$(echo "$LIB" | sed 's/.*\.so\.\([0-9]*\)\..*/\1/')
rm -f /usr/local/lib/libndi.so* /usr/local/lib/libndi_advanced.so*
install -m 644 "$SDK/lib/$NDI_ARCH/$LIB" /usr/local/lib/
for name in libndi libndi_advanced; do
    ln -sf "$LIB" "/usr/local/lib/$name.so.$MAJOR"
    ln -sf "$LIB" "/usr/local/lib/$name.so"
done
ldconfig
install -d /usr/local/include/ndi /usr/local/share/doc/ndi
rm -rf /usr/local/include/ndi/*.h /usr/local/share/doc/ndi/*
install -m 644 "$SDK"/include/*.h /usr/local/include/ndi/
install -m 644 "$SDK/$NDI_LICENSE" /usr/local/share/doc/ndi/
cp -r "$SDK"/licenses/. /usr/local/share/doc/ndi/
fi

# ---------------------------------------------------------------- player
step "Building pindi-player and pindi-sender"
# 32-bit Raspberry Pi OS targets ARMv6 by default; enable NEON on ARMv7/v8 CPUs. A PC: SSE4.2 and the like
# (every x86 CPU since about 2009), which Debian's default leaves out.
CPU_FLAGS=""
case "$NDI_ARCH" in
    arm-rpi3-linux-gnueabihf|arm-rpi4-linux-gnueabihf) CPU_FLAGS="-march=armv7-a -mfpu=neon-vfpv4" ;;
    x86_64-linux-gnu) CPU_FLAGS="-march=x86-64-v2" ;;
esac
# Both handle data from the network and from USB devices: buffer overflows abort instead of running on.
HARDEN="-D_FORTIFY_SOURCE=2 -fstack-protector-strong -Wformat -Werror=format-security -Wl,-z,relro,-z,now"
gcc -O2 -Wall $HARDEN $CPU_FLAGS -pthread -o "$TMP/pindi-player" "$SRC"/player/*.c \
    -I/usr/local/include/ndi $(pkg-config --cflags libdrm freetype2) \
    $(pkg-config --libs libdrm freetype2) -ljpeg -lasound -lm -ldl
gcc -O2 -Wall $HARDEN $CPU_FLAGS -pthread -o "$TMP/pindi-sender" "$SRC"/sender/*.c \
    -I/usr/local/include/ndi -lturbojpeg -lasound -lm -ldl
# Recording to a USB drive: no NDI, only the sender's shared memory and the hardware H.264 encoder.
gcc -O2 -Wall $HARDEN $CPU_FLAGS -pthread -o "$TMP/pindi-recorder" "$SRC/pindi-recorder.c"
put "$TMP/pindi-player" /usr/local/bin/pindi-player 755
put "$TMP/pindi-sender" /usr/local/bin/pindi-sender 755
put "$TMP/pindi-recorder" /usr/local/bin/pindi-recorder 755

install -d /usr/share/pindi /etc/pindi
# A PC has no serial number like a Pi's, which names its streams (OUT_<serial>): one made once, from the machine
# ID (hashed: the ID itself identifies the installation to other software), else at random.
if [ "$PI" -eq 0 ] && [ ! -s /etc/pindi/serial ]; then
    keep /etc/pindi/serial
    if [ -s /etc/machine-id ]; then
        printf 'pindi-serial:%s' "$(cat /etc/machine-id)" | sha256sum | cut -c1-16 > /etc/pindi/serial
    else
        od -An -N8 -tx1 /dev/urandom | tr -d ' \n' > /etc/pindi/serial
        echo >> /etc/pindi/serial
    fi
    chmod 644 /etc/pindi/serial
fi
put "$SRC/Splash.jpg" /usr/share/pindi/splash.jpg 644
# Defaults for "Reset settings" in the web UI, and the version it shows.
put "$SRC/pindi.conf" /usr/share/pindi/pindi.conf 644
echo "$(tr -d '\r\n' < "$SRC/VERSION" 2>/dev/null || echo unknown) (installed $(date +%Y-%m-%d))" \
    > "$TMP/version"
put "$TMP/version" /usr/share/pindi/version 644
# Software updates from the web interface must be signed with this key's pair (make-update.sh).
if [ -f "$SRC/update-key.pub" ]; then
    put "$SRC/update-key.pub" /usr/share/pindi/update-key.pub 644
else
    echo "Warning: update-key.pub is missing: the web interface will refuse every software update." >&2
fi
if [ ! -f /etc/default/pindi ]; then
    install -m 644 "$SRC/pindi.conf" /etc/default/pindi
fi

# Remove the old fbi based splash, if a previous version was installed.
if [ -f /etc/systemd/system/pindi-splash.service ]; then
    systemctl disable pindi-splash.service || true
    rm -f /etc/systemd/system/pindi-splash.service
fi
rm -f /usr/local/bin/pindi-splash-render /usr/share/pindi/splash-live.jpg

# A PC keeps its console (below): the player doesn't stop it, it only takes the screens while it runs.
if [ "$PI" -eq 1 ]; then
    put "$SRC/pindi.service" /etc/systemd/system/pindi.service 644
else
    sed 's/^Conflicts=getty@tty1.service /Conflicts=/' "$SRC/pindi.service" > "$TMP/pindi.service"
    put "$TMP/pindi.service" /etc/systemd/system/pindi.service 644
fi
# The player runs unprivileged: this loads the display drivers (and the I2C drivers HDMI needs for EDID:
# Pi 3 i2c_bcm2835, Pi 4/5 i2c_brcmstb) as root at the same moment, instead of waiting for udev.
cat > "$TMP/pindi-drivers.service" <<'EOF'
[Unit]
Description=PiNDI: load the display drivers early
DefaultDependencies=no

[Service]
Type=oneshot
ExecStart=-/sbin/modprobe -q -a i2c_bcm2835 i2c_brcmstb vc4
EOF
put "$TMP/pindi-drivers.service" /etc/systemd/system/pindi-drivers.service 644

# The player and sender run as this unprivileged user; the display, decoder, capture, CEC and sound
# devices are open to these groups.
if ! id pindi-media >/dev/null 2>&1; then
    useradd --system --user-group --home-dir /var/lib/pindi-media --no-create-home \
        --shell /usr/sbin/nologin pindi-media
fi
for g in video audio render gpio dialout; do # (gpio: the tally light; dialout: a USB-CEC adapter)
    if getent group "$g" >/dev/null; then usermod -aG "$g" pindi-media; fi
done

# Web administration (HTTPS on port 443; port 80 redirects). Logins are the Pi's own users in the sudo group.
# Two services: the network-facing front end runs as the unprivileged pindi-web user; a root broker without
# network access (pindi-webd) signs users in and makes every change, asked over a local socket.
if ! id pindi-web >/dev/null 2>&1; then
    useradd --system --user-group --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin pindi-web
fi
# NDI config (pindi-media), capture modes and throttling (video), the logs page (systemd-journal).
for g in pindi-media video systemd-journal; do
    if getent group "$g" >/dev/null; then usermod -aG "$g" pindi-web; fi
done
install -d /usr/local/lib/pindi
# Whether the installed version has the configuration guard (see "Optimising boot" below).
GUARDED=0
if grep -q -e "--guard" /usr/local/lib/pindi/pindi-web.py 2>/dev/null; then GUARDED=1; fi
# The web interface's code (the package web/) goes in a new folder named after its contents; pindi-web.py, which
# names that folder, is put last. An update or a power cut never leaves old and new modules mixed, and the
# previous version's folder stays until the next installation (for a manual rollback).
WEB_FILES=$(cd "$SRC" && find web -type f ! -path '*/__pycache__/*' ! -name '*.pyc' | LC_ALL=C sort)
WEB_SUM=$(cd "$SRC" && sha256sum $WEB_FILES | sha256sum | cut -c1-12)  # names and contents
WEB_LIB=/usr/local/lib/pindi/web-$WEB_SUM
if [ ! -f "$WEB_LIB/web/main.py" ]; then
    rm -rf "$WEB_LIB" "$WEB_LIB.new"
    echo "$WEB_LIB" >> "$PREV/.added-dirs"
    for f in $WEB_FILES; do install -D -m 644 "$SRC/$f" "$WEB_LIB.new/$f"; done
    sync
    mv "$WEB_LIB.new" "$WEB_LIB"
fi
# Compiled now: the services can't write next to the code (and would start slower without it).
python3 -m compileall -q "$WEB_LIB/web" >/dev/null || true
WEB_MAIN=$(mktemp)
sed 's|^WEB_DIR = ".*"|WEB_DIR = "'"web-$WEB_SUM"'"|' "$SRC/pindi-web.py" > "$WEB_MAIN"
grep -q "^WEB_DIR = \"web-$WEB_SUM\"" "$WEB_MAIN"
put "$WEB_MAIN" /usr/local/lib/pindi/pindi-web.py 755
rm -f "$WEB_MAIN"
# The configuration guard (pindi-web.py --guard; its check runs every minute in the broker) must not take the
# boot files' and settings' changes below for foreign ones and put the old files back: hold its lock until the
# installer exits (a failure until then puts the files and copies from before back, which must not undo a
# settings change made meanwhile). From here on the settings are read only once they are verified.
(umask 077; exec 9>>/run/pindi-guard.lock)
chmod 600 /run/pindi-guard.lock  # root only: anyone who can open it could hold the lock (and stall the guard)
exec 9>>/run/pindi-guard.lock
# Not got within a minute: stop (and roll back) rather than write unlocked.
flock -w 60 9 || { echo "The configuration guard's lock is busy: stopping"; false; }
CFG="$BOOT/config.txt"
CMDLINE="$BOOT/cmdline.txt"
# The files the guard keeps verified copies of (pindi-web.py guard_files): a PC has no boot files of PiNDI's.
GUARD_FILES=("$CFG" "$CMDLINE" /etc/default/pindi)
[ "$PI" -eq 1 ] || GUARD_FILES=(/etc/default/pindi)
# If the installation fails below, the copies come back as they are now, and the boot files and settings as
# they are once put back from them (below): a rollback must not bring back a damaged file (an empty
# cmdline.txt would not even boot to the guard).
GUARD=/var/lib/pindi/guard
for f in "${GUARD_FILES[@]}"; do
    keep "$GUARD/$(echo "${f#/}" | tr / _).copy"
done
if [ "$GUARDED" -eq 1 ]; then
    # Start from the verified state: a damaged or foreign file is put back from its copy first, so it is never
    # edited and adopted as the new copy below (nothing is restarted).
    PINDI_GUARD_LOCKED=1 python3 /usr/local/lib/pindi/pindi-web.py --guard restore || {
        echo "A boot file or the settings could not be checked or put back from a verified copy" \
             "(is the card failing? see the messages above): stopping" >&2
        false; }
else
    # Installed over a version without the guard (a first install, or an update after a downgrade): copies left
    # from before the downgrade miss the changes made since, so the current files are the starting point.
    rm -f "$GUARD"/*.copy
fi
for f in "${GUARD_FILES[@]}"; do
    keep "$f"
done
cat > /etc/pam.d/pindi-web <<'EOF'
# PiNDI web interface: same password check as a normal login / SSH.
@include common-auth
@include common-account
EOF
put "$SRC/pindi-webd.service" /etc/systemd/system/pindi-webd.service 644
put "$SRC/pindi-guard.service" /etc/systemd/system/pindi-guard.service 644
put "$SRC/pindi-web.service" /etc/systemd/system/pindi-web.service 644
# The front end serves TLS: its key is readable by pindi-web (the broker keeps it that way).
if [ -d /etc/pindi/tls ]; then
    # A certificate from before certificates could be uploaded is the device's own: the web interface makes
    # it again for the current names and addresses (an empty list never matches).
    if [ -f /etc/pindi/tls/cert.pem ] && [ ! -f /etc/pindi/tls/self-signed ] && [ ! -f /etc/pindi/tls/uploaded ]; then
        : > /etc/pindi/tls/self-signed
    fi
    chown -R root:pindi-web /etc/pindi/tls
    chmod 750 /etc/pindi/tls
    chmod 640 /etc/pindi/tls/key.pem 2>/dev/null || true
fi

# Outgoing NDI streams from capture devices: does nothing until enabled in the web UI.
put "$SRC/pindi-sender.service" /etc/systemd/system/pindi-sender.service 644

# Recording to a USB drive: a USB drive with a file system (udev rule) is checked and mounted at /media/pindi by
# pindi-usb@<partition>.service, which starts pindi-recorder. One drive at a time; never the system's own disk.
put "$SRC/pindi-recorder.service" /etc/systemd/system/pindi-recorder.service 644
put "$SRC/pindi-usb@.service" /etc/systemd/system/pindi-usb@.service 644
put "$SRC/pindi-usb.sh" /usr/local/lib/pindi/pindi-usb 755
put "$SRC/90-pindi-usb.rules" /etc/udev/rules.d/90-pindi-usb.rules 644
install -d -m 755 /media/pindi
# A Stream Deck-style keypad for the mixer: open to the player (pindi-media), also one plugged in already.
put "$SRC/90-pindi-deck.rules" /etc/udev/rules.d/90-pindi-deck.rules 644
# And a keyboard.
put "$SRC/90-pindi-keyboard.rules" /etc/udev/rules.d/90-pindi-keyboard.rules 644
udevadm control --reload >/dev/null 2>&1 || true
udevadm trigger --subsystem-match=hidraw --subsystem-match=input >/dev/null 2>&1 || true

# The network as the device saw it (links, addresses, other devices and address conflicts, NDI sources), in the
# journal: why a device could not be reached, found out afterwards.
put "$SRC/pindi-netlog.service" /etc/systemd/system/pindi-netlog.service 644
# The TVs' remote buttons as a Bluetooth remote, for an input whose buttons go there (it sleeps otherwise).
put "$SRC/pindi-bt-remote.service" /etc/systemd/system/pindi-bt-remote.service 644

# NDI sends each video frame as a burst of UDP packets, one burst per receiver. The 208 KB default
# socket buffer overflows with two receivers at 1080p: the kernel drops packets and every receiver's
# audio stalls for a second or two while they are resent. Device settings can turn this off
# (PINDI_NET_BUFFERS=0), which an update keeps.
if ! grep -q '^PINDI_NET_BUFFERS="\?0' /etc/default/pindi 2>/dev/null; then
    cat > /etc/sysctl.d/90-pindi-ndi.conf <<'EOF'
# Written by the PiNDI installer (Device settings: Large network buffers).
net.core.wmem_default = 4194304
net.core.rmem_default = 4194304
net.core.wmem_max = 8388608
net.core.rmem_max = 8388608
EOF
    sysctl -q -p /etc/sysctl.d/90-pindi-ndi.conf || true
fi

# Receive NDI over TCP: reliable UDP stalls the audio for a second or more when packets are lost.
# Only on devices that never chose a transport in Device settings (which writes both choices out).
python3 - <<'EOF'
import json, os
p = "/etc/pindi/ndi-config.v1.json"
try:
    cfg = json.load(open(p))
except (OSError, ValueError):
    cfg = {}
ndi = cfg.setdefault("ndi", {})
if "rudp" not in ndi:
    ndi["rudp"] = {"recv": {"enable": False}}
    ndi["unicast"] = {"recv": {"enable": False}}
    ndi["tcp"] = {"recv": {"enable": True}}
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        json.dump(cfg, f, indent=2)
        f.write("\n")
EOF
# It holds the NDI licence (vendor ID): readable by the media services, not by every user.
chown root:pindi-media /etc/pindi/ndi-config.v1.json
chmod 640 /etc/pindi/ndi-config.v1.json
chmod 755 /etc/pindi
# Left over from running as root (systemd hands it to pindi-media at the next start anyway).
if [ -d /run/pindi ]; then chown -R pindi-media:pindi-media /run/pindi; fi

# Operating-system updates: off unless a daily time is set (or "Install OS updates now") in the web
# interface. apt's own daily timers stay off (below), so nothing downloads or upgrades during a show.
cat > "$TMP/pindi-os-update.service" <<'EOF'
[Unit]
Description=PiNDI operating-system updates (web interface: Device settings / System)
After=network-online.target

[Service]
Type=oneshot
Nice=19
IOSchedulingClass=idle
CPUWeight=10
TimeoutStartSec=2h
StandardOutput=truncate:/var/log/pindi-os-update.log
StandardError=inherit
Environment=DEBIAN_FRONTEND=noninteractive
ExecStart=/bin/sh -c 'echo "Operating-system update, $$(date)"; if apt-get update && apt-get -y \
    -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold upgrade; then \
    echo PINDI-OS-UPDATE-OK; else echo PINDI-OS-UPDATE-FAILED; exit 1; fi'
EOF
put "$TMP/pindi-os-update.service" /etc/systemd/system/pindi-os-update.service 644

# Name lookups by LLMNR (systemd-resolved, port 5355 on every interface) are not needed: NDI and
# <name>.local use mDNS (avahi).
install -d /etc/systemd/resolved.conf.d
cat > /etc/systemd/resolved.conf.d/pindi.conf <<'EOF'
# Written by the PiNDI installer.
[Resolve]
LLMNR=no
EOF
if [ -n "$PC_DNS" ]; then
    printf 'FallbackDNS=%s\n' "${PC_DNS% }" >> /etc/systemd/resolved.conf.d/pindi.conf
fi
systemctl try-restart systemd-resolved.service || true

systemctl daemon-reload
systemctl enable pindi.service pindi-webd.service pindi-web.service pindi-sender.service pindi-guard.service \
    pindi-netlog.service pindi-bt-remote.service

# ---------------------------------------------------------------- boot speed
step "Optimising boot ($([ "$PI" -eq 1 ] && echo "$BOOT" || echo "a PC: its boot loader left as it is"))"

# Bluetooth stays switched on while an input sends the TVs' remote buttons to a Bluetooth remote (web UI).
BT_ON=0
grep -qE '^PINDI_IN[0-9]+_REMOTE="?bluetooth"?$' /etc/default/pindi 2>/dev/null && BT_ON=1
# The Pi's boot files, up to their verified copies (left unindented: config.txt's lines are written as they stand).
# A PC has none of PiNDI's.
if [ "$PI" -eq 1 ]; then
# config.txt: no rainbow, no delays, no Wi-Fi (unless on in the web UI)/Bluetooth (the overlays are named
# differently on the Pi 5). Pi 3/4: 128 MB for the video unit (default 76), which
# holds every hardware H.264 decoder and encoder: with 76 a fourth one (e.g. two
# HX displays and two HX inputs) fails with "Not enough GPU mem". The initramfs is skipped only when booting from the SD
# card, whose driver and ext4 are built into the kernel; USB/NVMe boot keeps it.
[ -f "$CFG.pindi-orig" ] || [ ! -s "$CFG" ] || cp "$CFG" "$CFG.pindi-orig"
# An empty config.txt (the FAT boot partition damaged by a power cut while it was being written) boots without
# the display driver: start again from the original, which PiNDI's block is added to as usual.
if [ ! -s "$CFG" ] && [ -s "$CFG.pindi-orig" ]; then
    echo "config.txt is empty: starting again from $CFG.pindi-orig"
    cp "$CFG.pindi-orig" "$CFG"
fi
INITRAMFS=1
case "$(findmnt -no SOURCE /)" in
    /dev/mmcblk*) INITRAMFS=0 ;;
esac
BT="dtoverlay=disable-bt"
[ "$BT_ON" -eq 0 ] || BT="#dtoverlay=disable-bt"
# Wi-Fi stays switched on when it was turned on in the web UI (Wi-Fi card).
WIFI="dtoverlay=disable-wifi"
if [ -L /etc/systemd/system/sys-subsystem-net-devices-wlan0.device.wants/wpa_supplicant@wlan0.service ]; then
    WIFI="#dtoverlay=disable-wifi"
fi
# HDMI-to-CSI-2 bridges on the camera connectors, and the I2S sound card for the one whose audio is wired to the
# Pi (web UI "Camera connectors", which writes the same lines: csi_overlays in web/csi.py).
CSI=""
CSI_AUDIO=$(sed -n -E 's/^PINDI_CSI_AUDIO="?(CAM[01])"?$/\1/p' /etc/default/pindi 2>/dev/null | tail -n 1)
AUDIO_LINE=""
for cam in CAM0 CAM1; do
    lanes=$(sed -n -E "s/^PINDI_CSI_$cam=\"?([24])\"?\$/\1/p" /etc/default/pindi 2>/dev/null | tail -n 1)
    [ -n "$lanes" ] || continue
    line="dtoverlay=tc358743"
    [ "$cam" = CAM0 ] && line="$line,cam0"
    [ "$lanes" = 4 ] && line="$line,4lane"
    CSI="$CSI$line"$'\n'
    [ "$cam" = "$CSI_AUDIO" ] && AUDIO_LINE="dtoverlay=tc358743-audio"$'\n'
done
CSI="$CSI$AUDIO_LINE"
# Written next to it, flushed to the card, then renamed over it (as cmdline.txt below): never edited in place, so
# a power cut leaves the old file or the new one, not a half-written or empty one. Put together on the root file
# system first: what config.txt must read back as (its new verified copy, below) never comes from the card's copy.
NEWCFG="$TMP/config.txt.written"
sed -E -e '/^# --- PiNDI begin ---$/,/^# --- PiNDI end ---$/d' \
    -e 's/^(camera_auto_detect|display_auto_detect|auto_initramfs|disable_splash|boot_delay|initial_turbo)=/#&/' \
    "$CFG" > "$NEWCFG"
# Edited without a final newline (e.g. in Notepad): PiNDI's block must start on a line of its own.
if [ -s "$NEWCFG" ] && [ -n "$(tail -c 1 "$NEWCFG")" ]; then echo >> "$NEWCFG"; fi
cat >> "$NEWCFG" <<EOF
# --- PiNDI begin ---
[all]
disable_splash=1
boot_delay=0
initial_turbo=30
camera_auto_detect=0
display_auto_detect=0
auto_initramfs=$INITRAMFS
[pi3]
gpu_mem=128
$WIFI
$BT
[pi4]
gpu_mem=128
$WIFI
$BT
[pi5]
$WIFI-pi5
$BT-pi5
[all]
# --- PiNDI CSI-2 begin ---
${CSI}# --- PiNDI CSI-2 end ---
# --- PiNDI end ---
EOF
cp "$NEWCFG" "$CFG.pindi-new"
sync "$CFG.pindi-new"
mv -f "$CFG.pindi-new" "$CFG"
sync

# cmdline.txt: quiet boot, kernel messages off the screen, no serial console.
[ -f "$CMDLINE.pindi-orig" ] || ! grep -q "root=" "$CMDLINE" || cp "$CMDLINE" "$CMDLINE.pindi-orig"
# A damaged one (no root= - the device would not boot): start again from the original.
if ! grep -q "root=" "$CMDLINE" && grep -q "root=" "$CMDLINE.pindi-orig" 2>/dev/null; then
    echo "cmdline.txt is damaged: starting again from $CMDLINE.pindi-orig"
    cp "$CMDLINE.pindi-orig" "$CMDLINE"
fi
# Still none (missing, and no original or verified copy to start from): writing one would not boot.
grep -q "root=" "$CMDLINE" 2>/dev/null || {
    echo "cmdline.txt is missing or damaged (no root=) and can't be recovered: stopping" >&2; false; }
set -f
NEW=""
for tok in $(tr -d '\r\n' < "$CMDLINE"); do
    case "$tok" in
        console=*|quiet|splash|loglevel=*|logo.nologo|vt.global_cursor_default=*|consoleblank=*|plymouth.*) ;;
        *) NEW="$NEW $tok" ;;
    esac
done
set +f
# Written next to it and renamed: a power cut must never leave an empty kernel command line (no boot).
echo "${NEW# } console=tty3 quiet loglevel=3 logo.nologo vt.global_cursor_default=0 consoleblank=0" \
    > "$TMP/cmdline.txt.written"
cp "$TMP/cmdline.txt.written" "$CMDLINE.pindi-new"
sync "$CMDLINE.pindi-new"
mv -f "$CMDLINE.pindi-new" "$CMDLINE"
sync

# Verified copies of the boot files and the settings, kept on the root file system: the configuration guard
# puts a damaged or foreign file back from them (pindi-guard.service at boot, the broker while running). The
# boot files must read back from the card exactly as written; the settings were not edited here (above, they
# were put back from their copy if they were damaged). If not, the device may not boot: stop, and the files
# and copies from before come back.
PINDI_GUARD_LOCKED=1 python3 /usr/local/lib/pindi/pindi-web.py --guard save "$CFG=$TMP/config.txt.written" \
    "$CMDLINE=$TMP/cmdline.txt.written" /etc/default/pindi || {
    echo "The boot files or settings did not read back from the card as written (is it failing?): stopping" >&2
    false; }
else # a PC: the settings only
PINDI_GUARD_LOCKED=1 python3 /usr/local/lib/pindi/pindi-web.py --guard save /etc/default/pindi || {
    echo "The settings did not read back from the disk as written (is it failing?): stopping" >&2
    false; }
fi # the Pi's boot files
echo "Configuration copies saved and verified"

# Services not needed on a wired NDI display. apt's daily timers would download and upgrade at random
# times, during a show; OS updates run at a time set in the web interface instead (pindi-os-update).
unit_exists() { [ -n "$(systemctl list-unit-files --no-legend "$1" 2>/dev/null)" ]; }
# A PC keeps its console (a keyboard and screen are the way in when the network isn't).
# A PC's Wi-Fi stays as the operating system set it up (NetworkManager starts wpa_supplicant.service).
PI_UNITS=""
[ "$PI" -eq 0 ] || PI_UNITS="getty@tty1.service console-setup.service keyboard-setup.service wpa_supplicant.service"
BT_UNITS="bluetooth.service hciuart.service"
if [ "$BT_ON" -eq 1 ]; then # the Bluetooth remote needs them
    for u in $BT_UNITS; do
        unit_exists "$u" && { systemctl unmask "$u" >/dev/null 2>&1; systemctl enable "$u" >/dev/null 2>&1; } || true
    done
    BT_UNITS=""
fi
for u in \
    $PI_UNITS \
    $BT_UNITS ModemManager.service \
    NetworkManager-wait-online.service systemd-networkd-wait-online.service \
    e2scrub_reap.service udisks2.service triggerhappy.service \
    dphys-swapfile.service \
    apt-daily.timer apt-daily-upgrade.timer man-db.timer dpkg-db-backup.timer e2scrub_all.timer
do
    if unit_exists "$u"; then
        systemctl disable "$u" >/dev/null 2>&1 || true
    fi
done
# These get pulled in by other units / D-Bus even when disabled.
PI_MASK=""
[ "$PI" -eq 0 ] || PI_MASK="wpa_supplicant.service"
for u in $BT_UNITS $PI_MASK ModemManager.service \
         NetworkManager-wait-online.service apt-daily.service apt-daily-upgrade.service; do
    if unit_exists "$u"; then
        systemctl mask "$u" >/dev/null 2>&1 || true
    fi
done
# The Pi 3 has no bootloader EEPROM.
if [ "$PI" -eq 1 ] && ! grep -qE "Raspberry Pi (4|5|400|500|Compute Module (4|5))" /proc/device-tree/model 2>/dev/null; then
    unit_exists rpi-eeprom-update.service && systemctl disable rpi-eeprom-update.service >/dev/null 2>&1 || true
fi

# Camera / ISP drivers are never used; they cost boot time. The Pi 3/4 hardware H.264
# encoder and decoder (bcm2835_codec and what it needs) are kept: NDI|HX and H.264 RTP
# use them, and RTP needs no NDI Advanced SDK.
if [ "$PI" -eq 1 ]; then
    {
        echo "# Installed by PiNDI: unused camera, ISP and V4L2 codec drivers."
        echo "blacklist bcm2835_v4l2"
        echo "blacklist bcm2835_isp"
        echo "blacklist rpi_hevc_dec"
    } > /etc/modprobe.d/pindi-blacklist.conf
fi

# Unattended operation: the hardware watchdog reboots the device if the system hangs,
# and the journal stays small so it never fills the SD card.
install -d /etc/systemd/system.conf.d /etc/systemd/journald.conf.d
cat > /etc/systemd/system.conf.d/pindi-watchdog.conf <<'EOF'
[Manager]
RuntimeWatchdogSec=15s
RebootWatchdogSec=2min
EOF
# The journal is kept on the card (Raspberry Pi OS keeps it in RAM only, 40-rpi-volatile-storage.conf, which this
# file overrides): the log of a show is still there after the power was cut, to be read back at home. Synced every
# 10 s, so at most the last 10 s before a power cut are lost.
cat > /etc/systemd/journald.conf.d/pindi.conf <<'EOF'
[Journal]
Storage=persistent
SyncIntervalSec=10s
SystemMaxUse=64M
RuntimeMaxUse=32M
EOF
install -d -m 2755 -g systemd-journal /var/log/journal
# From now on (a reboot would do it too): to the card, with what is in RAM so far.
systemctl restart systemd-journald.service >/dev/null 2>&1 || true
journalctl --flush >/dev/null 2>&1 || true

# cloud-init (Raspberry Pi Imager settings) has already done its job on first boot.
if [ -d /etc/cloud ]; then
    touch /etc/cloud/cloud-init.disabled
fi

# No swap: the player needs well under the Pi 3's 1 GB and swap setup costs seconds at boot.
if [ -f /etc/rpi/swap.conf ]; then
    sed -i '/^Mechanism=/d' /etc/rpi/swap.conf
    sed -i 's/^\[Main\]$/[Main]\nMechanism=none/' /etc/rpi/swap.conf
fi

systemctl enable avahi-daemon.service >/dev/null 2>&1 || true

# A PC: its wired network is taken over as on a Pi (the web interface's network settings are networkd's file),
# unless it is set up in a way that can't be carried over safely: netplan, or anything but DHCP in
# /etc/network/interfaces (ifupdown, Debian's default without a desktop). Then it is left as it is, and the web
# interface's network settings don't apply. DHCP stanzas there are taken out (the file is kept as
# interfaces.pindi-orig), so ifupdown and networkd don't both run DHCP on the same interface.
NETWORKD=1
if [ "$PI" -eq 0 ]; then
    # The files that exist only: an empty interfaces.d leaves its pattern as it is, which awk can't open (and a
    # failing command here would set off the ERR trap).
    methods() {
        local f files=()
        for f in "$@"; do if [ -f "$f" ]; then files+=("$f"); fi; done
        if [ "${#files[@]}" -gt 0 ]; then
            awk '$1 == "iface" && $2 != "lo" { print $4 }' "${files[@]}" | sort -u | tr '\n' ' ' | sed 's/ $//'
        fi
    }
    IFUP_MAIN=$(methods /etc/network/interfaces)
    IFUP_D=$(methods /etc/network/interfaces.d/*)
    WIRELESS=$(cat /etc/network/interfaces /etc/network/interfaces.d/* 2>/dev/null |
        awk '$1 == "iface" { i = $2 } $1 ~ /^wpa-/ || ($1 == "iface" && i ~ /^wl/) { print i }' | head -n 1 || true)
    if systemctl is-enabled -q NetworkManager.service 2>/dev/null; then
        NETWORKD=0; NET_WHY="NetworkManager sets it up"
    elif [ -n "$WIRELESS" ]; then
        NETWORKD=0; NET_WHY="/etc/network/interfaces sets up Wi-Fi ($WIRELESS)"
    elif ls /etc/netplan/*.yaml >/dev/null 2>&1; then
        NETWORKD=0; NET_WHY="it is set up with netplan"
    elif [ -n "$IFUP_D" ]; then
        NETWORKD=0; NET_WHY="/etc/network/interfaces.d sets it up"
    elif [ -n "$(echo "$IFUP_MAIN" | tr ' ' '\n' | grep -vxE 'dhcp|auto|')" ]; then
        NETWORKD=0; NET_WHY="/etc/network/interfaces sets it up ($IFUP_MAIN)"
    elif [ -n "$IFUP_MAIN" ]; then
        keep /etc/network/interfaces
        [ -f /etc/network/interfaces.pindi-orig ] || cp /etc/network/interfaces /etc/network/interfaces.pindi-orig
        cat > /etc/network/interfaces <<'EOF'
# Written by the PiNDI installer: the wired network is systemd-networkd's (/etc/systemd/network/20-pindi-wired.network,
# set in the web interface). The original is interfaces.pindi-orig.
source /etc/network/interfaces.d/*

auto lo
iface lo inet loopback
EOF
        echo "The wired network moves from ifupdown to systemd-networkd (DHCP, as before)."
    fi
    if [ "$NETWORKD" -eq 0 ]; then
        echo "The network is left as it is ($NET_WHY): the web interface's network settings don't apply here."
    fi
fi

# Wired DHCP via systemd-networkd: it starts several seconds before NetworkManager
# on a Pi 3, so the IP and NDI sources appear much sooner. Same DHCP client ID
# (MAC) as NetworkManager, so the device keeps its address/reservation.
# For a static IP edit /etc/systemd/network/20-pindi-wired.network
# (Address=, Gateway=, DNS= under [Network], and remove DHCP=yes).
if [ "$NETWORKD" -eq 1 ] && [ ! -f /etc/systemd/network/20-pindi-wired.network ]; then
    cat > /etc/systemd/network/20-pindi-wired.network <<'EOF'
[Match]
Type=ether

[Network]
DHCP=yes

[DHCPv4]
ClientIdentifier=mac
EOF
fi
if [ "$NETWORKD" -eq 1 ]; then
    systemctl enable systemd-networkd.service systemd-resolved.service
    # Enabling networkd also enables its wait-online service (disabled above): nothing here waits for it.
    systemctl disable systemd-networkd-wait-online.service >/dev/null 2>&1 || true
fi

# Clock: the Pi has no RTC. Public NTP servers in addition to any from DHCP or the
# web UI: timesyncd rotates through all of them, so a DHCP-advertised server that
# doesn't answer no longer leaves the clock unsynced (latency figures need it).
install -d /etc/systemd/timesyncd.conf.d
# Without network time (a show network with no internet) the clock starts at boot from the time timesyncd last
# saved: every minute (Raspberry Pi OS: 5 minutes), so a power cut sets it back by at most a minute and log times
# and recording names stay in order.
cat > /etc/systemd/timesyncd.conf.d/pindi.conf <<'EOF'
[Time]
NTP=0.debian.pool.ntp.org 1.debian.pool.ntp.org 2.debian.pool.ntp.org 3.debian.pool.ntp.org
SaveIntervalSec=60
EOF
systemctl restart systemd-timesyncd.service || true
for u in NetworkManager.service NetworkManager-dispatcher.service; do
    if [ "$NETWORKD" -eq 1 ] && unit_exists "$u"; then
        systemctl disable "$u" >/dev/null 2>&1 || true
    fi
done

# Installed: the files this run replaced become the "previous version" (kept for a manual rollback).
sync
trap - ERR
rm -rf /var/lib/pindi/previous
mv "$PREV" /var/lib/pindi/previous
# The web interface's folders no version uses any more: kept are this one and the previous version's.
KEEP_WEB=$(sed -n 's|^WEB_DIR = "\(web-[0-9a-f]*\)".*|\1|p' /var/lib/pindi/previous/usr/local/lib/pindi/pindi-web.py \
    2>/dev/null || true)
for d in /usr/local/lib/pindi/web-*; do
    if [ -e "$d" ] && [ "$d" != "$WEB_LIB" ] && [ "${d##*/}" != "$KEEP_WEB" ]; then rm -rf "$d"; fi
done

step "Done"
if [ -r /sys/firmware/devicetree/base/serial-number ]; then
    SERIAL=$(tr -d '\0' < /sys/firmware/devicetree/base/serial-number)
else
    SERIAL=$(cat /etc/pindi/serial)
fi
echo "Serial: $SERIAL"
echo "NDI stream to send: OUT_$SERIAL"
echo "Settings: /etc/default/pindi   Logs: journalctl -u pindi -f"
echo "Web admin: https://<this device's IP>/ (log in as a sudo user, e.g. the SSH user; the browser warns"
echo "  about the device's own certificate the first time)"
if [ "$PI" -eq 1 ]; then
    echo "Original boot files saved as $CFG.pindi-orig and $CMDLINE.pindi-orig; undo everything: uninstall.sh"
else
    echo "Undo everything: uninstall.sh"
fi
if [ "$REBOOT" -eq 1 ]; then
    echo "Rebooting in 5 seconds (Ctrl+C to cancel)..."
    sleep 5
    systemctl reboot
fi
