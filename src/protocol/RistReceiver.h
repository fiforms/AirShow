#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace airshow {

// RIST (VSF TR-06-1 Simple / TR-06-2 Main Profile) receiver on top of librist.
//
// GStreamer's own RIST plugin has no encryption, librist has pre-shared-key AES.
// This class receives the stream (loss recovery, reordering, decryption) and hands
// the payload, normally MPEG-TS, to a callback; MediaPipeline's push source decodes
// it. librist already delivers packets in order after a fixed recovery delay (the
// latency setting), so no further jitter buffer belongs behind it.
//
// All callbacks run on librist threads.
class RistReceiver {
public:
    struct Config {
        bool        listen = true;     // wait for a sender, else connect to host:port
        std::string host;              // caller: server to connect to
        int         port = 0;
        // Simple Profile (TR-06-1) senders need a Simple Profile receiver; it has no
        // encryption. Main Profile (TR-06-2, the default) has pre-shared-key AES.
        bool        simpleProfile = false;
        std::string secret;            // pre-shared key passphrase; empty = unencrypted
        int         aesType = 128;     // 128 or 256, with a secret
        int         latencyMs = 1000;  // recovery buffer: how long lost packets can be recovered
        // Listener only: join this multicast group (IPv4 224.0.0.0/4 or IPv6 ff00::/8)
        // instead of waiting on a unicast address. Multicast has no handshake, so who
        // may send must be decided in onPeerConnecting.
        std::string multicastGroup;
        // Interface (name or local address) to join the group on; empty = the default route
        std::string multicastInterface;
    };
    struct Callbacks {
        // Received payload bytes (valid only during the call)
        std::function<void(const uint8_t* data, size_t size)> onData;
        // A sender connected from this address: return false to refuse it. Optional.
        std::function<bool(const std::string& address)> onPeerConnecting;
        // The connection to the sender was lost
        std::function<void()> onPeerLost;
    };

    RistReceiver();
    ~RistReceiver();
    RistReceiver(const RistReceiver&) = delete;
    RistReceiver& operator=(const RistReceiver&) = delete;

    // False in a build without librist: start() then always fails
    static bool available();

    // Whether text is a multicast group address (IPv4 or IPv6)
    static bool isMulticastAddress(const std::string& text);

    // Error text if config can't be used ("" = fine)
    static std::string validate(const Config& config);

    // False if librist could not start (error in lastError())
    bool start(const Config& config, Callbacks callbacks);
    // Stops receiving and waits for librist's threads: no callback runs after this
    void stop();
    bool isRunning() const;
    // Milliseconds since a payload last arrived; -1 if none has yet. librist reports
    // a sender gone only after seconds of silence, so a caller can watch for a stall.
    int64_t msSinceData() const;
    const std::string& lastError() const { return m_error; }

    struct Impl;  // librist state (public only so librist's C callbacks can name it)

private:
    std::unique_ptr<Impl> m_impl;
    std::string m_error;
};

} // namespace airshow
