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

## `[security]`

| Key | Default | Meaning |
|-----|---------|---------|
| `requireApproval` | `true` | Ask before admitting a device that isn't remembered (`--approval` overrides for one run) |
| `pinEnabled` | `false` | Require a PIN to pair |
| `pin` | empty | The 4-digit PIN. Changing it makes PIN-paired AirPlay clients enter it again |

AirShow also stores remembered devices here (`trustedDevices`, `trustedDeviceNames`, `pinPairedClients`). Manage them with `airshow --list-remembered` and `--forget-remembered` rather than by hand.

## `[miracast]`

| Key | Default | Meaning |
|-----|---------|---------|
| `wifiDirectBeacon` | `true` | Appear in Windows Connect (Win+K); Linux only. `--no-beacon` turns it off for one run |
| `maxResolution` | `auto` | `1080`, `720` or `auto` (720 on ARM boards without hardware decode) |

## `[stream]`

SRT and RIST stream receiving, off until set up. The keys (`srtListenPort`, `srtUrl`, `srtPassphrase`, `srtKeyLength`, `srtStreamId`, `srtLatency`, `ristListenPort`, `ristUrl`, `ristProfile`, `ristSecret`, `ristAesType`, `ristLatency`) are described in the [SRT and RIST streams](../README.md#srt-and-rist-streams) section of the README.

## `[app]`

| Key | Meaning |
|-----|---------|
| `firstLaunchComplete` | Set by AirShow after the first run; leave alone |
