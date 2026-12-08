// Shared by the SRT receiver tests: a loopback sender built from GStreamer's own
// srtsink, a free-port finder and a polling wait.
#pragma once
#include <gtest/gtest.h>

#include <QHostAddress>
#include <QUdpSocket>
#include <gst/gst.h>

#include <chrono>
#include <functional>
#include <string>
#include <thread>

#include "pipeline/MediaPipeline.h"

namespace streamtest {

using Mode = airshow::MediaPipeline::StreamSourceConfig::Mode;

bool waitFor(const std::function<bool()>& done, int timeoutMs = 10000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

// A UDP port nobody is using right now
int freePort() {
    QUdpSocket s;
    EXPECT_TRUE(s.bind(QHostAddress::LocalHost, 0));
    return s.localPort();
}

bool haveElements(std::initializer_list<const char*> names) {
    for (const char* n : names) {
        if (!gst_registry_check_feature_version(gst_registry_get(), n, 1, 0, 0)) return false;
    }
    return true;
}

// videotestsrc (+ audiotestsrc) -> H.264/AAC -> MPEG-TS -> srtsink
class SrtSender {
public:
    SrtSender(Mode receiverMode, int port, const std::string& passphrase = {},
              int keyLength = 16, bool withAudio = false, const std::string& streamId = {}) {
        // The sender takes the opposite role of the receiver
        // (a listening srtsink binds localaddress/localport, not the uri's port)
        const bool senderListens = receiverMode == Mode::Caller;
        std::string sink = senderListens
            ? "srtsink mode=listener localaddress=0.0.0.0 localport=" + std::to_string(port) +
              " wait-for-connection=false"
            : "srtsink mode=caller uri=srt://127.0.0.1:" + std::to_string(port) +
              " wait-for-connection=false";
        if (!passphrase.empty()) {
            sink += " passphrase=\"" + passphrase + "\"" + " pbkeylen=" + std::to_string(keyLength);
        }
        if (!streamId.empty()) sink += " streamid=" + streamId;
        std::string desc =
            "mpegtsmux name=mux ! " + sink + " "
            "videotestsrc is-live=true pattern=ball ! video/x-raw,width=320,height=240,framerate=30/1 ! "
            "x264enc tune=zerolatency speed-preset=ultrafast key-int-max=15 ! h264parse ! mux. ";
        if (withAudio) {
            desc += "audiotestsrc is-live=true ! audioconvert ! avenc_aac ! aacparse ! mux. ";
        }
        GError* err = nullptr;
        m_pipeline = gst_parse_launch(desc.c_str(), &err);
        if (err) { ADD_FAILURE() << "sender: " << err->message; g_error_free(err); }
    }
    ~SrtSender() { stop(); }
    void start() { if (m_pipeline) gst_element_set_state(m_pipeline, GST_STATE_PLAYING); }
    void stop() {
        if (!m_pipeline) return;
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
    }
private:
    GstElement* m_pipeline = nullptr;
};

} // namespace streamtest

#define NEED_ENCODER_PLUGINS() \
    if (!haveElements({"srtsrc", "srtsink", "decodebin", "mpegtsmux", "x264enc", "h264parse", \
                       "tsdemux"})) GTEST_SKIP() << "SRT/x264/MPEG-TS plugins not installed"
