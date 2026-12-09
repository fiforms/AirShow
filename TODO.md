# TODO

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
