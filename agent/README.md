# PiNDI

PiNDI turns a Raspberry Pi, or an [x86 PC](#on-an-x86-pc-experimental), into an
NDI display decoder, encoder and mixer:

- **Decoder:** each HDMI output shows an NDI stream full screen, with sound on
  HDMI or the headphone jack. It can show an [H.264 RTP](#h264-rtp) or
  [SRT](#srt) stream instead.
- **Encoder:** USB HDMI capture devices (and webcams) are sent out as NDI
  streams, with their audio, and so are HDMI-to-CSI-2 bridges (TC358743) on a
  camera connector. A Pi 3 or 4 can send them as H.264 RTP or SRT instead:
  free, low delay and low bandwidth, without the NDI Advanced SDK.
- **Mixer:** a switcher for up to ten NDI sources, with preview, cuts and
  crossfades, an overlay and a multiview, run from a Stream Deck-style keypad, a
  keyboard or a browser.
- **Recording:** a Pi 3 or 4 records its own inputs to a USB drive by itself,
  and is simply switched off when the show is over. See
  [Recording to a USB drive](#recording-to-a-usb-drive).
- **Web interface:** everything is set up from a browser, with a token HTTP API
  for control systems.
- **A log that survives a power cut**, with the network as the device saw it,
  to find out at home why something didn't work at the venue. See
  [Reading the log after a show](#reading-the-log-after-a-show).

It boots straight to a splash screen (under a second after the kernel) that
shows the device's IP address, serial number and what it is waiting for.

Supported: Raspberry Pi 3, 4 and 5 (and 400/500, CM4/CM5) on Raspberry Pi OS
Lite, 32 or 64 bit. A Pi 3 has one HDMI output and 100 Mbit/s Ethernet. A Pi 4
or 5 has two HDMI outputs and Gigabit Ethernet.

## Install

1. Write Raspberry Pi OS Lite to an SD card with Raspberry Pi Imager. Set a
   user name and password and enable SSH.
2. Download the NDI SDK for Linux from https://ndi.video/sdk/ (it can't be
   included here) and put `Install_NDI_SDK_v6_Linux.tar.gz` in this folder, or
   `Install_NDI_Advanced_SDK_v6_Linux.tar.gz` for NDI|HX receive.
3. Copy this folder to the Pi, for example to `/home/<user>/pindi`.
4. On the Pi, run:

   ```sh
   cd ~/pindi && bash install.sh
   ```

   The script asks you to accept the NDI SDK licence; `--accept-ndi-license`
   skips the question. When it's done, the Pi reboots.

`install.sh` is safe to run again. Options:

- `--skip-upgrade` doesn't run `apt full-upgrade`.
- `--offline` upgrades nothing and works without internet access. Packages
  this version adds are installed only if the package server answers.
- `--no-reboot` skips the reboot at the end. Without a reboot, restart the
  services yourself: `sudo systemctl restart pindi pindi-sender pindi-web`.

The NDI SDK archive is downloaded by hand, and NDI publishes no checksums.
`install.sh` prints the archive's SHA-256. If a checksum file
`Install_NDI_..._Linux.tar.gz.sha256` (from `sha256sum`) is next to the
archive, an archive that doesn't match it is refused, so every device gets
the same SDK.

To remove PiNDI again, run `bash uninstall.sh`. It deletes PiNDI and its
settings, and gives the system back its own boot settings, console, services
and NetworkManager.

### On an x86 PC (experimental)

PiNDI also installs on a 64-bit x86 PC, such as a mini PC, running Debian 13
without a desktop. Install it the same way as on a Pi: Debian's own boot
loader is left as it is.

- With screens connected, the PC works like a Pi: splash, outputs and mixer
  roles on its screens. Without screens, it runs headless. After 10 s without
  a display the mixer starts with NDI in and out only (PROGRAM, PREVIEW,
  MULTIVIEW), the overlay included. If a display turns up
  later, the player restarts by itself to use it. Screens on ports that don't
  signal being plugged in (a DisplayPort-to-VGA adapter) are found within
  5 s.
- A PC has no serial number like a Pi's. `install.sh` makes one from the
  machine ID and keeps it in `/etc/pindi/serial`. It names the PC's streams
  (`OUT_<serial>`). If you clone an installed disk to another PC, give the
  clone its own ID first: delete `/etc/pindi/serial`, run
  `systemd-machine-id-setup` after emptying `/etc/machine-id`, and run
  `install.sh` again.
- H.264 streams are decoded in software (libavcodec), and NDI|HX by the NDI
  SDK.
- Graphics that can only show RGB pictures at the screen's size (a server's
  onboard graphics, many AMD cards) get each picture converted and scaled by
  the player, with the overlay over it. The log says "video as RGB, converted
  by the player". The graphics card does this work where it can (OpenGL ES
  3.2 through Mesa, which `install.sh` installs): the log says "gpu: pictures
  are drawn by" and the card's name. Otherwise the CPU does it, the log says
  why, and the pictures are the same. `PINDI_GPU=0` in `/etc/default/pindi`
  makes the CPU do it. Graphics that show video themselves need neither.
- What a PC can mix: a 2009 four-core Xeon (X3430) with an AMD graphics card
  mixes ten 1080p30 sources with the overlay, a multiview screen and a program
  screen, and sends PROGRAM, PREVIEW and MULTIVIEW at 30 fps. That takes about
  three of its four cores and 300 MB. Most of it is the NDI library decoding
  the program, the preview, the overlay and the ten small views.
- Sound plays on the HDMI or DisplayPort port of the screen, found by the
  monitor's name. If no port reports a monitor (some cards and monitors
  don't), the first port is used. The headphone setting plays on the PC's
  default sound device.
- The wired network moves to systemd-networkd when Debian set it up with
  DHCP in `/etc/network/interfaces`, so the web interface's network settings
  apply. Any other setup (NetworkManager, netplan, a static address, Wi-Fi,
  `interfaces.d`) is left as it is. The web interface then says so in place
  of its network settings. Name servers set only in `/etc/resolv.conf` keep
  working.
- Wi-Fi and Pi cameras are Pi features. On a PC, set up Wi-Fi in the
  operating system. The console on the first screen stays: it shows when the
  player isn't running.
- The keypad and the Device card show the CPU temperature from the CPU's own
  sensor (Intel `coretemp`, AMD `k10temp`).
- `uninstall.sh` gives back the original `/etc/network/interfaces`.

## Updating

Run `bash make-update.sh` in this folder. It builds
`pindi-update-<version>.tar.gz`, about 400 KB because the NDI SDK isn't
included; devices keep the SDK they have.

The package is **signed**. Devices only install packages signed with the
private key that matches the `update-key.pub` they were installed with:

- The private key stays on the computer that makes updates, at
  `~/.pindi/update-signing-key.pem` (or the path in `PINDI_SIGNING_KEY`). The
  first run of `make-update.sh` creates it, together with `update-key.pub`.
  Commit `update-key.pub`; never commit or share the private key.
- **Back up the private key.** Without it, devices that have the matching
  `update-key.pub` can only be updated by running `install.sh` over SSH.

Install the package on a device under **System → Software update**:

- The signature and every file's hash are checked first. Unsigned, changed or
  differently signed packages are refused, and so are older versions unless
  **Allow an older version** is ticked.
- It works without internet access, keeps all settings, shows the log live,
  and reboots when it's done (about 2 minutes on a Pi 3).
- Nothing is upgraded. If the new version uses a system package the device
  doesn't have yet, it's installed when the device has internet access;
  otherwise the feature that needs it waits for an update made online.
  Required packages that can't be installed stop the update.
- If the install fails, the files it already replaced are put back and the
  previous version keeps running; the log shows why. The previous version's
  files are also kept in `/var/lib/pindi/previous`.

Running `install.sh` again over SSH also works.

## First steps

Open `https://<IP shown on the splash>/` and sign in with the Pi's own user (a
member of the `sudo` group, e.g. the user from step 1). If you signed in with a
well-known default password, the page reminds you to change it.

The device makes its own certificate, so the browser warns the first time. It
keeps that certificate across restarts; it makes a new one (with the same key,
so key pins keep working) only when it gets a new host name or address. To
be sure it's this device, compare the browser's certificate fingerprint with the
one under **System → HTTPS certificate**, then accept it. To avoid the warning altogether, upload a
certificate from your organisation's certificate authority there. `http://`
page addresses are redirected to `https://`.

Out of the box, output 1 shows the stream `OUT_<serial>` and output 2 shows
`OUT_<serial>_2`, from any host. Either name your sender like that, or pick a
stream for each output in the web interface: each screen's **Show** list has
the NDI sources on the network, and switches live.

Outputs showing the same stream share one receiver: it is received and decoded
once, and each output shows the decoded picture with its own rotation, mirror,
brightness and audio settings.

## Which Pi for which job

Measured with USB capture cards (MJPEG) and 1080p monitors; the details are
under [Outgoing streams](#outgoing-streams) and [NDI|HX](#ndihx).

| Board | One input (send) | One output (show) | Two outputs | Input and output |
| --- | --- | --- | --- | --- |
| Pi 3B / 3B+ | Limited: NDI\|HX 720p60 at 50 fps, 1080p at 19-28 fps; Full NDI 7-16 fps | Yes: Full NDI 1080p60 at 55-59 fps, HX 1080p30 at full rate (about 45 ms on the Pi) | No (one HDMI port) | Only at 720p60 HX (50 fps out, 52-57 ms display delay); at 1080p the display delay reaches 200-900 ms |
| Pi 4B | Yes: 1080p30 HX at the full rate (1080p60 card about 28 fps). Two cards: 24-27 fps each with one at 720p, CPU at its limit | Yes: 60 fps | Yes: 1080p60 on both, no dropped frames, about 40% CPU | Yes: sends about 28 fps HX while showing two streams, 33-40 ms (86% CPU) |
| Pi 5 | Full NDI only (no H.264 encoder, so no HX); not measured yet | Yes: 1080p60 at 60 fps, about 21 ms on the Pi | Best: two different 1080p60 streams at 60 fps, 38% CPU; HX decoded in software at full rate | Not measured yet |

In short: a Pi 3 does one job (shows one stream, or sends one input at 720p
HX); a Pi 4 is the all-rounder and the board for capture; a Pi 5 is the best
display box. Wherever a Pi 3 or 4 shows a stream, have it sent as NDI|HX: a
tenth of the bandwidth, and decoded in hardware with almost no CPU. Give a
Pi 5 a heatsink before heavy use; a Pi 3/4 with under-voltage runs at half
speed (see [Troubleshooting](#troubleshooting)).

**Over Wi-Fi** (a Pi 5 on a 433 Mbit/s link at -58 dBm) about 85 Mbit/s got
through: two streams, Full NDI 1080p30 (about 50 Mbit/s) and NDI|HX 720p30,
played at full rate with no dropped frames, at about 110 ms sender to screen
with occasional peaks of 300 ms (wired: about 35-80 ms). A Full NDI 1080p60
stream (about 150 Mbit/s) doesn't fit: it arrived at 35 fps and delayed the
other stream too. On Wi-Fi, use NDI|HX or 1080p30. The device started to a
picture in 6.6 s on Wi-Fi alone.

## Web interface

The page has six tabs (the one you were on comes back after saving); on a phone
they are a bar at the bottom of the screen. Each output and input card shows its
live status; its settings are folded under **Settings**, and longer explanations
under **More info**. On a phone, **Add to Home Screen** opens the device like an
app, under its own name.

| Tab | What you can do |
| --- | --- |
| Overview | Under-voltage and throttling warnings first. **Screens**: a live preview of each output with what it shows (a tap opens it). What each input sends and records. **This device**: IP address, live network traffic, CPU temperature and load, software version (**More details**: NDI SDK, serial, model, clock, OS updates). |
| Screens | Per output: live preview of the screen, its state and source, and **Show**: pick one of the NDI sources on the network and it switches live. **Details**: what it looks for, frame rate, latency and audio. Settings: stream (NDI, H.264 RTP or SRT), source IP, backup stream, receive quality (full or low-bandwidth preview), display mode, rotation (0/180°), mirroring, display standby, audio output and delay. **Identify** shows "Output n" on that screen for 15 s. The list of NDI sources on the network. |
| Inputs | Camera connectors (HDMI bridges and their I2S audio). Per capture device or bridge: an optional **Preview** (a still every 2 s while the page is open, also with no receivers; remembered per browser), send on/off, stream name, capture mode, codec (Full NDI, NDI\|HX, H.264 RTP or SRT, with its address and bit rate), audio on/off, audio timing, [deflicker](#flicker-from-led-lights), and for USB cameras anti-flicker and shutter. **Recording to a USB drive**: the drive, what each input records, on/off, which inputs, bit rate, **Stop recording and eject the drive**. |
| Mixer | Turns the device into a switcher and sets it up; see [Mixer mode](#mixer-mode-a-switcher). |
| Network | **Network**: DHCP or static IP, NTP servers; a change undoes itself after 2 minutes unless you press **Keep** at the new address. **Wi-Fi**: off by default (the hardware is switched off in `config.txt`, so the device starts faster); on: one network (name, password, country), address from DHCP, wired stays the preferred route, the first time needs a reboot. |
| System | Identify all screens, restart video, reboot, log viewer (any recent boot, and how it ended), diagnostics download, settings backup; software and OS updates; restore from a backup, reset to defaults. **Device settings**: device name (NDI name and host name), time zone, NDI Discovery Server, groups and receive transport (TCP or UDP), NDI Advanced SDK licence (vendor name and ID), large network buffers, daily reboot, daily OS updates (off by default), splash options. **Password**. **HTTP API** token and commands, and the **HTTPS certificate** (both folded). |

### How outputs behave

- **Switching streams** happens live, in about a second, without restarting
  the player. The last picture stays on screen until the new stream's first
  frame arrives.
- **Losing the stream:** the splash comes back about 3 s after the stream is
  lost, and the output reconnects by itself. With a **backup stream** set, the
  backup takes over instead (the last picture stays up meanwhile), and the
  output switches back as soon as the main stream returns.
- **Frame timing:** with **Lowest delay** (the default) up to two decoded
  frames wait for the next screen refresh, so a decoder that delivers two at
  once loses neither. When two frames have been waiting for half a second (a
  sender at exactly the display's rate never catches up), one is skipped,
  saving a refresh of delay: 1080p60 on a Pi 5 went from 33 to 21 ms on the Pi.
  With two different 60 fps streams this shows a frame twice about five times
  a minute instead of once. **Smooth** puts frames on screen at an even
  cadence instead.
- **Display standby** switches the HDMI signal off after the chosen time
  without video, so the monitor sleeps. It comes back on when the stream
  appears. With **HDMI-CEC** ticked, a TV is also sent Standby and Image View
  On.
- **Turn screen off / on:** the button next to each screen's picture (and
  **All screens off / on** on the Overview) turns the screen off now: the TV
  is sent HDMI-CEC Standby and the HDMI signal goes off, so a monitor without
  HDMI-CEC sleeps too. It stays off, even when video arrives, until **Turn
  screen on**, which brings the signal back and sends the TV Image View On and
  Active Source, so it wakes and changes to the PiNDI's input. This works
  whether or not **HDMI-CEC** is ticked above. On a reboot every screen comes
  back on. An output the mixer uses keeps its signal (HDMI-CEC only). The
  endpoint manager turns the screens of many devices off and on at once, and
  so does the API (`POST /api/v1/display`).
- **Remote control (off by default):** see [The TV remote](#the-tv-remote).
- **Overlay:** see [Graphics over the video](#graphics-over-the-video-overlay).
- **Audio:** the first two channels play at the delay you set (80 ms by
  default). If a sender's audio arrives unevenly, the delay grows automatically
  so the sound doesn't drop out.

### The TV remote

With **Use the TV remote's buttons (HDMI-CEC)** ticked in an output's
settings, the buttons of the TV's own remote can switch that output. It is
off unless ticked, per output.

1. Turn on HDMI-CEC in the TV's settings. Brands give it their own name:
   Anynet+, SimpLink, Bravia Sync, VIERA Link and so on.
2. Tick the box and save the output. The player restarts. PiNDI then tells the
   TV it is a playback device called PiNDI and that it is the source to show,
   so the TV may switch to its input.
3. Open **Remote buttons** in the output's card and click **Add mapping**.
   Press a button on the remote within 20 seconds; while it waits, that button
   isn't passed on to the source or acted on. Then choose what it does:
   - **Next source** / **Previous source**: step through the channel list.
     With no channel list, they go through the NDI sources on the network,
     A–Z. While you step, the screen shows the list: the chosen source in the
     middle, two before it above and two after it below. The list goes 5
     seconds after the last press. It isn't shown on an output with an
     overlay of its own or a mixer role.
   - **Show a source…**: an NDI stream name, optionally with its source IP, or
     an `rtp://` or `srt://` address.
   - **Saved source (home)**: the stream in the output's settings.
   - **Blank**: a black screen, with the sound off.
   - **Splash screen**: the splash, with the sound off.

   Press Blank or Splash screen again, or any source button, to get the
   picture back.
4. Click **Save remote buttons**. This takes effect straight away and
   restarts nothing.

Things to know:

- **The TV decides which buttons it passes on.** Usually it passes the
  arrows, OK, the numbers, the colour buttons and play/pause/stop. It rarely
  passes channel and volume. If nothing shows up when you press a button, the
  TV is keeping that button for itself.
- A button held down acts once.
- A source picked with the remote lasts until the player restarts. Then the
  saved source plays again.
- An HDMI switch, AV receiver or adapter between the Pi and the TV often stops
  CEC from getting through.
- The last button received is shown in the card. The log (`cec:` lines) shows
  every button and what it did.

#### A remote on your phone

Each screen has a remote control page: **Remote** on its card, or
`https://<device>/remote/<output>` (for example `/remote/1`). Its buttons work
like the TV remote's: one mapped under **Remote buttons** acts on this device
(Ch+ / Ch− to change source, say), the others go to the device the picture
comes from (see below). The TV's own buttons (on and off, volume, mute) go to
the TV over HDMI-CEC; volume only on TVs that take it from a player. Holding a
button repeats it. The page works with the TV remote switched off too, for
screens without HDMI-CEC.

On a phone, *Add to Home Screen* (*Install app* on Android) opens it full
screen, like a remote app, straight to that screen.

#### Controlling the device the picture comes from

A streaming stick, Apple TV, disc player or computer connected to one PiNDI
can be controlled from every TV that shows it, with the TV's own remote.
Buttons you have mapped still do what you mapped them to; all the others go to
the PiNDI the picture comes from, and from there to the device, in one of two
ways:

- **As a Bluetooth remote** (most devices): the PiNDI pairs with the device
  as a Bluetooth keyboard and media remote, the standard kind Android TV,
  Google TV, Fire TV, Apple TV and computers take without installing
  anything. It uses the Pi's own Bluetooth (a PC needs a Bluetooth adapter).
  One input per PiNDI. Many USB adapters need firmware from Debian's
  `non-free-firmware` section: the installer adds it on a PC (Realtek, Intel
  and Qualcomm Atheros adapters) when the PC has internet access. An adapter
  plugged in before its firmware was installed needs unplugging and plugging
  in again (or a reboot).
- **Through a Pulse-Eight USB-CEC adapter**, for devices that obey HDMI-CEC:
  capturing the picture doesn't give PiNDI the device's HDMI-CEC line, so the
  HDMI cable goes through the adapter on its way to the capture card, and the
  adapter's USB plug into the same PiNDI.

To set it up:

1. On the PiNDI that captures the device, open the input's settings and
   choose under **Control from the TVs' remotes**, **Send the buttons to**:
   - **A Bluetooth remote**, and what the device is (Android TV, Google TV or
     Fire TV; Apple TV; a computer). Save. The first time, Bluetooth switches
     on at the next reboot (PiNDI keeps it off otherwise).
   - or the **USB-CEC adapter**, and turn on HDMI-CEC in the device's own
     settings.
2. Bluetooth: press **Pair** on the input's card, then pair from the device
   within two minutes. On a Fire TV: *Settings → Controllers & Bluetooth
   Devices → Other Bluetooth Devices → Add Bluetooth Devices*, and choose
   **PiNDI** with the device's name. No PIN is asked. It reconnects by itself
   after that; **Forget** removes the pairing.
3. Try it with the **Try** buttons on the input's card: they go the way a TV's
   buttons go.
4. On each TV's PiNDI, tick **Use the TV remote's buttons (HDMI-CEC)** as
   above. **Buttons you don't map** is already set to control the device. The
   status under Remote buttons names the source while its device can be
   controlled.

Good to know:

- **Volume, mute, power and input selection always stay with the TV.** They are
  never sent, and the capturing PiNDI refuses them.
- **Which buttons arrive is up to the TV.** Most pass the arrows, OK, Back, the
  numbers and the play buttons over HDMI-CEC; some fewer. Holding an arrow
  scrolls on the device.
- On the Bluetooth remote, OK is Enter, the arrows are arrow keys, Back is the
  device's Back (Esc on an Apple TV or a computer), and play, pause, rewind,
  fast forward and skip are media keys.
- It works for streams found by their NDI name (also when PiNDI carries them as
  H.264 over SRT by itself) and for this device's own inputs. It doesn't work
  for `rtp://` and `srt://` addresses, or on a mixer's outputs.
- **There is no password.** Once chosen, anything on the network that can
  receive the stream can press the device's buttons.
- Two TVs showing the same device control the same device: the last button wins.
- Copy protection (HDCP) can keep a capture card from showing a device's
  picture. This doesn't change that.

In `/etc/default/pindi`: `PINDI_IN<n>_REMOTE` (`bluetooth` or `cec`),
`PINDI_IN<n>_REMOTE_DEVICE` (`android`, `apple` or `pc`), `PINDI_IN<n>_CEC`
(the adapter) and `PINDI_OUT<n>_CEC_FORWARD=0` (don't pass buttons on).

### Graphics over the video (overlay)

An output can show a second NDI stream over its video: lower thirds, a logo, a
score. Set **Overlay stream** (and optionally its source IP) in the output's
settings and save. The player restarts.

- **Transparency comes from the sender.** The overlay stream must carry an
  alpha channel, which says how transparent each pixel is. CasparCG, vMix,
  OBS (with the NDI plugin), Resolume and NDI Tools can send one. This is not
  a chroma key. A stream without alpha isn't shown, and the output's card says
  so.
- **The display hardware blends it** on a layer of its own, so the video
  costs no extra time to show. Receiving the overlay still costs about as much
  as a second stream. At 1080p60 that's a lot for a Pi 3 or 4, so send
  graphics at 30 fps or less, or use a Pi 5.
- The overlay keeps its own aspect ratio, full screen, and follows the
  output's rotation and mirror.
- It shows **over video only**. When the main stream is lost, the splash
  comes back without the overlay, and the overlay returns with the video.
- The overlay stream's sound is not played. The sound is the main stream's.
- Senders of graphics often send a picture only when it changes. The last one
  stays up for as long as the sender is connected.

### Mixer mode (a switcher)

A PiNDI can switch between up to 10 NDI sources, like a small vision mixer
with cuts only. Set it up on the dashboard's **Mixer** tab:

- **Sources 1-10**: a stream name, optionally its sender's IP, and a short
  label for the buttons and the multiview.
- **Each output's role**: **program** (what goes on air), **preview** (what a
  cut puts on air next) or **multiview** (all sources in a grid, the program
  framed in red and the preview in green, with their labels). An output
  without a role plays its own stream as usual. The first set-up suggests
  program on output 1 and multiview on output 2.
- **Overlay** (optional): a stream with an alpha channel (lower thirds, a
  logo), shown over the program when switched on, like an output's own
  overlay. NDI PREVIEW and the multiview's program and preview views show it
  too while it is on.
- **Crossfade**: how long **AUTO** takes (0.5-3 s, 1 s by default).
- **Frame rates**: the preview (its screens and NDI PREVIEW) at 30 pictures a
  second by default, 15, or as received; the multiview's small views at 15 by
  default (30, 10 or 5). They are for the operator, and fewer pictures take
  less of the CPU. The program (its screens and NDI PROGRAM) as received by
  default, or 30: a 1080p60 source then goes out as 1080p30, for half the
  work. The sound is unchanged.
- **NDI outputs** (all on by default): the mixer sends **PROGRAM** (with the
  overlay and the sound), **PREVIEW** (with the overlay too) and **MULTIVIEW** on the network as NDI
  sources named `<device> (PROGRAM)` and so on, for a recorder, a stream (OBS,
  vMix) or another PiNDI. Each is 1920×1080. It is compressed only while
  something receives it, which costs CPU: on a Pi 5, receive one or two of them
  at a time. With the NDI outputs on, the mixer runs even without a display
  role, as a switcher with no screens.

Saving restarts the player. Then open **Open the mixer**, or go to
`https://<device>/mixer`. Signing in there returns to the mixer. Click a
source on the preview row, then **CUT**, or click the program row to put a
source on air directly. **AUTO** does the same with a crossfade. **BLANK** makes
the program black and silent (the overlay goes off with it); press it again to
return. The keys are the keyboard's, below; with Shift, a source's key puts it
straight on program. **FREEZE** holds the program picture (the sound goes on), for example
while a camera is moved; press it again to go live. A cut, AUTO or BLANK ends
it. Several
browsers can control the mixer at once, and each follows what the others do.

**On a phone or tablet**, open **Phone console**, or go to
`https://<device>/remote/mixer`: a full-screen control surface like a
hardware switcher's, with a program bus above a preview bus, the source on air
lit red and the preview green, and CUT, AUTO and the function keys below or
to the right. The keys are sized for the number of sources and the size and
orientation of the screen. Where two buses would make them too small to hit,
there is one: **PVW / PGM** at the top
chooses where a tapped source goes: to preview, or straight on air. The
overlay's button is there only when an overlay is set up. The keys turn grey
when the device stops answering, as what they show may be out of date. *Add to
Home Screen* opens it like an app, as with the
[TV remote](#a-remote-on-your-phone).

- **Cuts are instant.** The program and preview sources are both received in
  full all the time, so a cut swaps them without connecting to anything (one
  frame). Changing the preview connects to the new source, which takes a
  moment.
- **The multiview's program and preview views are NDI PROGRAM and PREVIEW.**
  They are the very pictures those outputs send (with the overlay, a fade,
  FREEZE, BLANK), made smaller, so they can't differ from what goes out. With
  no one receiving an NDI output, or with the NDI outputs off, the picture is
  still made the same way, just not sent.
- **On a PC the program and preview screens show those pictures too.** Each
  is made once in memory and handed to the screens, the multiview and NDI, so
  all three match and the preview screen has the overlay as well. NDI is only
  for other devices: the mixer never receives its own outputs. On a Pi the
  program screen lays the overlay over the video in its display hardware,
  which saves CPU (`PINDI_MIXER_COMPOSE=1` makes a Pi work like a PC).
- **The multiview's small views cost little.** They use the low-bandwidth
  stream every NDI sender offers (typically 640×360).
- **Tally:** senders that show tally (cameras, NDI Tools, OBS) light red for
  program and green for preview. The overlay's sender is on program while the
  overlay is on, and if it is also one of the sources, its multiview tile is
  framed red.
- **Sound** follows the program.
- **When the device can't keep up** (the program's receiver drops frames, or
  memory runs short), the preview, the multiview's small views and the overlay
  of NDI PROGRAM slow down until 30 s after it caught up; the program keeps
  its full rate. The mixer page and the keypad's CPU screen say "behind".
- **A program source that stops sending** stays on its last picture (no
  splash on air); its multiview tile says "no video". A cut to a source with
  no picture yet shows black until its first.
- Program and preview together cost about as much as two full streams, plus
  the multiview's small ones, plus the NDI outputs that are received. On a Pi 3 or 4, send the sources at 1080p30 or
  less, or use a Pi 5. Sources are taken as their sender's codec gives them
  (no conversion, even with an alpha channel); an interlaced source is noted
  in the log and received as whole frames, which costs more.

**A Stream Deck-style keypad.** A keypad with screens in its keys, plugged
into the PiNDI, runs the mixer, no computer needed. Supported: the 15-key
Mirabox "StreamDock" (sold as Streonor, Ajazz AKP153E and others, USB ID
1500:3005). Its keys, as seen from the front, unless changed:

| Row | Keys | Side screens |
| --- | --- | --- |
| Top | Sources 1-5 | CPU |
| Middle | Sources 6-10 | Temperature and memory in use |
| Bottom | Overlay, CUT, AUTO, BLANK, FREEZE | Network load: the busiest wired port, % of its link speed |

A source key puts that source on preview. Each source key shows its label,
framed red while on program and green while on preview, like the multiview;
"no video" when the source isn't live. Overlay, BLANK and FREEZE light up
while on. The side screens turn amber, then red, as the device gets near its
limits. It can be plugged in and out at any time. `PINDI_MIXER_DECK=0` in
`/etc/default/pindi` leaves it alone.

Other keypads can be added: each model is a driver in `player/` (like
`deck_mirabox.c`), listed in `deck_drivers[]` in `player/deck.c` (its USB ID,
grid, picture sizes and protocol), and its USB ID goes in
`90-pindi-deck.rules`. The default layout follows the grid: the controls on the
bottom row, the sources on the rows above.

Change any of the keys on the **Mixer** tab, under **Keypad**, while the keypad
is plugged in: each key can be a source, a control or nothing. Each model keeps
its own layout, and one that has not been set up starts with the default one;
"Back to the default layout" returns to it. The side screens are fixed.

**A keyboard.** Plugged into the PiNDI, a USB keyboard or number pad runs the
mixer too:

| Key | Does |
| --- | --- |
| 1-9, 0 | Source 1-9, 10 on preview |
| Space | Cut |
| T | Transition: AUTO, the crossfade |
| O | Overlay on or off |
| B | Blank on or off |
| F | Freeze on or off |
| Pause/Break | Lock the keyboard and the keypad, or unlock them |

While they are locked, their other keys do nothing: the multiview goes
dark grey, with a big padlock in its middle, and the keypad's controls say
LOCKED (by default its bottom row). The
web page and the API still work. The mixer unlocks itself when its last
keyboard is unplugged, or the player restarts.

Change the keys on the **Mixer** tab, under **Keyboard**: click a field and
press the key. Keys go by their place on a US keyboard; the number pad's digits
and Enter count as the main ones. While the mixer runs, the keyboard types
nowhere else, so nothing reaches the console (Ctrl+Alt+Del there would restart
the device). To log in at the console, untick the keyboard on the Mixer tab, or
stop the player.

The mixer can also be driven by the HTTP API (`POST /api/v1/mixer`, below),
for example from Bitfocus Companion and an Elgato Stream Deck.

### Outgoing streams

Capture devices send nothing until you enable them. An enabled device uses no
encoding CPU while no one is receiving it. If its picture stops (for example
the HDMI source is unplugged), receivers get black instead of a frozen frame.
When a switcher (vMix, TriCaster, ...) has the stream on program, the web
interface shows it **ON AIR** (or "on preview").

**Tally light**: an RGB LED on the Pi's GPIO pins shows the same at the camera.
Choose its pins under **Tally and light (RGB LED)** in the input's settings; each
input can have its own.

| LED | Meaning |
| --- | --- |
| Red | on air (on program) |
| Green | on preview |
| Blue | no picture from the capture device |
| Off | ready, not in use |

Switch the Pi off to wire it: each colour's leg through a resistor (330 ohm) to
its GPIO pin, and the common leg (the longest) to ground, or to 3.3 V (never
5 V) for a common anode LED. A pin can light one small LED; lamps and LED strips
need a transistor or driver board. Saving the settings lights red, green and
blue in turn, to check the wiring. GPIO 0-3, 14 and 15 aren't offered (HATs, I2C
and the serial port use them), and 18-20 not while they carry a bridge's audio.
In `/etc/default/pindi`: `PINDI_IN<n>_LED_RED`, `_LED_GREEN`,
`_LED_BLUE` (GPIO numbers) and `PINDI_IN<n>_LED_COMMON=anode`.

**Tally from a switcher**: NDI carries the tally itself, from the PiNDI mixer
too. Any other switcher can send it as **TSL UMD**, the standard tally protocol,
and then it also works for inputs sent as H.264 RTP or SRT. On the Inputs tab,
under Outgoing streams, **Tally from a switcher**: choose a port (the standard
has none of its own), and preferably the switcher's IP address, because TSL has
no password. Point the switcher's TSL output at this device and that port, and
give each input its **tally address**, the number the switcher uses for it.

- Versions 3.1, 4.0 and 5.0, over UDP and TCP, all on that one port; PiNDI tells
  them apart. In 4.0 and 5.0 red is on air, green is preview and amber is both
  (shown as on air). 5.0's screen number isn't used.
- TSL 3.1 has two lamps and doesn't say which is which. PiNDI takes tally 2 as
  on air and tally 1 as preview (as Ross and Tally Arbiter do); change it if
  they are swapped (Viz Mosart).
- The tally stays as it is until the switcher sends another, also if the
  switcher is switched off: many only send changes. After the settings are
  saved it is empty until the switcher's next message.
- Switchers without TSL (ATEM, OBS, vMix, ...) can use a program such as Tally
  Arbiter or Bitfocus Companion on a computer, which sends it for them.
- With NDI and TSL both, an input is on air if either says so.

In `/etc/default/pindi`: `PINDI_TALLY_PORT`, `PINDI_TALLY_FROM`,
`PINDI_TALLY_PROGRAM` and `PINDI_IN<n>_TALLY`.

Inputs are USB (UVC) capture devices (MJPEG, YUYV or UYVY) and HDMI-to-CSI-2
bridges on a camera connector.

**HDMI-to-CSI-2 bridges** (Toshiba TC358743 boards, e.g. C779 or C790): choose
what is on each connector under **Camera connectors** on the Inputs
tab, then restart. PiNDI writes the overlay into `config.txt`
(`PINDI_CSI_CAM0` / `PINDI_CSI_CAM1` in `/etc/default/pindi`, kept when
`install.sh` runs again) and the bridge appears as an input. There is no
capture mode to choose: the bridge takes whatever the HDMI source sends, raw
UYVY, with no MJPEG decoding. PiNDI gives the source an EDID (a display called
"PiNDI") offering only what the connector's CSI-2 lanes can carry, reads the
source's timings and sets up the whole pipeline, again whenever the source
changes mode or is plugged in. With **4 lanes** (both connectors of a Pi 5, CAM1
of a Compute Module; the board and ribbon cable need all four) that is up to
1080p60; with **2 lanes** (a Pi 3/4) up to 1080p30 and 720p60. A source that
insists on more says so in the status. Measured on a Pi 5: a 1080p60 PC desktop is
sent at 60 fps using about one CPU core.

**Bridge audio over I2S**: a bridge's sound reaches the Pi only through its
audio header, wired to the GPIO header: SCK/BCK to GPIO 18 (pin 12), WS/LRCK to
GPIO 19 (pin 35), SD/DATA to GPIO 20 (pin 38), and GND. Choose that bridge
under **HDMI audio (I2S)** in Camera connectors (`PINDI_CSI_AUDIO`), restart,
then set its input's **Audio** to "From the bridge (I2S)". PiNDI adds
`dtoverlay=tc358743-audio` to `config.txt` (sound card `tc358743`). One bridge
at a time: the Pi has one set of I2S pins, and the bridge drives their clock.
The EDID offers the source 48 kHz stereo only, because the bridge's clock sets the rate;
a source that sends 44.1 kHz anyway is named in the audio status. While the
source sends no sound, the status says so.

MJPEG from capture cards is decoded on two CPU cores (three with NDI|HX), so
1080p60 cards deliver their full frame rate. An output showing one of the
device's own inputs takes the picture and sound straight from it, without NDI
encoding and decoding (the status says "Direct from the capture input"); NDI
is then only encoded while another device receives the stream.

**Sending and showing at the same time on a Pi 3B** shares four slow cores,
one memory bus and one video unit. Measured with a 1080p60 capture card:
showing Full NDI 1080p60 leaves the outgoing stream about 10 fps; with NDI|HX
in both directions (hardware decoding and encoding) the display gets about
33 fps and the outgoing stream about 19 fps. A Pi 3B+ (with a fan) is CPU-bound
the same way: Full NDI both ways gives about 39 fps on screen and 7 fps out;
sending HX gives about 19 fps out and 22 fps on screen. Showing Full NDI
1080p60 alone, a 3B+ holds 59 fps. A Pi 3B or 3B+ is a one-input device:
three capture cards on a 3B+ got about 5 fps each. A Pi 4B showing Full NDI 1080p60
on one output and 1080p on the other (no capture) holds 60 fps with no dropped
frames at about 40% CPU and 66 °C, unthrottled. A Pi 4B sends one 1080p30
card as NDI|HX at the full 30 fps; two 1080p30 cards are CPU-bound by the
MJPEG decoding (21 and 14 fps with one of them Full NDI). Both as NDI|HX with
one card at 720p30 gives 24-27 fps each at about 95% CPU. A Pi 5 (1 GB, no
heatsink, room fan) shows two different Full NDI 1080p60 streams at 60 fps
each with no dropped frames, at about 38% CPU and 47-50 °C (10 minutes),
unthrottled, with 20-35 ms spent on the Pi; one stream on both outputs
(decoded once) takes about 16% CPU.

## NDI|HX

The standard NDI SDK sends and receives **Full NDI (SpeedHQ)** only.
Senders that can do both (e.g. NDI Screen Capture HX) automatically send Full
NDI to PiNDI. Cameras that only send HX will not show a picture.

To receive HX, put `Install_NDI_Advanced_SDK_v6_Linux.tar.gz` next to
`install.sh` instead; the installer then also installs FFmpeg's libavcodec,
which that SDK uses to decode H.264/HEVC. The sender chooses the codec; the
web interface shows which one a stream uses and how many frames per second
actually reach the screen. On a Pi 3 or 4, H.264 HX is decoded by the Pi's
hardware decoder (1080p60 on a Pi 3B and 4B). The decoder is shared, so a
Pi 4 with two different HX 1080p60 streams shows each at about 49 fps with
about 250 ms of delay; use Full NDI (or 30 fps HX) for the second one. The same
HX stream on both outputs is decoded only once. HEVC HX, and everything on a Pi 5
(which has no H.264 decoder), is decoded in software by the NDI library. That
manages only a few frames per second at 1080p on a Pi 3, but a Pi 5 shows two
H.264 HX streams (1080p30 and 720p60) at their full rate with 10-24 ms on the
Pi, at about 15% CPU: less delay than a Pi 3's hardware decoder (about 45 ms).
If a sender switches to HX while it is being shown, the next format check (at
most a minute later) moves a Pi 3/4 to its hardware decoder.

With the Advanced SDK on a Pi 3 or 4, an outgoing stream can also be sent as
**NDI|HX** (Codec under Outgoing streams): the Pi's hardware encoder makes
the H.264, so sending costs almost no CPU and a tenth of the bandwidth
(about 16 Mbit/s at 1080p60). Receivers need NDI|HX support (NDI Tools, vMix,
OBS and most NDI software have it).

The Pi 3/4 encoder manages about 1080p30: a 1080p60 card is sent at 25-30 fps
(frames the encoder has no room for are not even decoded). Encoder and HX
decoder share one video unit, so a Pi 3B/3B+ that both sends and shows HX at
1080p gets up to half a second of display delay. Measured with three Pis
sending to and showing each other over HX:

| Pi | Sends | Shows | CPU |
|---|---|---|---|
| 3B+, card at 1080p60 | 23 fps | 26 fps, 200-900 ms delay | 59% |
| 3B+, card at **720p60** | **50 fps** | 28 fps, 57 ms delay | 49% |
| 4B, card at 1080p60 | 28 fps | 2 streams, 0 drops, 33-40 ms | 86% |

So on a Pi 3B/3B+ that shows a stream too, send at 720p.

## H.264 RTP

A free, standard alternative to NDI|HX: no NDI Advanced SDK licence, low delay
and a few Mbit/s. The Pi's hardware encoder makes the same H.264 as for NDI|HX,
and it is sent as RTP (RFC 6184) to one address: a multicast group that any
number of receivers join, or a single receiver.

**Sending** (Inputs tab, Codec **H.264 RTP**; a Pi 3 or 4, as
a Pi 5 has no H.264 encoder): enter the destination, e.g. `239.255.0.1:5004`.

- The video goes to that port, the audio (48 kHz stereo, uncompressed L16,
  about 1.5 Mbit/s) to port + 2, and RTCP sender reports to port + 1 and + 3.
- The bit rate is automatic (as for NDI|HX, about 6 Mbit/s at 1080p30), or set
  in kbit/s.
- There is a keyframe at least every second, so a receiver that joins, or that
  lost a packet, has a picture again within a second.
- It is sent all the time, whether or not anyone receives it.
- The input's card has a **Download the SDP file** link (also
  `GET /api/v1/inputs/<n>/stream.sdp`). VLC opens it directly; ffmpeg needs
  `ffplay -protocol_whitelist file,udp,rtp -fflags nobuffer -flags low_delay stream.sdp`.

**Showing it on a PiNDI:** set the output's stream to `rtp://239.255.0.1:5004`
(a multicast group), or to `rtp://:5004` for a stream sent to this device's own
address. That works in the web interface, the HTTP API and the endpoint
manager's matrix, which lists every multicast RTP input of the devices it
manages. **Source IP** then accepts packets from that sender only.

- A Pi 3 or 4 decodes it in hardware. A Pi 5 decodes it with FFmpeg's
  libavcodec, which `install.sh` installs on a Pi 5. (A device updated with an
  update package keeps the packages it has: run `install.sh` once.)
- Other RTP senders work too (ffmpeg, GStreamer, OBS, hardware encoders):
  H.264 in single NAL unit, STAP-A or FU-A packets, without B-frames. Their
  audio is played if it is L16 on port + 2.
- Each picture is decoded as soon as its last packet arrives; there is no
  jitter buffer. With a PiNDI sender (or any sender whose clock is in step),
  the output shows the latency, as for NDI.

Good to know:

- **No discovery and no tally:** RTP streams are not in the list of NDI
  sources, and switchers can't mark them ON AIR.
- **No retransmission:** a lost packet costs the picture until the next
  keyframe, up to a second. Use a wired network and keep **Large network
  buffers** on (Device settings).
- **Multicast on a switched network:** without IGMP snooping (and a querier)
  the switches send multicast to every port, like broadcast. Over Wi-Fi,
  multicast goes at the slowest rate: send to the receiver's address instead.
- **Backup streams** are for NDI only.

## SRT

SRT (Secure Reliable Transport) carries the same hardware H.264, with the
audio, as an MPEG transport stream, and sends lost packets again within a
latency you choose (120 ms by default). So it also works over Wi-Fi, between
networks and over the internet, and it can be encrypted (AES, with a
passphrase). Like RTP it needs no NDI licence. VLC, ffmpeg, OBS, vMix and
hardware decoders and encoders all speak it. It needs libsrt, which
`install.sh` installs on every board. (A device updated with an update package
keeps the packages it has: run `install.sh` once.)

One end listens and the other calls it. Either end can do either.

**Sending** (Inputs tab, Codec **H.264 SRT**; a Pi 3 or 4):
enter the SRT address.

- `srt://:9000`: receivers call this device on port 9000, up to 8 at a time.
  Another PiNDI shows it with the stream `srt://<this device>:9000`; VLC opens
  the same address (Media → Open Network Stream). The endpoint manager's
  matrix lists these inputs.
- `srt://192.168.1.60:9000`: this device calls that receiver, and calls again
  whenever the connection drops.
- Add `?passphrase=<10 to 79 characters>` to encrypt (both ends need the same
  one), and `&latency=<ms>` for a slow or far network. The larger of the two
  ends' latencies is used. `streamid=` is passed on when calling.
- The audio is 48 kHz stereo PCM (SMPTE 302M, about 2 Mbit/s), so it isn't
  compressed, as over NDI. The bit rate is shared with RTP: automatic, or in
  kbit/s.
- The encoder runs only while a receiver is connected, and a receiver that
  connects gets a keyframe at once.

**Showing it on a PiNDI:** set the output's stream to
`srt://<sender>:<port>` to call the sender, or to `srt://:<port>` to wait for
it to call this device. Add `?passphrase=...` and `&latency=...` as above.
With `srt://:<port>`, **Source IP** accepts that sender only.

- It decodes as RTP does: in hardware on a Pi 3 or 4, with libavcodec on a
  Pi 5. A PiNDI sender's timestamps give the latency figure.
- Other senders work too (OBS, ffmpeg, vMix, hardware encoders): H.264 without
  B-frames. Their audio plays if it is SMPTE 302M, or AAC where libavcodec is
  installed (a Pi 5, or with the NDI Advanced SDK). HEVC isn't decoded.
- A picture whose packets didn't all arrive within the latency isn't shown,
  and the output waits for the next keyframe (from PiNDI: at most a second).

Good to know:

- **Passphrases** are kept in `/etc/default/pindi`. Device status, the API
  and the logs show `(encrypted)` instead. In an SRT address, write spaces,
  dollar signs, quotes, backslashes and backticks %-encoded: `%20`, `%24`,
  `%22` and `%27`, `%5C`, `%60`.
- **Firewalls:** the listening end needs its UDP port reachable. Behind a NAT
  router, forward it, or let the device behind the NAT call.
- As for RTP, there is **no discovery and no tally**, and **backup streams**
  are for NDI only.

## PiNDI to PiNDI: picked by itself

Between two PiNDIs nothing needs setting up: the stream is found by its NDI
name as always, and the two pick the best way to carry it.

- **The sender** (an input sent as Full NDI or NDI|HX, on a Pi 3 or 4 with
  libsrt) also *offers* the picture as H.264 over SRT, to PiNDI decoders only.
  The offer travels with the NDI connection, so other receivers (OBS, vMix,
  NDI Tools...) never see it. Nothing is encoded until a PiNDI takes it: the
  hardware encoder starts for the first and stops 10 s after the last. NDI|HX
  inputs pass on the H.264 they already make, at no cost. Each input offers on
  UDP port 9100 + its number (9101-9108), up to 8 decoders at a time.
- **The decoder** (a Pi 3 or 4, which decodes H.264 in hardware) connects over
  NDI, reads the offer, checks on the side that the sender has room, and then
  switches to SRT. The picture stays up meanwhile. Its status shows
  **H.264 over SRT (from a PiNDI sender)**. When SRT fails (the sender went,
  all 8 places are taken, a firewall), it goes back to NDI by itself and tries
  again a minute later (less often if it keeps failing, up to 16 minutes).

Why: about 6 Mbit/s per screen at 1080p30 instead of 100 or more for Full
NDI, and the decoding is done by the hardware decoder instead of the CPU.
One sender then feeds many screens on an ordinary gigabit network, with
no multicast or IGMP setup.

**Choosing:** each output's **From other PiNDIs** (Screens tab):

| Setting | What it does |
| --- | --- |
| Automatic (default) | SRT where the sender offers it and this device decodes H.264 in hardware (Pi 3/4); else NDI. A Pi 5 stays on NDI, which looks better when both are decoded in software. |
| NDI only | Never SRT: Full NDI picture quality, more bandwidth. |
| H.264 over SRT only | Never NDI video: a sender that doesn't offer SRT shows nothing (the status says why). NDI only finds the sender. |

On the sender, clear **Offer H.264 over SRT to PiNDI decoders** on the input
card to send NDI only. A stream set as `rtp://` or `srt://` is always
received that way, whatever these settings say.

SRT costs more delay than Full NDI: 40 ms to resend lost packets (the offer
uses 40 instead of SRT's usual 120, which a local network doesn't need), plus
the H.264 encoder and decoder. That's fine for lobby and hallway screens.

### Lip sync: screens in the room with the performers

Where the picture must keep up with the live sound, such as projectors
behind the singers, tick **Lowest delay** in the output's settings. That output then always receives Full NDI and shows
each frame at the next refresh, whatever its other settings say.

People notice a picture that trails the sound at about 45 ms, which is
2-3 frames at 60 fps for the whole chain from camera to screen. The rest of
the chain counts as much as PiNDI:

- **The projector or TV** is often the largest delay (30-100 ms): use its
  game or low-latency mode, turn off motion smoothing, keystone correction
  and noise reduction, and feed it its native resolution.
- **Send 60 fps:** every delay that is counted in frames halves.
- **Capture:** an HDMI bridge on the camera connector or a USB 3 card sending
  raw video (YUY2/UYVY) is quicker than a card sending MJPEG.
- **The camera's** own processing: use its low-latency mode if it has one.

Sound helps further back: it travels about 1 ft per ms, so 50 ft from the
stage the voice arrives about 45 ms late and a picture that is 2-3 frames
behind is in step there. The front rows and the performers are the ones who
see the difference. To measure the whole chain, film a clap and the screen
together in slow motion on a phone and count the frames between them.

## Recording to a USB drive

Plug a USB drive into a Pi 3 or 4 and it records its own inputs, by itself:
every input that is sent (**Send this input** on its card) is recorded, unless
it is unticked under **Recording to a USB drive** on the Inputs tab. When the
show is over, pull the plug. There is nothing to start or stop.

- **When:** as soon as the drive is plugged in (also when it is already in at
  power-up) and the input has a picture. When the HDMI source goes away, the
  file is closed; when it comes back, a new one starts.
- **What:** H.264 video from the Pi's hardware encoder (High profile, about
  10 Mbit/s at 1080p30, about 4.5 GB an hour; set under **Video bit rate**)
  with the sound as uncompressed 48 kHz stereo PCM (SMPTE 302M), in an MPEG
  transport stream: `PiNDI/<date>_<time>_<input name>.ts` on the drive. VLC and
  ffmpeg play them. For an editor, convert first, without re-encoding the
  video: `ffmpeg -i in.ts -c:v copy -c:a pcm_s16le out.mov`.
- **Power cuts:** the file is synced to the drive every second, and a
  transport stream that ends anywhere still plays up to there: at most the
  last second is lost (tested by cutting the power while recording). FAT and
  exFAT drives are marked "not cleanly removed" by that; the drive is checked
  and repaired automatically (`fsck`) every time it is plugged in.
- **Files:** a new file every 30 minutes, so files stay well under FAT32's
  4 GB limit, and a damaged file costs at most half an hour. Files are never
  overwritten: without network time the clock (and so the names) can be up to
  a minute behind after a power cut.
- **Drives:** exFAT, FAT32, NTFS or ext4. One drive at a time (the first one
  plugged in), mounted at `/media/pindi`. A Pi that boots from USB never uses
  its own disk. Other files on the drive are left alone.
- **Full:** with 256 MB left, recording stops (nothing is deleted); the
  Recording card and the log say so.
- **Removing the drive while running:** press **Stop recording and eject the
  drive** first. Recording starts again when a drive is plugged in.

Good to know:

- A Pi 5 can't record: it has no H.264 encoder.
- The hardware encoder manages about 1080p30 in all. A 1080p60 card is
  recorded at about 30 fps. An input sent as NDI\|HX, RTP or SRT shares the
  encoder with its own recording, so both get fewer frames: record inputs
  that are sent as Full NDI, or at 720p.
- The recorder reads the pictures the sender already decodes for this
  device's own display, so on a Pi 3 a recorded input is decoded even when
  no NDI receiver is connected (one CPU core at 1080p30 MJPEG).
- On a Pi 3B+, Ethernet, the capture card and the drive share one USB 2.0
  bus: a 1080p30 recording (about 1.3 MB/s) fits beside a Full NDI stream;
  use a USB 2.0 or 3.0 flash drive that writes at least 10 MB/s.

## Reading the log after a show

The log is kept on the memory card (Raspberry Pi OS keeps it in memory only;
PiNDI changes that), and written to the card every 10 s. So when something
didn't work at the venue, bring the device home and look: **System → View
logs** has every recent boot, and says how each one ended: **shut down or
restarted**, or **power lost** (with the time of its last entry). **Download
diagnostics** includes the previous boot's log too.

The network log (`pindi-netlog`) writes down what the network looked like,
whenever it changes:

- each wired link: up at which speed and duplex (and whether Energy Efficient
  Ethernet is active), or down (`no link`), flaps between two checks, and USB
  network adapters coming and going;
- whether traffic goes **both ways**: every minute a few devices heard in
  this device's subnet are asked (ARP) for their address. If none answers,
  `WARNING: ... this device hears the network but isn't heard`: the switch
  may be blocking it (port security, MAC filtering, a VLAN);
- the device's addresses, and whether they are static or from DHCP (and if
  DHCP gave none within 30 s);
- the other devices heard on the cable (from their ARP traffic) and the
  subnets they use. If none of them is in this device's subnet, it says so:
  `WARNING: no other device heard in this device's subnet (192.168.100.0/24),
  they use 192.168.1.0/24: check this device's IP address`;
- **address conflicts**: another device using this device's address
  (`ADDRESS CONFLICT: ... is also used by <MAC>`), checked by an ARP probe
  every minute;
- the NDI sources found, and power or cooling problems;
- every 5 minutes an `alive` line (uptime, temperature, links, traffic,
  recording), so the log shows about when the power went.

**Times:** a Pi has no battery clock. Without network time (NTP), it starts
from the time it last saved (every minute), so after a power cut the clock is
up to a minute behind. Tick **Times since the boot** in the log viewer for
times that are always right.

## HTTP API

The token is under **Device settings → HTTP API**. Send it as
`Authorization: Bearer <token>` or `X-API-Key: <token>`. Tokens in the URL
(`?token=`) are not accepted: URLs end up in logs and browser histories.
Request bodies can be JSON or form data.

The API is served over HTTPS only. A request with a token sent to `http://`
gets a 403. If it was the valid token, it has crossed the network unencrypted,
so it is replaced at once (Device settings shows a note): fix the client's URL
and give it the new token.

With the device's own (self-signed) certificate, don't just switch off
certificate checks (`curl -k` alone): pin the device's key instead, so an
impostor is refused. The pin is under **Device settings → HTTPS certificate**:

```sh
curl -k --pinnedpubkey "sha256//<pin>" -H "Authorization: Bearer $TOKEN" https://192.168.1.50/api/v1/status
```

`--pinnedpubkey` is checked even with `-k`. Clients that can't pin, such as
Bitfocus Companion's generic HTTP module, need either a certificate from a CA
they trust (upload it in Device settings), or a network you trust.

| Request | Body | Does |
| --- | --- | --- |
| `GET /api/v1/status` | | Device (with numeric `metrics` and the `update` state), outputs, inputs, visible sources and `recording` as JSON |
| `POST /api/v1/outputs/<n>/source` | `{"stream": "CAM 2", "source_ip": "", "backup": ""}` (any subset) | Switches output *n* live and saves it |
| `GET /api/v1/outputs/<n>/thumb.jpg` | | Output *n*'s current picture (404 for the first few seconds) |
| `GET /api/v1/inputs/<n>/stream.sdp` | | Input *n*'s SDP file, when it is sent as H.264 RTP |
| `POST /api/v1/mixer` | `{"preview": 3, "program": 1, "cut": true, "auto": true, "overlay": "toggle", "blank": "toggle"}` (any subset) | Mixer mode: sets preview and program, cuts or crossfades, switches the overlay and BLANK |
| `POST /api/v1/identify` | `{"output": 1}` (0 = all) | Shows the name on the screen for 15 s |
| `POST /api/v1/display` | `{"output": 0, "on": false}` (0 = all) | Turns screens off (HDMI-CEC Standby, no signal) or on |
| `POST /api/v1/restart` | | Restarts video and outgoing streams |
| `POST /api/v1/reboot` | | Reboots the device |
| `POST /api/v1/update` | the signed update package itself (`?downgrade=1` allows an older version) | Installs it like **System → Software update**, then reboots |
| `GET /api/v1/update` | | `{"state": "running" / "failed" / "done" / "", "log": "..."}` |
| `POST /api/v1/token` | `{"user": "...", "password": "..."}`, no token | The API token, for an administrator's user and password (same lockouts as signing in) |
| `GET /api/v1/settings` | | Device settings (name, time zone, NDI discovery, groups, transport, network buffers, daily reboot and OS update times, splash options) as JSON |
| `POST /api/v1/settings` | `{"timezone": "Europe/Berlin", "reboot_at": "04:30"}` (any subset) | Changes those device settings, checked as the form checks them |
| `POST /api/v1/session` | | A web interface session (cookie `pindi_session`) as the device's administrator: the endpoint manager opens the device's pages with it |

The full reference is in [docs/agent-api.md](../docs/agent-api.md).

Example:

```sh
curl -k --pinnedpubkey "sha256//<pin>" -H "Authorization: Bearer $TOKEN" -d stream="CAM 2" \
    https://192.168.1.50/api/v1/outputs/1/source
```

Wrong tokens are answered after a second's delay. They never lock anyone out:
the token is a random 192-bit value that can't be guessed, and a valid token
always works.

## Files

| Path | Contents |
| --- | --- |
| `/etc/default/pindi` | Settings (`PINDI_*`), documented in `pindi.conf`. Normally edited through the web interface. |
| `/etc/pindi/ndi-config.v1.json` | NDI Discovery Server, groups, machine name, receive transport, NDI licence (readable by root and `pindi-media` only) |
| `/etc/pindi/tls/` | The web interface's certificate and key (root and `pindi-web` only). The device's own is made again when its name or addresses change; an uploaded one is kept |
| `/usr/local/lib/pindi/pindi-web.py`, `/usr/local/lib/pindi/web-<hash>/` | The web interface (the package in `web/`, in a folder named after its contents; the previous version's is kept until the next installation) |
| `/usr/share/pindi/update-key.pub` | Public key that software updates must be signed with |
| `/var/lib/pindi/previous/` | Files the last installation replaced (for a manual rollback) |
| `/var/log/pindi-os-update.log` | Last operating-system update |
| `/etc/sysctl.d/90-pindi-ndi.conf` | Large network buffers (Device settings) |
| `/run/pindi/out<n>.overlay` | The overlay's state, source and picture |
| `/run/pindi/in<n>.levels` | The capture device's audio level, one line per second |
| `/run/pindi/in<n>.sdp` | The SDP file of an input sent as H.264 RTP |
| `/etc/pindi/api-token` | HTTP API token |
| `/etc/pindi/cec-remote.v1` | The TV remote's button mappings and channel lists (readable by root and `pindi-media` only) |
| `/run/pindi/out<n>.cec` | The remote control's state and the last button received |
| `/etc/systemd/network/20-pindi-wired.network` | Network settings |
| `/etc/wpa_supplicant/wpa_supplicant-wlan0.conf`, `/etc/systemd/network/25-pindi-wifi.network` | Wi-Fi settings (the password is stored only as the derived WPA key) |
| `/run/pindi/` | Live state from the player, sender and recorder (status, previews, `rec.status`, `in<n>.rec`); root never writes here |
| `/run/pindi-ctl/` | Live switches, Identify and screens turned off (`out<n>.power`), from the web interface to the player (root only) |
| `/run/pindi-bt/` | The Bluetooth remote's state and socket (`pindi-bt-remote`); its pairings are BlueZ's, in `/var/lib/bluetooth/` |
| `/media/pindi/PiNDI/` | Recordings, while a USB drive is in |
| `/run/pindi-usb/drive` | The recordings drive: device, file system, label, model, size |
| `/etc/udev/rules.d/90-pindi-usb.rules` | A USB drive plugged in starts `pindi-usb@<partition>` |
| `/etc/udev/rules.d/90-pindi-deck.rules` | The supported Stream Deck-style keypads are open to the player, for the mixer |
| `/var/log/journal/` | The log, kept across power cuts (`/etc/systemd/journald.conf.d/pindi.conf`) |

Services: `pindi` (splash and receiver), `pindi-sender` (outgoing streams),
`pindi-recorder` (recording, while a drive is in), `pindi-usb@<partition>`
(checks and mounts the drive), `pindi-netlog` (the network log),
`pindi-bt-remote` (the Bluetooth remote, when an input uses it), `pindi-web`
(web interface), `pindi-webd` (the web interface's privileged part),
`pindi-os-update` (operating-system updates). Logs:
`journalctl -u 'pindi*'` (`-b -1` for the boot before), or **View logs** in
the web interface.

## Security

- **Web interface:** HTTPS only (TLS 1.2 or later). Port 80 only redirects
  browsers asking for a page; sign-ins, forms and API calls sent there are
  refused (403), not redirected with their contents. Sign-in uses the Pi's own
  accounts and is limited to the `sudo` group. Session cookies are `Secure`,
  `HttpOnly` and `SameSite=Strict`, and every change needs the page's CSRF
  token.
- **Certificate:** the device's own self-signed certificate names its host
  name, `<name>.local` and current addresses, and is made again when they
  change. Device settings shows its fingerprint and public-key pin so clients
  can check it, or you can upload your own (see the HTTP API section).
- **Sessions:** changing a password signs that user out everywhere else.
- **Lockout:** after 5 failed sign-ins for one user name from one address in
  10 minutes, that name is locked out from that address for 10 minutes. Others
  behind the same address (NAT) can still sign in. After 30 failures from one
  address (any names), the whole address waits 10 minutes. Wrong API tokens
  don't lock anyone out (see the HTTP API section).
- **Request limits:** requests are size-checked before they are read, and idle
  connections are closed after 20 s. At most 8 connections from one address
  are handled at a time (64 in all), so one misbehaving client can't lock
  everyone out.
- **Privileges:** the player and sender run as the unprivileged `pindi-media`
  user (groups `video`, `audio`, `render`), in a systemd sandbox with a
  read-only system.
- **Web interface split in two:**
  - The part on the network, `pindi-web` (TLS, HTTP, pages, uploads), runs as
    the unprivileged `pindi-web` user on a read-only system. It can only read
    the device's state.
  - Every change goes through `pindi-webd`, a small root process with no
    network access, over a local socket only `pindi-web` can use. It checks the
    session and CSRF token itself: sign-in, passwords, settings, network,
    updates.
  - A flaw in the exposed part therefore doesn't give root.
  - Root never writes into a directory the media user can write to, so a
    compromised player can't redirect its writes.
- **Software updates** must be signed (see Updating).
- **Operating-system updates are off by default,** so nothing downloads or
  upgrades during a show. Under **Device settings**, set a daily time for them,
  ideally just before the daily reboot. You can also press **Install OS updates
  now** under System. Either needs internet access. Devices that never get OS
  updates miss security fixes. When no packages have been updated for 30 days,
  the Device card and every sign-in say so. Then turn OS updates on, or re-run
  `install.sh` (which runs `apt full-upgrade`) now and then.
- **Network exposure:** the device listens on 80/443 (web interface), 22 (SSH),
  5353 (mDNS) and the NDI ports (5960 and up). An output showing an H.264 RTP
  stream also listens on its UDP port and the next three; anyone who can send
  to them can put a picture on that screen, so use **Source IP** or a multicast
  group on a network you trust. An SRT output or input that listens (`srt://:port`)
  listens on that UDP port: use a passphrase, and **Source IP** on an output.
  LLMNR is switched off. SSH
  accepts the Pi user's password. Use a strong password, or SSH keys with
  `PasswordAuthentication no`, and keep the devices on a network you trust.
- **Diagnostics** leave out the NDI licence. Settings backups include it, so
  keep them private. Wi-Fi passwords and the API token are in neither.

## Built for unattended use

- The hardware watchdog reboots a hung system.
- The journal is kept on the card across power cuts (synced every 10 s) and
  capped at 64 MB, so logs never fill the SD card.
- Settings writes are synced to the SD card, so a power cut right after saving
  can't leave an empty file.
- **Configuration guard:** verified copies of `config.txt`, `cmdline.txt` and
  `/etc/default/pindi` are kept on the root file system (`/var/lib/pindi/guard`,
  another partition than the boot files). A file that is damaged (an SD card
  that lost a write, a FAT file left empty by a power cut) or changed by
  something other than PiNDI is put back from its copy: at boot, and every
  minute while the device runs. If a
  boot file was put back at boot, the device reboots once so the firmware reads
  the repaired file (at most twice an hour); if the settings were put back, the
  video and outgoing streams restart. A copy is only replaced after PiNDI
  changes the file, with content that checks out as read back from the card,
  and the copy is read back from the card too. The System card says when
  something was put back. To keep a file you edited by hand, run
  `sudo python3 /usr/local/lib/pindi/pindi-web.py --guard save`; otherwise it is
  changed back within a minute.
- The Device card warns about under-voltage and overheating.
- An optional daily reboot clears any slow build-up on installations that run
  for months.

### Flicker from LED lights

LED lights (Christmas lights, LED stage and house lights) flicker at twice
the mains frequency, 120 Hz in North America (cheap ones at 60 Hz). A camera
whose shutter doesn't stay open for whole flicker cycles catches them brighter
in one frame than the next. When its frame rate is close to the flicker's,
the brightness rises and falls slowly: a strobe. This happens at 50 or 60 fps
too, because the frame rate doesn't decide it; the shutter does.

The flicker is in the picture the camera makes, so the surest cure is the
camera itself:

- **Shutter** 1/60 s, or 1/120 s, on 60 Hz power (1/50 or 1/100 s on 50 Hz).
  For LEDs that flicker at 60 Hz, only 1/60 s or 1/30 s.
- **Frame rate** matching the power: 59.94/29.97 or 60/30 on 60 Hz, never 50/25.
- Broadcast and PTZ cameras often have a "flicker reduction", "anti-flicker"
  or "clear scan" setting in their menu.

PiNDI helps in two ways, under each input's **Settings**:

- **USB cameras** (webcams, USB PTZ cameras): **Anti-flicker** (60 Hz / 50 Hz)
  keeps the camera's automatic exposure to flicker-free times; a fixed
  **Shutter** (1/60 s, 1/120 s, ...) is surer. They are set at every start
  (`PINDI_IN<n>_ANTIFLICKER`, `PINDI_IN<n>_SHUTTER`); left empty, the camera
  keeps its own setting, for example from a PTZ camera's menu. The input's status
  shows what the camera took, or that it has no such setting. A shutter longer than a
  frame (1/30 s at 60 fps) can lower the frame rate. HDMI capture cards have
  none of this: set the camera behind them.
- **Deflicker** (any input, `PINDI_IN<n>_DEFLICKER`): evens the flicker out
  of the picture PiNDI sends (and shows on its own outputs). The picture is
  divided into 32 × 18 blocks, and each block's brightness is held to its own
  average over the last 0.25 s (**Fast flicker**, a shimmer), 1.5 s
  (**Slow strobe**, pulsing) or 3 s (**Very slow strobe**); choose a window
  longer than one pulse. **Strength** (`PINDI_IN<n>_DEFLICKER_STRENGTH`):
  - **Normal**: a block that changes by more than about a third (someone walks
    in, a lighting cue) starts afresh at once. Mild flicker only.
  - **Strong**: also flattens deep flicker, such as Christmas lights on their
    own controller that nearly go out between flashes (when the camera's
    anti-flicker doesn't help, this is usually why). A change that lasts
    longer than about 0.15 s is taken as real.
  - **Maximum**: corrects even more, but real changes of up to three
    quarters take up to the whole window to come through. Slower or smaller changes, such as a slow fade or someone moving
  slowly in front of the lights, may lag for the length of the window: it works
  best on cameras that don't move. It can't remove dark bands that roll through
  the picture (a rolling shutter); only the camera's shutter can. It adds CPU
  work to every frame; on a Pi 3 expect fewer frames. The status shows how much it evens
  out ("deflicker evening out up to 18%").

## Troubleshooting

- **A source stays at "connecting", or says "unreachable at 169.254...":** the
  sender announces an address this device can't reach, typically a Windows
  PC with a second network adapter that got no address (a Wi-Fi adapter
  next to the cable, or a cable without DHCP). The log names it ("announces
  169.254.x.x, which this device can't reach"). Turn the unused adapter off
  on the sender, or restart its NDI software after its network is up. If
  the same stream is also announced at a reachable address, that one is
  used. Or set the sender's real address as the source's IP (mixer
  sources, the overlay, an output's source IP): PiNDI then connects to the
  stream there, on the port it announces.
- **Pictures stall for seconds, sound drifts later, sources reconnect:** a
  sender on Wi-Fi. Full NDI 1080p is 100 Mbit/s or more per stream; use a
  cable for every sender.
- **"Power / cooling" warns about under-voltage:** use the official power
  supply (Pi 3: 2.5 A, Pi 4: 3 A, Pi 5: 5 A) and a short cable.
- **The output says "cannot display (too big)":** the stream is larger than
  this Pi can show (e.g. 4K on a Pi 3). Choose receive quality
  **Low-bandwidth preview** or send a smaller stream.
- **Dropped frames on a Pi 3:** one Full NDI 1080p60 stream can use most of
  the Pi 3's 100 Mbit/s link; the Device card shows the traffic.
- **Audio drops out for a second or two, worst in busy scenes:** Full NDI's
  bitrate follows the picture and can pass 100 Mbit/s per receiver in action
  scenes, more than a Pi 3's network port carries. Send the stream as
  **NDI|HX** (about 10 Mbit/s). Keep **NDI receive transport** on TCP and
  **Large network buffers** on (Device settings).
- **The picture of an NDI|HX stream freezes after 30 minutes, the sound goes on:**
  the NDI Advanced SDK is the evaluation build (no licence in Device settings);
  the outgoing stream's status says so. Send Full NDI, or enter the vendor name
  and ID of an NDI Advanced SDK licence (licensing@ndi.video).
- **Audio drops out on every receiver at once:** check the sender's log
  (`journalctl -u pindi-sender`). "the card sends silence" means the HDMI
  source itself went quiet: set the source's audio to stereo PCM (on a Fire
  TV: Surround Sound *Stereo*, Dolby Digital *Off*).
- **The latency figure says the clocks disagree:** sync the sender's clock (on
  Windows: `w32tm /resync`) and check the Clock line on the Device card.
- **An H.264 RTP stream shows nothing** (the splash says it is waiting for
  it): check the sending input's status ("sending H.264 RTP to ..."), that the
  output's port is the one the sender sends to, and that **Source IP** is the
  sender's address or empty. Multicast doesn't cross routers or VLANs unless
  they are set up for it; try sending to the receiver's address. "cannot
  decode H.264 here" on a Pi 5: libavcodec is missing, run `install.sh` once.
- **An SRT stream shows nothing:** the output's status says why. "cannot
  connect: wrong or missing passphrase": the passphrases differ.
  "cannot connect: ..." with another reason: the sender isn't listening there,
  or a firewall blocks the UDP port. "cannot receive SRT: libsrt is not
  installed": run `install.sh` once. "cannot decode HEVC (H.265) here": set
  the sender to H.264.
- **The device couldn't be reached at the venue, but works at home:** open
  **View logs**, choose that boot, and look for `pindi-netlog`'s lines: the
  link (`no link`, or the speed), `WARNING: no other device heard in this
  device's subnet` (a static address that doesn't fit that network), or
  `ADDRESS CONFLICT` (another device has its address). The Pi 3B+'s network
  lights: amber is a gigabit link, green a 10/100 link, so amber alone is
  normal.
- **Nothing is recorded:** the Recording card says why: `no USB drive`, a
  file system it can't use (the log names it), `waiting for the input` (the
  input isn't sent, or its device isn't plugged in), `no signal`, or the
  drive is full.
- **LED lights flicker or pulse on camera:** see
  [Flicker from LED lights](#flicker-from-led-lights).
- **Sending a problem report:** **Download diagnostics** collects the version,
  settings, status and logs (this boot and the one before) in one file.
