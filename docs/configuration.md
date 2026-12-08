# AirShow configuration

AirShow has no settings screen. Settings live in a file you edit by hand while AirShow is not running. AirShow prints where it is reading them from at startup (and for `--help`):

```
Using config from /home/you/.config/AirShow/AirShow.conf
```

| Platform | Location |
|----------|----------|
| Linux | `~/.config/AirShow/AirShow.conf` (INI format) |
| macOS | `~/Library/Preferences/com.airshow.AirShow.plist` |
| Windows | registry key `HKEY_CURRENT_USER\Software\AirShow\AirShow` |

The file is created on first run. Options are grouped in `[sections]`, as `key=value`. Missing keys use the default. Command-line switches (`airshow --help`) override the matching setting for one run.

AirShow rewrites the file when it saves something (for example a remembered device), which discards any comments of your own; only the header comment at the top is put back (so edit the file while AirShow is not running).

## `[receiver]`

| Key | Default | Meaning |
|-----|---------|---------|
| `name` | the computer's host name | Name senders see |
| `whenBusy` | `replace` | What a new stream does when another is already showing, in any protocol: `replace` ends the current one and shows the new one (once approved); `reject` refuses the new one. A device that is already showing may always continue (next video, reconnect). `--when-busy` overrides for one run. Exception: an SRT or RIST listener serves one sender at a time, so a second SRT/RIST sender is refused in both modes ([details](streams.md)) See *When a second stream starts* in the [README](../README.md#when-a-second-stream-starts) |

## `[security]`

| Key | Default | Meaning |
|-----|---------|---------|
| `requireApproval` | `true` | Ask before admitting a device that isn't remembered (`--approval` overrides for one run) |
| `pinEnabled` | `false` | Require a PIN to pair |
| `pin` | empty | The 4-digit PIN. Changing it makes PIN-paired AirPlay clients enter it again |

AirShow also stores remembered devices here (`trustedDevices`, `trustedDeviceNames`, `pinPairedClients`). Manage them with `airshow --list-remembered` and `--forget-remembered` rather than by hand.

## `[video]`

Applies to every protocol. See *Video size and hardware acceleration* in the [README](../README.md#video-size-and-hardware-acceleration).

| Key | Default | Meaning |
|-----|---------|---------|
| `maxResolution` | `1080` | Largest video height shown, in pixels: `720`, `1080`, `1440`, `2160` (or `4k`), any number of 120 or more, or `none` for no limit. Larger frames are scaled down to fit `height × 16/9` by `height` (either way up), keeping their shape; smaller video is not enlarged. `--max-resolution` overrides for one run |
| `hardwareAcceleration` | `true` | Use GPU video decoding and conversion where available. `false` forces software decoding in every protocol. `--no-hw-accel` turns it off for one run. If the GPU decoder fails on a stream, AirPlay, AirShow and Miracast fall back to software for that session on their own |

## `[miracast]`

| Key | Default | Meaning |
|-----|---------|---------|
| `wifiDirectBeacon` | `true` | Appear in Windows Connect (Win+K); Linux only. `--no-beacon` turns it off for one run |
| `maxResolution` | `auto` | The video size the source is asked to send: `1080`, `720` or `auto` (720 on ARM boards without hardware decode). The size shown is limited separately by `maxResolution` under `[video]` |

## `[stream]`

SRT and RIST stream receiving, off until set up. The keys (`srtListenPort`, `srtUrl`, `srtPassphrase`, `srtKeyLength`, `srtStreamId`, `srtLatency`, `ristListenPort`, `ristUrl`, `ristProfile`, `ristSecret`, `ristAesType`, `ristLatency`) are described on the [SRT and RIST streams](streams.md) page.

## `[app]`

| Key | Meaning |
|-----|---------|
| `firstLaunchComplete` | Set by AirShow after the first run; leave alone |
