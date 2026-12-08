#include "protocol/RistReceiver.h"

#ifdef AIRSHOW_HAVE_RIST
#include <librist/librist.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

#include <glib.h>

#include <QHostAddress>

namespace airshow {

#ifdef AIRSHOW_HAVE_RIST
struct RistReceiver::Impl {
    rist_ctx*  ctx  = nullptr;
    rist_peer* peer = nullptr;
    rist_logging_settings* logging = nullptr;   // the context keeps pointing at these
    ~Impl() { if (logging) rist_logging_settings_free2(&logging); }
    Callbacks  callbacks;
    bool       listen = true;
    std::atomic<bool> stopping{false};
    std::atomic<int64_t> lastDataMs{-1};   // steady-clock ms of the last payload; -1 = none
};

namespace {
int onLog(void*, enum rist_log_level level, const char* msg) {
    // librist's messages end in a newline
    std::string text = msg ? msg : "";
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (level <= RIST_LOG_ERROR)      g_warning("librist: %s", text.c_str());
    else if (level <= RIST_LOG_NOTICE) g_message("librist: %s", text.c_str());
    return 0;
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

int onData(void* arg, rist_data_block* block) {
    auto* impl = static_cast<RistReceiver::Impl*>(arg);
    impl->lastDataMs = nowMs();
    if (block && block->payload && block->payload_len > 0 && impl->callbacks.onData &&
        !impl->stopping) {
        impl->callbacks.onData(static_cast<const uint8_t*>(block->payload), block->payload_len);
    }
    rist_receiver_data_block_free2(&block);
    return 0;
}

// Listener: a sender appeared. 0 accepts, -1 refuses.
int onAuthConnect(void* arg, const char* ip, uint16_t, const char*, uint16_t, rist_peer*) {
    auto* impl = static_cast<RistReceiver::Impl*>(arg);
    if (impl->callbacks.onPeerConnecting && !impl->callbacks.onPeerConnecting(ip ? ip : "")) {
        return -1;
    }
    return 0;
}

int onAuthDisconnect(void* arg, rist_peer*) {
    auto* impl = static_cast<RistReceiver::Impl*>(arg);
    if (!impl->stopping && impl->callbacks.onPeerLost) impl->callbacks.onPeerLost();
    return 0;
}

// Caller: our connection to the server came or went
void onConnectionStatus(void* arg, rist_peer*, rist_connection_status status) {
    auto* impl = static_cast<RistReceiver::Impl*>(arg);
    if (!impl->listen && status == RIST_CONNECTION_TIMED_OUT && !impl->stopping &&
        impl->callbacks.onPeerLost) {
        impl->callbacks.onPeerLost();
    }
}
} // namespace

#else
struct RistReceiver::Impl {};
#endif

RistReceiver::RistReceiver() = default;
RistReceiver::~RistReceiver() { stop(); }

bool RistReceiver::available() {
#ifdef AIRSHOW_HAVE_RIST
    return true;
#else
    return false;
#endif
}

bool RistReceiver::isMulticastAddress(const std::string& text) {
    QHostAddress a;
    return a.setAddress(QString::fromStdString(text)) && a.isMulticast();
}

std::string RistReceiver::validate(const Config& c) {
    if (c.port <= 0 || c.port > 65535) return "port must be 1-65535";
    if (!c.multicastGroup.empty()) {
        if (!c.listen) return "a multicast group needs a listener, not a server to connect to";
        if (!isMulticastAddress(c.multicastGroup)) {
            return "the multicast group must be an IPv4 address in 224.0.0.0/4 or an IPv6 "
                   "address in ff00::/8";
        }
    }
    if (!c.listen && c.host.empty()) return "a host is needed to connect to";
    if (c.simpleProfile && !c.secret.empty()) {
        return "Simple Profile has no encryption: use the Main Profile with a secret";
    }
    if (!c.secret.empty() && (c.secret.size() < 10 || c.secret.size() > 78)) {
        return "the secret must be 10-78 characters";
    }
    if (!c.secret.empty() && c.aesType != 128 && c.aesType != 256) {
        return "the AES type must be 128 or 256";
    }
    if (c.latencyMs < 0) return "latency must not be negative";
    return {};
}

bool RistReceiver::start(const Config& config, Callbacks callbacks) {
    stop();
    m_error = validate(config);
    if (!m_error.empty()) return false;
#ifndef AIRSHOW_HAVE_RIST
    (void)callbacks;
    m_error = "this build of AirShow has no RIST support (librist was not found at build time)";
    return false;
#else

    auto impl = std::make_unique<Impl>();
    impl->callbacks = std::move(callbacks);
    impl->listen = config.listen;

    if (rist_logging_set(&impl->logging, RIST_LOG_NOTICE, onLog, nullptr, nullptr, nullptr) != 0) {
        m_error = "could not set up librist logging";
        return false;
    }
    // A Main Profile receiver does not receive Simple Profile senders (and vice versa)
    const int created = rist_receiver_create(
        &impl->ctx, config.simpleProfile ? RIST_PROFILE_SIMPLE : RIST_PROFILE_MAIN, impl->logging);
    if (created != 0 || !impl->ctx) {
        m_error = "could not create the RIST receiver";
        return false;
    }
    auto fail = [&](const char* why) {
        m_error = why;
        rist_destroy(impl->ctx);
        impl->ctx = nullptr;
        return false;
    };

    // Deliver straight to the callback; no FIFO to read
    rist_receiver_set_output_fifo_size(impl->ctx, 0);
    if (rist_receiver_data_callback_set2(impl->ctx, onData, impl.get()) != 0) {
        return fail("could not set the RIST data callback");
    }
    if (rist_auth_handler_set(impl->ctx, onAuthConnect, onAuthDisconnect, impl.get()) != 0 ||
        rist_connection_status_callback_set(impl->ctx, onConnectionStatus, impl.get()) != 0) {
        return fail("could not set the RIST connection callbacks");
    }

    // "rist://@host:port" listens, "rist://host:port" connects. The address is
    // parsed by librist; the rest is set in the struct (not the URL) so that a
    // secret with special characters needs no escaping.
    std::string bindHost = "0.0.0.0";
    if (!config.multicastGroup.empty()) {
        bindHost = config.multicastGroup;
        if (bindHost.find(':') != std::string::npos) bindHost = "[" + bindHost + "]";
    }
    const std::string url = std::string("rist://") + (config.listen ? "@" + bindHost : config.host) +
                            ":" + std::to_string(config.port);
    rist_peer_config* peerConfig = nullptr;
    if (rist_parse_address2(url.c_str(), &peerConfig) != 0 || !peerConfig) {
        return fail("could not parse the RIST address");
    }
    peerConfig->recovery_length_min = static_cast<uint32_t>(config.latencyMs);
    peerConfig->recovery_length_max = static_cast<uint32_t>(config.latencyMs);
    if (!config.multicastInterface.empty()) {
        std::snprintf(peerConfig->miface, sizeof peerConfig->miface, "%s",
                      config.multicastInterface.c_str());
    }
    if (!config.secret.empty()) {
        std::snprintf(peerConfig->secret, sizeof peerConfig->secret, "%s", config.secret.c_str());
        peerConfig->key_size = config.aesType;
    }
    const int peerCreated = rist_peer_create(impl->ctx, &impl->peer, peerConfig);
    rist_peer_config_free2(&peerConfig);
    if (peerCreated != 0) return fail("could not create the RIST peer (is the port in use?)");

    if (rist_start(impl->ctx) != 0) return fail("could not start the RIST receiver");

    m_impl = std::move(impl);
    g_message("RistReceiver: %s %s:%d%s%s", config.listen ? "listening on" : "connecting to",
              config.listen ? (config.multicastGroup.empty() ? "0.0.0.0" : config.multicastGroup.c_str())
                          : config.host.c_str(),
              config.port,
              config.simpleProfile ? " (Simple Profile)" : " (Main Profile)",
              config.secret.empty() ? "" : (config.aesType == 256 ? " AES-256" : " AES-128"));
    return true;
#endif
}

void RistReceiver::stop() {
    if (!m_impl) return;
#ifdef AIRSHOW_HAVE_RIST
    m_impl->stopping = true;
    // Joins librist's threads: no callback runs once this returns
    rist_destroy(m_impl->ctx);
#endif
    m_impl.reset();
}

bool RistReceiver::isRunning() const { return m_impl != nullptr; }

int64_t RistReceiver::msSinceData() const {
#ifdef AIRSHOW_HAVE_RIST
    if (!m_impl) return -1;
    const int64_t last = m_impl->lastDataMs;
    return last < 0 ? -1 : nowMs() - last;
#else
    return -1;
#endif
}

} // namespace airshow
