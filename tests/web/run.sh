#!/bin/sh
# The web interface's test (tests/run.sh runs it in its container, as root): a fake device (settings, the player's
# status files, stand-ins for systemctl and the other tools), the broker and the front end started from agent/, then
# client.py signs in, opens every page and sends every form. Fails on an error page, an unexpected error message or a
# traceback in their logs.
set -e
AGENT=${1:-/src/agent}
# As a Pi 4 (the default) or as a PC (pc): which one the web interface takes this device for.
AS=${2:-pi}
if [ "$AS" = pc ]; then
    export PINDI_MODEL_FILE=/nonexistent PINDI_TEST_PC=1
else
    printf 'Raspberry Pi 4 Model B Rev 1.5\000' > /tmp/model
    export PINDI_MODEL_FILE=/tmp/model
    # A Pi's boot files as install.sh leaves them (PiNDI's block in config.txt), which the camera and Wi-Fi
    # forms edit.
    mkdir -p /boot/firmware
    printf 'dtparam=audio=on\n\n[all]\n# --- PiNDI begin ---\ndisable_splash=1\n# --- PiNDI end ---\n' \
        > /boot/firmware/config.txt
    printf 'console=tty1 root=PARTUUID=00000000-02 rootfstype=ext4 fsck.repair=yes rootwait\n' \
        > /boot/firmware/cmdline.txt
fi
# An administrator to sign in as (PAM, the sudo group), the front end's user, the settings.
getent group sudo >/dev/null || groupadd sudo
id admin >/dev/null 2>&1 || useradd -m -G sudo admin
echo 'admin:Test-pass-1' | chpasswd
id pindi-web >/dev/null 2>&1 || useradd --system --user-group --no-create-home pindi-web
getent group pindi-media >/dev/null || groupadd pindi-media
printf 'auth required pam_unix.so\naccount required pam_unix.so\n' > /etc/pam.d/pindi-web
rm -rf /var/lib/pindi/guard # the run before's verified settings: a fresh device
mkdir -p /etc/pindi /usr/share/pindi /run/pindi /etc/systemd/network
cp "$AGENT/pindi.conf" /usr/share/pindi/pindi.conf
cp "$AGENT/pindi.conf" /etc/default/pindi
printf 'PINDI_IN1_DEVICE="/dev/v4l/by-id/usb-Test"\nPINDI_IN2_DEVICE="/dev/v4l/by-id/usb-Two"\nPINDI_IN2_LED_RED="26"\nPINDI_IN2_CEC="/dev/serial/by-id/usb-Pulse-Eight_CEC"\nPINDI_IN2_REMOTE="cec"\n' \
    >> /etc/default/pindi # two inputs, unplugged
tr -d '\r\n' < "$AGENT/VERSION" > /usr/share/pindi/version
# What the player reports: two outputs, one playing, and the NDI sources it sees. A stand-in for the player's
# power_poll: each output's fifth column follows /run/pindi-ctl/out<n>.power, as the player's does within a second.
power() { [ "$(cat /run/pindi-ctl/out$1.power 2>/dev/null)" = off ] && echo off || echo on; }
outputs() {
    printf '1\tHDMI-A-1\tconnected\t1920x1080@60\t%s\n2\tHDMI-A-2\tconnected\t\t%s\n' "$(power 1)" "$(power 2)" \
        > /run/pindi/outputs.tmp && mv /run/pindi/outputs.tmp /run/pindi/outputs
}
rm -f /run/pindi-ctl/out*.power
outputs
(while sleep 0.3; do outputs; done) &
PLAYER=$!
printf 'state=playing\nsource=HOST (CAM 1)\nvideo=1920x1080 59.94\n' > /run/pindi/out1.status
printf 'state=ready\nseq=1\nkey=01\nhold=\nforward=RACK (STICK)\n' > /run/pindi/out2.cec
printf '1920x1080@60*\n1280x720@60\n' > /run/pindi/out1.modes
printf 'fps=59.94\n' > /run/pindi/out1.latency
printf 'HOST (CAM 1)\t10.0.0.5:5961\nHOST (OVL)\t10.0.0.5:5962\n' > /run/pindi/sources
D=src1,src2,src3,src4,src5,src6,src7,src8,src9,src10,overlay,cut,auto,blank,freeze
printf '1500_3005\tKeypad A\t3\t5\t1\t%s\nABCD_0001\tKeypad B\t1\t2\t0\toverlay,cut\n' "$D" > /run/pindi/keypads
printf 'version=NDI SDK LINUX 6.3.2.0\nhx_receive=1\n' > /run/pindi/ndi
# Stand-ins for the tools a container lacks: they succeed and say nothing (systemctl: every unit is active).
mkdir -p /tmp/fakebin
printf '#!/bin/sh\ncase "$1" in is-active) echo active;; esac\nexit 0\n' > /tmp/fakebin/systemctl
for c in journalctl hostnamectl iw networkctl rfkill sysctl systemd-run timedatectl vcgencmd ethtool; do
    printf '#!/bin/sh\nexit 0\n' > /tmp/fakebin/$c
done
chmod +x /tmp/fakebin/*
[ -e /usr/sbin/ethtool ] || cp /tmp/fakebin/ethtool /usr/sbin/ethtool
export PATH=/tmp/fakebin:$PATH PYTHONPYCACHEPREFIX=/tmp/pyc
cd /tmp
python3 "$AGENT/pindi-web.py" --broker > /tmp/broker.log 2>&1 &
BROKER=$!
PINDI_WEB_PORT=8443 PINDI_WEB_HTTP_PORT=0 python3 "$AGENT/pindi-web.py" > /tmp/front.log 2>&1 &
FRONT=$!
trap 'kill $BROKER $FRONT $PLAYER 2>/dev/null || true' EXIT
RC=0
python3 "$(dirname "$0")/${PINDI_WEB_CLIENT:-client.py}" 8443 || RC=1
: > /tmp/manager.log
if [ -z "$PINDI_WEB_CLIENT" ] && [ -f "$AGENT/../endpoint-manager/manager.py" ]; then
    # The endpoint manager with this device: its pages through the manager, settings in bulk.
    rm -rf /tmp/manager-data
    python3 "$AGENT/../endpoint-manager/manager.py" --port 8090 --data /tmp/manager-data > /tmp/manager.log 2>&1 &
    MANAGER=$!
    python3 "$(dirname "$0")/manager.py" 8090 127.0.0.1:8443 || RC=1
    kill $MANAGER 2>/dev/null || true
fi
python3 "$AGENT/pindi-web.py" --guard check > /tmp/guard.log 2>&1 || { echo "web: the guard's check failed"; RC=1; }
if grep -l Traceback /tmp/broker.log /tmp/front.log /tmp/guard.log /tmp/manager.log; then
    cat /tmp/broker.log /tmp/front.log /tmp/guard.log /tmp/manager.log
    RC=1
fi
[ "$RC" = 0 ] && echo "web ($AS): ok"
exit $RC
