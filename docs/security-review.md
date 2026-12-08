# Security review — memory handling and concurrency (first pass, 2026-12-08)

Scope: AirShow's own C/C++ code that handles input from the network. The focus is on:

- length fields we trust from the wire,
- bounds checks,
- buffering without a limit,
- use-after-free and deadlocks across threads.

Libraries we consume got a smaller pass (see *Checked and found correct* and the vendored uxplay findings). Findings 1–17, the hygiene list and the findings made after the first pass were fixed on 2026-12-08.

## How to run the tests

The new tests are in `tests/test_malformed_input.cpp`, built as the target `test_malformed_input`.

- Tests whose names contain `KnownBug_` fail because their bug is not fixed yet. None are left; the prefix was dropped as each fix landed.
- All other tests either guard code that was already correct or cover a fix that has landed.
- Run the tests under AddressSanitizer (ASan) and UndefinedBehaviorSanitizer (UBSan). Without them, the parser fuzz loops can pass even when there is a bug.

```sh
cmake -S . -B build/asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined"
ninja -C build/asan test_malformed_input
ASAN_OPTIONS=detect_leaks=0 build/asan/tests/test_malformed_input
```

The two AirShow hang tests (finding 1) end the whole process with exit code 3 after 3 s. A watchdog does this so the hang is reported clearly instead of as a silent timeout. As a result, the rest of the suite does not run after them in a single run. Under ctest each test runs in its own process, so ctest is not affected.

Run the tests under ThreadSanitizer (TSan) in its own build directory (TSan and ASan cannot be combined). Build the named targets only; a bare `ninja` fails on `test_stream` because of an unrelated fontconfig LeakSanitizer report during test discovery.

```sh
cmake -S . -B build/tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" \
  -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=thread"
ninja -C build/tsan test_pipeline test_airplay test_malformed_input test_security test_cast test_miracast test_dlna
QT_QPA_PLATFORM=offscreen TSAN_OPTIONS="halt_on_error=0 report_thread_leaks=0" build/tsan/tests/test_airplay
```

Expect hundreds of reports from GLib/GStreamer/Qt (GLib, GStreamer and Qt are not instrumented). Triage with the `SUMMARY:` lines: a report is worth reading only when the top frame is in `src/` (`grep '^SUMMARY' log | grep AirShow/src`), and even then check whether the other side is a hand-off through Qt/GLib. There is deliberately no suppression file: suppressing by library would also hide an AirShow race whose stack passes through GLib. `test_malformed_input` must be run one test per process (`--gtest_filter`): TSan cannot see a `QThread` exit, reports a "thread leak" and aborts with an internal CHECK when a thread id is reused.

Status labels used below:

- **Test**: a failing test reproduces the finding.
- **Read**: confirmed by reading the code.
- **Reviewer**: reported by a second-pass reviewer and not yet independently confirmed.


## Behaviour changes

- The media URI policy (finding 14) refuses `localhost` and other on-host URLs from senders, so casting from the same machine over loopback no longer works.
- The mDNS responder (finding 16) answers only queries from on-link IPv4 senders and link-local IPv6 senders.
- A system libupnp older than 22.1.8 is no longer used; CMake builds pupnp 22.1.8 from source instead (`-DAIRSHOW_ALLOW_OLD_SYSTEM_LIBUPNP=ON` overrides).

---

## Fixed findings

All findings in this section were fixed on **2026-12-08**, one commit each on the `security-review` branch (hygiene items are grouped in a few commits).

### Found after the first pass

- **uxplay mirror stream sizes** (Read) — **FIXED 2026-12-08** (`patches/uxplay-mirror-payload-bounds.patch`):
  - `raop_rtp_mirror.c` passed `payload_size`, a signed `int` from the 128-byte stream header, to `malloc()` with no bound and no NULL check. A negative value asked for 2⁶⁴ bytes; 0x7FFFFFFF asked for 2 GiB and then waited for it. ASan reports the negative case without the patch.
  - Reading the same code showed worse: the H.264 SPS/PPS and HEVC VPS/SPS/PPS sizes were read from the payload and trusted, so `memcpy` and the reads ran past the payload (heap over-read, and a huge copy for a negative `short`).
  - **Fixed:** the payload size must be 0…32 MiB, the allocation is checked, and every SPS/PPS/VPS size must fit inside the payload; otherwise the connection is dropped. A rejected codec packet now really drops the connection (`conn_reset` ends the loop; before, the comments said "drop connection" but the loop carried on). Reachable only from a paired or approved session. The patch is applied after the PIN patch (`CMakeLists.txt` takes a list). Tests: `MirrorStream.*` in `tests/test_airplay_mirror.cpp`, which drive the real mirror thread over TCP. Only the negative-size case was checked to fail without the patch.
- **libupnp version** (Read) — **FIXED 2026-12-08**: the system libupnp here is 1.14.25. The advisories in pupnp's own changelog for the 22.x series (about twenty, including unbounded HTTP header blocks, a pre-auth SOAP crash, SSDP `MX` memory pinning, a GENA heap over-read) are not in 1.14.x or 1.18.x, and CVE-2026-41682 (URI port truncation) is fixed only in 1.14.31 / 1.18.5. CMake used any system libupnp new enough to have `UpnpActionRequest.h`. It now uses the system library only if it is at least 22.1.8 (the version our fallback pins, the newest at the time), otherwise builds pupnp 22.1.8 from source; `-DAIRSHOW_ALLOW_OLD_SYSTEM_LIBUPNP=ON` overrides. `test_dlna` passes against 22.1.8. Packagers who link a distro libupnp need one with these fixes backported. CVE-2021-28302 and CVE-2021-29462 were already fixed in 1.14.5/1.14.6.

- **uxplay NULL dereferences and short fields** (Test) — **FIXED 2026-12-08** (`patches/uxplay-null-checks.patch`): the pinned uxplay (1.73.5) is below the fixed version (1.73.7) of GHSA-479c-ww7g-wgp8. Our PIN patch already bounded the `pair-setup-pin` proof (the stack overflow); the rest was open.
  - A `POST /audioMode` with a plist lacking `audioMode` crashed the server before authentication (NULL `strstr`).
  - SETUP crashed when the `User-Agent` header was missing (NULL `strstr`), and read past short `eiv` (under 16 bytes) and `ekey` (under 72 bytes) fields in a `memcpy`; the SETUP cases need a paired client.
  - The `-pw` digest path used `strstr(authorization, "nonce=\"")` + 7 unchecked. AirShow does not use password mode, so that one has no test.
  - **Fixed:** `/audioMode` ignores a missing key, SETUP treats a missing `User-Agent` as empty, a short `eiv`/`ekey` refuses the request, and the nonce is only copied when 32 characters follow. Same idea as upstream's `746ec0e` and `ab59633`, not their code. Tests: `AirPlayHardeningTest.*` in `tests/test_airplay_pairing.cpp`; all three fail under ASan without the patch.

### Fix before release

**1. One 16-byte frame hangs the main thread — AirShow protocol, TCP 7400** (Test) — **FIXED 2026-12-08**

- **Where:** `AirShowHandler::handleStreamingData` (`src/protocol/AirShowHandler.cpp`).
- **What happens:** the payload length is a `uint32` from the wire, and the code casts it to `int`. With length `0xFFFFFFF0`, `16 + (int)len == 0`. The loop then removes 0 bytes and spins forever on the Qt main thread, freezing the UI and every other protocol. Length `0x80000000` does the same.
- **Who can trigger it:** anyone who can complete the HELLO handshake, which is anyone (see finding 2).
- **Fix:**
  - Reject `len > kMaxFrame` (for example 8 MiB) and disconnect.
  - Do the arithmetic in `qsizetype`/`quint64`, never `int`.
  - Also cap the handshake line (for example 4 KiB with no `\n` → disconnect). Today a missing newline buffers without limit (Test: 16 MiB accepted). A declared frame length of 2 GiB is also buffered without limit (Test).
- **Fixed:** `kMaxFrameSize` (8 MiB) and `kMaxHelloSize` (4 KiB) in `AirShowHandler.h`; frame arithmetic is `qsizetype`; the loop stops if the client is gone after `processFrame()`. Note: the Android encoder (`H264Encoder.kt`) does not itself cap frame size.
- **Tests:** `AirShowFraming.*`, `AirShowHandshake.HelloWithoutNewlineIsBufferedWithoutLimit` (now passing)

**2. The AirShow protocol never checks approval** (Test) — **FIXED 2026-12-08**

- **What happens:** `setSecurityManager()` stores the pointer and nothing reads it. With `--approval known-only` and nothing trusted, any LAN host still gets `HELLO_ACK` and the screen.
- **Fix:** call `m_security->checkConnectionAsync(...)` before `admit()` in `handleHandshake()`. Hold the client in a `PendingApproval` state that buffers at most a few KiB.
- **Fixed:** `handleHandshake()` calls `checkConnectionAsync` in a `PendingApproval` state (4 KiB buffer cap); the callback is guarded by a `QPointer` and a per-connection id. No security manager means the client is admitted as before.
- **Tests:** `AirShowHandshake.SecurityManagerIsNeverConsulted` (now passing), `AirShowHandshake.ApprovedSenderStillGetsHelloAck`

**3. A negative Content-Length hangs the main thread — Miracast RTSP** (Test) — **FIXED 2026-12-08**

- **Where:** `MiracastHandler::parseNextRtspMessage`.
- **What happens:**
  - `Content-Length: -1000` makes `messageEnd` negative. `remove(0, negative)` does nothing, and `onRtspData`'s `while` loop re-parses the same message forever, queuing a reply each time.
  - `Content-Length: 2147483600` overflows a signed `int`.
  - The buffer has no size limit.
- **Who can trigger it:** the Miracast source we connect to.
- **Fix:**
  - Parse with `toLongLong(&ok)`.
  - Reject values that fail to parse, are negative, or are above 64 KiB, and close the session.
  - Compute `messageEnd` as `qsizetype`.
  - Cap headers at 8 KiB.
- **Fixed:** `Content-Length` is parsed with `toLongLong(&ok)` and rejected if invalid, negative, or above 64 KiB; headers are capped at 8 KiB; `messageEnd` is `qsizetype`. Any of these ends the session via `teardown()`.
- **Tests:** `MiracastRtspFraming.*` in `test_miracast` (without the fix, the negative-length test spins forever replying to the same message).

**4. Use-after-free at exit: `VideoFrameSink` is freed while the DLNA pipeline still delivers frames** (Read) — **FIXED 2026-12-08**

- **Order of events:**
  1. `main()` declares `pipeline` before `window`, so the window and its QML `VideoFrameSink` are destroyed first.
  2. `DlnaHandler::stop()` only *queues* `stopUri()`, and that queued call never runs after `app.exec()` returns.
  3. The frame callback `[videoItem]{ videoItem->pushFrame() }` keeps firing on the GStreamer thread into freed memory.
- **Trigger:** quit while a DLNA video is playing.
- **Fix:**
  - Call `pipeline.stop()` right after `protocolManager.stopAll()` in `main`.
  - Give `ReceiverWindow` a destructor that stops the pipeline and clears the callback.
  - In `DlnaHandler::stop()`, run the teardown directly when already on its own thread.
- **Fixed:** all three. `main` clears the frame callback and calls `pipeline.stop()` after `stopAll()`; `~ReceiverWindow` does the same before the QML scene goes away (setting a pipeline to NULL waits for its streaming thread); `DlnaHandler::stop()` runs the teardown inline on its own thread. No automated test: the race only occurs at process exit.

**5. AirPlay deadlock: `admit()` blocks the httpd thread on the main thread while the main thread joins it** (Test of the pattern) — **FIXED 2026-12-08**

- **What happens:**
  - `onReportClientRequest` runs on UxPlay's single httpd thread and calls `SessionArbiter::admit()`, which uses `BlockingQueuedConnection` (it waits for the main thread).
  - The arbiter's "AirPlay replaced" handler and `AirPlayHandler::stop()` call `raop_stop_httpd()`, which does `pthread_join` on that same thread (waits for it to finish).
  - If both happen together, neither side ever continues.
  - When the user quits while an iPhone is connecting, `stop()` runs after the event loop has ended, so the app hangs on quit.
  - `SecurityManager::checkConnection` blocked the same thread while an approval prompt was open. DLNA's libupnp workers follow the same pattern (Reviewer).
- **Fix:**
  - Give `admit()` a timeout. Better, make it non-blocking: return "pending" and let the protocol refuse or retry.
  - Set a "stopping" flag that `admit()` and `checkConnection()` check first, and that makes them return false at once.
  - Set the flag before any `raop_stop_httpd`/`UpnpFinish`.
- **Fixed:**
  - `SessionArbiter::admit()` from a non-main thread now posts the work and waits at most `kAdmitTimeoutMs` (1 s), then refuses and marks the request abandoned so the main thread skips it. The sender can retry.
  - `SessionArbiter::beginShutdown()` and `SecurityManager::beginShutdown()` make `admit()` and `checkConnection()` return false at once; a thread already blocked in `checkConnection()` is released within ~100 ms. `main` sets both on `aboutToQuit` and again right after `app.exec()`, before `stopAll()`.
- **Tests:** `SessionArbiterThreads.*` and `SecurityShutdown.*` in `test_malformed_input`

**6. Cast Streaming: a tiny UDP packet makes the receiver allocate a lot of memory** (Test) — **FIXED 2026-12-08**

- **Where:** `CastStreamingReceiver::handleRtp`.
- **What happens:** `maxPacketId` from the packet (up to 0xFFFE) sizes `chunks`/`have` for each frame, for up to 120 frames ahead. In the test, 120 packets (about 2.4 KB) made the receiver allocate **180 MiB**. With 64 KB chunks, the reachable total is in the GiB range.
- **Fix:**
  - Cap `maxPacketId` (openscreen uses `kMaxPacketsPerFrame`; a few thousand is plenty).
  - Cap total bytes buffered per stream.
  - Compute the decrypt length as `size_t` with an explicit check before the `int` cast.
- **Fixed:** a declared max packet id of 4096 or more is dropped (`kMaxPacketsPerFrame`); each stream may hold at most 32 MiB of incomplete frames (`kMaxBufferedBytes`, payload plus the per-packet bookkeeping reserved when a frame is first seen), and packets over budget are dropped; the frame length is checked against `INT_MAX` before the decrypt call.
- **Tests:** `CastStreaming.MaxPacketIdDrivesUnboundedAllocation` (now passing), `LargestAllowedPacketCountStaysWithinBudget`, `MaxPacketIdAboveLimitIsDropped`

### Should fix

| # | Where | Issue | Fix | Status | Fixed |
|---|-------|-------|-----|--------|-------|
| 7 | `CastSession::onReadyRead` | Accepts any 32-bit length prefix and buffers up to 4 GiB per connection before auth | Close the connection if `len > 65536` (Chromium's limit) | Test — **FIXED**: `CastSession::kMaxMessageSize` = 64 KiB; a larger prefix aborts the connection (`CastFraming.LengthPrefixAbove64KiBClosesConnection`) | 2026-12-08 |
| 8 | `CastSession::dispatchMessage` | Messages held before approval are unbounded (test: **61 MiB** held for an unapproved peer) and never expire | Hold at most N messages (for example 16) or 64 KiB in total; drop the session after an approval timeout | Test — **FIXED**: at most 16 held messages / 64 KiB (`kMaxHeldMessages`, `kMaxHeldBytes`), beyond that the peer is dropped; an unanswered prompt gives up after 60 s (`kApprovalTimeoutMs`, no automated test for the timeout); a late answer to a dropped session is ignored (`CastApproval.HeldMessagesAreBoundedAndPeerIsDropped`) | 2026-12-08 |
| 9 | `MediaPipeline::initAppsrcPipeline` + `AirPlayHandler::m_videoAppsrc` | appsrc pointers are published before PLAYING, then unref'd if PLAYING fails, while AirPlay threads keep the cached raw pointer. The pointer is also read across threads with no synchronization | Publish only after PLAYING succeeds; use `std::atomic<GstElement*>` or a ref held by AirPlay; don't cache across sessions | Reviewer (AirPlay caching confirmed by Read) — **FIXED**: appsrcs are published under a mutex only after PLAYING succeeds and cleared before teardown; other threads use `refVideoAppsrc()`/`refAudioAppsrc()` (a new reference per push) and AirPlay no longer caches them (`PipelineTest.appsrc_refs_*`, `pushing_from_another_thread_while_stopping_is_safe`) | 2026-12-08 |
| 10 | `MediaPipeline` URI `no-more-pads` (`UriPadHelper`/`UriSinks`) | Holds raw sink pointers after `gst_bin_remove` frees them; chained Ogg/Icecast streams emit `no-more-pads` again | Ref the sinks; null the field after removal; check the parent before dropping | Reviewer (plausible) — **FIXED, not reproduced**: `UriSinks`/`UriPadHelper` now own references to the sinks, `no-more-pads` only removes a sink still parented to the pipeline, and a later pad for a dropped sink is ignored. A repeated-`no-more-pads` test passes both before and after the fix, so it is a smoke test, not proof (`PipelineTest.test_uri_repeated_no_more_pads_is_safe`) | 2026-12-08 |
| 11 | `initAppsrcPipeline` called twice (AirShow handshake before the window is shown, then `ReceiverWindow`) | Old pipeline leaks and keeps PLAYING; the `HwFallback` vector races with the old fallback thread | Return early if `m_pipeline` exists; reset `HwFallback` only after `shutdownHwFallback` | Reviewer — **FIXED**: `initAppsrcPipeline` returns early when the appsrc pipeline is already running, so the first one (and its `HwFallback` thread) is kept (`PipelineTest.init_appsrc_pipeline_twice_keeps_the_first`) | 2026-12-08 |
| 12 | Miracast MS-MICE `SOURCE_READY` | Each message queues another approval prompt (`m_asyncCallbacks` grows without limit; prompt flood) | One pending approval per connection | Reviewer — **FIXED**: `m_miceApprovalPending` (reset for each new connection) and a state check make later `SOURCE_READY` messages be ignored; 1000 of them used to raise 642 prompts (`MiracastMiceApproval.RepeatedSourceReadyQueuesOnePrompt`) | 2026-12-08 |
| 13 | DLNA `GetVolume` (libupnp thread, no approval) | `g_object_get` on `m_uriVolume` while the main thread rebuilds the URI pipeline | Keep volume and mute in atomics updated on the main thread | Reviewer (plausible) — **FIXED**: `m_volume` and `m_muted` are atomics written by `setVolume`/`setMuted` on the main thread and reset when the URI pipeline is rebuilt or stopped; `getVolume()`/`isMuted()` never touch the GStreamer element. Not reproduced under ASan (the race is inside GStreamer); the test checks the values and runs a reader thread during rebuilds (`PipelineTest.volume_and_mute_reads_survive_uri_pipeline_rebuilds`) | 2026-12-08 |
| 14 | DLNA `SetAVTransportURI` | `file://` and internal `http://` URIs go straight to `uridecodebin` (local-file display, SSRF) | Allow only `http`/`https`/`rtsp`; consider blocking loopback | Reviewer — **FIXED**: `isAllowedRemoteMediaUri()` (`protocol/MediaUriPolicy.h`) allows only http/https/rtsp with a non-loopback host. DLNA `SetAVTransportURI` answers error 716 otherwise (an empty URI still clears); Cast `LOAD` answers `LOAD_FAILED` without asking the host. LAN addresses are still allowed. The DLNA action itself has no automated test (it needs a libupnp request); the policy and the Cast path do (`MediaUriPolicy.*`, `CastReceiverTest.StandaloneHostAuthAndApproval`) | 2026-12-08 |
| 15 | `WebInterface` APK download | Whole APK copied into each socket's write buffer; sockets in `ClosingState` never time out | Stream in chunks on `bytesWritten`; `abort()` on timeout in any state; cap connections | Reviewer — **FIXED**: the APK is read and written in 64 KiB chunks as the socket drains (about two chunks queued at a time); each connection has a 10 s idle timer, restarted by reads and writes, that calls `abort()` in any state; at most 32 connections; requests over 8 KiB get a 400 and only one request per connection is handled (`WebInterfaceLimits.*`). The cap test fails without the fix; the streaming tests check that downloads are intact and the server stays responsive, they do not measure the queue size | 2026-12-08 |
| 16 | `MdnsResponder` | Answers off-subnet and legacy-unicast queries to the claimed source, and echoes every question into every split packet (amplification) | Drop queries from outside local subnets (RFC 6762 §11); echo only answered questions | Reviewer — **FIXED**: queries are dropped unless the source is loopback, link-local, or inside one of our interfaces' IPv4 subnets; a legacy-unicast reply echoes only the questions it answered, and a split response repeats questions in its first packet only (`MdnsResponderTest.LegacyReplyEchoesOnlyAnsweredQuestions`, `MdnsSplit.QuestionsAppearInTheFirstPacketOnly`). The off-subnet drop has no automated test (it needs a spoofed source address); Non-link-local IPv6 senders are dropped too (the responder only listens on IPv4) | 2026-12-08 |
| 17 | `AirPlayHandler` members | `m_currentDeviceName/Id` (`std::string`) and `m_videoAppsrc` are written and read on httpd, mirror and main threads with no lock | Guard with a mutex, or pass values by copy through the callbacks | Read — **FIXED**: the name and id are written and read only through `setCurrentDevice()`/`currentDevice()` under `m_deviceMutex`, and the callbacks use local copies. (`m_videoAppsrc` was already fixed under finding 9.) `AirPlayHandlerTest.DeviceNameIsSafeAcrossThreads` hits a heap-use-after-free in `stop()` under ASan without the fix | 2026-12-08 |

### Low / hygiene

- **TSan pass** (Read) — **FIXED 2026-12-08**: ran `test_pipeline`, `test_airplay`, `test_malformed_input`, `test_security`, `test_cast`, `test_miracast` and `test_dlna` under TSan.
  - **Real race:** `AirPlayHandler::m_audioCapsSet` (and `m_running`) were plain `bool`s written by `stop()` and `onConnectionDestroy()` and read by `onAudioGetFormat()` on different threads. `AirPlayHandlerTest.DeviceNameIsSafeAcrossThreads` already exercises it and TSan flagged it (ASan cannot). Both are now `std::atomic<bool>`; the test is TSan-clean.
  - **Checked and benign (hand-offs TSan cannot see):** `SecurityManager::checkConnection` request fields and `SessionArbiter::admit` state, both handed to the main thread by a queued `invokeMethod`; `VideoTailState` and the URI bus-handler context handed to GStreamer via `gst_pad_add_probe` / `gst_bus_set_sync_handler`; everything in `test_pipeline` for findings 9, 11 and 13 and the `HwFallback` run-once logic showed no report with an AirShow frame on both sides.
  - The 12–14 lock-order-inversion reports per run are inside GStreamer.
- **DNS serializer** (Test) — **FIXED 2026-12-08**.
  - Wrote RDLENGTH as `size & 0xFFFF`. 75 300 bytes of TXT produced a corrupt packet, which is exactly the "65 537 bytes in a 16-bit field" case.
  - Emitted names longer than 255 bytes, which our own parser rejects.
  - These inputs come from config, not the network.
  - **Fixed:** `serialize()` leaves out records whose rdata exceeds 65 535 bytes or whose name (or PTR/SRV target) exceeds 255 bytes, and questions with a name over 255 bytes; the header counts match what is written (`DnsSerialize.*`).
- **MS-MICE Host Name attribute** (Test) — **FIXED 2026-12-08**: `appendBe16(host.size())` wrapped for host names of 65 536 bytes or more. The source is the local hostname, so the risk was low. The name is now cut to 65 535 bytes at a character boundary (`WifiDirectIe.HostName*`).
- **Cast OFFER** (Reviewer) — **FIXED 2026-12-08**:
  - `static_cast<uint32_t>(toDouble())` on `ssrc` was undefined behaviour for −1 or 1e20; duplicate SSRCs were accepted; `rtpPayloadType` was unchecked.
  - **Fixed:** an `ssrc` outside 0…2³²−1 or fractional, and a payload type outside 0…127, drop the stream; a stream repeating an earlier SSRC is dropped (`CastOfferTest.RejectsOutOfRangeSsrcPayloadTypeAndDuplicateSsrc`).
- **Miracast `CSeq: -1`** (Reviewer) — **FIXED 2026-12-08**: a response with `CSeq: -1` matched requests never sent, so the state machine skipped ahead. Such responses are now ignored (`MiracastHandlerTest.ResponseWithNegativeCseqIsIgnored`).
- **DLNA seek** (Reviewer) — **FIXED 2026-12-08**: `HH:MM:SS` overflowed `int` and allowed negative values. It is now parsed as 64-bit and range-checked; anything out of range seeks to 0 (`DlnaHandlerTest.ParseTimeStringRejectsOverflowAndNegatives`).
- **SecurityManager late approval** (Read) — **FIXED 2026-12-08**: after a timeout the request stayed in `m_pendingRequests`, and a late "approve + remember" still added the device to the trusted list even though its connection was refused. Each request now has a state (waiting / answered / given up) and a late answer to a given-up request is ignored (`SecurityTimeout.LateApprovalOfATimedOutRequestIsNotRemembered`).
- **Shutdown order** (Read) — **FIXED 2026-12-08**: `sessionArbiter` was declared after `protocolManager`, so it was destroyed first. It is now declared before it, so the handlers are destroyed first.
- **`CastHandler` URI-ended callback** (Reviewer) — **FIXED 2026-12-08**: it captured raw `this`; both the GStreamer-thread callback and the queued call now use a `QPointer`.

## Checked and found correct

- `dns::parse`:
  - Compression loops are capped at 32 jumps.
  - Names longer than 255 bytes are rejected.
  - Extended label types are rejected.
  - rdlength and SRV bounds are checked.
  - 200 000 mutated packets ran under ASan with no reports.
- `WifiDirectBeacon::parseWfdRtspPort`: bounds are correct; 100 000 random inputs ran under ASan.
- Cast channel garbage protobufs and malformed JSON payloads are ignored safely.
- Cast RTP/RTCP header and extension bounds are correct (fuzzed).
- Cast session teardown uses a queued `finished()`, so there is no use-after-free from a session deleting itself mid-read.
- `CastSession` approval callbacks use `QPointer`.
- SecurityManager sync requests are `shared_ptr`, so a timed-out request is never a use-after-free.
- `airshow_dnssd.c` `txt_set` bounds: entries are at most 255 bytes and the total is at most 1024.
- Miracast `miceMessageLength` and `SOURCE_READY` TLV bounds; sockets are always closed via `deleteLater`.
- Hardware→software decoder fallback runs at most once and never after shutdown.
- SRT/RIST push and teardown use a mutex plus a ref, and librist threads are joined before free.
- Cast OFFER key and IV hex parsing: exactly 32 hex characters into 16 bytes.
- libplist (vendored 2.6 `.so`, used by uxplay on bplists from the iPhone): 300 000 mutated binary and XML plists ran with no crash (crash detection only).
- protobuf (Cast): random and malformed CastMessages were handled correctly.
