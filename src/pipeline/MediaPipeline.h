#pragma once
#include <memory>
#include "DecoderInfo.h"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <atomic>
#include <thread>
#include <optional>
#include <functional>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <QImage>
#include "YuvFrame.h"

namespace airshow {

// Hardware-decode watchdog for one live pipeline with a fixed decoder (AirPlay /
// AirShow appsrc, Miracast): when VA-API decoding fails, the decoder and video tail
// are swapped for software ones and the stream carries on. See MediaPipeline.cpp.
// True when AIRSHOW_V4L2_DECODE=1 asks for V4L2 hardware H.264 decoding (Raspberry Pi 4)
// in the pipelines that can feed its I420 output straight to the renderer.
bool v4l2HardwareDecodeEnabled();

struct HwFallback {
    // Set by the pipeline's init
    const char* label = "";
    const char* parse = "";          // element in front of the decoder (kept)
    const char* decoder = "";
    const char* decodeQueue = "";
    const char* tail = "";
    const char* sink = "";
    std::vector<std::string> cycle;  // restarted around the swap, upstream first
    bool wholePipeline = false;      // restart the whole pipeline instead (Miracast)
    bool yuv = false;                // the sink takes I420: the software tail leaves it as is
    GstElement* pipeline = nullptr;  // not owned

    std::atomic<bool>     gpu{false};     // this session decodes on the GPU
    std::atomic<bool>     started{false}; // a fallback ran (or is shutting down)
    std::atomic<bool>     cancel{false};
    std::atomic<uint64_t> frames{0};      // decoded frames that reached the sink
    std::atomic<uint64_t> inputs{0};      // encoded access units fed to the decoder
    std::atomic<int64_t>  firstInputUs{0};
    std::mutex            mutex;
    std::thread           thread;
};

class MediaPipeline {
public:
    // Process-wide video policy, set once at startup (before any pipeline is built).
    // Largest video height handed to the display: frames are scaled down to fit
    // maxHeight * 16/9 x maxHeight (either way up), aspect ratio kept. 0 = no limit.
    static void setMaxVideoHeight(int height);
    // false: software decode and CPU conversion only, in every protocol.
    static void setHardwareAcceleration(bool enabled);

    MediaPipeline();
    ~MediaPipeline();

    // Initialise and start the test pipeline (videotestsrc + audiotestsrc).
    // Video goes to the VideoFrameCallback; qmlVideoItem is unused (kept for API
    // compatibility with the earlier qml6glsink design), as in the other init*() calls.
    bool init(void* qmlVideoItem);

    // Build a videotestsrc ! x264enc ! decodebin pipeline to exercise hardware
    // decoder detection (D-11). Added here for Plan 03; stub returns false until then.
    bool initDecoderPipeline();

    // Mute/unmute audio (D-08: set volume to 0.0 / 1.0 on autoaudiosink)
    void setMuted(bool muted);
    bool isMuted() const;

    // Returns the decoder selected by decodebin (populated after pipeline starts)
    std::optional<DecoderInfo> activeDecoder() const;

    // Callback invoked when decodebin selects a decoder — on GStreamer's
    // streaming thread, possibly more than once (fallback between decoders).
    using DecoderSelectedCallback = std::function<void(const DecoderInfo&)>;
    void setDecoderSelectedCallback(DecoderSelectedCallback cb);

    void stop();

    // Transition the active pipelines to PLAYING.
    void play();

    // True if init() succeeded but play() hasn't been called yet.
    bool needsPlay() const { return m_needsPlay; }

    // White-box accessor for tests — allows gst_element_get_state on a real pointer.
    // Returns nullptr if init() has not been called or pipeline has been stopped.
    GstElement* gstPipeline() const { return m_pipeline; }

    // Phase 4: appsrc-based pipeline for live protocol data (D-03)
    // Video branch: appsrc ! h264parse ! [vaapih264dec|avdec_h264] ! videoconvert ! appsink
    // Audio branch: appsrc ! decodebin ! audioconvert ! audioresample ! autoaudiosink
    // Video frames are delivered as RGBA QImages via the VideoFrameCallback set below.
    // Uses decodebin for audio to handle AAC/ALAC codec negotiation automatically.
    bool initAppsrcPipeline(void* qmlVideoItem);

    // Callback invoked from GStreamer's streaming thread when a decoded video frame
    // is ready. The QImage is RGBA format. Must be set before initAppsrcPipeline().
    using VideoFrameCallback = std::function<void(QImage)>;
    void setVideoFrameCallback(VideoFrameCallback cb);

    // Optional second sink for planar I420 frames, so the GPU does the YUV→RGB
    // conversion. Pipelines that can hand over I420 (SRT/RIST streams) offer it to
    // their appsink next to RGBA when this is set before they are built; all
    // others, and a pipeline built without it, still deliver RGBA QImages.
    using YuvFrameCallback = std::function<void(YuvFramePtr)>;
    void setYuvFrameCallback(YuvFrameCallback cb);

    // Promise that setVideoFrameCallback() will be called once the window is up.
    // Pipelines built before then (a stream listener starts at launch, the window's
    // scene graph is ready later) get the real video sink instead of a fakesink
    // that would throw every frame away. Call at startup in the app, never in tests.
    void expectVideoOutput();

    // Accessors for protocol handlers to push encoded buffers into the pipeline.
    // Valid after initAppsrcPipeline() returns true; null otherwise.
    //
    // videoAppsrc()/audioAppsrc() return a borrowed pointer: only for the thread
    // that also calls stop()/initAppsrcPipeline() (the Qt main thread), or for a
    // null check.
    //
    // From any other thread (AirPlay's RAOP thread) use refVideoAppsrc()/
    // refAudioAppsrc(): they return a new reference (null if there is no running
    // appsrc pipeline) that the caller must gst_object_unref() after pushing. A
    // pipeline torn down meanwhile makes the push fail instead of touching freed
    // memory. Do not cache the result across sessions.
    GstElement* videoAppsrc() const { std::lock_guard<std::mutex> l(m_appsrcMutex); return m_videoAppsrc; }
    GstElement* audioAppsrc() const { std::lock_guard<std::mutex> l(m_appsrcMutex); return m_audioAppsrc; }
    GstElement* refVideoAppsrc() const;
    GstElement* refAudioAppsrc() const;

    // Set audio caps dynamically when codec type is known (avoids caps negotiation delays).
    // capsString examples:
    //   "audio/mpeg,mpegversion=4,stream-format=raw,channels=2,rate=44100"  (AAC)
    //   "audio/x-alac,channels=2,rate=44100,samplesize=16"                  (ALAC)
    void setAudioCaps(const char* capsString);

    // Phase 5: URI-based pipeline for DLNA media playback (D-04, D-05)
    // Pipeline: uridecodebin ! [video: videoconvert ! appsink → VideoFrameCallback]
    //                          [audio: audioconvert ! audioresample ! volume ! autoaudiosink]
    // live: a live stream (a screen mirrored over HTTP, Cast LOAD streamType
    // LIVE): clock-synced like a file with a 300 ms latency budget, late video
    // frames (>500 ms) dropped, and the decode buffer bounded to ~1 s. A sender
    // that streams faster than real time (VLC) is paced by back-pressure, so the
    // picture can't race ahead of the audio. Not live: plain
    // clock-synced playback (DLNA, Cast media).
    bool initUriPipeline(void* qmlVideoItem, bool live = false);
    // These apply to the pipeline made by the last initUriPipeline(); call them
    // before setUri().
    // Where to start. A seekable stream is seeked there once it has prerolled;
    // uriStartSeeked() then returns true.
    void setUriStartPosition(gint64 positionNs);
    bool uriStartSeeked() const;
    // Called once, from a GStreamer thread, at end of stream or on error.
    void setUriEndedCallback(std::function<void(bool error)> onEnded);
    // Changes with every initUriPipeline(), so a protocol can tell whether the
    // URI pipeline is still the one it started.
    uint64_t uriGeneration() const { return m_uriGeneration; }
    // Borrowed pointer to the URI pipeline (diagnostics and tests); null if none.
    GstElement* uriPipeline() const { return m_uriPipeline; }
    void setUri(const std::string& uri);
    void playUri();
    void pauseUri();
    void stopUri();
    gint64 queryPosition() const;   // nanoseconds, or -1
    gint64 queryDuration() const;   // nanoseconds, or -1
    void seekUri(gint64 positionNs);
    void setVolume(double volume);  // 0.0-1.0; applied to uri volume element
    double getVolume() const;       // returns current volume (0.0-1.0)

    // Store the QML video item pointer (kept for the protocol handlers' startup
    // wiring; all video now goes through the VideoFrameCallback).
    void setQmlVideoItem(void* qmlVideoItem);

    // Google Cast Streaming playback. CastStreamingReceiver does the network side
    // and pushes complete, decrypted encoded frames here.
    // videoCaps / audioCaps are GStreamer caps strings for the selected codecs
    // (e.g. "video/x-vp8", "audio/x-opus,..."); pass "" to omit a branch.
    bool initCastPipeline(const std::string& videoCaps, const std::string& audioCaps);
    void pushCastVideoFrame(const uint8_t* data, size_t size, bool keyFrame);
    void pushCastAudioFrame(const uint8_t* data, size_t size);
    void stopCast();
    GstElement* castPipeline() const { return m_castPipeline; }

    // Phase 8: Miracast MPEG-TS/RTP receive pipeline (D-09, D-10).
    //
    // Pipeline: udpsrc(port=udpPort) ! rtpmp2tdepay ! tsparse ! tsdemux
    //   [video: queue ! h264parse ! vaapidecodebin/avdec_h264 ! videoconvert ! appsink]
    //   [audio: queue ! decodebin (AAC or LPCM) ! audioconvert ! audioresample ! autoaudiosink]
    //
    // Uses dynamic pads from tsdemux (same pattern as uridecodebin in initUriPipeline).
    // Video goes to the VideoFrameCallback (fakesink if none is set — headless tests).
    // ipv6Source: the source reached us over IPv6, so RTP will arrive over IPv6;
    // the UDP socket is then bound to "::" (dual-stack) instead of 0.0.0.0.
    // Pipeline starts in GST_STATE_PAUSED; MiracastHandler calls playMiracast() when the
    // source accepts PLAY (M7).
    bool initMiracastPipeline(void* qmlVideoItem, int udpPort, bool ipv6Source = false);

    // Set the Miracast pipeline to PLAYING. Returns false if none exists or the
    // state change fails.
    bool playMiracast();

    // Stop and clean up the Miracast pipeline. Safe to call if not started.
    void stopMiracast();

    // Health counters for the current Miracast session (reset by initMiracastPipeline):
    // decoded video frames, and stream errors (TS continuity breaks / decode errors)
    // that usually mean a corrupted picture until the next IDR frame.
    uint64_t miracastFramesDecoded() const { return m_miracastFrames.load(); }
    uint64_t miracastStreamErrors() const  { return m_miracastErrors.load(); }

    // One-line summary of how much is buffered in the Miracast pipeline (jitter
    // buffer, queues), for diagnosing latency. Empty if no pipeline.
    std::string miracastBufferReport() const;

    // White-box accessor for tests — allows gst_element_get_state on the miracast pipeline.
    GstElement* miracastPipeline() const { return m_miracastPipeline; }

    // Network video stream receiver (SRT): srtsrc ! decodebin, with video and audio
    // going to the same display branches as the other protocols. The stream is
    // normally MPEG-TS (any codec decodebin can decode: H.264, HEVC, MPEG-2, AAC, ...).
    // Listener mode waits for a sender to connect; caller mode connects to one.
    struct StreamSourceConfig {
        // Push: no network source of its own. The caller feeds MPEG-TS bytes with
        // pushStreamData() (RIST, via librist); host/port/passphrase etc. are unused.
        enum class Mode { Listener, Caller, Push };
        Mode        mode = Mode::Listener;
        std::string host;                  // caller: server to connect to; listener: ignored
        int         port = 0;
        std::string passphrase;            // SRT encryption, 10-79 characters; empty = none
        int         keyLength = 16;        // AES key bytes: 16 (AES-128), 24 or 32
        std::string streamId;              // SRT access-control stream id; empty = none
        int         latencyMs = 200;       // SRT receive latency (loss recovery window)
        // Listener only: called when a sender connects (from an SRT thread) with its
        // IP address and stream id; return false to refuse it. Default: accept all.
        std::function<bool(const std::string& address, const std::string& streamId)> acceptCaller;
    };
    enum class StreamEvent {
        PeerConnected,  // listener: a sender connected (detail = its address)
        FirstFrame,     // the first video frame was decoded
        Ended,          // connection lost or stream finished (detail = why); sent once
                        // per session, also when a caller-mode connect never succeeds
        Failed          // pipeline error (detail = message)
    };
    using StreamEventCallback = std::function<void(StreamEvent, const std::string& detail)>;

    // Events arrive on GStreamer threads. Set before initStreamPipeline.
    void setStreamEventCallback(StreamEventCallback cb);

    // Build the pipeline (PAUSED, nothing connected yet). False if an element is
    // missing or the settings are invalid.
    bool initStreamPipeline(const StreamSourceConfig& config);

    // Push mode only: feed MPEG-TS bytes to the pipeline (copied). Thread-safe;
    // never blocks: if the decoder falls behind, the oldest data is dropped.
    bool pushStreamData(const uint8_t* data, size_t size);

    // Start connecting/receiving. Returns at once: a caller-mode connect can take
    // seconds, so the state change runs on a GStreamer thread; a failure arrives as
    // StreamEvent::Failed.
    bool playStream();

    // Stop and clean up. Safe to call if not started.
    void stopStream();

    uint64_t streamFramesDecoded() const { return m_streamFrames.load(); }
    GstElement* streamPipeline() const { return m_streamPipeline; }

private:
    HwFallback  m_appsrcHw;       // AirPlay / AirShow video
    HwFallback  m_miracastHw;
    GstElement* m_pipeline        = nullptr;
    GstElement* m_decoderPipeline = nullptr;
    GstElement* m_audioSink       = nullptr;
    // Guarded by m_appsrcMutex: published once the pipeline is PLAYING, cleared
    // before it is torn down
    void unpublishAppsrcs();
    mutable std::mutex m_appsrcMutex;
    GstElement* m_videoAppsrc     = nullptr;
    GstElement* m_audioAppsrc     = nullptr;
    // Atomic: DLNA's GetMute/GetVolume read these on a libupnp thread, while the
    // main thread changes them and rebuilds the URI pipeline (so no g_object_get
    // on m_uriVolume from other threads).
    std::atomic<bool>   m_muted   {false};
    std::atomic<double> m_volume  {1.0};
    bool        m_needsPlay       = false;
    // Written from GStreamer's streaming thread (decodebin element-added), read
    // from the caller's thread; decodebin may try several decoders in turn.
    mutable std::mutex         m_decoderMutex;
    std::optional<DecoderInfo> m_activeDecoder;
    DecoderSelectedCallback    m_decoderCallback;

    // Phase 5: URI-based pipeline members (separate from appsrc pipeline)
    GstElement* m_uriPipeline  = nullptr;  // separate pipeline for URI mode
    GstElement* m_uriDecodebin = nullptr;  // kept for uri property access
    GstElement* m_uriVolume    = nullptr;  // volume element for SetVolume
    // Shared with the bus handler, which runs on GStreamer threads.
    struct UriContext {
        GstElement*               pipeline = nullptr;
        std::function<void(bool)> onEnded;
        std::atomic<gint64>       startPosition{0};
        std::atomic<bool>         startHandled{false};
        std::atomic<bool>         seeked{false};
        std::atomic<bool>         ended{false};
    };
    static GstBusSyncReply onUriBusMessage(GstBus* bus, GstMessage* msg, gpointer data);
    std::shared_ptr<UriContext> m_uriContext;
    uint64_t                    m_uriGeneration = 0;

    void*       m_qmlVideoItem   = nullptr;  // stored by setQmlVideoItem()

    // Google Cast Streaming playback pipeline (separate from the AirPlay appsrc pipeline)
    GstElement* m_castPipeline  = nullptr;
    GstElement* m_castVideoSrc  = nullptr;
    GstElement* m_castAudioSrc  = nullptr;
    GstElement* m_castAudioSink = nullptr;

    // Phase 8: Miracast MPEG-TS/RTP pipeline (separate pipeline, same pattern as m_uriPipeline)
    GstElement* m_miracastPipeline = nullptr;
    std::atomic<uint64_t> m_miracastFrames{0};
    std::atomic<uint64_t> m_miracastErrors{0};

    // Network stream (SRT) pipeline
    GstElement* m_streamPipeline = nullptr;
    std::atomic<uint64_t> m_streamFrames{0};
    GstElement* m_streamAppsrc = nullptr;   // Push mode; guarded by m_streamPushMutex
    std::mutex  m_streamPushMutex;
    std::atomic<bool> m_streamEnded{false};
    std::shared_ptr<std::atomic<bool>> m_streamCancelled;
    std::thread m_streamStartThread;   // runs the (possibly blocking) PLAYING change
    std::mutex m_streamCallbackMutex;
    StreamEventCallback m_streamCallback;
    void emitStreamEvent(StreamEvent event, const std::string& detail);

    // Static member callback for decodebin "element-added" signal (Plan 03).
    // Declared here so it has natural access to private members via the
    // MediaPipeline* cast of the gpointer userdata — no friend needed.
    static void onElementAdded(GstBin* bin, GstElement* element, gpointer userData);

    // Static appsink new-sample callback — called from GStreamer's streaming thread.
    // Must match GstAppSinkCallbacks::new_sample signature (GstAppSink*, not GstElement*).
    static GstFlowReturn onNewVideoSample(GstAppSink* sink, gpointer userData);

    // Video output shared by every display pipeline: an appsink that delivers RGBA
    // QImages to m_videoFrameCallback (→ VideoFrameSink in QML), or a fakesink when
    // no callback is registered (headless tests). Callers put videoconvert in front.
    // realtime: mirroring streams show frames as soon as they decode (no clock sync,
    // no preroll); false for file/URI playback, which must play at its own pace.
    // acceptYuv: also accept I420 (needs a YuvFrameCallback; the caller's tail must
    // then produce I420 or RGBA).
    // autoRotate (with acceptYuv): follow the stream's image-orientation tag by setting
    // YuvFrame::rotation, for a tail that leaves the rotation to the renderer.
    GstElement* createVideoSink(const char* name, bool realtime, bool acceptYuv = false,
                                bool autoRotate = false);

    VideoFrameCallback m_videoFrameCallback;
    YuvFrameCallback   m_yuvFrameCallback;
    bool               m_videoOutputExpected = false;
    // The callback is set from the GUI thread and read on streaming threads
    mutable std::mutex m_videoCallbackMutex;
    VideoFrameCallback videoFrameCallback() const;
    YuvFrameCallback   yuvFrameCallback() const;
};

} // namespace airshow
