// gio first: its structs have a member named "signals", which Qt's keyword macro breaks
#include <gio/gio.h>
#include "pipeline/MediaPipeline.h"
#include "protocol/MediaUriPolicy.h"
#include <atomic>
#include <cstring>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <gst/app/gstappsrc.h>
#include <glib.h>
#include <tuple>
#include <algorithm>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <mutex>
#include <atomic>

namespace airshow {

namespace {
// True if autoaudiosink can actually play: probes with a one-buffer audiotestsrc
// pipeline taken to PAUSED. Only success is remembered, so audio that appears
// later (HDMI plugged in, a slow sound server) is picked up by the next session. Machines without an audio stack (headless
// servers, CI runners) fail here; a failing sink would otherwise error whole
// pipelines, video included. AIRSHOW_NULL_AUDIO_SINK forces "no audio".
bool audioOutputUsable() {
    static std::atomic<bool> known{false};
    if (known) return true;
    const bool usable = [] {
        if (g_getenv("AIRSHOW_NULL_AUDIO_SINK")) return false;
        GstElement* p   = gst_pipeline_new("audio-probe");
        GstElement* src = gst_element_factory_make("audiotestsrc", nullptr);
        GstElement* snk = gst_element_factory_make("autoaudiosink", nullptr);
        if (!p || !src || !snk) {
            if (p) gst_object_unref(p);
            if (src) gst_object_unref(src);
            if (snk) gst_object_unref(snk);
            return false;
        }
        g_object_set(src, "num-buffers", 1, nullptr);
        gst_bin_add_many(GST_BIN(p), src, snk, nullptr);
        bool ok = gst_element_link(src, snk) &&
                  gst_element_set_state(p, GST_STATE_PAUSED) != GST_STATE_CHANGE_FAILURE;
        if (ok) {
            GstBus* bus = gst_element_get_bus(p);
            GstMessage* m = gst_bus_timed_pop_filtered(bus, 2 * GST_SECOND,
                GstMessageType(GST_MESSAGE_ASYNC_DONE | GST_MESSAGE_ERROR));
            ok = m && GST_MESSAGE_TYPE(m) == GST_MESSAGE_ASYNC_DONE;
            if (m) gst_message_unref(m);
            gst_object_unref(bus);
        }
        gst_element_set_state(p, GST_STATE_NULL);
        gst_object_unref(p);
        return ok;
    }();
    if (usable) known = true;
    return usable;
}

// autoaudiosink, or a fakesink (with a one-time log line) when there is no usable
// audio output, so a machine without audio still shows video.
GstElement* makeAudioSink(const char* name) {
    if (audioOutputUsable()) return gst_element_factory_make("autoaudiosink", name);
    static std::once_flag once;
    std::call_once(once, [] {
        g_message("MediaPipeline: no usable audio output — audio will be discarded");
    });
    GstElement* fake = gst_element_factory_make("fakesink", name);
    if (fake) g_object_set(fake, "sync", FALSE, "async", FALSE, nullptr);
    return fake;
}
}  // namespace

namespace {
// Process-wide video policy, set once at startup (settings / command line).
std::atomic<int>  g_maxVideoHeight{1080};   // 0 = no limit
std::atomic<bool> g_hardwareAcceleration{true};

// EXPERIMENT: let decodebin use a V4L2 hardware H.264 decoder (Raspberry Pi) in the
// SRT/RIST stream pipeline. Its I420 output goes to the renderer as is (the GPU does
// the YUV→RGB conversion), no CPU or ISP conversion. Off unless AIRSHOW_V4L2_DECODE=1.
bool v4l2DecodeEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("AIRSHOW_V4L2_DECODE");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}
}  // namespace
bool v4l2HardwareDecodeEnabled() { return v4l2DecodeEnabled(); }
namespace {

// H.264 decoder for live mirroring: VA-API hardware decode (Intel/AMD GPUs;
// vaapiFactory is the element the caller prefers), else software.
//
// V4L2 hardware decoders (v4l2h264dec, e.g. Raspberry Pi 4) are deliberately not
// used: their frames are in DMA buffers the CPU reads uncached, and the appsink
// path copies every frame to RGBA on the CPU. Measured on a Pi 4 at 1080p:
// v4l2h264dec ! v4l2convert ! RGBA + a pixel copy = 3.5 fps, v4l2h264dec !
// videoconvert = 13.5 fps, avdec_h264 ! videoconvert (4 threads) = 29 fps.
// Using them needs a zero-copy (DMABuf -> EGL) display path.
//
// Exception: with AIRSHOW_V4L2_DECODE=1, a pipeline whose sink takes I420 (Miracast)
// passes allowV4l2 and gets v4l2h264dec, whose planar output goes to the renderer
// unconverted (see makeVideoTail's yuv). *v4l2 reports that it was chosen.
GstElement* makeH264Decoder(const char* vaapiFactory, const char* name, const char* context,
                            bool* gpuDecode = nullptr, bool allowV4l2 = false,
                            bool* v4l2 = nullptr) {
    // vah264dec is the current VA-API decoder (gst-plugins-bad "va"); the
    // caller's legacy gst-vaapi element is the second choice.
    const bool hw = g_hardwareAcceleration.load();
    const bool tryV4l2 = allowV4l2 && hw && v4l2DecodeEnabled();
    for (const char* factory : {"vah264dec", vaapiFactory, "v4l2h264dec", "avdec_h264"}) {
        const bool isV4l2 = std::strcmp(factory, "v4l2h264dec") == 0;
        if (isV4l2 ? !tryV4l2 : (!hw && std::strcmp(factory, "avdec_h264") != 0)) continue;
        if (GstElement* e = gst_element_factory_make(factory, name)) {
            g_message("%s — H.264 decoder: %s", context, factory);
            if (v4l2) *v4l2 = isV4l2;
            if (gpuDecode) *gpuDecode = (std::strcmp(factory, "avdec_h264") != 0) && !isV4l2;
            return e;
        }
    }
    return nullptr;
}

// Whether the video sink takes I420 as it is (see makeVideoTail's yuv): an appsink
// built with a YuvFrameCallback does; one with only the RGBA callback does not.
// A fakesink (headless) takes anything.
bool sinkTakesI420(GstElement* sink) {
    if (!sink || !GST_IS_APP_SINK(sink)) return true;
    GstCaps* caps = nullptr;
    g_object_get(sink, "caps", &caps, nullptr);
    GstCaps* i420 = gst_caps_from_string("video/x-raw,format=I420");
    const bool ok = caps && gst_caps_can_intersect(caps, i420);
    gst_caps_unref(i420);
    if (caps) gst_caps_unref(caps);
    return ok;
}

// RGBA conversion for the appsink is per-pixel CPU work: use every core.
void useAllCores(GstElement* videoConvert) {
    if (videoConvert &&
        g_object_class_find_property(G_OBJECT_GET_CLASS(videoConvert), "n-threads")) {
        g_object_set(videoConvert, "n-threads", g_get_num_processors(), nullptr);
    }
}

// Everything between the decoder and the appsink: [rotation] ! convert to RGBA !
// scale to the configured maximum size. With GPU decode, vapostproc does all of it
// on the GPU so only display-sized frames reach the CPU; measured on a Renoir iGPU,
// 10 s of H.264: 1080p60 6.6 s CPU (avdec_h264 ! videoconvert) vs 0.2 s, 4K30 11.8 s
// vs 0.2 s, and 4K/60 HEVC rotated 46 s to play 17.5 s vs real time. Without a GPU
// (or with hardware acceleration switched off) it is [videoflip !] videoconvertscale.
//
// The output size is computed from the stream, because a width/height range makes
// GStreamer pick a square: a probe on the first element's sink pad reads the
// size from the caps event and the rotation from the orientation tag, fits the frame
// inside maxHeight*16/9 x maxHeight (either way up) keeping its aspect ratio, and
// sets the capsfilter at the end.
struct VideoTailState {
    GstElement* caps = nullptr;
    int  maxHeight = 1080;
    int  inW = 0, inH = 0;
    bool swap = false;       // rotation by 90/270 degrees
    bool autoRotate = false;
    bool deferRotation = false;    // the renderer rotates: the output keeps the input's orientation
    const char* format = "RGBA";   // or "I420": the tail's output, see makeVideoTail

    void update() {
        if (!caps || inW <= 0 || inH <= 0) return;
        const bool turn = swap && !deferRotation;
        int w = turn ? inH : inW, h = turn ? inW : inH;
        if (maxHeight > 0) {
            const double boxLong = maxHeight * 16.0 / 9.0, boxShort = maxHeight;
            const double lng = std::max(w, h), sht = std::min(w, h);
            const double k = std::min({1.0, boxLong / lng, boxShort / sht});
            if (k < 1.0) {
                w = std::max(2, static_cast<int>(w * k + 0.5) & ~1);
                h = std::max(2, static_cast<int>(h * k + 0.5) & ~1);
            }
        }
        const std::string str = std::string("video/x-raw,format=") + format + ",width=" + std::to_string(w) +
                                ",height=" + std::to_string(h);
        GstCaps* c = gst_caps_from_string(str.c_str());
        g_object_set(caps, "caps", c, nullptr);
        gst_caps_unref(c);
    }
};

GstPadProbeReturn videoTailProbe(GstPad*, GstPadProbeInfo* info, gpointer data) {
    auto* st = static_cast<VideoTailState*>(data);
    GstEvent* ev = GST_PAD_PROBE_INFO_EVENT(info);
    if (GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
        GstCaps* c = nullptr;
        gst_event_parse_caps(ev, &c);
        const GstStructure* str = c ? gst_caps_get_structure(c, 0) : nullptr;
        int w = 0, h = 0;
        if (str && gst_structure_get_int(str, "width", &w) &&
            gst_structure_get_int(str, "height", &h)) {
            st->inW = w;
            st->inH = h;
            st->update();
        }
    } else if (GST_EVENT_TYPE(ev) == GST_EVENT_TAG && st->autoRotate) {
        GstTagList* tags = nullptr;
        gst_event_parse_tag(ev, &tags);
        gchar* orient = nullptr;
        if (tags && gst_tag_list_get_string(tags, GST_TAG_IMAGE_ORIENTATION, &orient)) {
            st->swap = strstr(orient, "rotate-90") || strstr(orient, "rotate-270");
            g_free(orient);
            st->update();
        }
    }
    return GST_PAD_PROBE_OK;
}

// gpu: use vapostproc when available (and hardware acceleration is not disabled).
// autoRotate: follow the stream's rotation tag (file playback). Never returns null.
// yuv: the sink takes I420, so the tail outputs I420 and leaves the colour
// conversion (and, with autoRotate, the rotation: the sink reads the tag, see
// createVideoSink) to the renderer. Without a GPU chain it only converts what is not
// already I420 (a no-op for avdec_h264 and v4l2h264dec); with vapostproc, the GPU
// scales and hands over I420. Either way the size cap still applies.
// vapostproc is never asked for RGBA when I420 will do: Mesa's radeonsi VA driver
// (Renoir, GStreamer 1.28.2, Mesa 26.2.4) writes ABGR bytes into buffers negotiated as
// RGBA, which showed every stream washed out pink; RGBx, BGRA, I420 and NV12 are right.
GstElement* makeVideoTail(const char* name, bool gpu, bool autoRotate, bool yuv = false) {
    GstElement* bin = gst_bin_new(name);
    std::vector<GstElement*> chain;
    const bool i420 = yuv;
    if (gpu && g_hardwareAcceleration.load()) {
        if (GstElement* post = gst_element_factory_make("vapostproc", nullptr)) {
            // With I420 output the renderer turns the picture (see above): turning
            // here too would turn it twice.
            if (autoRotate && !i420) g_object_set(post, "video-direction", 8 /* auto */, nullptr);
            chain.push_back(post);
        }
    }
    if (chain.empty()) {
        if (autoRotate && !i420) {
            if (GstElement* flip = gst_element_factory_make("videoflip", nullptr)) {
                g_object_set(flip, "video-direction", 8 /* auto */, nullptr);
                chain.push_back(flip);
            } else {
                g_warning("MediaPipeline: videoflip missing, rotation metadata ignored");
            }
        }
        GstElement* conv = gst_element_factory_make("videoconvertscale", nullptr);
        if (!conv) conv = gst_element_factory_make("videoconvert", nullptr);
        useAllCores(conv);
        chain.push_back(conv);
    }
    GstElement* caps = gst_element_factory_make("capsfilter", nullptr);
    auto* st = new VideoTailState;
    st->caps = caps;
    st->maxHeight = g_maxVideoHeight.load();
    st->autoRotate = autoRotate;
    if (i420) st->format = "I420";
    st->deferRotation = i420 && autoRotate;
    GstCaps* c = gst_caps_from_string(i420 ? "video/x-raw,format=I420" : "video/x-raw,format=RGBA");
    g_object_set(caps, "caps", c, nullptr);
    gst_caps_unref(c);
    chain.push_back(caps);
    for (GstElement* e : chain) gst_bin_add(GST_BIN(bin), e);
    for (size_t i = 0; i + 1 < chain.size(); ++i) gst_element_link(chain[i], chain[i + 1]);
    GstPad* sinkPad = gst_element_get_static_pad(chain.front(), "sink");
    GstPad* srcPad  = gst_element_get_static_pad(caps, "src");
    gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, videoTailProbe, st,
                      [](gpointer d) { delete static_cast<VideoTailState*>(d); });
    gst_element_add_pad(bin, gst_ghost_pad_new("sink", sinkPad));
    gst_element_add_pad(bin, gst_ghost_pad_new("src", srcPad));
    gst_object_unref(sinkPad);
    gst_object_unref(srcPad);
    return bin;
}

// Called when decodebin exposes its video pad: build the tail that matches the
// decoder it chose and put it between the pre-linked queue and the video sink.
void insertVideoTail(GstElement* decodebin, GstElement* queue, GstElement* sink,
                     const char* name, bool gpu, bool autoRotate, bool yuv = false) {
    GstObject* pipe = gst_element_get_parent(decodebin);
    if (!pipe) return;
    GstPad* qsrc = gst_element_get_static_pad(queue, "src");
    const bool done = qsrc && gst_pad_is_linked(qsrc);
    if (qsrc) gst_object_unref(qsrc);
    if (!done) {
        GstElement* tail = makeVideoTail(name, gpu, autoRotate, yuv);
        gst_bin_add(GST_BIN(pipe), tail);
        if (!gst_element_link_many(queue, tail, sink, nullptr))
            g_warning("MediaPipeline: could not link the video tail");
        gst_element_sync_state_with_parent(tail);
    }
    gst_object_unref(pipe);
}

// uridecodebin "autoplug-select" handler: never use a V4L2 hardware video decoder
// (Raspberry Pi). Its DMA-buffer frames are read uncached by the CPU RGBA
// conversion, several times slower than software decode + multi-threaded
// videoconvert (see makeH264Decoder). Skipping makes decodebin fall back to avdec_*.
// What decodebin chose, so the video tail can match the decoder's output.
struct DecoderChoice {
    std::atomic<bool> vaDecoder{false};   // frames arrive as VA surfaces
};

// decodebin "autoplug-query" handler for the V4L2 mode: answer the caps queries of a
// v4l2 decoder's src pad as "system memory only". Left to itself, v4l2h264dec offers
// DMABuf/DMA_DRM frames first and decodebin settles on that before the video tail
// exists; the tail and appsink take I420 in plain memory. Everything else: not handled.
gboolean systemMemoryOnly(GstElement*, GstPad*, GstElement* element, GstQuery* query, gpointer) {
    GstElementFactory* f = element ? gst_element_get_factory(element) : nullptr;
    if (!f || !g_str_has_prefix(GST_OBJECT_NAME(f), "v4l2")) return FALSE;
    const GstQueryType type = GST_QUERY_TYPE(query);
    if (type != GST_QUERY_CAPS && type != GST_QUERY_ACCEPT_CAPS) return FALSE;
    GstCaps* sysmem = gst_caps_from_string("video/x-raw");
    if (type == GST_QUERY_CAPS) {
        GstCaps* filter = nullptr;
        gst_query_parse_caps(query, &filter);
        GstCaps* res = filter ? gst_caps_intersect_full(filter, sysmem, GST_CAPS_INTERSECT_FIRST)
                              : gst_caps_ref(sysmem);
        gst_query_set_caps_result(query, res);
        gst_caps_unref(res);
    } else {
        GstCaps* c = nullptr;
        gst_query_parse_accept_caps(query, &c);
        // Plain video/x-raw has no memory feature, so a DMABuf-featured caps doesn't match.
        gst_query_set_accept_caps_result(query, c && gst_caps_is_subset(c, sysmem));
    }
    gst_caps_unref(sysmem);
    return TRUE;
}

guint skipV4l2VideoDecoder(GstElement*, GstPad*, GstCaps*, GstElementFactory* factory,
                           gpointer data) {
    constexpr guint kAutoplugTry = 0, kAutoplugSkip = 2;  // GstAutoplugSelectResult
    const gchar* name  = GST_OBJECT_NAME(factory);
    const gchar* klass = gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS);
    const bool isVideoDecoder = klass && strstr(klass, "Decoder") && strstr(klass, "Video");
    // Only the H.264 decoder: v4l2slh265dec (Raspberry Pi 4) outputs the Broadcom tiled
    // NV12_128C8 only, which neither the ISP nor videoconvert turns into I420 quickly
    // (measured: 1080p30 HEVC costs about 158% CPU, against less with avdec_h265).
    if (name && isVideoDecoder && data && std::strcmp(name, "v4l2h264dec") == 0 &&
        v4l2DecodeEnabled()) {
        g_message("MediaPipeline: trying V4L2 hardware decoder %s", name);
        return kAutoplugTry;
    }
    if (name && isVideoDecoder &&
        (g_str_has_prefix(name, "v4l2") ||
         (!g_hardwareAcceleration.load() && strstr(klass, "Hardware")))) {
        g_message("MediaPipeline: skipping hardware decoder %s", name);
        return kAutoplugSkip;
    }
    if (name && isVideoDecoder && data && g_str_has_prefix(name, "va"))
        static_cast<DecoderChoice*>(data)->vaDecoder = true;
    return kAutoplugTry;
}


// ── Hardware decode fallback ──────────────────────────────────────────────────
// A VA-API decoder can refuse a stream (4:4:4 or 10-bit H.264, an unsupported
// profile) or misbehave on a poorly supported GPU/driver. Live pipelines with a
// fixed decoder (AirPlay, AirShow, Miracast) detect that and swap the decoder and
// the GPU video tail for avdec_h264 and the CPU tail, then restart the stream:
//  - an ERROR on the bus before the first frame, or from the decoder, its parser
//    or the tail (the not-negotiated error of a refused stream is reported by an
//    element far upstream, so "before the first frame" matters);
//  - no decoded frame after 30 access units / 3 s (silent failure).
// Per session: the next session tries the GPU again.
void runSoftwareFallback(HwFallback& hw) {
    GstElement* pipeline = hw.pipeline;
    auto get = [&](const std::string& n) {
        return gst_bin_get_by_name(GST_BIN(pipeline), n.c_str());
    };
    GstState cur = GST_STATE_NULL, pending = GST_STATE_VOID_PENDING;
    gst_element_get_state(pipeline, &cur, &pending, 0);
    const GstState target = pending != GST_STATE_VOID_PENDING ? pending : cur;

    if (hw.wholePipeline) {
        gst_element_set_state(pipeline, GST_STATE_READY);
        gst_element_get_state(pipeline, nullptr, nullptr, 5 * GST_SECOND);
    } else {
        for (const auto& n : hw.cycle)
            if (GstElement* e = get(n)) {
                gst_element_set_state(e, GST_STATE_NULL);
                gst_object_unref(e);
            }
    }
    if (hw.cancel) return;

    for (const char* old : {hw.decoder, hw.tail}) {
        if (GstElement* e = get(old)) {
            gst_element_set_state(e, GST_STATE_NULL);
            gst_bin_remove(GST_BIN(pipeline), e);   // drops the bin's reference
            gst_object_unref(e);
        }
    }
    GstElement* dec  = gst_element_factory_make("avdec_h264", hw.decoder);
    GstElement* tail = makeVideoTail(hw.tail, /*gpu=*/false, /*autoRotate=*/false, hw.yuv);
    GstElement* parse = get(hw.parse);
    GstElement* dq    = get(hw.decodeQueue);
    GstElement* sink  = get(hw.sink);
    bool ok = dec && tail && parse && dq && sink;
    if (ok) {
        gst_bin_add_many(GST_BIN(pipeline), dec, tail, nullptr);
        ok = gst_element_link_many(parse, dec, dq, tail, sink, nullptr);
    }
    if (parse) gst_object_unref(parse);
    if (dq)    gst_object_unref(dq);
    if (sink)  gst_object_unref(sink);
    if (!ok) {
        g_warning("MediaPipeline: %s — could not set up software decoding", hw.label);
        return;
    }
    if (hw.cancel) return;

    if (hw.wholePipeline) {
        gst_element_set_state(pipeline, target);
    } else {
        gst_element_sync_state_with_parent(dec);
        gst_element_sync_state_with_parent(tail);
        for (auto it = hw.cycle.rbegin(); it != hw.cycle.rend(); ++it)   // downstream first
            if (GstElement* e = get(*it)) {
                gst_element_sync_state_with_parent(e);
                gst_object_unref(e);
            }
    }
    g_message("MediaPipeline: %s — software decoding active", hw.label);
}

void triggerSoftwareFallback(HwFallback& hw) {
    if (hw.started.exchange(true)) return;
    g_warning("MediaPipeline: hardware decoding failed, falling back to software decoding (%s)",
              hw.label);
    std::lock_guard<std::mutex> lock(hw.mutex);
    if (hw.cancel) return;
    hw.thread = std::thread([&hw] { runSoftwareFallback(hw); });
}

// Before the pipeline is torn down: let a running swap finish and forbid new ones.
void shutdownHwFallback(HwFallback& hw) {
    hw.started = true;
    hw.cancel = true;
    std::lock_guard<std::mutex> lock(hw.mutex);
    if (hw.thread.joinable()) hw.thread.join();
}

// Rewind to a fresh session on a new pipeline.
void resetHwFallback(HwFallback& hw, GstElement* pipeline, bool gpu) {
    shutdownHwFallback(hw);
    hw.pipeline = pipeline;
    hw.frames = 0;
    hw.inputs = 0;
    hw.firstInputUs = 0;
    hw.gpu = gpu;
    hw.cancel = false;
    hw.started = false;
}

// True if a bus ERROR means the hardware decoder failed.
bool isHardwareDecodeError(HwFallback& hw, GstMessage* msg) {
    if (!hw.gpu || hw.started || !hw.pipeline) return false;
    if (hw.frames == 0) return true;
    GstObject* src = GST_MESSAGE_SRC(msg);
    for (const char* name : {hw.decoder, hw.parse, hw.tail}) {
        GstElement* e = gst_bin_get_by_name(GST_BIN(hw.pipeline), name);
        const bool hit = e && src && (src == GST_OBJECT(e) || gst_object_has_as_ancestor(src, GST_OBJECT(e)));
        if (e) gst_object_unref(e);
        if (hit) return true;
    }
    return false;
}

// Probes: count frames reaching the sink, and watch for a decoder that takes data
// and never gives a frame back.
void watchHardwareDecode(HwFallback& hw) {
    GstElement* sink  = gst_bin_get_by_name(GST_BIN(hw.pipeline), hw.sink);
    GstElement* parse = gst_bin_get_by_name(GST_BIN(hw.pipeline), hw.parse);
    if (sink) {
        if (GstPad* pad = gst_element_get_static_pad(sink, "sink")) {
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad*, GstPadProbeInfo*, gpointer d) -> GstPadProbeReturn {
                    ++static_cast<HwFallback*>(d)->frames;
                    return GST_PAD_PROBE_OK;
                }, &hw, nullptr);
            gst_object_unref(pad);
        }
        gst_object_unref(sink);
    }
    if (parse) {
        if (GstPad* pad = gst_element_get_static_pad(parse, "src")) {
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad*, GstPadProbeInfo*, gpointer d) -> GstPadProbeReturn {
                    auto* h = static_cast<HwFallback*>(d);
                    if (!h->gpu || h->started) return GST_PAD_PROBE_OK;
                    const int64_t now = g_get_monotonic_time();
                    int64_t zero = 0;
                    h->firstInputUs.compare_exchange_strong(zero, now);
                    if (++h->inputs >= 30 && h->frames == 0 &&
                        now - h->firstInputUs.load() >= 3 * G_USEC_PER_SEC)
                        triggerSoftwareFallback(*h);
                    return GST_PAD_PROBE_OK;
                }, &hw, nullptr);
            gst_object_unref(pad);
        }
        gst_object_unref(parse);
    }
}

} // namespace

// ── MediaPipeline ────────────────────────────────────────────────────────────

MediaPipeline::MediaPipeline() = default;

void MediaPipeline::setMaxVideoHeight(int height) { g_maxVideoHeight = std::max(0, height); }
void MediaPipeline::setHardwareAcceleration(bool enabled) { g_hardwareAcceleration = enabled; }

MediaPipeline::~MediaPipeline() {
    stop();
}

bool MediaPipeline::init(void* /*qmlVideoItem*/) {
    // D-05: Phase 1 uses videotestsrc + audiotestsrc to validate the pipeline.
    // D-06: Single shared pipeline — all future protocols converge on one pipeline.
    // Pipeline string concept:
    //   videotestsrc ! videoconvert ! appsink (→ VideoFrameCallback)
    //   audiotestsrc ! audioconvert ! autoaudiosink

    GstElement* pipeline     = gst_pipeline_new("airshow-pipeline");
    GstElement* videoSrc     = gst_element_factory_make("videotestsrc",  "videosrc");
    GstElement* videoConvert = gst_element_factory_make("videoconvert",  "videoconvert");
    GstElement* videoSink    = createVideoSink("videosink", /*realtime=*/false);
    GstElement* audioSrc     = gst_element_factory_make("audiotestsrc",  "audiosrc");
    GstElement* audioConvert = gst_element_factory_make("audioconvert",  "audioconvert");
    GstElement* audioSink    = makeAudioSink("audiosink");

    if (!pipeline || !videoSrc || !videoConvert || !videoSink ||
        !audioSrc || !audioConvert || !audioSink) {
        g_warning("MediaPipeline::init — failed to create one or more GStreamer elements");
        if (pipeline)     gst_object_unref(pipeline);
        if (videoSrc)     gst_object_unref(videoSrc);
        if (videoConvert) gst_object_unref(videoConvert);
        if (videoSink)    gst_object_unref(videoSink);
        if (audioSrc)     gst_object_unref(audioSrc);
        if (audioConvert) gst_object_unref(audioConvert);
        if (audioSink)    gst_object_unref(audioSink);
        return false;
    }

    gst_bin_add_many(GST_BIN(pipeline),
        videoSrc, videoConvert, videoSink,
        audioSrc, audioConvert, audioSink,
        nullptr);

    if (!gst_element_link_many(videoSrc, videoConvert, videoSink, nullptr)) {
        g_warning("MediaPipeline::init — failed to link video branch");
        gst_object_unref(pipeline);
        return false;
    }
    if (!gst_element_link_many(audioSrc, audioConvert, audioSink, nullptr)) {
        g_warning("MediaPipeline::init — failed to link audio branch");
        gst_object_unref(pipeline);
        return false;
    }

    m_pipeline  = pipeline;
    m_audioSink = audioSink;

    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::init — GST_STATE_CHANGE_FAILURE (PLAYING)");
        gst_object_unref(m_pipeline);
        m_pipeline  = nullptr;
        m_audioSink = nullptr;
        return false;
    }

    m_needsPlay = false;
    return true;
}

void MediaPipeline::play() {
    // Main appsrc/test pipeline
    if (m_pipeline) {
        GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
        if (ret == GST_STATE_CHANGE_FAILURE) {
            g_warning("MediaPipeline::play — GST_STATE_CHANGE_FAILURE on m_pipeline");
        }
        m_needsPlay = false;
    }
}

bool MediaPipeline::initDecoderPipeline() {
    // Per RESEARCH.md Pitfall 5: videotestsrc produces uncompressed video.
    // decodebin passes it through without adding a decoder element — the
    // element-added callback never fires for raw video.
    // Solution: videotestsrc ! x264enc ! decodebin ! videoconvert ! fakesink
    // This encodes to H.264 first, then decodes via decodebin, which WILL
    // trigger the decoder rank-based selection and fire element-added.
    //
    // x264enc lives in gstreamer1.0-plugins-ugly (Ubuntu) or plugins-bad.
    // If unavailable, log an error and apply software fallback directly (D-12).

    GstElement* pipeline     = gst_pipeline_new("decoder-detection-pipeline");
    GstElement* videoSrc     = gst_element_factory_make("videotestsrc",  "dec-videosrc");
    GstElement* encoder      = gst_element_factory_make("x264enc",       "dec-encoder");
    GstElement* decodebin    = gst_element_factory_make("decodebin",     "dec-decodebin");
    GstElement* videoConvert = gst_element_factory_make("videoconvert",  "dec-videoconvert");
    GstElement* fakeSink     = gst_element_factory_make("fakesink",      "dec-fakesink");

    if (!pipeline || !videoSrc || !decodebin || !videoConvert || !fakeSink) {
        g_warning("initDecoderPipeline — failed to create core elements");
        if (pipeline)     gst_object_unref(pipeline);
        if (videoSrc)     gst_object_unref(videoSrc);
        if (decodebin)    gst_object_unref(decodebin);
        if (videoConvert) gst_object_unref(videoConvert);
        if (fakeSink)     gst_object_unref(fakeSink);
        if (encoder)      gst_object_unref(encoder);
        return false;
    }

    if (!encoder) {
        // D-12: x264enc not installed — apply software fallback directly.
        g_warning("initDecoderPipeline — x264enc not available (install gstreamer1.0-plugins-ugly). "
                  "Decoder detection will report software fallback.");

        DecoderInfo fallback{"avdec_h264", DecoderType::Software};
        {
            std::lock_guard<std::mutex> lock(m_decoderMutex);
            m_activeDecoder = fallback;
        }
        g_warning("Software H.264 decoder selected: avdec_h264 (hardware unavailable)");
        if (m_decoderCallback) m_decoderCallback(fallback);

        gst_object_unref(pipeline);
        if (videoSrc)     gst_object_unref(videoSrc);
        if (decodebin)    gst_object_unref(decodebin);
        if (videoConvert) gst_object_unref(videoConvert);
        if (fakeSink)     gst_object_unref(fakeSink);
        return true;  // D-12: Not a failure — software fallback is valid
    }

    // Connect the element-added signal BEFORE setting state.
    // MediaPipeline::onElementAdded is a static member — cast to GCallback is valid
    // and it receives `this` as the gpointer userdata, giving access to all private members.
    g_signal_connect(decodebin, "element-added",
                     G_CALLBACK(MediaPipeline::onElementAdded), this);

    gst_bin_add_many(GST_BIN(pipeline),
        videoSrc, encoder, decodebin, videoConvert, fakeSink, nullptr);

    // Link videotestsrc ! x264enc ! decodebin (decodebin pads are dynamic —
    // link up to decodebin; videoConvert and fakeSink are linked via pad-added signal)
    if (!gst_element_link_many(videoSrc, encoder, decodebin, nullptr)) {
        g_warning("initDecoderPipeline — failed to link src!encoder!decodebin");
        gst_object_unref(pipeline);
        return false;
    }

    // Handle dynamic src pad from decodebin.
    // g_signal_connect is a macro that takes exactly 4 arguments; the callback
    // must be a plain function pointer, not an inline lambda (the commas in the
    // lambda body confuse the preprocessor).  Use a named static helper instead.
    struct PadAddedHelper {
        static void callback(GstElement* /*decodebin*/, GstPad* pad, gpointer data) {
            auto* payload = static_cast<std::pair<GstElement*, GstElement*>*>(data);
            GstElement* convert  = payload->first;
            GstElement* fakesink = payload->second;

            GstPad* sinkPad = gst_element_get_static_pad(convert, "sink");
            if (!sinkPad || GST_PAD_IS_LINKED(sinkPad)) {
                if (sinkPad) gst_object_unref(sinkPad);
                return;
            }
            if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                g_warning("initDecoderPipeline — pad-added link failed");
            }
            gst_object_unref(sinkPad);
            gst_element_link(convert, fakesink);
        }
    };
    auto* padData = new std::pair<GstElement*, GstElement*>(videoConvert, fakeSink);
    g_signal_connect(decodebin, "pad-added", G_CALLBACK(PadAddedHelper::callback), padData);

    m_decoderPipeline = pipeline;

    GstStateChangeReturn ret = gst_element_set_state(m_decoderPipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("initDecoderPipeline — GST_STATE_CHANGE_FAILURE");
        gst_element_set_state(m_decoderPipeline, GST_STATE_NULL);
        gst_object_unref(m_decoderPipeline);
        m_decoderPipeline = nullptr;
        return false;
    }

    return true;
}

void MediaPipeline::setMuted(bool muted) {
    // D-08: Mute by setting volume to 0.0, not by disconnecting the audio branch.
    // This preserves A/V sync — critical per PITFALLS.md.
    m_muted = muted;
    if (m_audioSink) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(m_audioSink), "volume"))
            g_object_set(m_audioSink, "volume", muted ? 0.0 : 1.0, nullptr);
    }
    // Phase 5: Also mute the URI pipeline volume element if active
    if (m_uriVolume) {
        g_object_set(m_uriVolume, "volume", muted ? 0.0 : 1.0, nullptr);
        m_volume = muted ? 0.0 : 1.0;
    }
}

bool MediaPipeline::isMuted() const {
    return m_muted;
}

std::optional<DecoderInfo> MediaPipeline::activeDecoder() const {
    std::lock_guard<std::mutex> lock(m_decoderMutex);
    return m_activeDecoder;
}

void MediaPipeline::setDecoderSelectedCallback(DecoderSelectedCallback cb) {
    m_decoderCallback = std::move(cb);
}

void MediaPipeline::stop() {
    if (m_pipeline) {
        unpublishAppsrcs();   // before anything is torn down
        shutdownHwFallback(m_appsrcHw);
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        if (GstBus* bus = gst_element_get_bus(m_pipeline)) {
            gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
            gst_object_unref(bus);
        }
        gst_object_unref(m_pipeline);
        m_pipeline    = nullptr;
        m_audioSink   = nullptr;
    }
    if (m_decoderPipeline) {
        gst_element_set_state(m_decoderPipeline, GST_STATE_NULL);
        gst_object_unref(m_decoderPipeline);
        m_decoderPipeline = nullptr;
    }
    // Phase 5: clean up URI pipeline
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
        gst_object_unref(m_uriPipeline);
        m_uriPipeline  = nullptr;
        m_uriDecodebin = nullptr;
        m_uriVolume    = nullptr;
        m_volume       = 1.0;
    }
    stopCast();
    // Phase 8: clean up Miracast pipeline (and its bus watch)
    stopMiracast();
    stopStream();
}

void MediaPipeline::setVideoFrameCallback(VideoFrameCallback cb)
{
    std::lock_guard<std::mutex> lock(m_videoCallbackMutex);
    m_videoFrameCallback = std::move(cb);
}

void MediaPipeline::setYuvFrameCallback(YuvFrameCallback cb)
{
    std::lock_guard<std::mutex> lock(m_videoCallbackMutex);
    m_yuvFrameCallback = std::move(cb);
}

MediaPipeline::YuvFrameCallback MediaPipeline::yuvFrameCallback() const
{
    std::lock_guard<std::mutex> lock(m_videoCallbackMutex);
    return m_yuvFrameCallback;
}

MediaPipeline::VideoFrameCallback MediaPipeline::videoFrameCallback() const
{
    std::lock_guard<std::mutex> lock(m_videoCallbackMutex);
    return m_videoFrameCallback;
}

// The sink's orientation tag, as clockwise degrees (see createVideoSink's autoRotate).
static constexpr const char* kSinkRotationKey = "airshow-rotation";

// Static appsink new-sample callback — runs on GStreamer's streaming thread.
// Pulls the sample, maps the video frame, converts to QImage (RGBA), and
// invokes the registered VideoFrameCallback so the Qt item can render it.
GstFlowReturn MediaPipeline::onNewVideoSample(GstAppSink* sink, gpointer userData)
{
    auto* self = static_cast<MediaPipeline*>(userData);
    GstSample* sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_ERROR;
    const VideoFrameCallback frameCallback = self->videoFrameCallback();
    if (!frameCallback) {   // window not up yet: nothing to show the frame on
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    GstBuffer* buf  = gst_sample_get_buffer(sample);
    GstCaps*   caps = gst_sample_get_caps(sample);

    GstVideoInfo info;
    if (caps && gst_video_info_from_caps(&info, caps)) {
        GstVideoFrame vframe;
        if (gst_video_frame_map(&vframe, &info, buf, GST_MAP_READ)) {
            const int w = GST_VIDEO_FRAME_WIDTH(&vframe);
            const int h = GST_VIDEO_FRAME_HEIGHT(&vframe);

            if (GST_VIDEO_FRAME_FORMAT(&vframe) == GST_VIDEO_FORMAT_I420) {
                // Planar YUV: copy the three planes (3 bytes per 2 pixels, against 4 for
                // RGBA) and let the GPU convert. Copy, because the decoder's buffers
                // are a small fixed pool that must go straight back.
                const YuvFrameCallback yuvCallback = self->yuvFrameCallback();
                if (yuvCallback) {
                    auto yuv = std::make_shared<YuvFrame>();
                    yuv->width  = w;
                    yuv->height = h;
                    if (auto* rot = static_cast<std::atomic<int>*>(
                            g_object_get_data(G_OBJECT(sink), kSinkRotationKey)))
                        yuv->rotation = rot->load();
                    QImage* planes[3] = {&yuv->y, &yuv->u, &yuv->v};
                    for (int p = 0; p < 3; ++p) {
                        const int pw = GST_VIDEO_FRAME_COMP_WIDTH(&vframe, p);
                        const int ph = GST_VIDEO_FRAME_COMP_HEIGHT(&vframe, p);
                        *planes[p] = YuvFrame::allocPlane(pw, ph);
                        YuvFrame::copyPlane(*planes[p],
                            static_cast<const uchar*>(GST_VIDEO_FRAME_COMP_DATA(&vframe, p)),
                            GST_VIDEO_FRAME_COMP_STRIDE(&vframe, p), pw, ph);
                    }
                    const GstVideoColorimetry& cm = GST_VIDEO_INFO_COLORIMETRY(&info);
                    yuv->fullRange = cm.range == GST_VIDEO_COLOR_RANGE_0_255;
                    yuv->bt709 = cm.matrix == GST_VIDEO_COLOR_MATRIX_BT709 ||
                                 cm.matrix == GST_VIDEO_COLOR_MATRIX_BT2020 ||
                                 (cm.matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN && h >= 720);
                    gst_video_frame_unmap(&vframe);
                    yuvCallback(std::move(yuv));
                } else {
                    gst_video_frame_unmap(&vframe);
                    gst_sample_unref(sample);
                    return GST_FLOW_OK;
                }
            } else {
                const int    stride = GST_VIDEO_FRAME_PLANE_STRIDE(&vframe, 0);
                const uchar* data   = static_cast<const uchar*>(
                                        GST_VIDEO_FRAME_PLANE_DATA(&vframe, 0));

                // RGBA in GStreamer memory maps directly to QImage::Format_RGBA8888.
                QImage frame(data, w, h, stride, QImage::Format_RGBA8888);
                QImage copy = frame.copy();  // Deep copy before unmapping GstBuffer.

                gst_video_frame_unmap(&vframe);
                frameCallback(std::move(copy));
            }

            // Diagnostics: frame size and the rate frames actually reach the screen.
            static std::atomic<int>     shown{0};
            static std::atomic<gint64>  since{0};
            const gint64 now = g_get_monotonic_time();
            gint64 start = since.load();
            if (start == 0 || now - start > 10 * G_USEC_PER_SEC) {   // idle gap: restart
                since = now; shown = 1;
            } else {
                ++shown;
                if (now - start >= 5 * G_USEC_PER_SEC) {
                    g_message("Video: %dx%d %s, %.1f fps shown", w, h,
                              gst_video_format_to_string(GST_VIDEO_INFO_FORMAT(&info)),
                              shown * double(G_USEC_PER_SEC) / double(now - start));
                    since = now; shown = 0;
                }
            }
        }
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

static GstPadProbeReturn sinkOrientationProbe(GstPad*, GstPadProbeInfo* info, gpointer data) {
    GstEvent* ev = GST_PAD_PROBE_INFO_EVENT(info);
    if (GST_EVENT_TYPE(ev) != GST_EVENT_TAG) return GST_PAD_PROBE_OK;
    GstTagList* tags = nullptr;
    gst_event_parse_tag(ev, &tags);
    gchar* orient = nullptr;
    if (tags && gst_tag_list_get_string(tags, GST_TAG_IMAGE_ORIENTATION, &orient)) {
        int deg = 0;
        if (strstr(orient, "rotate-90")) deg = 90;
        else if (strstr(orient, "rotate-180")) deg = 180;
        else if (strstr(orient, "rotate-270")) deg = 270;
        static_cast<std::atomic<int>*>(data)->store(deg);
        g_free(orient);
    }
    return GST_PAD_PROBE_OK;
}

GstElement* MediaPipeline::createVideoSink(const char* name, bool realtime, bool acceptYuv,
                                           bool autoRotate)
{
    bool haveOutput;
    {
        std::lock_guard<std::mutex> lock(m_videoCallbackMutex);
        haveOutput = m_videoFrameCallback != nullptr;
        acceptYuv = acceptYuv && m_yuvFrameCallback;
    }
    if (!haveOutput) {
        // Headless (tests): same timing behaviour as the appsink below
        GstElement* fake = gst_element_factory_make("fakesink", name);
        if (fake && realtime) {
            g_object_set(fake, "sync", FALSE, "async", FALSE, nullptr);
        }
        return fake;
    }

    GstElement* sink = gst_element_factory_make("appsink", name);
    if (!sink) return nullptr;

    // Drop old frames when Qt is slow; RGBA maps directly onto QImage::Format_RGBA8888.
    GstCaps* caps = gst_caps_from_string(acceptYuv
        ? "video/x-raw,format=I420; video/x-raw,format=RGBA"
        : "video/x-raw,format=RGBA");
    g_object_set(sink,
        "max-buffers", 2,
        "drop",        TRUE,
        "caps",        caps,
        nullptr);
    gst_caps_unref(caps);

    // async=FALSE is CRITICAL for live pipelines: without it, appsink returns
    // GST_STATE_CHANGE_ASYNC from PAUSED, blocking the pipeline in PAUSED forever
    // because a live branch can't complete preroll (e.g. audio decodebin with no caps yet).
    if (realtime) {
        g_object_set(sink, "sync", FALSE, "async", FALSE, nullptr);
    }

    // gst_app_sink_set_callbacks (not g_signal_connect) so the GstAppSink* signature
    // is enforced and the return value is handled.
    static GstAppSinkCallbacks appsinkCbs = {
        nullptr,                               // eos
        nullptr,                               // new_preroll
        MediaPipeline::onNewVideoSample,       // new_sample
        nullptr,                               // new_event (padding)
    };
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &appsinkCbs, this, nullptr);
    if (acceptYuv && autoRotate) {
        auto* rotation = new std::atomic<int>(0);
        g_object_set_data_full(G_OBJECT(sink), kSinkRotationKey, rotation,
                               [](gpointer d) { delete static_cast<std::atomic<int>*>(d); });
        GstPad* pad = gst_element_get_static_pad(sink, "sink");
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, sinkOrientationProbe,
                          rotation, nullptr);
        gst_object_unref(pad);
    }
    return sink;
}

// Drop buffered video and audio without replacing the shared appsrc objects.
void MediaPipeline::resetAppsrc() {
    if (!m_pipeline || !m_videoAppsrc) return;
    gst_element_set_state(m_pipeline, GST_STATE_READY);
    if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        g_warning("MediaPipeline: could not restart appsrc after disconnect");
}

bool MediaPipeline::initAppsrcPipeline(void* qmlVideoItem) {
    // Phase 4 appsrc-based pipeline for receiving live AirPlay A/V frames (D-03).
    //
    // Video branch:
    //   appsrc ! queue ! h264parse ! [vaapih264dec|avdec_h264] ! queue ! videoconvert
    //          ! video/x-raw,format=RGBA ! appsink
    //
    // Audio branch:
    //   appsrc ! queue ! decodebin ! audioconvert ! audioresample ! autoaudiosink
    //
    // Using appsink (not qml6glsink) avoids all GStreamer GL context sharing complexity
    // and the GL buffer pool deadlock that caused qml6glsink to stall after frame #1.
    // Decoded frames are delivered as RGBA QImages via m_videoFrameCallback, which
    // VideoFrameSink uses to render on Qt's scene graph thread — no shared GL state.
    //
    // queue elements are CRITICAL: without them, gst_app_src_push_buffer() blocks on the
    // UxPlay RAOP thread until the downstream sink releases the buffer, which requires the
    // Qt main thread. This cross-thread wait stalls after the first frame. Queues decouple
    // the producer (RAOP thread) from the consumer (decoder/renderer threads).

    // Already built (the AirShow handshake can run before the window's own call):
    // keep the running pipeline. Building a second would leak the first and race
    // its hardware-fallback thread on m_appsrcHw.
    if (m_pipeline) {
        std::lock_guard<std::mutex> lock(m_appsrcMutex);
        if (m_videoAppsrc) return true;
    }

    GstElement* pipeline      = gst_pipeline_new("airshow-pipeline");
    GstElement* videoAppsrc   = gst_element_factory_make("appsrc",        "video_appsrc");
    GstElement* videoQueue    = gst_element_factory_make("queue",          "video_queue");
    GstElement* h264parse     = gst_element_factory_make("h264parse",      "h264parse");
    GstElement* decodeQueue   = gst_element_factory_make("queue",          "decode_queue");
    GstElement* videoConvert  = gst_element_factory_make("videoconvert",   "videoconvert");
    GstElement* audioAppsrc   = gst_element_factory_make("appsrc",         "audio_appsrc");
    GstElement* audioQueue    = gst_element_factory_make("queue",           "audio_queue");
    GstElement* audioDecode   = gst_element_factory_make("decodebin",      "audiodecode");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert",   "audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample",  "audioresample");
    GstElement* audioSink     = makeAudioSink("audiosink");

    // Configure queues for live screen mirroring — leaky=2 drops oldest when full so
    // we always display the latest frame rather than blocking the entire pipeline.
    // max-size-bytes=0 and max-size-time=0 disable byte/time limits; only buffer count limits.
    // videoQueue (encoded): hold a few encoded frames; drop oldest if decoder falls behind.
    // decodeQueue (decoded): decoded 1080p frames are ~3MB each — without leaky the queue
    //   fills after ~5 frames and permanently blocks avdec_h264. leaky=2 + max-buffers=2
    //   keeps only the 2 most recent decoded frames and drops older ones.
    if (videoQueue) {
        g_object_set(videoQueue,
            "max-size-buffers", 4,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest
            nullptr);
    }
    if (decodeQueue) {
        g_object_set(decodeQueue,
            "max-size-buffers", 2,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest
            nullptr);
    }

    // Video decoder: hardware (VA-API) first, avdec_h264 fallback (D-12)
    bool gpuDecode = false, v4l2Decode = false;
    GstElement* videoDecode = makeH264Decoder("vaapih264dec", "videodecode",
                                              "MediaPipeline::initAppsrcPipeline", &gpuDecode,
                                              /*allowV4l2=*/true, &v4l2Decode);

    GstElement* videoSink = createVideoSink("videosink", /*realtime=*/true, /*acceptYuv=*/true);
    const bool yuvTail = sinkTakesI420(videoSink);
    if (videoConvert) {
        gst_object_unref(videoConvert);
        videoConvert = makeVideoTail("videotail", gpuDecode, /*autoRotate=*/false, yuvTail);
    }

    // Verify all mandatory elements were created
    if (!pipeline || !videoAppsrc || !videoQueue || !h264parse || !decodeQueue ||
        !videoDecode || !videoConvert || !videoSink ||
        !audioAppsrc || !audioQueue || !audioDecode ||
        !audioConvert || !audioResample || !audioSink) {
        g_warning("MediaPipeline::initAppsrcPipeline — failed to create one or more GStreamer elements");
        if (pipeline)      gst_object_unref(pipeline);
        if (videoAppsrc)   gst_object_unref(videoAppsrc);
        if (videoQueue)    gst_object_unref(videoQueue);
        if (h264parse)     gst_object_unref(h264parse);
        if (decodeQueue)   gst_object_unref(decodeQueue);
        if (videoDecode)   gst_object_unref(videoDecode);
        if (videoConvert)  gst_object_unref(videoConvert);
        if (videoSink)     gst_object_unref(videoSink);
        if (audioAppsrc)   gst_object_unref(audioAppsrc);
        if (audioQueue)    gst_object_unref(audioQueue);
        if (audioDecode)   gst_object_unref(audioDecode);
        if (audioConvert)  gst_object_unref(audioConvert);
        if (audioResample) gst_object_unref(audioResample);
        if (audioSink)     gst_object_unref(audioSink);
        return false;
    }

    // Configure video appsrc for live screen mirroring:
    //   do-timestamp=TRUE — appsrc stamps each buffer with the pipeline running_time.
    //   is-live=TRUE      — never blocks; drops if downstream is slow.
    //   format=TIME       — PTS/DTS in nanoseconds.
    g_object_set(videoAppsrc,
        "stream-type",   0,
        "format",        GST_FORMAT_TIME,
        "is-live",       TRUE,
        "do-timestamp",  TRUE,
        nullptr);
    // UxPlay delivers one complete H.264 access unit per video_process callback.
    GstCaps* videoCaps = gst_caps_from_string(
        "video/x-h264,stream-format=byte-stream,alignment=au");
    g_object_set(videoAppsrc, "caps", videoCaps, nullptr);
    gst_caps_unref(videoCaps);

    // Configure audio appsrc: same live settings, caps set later via setAudioCaps()
    g_object_set(audioAppsrc,
        "stream-type",  0,
        "format",       GST_FORMAT_TIME,
        "is-live",      TRUE,
        "do-timestamp", TRUE,
        nullptr);

    // Add all elements to the pipeline
    gst_bin_add_many(GST_BIN(pipeline),
        videoAppsrc, videoQueue, h264parse, videoDecode, decodeQueue,
        videoConvert, videoSink,
        audioAppsrc, audioQueue, audioDecode, audioConvert, audioResample, audioSink,
        nullptr);

    // Video branch: appsrc ! videoQueue ! h264parse ! decoder ! decodeQueue ! videoconvert ! appsink
    if (!gst_element_link_many(videoAppsrc, videoQueue, h264parse, videoDecode,
                               decodeQueue, videoConvert, videoSink, nullptr)) {
        g_warning("MediaPipeline::initAppsrcPipeline — failed to link video branch");
        gst_object_unref(pipeline);
        return false;
    }

    // Audio branch: appsrc ! queue ! decodebin (dynamic pads) -> audioconvert ! audioresample ! autoaudiosink
    // Link up to decodebin; the rest is connected via pad-added signal
    if (!gst_element_link_many(audioAppsrc, audioQueue, audioDecode, nullptr)) {
        g_warning("MediaPipeline::initAppsrcPipeline — failed to link audio appsrc to decodebin");
        gst_object_unref(pipeline);
        return false;
    }

    // Connect decodebin pad-added signal to complete the audio chain dynamically
    struct AudioPadHelper {
        static void callback(GstElement* /*decodebin*/, GstPad* pad, gpointer data) {
            auto* payload = static_cast<std::tuple<GstElement*, GstElement*, GstElement*>*>(data);
            GstElement* convert  = std::get<0>(*payload);
            GstElement* resample = std::get<1>(*payload);
            GstElement* sink     = std::get<2>(*payload);

            // Only connect audio pads
            GstCaps* padCaps = gst_pad_get_current_caps(pad);
            if (!padCaps) padCaps = gst_pad_query_caps(pad, nullptr);
            if (padCaps) {
                const GstStructure* s = gst_caps_get_structure(padCaps, 0);
                const gchar* mediaType = gst_structure_get_name(s);
                if (!g_str_has_prefix(mediaType, "audio/")) {
                    gst_caps_unref(padCaps);
                    return;
                }
                gst_caps_unref(padCaps);
            }

            GstPad* sinkPad = gst_element_get_static_pad(convert, "sink");
            if (!sinkPad || GST_PAD_IS_LINKED(sinkPad)) {
                if (sinkPad) gst_object_unref(sinkPad);
                return;
            }
            if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                g_warning("MediaPipeline::initAppsrcPipeline — audio pad-added link failed");
            }
            gst_object_unref(sinkPad);
            gst_element_link_many(convert, resample, sink, nullptr);
        }
    };

    auto* audioPadData = new std::tuple<GstElement*, GstElement*, GstElement*>(
        audioConvert, audioResample, audioSink);
    g_signal_connect(audioDecode, "pad-added",
                     G_CALLBACK(AudioPadHelper::callback), audioPadData);


    // async=FALSE on audio sink child: autoaudiosink wraps pulsesink/alsasink which
    // returns ASYNC for PAUSED (opening audio device). Without this the pipeline
    // gets stuck in PAUSED forever when audio decodebin has no caps yet.
    // autoaudiosink itself has no "async" property — must set it on the child sink
    // via "element-added" signal, which fires when the real sink is created.
    if (GST_IS_BIN(audioSink)) g_signal_connect(audioSink, "element-added",
        G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
            g_object_set(child, "async", FALSE, "sync", FALSE, nullptr);
        }), nullptr);

    // decodebin async-handling=FALSE: prevents decodebin from propagating ASYNC
    // from its children, so the pipeline doesn't wait for format detection
    // before completing state transitions.
    g_object_set(audioDecode, "async-handling", FALSE, nullptr);

    m_pipeline    = pipeline;
    m_audioSink   = audioSink;

    // A software decoder swapped in after a hardware failure needs the stream's
    // SPS/PPS, which the sender only sends once: have h264parse repeat them at
    // every keyframe.
    g_object_set(h264parse, "config-interval", -1, nullptr);
    m_appsrcHw.label = "AirPlay/AirShow video";
    m_appsrcHw.parse = "h264parse";
    m_appsrcHw.decoder = "videodecode";
    m_appsrcHw.decodeQueue = "decode_queue";
    m_appsrcHw.tail = "videotail";
    m_appsrcHw.sink = "videosink";
    m_appsrcHw.cycle = {"video_appsrc", "video_queue"};
    m_appsrcHw.wholePipeline = false;
    m_appsrcHw.yuv = yuvTail;
    resetHwFallback(m_appsrcHw, m_pipeline, gpuDecode || v4l2Decode);
    watchHardwareDecode(m_appsrcHw);
    // Sync handler (runs on streaming threads; no main loop needed): log errors and
    // start the software fallback when the hardware decoder fails. Removed in stop().
    if (GstBus* bus = gst_element_get_bus(m_pipeline)) {
        gst_bus_set_sync_handler(bus, [](GstBus*, GstMessage* msg, gpointer hw) -> GstBusSyncReply {
            if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                GError* err = nullptr;
                gchar*  dbg = nullptr;
                gst_message_parse_error(msg, &err, &dbg);
                g_warning("Video pipeline error from %s: %s (%s)", GST_OBJECT_NAME(msg->src),
                          err->message, dbg ? dbg : "");
                if (err) g_error_free(err);
                g_free(dbg);
                auto* h = static_cast<HwFallback*>(hw);
                if (isHardwareDecodeError(*h, msg)) triggerSoftwareFallback(*h);
            }
            return GST_BUS_DROP;
        }, &m_appsrcHw, nullptr);
        gst_object_unref(bus);
    }

    // Start in PLAYING immediately — do-timestamp=TRUE on appsrc means the pipeline
    // clock is the timing source, so we need it running before the first buffer arrives.
    // (Previously held in PAUSED waiting for first frame; that approach broke because
    //  the clock wasn't running when we tried to timestamp frames.)
    GstStateChangeReturn ret = gst_element_set_state(m_pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::initAppsrcPipeline — GST_STATE_CHANGE_FAILURE on PLAYING");
        shutdownHwFallback(m_appsrcHw);
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        if (GstBus* bus = gst_element_get_bus(m_pipeline)) {
            gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
            gst_object_unref(bus);
        }
        gst_object_unref(m_pipeline);
        m_pipeline    = nullptr;
        m_audioSink   = nullptr;
        return false;
    }

    // Only now may other threads push into the appsrcs
    {
        std::lock_guard<std::mutex> lock(m_appsrcMutex);
        m_videoAppsrc = videoAppsrc;
        m_audioAppsrc = audioAppsrc;
    }
    return true;
}

void MediaPipeline::unpublishAppsrcs() {
    std::lock_guard<std::mutex> lock(m_appsrcMutex);
    m_videoAppsrc = nullptr;
    m_audioAppsrc = nullptr;
}

GstElement* MediaPipeline::refVideoAppsrc() const {
    std::lock_guard<std::mutex> lock(m_appsrcMutex);
    return m_videoAppsrc ? GST_ELEMENT(gst_object_ref(m_videoAppsrc)) : nullptr;
}

GstElement* MediaPipeline::refAudioAppsrc() const {
    std::lock_guard<std::mutex> lock(m_appsrcMutex);
    return m_audioAppsrc ? GST_ELEMENT(gst_object_ref(m_audioAppsrc)) : nullptr;
}

// ── Phase 5: URI-based pipeline (uridecodebin) ────────────────────────────────

bool MediaPipeline::initUriPipeline(void* /*qmlVideoItem*/, bool live) {
    // D-04, D-05: URI-based pipeline for DLNA media playback.
    // Pipeline: uridecodebin ! [video: videoconvert ! appsink (or fakesink)]
    //                          [audio: audioconvert ! audioresample ! volume ! autoaudiosink]
    // uridecodebin emits pad-added for each decoded stream — pads are connected
    // dynamically via the same pattern as initAppsrcPipeline.

    // Release any previous URI pipeline first. Senders such as VLC re-send LOAD
    // repeatedly; overwriting m_uriPipeline would leave the old one playing
    // (overlapping streams, doubled decode load).
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
        gst_object_unref(m_uriPipeline);
        m_uriPipeline  = nullptr;
        m_uriDecodebin = nullptr;
        m_uriVolume    = nullptr;
        m_volume       = 1.0;
    }
    m_uriContext.reset();
    ++m_uriGeneration;

    GstElement* pipeline      = gst_pipeline_new("uri-pipeline");
    GstElement* uridecodebin  = gst_element_factory_make("uridecodebin",   "urisrc");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert",   "uri-audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample",  "uri-audioresample");
    GstElement* volume        = gst_element_factory_make("volume",         "uri-volume");
    GstElement* audioSink     = makeAudioSink("uri-audiosink");

    // Decoded video waiting for conversion. Not leaky, even when live: a sender
    // such as VLC streams faster than real time (it only slows when we stop
    // reading), so the decoder runs ahead of the clock; a leaky queue then keeps a
    // sparse set of far-future frames and the synced sink waits for each one
    // (measured: 9 frames in 25 s, vs 586 with a blocking queue). Back-pressure
    // instead paces the sender through TCP.
    GstElement* videoQueue   = gst_element_factory_make("queue",         "uri-videoqueue");
    GstElement* videoConvert = gst_element_factory_make("videoconvert",  "uri-videoconvert");
    GstElement* videoSink    = createVideoSink("uri-videosink", /*realtime=*/live, /*acceptYuv=*/true, /*autoRotate=*/true);
    // Rotation metadata (phone video), RGBA conversion and the size cap are applied
    // by a tail built when the video pad appears (see makeVideoTail / insertVideoTail).
    gst_object_unref(videoConvert);
    videoConvert = nullptr;

    if (live && videoQueue) {
        g_object_set(videoQueue,
            "max-size-buffers", 2,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            nullptr);
    }
    // The no-audio fallback must still run at the stream clock, or an audio-only
    // stream would race through to the end.
    if (audioSink && !GST_IS_BIN(audioSink)) {
        g_object_set(audioSink, "sync", TRUE, nullptr);
    }
    if (live && audioSink && GST_IS_BIN(audioSink)) {
        // Keep audio clock-synced (it paces the stream) but don't let it wait for
        // preroll: a live stream may have no audio, which would otherwise leave
        // the pipeline stuck in PAUSED.
        g_signal_connect(audioSink, "element-added",
            G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(child), "async")) {
                    g_object_set(child, "async", FALSE, nullptr);
                }
            }), nullptr);
    }
    if (live && videoSink && uridecodebin) {
        // Pace video to the stream clock instead of showing frames as they
        // arrive: a bursty sender (VLC) otherwise makes the picture race ahead of
        // the audio. Decode + conversion take longer than a frame (the software
        // decoder alone buffers several frames), so give the pipeline a latency
        // budget; with none, every frame is "late" at the sink. A realtime sender
        // that outruns us is caught up by dropping frames more than 500 ms late
        // (QoS off: upstream skipping is unpredictable); the 1 s decode buffer
        // bounds the rest.
        g_object_set(videoSink, "sync", TRUE, "async", FALSE,
                     "max-lateness", G_GINT64_CONSTANT(500000000), "qos", FALSE, nullptr);
        g_object_set(uridecodebin, "buffer-duration", G_GINT64_CONSTANT(1000000000), nullptr);
        gst_pipeline_set_latency(GST_PIPELINE(pipeline), 300 * GST_MSECOND);
    }

    if (!pipeline || !uridecodebin || !audioConvert || !audioResample || !volume || !audioSink ||
        !videoQueue || !videoSink) {
        g_warning("MediaPipeline::initUriPipeline — failed to create one or more GStreamer elements");
        if (pipeline)      gst_object_unref(pipeline);
        if (uridecodebin)  gst_object_unref(uridecodebin);
        if (audioConvert)  gst_object_unref(audioConvert);
        if (audioResample) gst_object_unref(audioResample);
        if (volume)        gst_object_unref(volume);
        if (audioSink)     gst_object_unref(audioSink);
        if (videoQueue)    gst_object_unref(videoQueue);
        if (videoConvert)  gst_object_unref(videoConvert);
        if (videoSink)     gst_object_unref(videoSink);
        return false;
    }

    // Add all elements to pipeline — uridecodebin is not linked to sinks yet;
    // dynamic pads will be linked via pad-added callback
    gst_bin_add_many(GST_BIN(pipeline),
        uridecodebin, videoQueue, videoSink,
        audioConvert, audioResample, volume, audioSink,
        nullptr);

    // Pre-link the static parts of audio chain: audioconvert ! audioresample ! volume ! autoaudiosink
    // These are linked now; uridecodebin audio pad will link to audioconvert's sink in pad-added
    if (!gst_element_link_many(audioConvert, audioResample, volume, audioSink, nullptr)) {
        g_warning("MediaPipeline::initUriPipeline — failed to pre-link audio chain");
        gst_object_unref(pipeline);
        return false;
    }

    // Connect pad-added signal on uridecodebin to link audio/video pads dynamically.
    // Payload carries the first elements of each branch's pre-linked chain.
    // videoSink/audioSink are owned references: no-more-pads may remove an unused
    // sink from the bin (dropping the bin's reference), and a later callback must
    // not touch freed memory. A sink whose parent is gone has been dropped.
    struct UriPadHelper {
        GstElement* videoIn;      // first element of the video chain
        GstElement* audioConvert;
        GstElement* videoSink;
        GstElement* audioSink;
        DecoderChoice* choice;
        bool yuv;                 // the video sink takes I420 (see makeVideoTail)
        UriPadHelper(GstElement* vi, GstElement* ac, GstElement* vs, GstElement* as, DecoderChoice* c)
            : videoIn(vi), audioConvert(ac), videoSink(vs), audioSink(as), choice(c),
              yuv(sinkTakesI420(vs)) {
            gst_object_ref(videoSink);
            gst_object_ref(audioSink);
        }
        ~UriPadHelper() {
            gst_object_unref(videoSink);
            gst_object_unref(audioSink);
        }
    };
    auto* choice = new DecoderChoice;
    g_object_set_data_full(G_OBJECT(uridecodebin), "airshow-decoder-choice", choice,
                           [](gpointer d) { delete static_cast<DecoderChoice*>(d); });
    auto* padData = new UriPadHelper(videoQueue, audioConvert, videoSink, audioSink, choice);

    struct UriPadAddedCallback {
        static void callback(GstElement* decodebin, GstPad* pad, gpointer data) {
            auto* payload = static_cast<UriPadHelper*>(data);

            // Determine pad type from caps
            GstCaps* padCaps = gst_pad_get_current_caps(pad);
            if (!padCaps) padCaps = gst_pad_query_caps(pad, nullptr);
            if (!padCaps) return;

            const GstStructure* s = gst_caps_get_structure(padCaps, 0);
            const gchar* mediaType = gst_structure_get_name(s);
            gst_caps_unref(padCaps);

            // A sink dropped by an earlier no-more-pads cannot take a later stream
            // (chained Ogg/Icecast): ignore that pad rather than link into a dead branch.
            const auto inPipeline = [](GstElement* sink) {
                GstObject* parent = gst_element_get_parent(sink);
                if (!parent) return false;
                gst_object_unref(parent);
                return true;
            };
            if (g_str_has_prefix(mediaType, "video/")) {
                if (!inPipeline(payload->videoSink)) {
                    g_warning("MediaPipeline::initUriPipeline — video pad after the video sink was dropped; ignoring");
                    return;
                }
                insertVideoTail(decodebin, payload->videoIn, payload->videoSink, "uri-videotail",
                                payload->choice->vaDecoder, /*autoRotate=*/true, payload->yuv);
                GstPad* sinkPad = gst_element_get_static_pad(payload->videoIn, "sink");
                if (sinkPad && !GST_PAD_IS_LINKED(sinkPad)) {
                    if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                        g_warning("MediaPipeline::initUriPipeline — video pad-added link failed");
                    }
                }
                if (sinkPad) gst_object_unref(sinkPad);
            } else if (g_str_has_prefix(mediaType, "audio/")) {
                if (!inPipeline(payload->audioSink)) {
                    g_warning("MediaPipeline::initUriPipeline — audio pad after the audio sink was dropped; ignoring");
                    return;
                }
                GstPad* sinkPad = gst_element_get_static_pad(payload->audioConvert, "sink");
                if (sinkPad && !GST_PAD_IS_LINKED(sinkPad)) {
                    if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                        g_warning("MediaPipeline::initUriPipeline — audio pad-added link failed");
                    }
                }
                if (sinkPad) gst_object_unref(sinkPad);
            }
        }
    };

    g_signal_connect_data(uridecodebin, "pad-added",
                          G_CALLBACK(UriPadAddedCallback::callback), padData,
                          [](gpointer d, GClosure*) { delete static_cast<UriPadHelper*>(d); },
                          GConnectFlags(0));

    // A sink that gets no data never prerolls, which holds the whole pipeline in
    // PAUSED: once the stream's pads are known, drop the sink of whichever kind
    // (audio or video) it doesn't have.
    // The sinks are owned references: the first no-more-pads drops an unused sink
    // from the bin, and chained streams (Ogg, Icecast) emit no-more-pads again —
    // the second pass must find the sink gone, not freed.
    struct UriSinks {
        GstElement* videoIn;
        GstElement* videoSink;
        GstElement* audioIn;
        GstElement* audioSink;
        UriSinks(GstElement* vi, GstElement* vs, GstElement* ai, GstElement* as)
            : videoIn(vi), videoSink(vs), audioIn(ai), audioSink(as) {
            gst_object_ref(videoSink);
            gst_object_ref(audioSink);
        }
        ~UriSinks() {
            gst_object_unref(videoSink);
            gst_object_unref(audioSink);
        }
    };
    g_signal_connect_data(uridecodebin, "no-more-pads",
        G_CALLBACK(+[](GstElement* decodebin, gpointer data) {
            const auto* sinks = static_cast<UriSinks*>(data);
            GstObject* pipe = gst_element_get_parent(decodebin);
            if (!pipe) return;
            const auto dropIfUnused = [pipe](GstElement* in, GstElement* sink) {
                GstObject* parent = gst_element_get_parent(sink);
                const bool inThisPipeline = parent == pipe;
                if (parent) gst_object_unref(parent);
                if (!inThisPipeline) return;   // already dropped
                GstPad* pad = gst_element_get_static_pad(in, "sink");
                const bool used = pad && gst_pad_is_linked(pad);
                if (pad) gst_object_unref(pad);
                if (used) return;
                gst_element_set_locked_state(sink, TRUE);
                gst_element_set_state(sink, GST_STATE_NULL);
                gst_bin_remove(GST_BIN(pipe), sink);
            };
            dropIfUnused(sinks->videoIn, sinks->videoSink);
            dropIfUnused(sinks->audioIn, sinks->audioSink);
            gst_object_unref(pipe);
        }),
        new UriSinks{videoQueue, videoSink, audioConvert, audioSink},
        [](gpointer data, GClosure*) { delete static_cast<UriSinks*>(data); },
        GConnectFlags(0));

    // Watch the bus: log errors/warnings (unreachable URL, missing decoder, ...),
    // report the end of the stream, and apply the start position once the stream
    // has prerolled. Sync handler (see initMiracastPipeline for why not
    // gst_bus_add_watch).
    auto context = std::make_shared<UriContext>();
    context->pipeline = pipeline;
    if (GstBus* bus = gst_element_get_bus(pipeline)) {
        gst_bus_set_sync_handler(bus, &MediaPipeline::onUriBusMessage,
            new std::shared_ptr<UriContext>(context),
            [](gpointer data) { delete static_cast<std::shared_ptr<UriContext>*>(data); });
        gst_object_unref(bus);
    }
    m_uriContext = context;

    // Software decode only on V4L2 platforms — see skipV4l2VideoDecoder.
    if (v4l2DecodeEnabled())
        g_signal_connect(uridecodebin, "autoplug-query", G_CALLBACK(systemMemoryOnly), nullptr);
    g_signal_connect(uridecodebin, "autoplug-select", G_CALLBACK(skipV4l2VideoDecoder), choice);

    m_uriPipeline  = pipeline;
    m_uriDecodebin = uridecodebin;
    m_uriVolume    = volume;
    m_volume       = 1.0;   // a new volume element starts at 1.0

    return true;
}

GstBusSyncReply MediaPipeline::onUriBusMessage(GstBus*, GstMessage* msg, gpointer data) {
    UriContext& ctx = **static_cast<std::shared_ptr<UriContext>*>(data);
    const GstMessageType t = GST_MESSAGE_TYPE(msg);

    if (t == GST_MESSAGE_ERROR || t == GST_MESSAGE_WARNING) {
        GError* err = nullptr;
        gchar*  dbg = nullptr;
        if (t == GST_MESSAGE_ERROR) gst_message_parse_error(msg, &err, &dbg);
        else                        gst_message_parse_warning(msg, &err, &dbg);
        g_warning("URI pipeline %s from %s: %s (%s)",
                  t == GST_MESSAGE_ERROR ? "error" : "warning",
                  GST_OBJECT_NAME(msg->src),
                  redactUrls(err ? err->message : "?").c_str(),
                  redactUrls(dbg ? dbg : "").c_str());   // souphttpsrc quotes the URL
        if (err) g_error_free(err);
        g_free(dbg);
    }

    if ((t == GST_MESSAGE_ERROR || t == GST_MESSAGE_EOS) &&
        !ctx.ended.exchange(true) && ctx.onEnded) {
        ctx.onEnded(t == GST_MESSAGE_ERROR);
    }

    if (t == GST_MESSAGE_ASYNC_DONE && GST_MESSAGE_SRC(msg) == GST_OBJECT(ctx.pipeline) &&
        ctx.startPosition > 0 && !ctx.startHandled.exchange(true)) {
        // Seeking from the bus handler would deadlock: do it on another thread.
        gst_element_call_async(ctx.pipeline,
            [](GstElement* element, gpointer user) {
                UriContext& c = **static_cast<std::shared_ptr<UriContext>*>(user);
                GstQuery* query = gst_query_new_seeking(GST_FORMAT_TIME);
                gboolean seekable = FALSE;
                if (gst_element_query(element, query))
                    gst_query_parse_seeking(query, nullptr, &seekable, nullptr, nullptr);
                gst_query_unref(query);
                // A stream that can't seek (a transcode over HTTP) already
                // begins at the requested position.
                if (seekable && gst_element_seek_simple(element, GST_FORMAT_TIME,
                        GstSeekFlags(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                        c.startPosition)) {
                    c.seeked = true;
                }
            },
            new std::shared_ptr<UriContext>(*static_cast<std::shared_ptr<UriContext>*>(data)),
            [](gpointer user) { delete static_cast<std::shared_ptr<UriContext>*>(user); });
    }
    return GST_BUS_DROP;
}

void MediaPipeline::setUriStartPosition(gint64 positionNs) {
    if (m_uriContext) m_uriContext->startPosition = positionNs;
}

void MediaPipeline::setUriEndedCallback(std::function<void(bool)> onEnded) {
    if (m_uriContext) m_uriContext->onEnded = std::move(onEnded);
}

bool MediaPipeline::uriStartSeeked() const {
    return m_uriContext && m_uriContext->seeked;
}

void MediaPipeline::setUri(const std::string& uri) {
    if (!m_uriPipeline || !m_uriDecodebin) {
        g_warning("MediaPipeline::setUri — URI pipeline not initialized");
        return;
    }
    // Stop to NULL before changing URI (Pitfall 4 from RESEARCH.md)
    gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
    g_object_set(m_uriDecodebin, "uri", uri.c_str(), nullptr);
    // PAUSED prerolls the pipeline (buffers, but does not play)
    gst_element_set_state(m_uriPipeline, GST_STATE_PAUSED);
}

void MediaPipeline::playUri() {
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_PLAYING);
    }
}

void MediaPipeline::pauseUri() {
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_PAUSED);
    }
}

void MediaPipeline::stopUri() {
    if (m_uriPipeline) {
        gst_element_set_state(m_uriPipeline, GST_STATE_NULL);
    }
}

gint64 MediaPipeline::queryPosition() const {
    if (!m_uriPipeline) return -1;
    gint64 pos = -1;
    gst_element_query_position(m_uriPipeline, GST_FORMAT_TIME, &pos);
    return pos;
}

gint64 MediaPipeline::queryDuration() const {
    if (!m_uriPipeline) return -1;
    gint64 dur = -1;
    gst_element_query_duration(m_uriPipeline, GST_FORMAT_TIME, &dur);
    return dur;
}

void MediaPipeline::seekUri(gint64 positionNs) {
    if (!m_uriPipeline) return;
    gst_element_seek_simple(m_uriPipeline, GST_FORMAT_TIME,
        static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
        positionNs);
}

void MediaPipeline::setVolume(double volume) {
    if (m_uriVolume) {
        g_object_set(m_uriVolume, "volume", volume, nullptr);
        m_volume = volume;
    }
    // Also set on appsrc pipeline audio sink if active (for consistency)
    if (m_audioSink) {
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(m_audioSink), "volume"))
            g_object_set(m_audioSink, "volume", volume, nullptr);
    }
}

double MediaPipeline::getVolume() const {
    // Any thread: the value is mirrored by setVolume()/setMuted() on the main
    // thread; the GStreamer element itself is never read from here.
    return m_volume;
}

void MediaPipeline::setAudioCaps(const char* capsString) {
    if (!capsString) return;
    GstElement* appsrc = refAudioAppsrc();
    if (!appsrc) return;
    GstCaps* caps = gst_caps_from_string(capsString);
    if (!caps) {
        g_warning("MediaPipeline::setAudioCaps — invalid caps string: %s", capsString);
        gst_object_unref(appsrc);
        return;
    }
    g_object_set(appsrc, "caps", caps, nullptr);
    gst_caps_unref(caps);
    gst_object_unref(appsrc);
}

// ── onElementAdded — static member (used by Plan 03 decoder detection) ───────
// Defined here; connected via g_signal_connect in initDecoderPipeline() (Plan 03).
// As a static member it has the same linkage as a free function but no friend
// declaration is needed — private member access goes through the userData cast.
void MediaPipeline::onElementAdded(GstBin* /*bin*/, GstElement* element, gpointer userData) {
    auto* self = static_cast<MediaPipeline*>(userData);
    if (!self) return;

    GstElementFactory* factory = gst_element_get_factory(element);
    if (!factory) return;

    const gchar* name  = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
    const gchar* klass = gst_element_factory_get_klass(factory);

    if (!name || !klass) return;

    // Only care about video decoders
    if (g_strstr_len(klass, -1, "Decoder/Video") == nullptr) return;

    const bool isHardware =
        g_str_has_prefix(name, "vaapi")    ||  // Linux VAAPI (D-11)
        g_str_has_prefix(name, "vah")      ||  // Linux va plugin (vah264dec)
        g_str_has_prefix(name, "nv")       ||  // NVIDIA NVDEC (D-11)
        g_str_has_prefix(name, "vtdec")    ||  // macOS VideoToolbox (D-11)
        g_str_has_prefix(name, "d3d11")    ||  // Windows D3D11 (D-11)
        g_str_has_prefix(name, "mfh264dec");   // Windows Media Foundation (D-11)

    DecoderInfo info{name, isHardware ? DecoderType::Hardware : DecoderType::Software};

    if (isHardware) {
        g_info("Hardware H.264 decoder selected: %s", name);
    } else {
        // D-12: Log a warning but do not crash or refuse to play
        g_warning("Software H.264 decoder selected: %s (hardware unavailable)", name);
    }

    {
        std::lock_guard<std::mutex> lock(self->m_decoderMutex);
        self->m_activeDecoder = info;
    }
    if (self->m_decoderCallback) {
        self->m_decoderCallback(info);
    }
}

void MediaPipeline::setQmlVideoItem(void* item) {
    m_qmlVideoItem = item;
    g_message("MediaPipeline: QML video item stored for deferred pipeline creation");
}

// ── Google Cast Streaming playback ────────────────────────────────────────────
//
// CastStreamingReceiver handles the network side (RTP, AES-CTR, frame assembly,
// RTCP feedback) and hands over complete encoded frames. This pipeline only decodes
// and renders them:
//   appsrc(video caps) ! queue ! decodebin ~> queue ! videoconvert ! appsink
//   appsrc(audio caps) ! queue ! decodebin ~> audioconvert ! audioresample ! autoaudiosink

namespace {

// decodebin pad-added: link pads of the given media type ("video/" or "audio/")
// to the first element of the pre-linked downstream chain.
struct DecodebinLink {
    const char* mediaPrefix;
    GstElement* target;
    GstElement* tailSink = nullptr;        // video: build the tail ahead of this sink
    DecoderChoice* choice = nullptr;
    bool yuv = false;                      // video: the sink takes I420 (see makeVideoTail)

    static void onPadAdded(GstElement* decodebin, GstPad* pad, gpointer data) {
        auto* self = static_cast<DecodebinLink*>(data);
        GstCaps* caps = gst_pad_get_current_caps(pad);
        if (!caps) caps = gst_pad_query_caps(pad, nullptr);
        if (!caps) return;
        const bool matches = g_str_has_prefix(
            gst_structure_get_name(gst_caps_get_structure(caps, 0)), self->mediaPrefix);
        gst_caps_unref(caps);
        if (!matches) return;
        if (self->tailSink)
            insertVideoTail(decodebin, self->target, self->tailSink, "str-videotail",
                            self->choice && self->choice->vaDecoder, /*autoRotate=*/false,
                            self->yuv);

        GstPad* sinkPad = gst_element_get_static_pad(self->target, "sink");
        if (sinkPad && !GST_PAD_IS_LINKED(sinkPad) &&
            gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
            g_warning("MediaPipeline: Cast %s decodebin pad link failed", self->mediaPrefix);
        }
        if (sinkPad) gst_object_unref(sinkPad);
    }

    static void free(gpointer data, GClosure*) { delete static_cast<DecodebinLink*>(data); }
};

GstElement* makeLiveAppsrc(const char* name, const std::string& caps) {
    GstElement* src = gst_element_factory_make("appsrc", name);
    if (!src) return nullptr;
    GstCaps* c = gst_caps_from_string(caps.c_str());
    g_object_set(src,
        "stream-type",  0,
        "format",       GST_FORMAT_TIME,
        "is-live",      TRUE,
        "do-timestamp", TRUE,
        "caps",         c,
        nullptr);
    gst_caps_unref(c);
    return src;
}

GstElement* makeLeakyQueue(const char* name, guint maxBuffers) {
    GstElement* q = gst_element_factory_make("queue", name);
    if (q) {
        g_object_set(q,
            "max-size-buffers", maxBuffers,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest — always show the latest frame
            nullptr);
    }
    return q;
}

} // namespace

bool MediaPipeline::initCastPipeline(const std::string& videoCaps, const std::string& audioCaps) {
    stopCast();
    if (videoCaps.empty() && audioCaps.empty()) return false;

    GstElement* pipeline = gst_pipeline_new("cast-pipeline");
    if (!pipeline) return false;

    auto fail = [pipeline](const char* what) {
        g_warning("MediaPipeline::initCastPipeline — %s", what);
        gst_object_unref(pipeline);
        return false;
    };

    GstElement* videoSrc = nullptr;
    if (!videoCaps.empty()) {
        videoSrc                 = makeLiveAppsrc("cast-video-src", videoCaps);
        GstElement* inQueue      = makeLeakyQueue("cast-video-queue", 8);
        GstElement* decode       = gst_element_factory_make("decodebin", "cast-video-decode");
        GstElement* outQueue     = makeLeakyQueue("cast-video-outqueue", 2);
        GstElement* sink         = createVideoSink("cast-videosink", /*realtime=*/true, /*acceptYuv=*/true);
        if (!videoSrc || !inQueue || !decode || !outQueue || !sink) {
            for (GstElement* e : {videoSrc, inQueue, decode, outQueue, sink})
                if (e) gst_object_unref(e);
            return fail("failed to create video elements");
        }
        gst_bin_add_many(GST_BIN(pipeline), videoSrc, inQueue, decode, outQueue, sink, nullptr);
        // outQueue is linked to the sink by the tail built when decodebin exposes its
        // video pad (see makeVideoTail / insertVideoTail).
        if (!gst_element_link_many(videoSrc, inQueue, decode, nullptr)) {
            return fail("failed to link video branch");
        }
        g_object_set(decode, "async-handling", FALSE, nullptr);
        if (v4l2DecodeEnabled())
            g_signal_connect(decode, "autoplug-query", G_CALLBACK(systemMemoryOnly), nullptr);
        auto* choice = new DecoderChoice;
        g_object_set_data_full(G_OBJECT(decode), "airshow-decoder-choice", choice,
                               [](gpointer d) { delete static_cast<DecoderChoice*>(d); });
        g_signal_connect(decode, "autoplug-select", G_CALLBACK(skipV4l2VideoDecoder), choice);
        g_signal_connect_data(decode, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                              new DecodebinLink{"video/", outQueue, sink, choice,
                                                 sinkTakesI420(sink)},
                              DecodebinLink::free, GConnectFlags(0));
    }

    GstElement* audioSrc = nullptr;
    if (!audioCaps.empty()) {
        audioSrc             = makeLiveAppsrc("cast-audio-src", audioCaps);
        GstElement* queue    = makeLeakyQueue("cast-audio-queue", 16);
        GstElement* decode   = gst_element_factory_make("decodebin", "cast-audio-decode");
        GstElement* convert  = gst_element_factory_make("audioconvert", "cast-audioconvert");
        GstElement* resample = gst_element_factory_make("audioresample", "cast-audioresample");
        GstElement* sink     = makeAudioSink("cast-audiosink");
        if (!audioSrc || !queue || !decode || !convert || !resample || !sink) {
            for (GstElement* e : {audioSrc, queue, decode, convert, resample, sink})
                if (e) gst_object_unref(e);
            return fail("failed to create audio elements");
        }
        gst_bin_add_many(GST_BIN(pipeline), audioSrc, queue, decode, convert, resample, sink, nullptr);
        if (!gst_element_link_many(audioSrc, queue, decode, nullptr) ||
            !gst_element_link_many(convert, resample, sink, nullptr)) {
            return fail("failed to link audio branch");
        }
        g_object_set(decode, "async-handling", FALSE, nullptr);
        g_signal_connect_data(decode, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                              new DecodebinLink{"audio/", convert}, DecodebinLink::free,
                              GConnectFlags(0));
        // Same as the AirPlay pipeline: the real audio sink inside autoaudiosink must not
        // wait for preroll, or the live pipeline stalls in PAUSED.
        if (GST_IS_BIN(sink)) g_signal_connect(sink, "element-added",
            G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(child), "async"))
                    g_object_set(child, "async", FALSE, "sync", FALSE, nullptr);
            }), nullptr);
        m_castAudioSink = sink;
    }

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        m_castAudioSink = nullptr;
        return fail("GST_STATE_CHANGE_FAILURE on PLAYING");
    }

    m_castPipeline = pipeline;
    m_castVideoSrc = videoSrc;
    m_castAudioSrc = audioSrc;
    g_message("MediaPipeline: Cast pipeline started (video='%s' audio='%s')",
              videoCaps.c_str(), audioCaps.c_str());
    return true;
}

static void pushFrame(GstElement* appsrc, const uint8_t* data, size_t size, bool keyFrame) {
    if (!appsrc || !data || size == 0) return;
    GstBuffer* buf = gst_buffer_new_allocate(nullptr, size, nullptr);
    gst_buffer_fill(buf, 0, data, size);
    if (!keyFrame) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
    gst_app_src_push_buffer(GST_APP_SRC(appsrc), buf);  // takes ownership
}

void MediaPipeline::pushCastVideoFrame(const uint8_t* data, size_t size, bool keyFrame) {
    pushFrame(m_castVideoSrc, data, size, keyFrame);
}

void MediaPipeline::pushCastAudioFrame(const uint8_t* data, size_t size) {
    pushFrame(m_castAudioSrc, data, size, /*keyFrame=*/true);
}

void MediaPipeline::stopCast() {
    if (!m_castPipeline) return;
    gst_element_set_state(m_castPipeline, GST_STATE_NULL);
    gst_object_unref(m_castPipeline);
    m_castPipeline  = nullptr;
    m_castVideoSrc  = nullptr;
    m_castAudioSrc  = nullptr;
    m_castAudioSink = nullptr;
}

// ── Phase 8: Miracast MPEG-TS/RTP receive pipeline ────────────────────────────

bool MediaPipeline::initMiracastPipeline(void* /*qmlVideoItem*/, int udpPort, bool ipv6Source) {
    // D-09, D-10: Miracast MPEG-TS/RTP receive pipeline (RESEARCH.md Pattern 4).
    //
    // Static chain: udpsrc ! rtpjitterbuffer ! rtpmp2tdepay ! tsparse ! tsdemux (dynamic pads)
    // Video branch (pad-added): queue ! h264parse ! [vaapidecodebin|avdec_h264] ! queue
    //                           ! videoconvert ! appsink  (or fakesink)
    // Audio branch (pad-added): queue ! decodebin (AAC or LPCM — we advertise both)
    //                           ! audioconvert ! audioresample ! autoaudiosink
    //
    // tsdemux emits dynamic pads when it identifies TS stream contents via PAT/PMT.
    // Pre-create video/audio branches and add to bin before pad-added fires (same
    // pattern as initUriPipeline Phase 5 — D-05).

    // Clean up any previous Miracast pipeline
    if (m_miracastPipeline) {
        stopMiracast();
    }

    GstElement* pipeline    = gst_pipeline_new("miracast-pipeline");

    // Static source chain: udpsrc ! rtpmp2tdepay ! tsparse ! tsdemux
    GstElement* udpsrc      = gst_element_factory_make("udpsrc",       "mir-udpsrc");
    // Reorders late/out-of-order RTP packets before MPEG-TS demuxing
    GstElement* jitterbuf   = gst_element_factory_make("rtpjitterbuffer", "mir-jitterbuffer");
    GstElement* rtpmp2tdepay = gst_element_factory_make("rtpmp2tdepay", "mir-rtpmp2tdepay");
    GstElement* tsparse     = gst_element_factory_make("tsparse",      "mir-tsparse");
    GstElement* tsdemux     = gst_element_factory_make("tsdemux",      "mir-tsdemux");

    // Video branch (pre-created, linked in pad-added)
    GstElement* videoQueue  = gst_element_factory_make("queue",        "mir-videoqueue");
    GstElement* h264parse   = gst_element_factory_make("h264parse",    "mir-h264parse");

    // Hardware decoder: VA-API, else avdec_h264 (same as AirPlay D-12)
    bool gpuDecode = false, v4l2Decode = false;
    GstElement* videoDecode = makeH264Decoder("vaapidecodebin", "mir-videodecode",
                                              "MediaPipeline::initMiracastPipeline", &gpuDecode,
                                              /*allowV4l2=*/true, &v4l2Decode);

    // Decoded frames waiting for RGBA conversion: keep only the newest two. If
    // conversion can't keep up (1080p on a Raspberry Pi), frames are skipped
    // instead of piling up, so the picture never falls behind the source.
    // Encoded data is never dropped (that would corrupt the following frames).
    GstElement* decodeQueue = gst_element_factory_make("queue", "mir-decodequeue");
    if (decodeQueue) {
        g_object_set(decodeQueue,
            "max-size-buffers", 2,
            "max-size-bytes",   0,
            "max-size-time",    G_GUINT64_CONSTANT(0),
            "leaky",            2,   // drop oldest
            nullptr);
    }

    // videoconvert only stands in for the null check: the real tail is built below,
    // once the sink says which format it takes.
    GstElement* videoConvert = gst_element_factory_make("videoconvert", "mir-videoconvert");
    const bool haveConvert = videoConvert != nullptr;
    if (videoConvert) {
        gst_object_unref(videoConvert);
        videoConvert = nullptr;
    }

    // Screen mirroring: show frames as soon as they decode (same as AirPlay/Cast).
    // Clock-synced presentation drops or stalls frames from this live source.
    GstElement* videoSink  = createVideoSink("mir-videosink", /*realtime=*/true, /*acceptYuv=*/true);
    const bool yuvTail = sinkTakesI420(videoSink);
    if (haveConvert) videoConvert = makeVideoTail("mir-videotail", gpuDecode, /*autoRotate=*/false, yuvTail);

    // Audio branch (pre-created, linked in pad-added)
    GstElement* audioQueue    = gst_element_factory_make("queue",        "mir-audioqueue");
    GstElement* audioDecode   = gst_element_factory_make("decodebin",    "mir-audiodecode");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert", "mir-audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample","mir-audioresample");
    // Headless (tests): no audio device either. CI machines have none, and a
    // failing audio sink stops the whole stream, video included.
    GstElement* audioSink     = m_videoFrameCallback
        ? makeAudioSink("mir-audiosink")
        : gst_element_factory_make("fakesink", "mir-audiosink");

    // Verify all mandatory elements were created
    const bool allCreated = pipeline && udpsrc && jitterbuf && rtpmp2tdepay && tsparse && tsdemux &&
                            videoQueue && h264parse && videoDecode && decodeQueue &&
                            videoConvert && videoSink &&
                            audioQueue && audioDecode && audioConvert &&
                            audioResample && audioSink;

    if (!allCreated) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to create one or more GStreamer elements");
        // Unref any successfully created elements to avoid leaks
        if (pipeline)      gst_object_unref(pipeline);
        if (udpsrc)        gst_object_unref(udpsrc);
        if (jitterbuf)     gst_object_unref(jitterbuf);
        if (rtpmp2tdepay)  gst_object_unref(rtpmp2tdepay);
        if (tsparse)       gst_object_unref(tsparse);
        if (tsdemux)       gst_object_unref(tsdemux);
        if (videoQueue)    gst_object_unref(videoQueue);
        if (h264parse)     gst_object_unref(h264parse);
        if (videoDecode)   gst_object_unref(videoDecode);
        if (decodeQueue)   gst_object_unref(decodeQueue);
        if (videoConvert)  gst_object_unref(videoConvert);
        if (videoSink)     gst_object_unref(videoSink);
        if (audioQueue)    gst_object_unref(audioQueue);
        if (audioDecode)   gst_object_unref(audioDecode);
        if (audioConvert)  gst_object_unref(audioConvert);
        if (audioResample) gst_object_unref(audioResample);
        if (audioSink)     gst_object_unref(audioSink);
        return false;
    }

    // Configure udpsrc: bind to the negotiated RTP port
    // caps describe the incoming RTP stream: MP2T (MPEG-TS) with 90kHz clock
    GstCaps* udpCaps = gst_caps_from_string(
        "application/x-rtp,media=video,clock-rate=90000,encoding-name=MP2T");
    // Listen on the source's address family. udpsrc defaults to 0.0.0.0, which is
    // IPv4 only: when Windows resolves our host name to an IPv6 address, RTSP runs
    // over IPv6 and so does the RTP stream, which then never arrived. On Linux and
    // macOS "::" gives a dual-stack socket, so IPv4 packets still arrive too (not
    // on Windows). IPv4 sources keep 0.0.0.0, which also works where IPv6 is
    // disabled.
    g_object_set(udpsrc,
        "address", ipv6Source ? "::" : "0.0.0.0",
        "port", udpPort,
        "caps", udpCaps,
        nullptr);
    gst_caps_unref(udpCaps);
    // Larger socket buffer: a 1080p IDR frame is hundreds of packets in one burst
    g_object_set(udpsrc, "buffer-size", 4 * 1024 * 1024, nullptr);
    g_object_set(jitterbuf, "latency", 100, nullptr);  // ms
    // Bounded: if the pipeline stalls, drop packets older than the latency
    // instead of queuing them, which would delay the picture without limit.
    // A dropped packet costs a corrupted picture until the IDR that
    // MiracastHandler then requests.
    g_object_set(jitterbuf, "drop-on-latency", TRUE, nullptr);

    // The audio branch shares tsdemux's streaming thread with video: if the
    // audio sink waits (clock sync), a full audio queue would block video too.
    // Drop the oldest audio instead.
    g_object_set(audioQueue, "leaky", 2, nullptr);

    // Play audio as it arrives, like the video (createVideoSink realtime) and
    // the AirPlay audio sink. With clock sync, sources stamp audio ahead (seen:
    // ~1 s, Windows 11 and Samsung Smart View), so it played that far behind
    // the picture and the audio queue sat full, dropping audio.
    // autoaudiosink creates the real sink as a child: set it there.
    if (GST_IS_BIN(audioSink)) {
        g_signal_connect(audioSink, "element-added",
            G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(child), "sync")) {
                    g_object_set(child, "sync", FALSE, nullptr);
                }
            }), nullptr);
    }

    // Add all elements to the pipeline bin before linking
    gst_bin_add_many(GST_BIN(pipeline),
        udpsrc, jitterbuf, rtpmp2tdepay, tsparse, tsdemux,
        videoQueue, h264parse, videoDecode, decodeQueue, videoConvert, videoSink,
        audioQueue, audioDecode, audioConvert, audioResample, audioSink,
        nullptr);

    // Link the static chain: udpsrc ! rtpjitterbuffer ! rtpmp2tdepay ! tsparse ! tsdemux
    // Do NOT link tsdemux output yet — tsdemux pads are dynamic (Pitfall 4)
    if (!gst_element_link_many(udpsrc, jitterbuf, rtpmp2tdepay, tsparse, tsdemux, nullptr)) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to link static source chain");
        gst_object_unref(pipeline);
        return false;
    }

    // Pre-link the video branch internal chain (up to videosink) — not yet connected to tsdemux
    if (!gst_element_link_many(videoQueue, h264parse, videoDecode, decodeQueue, videoConvert,
                               videoSink, nullptr)) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to link video branch");
        gst_object_unref(pipeline);
        return false;
    }

    // Pre-link the audio branch internal chain
    // Sources may pick either codec from our M3 wfd_audio_codecs (LPCM is mandatory in
    // the Wi-Fi Display spec); decodebin selects avdec_aac or dvdlpcmdec accordingly.
    g_object_set(audioDecode, "async-handling", FALSE, nullptr);
    g_signal_connect_data(audioDecode, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                          new DecodebinLink{"audio/", audioConvert}, DecodebinLink::free,
                          GConnectFlags(0));
    if (!gst_element_link(audioQueue, audioDecode) ||
        !gst_element_link_many(audioConvert, audioResample, audioSink, nullptr)) {
        g_warning("MediaPipeline::initMiracastPipeline — failed to link audio branch");
        gst_object_unref(pipeline);
        return false;
    }

    // Connect tsdemux pad-added signal to dynamically link video/audio branches
    // Detect pad type from GstCaps: "video/x-h264" -> video queue, "audio/*" -> audio queue
    // (RESEARCH.md Pitfall 4, Pattern 4)
    struct MiracastPadHelper {
        GstElement* videoQueue;
        GstElement* audioQueue;

        static void callback(GstElement* /*tsdemux*/, GstPad* pad, gpointer data) {
            auto* self = static_cast<MiracastPadHelper*>(data);

            // Determine pad type from caps
            GstCaps* caps = gst_pad_get_current_caps(pad);
            if (!caps) caps = gst_pad_query_caps(pad, nullptr);
            if (!caps) return;

            // The name points into caps: use it before unreffing them
            const gchar* mediaType = gst_structure_get_name(gst_caps_get_structure(caps, 0));
            if (g_str_has_prefix(mediaType, "video/x-h264")) {
                link(pad, self->videoQueue);
            } else if (g_str_has_prefix(mediaType, "audio/")) {
                link(pad, self->audioQueue);
            } else {
                g_message("MiracastPadHelper: ignoring unknown pad type '%s'", mediaType);
            }
            gst_caps_unref(caps);
        }

        // When the stream's program changes (e.g. audio appears after video),
        // tsdemux adds the new pads before removing the old ones. The new pad
        // must take over the queue, or its branch gets no more data.
        static void link(GstPad* pad, GstElement* queue) {
            GstPad* sinkPad = gst_element_get_static_pad(queue, "sink");
            if (!sinkPad) return;
            if (GstPad* oldPad = gst_pad_get_peer(sinkPad)) {
                gst_pad_unlink(oldPad, sinkPad);
                gst_object_unref(oldPad);
            }
            if (gst_pad_link(pad, sinkPad) != GST_PAD_LINK_OK) {
                g_warning("MiracastPadHelper: failed to link %s to %s",
                          GST_PAD_NAME(pad), GST_OBJECT_NAME(queue));
            }
            gst_object_unref(sinkPad);
        }
    };

    // Freed with the signal handler when tsdemux is destroyed
    g_signal_connect_data(tsdemux, "pad-added", G_CALLBACK(MiracastPadHelper::callback),
                          new MiracastPadHelper{videoQueue, audioQueue},
                          [](gpointer data, GClosure*) {
                              delete static_cast<MiracastPadHelper*>(data);
                          },
                          GConnectFlags(0));

    m_miracastPipeline = pipeline;
    m_miracastFrames = 0;
    m_miracastErrors = 0;
    m_miracastHw.label = "Miracast video";
    m_miracastHw.parse = "mir-h264parse";
    m_miracastHw.decoder = "mir-videodecode";
    m_miracastHw.decodeQueue = "mir-decodequeue";
    m_miracastHw.tail = "mir-videotail";
    m_miracastHw.sink = "mir-videosink";
    m_miracastHw.cycle.clear();
    m_miracastHw.wholePipeline = true;   // tsdemux fails for good on not-negotiated
    m_miracastHw.yuv = yuvTail;          // the software tail hands I420 to the renderer too
    resetHwFallback(m_miracastHw, m_miracastPipeline, gpuDecode || v4l2Decode);
    watchHardwareDecode(m_miracastHw);

    // Count decoded video frames reaching the sink (drives IDR requests in
    // MiracastHandler and logs the first frame for diagnostics).
    GstPad* sinkPad = gst_element_get_static_pad(videoSink, "sink");
    gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad*, GstPadProbeInfo*, gpointer self) -> GstPadProbeReturn {
            auto* mp = static_cast<MediaPipeline*>(self);
            if (mp->m_miracastFrames.fetch_add(1) == 0) {
                g_message("MediaPipeline: first Miracast video frame decoded");
            }
            return GST_PAD_PROBE_OK;
        }, this, nullptr);
    gst_object_unref(sinkPad);

    // Log errors/warnings (missing decoder, caps failures, ...) instead of failing
    // silently, and count them for MiracastHandler's IDR requests.
    //
    // A sync handler, not gst_bus_add_watch(): a watch is dispatched by the GLib
    // main loop, which Qt only runs on Linux, so on Windows/macOS it would never
    // fire and the bus would queue every message for the whole session. The
    // handler runs on streaming threads and drops every message (nothing else
    // reads this bus). It is removed in stopMiracast().
    GstBus* bus = gst_element_get_bus(m_miracastPipeline);
    gst_bus_set_sync_handler(bus, [](GstBus*, GstMessage* msg, gpointer self) -> GstBusSyncReply {
        GError* err = nullptr;
        gchar*  dbg = nullptr;
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR:
            static_cast<MediaPipeline*>(self)->m_miracastErrors++;
            gst_message_parse_error(msg, &err, &dbg);
            g_warning("Miracast pipeline error from %s: %s (%s)",
                      GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
            if (isHardwareDecodeError(static_cast<MediaPipeline*>(self)->m_miracastHw, msg))
                triggerSoftwareFallback(static_cast<MediaPipeline*>(self)->m_miracastHw);
            break;
        case GST_MESSAGE_WARNING:
            // tsdemux CONTINUITY / decoder warnings: lost packets, picture corrupt
            static_cast<MediaPipeline*>(self)->m_miracastErrors++;
            gst_message_parse_warning(msg, &err, &dbg);
            g_warning("Miracast pipeline warning from %s: %s (%s)",
                      GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
            break;
        default:
            break;
        }
        if (err) g_error_free(err);
        g_free(dbg);
        return GST_BUS_DROP;
    }, this, nullptr);
    gst_object_unref(bus);

    // Start in PAUSED — MiracastHandler transitions to PLAYING when PLAY is received (M7)
    GstStateChangeReturn ret = gst_element_set_state(m_miracastPipeline, GST_STATE_PAUSED);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::initMiracastPipeline — GST_STATE_CHANGE_FAILURE on PAUSED");
        gst_element_set_state(m_miracastPipeline, GST_STATE_NULL);
        gst_object_unref(m_miracastPipeline);
        m_miracastPipeline = nullptr;
        return false;
    }

    g_message("MediaPipeline::initMiracastPipeline — pipeline created and PAUSED (udp %s port %d)",
              ipv6Source ? "[::]" : "0.0.0.0", udpPort);
    return true;
}

bool MediaPipeline::playMiracast() {
    if (!m_miracastPipeline) {
        g_warning("MediaPipeline::playMiracast — no Miracast pipeline");
        return false;
    }
    if (gst_element_set_state(m_miracastPipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        g_warning("MediaPipeline::playMiracast — GST_STATE_CHANGE_FAILURE on PLAYING");
        return false;
    }
    g_message("MediaPipeline::playMiracast — pipeline PLAYING");
    return true;
}

void MediaPipeline::stopMiracast() {
    if (m_miracastPipeline) {
        shutdownHwFallback(m_miracastHw);
        // NULL first: streaming threads (which call the sync handler) are stopped
        gst_element_set_state(m_miracastPipeline, GST_STATE_NULL);
        GstBus* bus = gst_element_get_bus(m_miracastPipeline);
        gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
        gst_object_unref(bus);
        gst_object_unref(m_miracastPipeline);
        m_miracastPipeline = nullptr;
        g_message("MediaPipeline::stopMiracast — pipeline stopped and cleaned up");
    }
}

std::string MediaPipeline::miracastBufferReport() const {
    if (!m_miracastPipeline) return {};
    std::string out;
    auto queueLevel = [&](const char* name) {
        GstElement* q = gst_bin_get_by_name(GST_BIN(m_miracastPipeline), name);
        if (!q) return;
        guint buffers = 0;
        guint64 time = 0;
        g_object_get(q, "current-level-buffers", &buffers, "current-level-time", &time, nullptr);
        char line[96];
        std::snprintf(line, sizeof line, "%s%s=%u/%llums", out.empty() ? "" : " ", name,
                      buffers, static_cast<unsigned long long>(time / GST_MSECOND));
        out += line;
        gst_object_unref(q);
    };
    queueLevel("mir-videoqueue");
    queueLevel("mir-decodequeue");
    queueLevel("mir-audioqueue");
    if (GstElement* jb = gst_bin_get_by_name(GST_BIN(m_miracastPipeline), "mir-jitterbuffer")) {
        GstStructure* stats = nullptr;
        g_object_get(jb, "stats", &stats, nullptr);
        if (stats) {
            guint64 pushed = 0, lost = 0, late = 0;
            gst_structure_get_uint64(stats, "num-pushed", &pushed);
            gst_structure_get_uint64(stats, "num-lost", &lost);
            gst_structure_get_uint64(stats, "num-late", &late);
            char line[128];
            std::snprintf(line, sizeof line, " jitterbuffer pushed=%llu lost=%llu late=%llu",
                          static_cast<unsigned long long>(pushed),
                          static_cast<unsigned long long>(lost),
                          static_cast<unsigned long long>(late));
            out += line;
            gst_structure_free(stats);
        }
        gst_object_unref(jb);
    }
    return out;
}

// ── Network stream receiver (SRT) ─────────────────────────────────────────────

void MediaPipeline::setStreamEventCallback(StreamEventCallback cb) {
    std::lock_guard<std::mutex> lock(m_streamCallbackMutex);
    m_streamCallback = std::move(cb);
}

void MediaPipeline::emitStreamEvent(StreamEvent event, const std::string& detail) {
    // One Ended per session: a lost connection shows up as several messages
    if (event == StreamEvent::Ended && m_streamEnded.exchange(true)) return;
    StreamEventCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_streamCallbackMutex);
        cb = m_streamCallback;
    }
    if (cb) cb(event, detail);
}

namespace {
std::string socketAddressToString(GSocketAddress* address) {
    if (!address || !G_IS_INET_SOCKET_ADDRESS(address)) return {};
    GInetAddress* inet = g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(address));
    gchar* text = g_inet_address_to_string(inet);
    std::string out = text ? text : "";
    g_free(text);
    return out;
}

// "caller-connecting" handler data: the config's accept function.
struct StreamCallerFilter {
    std::function<bool(const std::string&, const std::string&)> accept;
};
} // namespace

bool MediaPipeline::initStreamPipeline(const StreamSourceConfig& config) {
    stopStream();

    const bool push = config.mode == StreamSourceConfig::Mode::Push;
    if (!push && (config.port <= 0 || config.port > 65535)) {
        g_warning("MediaPipeline::initStreamPipeline — invalid port %d", config.port);
        return false;
    }
    if (config.mode == StreamSourceConfig::Mode::Caller && config.host.empty()) {
        g_warning("MediaPipeline::initStreamPipeline — caller mode needs a host");
        return false;
    }
    if (!config.passphrase.empty() &&
        (config.passphrase.size() < 10 || config.passphrase.size() > 79)) {
        g_warning("MediaPipeline::initStreamPipeline — SRT passphrase must be 10-79 characters");
        return false;
    }
    if (config.keyLength != 16 && config.keyLength != 24 && config.keyLength != 32) {
        g_warning("MediaPipeline::initStreamPipeline — SRT key length must be 16, 24 or 32");
        return false;
    }

    GstElement* pipeline      = gst_pipeline_new("stream-pipeline");
    GstElement* srtsrc        = push ? gst_element_factory_make("appsrc", "str-appsrc")
                                     : gst_element_factory_make("srtsrc", "str-srtsrc");
    GstElement* decodebin     = gst_element_factory_make("decodebin",    "str-decodebin");
    GstElement* decodeQueue   = gst_element_factory_make("queue",        "str-decodequeue");
    GstElement* videoConvert  = gst_element_factory_make("videoconvert", "str-videoconvert");
    GstElement* videoSink     = createVideoSink("str-videosink", /*realtime=*/true, /*acceptYuv=*/true);
    GstElement* audioQueue    = gst_element_factory_make("queue",        "str-audioqueue");
    GstElement* audioConvert  = gst_element_factory_make("audioconvert", "str-audioconvert");
    GstElement* audioResample = gst_element_factory_make("audioresample","str-audioresample");
    GstElement* audioSink     = makeAudioSink("str-audiosink");

    GstElement* all[] = {pipeline, srtsrc, decodebin, decodeQueue, videoConvert, videoSink,
                         audioQueue, audioConvert, audioResample, audioSink};
    bool created = true;
    for (GstElement* e : all) created = created && e;
    if (!created) {
        g_warning("MediaPipeline::initStreamPipeline — failed to create one or more "
                  "GStreamer elements (is the 'srt' plugin installed?)");
        for (GstElement* e : all) if (e) gst_object_unref(e);
        return false;
    }

    const bool listener = config.mode == StreamSourceConfig::Mode::Listener;
    const std::string uri = "srt://" + config.host + ":" + std::to_string(config.port);
    if (push) {
        // Live MPEG-TS bytes from the caller. Never block the pushing thread (it is
        // a network receive thread): when the decoder falls behind, drop the oldest.
        GstCaps* caps = gst_caps_from_string("video/mpegts,systemstream=true");
        g_object_set(srtsrc, "is-live", TRUE, "format", GST_FORMAT_TIME, "do-timestamp", TRUE,
                     "block", FALSE, "max-bytes", G_GUINT64_CONSTANT(4194304), "caps", caps,
                     nullptr);
        gst_caps_unref(caps);
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(srtsrc), "leaky-type")) {
            gst_util_set_object_arg(G_OBJECT(srtsrc), "leaky-type", "downstream");
        }
    } else {
        g_object_set(srtsrc, "latency", config.latencyMs, nullptr);
    }
    if (push) {
        // nothing network-specific to configure
    } else if (listener) {
        // The bind address is localaddress/localport: with mode set after the uri,
        // the uri's port is ignored and a random one is bound
        gst_util_set_object_arg(G_OBJECT(srtsrc), "mode", "listener");
        g_object_set(srtsrc, "localaddress", "0.0.0.0", "localport", config.port, nullptr);
    } else {
        g_object_set(srtsrc, "uri", uri.c_str(), nullptr);
        gst_util_set_object_arg(G_OBJECT(srtsrc), "mode", "caller");
    }
    if (!push && !config.passphrase.empty()) {
        g_object_set(srtsrc, "passphrase", config.passphrase.c_str(), nullptr);
        gst_util_set_object_arg(G_OBJECT(srtsrc), "pbkeylen",
                                std::to_string(config.keyLength).c_str());
    }
    if (!push && !config.streamId.empty()) {
        g_object_set(srtsrc, "streamid", config.streamId.c_str(), nullptr);
    }

    // Decoded frames waiting for RGBA conversion: keep the newest two (see Miracast)
    g_object_set(decodeQueue,
        "max-size-buffers", 2, "max-size-bytes", 0,
        "max-size-time", G_GUINT64_CONSTANT(0), "leaky", 2, nullptr);
    // videoConvert only stands in for the null check above: the real tail (convert +
    // size cap, GPU or CPU to match the decoder) is built when the video pad appears.
    // The audio branch shares decodebin's streaming thread with video: never let
    // a full audio queue stall the picture.
    g_object_set(audioQueue, "leaky", 2, nullptr);
    // No video-sink or audio-sink clock sync, as for the other live protocols
    // (autoaudiosink creates the real sink as a child: set it there). async=FALSE:
    // a stream without audio must not hold the pipeline in PAUSED waiting for it.
    if (GST_IS_BIN(audioSink)) {
        g_signal_connect(audioSink, "element-added",
            G_CALLBACK(+[](GstBin*, GstElement* child, gpointer) {
                if (g_object_class_find_property(G_OBJECT_GET_CLASS(child), "sync")) {
                    g_object_set(child, "sync", FALSE, "async", FALSE, nullptr);
                }
            }), nullptr);
    }

    gst_object_unref(videoConvert);
    gst_bin_add_many(GST_BIN(pipeline), srtsrc, decodebin, decodeQueue, videoSink,
                     audioQueue, audioConvert, audioResample, audioSink, nullptr);
    if (!gst_element_link(srtsrc, decodebin) ||
        !gst_element_link_many(audioQueue, audioConvert, audioResample, audioSink, nullptr)) {
        g_warning("MediaPipeline::initStreamPipeline — failed to link elements");
        gst_object_unref(pipeline);
        return false;
    }

    // decodebin picks the decoders (hardware where available) and adds one pad per
    // elementary stream; route video and audio into the pre-linked branches.
    g_object_set(decodebin, "async-handling", FALSE, nullptr);
    if (v4l2DecodeEnabled())
        g_signal_connect(decodebin, "autoplug-query", G_CALLBACK(systemMemoryOnly), nullptr);
    auto* streamChoice = new DecoderChoice;
    g_object_set_data_full(G_OBJECT(decodebin), "airshow-decoder-choice", streamChoice,
                           [](gpointer d) { delete static_cast<DecoderChoice*>(d); });
    g_signal_connect(decodebin, "autoplug-select", G_CALLBACK(skipV4l2VideoDecoder), streamChoice);
    g_signal_connect_data(decodebin, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                          new DecodebinLink{"video/", decodeQueue, videoSink, streamChoice,
                                             sinkTakesI420(videoSink)},
                          DecodebinLink::free, GConnectFlags(0));
    g_signal_connect_data(decodebin, "pad-added", G_CALLBACK(DecodebinLink::onPadAdded),
                          new DecodebinLink{"audio/", audioQueue}, DecodebinLink::free,
                          GConnectFlags(0));

    if (!push)
    g_signal_connect(srtsrc, "caller-removed",
        G_CALLBACK(+[](GstElement*, gint, GSocketAddress* addr, gpointer self) {
            static_cast<MediaPipeline*>(self)->emitStreamEvent(
                StreamEvent::Ended, "sender " + socketAddressToString(addr) + " disconnected");
        }), this);
    // Sender connected (listener): report it, and let the config veto it
    if (!push)
    g_signal_connect(srtsrc, "caller-added",
        G_CALLBACK(+[](GstElement*, gint, GSocketAddress* addr, gpointer self) {
            static_cast<MediaPipeline*>(self)->emitStreamEvent(
                StreamEvent::PeerConnected, socketAddressToString(addr));
        }), this);
    if (listener && config.acceptCaller) {
        // "caller-connecting" is only emitted when authentication is on
        g_object_set(srtsrc, "authentication", TRUE, nullptr);
        g_signal_connect_data(srtsrc, "caller-connecting",
            G_CALLBACK(+[](GstElement*, GSocketAddress* addr, const gchar* streamId,
                           gpointer data) -> gboolean {
                auto* filter = static_cast<StreamCallerFilter*>(data);
                const bool ok = filter->accept(socketAddressToString(addr),
                                               streamId ? streamId : "");
                if (!ok) g_message("MediaPipeline: SRT sender %s refused",
                                   socketAddressToString(addr).c_str());
                return ok;
            }),
            new StreamCallerFilter{config.acceptCaller},
            [](gpointer data, GClosure*) { delete static_cast<StreamCallerFilter*>(data); },
            GConnectFlags(0));
    }

    m_streamPipeline = pipeline;
    {
        std::lock_guard<std::mutex> lock(m_streamPushMutex);
        m_streamAppsrc = push ? GST_ELEMENT(gst_object_ref(srtsrc)) : nullptr;
    }
    m_streamFrames = 0;
    m_streamEnded = false;

    GstPad* sinkPad = gst_element_get_static_pad(videoSink, "sink");
    gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_BUFFER,
        [](GstPad*, GstPadProbeInfo*, gpointer self) -> GstPadProbeReturn {
            auto* mp = static_cast<MediaPipeline*>(self);
            if (mp->m_streamFrames.fetch_add(1) == 0) {
                g_message("MediaPipeline: first stream video frame decoded");
                mp->emitStreamEvent(StreamEvent::FirstFrame, {});
            }
            return GST_PAD_PROBE_OK;
        }, this, nullptr);
    gst_object_unref(sinkPad);

    // Sync handler, not a bus watch: see initMiracastPipeline
    GstBus* bus = gst_element_get_bus(m_streamPipeline);
    gst_bus_set_sync_handler(bus, [](GstBus*, GstMessage* msg, gpointer self) -> GstBusSyncReply {
        auto* mp = static_cast<MediaPipeline*>(self);
        GError* err = nullptr;
        gchar*  dbg = nullptr;
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ERROR:
            gst_message_parse_error(msg, &err, &dbg);
            g_warning("Stream pipeline error from %s: %s (%s)",
                      GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
            mp->emitStreamEvent(StreamEvent::Failed, err->message);
            break;
        case GST_MESSAGE_WARNING:
            gst_message_parse_warning(msg, &err, &dbg);
            g_warning("Stream pipeline warning from %s: %s (%s)",
                      GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "");
            // srtsrc does not stop when the link breaks: it warns, then waits for a
            // new connection ("Trying to reconnect"). Report that as the end.
            if (std::strcmp(GST_OBJECT_NAME(msg->src), "str-srtsrc") == 0) {
                mp->emitStreamEvent(StreamEvent::Ended, err->message);
            }
            break;
        case GST_MESSAGE_EOS:
            mp->emitStreamEvent(StreamEvent::Ended, "end of stream");
            break;
        default:
            break;
        }
        if (err) g_error_free(err);
        g_free(dbg);
        return GST_BUS_DROP;
    }, this, nullptr);
    gst_object_unref(bus);

    if (push) {
        g_message("MediaPipeline::initStreamPipeline — pushed MPEG-TS source");
    } else {
        g_message("MediaPipeline::initStreamPipeline — SRT %s %s%s",
                  listener ? "listening on port" : "caller to",
                  listener ? std::to_string(config.port).c_str() : uri.c_str(),
                  config.passphrase.empty() ? "" : " (encrypted)");
    }
    return true;
}

bool MediaPipeline::pushStreamData(const uint8_t* data, size_t size) {
    if (!data || size == 0) return false;
    std::lock_guard<std::mutex> lock(m_streamPushMutex);
    if (!m_streamAppsrc) return false;
    GstBuffer* buffer = gst_buffer_new_memdup(data, size);
    return gst_app_src_push_buffer(GST_APP_SRC(m_streamAppsrc), buffer) == GST_FLOW_OK;
}

bool MediaPipeline::playStream() {
    if (!m_streamPipeline) return false;
    // A caller-mode connect blocks the state change: run it off the caller's thread.
    // stopStream() joins this thread before it drops the pipeline. (gst_element_call_async
    // would keep its own ref, so the elements, srtsrc included, were destroyed on a pool
    // thread after stopStream() returned and raced libsrt's shutdown at process exit.)
    if (m_streamStartThread.joinable()) m_streamStartThread.join();
    m_streamCancelled = std::make_shared<std::atomic<bool>>(false);
    m_streamStartThread = std::thread([this, pipeline = m_streamPipeline,
                                       cancelled = m_streamCancelled] {
        if (cancelled->load()) return;
        if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE &&
            !cancelled->load()) {
            emitStreamEvent(StreamEvent::Failed, "could not start the SRT receiver");
        }
    });
    return true;
}

void MediaPipeline::stopStream() {
    if (!m_streamPipeline) return;
    if (m_streamCancelled) m_streamCancelled->store(true);
    {
        std::lock_guard<std::mutex> lock(m_streamPushMutex);
        if (m_streamAppsrc) {
            gst_object_unref(m_streamAppsrc);
            m_streamAppsrc = nullptr;
        }
    }
    // NULL first: streaming threads (which call the sync handler) are stopped
    gst_element_set_state(m_streamPipeline, GST_STATE_NULL);
    // The start thread must be gone before the last ref is dropped, so the elements
    // are destroyed here, not on whichever thread finishes last.
    if (m_streamStartThread.joinable()) m_streamStartThread.join();
    gst_element_set_state(m_streamPipeline, GST_STATE_NULL);  // in case it won the race
    GstBus* bus = gst_element_get_bus(m_streamPipeline);
    gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
    gst_object_unref(bus);
    gst_object_unref(m_streamPipeline);
    m_streamPipeline = nullptr;
    g_message("MediaPipeline::stopStream — pipeline stopped and cleaned up");
}

} // namespace airshow
