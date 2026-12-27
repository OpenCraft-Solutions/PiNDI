#!/bin/sh
# Screenshots of the web interface on a fake device (tests/web/run.sh's), at phone and desktop widths, for looking at
# the layout: tests/shots.sh -> tests/out/shots/*.png. Needs Docker; the first run builds an image with Chromium.
set -e
cd "$(dirname "$0")/.."
docker build -q -t pindi-test-linux-amd64 tests >/dev/null
printf 'FROM pindi-test-linux-amd64\nRUN apt-get update && apt-get install -y --no-install-recommends python3-pip && pip3 install --break-system-packages playwright && playwright install --with-deps chromium && rm -rf /var/lib/apt/lists/*\n' |
    docker build -q -t pindi-shots - >/dev/null
mkdir -p tests/out/shots
MSYS_NO_PATHCONV=1 docker run --rm -v "$(pwd):/src:ro" -v "$(pwd)/tests/out:/out" -e PINDI_WEB_CLIENT=shots.py \
    -e SHOT_TABS="${SHOT_TABS:-}" pindi-shots sh /src/tests/web/run.sh /src/agent "${1:-pi}"
