# TODO

## Browser screen-share sender (proposal)

- Let any device with a browser (Chromebooks, Linux laptops, locked-down machines) share a
  screen, window or tab from a page on the web interface. Needs HTTPS on port 7401 first.
  Write-up: [docs/browser-sender.md](docs/browser-sender.md).
- **Google Cast is rejected by senders that check the device's identity** (2026-12-11,
  including a Chromebook): they disconnect right after AirShow's correct auth response,
  probably because the device identity was revoked or nonce checking is enforced. Apps that
  skip that check work: the Immich Android app shows photos and videos (2026-12-27).
  Details in the same write-up. Update the README's Cast row and "Google Cast
  authentication" note once the rejection is confirmed on a second network.

## I420 / V4L2 hardware decode follow-ups

Raspberry Pi 4B, `AIRSHOW_V4L2_DECODE=1`. SRT/RIST, Miracast (including MS-MICE, which shares
the pipeline), AirPlay/AirShow mirroring, Cast and DLNA use `v4l2h264dec` and send I420 to the GPU
(`VideoFrameSink`'s YUV path). SRT/RIST and Miracast were measured on a Pi 4B at 1080p30.

- **Test AirPlay with a real iPhone** (and rotate it mid-mirror): the pipeline logs
  `v4l2h264dec` but has only run with no sender. Mid-stream resolution changes with the V4L2
  decoder work for SRT (1080p, 720p, 1080p, 540p, 1080p in one stream, 30 fps each, no errors);
  the AirPlay path and the hardware-to-software fallback (`runSoftwareFallback`) are unverified.
- Cast streaming and DLNA/URI playback now use the I420 path (URI rotation is done by the
  renderer, from `YuvFrame::rotation`). Both are untested on the Pi: check Cast with a real
  sender, and DLNA with a rotated phone clip, seeking and a VOD file under `v4l2h264dec`.
- HEVC: `v4l2slh265dec` (rpi-hevc-dec) outputs only the Broadcom tiled `NV12_128C8`; neither
  `v4l2convert` nor `videoconvert` turns that into I420 fast (1080p30: about 158% CPU, against
  75% for `avdec_h265`), so only `v4l2h264dec` is used. A hardware HEVC path would need the YUV
  shader to sample that tiled layout (or a DRM/EGL import). 4K60 HEVC is beyond the software
  decoder on a Pi 4 either way.
- Still RGBA with no V4L2: the file/test pipeline (`initPipeline`, lowest priority).
- Decide whether `AIRSHOW_V4L2_DECODE` should become the default on Raspberry Pi 4.

## Flaky / failing tests (investigate separately from feature work)

Found 2026-12-03 while running the full suite on `feature/srt-receiver`. None are caused by
that branch (Miracast code is untouched).

- `MiracastHandlerTest.UnreachableRtspPortFreesReceiver` **fails on plain `master`** (3 of 3 runs,
  5008-5010 ms). The test waits 5000 ms for the MS-MICE socket to close after the RTSP connect
  is refused ([tests/test_miracast.cpp](tests/test_miracast.cpp) ~line 992), and the handler needs
  about 4.8-5.0 s, so it passes or fails on timing. Find out why a refused connection takes ~5 s
  (retry/timeout in `MiracastHandler`?) and fix that, or fix the wait.
- Under `ctest -j4`, these also failed once but passed when run serially:
  `RtspSessionWithFakeSource`, `StalledNegotiationTimesOut`, `MidStreamMessagesKeepStreaming`.
  Likely cause: the Miracast tests all listen on the fixed MS-MICE port 7250, so parallel
  runs collide. Either give those tests a free/overridable port or mark them
  `RUN_SERIAL` in [tests/CMakeLists.txt](tests/CMakeLists.txt).
- Skipped on this machine (environment, not bugs): `DiscoveryTest.test_airplay_mdns`,
  `DiscoveryTest.test_cast_mdns`, `DisplayTest.test_display_aspect_ratio`.

## SRT / stream receiver follow-ups

- **Audio plays behind the video on SRT/RIST streams, and is sometimes distorted** (2026-12-29,
  Pi 4B, 0.2.0+fiforms5, RIST caller from OBS, 1080p30 H.264 + AAC). The same stream on the same
  Pi is in sync in Slide Announcer's browser player, so the delay is ours (size not measured).
  - Likely cause: `initStreamPipeline` in
    [src/pipeline/MediaPipeline.cpp](src/pipeline/MediaPipeline.cpp) syncs neither the audio nor
    the video sink to the clock, so timestamps are ignored. OBS packs about 170 ms of AAC into
    each packet and sends it about 90 ms behind the matching video; the audio sink's buffer adds
    to that.
  - The distortion (cutting in and out, wrong pitch) was seen in one session, went away after a
    reboot and hasn't been reproduced. A late audio burst emptying the sink could explain the
    cut-outs; the pitch is unexplained.
  - Fix to try: follow the timestamps for both audio and video (audio alone would leave the
    video early) with a fixed latency of about 200-300 ms, perhaps as a setting. `tsdemux`
    defaults to 700 ms, so that probably needs lowering.
  - Test with claps or a flash and beep from OBS over SRT and RIST: at the start, after 10+
    minutes (drift), and after restarting the sender several times. Correct for the sender's own
    offset (audio was about 90 ms late in this OBS stream).
  - Workaround on Slide Announcer: LAN Video Receiver > use the browser player.
- Windows: **SRT exit hang, root cause unknown** (workaround in place). After a refused or failed SRT
  connection (wrong passphrase, unencrypted sender refused, caller with no server) the process
  never exits. A gdb dump from CI (MSYS2 UCRT64, GStreamer 1.28.9, libsrt 1.5.7) shows only the
  main thread left, in `LdrShutdownProcess -> libsrt.dll exit-time destructor -> libwinpthread ->
  WaitForMultipleObjects`: `srt_cleanup` waits to join a worker thread that Windows already
  killed. Workaround: `main()` in [src/main.cpp](src/main.cpp) and the SRT tests
  ([tests/stream_test_support.h](tests/stream_test_support.h), `installExitWorkaround`) end the
  process with `TerminateProcess` on Windows, skipping the DLL unload. Find out why GStreamer's
  `srt` plugin leaves libsrt un-cleaned only after a failed connect (an unbalanced
  `srt_startup`/`srt_cleanup`, or a socket left connecting when the element is disposed?),
  fix or report it upstream, then remove both workarounds. The `windows_only` input of the
  Build workflow plus its "Diagnose SRT tests that hang on exit" step reproduce it quickly.
- RIST: Windows/macOS builds need librist (it is optional: without it the RIST receiver reports
  that it is unavailable). Check the CI images and bundles; Debian needs `librist-dev` to build.
- RIST: DTLS (the other Main Profile encryption) is not supported by librist or AirShow; bonding is
  not wired up.
- Windows: open the SRT and RIST listen UDP ports in the firewall helper
  ([src/platform/WindowsFirewall.cpp](src/platform/WindowsFirewall.cpp)); check the GStreamer
  bundles for Windows/macOS include the `srt` plugin.
- Debian package: `gstreamer1.0-plugins-bad` (has `srtsrc`) is already a dependency; confirm the
  build image's libsrt is picked up.
- Optional: an approval prompt for SRT listeners with no passphrase (the `caller-connecting`
  signal is synchronous, so it needs a pending-then-retry design).
- Optional: an A/V sync check with real audio (the tests only assert video frames).
