//
// RtspTestServer.h
// AES67 macOS Driver
// An RTSP or HTTP server on 127.0.0.1 that answers as a test tells it to
//

#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace AES67 {
namespace RtspTest {

// What the test server sends back for one request
struct Reply {
    std::chrono::milliseconds delay{0};  // before the first part
    std::vector<std::string> parts;      // sent 100 ms apart
};

// A server on 127.0.0.1. Each request, on any connection, gets the reply
// `script` gives for the request's CSeq, or for its text.
class TestServer {
public:
    using Script = std::function<Reply(int cseq)>;
    using TextScript = std::function<Reply(const std::string& request)>;

    explicit TestServer(Script script)
        : TestServer(TextScript([script = std::move(script)](const std::string& request) {
              return script(cseqOf(request));
          })) {}
    explicit TestServer(TextScript script) : script_(std::move(script)) {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(address);
        if (listener_ < 0 || ::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(listener_, 4) != 0 ||
            ::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            return;
        }
        port_ = ntohs(address.sin_port);
        acceptor_ = std::thread([this] { acceptConnections(); });
    }
    ~TestServer() {
        running_ = false;
        if (acceptor_.joinable()) acceptor_.join();
        for (auto& connection : connections_) connection.join();
        if (listener_ >= 0) ::close(listener_);
    }
    uint16_t port() const { return port_; }
    std::string url() const { return "rtsp://127.0.0.1:" + std::to_string(port_) + "/stream"; }

private:
    void acceptConnections() {
        while (running_) {
            pollfd waiting{listener_, POLLIN, 0};
            if (::poll(&waiting, 1, 50) <= 0) continue;
            const int connection = ::accept(listener_, nullptr, nullptr);
            if (connection >= 0) connections_.emplace_back([this, connection] { serve(connection); });
        }
    }

    void serve(int connection) {
        std::string pending;
        char buffer[4096];
        while (running_) {
            pollfd waiting{connection, POLLIN, 0};
            const int ready = ::poll(&waiting, 1, 50);
            if (ready < 0) break;
            if (ready == 0) continue;
            const ssize_t n = ::recv(connection, buffer, sizeof(buffer), 0);
            if (n <= 0) break;
            pending.append(buffer, static_cast<size_t>(n));
            for (size_t end; (end = pending.find("\r\n\r\n")) != std::string::npos;) {
                const Reply reply = script_(pending.substr(0, end));
                pending.erase(0, end + 4);
                std::this_thread::sleep_for(reply.delay);
                for (size_t i = 0; i < reply.parts.size(); ++i) {
                    if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    ::send(connection, reply.parts[i].data(), reply.parts[i].size(), 0);
                }
            }
        }
        ::close(connection);
    }

    static int cseqOf(const std::string& request) {
        const size_t at = request.find("CSeq: ");
        return at == std::string::npos ? 0 : std::atoi(request.c_str() + at + 6);
    }

    TextScript script_;
    int listener_{-1};
    uint16_t port_{0};
    std::atomic<bool> running_{true};
    std::thread acceptor_;
    std::vector<std::thread> connections_;  // only the acceptor adds to it
};

// An SDP that SDPParser accepts, named `name`
inline std::string sdpNamed(const std::string& name) {
    return "v=0\r\n"
           "o=- 1 1 IN IP4 127.0.0.1\r\n"
           "s=" + name + "\r\n"
           "c=IN IP4 239.69.1.1/32\r\n"
           "t=0 0\r\n"
           "m=audio 5004 RTP/AVP 96\r\n"
           "a=rtpmap:96 L24/48000/2\r\n";
}

// sdpNamed(name) with a packet time that SDPParser refuses
inline std::string unreadableSdp(const std::string& name) { return sdpNamed(name) + "a=ptime:fast\r\n"; }

// A DESCRIBE reply carrying `sdp`, with a CSeq header if `cseq` is set
inline std::string sdpReply(std::optional<int> cseq, const std::string& sdp) {
    return "RTSP/1.0 200 OK\r\n" + (cseq ? "CSeq: " + std::to_string(*cseq) + "\r\n" : std::string()) +
           "Content-Type: application/sdp\r\nContent-Length: " + std::to_string(sdp.size()) + "\r\n\r\n" + sdp;
}

inline std::string describeReply(std::optional<int> cseq, const std::string& name) {
    return sdpReply(cseq, sdpNamed(name));
}

} // namespace RtspTest
} // namespace AES67
