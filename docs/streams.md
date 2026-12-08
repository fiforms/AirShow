# SRT and RIST streams

AirShow can show a live SRT or RIST video stream the way it shows a mirrored screen: it either **listens** for a sender to connect, or **connects out** to a stream server. It is off until you set it up in the settings file (see [Configuration](configuration.md) for where it is). The stream is MPEG-TS over SRT, as OBS, ffmpeg and most encoders send it. H.264, HEVC and MPEG-2 video with AAC or MP2 audio play; decodebin picks the decoder.

To listen on UDP port 7002:

```ini
[stream]
srtListenPort=7002
srtPassphrase=a passphrase of 10 to 79 characters
```

then send to it, for example:

```bash
ffmpeg -re -i video.mp4 -c copy -f mpegts \
  "srt://RECEIVER:7002?mode=caller&passphrase=a%20passphrase%20of%2010%20to%2079%20characters&pbkeylen=16"
```

To connect to a server instead (`srtListenPort` takes priority if both are set):

```ini
[stream]
srtUrl=srt://encoder.example.com:7002
srtPassphrase=a passphrase of 10 to 79 characters
```

| Key | Default | Meaning |
|-----|---------|---------|
| `srtListenPort` | `0` (off) | UDP port to listen on |
| `srtUrl` | empty | `srt://host:port` to connect to |
| `srtPassphrase` | empty | Enables SRT encryption; 10 to 79 characters. The sender needs the same one |
| `srtKeyLength` | `16` | AES key size in bytes: `16` (AES-128), `24` or `32`. Must match the sender |
| `srtStreamId` | empty | A listener accepts only senders using this stream id; a caller sends it |
| `srtLatency` | `100` | Milliseconds SRT may spend recovering lost packets. Raise it for a lossy link |

**Who can send.** SRT has no pairing and enabling the receiver is your consent, so there is no approval prompt. With no passphrase, a listener takes only senders on the local network and the stream is unencrypted (AirShow logs a warning). With a passphrase it takes senders from anywhere, since the passphrase is the credential: this is what makes a stream over the internet possible, so open the UDP port in your router only with one set.

**One at a time.** One stream is shown at a time. What happens when a second one starts depends on `whenBusy` (`[receiver]`, or `--when-busy`; see the [README](../README.md#when-a-second-stream-starts)):

- **Another protocol while a stream is showing.** With `replace` (the default) it ends the stream and takes the screen; with `reject` it is refused and the stream carries on.
- **A stream while another protocol is showing.** With `replace` the stream takes the screen when its first picture arrives, ending the other session; with `reject` the stream is dropped and a listener waits again (a caller retries).
- **A second SRT or RIST sender while one is connected.** Refused in both modes. An SRT or RIST listener serves one sender at a time, so `replace` cannot swap senders; the second one must wait until the first disconnects. Only the connected sender's stream is ever shown.

When a stream ends, a listener waits for the next sender and a caller tries again every five seconds. The HUD shows the sender's address (or the server's) and "SRT".

## RIST

RIST uses the same idea with its own keys. It needs a build with [librist](https://code.videolan.org/rist/librist) (the Debian package has it; `airshow` says so in its log if yours doesn't), because GStreamer's own RIST plugin has no encryption. librist does the receiving, loss recovery and decryption (pre-shared-key AES-128 or AES-256). If SRT is also configured, SRT is used.

```ini
[stream]
ristListenPort=5000
ristSecret=a secret of 10 to 78 characters
ristAesType=128
```

```bash
ffmpeg -re -i video.mp4 -c copy -f mpegts -rist_profile main -encryption 128 \
  -secret "a secret of 10 to 78 characters" "rist://RECEIVER:5000"
```

| Key | Default | Meaning |
|-----|---------|---------|
| `ristListenPort` | `0` (off) | UDP port to listen on |
| `ristUrl` | empty | `rist://host:port` to connect to (ignored if `ristListenPort` is set) |
| `ristProfile` | `main` | `main` (TR-06-2) or `simple` (TR-06-1). Senders that only speak Simple Profile need `simple`; it has no encryption, so it can't be combined with `ristSecret`. A Main Profile receiver does not receive Simple Profile senders |
| `ristSecret` | empty | Pre-shared key; 10 to 78 characters. The sender needs the same one |
| `ristAesType` | `128` | `128` or `256`. Must match the sender |
| `ristLatency` | `300` | Recovery buffer in ms: how long lost packets can be recovered. This is the main part of the delay you will see; raise it (librist's own default is 1000) on a lossy link, lower it on a good network for a faster picture |

### RIST multicast

AirShow can join a multicast group instead of waiting on a unicast address. Multicast is normally sent as Simple Profile, so set `ristProfile=simple`.

```ini
[stream]
ristListenPort=5004
ristProfile=simple
ristMulticastGroup=239.1.1.1
ristMulticastInterface=eth0
ristMulticastSources=192.168.1.20, 192.168.1.0/28
```

| Key | Default | Meaning |
|-----|---------|---------|
| `ristMulticastGroup` | empty (off) | Multicast group to join (IPv4 224.0.0.0/4 or IPv6 ff00::/8), on `ristListenPort`. Needs `ristListenPort` |
| `ristMulticastInterface` | empty | Network interface (name or address) to join on. Set it on a machine with more than one network, or the join goes out the default route |
| `ristMulticastSources` | empty | Sender addresses or CIDR ranges (comma or space separated) that may send without asking |

**Who can send.** Anyone who can reach the group could put a picture on the screen, so a multicast sender is never accepted automatically:

- **With `ristMulticastSources`**, only senders whose address is listed are shown, with no prompt. Others are ignored (logged). Addresses can be forged on a local network, so treat this as a filter, not authentication.
- **Without it**, each new sender gets the approval prompt, even if `requireApproval` is off. The answer is not remembered, so you are asked again when the stream restarts. `--approval known-only` refuses them without asking, unless the address is already in the trusted list.

A stream has no handshake, so the sender is identified when its first packets arrive. If your machine has a firewall, allow UDP on the port and its neighbour (Simple Profile uses the port for media and the next one for control) and IGMP.

The rules for who can send, one stream at a time, and starting over are the same as for SRT, with the secret in place of the passphrase. A RIST stream that goes quiet is dropped after about 1.5 seconds plus the latency (librist itself only notices after several seconds). DTLS and bonding are not supported.
