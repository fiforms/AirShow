# Proposal: browser screen-share sender

Status: idea, not started (2026-12-11).

## Why

Some devices have no way to reach AirShow:

- **Chromebooks.** Their only built-in option is Google Cast ("Cast screen"), and it
  rejects AirShow (see [Google Cast](#google-cast-rejected-by-senders-that-check-identity)
  below). ChromeOS has no Miracast. Android apps on ChromeOS can capture only other Android apps, not the browser or
  the desktop, so an Android mirroring app doesn't help.
- **Linux laptops**, which have no built-in AirPlay, Cast or Miracast sender.
- **Locked-down or guest machines** where nothing can be installed, or where Win+K or AirPlay is
  turned off.

All of these have a modern browser, and browsers can already capture the screen, a single
window or a single tab (`getDisplayMedia`, the "Choose what to share" picker).

## Idea

AirShow serves a page from its web interface (port 7401), for example `/share`. The page asks
for a screen, window or tab and streams it to AirShow, which shows it like any other session:
the same approval prompt, the same "one stream at a time" rules, and the same session hooks.
There is nothing to install on the sender.

## Design sketch

1. **HTTPS on the web interface.** Browsers only allow `getDisplayMedia` on secure pages, and
   `http://<lan-ip>:7401` isn't one. Serve TLS with a self-signed certificate generated on first
   run. Senders click through a one-time warning. (A `chrome://flags` exception for the insecure
   address also works, but managed Chromebooks usually block flags.)
2. **Transport, first version.** `MediaRecorder` makes WebM chunks (VP8/VP9 or H.264, plus Opus
   audio for tab capture) and the page sends them over a WebSocket. AirShow feeds them into a
   GStreamer `appsrc ! matroskademux ! decodebin` pipeline, alongside the existing appsrc
   pipelines. Expected delay is about 0.5–1 s: fine for slides and documents, noticeable for
   video.
3. **Transport, later (low delay).** WebRTC via WHIP into `webrtcbin` / `whipserversrc`
   (gst-plugins-rs). This gets close to real time but needs more plugins and more work on
   packaging (Debian, Windows and macOS bundles).
4. **Identity and approval.** The browser has no stable device ID. Treat it like DLNA: approve
   once per run, keep the approval in memory, and identify the sender by its IP address plus a
   name typed on the page.
5. **Protocol switch.** Add a protocol name (for example `browser`) to `--enable`/`--disable` and
   the policy file. Under `policy=closed` it is off.

## Open questions

- Is the self-signed certificate warning acceptable for kiosks and classrooms, or do we need a
  way to install a user-supplied certificate?
- Codec choice per browser: Chrome's `MediaRecorder` supports H.264 in WebM, which suits the
  hardware decoders (V4L2 on the Pi); Firefox offers only VP8/VP9.
- Which resolution and frame rate to request by default (see `maxResolution`).

## Google Cast: rejected by senders that check identity

Tested 2026-12-11 against `master` (`06eba7c`): a Chromebook and three other Cast senders on the
same network (devices not identified) all discover AirShow over mDNS and connect to port 8009. Each one sends an AuthChallenge, gets
AirShow's response and disconnects at once, so AirShow never appears in their Cast list.

AirShow's response is correct. The precomputed signature for the current window verifies
against the TLS peer certificate being served (`openssl dgst -sha256 -verify`). The device
certificate ("Eureka Gen1") and its intermediate are within their dates (to 2033 and 2032).
The likely cause is on the sender side: Google revoked this device identity, or senders now
enforce the sender nonce, which a precomputed signature can't cover. Neither can be fixed in
AirShow.

**Senders that skip the check work.** Tested 2026-12-27 against `merge-upstream-v0.4.3`: the
Immich Android app casts photos and videos. In a logged photo session it never sent an
AuthChallenge. It launched the default media receiver (`CC1AD845`) and sent a LOAD with a link
for each photo, which AirShow fetched from the Immich server. This only covers playing a link.
Live screen or tab casting hasn't been shown to work with any current sender.
