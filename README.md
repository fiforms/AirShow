

# AirShow

A free, open-source, cross-platform screen mirroring receiver. Turn any computer into a wireless display that accepts screen mirrors from phones, tablets, and other computers.

**Think AirServer, but free.**

## About this fork

This is [fiforms/AirShow](https://github.com/fiforms/AirShow), a fork of [zitlem/AirShow](https://github.com/zitlem/AirShow) built on upstream v0.2.0 (including the fixes already merged there). What it adds: Builds from this fork have versions like `0.2.0+fiforms2`; run `airshow --version` to see exactly which build you have and which optional features (such as RIST) it includes.

**New receivers**
- **SRT and RIST streams**: receive from OBS, ffmpeg, vMix or hardware encoders, as listener or caller, with passphrase / pre-shared-key encryption and RIST multicast. Off until configured; see [docs/streams.md](docs/streams.md). RIST needs librist at build time (optional).
- **Android over Wi-Fi Direct** for Miracast (Samsung Smart View / DeX and other sources), on Linux receivers.

**More control**
- **A documented config file** ([docs/configuration.md](docs/configuration.md)), with the settings location printed at startup.
- **Choose which protocols run**: `--policy open|closed`, `--enable`, `--disable`, or the `[protocols]` settings.
- **Video**: a size cap (`--max-resolution`), hardware decoding with automatic software fallback, a switch to turn acceleration off (`--no-hw-accel`), and correct handling of rotated phone video.
- **When a second stream starts**: `--when-busy replace|reject`, one decision for every protocol.
- **Remembered devices** (`--approval`, `--list-remembered`, `--forget-remembered`) and kiosk options (`--quit-keys`, `--on-session-start` / `--on-session-end` hooks, systemd notification).

**Packaging and quality**
- **Debian 13 / Raspberry Pi OS packages** (arm64 and amd64) and an AppImage, built and smoke-tested in CI on every platform.
- A **security review** of everything that parses network input, with the fixes and malformed-input tests ([docs/security-review.md](docs/security-review.md)).
- DLNA playback and approval fixes.

## Supported Protocols

| Protocol | Source Devices | Status |
|----------|---------------|--------|
| **AirPlay** | iPhone, iPad, Mac | Working (needs device testing) |
| **Google Cast** | Chrome browser (desktop) | Implemented (Cast Streaming receiver), needs device testing |
| **Miracast** | Windows 10/11, Android (Samsung Smart View / DeX and other Wi-Fi Direct sources) | Working on Linux receivers (tested with Windows 11, and a Samsung Galaxy S23 Ultra to a Raspberry Pi 4); see [Miracast discovery](#miracast-discovery-linux) and [Android](#android-wi-fi-direct) |
| **DLNA** | Any DLNA controller app | Working (needs device testing) |
| **SRT / RIST stream** | OBS, ffmpeg, vMix, hardware encoders, or any SRT or RIST server | Working, off until configured; see [SRT and RIST streams](docs/streams.md) |

## Features

- **Multi-protocol** --- one app receives from any device
- **Fullscreen receiver** with correct aspect ratio (letterboxed when needed)
- **Connection status HUD** showing device name and protocol
- **Audio playback** with mute toggle
- **Hardware H.264 decode** with automatic software fallback
- **Security controls** --- device approval prompts, PIN pairing, LAN-only filtering
- **Windowed mode** (`--windowed` flag) for development and testing
- **Close button + mute** appear on mouse hover

## Quick Start

### Download (no install)

Prebuilt builds are on the [Releases](https://github.com/zitlem/AirShow/releases) page. Nothing is installed — each one runs in place:

| Platform | Download | Run |
|----------|----------|-----|
| Windows 10/11 (x64) | `AirShow-windows-x64.exe` | Double-click it |
| Windows 10/11 (x64), as a folder | `AirShow-windows-x64.zip` | Unzip anywhere, run `AirShow\airshow.exe` |
| macOS 15+ (Apple Silicon) | `AirShow-macos-arm64.dmg` | Open the .dmg and run AirShow (or drag it anywhere). It isn't notarized: the first time, right-click → **Open**. |
| Linux (x86_64, glibc 2.35+) | `AirShow-linux-x86_64.AppImage` | `chmod +x AirShow-*.AppImage && ./AirShow-*.AppImage` |
| Debian 13 / Raspberry Pi OS (arm64, amd64) | `airshow_<version>_arm64.deb` / `_amd64.deb` | `sudo apt install ./airshow_*.deb`, then run `airshow` (installed, not in place) |

The Windows `.exe` unpacks itself to `%LOCALAPPDATA%\AirShow\app` the first time, which takes a little longer, and reuses that copy afterwards. To update, download the new `.exe`; your settings are kept and the old copy is removed. To see the output of command-line options such as `--list-remembered`, use the `.zip`.

On a minimal Linux install the AppImage may also need `libOpenGL.so.0` (`sudo apt install libopengl0` on Ubuntu and Debian).

Device discovery (AirPlay, Google Cast, Miracast) needs nothing extra: AirShow uses the system's mDNS service on macOS and Linux (Avahi) where there is one, and otherwise, including on Windows, answers mDNS itself with its built-in responder. On Windows, allow AirShow through the firewall on private networks when asked.

### Receiver window

A manual launch opens the idle screen in full screen (or in a normal window
with `--windowed`). After a session the idle screen stays visible with the
receiver name and any configured PIN.

For login startup use `airshow --background`. The window starts hidden and
comes forward for a connection, an AirPlay pairing PIN or an approval prompt.
If pairing does not lead to a session, the PIN display times out after one
minute. Unanswered approval prompts expire after 15 seconds for AirPlay and
DLNA, or 60 seconds for Cast. The window hides again when there is no active
session, pairing prompt or approval request.

In background mode, closing the window ends the current session, including
audio playback, and hides the window. AirShow stays ready for the next sender.
Stop the process to quit (for example with SIGTERM on Linux). On Linux,
launching AirShow again from the desktop brings forward the running receiver.
A second `--background` launch leaves it hidden.

### Configuration

AirShow has no settings screen; settings live in a file you edit by hand (on Linux, `~/.config/AirShow/AirShow.conf`). AirShow prints its version and `Using config from ...` at startup and for `--help` (`airshow --version` prints the version and build details, such as whether RIST is included), and the file starts with a comment pointing to the list of options. See [docs/configuration.md](docs/configuration.md) for every option.

### Miracast discovery (Linux)

Windows only lists a wireless display in **Connect** (Win+K) after it has seen the display over Wi-Fi Direct. The stream itself then runs over your normal network. On Linux, AirShow asks wpa_supplicant to answer Windows' Wi-Fi Direct scans. Your Wi-Fi connection is not touched. This is **on by default** and needs:

- a Wi-Fi adapter with Wi-Fi Direct (P2P) support (`iw list` shows `P2P-device`), managed by wpa_supplicant (the default with NetworkManager);
- permission to use wpa_supplicant's D-Bus API. On Debian/Ubuntu, add your user to the `netdev` group, then log out and back in:

  ```bash
  sudo usermod -aG netdev $USER
  ```

  This lets every program you run control wpa_supplicant over D-Bus: for example, change which network you connect to, add or remove saved networks, or disconnect. It does not reveal saved Wi-Fi passwords. If you'd rather not grant that, leave it out: AirShow then logs why Win+K discovery is unavailable and carries on.

At startup AirShow logs either `WifiDirectBeacon: discoverable in Windows Connect (Win+K)` or the reason it can't be. Without it, AirPlay, Cast and DLNA work as usual, but AirShow won't appear in Win+K.

**What it changes, and what others can see.** While AirShow runs, wpa_supplicant's Wi-Fi Direct device uses AirShow's receiver name and advertises this computer's host name (for example `my-laptop`). These Wi-Fi Direct replies are not encrypted: any Wi-Fi device in radio range can read them, including devices that aren't on your network. The adapter also listens for Wi-Fi Direct scans 200 ms of every 2 seconds. On adapters with a single radio (such as a Raspberry Pi's), the radio leaves your network's channel meanwhile, and some traffic sent to it is lost (about 1 in 30 mDNS queries; at a longer listen, discovery of this computer by AirPlay or Cast senders became unreliable). While someone is casting (any protocol), AirShow pauses the listening: on a single-radio adapter it takes the radio off your network's channel, and a stream arriving meanwhile loses packets. The receiver can't be discovered until the session ends.

**Putting things back.** AirShow saves the previous Wi-Fi Direct settings and restores them when it exits, including on Ctrl+C, `kill`, or `systemctl stop`. If it is killed with `kill -9` or crashes, the next start restores them (with or without the beacon). Restarting wpa_supplicant also clears them.

**Turning it off.**

- For one run: start AirShow with `--disable wifi-direct` (see [Choosing protocols](#choosing-protocols)).
- Permanently: add this to the settings file (`~/.config/AirShow/AirShow.conf`):

  ```ini
  [protocols]
  wifi-direct=false
  ```

  The older `--no-beacon` switch and `wifiDirectBeacon=false` under `[miracast]` still work but are **deprecated**; use the forms above.

With the beacon off, AirShow does not touch wpa_supplicant, won't appear in Win+K, and doesn't accept Android connections. AirPlay, Cast and DLNA are unaffected.

### Choosing protocols

Each protocol can be switched on or off. A disabled protocol is not advertised, its handler is not started and its port is not opened. The names are `airplay`, `cast`, `dlna`, `miracast` (Windows, over the network), `wifi-direct` (the Win+K beacon; carries Miracast, so it needs `miracast`), `wifi-direct-sources` (accepting Wi-Fi Direct connections from Android phones; needs `wifi-direct`) and `airshow`.

**Windows only, no Android.** `--disable wifi-direct-sources` keeps AirShow in Win+K but ignores Wi-Fi Direct requests from phones. Windows connects over your network (MS-MICE), so only a computer on that network can start a session; a Wi-Fi Direct group needs only radio range, and forming one moves a single-radio adapter off your network's channel. Under `policy=closed`, enable `miracast` and `wifi-direct` for the same result. A closed-policy file written before `wifi-direct-sources` existed therefore no longer accepts Android until you add `wifi-direct-sources=true`.

With `--approval known-only`, AirShow also ignores a Wi-Fi Direct request from a phone that isn't remembered, before any group forms, so a stranger can't make the radio leave its channel. (The phone's address can be spoofed by someone who has seen it, so this narrows the exposure rather than closing it.)

There are two policies for protocols you don't mention:

- **`open`** (default): everything is on, including protocols added in later versions, unless you disable it.
- **`closed`**: everything is off unless you enable it. Only the protocols you list run, so an upgrade never turns anything new on.

Set the policy and the exceptions in the settings file (`~/.config/AirShow/AirShow.conf`):

```ini
[protocols]
policy=closed
airplay=true
cast=true
```

or on the command line, which overrides the settings file for that run. `--enable` and `--disable` take comma-separated names and can be repeated:

```
airshow --disable miracast,dlna              # open policy minus two protocols
airshow --policy closed --enable airplay     # only AirPlay
```

A command-line switch that changes nothing, such as `--disable dlna` under `--policy closed` (everything is off already) or `--enable cast` under `open`, stops AirShow from starting, because it usually means the policy isn't what you think. The same name in both `--enable` and `--disable` is an error too. In the settings file, a line that changes nothing is only logged as a warning. An unknown name is an error, so a typo can't leave a protocol on by accident. AirShow logs which protocols are on at startup.

### Video size and hardware acceleration

Two settings apply to every protocol (AirPlay, Cast, DLNA, Miracast, SRT/RIST and the AirShow sender).

**Largest video size.** Frames bigger than the limit are scaled down before they are drawn, keeping their shape; smaller video is never enlarged. The limit is a height in pixels (the frame must fit in `height × 16/9` by `height`, either way up, so a vertical phone video fits too). The default is 1080. A 4K/60 clip decoded in hardware still has to be copied to the CPU for drawing: scaling it first is what keeps that affordable (a rotated 4K/60 HEVC clip used about 30% CPU at 1080 and could not play in real time without it).

```ini
[video]
maxResolution=1080     ; 720, 1080, 1440, 2160 (or 4k), or none for no limit
```

For one run: `airshow --max-resolution 720` (or `none`). The command line overrides the settings file. This is the size AirShow *shows*; what a Miracast source is asked to *send* is `maxResolution` under `[miracast]`.

**Hardware acceleration.** Where the GPU supports it (VA-API on Intel and AMD, the `va` GStreamer plugin: `vah264dec`, `vah265dec`, ...), AirShow decodes H.264 and similar video on the GPU, and converts, rotates and scales it there too. To turn that off in every protocol and use software decoding only, for example when a driver misbehaves:

```ini
[video]
hardwareAcceleration=false
```

For one run: `airshow --no-hw-accel`. AirShow logs the choices at startup (`Video: max height 1080, hardware acceleration on`) and the decoder it picked for each session (`H.264 decoder: vah264dec`).

If the GPU decoder fails on a stream (an unsupported format such as 4:4:4 H.264, or a faulty driver), AirPlay, AirShow and Miracast print `hardware decoding failed, falling back to software decoding` and carry on in software for that session. The next session tries the GPU again.

### When a second stream starts

AirShow shows one stream at a time. What happens when another sender starts while one is showing is the same for every protocol (AirPlay, Cast, DLNA, Miracast, AirShow, SRT/RIST):

| `whenBusy` | A new stream from another device, or on another protocol… |
|---|---|
| `replace` (default) | …ends the one on screen and takes over, once it has been approved. |
| `reject` | …is refused; the one on screen carries on. |

The device that is already showing is never "another": a DLNA controller sending its next video, a Cast sender loading another, a Miracast source reconnecting all just continue. A refused sender is turned away the way its protocol does it: DLNA answers error 715 (content busy), AirPlay and Miracast refuse the connection, Cast and AirShow close it.

Set it in the config file (`[receiver]`, see [docs/configuration.md](docs/configuration.md)):

```ini
[receiver]
whenBusy=reject
```

or for one run: `airshow --when-busy reject`. The new device still goes through the approval prompt first, so a device you haven't approved can't interrupt a stream either way.

SRT and RIST listeners take one sender at a time, so a second SRT or RIST sender is refused while one is connected, whatever the setting; they do replace (or are replaced by) streams of other protocols.

### Android (Wi-Fi Direct)

Android phones that still offer Miracast (Samsung Smart View and DeX, and "Screen mirroring" on several other brands; not Pixels, which only offer Google Cast) don't use the network you're on. They form a Wi-Fi Direct link with the receiver and stream over it. On Linux, with the beacon on (above), AirShow shows up in the phone's list under its receiver name and accepts these connections:

1. The phone asks to connect. AirShow offers push-button pairing, so there is no PIN to type. A phone that insists on PIN pairing is turned away.
2. AirShow accepts. The phone becomes the Wi-Fi Direct group owner and hands out the addresses (the phone is `192.168.49.1`).
3. AirShow shows the usual approval prompt, then connects to the phone and the mirroring starts.

It needs the same Wi-Fi adapter support and `netdev` permission as Win+K discovery, and also:

- **NetworkManager** (the default on Debian, Ubuntu and Raspberry Pi OS) has to create the link, because it removes Wi-Fi Direct links it didn't create itself. AirShow asks it for a temporary connection that is never saved. This needs NetworkManager's permission to control the network, which an active local session has by default (a desktop login, or a kiosk unit with `PAMName=login`), and Debian's rule for `netdev` members in such a session. Without NetworkManager, AirShow connects through wpa_supplicant directly, but something else has to set up the link's address.
- The Wi-Fi Direct link shares the adapter with your normal connection. On a Raspberry Pi 4 both run side by side on the built-in Wi-Fi.
- **Adapter support varies (YMMV).** Android Miracast is tested working on Linux. On a Raspberry Pi it works while the Pi stays connected to Wi-Fi. On at least one laptop Wi-Fi card, running the Wi-Fi Direct link at the same time as a normal connection crashed the card's driver; there it only works with the normal Wi-Fi connection disconnected first. If your Wi-Fi drops or the driver crashes when a phone connects, disconnect from your Wi-Fi network (use Ethernet if you need a network) before casting.
- **Dropping Wi-Fi for you.** With NetworkManager, AirShow can disconnect the Wi-Fi network while a phone's link forms and reconnect it afterwards (the network is gone for the length of the session; on a Pi reached over Wi-Fi, so is your SSH session). The `dropWifi` setting controls it: `auto` (default) leaves Wi-Fi alone until a phone's link has failed while Wi-Fi was connected, then disconnects for the next attempt, so the first try on such an adapter fails and you cast again. `always` disconnects every time; `never` never does. `--keep-wifi` means `never` for one run.

  ```ini
  [miracast]
  dropWifi=always
  ```

**Wi-Fi power saving** makes the stream arrive in bursts with lost packets: the picture tears and the phone reports an unstable connection. The Debian package installs a udev rule (`/usr/lib/udev/rules.d/60-airshow-wifi-direct.rules`, needs `iw`) that turns power saving off on Wi-Fi Direct links only, so it costs no battery while nobody is casting. On a kiosk that is always plugged in, also turn it off for the normal connection. With NetworkManager, put this in `/etc/NetworkManager/conf.d/90-wifi-powersave-off.conf`:

```ini
[connection]
wifi.powersave = 2
```

**Resolution.** A Raspberry Pi decodes Miracast video in software, and can't keep up with 1080p: frames back up and the picture falls seconds behind. On ARM boards without VA-API hardware decoding, AirShow therefore offers sources at most 720p30 (a phone screen still looks sharp on a TV). To choose yourself, set `maxResolution` to `720` or `1080` (default `auto`):

```ini
[miracast]
maxResolution=1080
```

**What others can do.** Like with a TV, anyone in Wi-Fi range can start a Wi-Fi Direct connection to the receiver; whether mirroring starts is then up to the approval prompt (or PIN). The Wi-Fi Direct link only reaches this computer, not your network. One phone can be connected at a time.

### SRT and RIST streams

AirShow can show a live SRT or RIST video stream, listening for a sender or connecting out to a stream server. It is off until you set it up in the settings file. See [docs/streams.md](docs/streams.md) for setup, options and security. With `whenBusy=replace` a stream replaces, and is replaced by, other protocols, but a second SRT/RIST sender is always refused while one is connected.

## Build from source

### Linux (Ubuntu/Debian)

AirShow needs **Qt 6.8 or newer**. Ubuntu 25.04+ / Debian 13 ship it (`qt6-base-dev qt6-declarative-dev`); on Ubuntu 24.04 install Qt 6.8 with the [Qt online installer](https://www.qt.io/download-qt-installer) or [aqtinstall](https://github.com/miurahr/aqtinstall) and pass `-DCMAKE_PREFIX_PATH=<qt>/gcc_64`.

```bash
sudo apt install \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav \
  libssl-dev libavahi-client-dev libavahi-compat-libdnssd-dev \
  libupnp-dev libplist-dev libprotobuf-dev protobuf-compiler \
  libgtest-dev libgmock-dev ninja-build cmake pkg-config
git submodule update --init
./build-and-run.sh            # add --windowed for a normal window
```

### Debian package (Debian 13, Raspberry Pi OS)

`debian/` builds a `.deb` for Debian 13 (trixie) and Raspberry Pi OS based on it. From any Linux machine with Docker:

```bash
git submodule update --init
packaging/debian/build-deb.sh arm64 dist   # 64-bit Raspberry Pi OS; or amd64
```

Building arm64 on an x86 machine runs under qemu (`sudo apt install qemu-user-binfmt`), which is slow; building on the Pi itself is faster:

```bash
sudo apt install build-essential
sudo apt build-dep ./
dpkg-buildpackage -us -uc -b                # writes ../airshow_*.deb
```

### Kiosk and signage integration

AirShow doesn't manage the rest of the display, but your own scripts can react when someone starts or stops casting. For example, they can hide a fullscreen browser while a session is on screen. `--on-session-start` and `--on-session-end` run a shell command, with the sender's name and protocol in the environment. Under systemd, a `Type=notify` unit reports ready once AirShow's window is on screen. `--approval known-only` admits only senders approved before (no prompt), and `--quit-keys` exits on a given key, e.g. a remote control button. [docs/session-hooks.md](docs/session-hooks.md) gives the details and a worked example for labwc and Chromium. The Debian package installs it as `/usr/share/doc/airshow/session-hooks.md`.

### macOS (Homebrew)

```bash
brew install qt gstreamer openssl libplist libupnp protobuf googletest ninja cmake pkgconf
git submodule update --init
./build-and-run.sh
```

### Windows — build from source (MSYS2)

Install [MSYS2](https://www.msys2.org/), open the **UCRT64** shell and run:

```bash
pacman -S --needed git mingw-w64-ucrt-x86_64-{toolchain,cmake,ninja,pkgconf,qt6-base,qt6-declarative,qt6-tools,gstreamer,gst-plugins-base,gst-plugins-good,gst-plugins-bad,gst-plugins-ugly,gst-libav,openssl,libupnp,libplist,protobuf,gtest}
git clone --recursive https://github.com/zitlem/AirShow.git && cd AirShow
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
packaging/windows/package.sh build dist/AirShow   # optional: self-contained folder
```

Neither the Bonjour SDK nor Bonjour itself is needed: AirShow's built-in mDNS responder handles discovery.

## Manual Build

```bash
cmake --preset linux-debug    # or macos-debug / windows-msys2-debug
cmake --build build/linux-debug
./build/linux-debug/airshow
```

## Architecture

```
src/
  main.cpp                    # Application entry point
  pipeline/                   # GStreamer media pipeline (appsrc, uridecodebin, webrtcbin, MPEG-TS)
  protocol/                   # Protocol handlers
    ProtocolHandler.h          # Abstract interface
    ProtocolManager.h          # Handler registry
    AirPlayHandler.h           # AirPlay 2 via UxPlay
    DlnaHandler.h              # DLNA DMR via libupnp
    CastHandler.h              # Google Cast via CASTV2 protobuf (TLS on port 8009)
    MiracastHandler.h          # Miracast over Infrastructure (MS-MICE)
    StreamHandler.h            # SRT stream receiver (listen or poll)
  discovery/                  # mDNS/SSDP service advertisement
    DiscoveryManager.h         # Advertises all protocols
    WifiDirectBeacon.h         # Wi-Fi Direct discovery for Windows Win+K (Linux, via wpa_supplicant)
    AvahiAdvertiser.h          # Linux mDNS backend
    UpnpAdvertiser.h           # DLNA SSDP backend
  security/                   # Connection approval, PIN, network filter
    SecurityManager.h
  settings/                   # QSettings persistence
    AppSettings.h
  ui/                         # Qt Quick/QML bridges
    ReceiverWindow.h
    ConnectionBridge.h         # HUD state + approval dialog
    AudioBridge.h              # Mute toggle
    SettingsBridge.h           # Settings exposure to QML
  platform/
    WindowsFirewall.h          # Windows firewall rule registration
qml/
  main.qml                    # Root window
  HudOverlay.qml              # Connection status overlay
  IdleScreen.qml              # Waiting screen + PIN display
  ApprovalDialog.qml           # Device approval prompt
```

## Technology Stack

| Component | Technology |
|-----------|-----------|
| Language | C++17 |
| GUI | Qt 6.8+ / Qt Quick / QML |
| Media Pipeline | GStreamer 1.26.x |
| Video Rendering | GStreamer appsink → Qt `VideoFrameSink` |
| AirPlay | UxPlay (embedded) |
| DLNA | libupnp (pupnp) |
| Google Cast | protobuf + OpenSSL (TLS, AES-CTR) + Cast Streaming over UDP |
| Miracast | MS-MICE (TCP/RTSP), Wi-Fi Direct (WFD RTSP) via wpa_supplicant / NetworkManager D-Bus |
| Discovery | Avahi (Linux), Bonjour (macOS), built-in mDNS responder (Windows, or wherever there is no system one) |
| Build | CMake + Ninja |
| Crypto | OpenSSL 3.x / 4.x |

## Security

AirShow includes three security layers:

1. **Device Approval** --- new devices trigger an Allow/Deny dialog before mirroring starts. The dialog works without a mouse (kiosks, remote controls that act as keyboards): Enter picks the highlighted button (Allow at first), the arrow keys and Tab switch, Esc denies. Approved devices are remembered: AirPlay devices by their device ID, Windows (Miracast) by its source ID, Android phones (Miracast) by their Wi-Fi Direct device address (phones that randomize it are asked again after it changes), Google Cast senders by IP address. DLNA senders are asked once per run of AirShow, when they start a cast, and the approval is kept in memory only (an IP address is no device identity, so it is never saved); only approved senders can control playback. These identifiers are not proof of identity: a device on your network that copies one is admitted too. To see or forget remembered devices (no display needed, also while AirShow runs):

   ```bash
   airshow --list-remembered
   airshow --forget-remembered "Living Room PC"   # by device name or identifier
   airshow --forget-remembered all
   ```

   `--approval known-only` makes a run admit only remembered devices and reject all others without a prompt; `--approval prompt` always asks about devices that aren't remembered.

   The remembered-device commands act on the settings of the user who runs them. For a kiosk unit running as another user, run them as that user, e.g. `sudo runuser -u kiosk -- airshow --list-remembered`.
2. **PIN Pairing** --- optional 4-digit PIN displayed on the receiver. Devices must enter the correct PIN to connect.
3. **LAN-Only Filter** --- connections from non-RFC1918 IPs are rejected. VPN interfaces are excluded from listener binding.

## Known Limitations

- **Google Cast authentication** uses precomputed RSA signatures from AirReceiver (via shanocast). They cover through ~2027-12-21 and cannot be regenerated; Google may also revoke them at any time. Android "Cast screen" is not expected to work with these credentials.
- **Google Cast media** uses AirShow's own Cast Streaming receiver (`src/cast/CastStreamingReceiver`): RTP + AES-128-CTR + RTCP feedback, VP8/VP9/H.264 video and Opus audio. Not yet verified against a real Chrome sender.
- **Miracast** from Windows streams over the existing network (MS-MICE); from Android it streams over Wi-Fi Direct. Both need the Wi-Fi Direct beacon (Linux only, on by default, `--disable wifi-direct` turns it off; see [Miracast discovery](#miracast-discovery-linux)). On macOS and Windows receivers, AirShow does not appear in Win+K and doesn't accept Android connections.
- **Android Miracast** support varies by OEM: tested with Samsung Smart View. Only push-button pairing is supported; AirShow has to be the Wi-Fi Direct client (the phone the group owner), which is what phones choose. Video is decoded in software on a Raspberry Pi (its V4L2 hardware decoder is slower here, because AirShow copies every frame on the CPU), which limits it to 720p. Some laptop Wi-Fi drivers crash if the Wi-Fi Direct link runs alongside a normal Wi-Fi connection; disconnect from Wi-Fi first (see [Android](#android-wi-fi-direct)).
- **HDCP content** (Netflix, Disney+, etc.) is blocked at the protocol level by DRM --- this is not a bug.

## Testing

```bash
# Run all tests
cd build/linux-debug && ctest --output-on-failure

# Run tests for a specific protocol
ctest -R test_airplay
ctest -R test_dlna
ctest -R test_cast
ctest -R test_miracast
ctest -R test_stream
ctest -R test_security
```

## Contributing

Contributions welcome. The codebase follows these conventions:

- C++17, Qt Quick/QML, GStreamer
- Pure virtual `ProtocolHandler` interface for each protocol
- `MediaPipeline` with pluggable modes (appsrc, uridecodebin, webrtcbin, MPEG-TS)
- GTest for unit and integration tests
- CMake with presets for Linux/macOS/Windows

## License

AirShow is licensed under the [GNU General Public License v3.0](LICENSE) (GPL-3.0).

You may use, modify and redistribute it, including commercially, provided that
anything you distribute that includes or is derived from AirShow is also released
under GPL-3.0 with its complete source code. Bundled third-party code keeps its own
license (see `vendor/`).

Exceptions:

- The Google Cast receiver module in [`src/cast/`](src/cast/) is licensed under the
  [Apache License 2.0](src/cast/LICENSE), so it can be reused on its own. Its
  `cast_channel.proto` stays under Chromium's BSD license.
- `resources/cast/cast-auth.json` holds third-party Cast authentication data that is
  not covered by any AirShow license — see [`resources/cast/NOTICE`](resources/cast/NOTICE).
