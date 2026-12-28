// Wave 0 test stubs for Phase 1 Foundation
// Tests are structured to match VALIDATION.md per-task verification map.
// Each test will be filled in by Plans 02 and 03 once MediaPipeline is implemented.
//
// Test filter names MUST match the ctest -R patterns from VALIDATION.md:
//   ctest -R test_video_pipeline
//   ctest -R test_audio_pipeline
//   ctest -R test_mute_toggle
//   ctest -R test_decoder_detection

#include <gtest/gtest.h>
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <atomic>
#include <chrono>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "pipeline/MediaPipeline.h"
#include "protocol/MediaUriPolicy.h"
#include "pipeline/DecoderInfo.h"

// Headless CI machines (e.g. the Windows runner) have no audio output device, so
// autoaudiosink can't open one. Tests that need real audio output skip there.
static bool audioOutputAvailable() {
    GstElement* p = gst_parse_launch("audiotestsrc num-buffers=1 ! autoaudiosink", nullptr);
    if (!p) return false;
    bool ok = gst_element_set_state(p, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE &&
              gst_element_get_state(p, nullptr, nullptr, 2 * GST_SECOND) != GST_STATE_CHANGE_FAILURE;
    if (ok) {
        GstBus* bus = gst_element_get_bus(p);
        GstMessage* err = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        if (err) { ok = false; gst_message_unref(err); }
        gst_object_unref(bus);
    }
    gst_element_set_state(p, GST_STATE_NULL);
    gst_object_unref(p);
    return ok;
}

class PipelineTest : public ::testing::Test {
protected:
    void SetUp() override {
        // GStreamer must be initialised before any pipeline test
        if (!gst_is_initialized()) {
            gst_init(nullptr, nullptr);
        }
    }
};

// FOUND-04: Mute toggle sets volume to 0; unmute restores to 1.0
TEST_F(PipelineTest, test_mute_toggle) {
    airshow::MediaPipeline pipeline;
    // Default state: not muted
    EXPECT_FALSE(pipeline.isMuted());
    // Mute
    pipeline.setMuted(true);
    EXPECT_TRUE(pipeline.isMuted());
    // Unmute
    pipeline.setMuted(false);
    EXPECT_FALSE(pipeline.isMuted());
}

// FOUND-02: GStreamer pipeline renders videotestsrc frames
TEST_F(PipelineTest, test_video_pipeline) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    airshow::MediaPipeline pipeline;
    // No frame callback registered → fakesink video branch (headless test mode)
    bool ok = pipeline.init(nullptr);
    ASSERT_TRUE(ok) << "MediaPipeline::init() failed — check GStreamer plugin availability";

    // Use gstPipeline() getter to get a non-null pointer for state check
    GstElement* gstPipeline = pipeline.gstPipeline();
    ASSERT_NE(gstPipeline, nullptr) << "gstPipeline() must be non-null after successful init()";

    // Wait up to 2 seconds for PLAYING state
    GstState state = GST_STATE_NULL;
    GstState pending = GST_STATE_NULL;
    GstStateChangeReturn ret = gst_element_get_state(
        gstPipeline, &state, &pending, 2 * GST_SECOND);
    EXPECT_NE(ret, GST_STATE_CHANGE_FAILURE) << "Pipeline state change failed";
    EXPECT_EQ(state, GST_STATE_PLAYING) << "Pipeline should be in PLAYING state";

    pipeline.stop();
    // After stop, a second stop must not crash (double-stop guard)
    pipeline.stop();
}

// FOUND-03: audiotestsrc plays through autoaudiosink
TEST_F(PipelineTest, test_audio_pipeline) {
    airshow::MediaPipeline pipeline;
    bool ok = pipeline.init(nullptr);
    ASSERT_TRUE(ok) << "MediaPipeline::init() failed — audio branch unavailable";
    // init() success implies autoaudiosink element was created and linked.
    // Volume should be 1.0 by default (not muted).
    EXPECT_FALSE(pipeline.isMuted());
    pipeline.stop();
}

// FOUND-05: decodebin selects a decoder and logs its name
TEST_F(PipelineTest, test_decoder_detection) {
    airshow::MediaPipeline pipeline;

    // The callback runs on GStreamer's streaming thread, possibly more than once
    // (decodebin can try a hardware decoder, then fall back).
    std::atomic<bool> callbackFired{false};
    pipeline.setDecoderSelectedCallback(
        [&callbackFired](const airshow::DecoderInfo&) { callbackFired = true; });

    bool ok = pipeline.initDecoderPipeline();
    ASSERT_TRUE(ok) << "initDecoderPipeline() failed — check x264enc and decodebin availability";

    // Wait up to 3 seconds for the decoder element-added callback to fire
    // (decodebin negotiates format asynchronously after GST_STATE_PLAYING)
    int waited = 0;
    while (!callbackFired && waited < 30) {
        g_usleep(100000);  // 100ms
        waited++;
    }

    // D-11 + D-12: Either hardware or software decoder must have been selected
    ASSERT_TRUE(pipeline.activeDecoder().has_value())
        << "activeDecoder() is empty — decodebin did not select a decoder within 3s";

    // Copy: activeDecoder() returns by value, so a reference would dangle.
    const std::string name = pipeline.activeDecoder()->elementName;
    EXPECT_FALSE(name.empty()) << "Decoder element name must not be empty";

    // Verify the name is a known decoder (D-11 list + software fallback D-12)
    static const std::set<std::string> knownDecoders = {
        "vaapih264dec",   // Linux VAAPI
        "vaaph264dec",    // alternative VAAPI name
        "vah264dec",      // GStreamer va plugin (replaces vaapi)
        "nvh264dec",      // NVIDIA NVDEC
        "nvdec",          // NVIDIA NVDEC (generic)
        "vtdec",          // macOS VideoToolbox
        "vtdec_hw",       // macOS VideoToolbox hardware
        "d3d11h264dec",   // Windows D3D11
        "mfh264dec",      // Windows Media Foundation
        "avdec_h264",     // Software fallback (D-12)
    };
    EXPECT_TRUE(knownDecoders.count(name) > 0)
        << "Unexpected decoder name: " << name
        << " — add it to knownDecoders if it is a valid hardware decoder";

    // Log which path was taken (informational)
    if (pipeline.activeDecoder()->type == airshow::DecoderType::Hardware) {
        std::cout << "[INFO] Hardware decoder selected: " << name << std::endl;
    } else {
        std::cout << "[INFO] Software decoder selected: " << name
                  << " (hardware unavailable on this machine — expected)" << std::endl;
    }

    pipeline.stop();
}

// Smoke test: verifies required GStreamer plugins are present
TEST(SmokeTest, required_plugins_available) {
    // gst_registry_check_feature_version requires an initialised GStreamer
    if (!gst_is_initialized()) {
        gst_init(nullptr, nullptr);
    }
    struct { const char* name; const char* pkg; } plugins[] = {
        {"appsink",       "gstreamer1.0-plugins-base"},
        {"videotestsrc",  "gstreamer1.0-plugins-base"},
        {"audiotestsrc",  "gstreamer1.0-plugins-base"},
        {"autoaudiosink", "gstreamer1.0-plugins-good"},
        {"avdec_h264",    "gstreamer1.0-libav"},
    };
    for (auto& p : plugins) {
        EXPECT_TRUE(
            gst_registry_check_feature_version(
                gst_registry_get(), p.name, 1, 20, 0))
            << "Missing GStreamer plugin: " << p.name
            << " (install: " << p.pkg << ")";
    }
}

// Encode a few frames with a GStreamer launch line ending in "appsink name=out"
// and return each encoded buffer (bytes + whether it is a key frame).
struct EncodedFrame { std::vector<uint8_t> bytes; bool key; };
static std::vector<EncodedFrame> encodeFrames(const char* launch) {
    std::vector<EncodedFrame> frames;
    GstElement* p = gst_parse_launch(launch, nullptr);
    if (!p) return frames;
    GstElement* out = gst_bin_get_by_name(GST_BIN(p), "out");
    gst_element_set_state(p, GST_STATE_PLAYING);
    while (GstSample* sample = gst_app_sink_pull_sample(GST_APP_SINK(out))) {
        GstBuffer* buf = gst_sample_get_buffer(sample);
        GstMapInfo map;
        if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
            frames.push_back({std::vector<uint8_t>(map.data, map.data + map.size),
                              !GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT)});
            gst_buffer_unmap(buf, &map);
        }
        gst_sample_unref(sample);
    }
    gst_element_set_state(p, GST_STATE_NULL);
    gst_object_unref(out);
    gst_object_unref(p);
    return frames;
}

// Cast Streaming playback: complete encoded VP8 frames pushed into the Cast
// pipeline (as CastStreamingReceiver does) come out as decoded RGBA images.
TEST_F(PipelineTest, test_cast_vp8_frames_render) {
    auto frames = encodeFrames(
        "videotestsrc num-buffers=15 ! video/x-raw,width=320,height=240,framerate=30/1 "
        "! vp8enc deadline=1 keyframe-max-dist=5 ! appsink name=out sync=false");
    ASSERT_GE(frames.size(), 10u) << "vp8enc unavailable?";
    ASSERT_TRUE(frames.front().key);

    std::atomic<int> rendered{0};
    std::atomic<int> width{0};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage img) {
        width = img.width();
        ++rendered;
    });
    ASSERT_TRUE(pipeline.initCastPipeline("video/x-vp8", ""));

    for (const auto& f : frames) {
        pipeline.pushCastVideoFrame(f.bytes.data(), f.bytes.size(), f.key);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int i = 0; i < 300 && rendered < 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    EXPECT_GE(rendered.load(), 5);
    EXPECT_EQ(width.load(), 320);
    pipeline.stopCast();
    EXPECT_EQ(pipeline.castPipeline(), nullptr);
}

// With a YuvFrameCallback the Cast sink takes I420 as decoded: packed planes reach the
// YUV callback and nothing goes through the RGBA one.
TEST_F(PipelineTest, test_cast_vp8_frames_reach_the_yuv_callback) {
    auto frames = encodeFrames(
        "videotestsrc num-buffers=15 ! video/x-raw,width=320,height=240,framerate=30/1 "
        "! vp8enc deadline=1 keyframe-max-dist=5 ! appsink name=out sync=false");
    ASSERT_GE(frames.size(), 10u) << "vp8enc unavailable?";

    std::atomic<int> yuv{0}, rgba{0}, bad{0};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage) { ++rgba; });
    pipeline.setYuvFrameCallback([&](airshow::YuvFramePtr f) {
        const bool ok = f && !f->isNull() && f->width == 320 && f->height == 240 &&
            f->y.width() == 80 && f->y.height() == 240 &&
            f->u.width() == 40 && f->u.height() == 120 && f->v.size() == f->u.size();
        if (!ok) ++bad;
        ++yuv;
    });
    ASSERT_TRUE(pipeline.initCastPipeline("video/x-vp8", ""));
    for (const auto& f : frames) {
        pipeline.pushCastVideoFrame(f.bytes.data(), f.bytes.size(), f.key);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int i = 0; i < 300 && yuv < 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    EXPECT_GE(yuv.load(), 5);
    EXPECT_EQ(bad.load(), 0);
    EXPECT_EQ(rgba.load(), 0);
    pipeline.stopCast();
}

// Video policy (size cap, hardware acceleration) restored after each test below.
struct VideoPolicyGuard {
    ~VideoPolicyGuard() {
        airshow::MediaPipeline::setMaxVideoHeight(1080);
        airshow::MediaPipeline::setHardwareAcceleration(true);
    }
};

// Push 4K H.264 access units (as AirPlay does) into the appsrc pipeline and return
// the size of the RGBA images that come out; {0,0} if none arrive.
static std::pair<int, int> airplay4kOutputSize() {
    auto frames = encodeFrames(
        "videotestsrc num-buffers=20 ! video/x-raw,width=3840,height=2160,framerate=30/1 "
        "! x264enc tune=zerolatency key-int-max=5 ! video/x-h264,stream-format=byte-stream,"
        "alignment=au,profile=high ! appsink name=out sync=false");
    if (frames.size() < 10u) return {-1, -1};  // x264enc unavailable

    std::atomic<int> rendered{0}, width{0}, height{0};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage img) {
        width = img.width();
        height = img.height();
        ++rendered;
    });
    if (!pipeline.initAppsrcPipeline(nullptr)) return {0, 0};
    pipeline.play();
    for (const auto& f : frames) {
        GstBuffer* buf = gst_buffer_new_memdup(f.bytes.data(), f.bytes.size());
        if (!f.key) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
        gst_app_src_push_buffer(GST_APP_SRC(pipeline.videoAppsrc()), buf);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (int i = 0; i < 500 && rendered < 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pipeline.stop();
    return rendered >= 5 ? std::pair<int, int>{width, height} : std::pair<int, int>{0, 0};
}

// A stream the hardware decoder cannot decode (4:4:4 H.264) still plays: the
// pipeline swaps in software decoding. The keyframes are 4:4:4 throughout, so the
// frames only appear if the fallback worked. (Without a VA decoder it is simply
// the software path.)
TEST_F(PipelineTest, test_airplay_hardware_decode_failure_falls_back) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    VideoPolicyGuard guard;
    auto frames = encodeFrames(
        "videotestsrc num-buffers=120 ! video/x-raw,format=Y444,width=640,height=360,framerate=30/1 "
        "! x264enc tune=zerolatency key-int-max=10 ! video/x-h264,stream-format=byte-stream,"
        "alignment=au,profile=high-4:4:4 ! appsink name=out sync=false");
    if (frames.size() < 30u) GTEST_SKIP() << "x264enc unavailable?";

    std::atomic<int> rendered{0};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage) { ++rendered; });
    ASSERT_TRUE(pipeline.initAppsrcPipeline(nullptr));
    pipeline.play();
    for (const auto& f : frames) {
        GstBuffer* buf = gst_buffer_new_memdup(f.bytes.data(), f.bytes.size());
        if (!f.key) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
        gst_app_src_push_buffer(GST_APP_SRC(pipeline.videoAppsrc()), buf);
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    for (int i = 0; i < 300 && rendered < 5; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pipeline.stop();
    EXPECT_GE(rendered, 5) << "no 4:4:4 frame was shown";
}

// AirPlay mirroring: H.264 comes out as RGBA images, fitted to the default cap
// (1080p) with the 16:9 shape intact, whichever decoder is used.
TEST_F(PipelineTest, test_airplay_h264_4k_fits_default_cap) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    VideoPolicyGuard guard;
    auto [w, h] = airplay4kOutputSize();
    ASSERT_NE(w, -1) << "x264enc unavailable?";
    EXPECT_EQ(w, 1920);
    EXPECT_EQ(h, 1080);
}

TEST_F(PipelineTest, test_video_max_height_applies) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    VideoPolicyGuard guard;
    airshow::MediaPipeline::setMaxVideoHeight(720);
    auto [w, h] = airplay4kOutputSize();
    ASSERT_NE(w, -1) << "x264enc unavailable?";
    EXPECT_EQ(w, 1280);
    EXPECT_EQ(h, 720);

    airshow::MediaPipeline::setMaxVideoHeight(0);  // no limit
    std::tie(w, h) = airplay4kOutputSize();
    EXPECT_EQ(w, 3840);
    EXPECT_EQ(h, 2160);
}

// With hardware acceleration off the same size comes out of the software path.
TEST_F(PipelineTest, test_hardware_acceleration_off_still_fits) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    VideoPolicyGuard guard;
    airshow::MediaPipeline::setHardwareAcceleration(false);
    auto [w, h] = airplay4kOutputSize();
    ASSERT_NE(w, -1) << "x264enc unavailable?";
    EXPECT_EQ(w, 1920);
    EXPECT_EQ(h, 1080);
}

// A 4K H.264 clip tagged "rotate 90" in the temp dir; "" if it could not be made.
static std::string makeRotatedClip(const char* name) {
    const std::string path = std::string(g_get_tmp_dir()) + "/" + name;
    const std::string launch =
        "videotestsrc num-buffers=30 ! video/x-raw,format=I420,width=3840,height=2160,framerate=30/1 "
        "! x264enc tune=zerolatency ! video/x-h264,profile=high ! h264parse ! taginject tags=\"image-orientation=rotate-90\" "
        "! mp4mux ! filesink location=" + path;
    GstElement* gen = gst_parse_launch(launch.c_str(), nullptr);
    if (!gen) return {};
    gst_element_set_state(gen, GST_STATE_PLAYING);
    GstBus* bus = gst_element_get_bus(gen);
    GstMessage* msg = gst_bus_timed_pop_filtered(bus, 20 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    const bool ok = msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS;
    if (msg) gst_message_unref(msg);
    gst_object_unref(bus);
    gst_element_set_state(gen, GST_STATE_NULL);
    gst_object_unref(gen);
    return ok ? path : std::string();
}

// DLNA / Cast URL playback of a phone video: a 4K clip tagged "rotate 90" comes out
// upright (portrait) and fitted to the cap with its shape intact.
TEST_F(PipelineTest, test_uri_rotated_4k_is_upright_and_fitted) {
    VideoPolicyGuard guard;
    const std::string path = makeRotatedClip("airshow-rot-test.mp4");
    if (path.empty()) GTEST_SKIP() << "could not generate a rotated test clip";

    std::atomic<int> rendered{0}, width{0}, height{0};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage img) {
        width = img.width();
        height = img.height();
        ++rendered;
    });
    ASSERT_TRUE(pipeline.initUriPipeline(nullptr));
    pipeline.setUri("file://" + path);
    pipeline.playUri();
    for (int i = 0; i < 500 && rendered < 3; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pipeline.stopUri();
    std::remove(path.c_str());

    ASSERT_GE(rendered.load(), 3);
    EXPECT_EQ(width.load(), 1080) << "portrait after rotation, fitted to 1080 wide";
    EXPECT_EQ(height.load(), 1920);
}

// With a YuvFrameCallback the URI sink takes I420 and leaves the rotation to the
// renderer: the planes keep the stored orientation (capped to the size limit) and the
// frame carries the 90 degrees from the tag.
TEST_F(PipelineTest, test_uri_rotated_4k_yuv_carries_the_rotation) {
    VideoPolicyGuard guard;
    airshow::MediaPipeline::setHardwareAcceleration(false);   // a GPU chain delivers RGBA
    const std::string path = makeRotatedClip("airshow-rot-yuv-test.mp4");
    if (path.empty()) GTEST_SKIP() << "could not generate a rotated test clip";

    std::atomic<int> yuv{0}, rgba{0}, width{0}, height{0}, rotation{-1};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage) { ++rgba; });
    pipeline.setYuvFrameCallback([&](airshow::YuvFramePtr f) {
        width = f->width; height = f->height; rotation = f->rotation;
        ++yuv;
    });
    ASSERT_TRUE(pipeline.initUriPipeline(nullptr));
    pipeline.setUri("file://" + path);
    pipeline.playUri();
    for (int i = 0; i < 500 && yuv < 3; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    pipeline.stopUri();
    std::remove(path.c_str());

    ASSERT_GE(yuv.load(), 3);
    EXPECT_EQ(rgba.load(), 0);
    EXPECT_EQ(width.load(), 1920) << "stored orientation, fitted to the 1080-high box";
    EXPECT_EQ(height.load(), 1080);
    EXPECT_EQ(rotation.load(), 90);
}

// Opus audio frames are accepted by the Cast audio branch without errors.
TEST_F(PipelineTest, test_cast_opus_audio_branch) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    auto frames = encodeFrames(
        "audiotestsrc num-buffers=20 ! audio/x-raw,rate=48000,channels=2 "
        "! opusenc ! appsink name=out sync=false");
    ASSERT_GE(frames.size(), 5u) << "opusenc unavailable?";

    airshow::MediaPipeline pipeline;
    ASSERT_TRUE(pipeline.initCastPipeline(
        "", "audio/x-opus,channel-mapping-family=0,channels=2,rate=48000"));
    for (const auto& f : frames)
        pipeline.pushCastAudioFrame(f.bytes.data(), f.bytes.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    GstBus* bus = gst_element_get_bus(pipeline.castPipeline());
    GstMessage* err = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
    if (err) {
        GError* e = nullptr;
        gst_message_parse_error(err, &e, nullptr);
        ADD_FAILURE() << "Cast audio pipeline error: " << (e ? e->message : "?");
        if (e) g_error_free(e);
        gst_message_unref(err);
    }
    gst_object_unref(bus);
    pipeline.stopCast();
}

// ── appsrc references (security review finding 9) ────────────────────────────
// Protocol threads reference the appsrcs per push; the pipeline may be stopped on
// the main thread at any time.

TEST_F(PipelineTest, appsrc_refs_follow_the_pipeline_lifetime) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    airshow::MediaPipeline pipeline;
    EXPECT_EQ(pipeline.refVideoAppsrc(), nullptr);
    ASSERT_TRUE(pipeline.initAppsrcPipeline(nullptr));
    GstElement* v = pipeline.refVideoAppsrc();
    GstElement* a = pipeline.refAudioAppsrc();
    ASSERT_NE(v, nullptr);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(v, pipeline.videoAppsrc());
    pipeline.stop();
    EXPECT_EQ(pipeline.refVideoAppsrc(), nullptr);
    EXPECT_EQ(pipeline.refAudioAppsrc(), nullptr);
    // A reference taken earlier stays valid memory after stop(); pushing fails, not crashes.
    GstBuffer* buf = gst_buffer_new_allocate(nullptr, 16, nullptr);
    EXPECT_NE(gst_app_src_push_buffer(GST_APP_SRC(v), buf), GST_FLOW_OK);
    gst_object_unref(v);
    gst_object_unref(a);
}

// Finding 11: a second init must keep the running pipeline, not replace (and leak) it.
TEST_F(PipelineTest, init_appsrc_pipeline_twice_keeps_the_first) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    airshow::MediaPipeline pipeline;
    ASSERT_TRUE(pipeline.initAppsrcPipeline(nullptr));
    GstElement* first = pipeline.refVideoAppsrc();
    ASSERT_NE(first, nullptr);
    EXPECT_TRUE(pipeline.initAppsrcPipeline(nullptr));
    GstElement* second = pipeline.refVideoAppsrc();
    EXPECT_EQ(first, second);
    gst_object_unref(first);
    gst_object_unref(second);
    pipeline.stop();
}

TEST_F(PipelineTest, pushing_from_another_thread_while_stopping_is_safe) {
    if (!audioOutputAvailable()) GTEST_SKIP() << "no audio output device";
    for (int round = 0; round < 5; ++round) {
        airshow::MediaPipeline pipeline;
        ASSERT_TRUE(pipeline.initAppsrcPipeline(nullptr));
        std::atomic<bool> go{true};
        std::thread pusher([&] {
            while (go) {
                if (GstElement* src = pipeline.refVideoAppsrc()) {
                    GstBuffer* buf = gst_buffer_new_allocate(nullptr, 64, nullptr);
                    gst_app_src_push_buffer(GST_APP_SRC(src), buf);
                    gst_object_unref(src);
                }
                if (GstElement* src = pipeline.refAudioAppsrc()) {
                    GstBuffer* buf = gst_buffer_new_allocate(nullptr, 64, nullptr);
                    gst_app_src_push_buffer(GST_APP_SRC(src), buf);
                    gst_object_unref(src);
                }
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        pipeline.stop();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        go = false;
        pusher.join();
    }
}

// ── Volume/mute are readable from any thread (security review finding 13) ───
// DLNA's GetVolume runs on a libupnp thread while the main thread rebuilds the
// URI pipeline; the values must not come from the GStreamer element.
TEST_F(PipelineTest, volume_and_mute_reads_survive_uri_pipeline_rebuilds) {
    VideoPolicyGuard guard;
    airshow::MediaPipeline pipeline;
    ASSERT_TRUE(pipeline.initUriPipeline(nullptr));
    pipeline.setVolume(0.25);
    EXPECT_DOUBLE_EQ(pipeline.getVolume(), 0.25);
    pipeline.setMuted(true);
    EXPECT_TRUE(pipeline.isMuted());
    EXPECT_DOUBLE_EQ(pipeline.getVolume(), 0.0);
    ASSERT_TRUE(pipeline.initUriPipeline(nullptr));   // a new volume element starts at 1.0
    EXPECT_DOUBLE_EQ(pipeline.getVolume(), 1.0);

    std::atomic<bool> go{true};
    std::thread reader([&] {
        while (go) {
            const double v = pipeline.getVolume();
            EXPECT_GE(v, 0.0);
            EXPECT_LE(v, 1.0);
            (void)pipeline.isMuted();
        }
    });
    for (int i = 0; i < 20; ++i) {
        ASSERT_TRUE(pipeline.initUriPipeline(nullptr));
        pipeline.setVolume(0.5);
        pipeline.setMuted(i % 2);
    }
    go = false;
    reader.join();
    pipeline.stop();
    EXPECT_DOUBLE_EQ(pipeline.getVolume(), 1.0);
}

// ── Sender-supplied media URIs (security review finding 14) ─────────────────
TEST(MediaUriPolicy, AllowsHttpHttpsRtspOnOtherHosts) {
    EXPECT_TRUE(airshow::isAllowedRemoteMediaUri("http://192.168.1.5:8200/MediaItems/1.mp4"));
    EXPECT_TRUE(airshow::isAllowedRemoteMediaUri("HTTPS://media.example.com/a%20b.mkv?x=1"));
    EXPECT_TRUE(airshow::isAllowedRemoteMediaUri("rtsp://10.0.0.9/stream"));
    EXPECT_TRUE(airshow::isAllowedRemoteMediaUri("http://[fde8::1]:8010/x"));
}

TEST(MediaUriPolicy, RefusesLocalFilesAndOtherSchemes) {
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("file:///etc/passwd"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("file://localhost/etc/passwd"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("/etc/passwd"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("ftp://10.0.0.2/a.mp4"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("v4l2:///dev/video0"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http:///nohost"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri(""));
}

TEST(MediaUriPolicy, SecretsInUrlsAreNotLogged) {
    using airshow::redactUrls;
    EXPECT_EQ(redactUrls("https://photos.example.org/api/1/thumbnail?size=full&sessionKey=abc"),
              "https://photos.example.org/api/1/thumbnail?...");
    EXPECT_EQ(redactUrls("http://10.0.0.2/a.mp4#t=5"), "http://10.0.0.2/a.mp4?...");
    EXPECT_EQ(redactUrls("rtsp://user:pa:ss@10.0.0.9/stream"), "rtsp://10.0.0.9/stream");
    EXPECT_EQ(redactUrls("http://10.0.0.2:8200/1.mp4"), "http://10.0.0.2:8200/1.mp4");
    // As in GStreamer's errors, including a query with punctuation in it
    EXPECT_EQ(redactUrls("Not Found (404), URL: http://h/a?k='x',(y), Redirect to: http://u@h/b?z"),
              "Not Found (404), URL: http://h/a?... Redirect to: http://h/b?...");
    EXPECT_EQ(redactUrls("no link here? right"), "no link here? right");
}

TEST(MediaUriPolicy, RefusesLoopback) {
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http://127.0.0.1:631/admin"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http://127.1.2.3/"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http://localhost:8080/"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http://[::1]/"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http://0.0.0.0/"));
    EXPECT_FALSE(airshow::isAllowedRemoteMediaUri("http://[::ffff:127.0.0.1]/"));
}

// ── URI pipeline: repeated no-more-pads (security review finding 10) ─────────
// The first no-more-pads drops the sink of a kind the stream lacks. Chained
// Ogg/Icecast streams emit it again; that must not touch the freed sink.
TEST_F(PipelineTest, test_uri_repeated_no_more_pads_is_safe) {
    VideoPolicyGuard guard;
    const std::string path = std::string(g_get_tmp_dir()) + "/airshow-nmp-test.mp4";
    const std::string launch =
        "videotestsrc num-buffers=60 ! video/x-raw,format=I420,width=320,height=240,framerate=30/1 "
        "! x264enc tune=zerolatency ! h264parse ! mp4mux ! filesink location=" + path;
    GstElement* gen = gst_parse_launch(launch.c_str(), nullptr);
    ASSERT_NE(gen, nullptr);
    gst_element_set_state(gen, GST_STATE_PLAYING);
    GstBus* bus = gst_element_get_bus(gen);
    GstMessage* msg = gst_bus_timed_pop_filtered(bus, 20 * GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    const bool ok = msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS;
    if (msg) gst_message_unref(msg);
    gst_object_unref(bus);
    gst_element_set_state(gen, GST_STATE_NULL);
    gst_object_unref(gen);
    if (!ok) GTEST_SKIP() << "could not generate a video-only test clip";

    std::atomic<int> rendered{0};
    airshow::MediaPipeline pipeline;
    pipeline.setVideoFrameCallback([&](QImage) { ++rendered; });
    ASSERT_TRUE(pipeline.initUriPipeline(nullptr));
    pipeline.setUri("file://" + path);
    pipeline.playUri();
    for (int i = 0; i < 500 && rendered < 3; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_GE(rendered.load(), 3);   // the first no-more-pads has run: audio sink dropped

    GstElement* src = gst_bin_get_by_name(GST_BIN(pipeline.uriPipeline()), "urisrc");
    ASSERT_NE(src, nullptr);
    // Smoke test: ASan cannot see reads inside GStreamer's own (uninstrumented)
    // code, so count GLib CRITICALs (a freed GObject usually triggers one). This
    // passed on the pre-fix code too: the use-after-free was not reproduced, the
    // fix is by reading the ownership of the raw pointers.
    static std::atomic<int> criticals;
    criticals = 0;
    const GLogFunc prev = g_log_set_default_handler(
        [](const gchar* domain, GLogLevelFlags level, const gchar* message, gpointer) {
            if (level & (G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_ERROR)) ++criticals;
            fprintf(stderr, "[glib %s] %s\n", domain ? domain : "?", message);
        }, nullptr);
    for (int i = 0; i < 3; ++i) g_signal_emit_by_name(src, "no-more-pads");
    g_log_set_default_handler(prev, nullptr);
    EXPECT_EQ(criticals.load(), 0) << "repeated no-more-pads touched a dropped sink";
    gst_object_unref(src);
    pipeline.stopUri();
    std::remove(path.c_str());
}
