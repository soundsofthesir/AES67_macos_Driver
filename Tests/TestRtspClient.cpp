//
// TestRtspClient.cpp
// AES67 macOS Driver
// RTSP response parsing (RFC 2326 section 7.1). The response comes from
// whatever answers on the LAN, so a malformed one must fail, not throw or
// allocate what its headers ask for.
//

#include "LongOriginSdp.h"
#include "../NetworkEngine/Discovery/RTSPClient.h"
#include "RtspTestServer.h"

#include <fcntl.h>

#include <chrono>
#include <csignal>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace AES67;
using namespace AES67::RtspTest;

namespace {

int checksPassed = 0;
int checksFailed = 0;

#define CHECK(condition, message)                                              \
    do {                                                                       \
        if (condition) {                                                       \
            ++checksPassed;                                                    \
        } else {                                                               \
            ++checksFailed;                                                    \
            std::cerr << "  FAIL: " << message << " (" << __FILE__ << ":"      \
                      << __LINE__ << ")" << std::endl;                         \
        }                                                                      \
    } while (0)

void testValidResponse() {
    std::cout << "valid DESCRIBE response" << std::endl;
    const auto response = RTSPClient::parseResponse(
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 1\r\n"
        "Content-Type: application/sdp\r\n"
        "Content-Length: 4\r\n"
        "\r\n"
        "v=0\n");
    CHECK(response.has_value(), "a well-formed response should parse");
    if (!response) {
        return;
    }
    CHECK(response->statusCode == 200, "status code should be 200");
    CHECK(response->statusMessage == "OK", "status message should be OK");
    CHECK(response->headers.at("CSeq") == "1", "CSeq header should be 1");
    CHECK(response->headers.at("Content-Type") == "application/sdp", "Content-Type should survive");
    CHECK(response->body == "v=0\n", "body should be the declared length");
    CHECK(response->isSuccess(), "200 is a success");
}

void testLineEndingsAndTrimming() {
    std::cout << "LF line endings and header whitespace" << std::endl;
    const auto response = RTSPClient::parseResponse(
        "RTSP/1.0 200 OK\n"
        "CSeq:\t 42  \n"
        "\n");
    CHECK(response.has_value(), "LF-only responses should parse");
    if (response) {
        CHECK(response->headers.at("CSeq") == "42", "header value should be trimmed");
        CHECK(response->body.empty(), "no body without Content-Length or trailing bytes");
    }
}

void testHeaderWithoutColon() {
    std::cout << "header line without a colon" << std::endl;
    const auto response = RTSPClient::parseResponse(
        "RTSP/1.0 200 OK\r\n"
        "not a header\r\n"
        "Server: test\r\n"
        "\r\n");
    CHECK(response.has_value(), "an unparsable header line should be skipped");
    if (response) {
        CHECK(response->headers.size() == 1, "only the well-formed header should be kept");
        CHECK(response->headers.count("Server") == 1, "Server header should be kept");
    }
}

void testMalformedStatusLines() {
    std::cout << "malformed status lines" << std::endl;
    CHECK(!RTSPClient::parseResponse("").has_value(), "empty input should fail");
    CHECK(!RTSPClient::parseResponse("RTSP/1.0").has_value(), "status line without a code should fail");
    CHECK(!RTSPClient::parseResponse("RTSP/1.0 abc OK\r\n\r\n").has_value(), "non-numeric code should fail");
    CHECK(!RTSPClient::parseResponse("RTSP/1.0 42 OK\r\n\r\n").has_value(), "two-digit code should fail");
    CHECK(!RTSPClient::parseResponse("RTSP/1.0 1000 OK\r\n\r\n").has_value(), "four-digit code should fail");
    CHECK(!RTSPClient::parseResponse("HTTP/1.1 200 OK\r\n\r\n").has_value(), "a non-RTSP protocol should fail");
    CHECK(!RTSPClient::parseResponse("\r\n").has_value(), "a blank first line should fail");
}

void testContentLength() {
    std::cout << "Content-Length from the network" << std::endl;

    // Not a number: std::stoul would throw, so reject it.
    for (const char* value : {"", "abc", "-1", "+4", "1e3", "0x10"}) {
        const std::string text = std::string("RTSP/1.0 200 OK\r\nContent-Length: ") + value + "\r\n\r\nbody";
        CHECK(!RTSPClient::parseResponse(text).has_value(),
              std::string("Content-Length '") + value + "' should be rejected");
    }

    // Optional whitespace around a field value is allowed (RFC 7230 3.2.4).
    const auto padded = RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nContent-Length:  4 \r\n\r\nbody");
    CHECK(padded.has_value() && padded->body == "body", "whitespace around Content-Length should be trimmed");

    // A number, but not one we are willing to allocate for.
    CHECK(!RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nContent-Length: 999999999\r\n\r\n").has_value(),
          "an absurd Content-Length should be rejected");
    CHECK(!RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nContent-Length: 65537\r\n\r\n").has_value(),
          "a body above 64 KiB should be rejected");

    // Fewer bytes than promised: the body must not be padded out to the header.
    const auto truncated = RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nContent-Length: 100\r\n\r\nshort");
    CHECK(!truncated.has_value(), "a truncated body should fail the response");

    // More bytes than promised: the declared body is what the caller gets.
    const auto extra = RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nContent-Length: 4\r\n\r\nbodyEXTRA");
    CHECK(extra.has_value(), "extra bytes after the body should parse");
    if (extra) {
        CHECK(extra->body == "body", "body should stop at Content-Length");
    }

    // Zero length: a body that follows is not part of this response.
    const auto zero = RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nContent-Length: 0\r\n\r\nignored");
    CHECK(zero.has_value(), "a zero Content-Length should parse");
    if (zero) {
        CHECK(zero->body.empty(), "zero Content-Length should give an empty body");
    }
}

void testBinaryBody() {
    std::cout << "body with NUL bytes" << std::endl;
    std::string text = "RTSP/1.0 200 OK\r\nContent-Length: 3\r\n\r\n";
    text.push_back('\0');
    text.push_back('a');
    text.push_back('b');
    const auto response = RTSPClient::parseResponse(text);
    CHECK(response.has_value(), "a binary body should parse");
    if (response) {
        CHECK(response->body.size() == 3, "binary body should keep its length");
        CHECK(response->body[0] == '\0' && response->body[1] == 'a' && response->body[2] == 'b',
              "binary body should keep its bytes");
    }
}

void testNoBody() {
    std::cout << "response without headers" << std::endl;
    const auto response = RTSPClient::parseResponse("RTSP/1.0 454 Session Not Found\r\n");
    CHECK(response.has_value(), "a response with only a status line should parse");
    if (response) {
        CHECK(response->statusCode == 454, "status code should be 454");
        CHECK(!response->isSuccess(), "454 is not a success");
        CHECK(response->statusMessage == "Session Not Found", "status message should be kept");
    }
}

// The Content-Length read off the socket went to std::stoul, so a
// non-numeric or huge one threw out of describe() (#113)
void testContentLengthFromTheServer() {
    std::cout << "#113: a bad Content-Length from the server fails the request, without throwing" << std::endl;
    for (const char* length : {"abc", "99999999999999999999999", "65537", "-1"}) {
        const std::string reply = std::string("RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: ") + length + "\r\n\r\n";
        TestServer server([&](int) { return Reply{{}, {reply}}; });
        CHECK(server.port() != 0, "the test server listens");
        RTSPClient client(server.url());
        client.setTimeout(2000);
        bool threw = false;
        bool described = false;
        try {
            described = client.describe("/stream").has_value();
        } catch (...) {
            threw = true;
        }
        CHECK(!threw, "Content-Length '" << length << "' must not throw");
        CHECK(!described, "Content-Length '" << length << "' fails the request");
    }
}

// Header names are case-insensitive (RFC 2326 section 4.2), but were
// looked up as written, so a lowercase content-length was not read (#125)
void testHeaderNamesInAnyCase() {
    std::cout << "#125: header names are read in any case" << std::endl;
    const auto response = RTSPClient::parseResponse(
        "RTSP/1.0 200 OK\r\n"
        "cseq: 7\r\n"
        "SESSION: 12345678;timeout=60\r\n"
        "content-length: 4\r\n"
        "\r\n"
        "bodyEXTRA");
    CHECK(response.has_value(), "the response should parse");
    if (!response) {
        return;
    }
    CHECK(response->body == "body", "a lowercase content-length should end the body");
    CHECK(response->headers.count("CSeq") == 1 && response->headers.at("CSeq") == "7",
          "cseq should be found as CSeq");
    CHECK(response->headers.count("Session") == 1, "SESSION should be found as Session");

    CHECK(!RTSPClient::parseResponse("RTSP/1.0 200 OK\r\nCONTENT-LENGTH: abc\r\n\r\n").has_value(),
          "an unusable CONTENT-LENGTH should still be rejected");
}

// The body comes after the head, in another packet. A lowercase
// content-length was not seen on the socket either, so the body was not read.
void testLowercaseContentLengthFromTheServer() {
    std::cout << "#125: a body announced by a lowercase content-length is read off the socket" << std::endl;
    TestServer server([](int cseq) {
        const std::string sdp = sdpNamed("Lowercase");
        return Reply{{},
                     {"RTSP/1.0 200 OK\r\ncseq: " + std::to_string(cseq) + "\r\ncontent-length: " +
                          std::to_string(sdp.size()) + "\r\n\r\n",
                      sdp}};
    });
    CHECK(server.port() != 0, "the test server listens");
    RTSPClient client(server.url());
    client.setTimeout(2000);
    const auto session = client.describe("/stream");
    CHECK(session.has_value(), "the description should be read");
    CHECK(session && session->sessionName == "Lowercase", "the description should be the server's");
}

void testLongOriginNumbers() {
    std::cout << "A description with an o= line above 64 bits is read" << std::endl;
    TestServer server([](int cseq) { return Reply{{}, {sdpReply(cseq, TestSupport::longOriginSdp())}}; });
    RTSPClient client(server.url());
    client.setTimeout(2000);
    const auto session = client.describe("/stream");
    CHECK(session && session->sessionIDText == TestSupport::kLongID &&
              session->sessionVersionText == TestSupport::kLongVersion,
          "with every digit");
}

// Whether describe() reads a reply with at least `paddingBytes` of extra headers
bool describeWithPaddedHead(size_t paddingBytes) {
    std::string padding;
    while (padding.size() < paddingBytes) {
        padding += "X-Padding: " + std::string(100, 'x') + "\r\n";
    }
    TestServer server([&](int cseq) {
        const std::string sdp = sdpNamed("Padded");
        return Reply{{},
                     {"RTSP/1.0 200 OK\r\nCSeq: " + std::to_string(cseq) + "\r\n" + padding +
                      "Content-Length: " + std::to_string(sdp.size()) + "\r\n\r\n" + sdp}};
    });
    CHECK(server.port() != 0, "the test server listens");
    RTSPClient client(server.url());
    client.setTimeout(2000);
    return client.describe("/stream").has_value();
}

// Headers were read for as long as the server kept sending them (#125)
void testHeadSizeLimit() {
    std::cout << "#125: a head over 64 KiB fails the request" << std::endl;
    CHECK(describeWithPaddedHead(32u << 10), "a reply with a 32 KiB head should be read");
    CHECK(!describeWithPaddedHead((64u << 10) + 1), "a reply with a head over 64 KiB should be refused");
}

// After a timeout the connection stayed open and CSeq was not checked, so
// the reply to the request that timed out was read as the next one's (#125)
void testLateReplyIsNotTakenForTheNext() {
    std::cout << "#125: a reply that comes after the timeout is not taken as the next request's" << std::endl;
    TestServer server([](int cseq) {
        // The first request is answered after the client has given up on it
        return Reply{std::chrono::milliseconds(cseq == 1 ? 1000 : 0),
                     {describeReply(cseq, "Reply " + std::to_string(cseq))}};
    });
    CHECK(server.port() != 0, "the test server listens");
    RTSPClient client(server.url());
    client.setTimeout(200);
    CHECK(!client.describe("/stream").has_value(), "the first request should time out");
    CHECK(!client.isConnected(), "a request that timed out should drop the connection");

    // By now the late reply has been sent
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    const auto second = client.describe("/stream");
    CHECK(second.has_value(), "the second request should be answered");
    CHECK(second && second->sessionName == "Reply 2", "the second request should get its own reply");
}

void testReplyWithoutItsCSeq() {
    std::cout << "#125: a reply with another request's CSeq, or none, fails the request" << std::endl;
    for (const std::optional<int> replyCSeq : {std::optional<int>(99), std::optional<int>()}) {
        TestServer server([&](int) { return Reply{{}, {describeReply(replyCSeq, "Other")}}; });
        CHECK(server.port() != 0, "the test server listens");
        RTSPClient client(server.url());
        client.setTimeout(2000);
        const std::string label = replyCSeq ? "CSeq 99" : "no CSeq";
        CHECK(!client.describe("/stream").has_value(), "a reply with " << label << " should fail the request");
        CHECK(!client.isConnected(), "a reply with " << label << " should drop the connection");
    }
}

// Each recv() had the whole timeout to itself, so a server that sent a
// little at a time was read for as long as it liked (#379)
void testTimeoutIsForTheWholeRequest() {
    std::cout << "#379: a reply that trickles in is given up on when the timeout is over" << std::endl;
    TestServer server([](int cseq) {
        Reply reply;
        const std::string text = describeReply(cseq, "Slow");
        const size_t step = text.size() / 20;  // 100 ms apart, so about 2 s in all
        for (size_t at = 0; at < text.size(); at += step) reply.parts.push_back(text.substr(at, step));
        return reply;
    });
    CHECK(server.port() != 0, "the test server listens");
    RTSPClient client(server.url());
    client.setTimeout(500);
    CHECK(!client.describe().has_value(), "a reply slower than the timeout should fail the request");
    client.setTimeout(20000);
    CHECK(client.describe().has_value(), "the same reply should be read when there is time for it");
}

// Connecting blocked for as long as the system tries, over a minute on macOS (#379)
void testTimeoutCoversConnecting() {
    std::cout << "#379: a host that never answers the connection is given up on in time" << std::endl;
    // A full queue of connections nobody accepts: further ones get no answer
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
              ::listen(listener, 1) == 0 &&
              ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length) == 0,
          "the silent host listens");
    std::vector<int> queued;
    for (int i = 0; i < 16; ++i) {
        queued.push_back(::socket(AF_INET, SOCK_STREAM, 0));
        ::fcntl(queued.back(), F_SETFL, O_NONBLOCK);
        (void)::connect(queued.back(), reinterpret_cast<sockaddr*>(&address), sizeof(address));
    }
    RTSPClient client("rtsp://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/stream");
    client.setTimeout(300);
    const auto start = std::chrono::steady_clock::now();
    CHECK(!client.describe().has_value(), "no connection, no description");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10), "given up on, not waited out");
    for (const int fd : queued) ::close(fd);
    ::close(listener);
}

// The session outlives the connection, so a failed request keeps it
void testSessionKeptAfterAFailedRequest() {
    std::cout << "a failed request drops the connection but keeps the session" << std::endl;
    TestServer server([](int cseq) {
        const std::string answered = cseq == 1 ? "1\r\nSession: 12345678;timeout=60" : "1";
        return Reply{{}, {"RTSP/1.0 200 OK\r\nCSeq: " + answered + "\r\n\r\n"}};
    });
    CHECK(server.port() != 0, "the test server listens");
    RTSPClient client(server.url());
    client.setTimeout(2000);
    CHECK(client.setup("/stream", 5004), "SETUP should succeed");
    CHECK(client.getSessionID() == "12345678", "the session ID should be read from SETUP");
    CHECK(!client.play("/stream"), "PLAY answered with SETUP's CSeq should fail");
    CHECK(!client.isConnected(), "the failed PLAY should drop the connection");
    CHECK(client.getSessionID() == "12345678", "the session should survive the dropped connection");
}

} // namespace

int main() {
    // The test server writes to connections the client has closed
    std::signal(SIGPIPE, SIG_IGN);

    std::cout << "RTSP response parsing tests" << std::endl;
    std::cout << "===========================" << std::endl;

    testValidResponse();
    testLineEndingsAndTrimming();
    testHeaderWithoutColon();
    testMalformedStatusLines();
    testContentLength();
    testBinaryBody();
    testNoBody();
    testContentLengthFromTheServer();
    testHeaderNamesInAnyCase();
    testLowercaseContentLengthFromTheServer();
    testLongOriginNumbers();
    testHeadSizeLimit();
    testLateReplyIsNotTakenForTheNext();
    testReplyWithoutItsCSeq();
    testTimeoutIsForTheWholeRequest();
    testTimeoutCoversConnecting();
    testSessionKeptAfterAFailedRequest();

    std::cout << std::endl << "Checks passed: " << checksPassed
              << ", failed: " << checksFailed << std::endl;
    return checksFailed == 0 ? 0 : 1;
}
