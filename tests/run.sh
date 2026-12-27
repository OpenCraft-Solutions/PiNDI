#!/bin/sh
# Build checks and tests without a Pi, in a Debian Bookworm container (Docker):
#   tests/run.sh <NDI SDK archive> [arm64]
# The archive is Install_NDI_SDK_v6_Linux.tar.gz or Install_NDI_Advanced_SDK_v6_Linux.tar.gz: only its headers are
# used. Compiles the player (player/), the sender (sender/) and pindi-recorder.c with install.sh's flags and checks
# the web interface (web/) with pyflakes. Then runs tests/mixer-test.c (the mixer with a fake NDI library and outputs
# in memory; its multiview picture is written to tests/out/multiview.png), tests/sender-test.c (the sender's decode
# workers on raw and MJPEG frames, without a capture device) and tests/web (the web interface on a fake device). On amd64 the receiver also plays H.264 over SRT and RTP from ffmpeg; arm64 (under emulation, slower)
# compiles the NEON code paths instead, and leaves out the streams and the mixer's timing checks.
set -e
cd "$(dirname "$0")/.."
SDK=${1:?usage: tests/run.sh <NDI SDK archive> [arm64]}
PLAT=linux/amd64
[ "${2:-}" = arm64 ] && PLAT=linux/arm64
NATIVE=1
[ "$PLAT" = linux/amd64 ] || NATIVE=
IMG=pindi-test-$(echo "$PLAT" | tr / -)
docker build -q --platform "$PLAT" -t "$IMG" tests >/dev/null
mkdir -p tests/out
SDKDIR=$(cd "$(dirname "$SDK")" && pwd)
MSYS_NO_PATHCONV=1 docker run --rm --platform "$PLAT" -v "$(pwd):/src:ro" -v "$(pwd)/tests/out:/out" \
    -v "$SDKDIR:/sdk:ro" -e SDK="/sdk/$(basename "$SDK")" -e PINDI_TEST_NATIVE="$NATIVE" "$IMG" sh -c '
set -e
LINE=$( (tar xzOf "$SDK" || true) | awk "/^__NDI_ARCHIVE_BEGIN__/ { print NR + 1; exit 0; }")
mkdir -p /ndi && tar xzOf "$SDK" | tail -n +"$LINE" | tar xz -C /tmp --wildcards "*/include/*.h"
cp /tmp/NDI*/include/*.h /ndi/
cd /src/agent
H="-D_FORTIFY_SOURCE=2 -fstack-protector-strong -Wformat -Werror=format-security"
gcc -O2 -Wall -Werror $H -pthread -o /tmp/pindi-player player/*.c -I/ndi $(pkg-config --cflags --libs libdrm freetype2) \
    -ljpeg -lasound -lm -ldl
gcc -O2 -Wall -Werror $H -pthread -o /tmp/pindi-sender sender/*.c -I/ndi -lturbojpeg -lasound -lm -ldl
gcc -O2 -Wall -Werror $H -pthread -o /tmp/pindi-recorder pindi-recorder.c
python3 -m pyflakes pindi-web.py web
python3 -c "
import re
from web.mixer import MIXER_DECK_ACTIONS, MIXER_KEYS
c = re.findall(r\"\{ .([a-z0-9]+)., KEY_\", open(\"player/mix_keys.c\").read())
assert sorted(c) == sorted(MIXER_KEYS), set(c) ^ set(MIXER_KEYS)
d = re.findall(r\"\{ .([a-z]+)., DK_\", open(\"player/deck_layout.c\").read())
a = [k for k, _ in MIXER_DECK_ACTIONS if not k.startswith(\"src\")]
assert sorted(d) == sorted(a), set(d) ^ set(a)"
python3 -c "
import importlib.util, re
from web.update import version_key as k
s = importlib.util.spec_from_file_location(\"manager\", \"../endpoint-manager/manager.py\")
m = importlib.util.module_from_spec(s)
s.loader.exec_module(m)
v = [\"1.9.1\", \"1.10.0-rc2\", \"2.0.0-rc1\", \"2.0.0-rc2\", \"2.0.0-rc10\", \"2.0.0\", \"2.0.1\", \"2.1.0-rc1\"]
assert sorted(reversed(v), key=k) == v, sorted(v, key=k)
# The endpoint manager orders them the same way, of release tags too, and takes them all as versions.
assert sorted(reversed(v), key=m.version_key) == v, sorted(v, key=m.version_key)
assert m.version_key(\"agent-v2.0.0-rc2\") == m.version_key(\"2.0.0-rc2\")
assert all(re.match(\"^agent-v%s$\" % m.VERSION_RE, \"agent-v\" + x) for x in v)
assert not re.match(\"^agent-v%s$\" % m.VERSION_RE, \"agent-v2.0.0/../x\")"
# The update package and the endpoint manager have every file install.sh takes from its folder.
for f in $(grep -o "\$SRC/[A-Za-z0-9@._-]*\.[a-z]*" install.sh | cut -d/ -f2 | grep -v "^Install_NDI\|^sources.tar" | sort -u); do
    (eval "echo $(sed -n "/^FILES=(/,/)/p" make-update.sh | tr -d "()\n" | sed "s/^FILES=//")") | tr " " "\n" | grep -qxF "$f" ||
        { echo "make-update.sh leaves out $f"; exit 1; }
    sed -n "/^AGENT_FILES = /,/\]/p" ../endpoint-manager/manager.py | grep -qF "\"$f\"" ||
        { echo "endpoint-manager/manager.py (AGENT_FILES) leaves out $f"; exit 1; }
done
echo "build: ok"
cd /src/tests
gcc -O2 -g -Wall -Wno-unused-function -pthread -o /tmp/mixer-test mixer-test.c -I/ndi \
    $(pkg-config --cflags --libs libdrm freetype2) -ljpeg -lasound -lm -ldl
rc=0
for c in 0 1; do # as on a Pi, then as on a PC
    echo "PINDI_MIXER_COMPOSE=$c"
    OUT=/out/multiview.ppm PINDI_MIXER_COMPOSE=$c /tmp/mixer-test >/tmp/mixer-test.log 2>&1 || { rc=$?; echo "mixer test: exit code $rc" >>/tmp/mixer-test.log; }
    grep -v "^ndi:\|^audio:" /tmp/mixer-test.log
done
python3 ppm2png.py /out/multiview.ppm /out/multiview.png && rm /out/multiview.ppm
src=0
gcc -O2 -g -Wall -Wno-unused-function -pthread -o /tmp/sender-test sender-test.c -I/ndi \
    -lturbojpeg -lasound -lm -ldl && /tmp/sender-test || src=1
btr=0
python3 /src/tests/bt-remote-test.py || btr=1
sh /src/tests/web/run.sh /src/agent pi
sh /src/tests/web/run.sh /src/agent pc
[ "$rc" = 0 ] || { echo "mixer test: FAILED"; exit 1; }
[ "$src" = 0 ] || { echo "sender test: FAILED"; exit 1; }
[ "$btr" = 0 ] || { echo "Bluetooth remote test: FAILED"; exit 1; }
'
