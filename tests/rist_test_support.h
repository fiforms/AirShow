// Shared by the RIST receiver tests: a librist sender, and a GStreamer source that
// feeds it a real MPEG-TS stream.
#pragma once
#ifdef AIRSHOW_HAVE_RIST
#include <librist/librist.h>
#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace ristest {

class RistSender {
public:
    // receiverListens: we connect to 127.0.0.1:port (else we listen on it).
    // secret empty = unencrypted. profile: RIST_PROFILE_SIMPLE or _MAIN.
    RistSender(bool receiverListens, int port, const std::string& secret = {}, int aesType = 128,
               rist_profile profile = RIST_PROFILE_MAIN, const std::string& multicastGroup = {},
               const std::string& miface = {}) {
        if (rist_sender_create(&m_ctx, profile, 0, nullptr) != 0) { m_ctx = nullptr; return; }
        const std::string url = !multicastGroup.empty()
            ? "rist://" + multicastGroup + ":" + std::to_string(port)
            : receiverListens
            ? "rist://127.0.0.1:" + std::to_string(port)
            : "rist://@0.0.0.0:" + std::to_string(port);
        rist_peer_config* cfg = nullptr;
        if (rist_parse_address2(url.c_str(), &cfg) != 0) { destroy(); return; }
        cfg->recovery_length_min = cfg->recovery_length_max = 200;
        if (!miface.empty()) std::snprintf(cfg->miface, sizeof cfg->miface, "%s", miface.c_str());
        if (!secret.empty()) {
            std::snprintf(cfg->secret, sizeof cfg->secret, "%s", secret.c_str());
            cfg->key_size = aesType;
        }
        rist_peer* peer = nullptr;
        const bool ok = rist_peer_create(m_ctx, &peer, cfg) == 0;
        rist_peer_config_free2(&cfg);
        if (!ok || rist_start(m_ctx) != 0) destroy();
    }
    ~RistSender() { destroy(); }
    bool ok() const { return m_ctx != nullptr; }

    bool write(const uint8_t* data, size_t size) {
        if (!m_ctx) return false;
        rist_data_block block{};
        block.payload = data;
        block.payload_len = size;
        return rist_sender_data_write(m_ctx, &block) >= 0;
    }
    void destroy() {
        if (m_ctx) { rist_destroy(m_ctx); m_ctx = nullptr; }
    }
private:
    rist_ctx* m_ctx = nullptr;
};

// videotestsrc -> H.264 -> MPEG-TS (7-packet buffers) -> a RistSender
class TsSource {
public:
    explicit TsSource(RistSender& sender) : m_sender(sender) {
        GError* err = nullptr;
        m_pipeline = gst_parse_launch(
            "videotestsrc is-live=true pattern=ball ! video/x-raw,width=320,height=240,framerate=30/1 ! "
            "x264enc tune=zerolatency speed-preset=ultrafast key-int-max=15 ! h264parse ! "
            "mpegtsmux alignment=7 ! appsink name=out sync=false emit-signals=false", &err);
        if (err) { g_error_free(err); return; }
        GstElement* sink = gst_bin_get_by_name(GST_BIN(m_pipeline), "out");
        static GstAppSinkCallbacks cbs = {nullptr, nullptr, &TsSource::onSample, nullptr};
        gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cbs, this, nullptr);
        gst_object_unref(sink);
    }
    ~TsSource() { stop(); }
    void start() { if (m_pipeline) gst_element_set_state(m_pipeline, GST_STATE_PLAYING); }
    void stop() {
        if (!m_pipeline) return;
        gst_element_set_state(m_pipeline, GST_STATE_NULL);
        gst_object_unref(m_pipeline);
        m_pipeline = nullptr;
    }
private:
    static GstFlowReturn onSample(GstAppSink* sink, gpointer self) {
        GstSample* sample = gst_app_sink_pull_sample(sink);
        if (!sample) return GST_FLOW_OK;
        GstBuffer* buf = gst_sample_get_buffer(sample);
        GstMapInfo map;
        if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
            auto* src = static_cast<TsSource*>(self);
            // RIST carries up to about 1316 bytes (7 TS packets) per packet
            for (gsize off = 0; off < map.size; off += 1316) {
                src->m_sender.write(map.data + off, std::min<gsize>(1316, map.size - off));
            }
            gst_buffer_unmap(buf, &map);
        }
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }
    RistSender& m_sender;
    GstElement* m_pipeline = nullptr;
};

} // namespace ristest
#endif
