FROM debian:bookworm
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    gcc libc6-dev pkg-config libdrm-dev libfreetype-dev libjpeg-dev libturbojpeg0-dev libasound2-dev python3 \
    fonts-dejavu-core openssl libpam-modules libpam-runtime python3-pyflakes iproute2 dbus-daemon \
    ffmpeg libsrt1.5-gnutls \
    libgbm-dev libegl-dev libgles-dev libegl1 libegl-mesa0 libgl1-mesa-dri \
    && rm -rf /var/lib/apt/lists/*
