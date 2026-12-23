//
// RTSPClient.cpp
// AES67 macOS Driver - Build #16
// RTSP client implementation for stream control
// RFC 2326 - Real Time Streaming Protocol
//

#include "RTSPClient.h"
#include "../NetworkUtils.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <cstring>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <iterator>
#include <utility>

namespace AES67 {

namespace {

constexpr size_t kMaxBodyBytes = 64u << 10;  // SDP descriptions are kilobytes
constexpr size_t kMaxHeadBytes = 64u << 10;  // the status line and headers

// The whole of `text` as a decimal number, or nothing. Values come from the
// server, so this never throws (#113).
template <typename Number>
std::optional<Number> parseNumber(const std::string& text) {
    Number value{};
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end || text.empty()) {
        return std::nullopt;
    }
    return value;
}

} // namespace

//
// Constructor
//
RTSPClient::RTSPClient(const std::string& url)
    : url_(url)
{
    parseURL(url, host_, port_, basePath_);
}

//
// Destructor
//
RTSPClient::~RTSPClient() {
    disconnect();
}

//
// DESCRIBE: Get SDP description
//
std::optional<SDPSession> RTSPClient::describe(const std::string& path) {
    if (!connect()) {
        return std::nullopt;
    }

    std::map<std::string, std::string> headers;
    headers["Accept"] = "application/sdp";

    auto response = sendRequest("DESCRIBE", path, headers);
    if (!response || !response->isSuccess()) {
        return std::nullopt;
    }

    // Parse SDP from body
    return SDPParser::parseString(response->body);
}

//
// SETUP: Setup stream transport
//
bool RTSPClient::setup(const std::string& path, uint16_t clientPort) {
    if (!connect()) {
        return false;
    }

    std::map<std::string, std::string> headers;
    std::ostringstream transport;
    transport << "RTP/AVP;unicast;client_port=" << clientPort << "-" << (clientPort + 1);
    headers["Transport"] = transport.str();

    auto response = sendRequest("SETUP", path, headers);
    if (!response || !response->isSuccess()) {
        return false;
    }

    // Extract session ID from response
    auto sessionIt = response->headers.find("Session");
    if (sessionIt != response->headers.end()) {
        sessionID_ = sessionIt->second;
        // Remove timeout parameter if present
        size_t semicolon = sessionID_.find(';');
        if (semicolon != std::string::npos) {
            sessionID_ = sessionID_.substr(0, semicolon);
        }
    }

    return true;
}

//
// PLAY: Start playback
//
bool RTSPClient::play(const std::string& path) {
    if (!connect() || sessionID_.empty()) {
        return false;
    }

    std::map<std::string, std::string> headers;
    headers["Session"] = sessionID_;
    headers["Range"] = "npt=0.000-";  // Play from beginning

    auto response = sendRequest("PLAY", path, headers);
    return response && response->isSuccess();
}

//
// PAUSE: Pause playback
//
bool RTSPClient::pause(const std::string& path) {
    if (!connect() || sessionID_.empty()) {
        return false;
    }

    std::map<std::string, std::string> headers;
    headers["Session"] = sessionID_;

    auto response = sendRequest("PAUSE", path, headers);
    return response && response->isSuccess();
}

//
// TEARDOWN: Tear down stream
//
bool RTSPClient::teardown(const std::string& path) {
    if (!connect() || sessionID_.empty()) {
        return false;
    }

    std::map<std::string, std::string> headers;
    headers["Session"] = sessionID_;

    auto response = sendRequest("TEARDOWN", path, headers);
    sessionID_.clear();

    return response && response->isSuccess();
}

//
// Send RTSP request
//
std::optional<RTSPResponse> RTSPClient::sendRequest(
    const std::string& method,
    const std::string& path,
    const std::map<std::string, std::string>& headers,
    const std::string& body)
{
    if (socket_ < 0) {
        return std::nullopt;
    }

    // Build request
    std::ostringstream request;
    request << method << " ";

    // Use full URL for DESCRIBE, path for others
    if (method == "DESCRIBE") {
        request << url_;
    } else {
        request << path;
    }

    request << " RTSP/1.0\r\n";
    const int cseq = cseq_++;
    request << "CSeq: " << cseq << "\r\n";
    request << "User-Agent: " << userAgent_ << "\r\n";

    // Add custom headers
    for (const auto& [key, value] : headers) {
        request << key << ": " << value << "\r\n";
    }

    // Add content length if body present
    if (!body.empty()) {
        request << "Content-Length: " << body.length() << "\r\n";
        request << "Content-Type: application/sdp\r\n";
    }

    request << "\r\n";

    // Add body
    if (!body.empty()) {
        request << body;
    }

    std::string requestStr = request.str();

    // Send request
    if (!sendAll(requestStr)) {
        closeSocket();
        return std::nullopt;
    }

    // Read and parse the response. Every response carries the CSeq of its
    // request (RFC 2326 section 12.17); one that doesn't answers another.
    auto responseStr = readResponse();
    auto response = responseStr ? parseResponse(*responseStr) : std::nullopt;
    if (response) {
        const auto it = response->headers.find("CSeq");
        if (it == response->headers.end() || parseNumber<int>(it->second) != cseq) {
            response.reset();
        }
    }

    // After a failure the connection is out of step: a reply that comes
    // after the timeout would be read as the answer to the next request
    if (!response) {
        closeSocket();
        return std::nullopt;
    }

    lastResponse_ = *response;
    return response;
}

namespace {

// Where the status line and headers end in `text`: just past the blank line
// after them, or npos if it has not arrived yet. Lines may end in CRLF or LF.
size_t endOfHead(const std::string& text) {
    for (size_t i = text.find('\n'); i != std::string::npos; i = text.find('\n', i + 1)) {
        if (i + 1 < text.size() && text[i + 1] == '\n') {
            return i + 2;
        }
        if (i + 2 < text.size() && text[i + 1] == '\r' && text[i + 2] == '\n') {
            return i + 3;
        }
    }
    return std::string::npos;
}

// Reads the status line and headers from `stream` into `response`, leaving
// the stream at the body. False if the status line is not an RTSP one.
bool parseHead(std::istream& stream, RTSPResponse& response) {
    std::string line;

    // Parse status line: RTSP/1.0 200 OK
    if (!std::getline(stream, line)) {
        return false;
    }

    // Remove \r if present
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }

    std::istringstream statusLine(line);
    std::string protocol;
    if (!(statusLine >> protocol >> response.statusCode) ||
        protocol.rfind("RTSP/", 0) != 0 ||
        response.statusCode < 100 || response.statusCode > 999) {
        return false;
    }
    std::getline(statusLine, response.statusMessage);

    // Trim leading space from message
    if (!response.statusMessage.empty() && response.statusMessage[0] == ' ') {
        response.statusMessage = response.statusMessage.substr(1);
    }

    // Parse headers
    while (std::getline(stream, line) && line != "\r" && !line.empty()) {
        // Remove \r if present
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = line.substr(0, colon);
            std::string value = line.substr(colon + 1);

            // Trim leading/trailing whitespace from value
            size_t start = value.find_first_not_of(" \t");
            size_t end = value.find_last_not_of(" \t");
            if (start != std::string::npos) {
                value = value.substr(start, end - start + 1);
            }

            response.headers[key] = value;
        }
    }
    return true;
}

// The body length a response head gives: 0 without Content-Length, nothing
// if the value is not a number or is more than we will read. The value comes
// from the other end of the connection: a malformed or absurd length must
// fail the response, not throw out of the caller or allocate what it asks for.
std::optional<size_t> declaredBodyLength(const RTSPResponse& head) {
    const auto it = head.headers.find("Content-Length");
    if (it == head.headers.end()) {
        return size_t{0};
    }
    const auto length = parseNumber<size_t>(it->second);
    if (!length || *length > kMaxBodyBytes) {
        return std::nullopt;
    }
    return length;
}

} // namespace

//
// Parse RTSP response
//
std::optional<RTSPResponse> RTSPClient::parseResponse(const std::string& responseStr) {
    RTSPResponse response;
    std::istringstream stream(responseStr);
    if (!parseHead(stream, response)) {
        return std::nullopt;
    }

    const auto contentLength = declaredBodyLength(response);
    if (!contentLength) {
        return std::nullopt;
    }
    std::string body((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    // Without Content-Length the rest is the body
    if (response.headers.count("Content-Length") != 0) {
        if (body.size() < *contentLength) {
            return std::nullopt;  // truncated: fewer bytes than the header promised
        }
        body.resize(*contentLength);
    }
    response.body = std::move(body);
    return response;
}

//
// Parse URL
//
bool RTSPClient::parseURL(const std::string& url, std::string& host, uint16_t& port, std::string& path) {
    // Expected format: rtsp://host:port/path or rtsp://host/path

    // Check for rtsp:// prefix
    const std::string prefix = "rtsp://";
    if (url.find(prefix) != 0) {
        return false;
    }

    size_t hostStart = prefix.length();
    size_t pathStart = url.find('/', hostStart);

    std::string hostPort;
    if (pathStart != std::string::npos) {
        hostPort = url.substr(hostStart, pathStart - hostStart);
        path = url.substr(pathStart);
    } else {
        hostPort = url.substr(hostStart);
        path = "/";
    }

    // Parse host:port
    size_t colon = hostPort.find(':');
    if (colon != std::string::npos) {
        const std::string portText = hostPort.substr(colon + 1);
        const auto parsedPort = parseNumber<uint16_t>(portText);
        if (!parsedPort) {
            return false;
        }
        host = hostPort.substr(0, colon);
        port = *parsedPort;
    } else {
        host = hostPort;
        port = 554;  // Default RTSP port
    }

    return true;
}

//
// Connect to server
//
bool RTSPClient::connect() {
    deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs_);
    if (socket_ >= 0) {
        return true;  // Already connected
    }

    // Resolve hostname
    // getaddrinfo, not gethostbyname: the hostent macOS returns has a
    // misaligned address list (UBSan reports reading it)
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* resolved = nullptr;
    if (getaddrinfo(host_.c_str(), nullptr, &hints, &resolved) != 0 || !resolved) {
        return false;
    }
    sockaddr_in serverAddr{};
    memcpy(&serverAddr, resolved->ai_addr, sizeof(serverAddr));
    freeaddrinfo(resolved);

    // Create socket
    socket_ = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_ < 0) {
        return false;
    }

    if (!interfaceAddress_.empty() && !NetworkUtils::bindToInterfaceWithAddress(socket_, interfaceAddress_)) {
        closeSocket();
        return false;
    }

    // Never block: every wait is in waitFor(), which keeps to the deadline.
    // macOS has no timeout for connecting, and one for each recv() lets a
    // server that sends a byte at a time go on for hours.
    if (fcntl(socket_, F_SETFL, O_NONBLOCK) < 0) {
        closeSocket();
        return false;
    }
#ifdef SO_NOSIGPIPE
    // A server that hangs up must fail the request, not end the program
    const int on = 1;
    setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif

    // Connect
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port_);

    if (::connect(socket_, (sockaddr*)&serverAddr, sizeof(serverAddr)) < 0) {
        int error = errno;
        if (error == EINPROGRESS && waitFor(POLLOUT)) {
            socklen_t length = sizeof(error);
            if (getsockopt(socket_, SOL_SOCKET, SO_ERROR, &error, &length) < 0) {
                error = errno;
            }
        }
        if (error != 0) {
            closeSocket();
            return false;
        }
    }
    return true;
}

//
// Disconnect from server
//
void RTSPClient::disconnect() {
    closeSocket();
    sessionID_.clear();
}

void RTSPClient::closeSocket() {
    if (socket_ >= 0) {
        close(socket_);
        socket_ = -1;
    }
}

bool RTSPClient::waitFor(short events) const {
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline_ - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            return false;
        }
        pollfd waiting{socket_, events, 0};
        const int ready = ::poll(&waiting, 1, static_cast<int>(left.count()));
        if (ready > 0) {
            return true;
        }
        if (ready < 0 && errno != EINTR) {
            return false;
        }
    }
}

bool RTSPClient::sendAll(const std::string& text) {
#ifdef SO_NOSIGPIPE
    constexpr int kFlags = 0;  // connect() set it on the socket
#else
    constexpr int kFlags = MSG_NOSIGNAL;
#endif
    size_t done = 0;
    while (done < text.size()) {
        if (!waitFor(POLLOUT)) {
            return false;
        }
        const ssize_t sent = ::send(socket_, text.data() + done, text.size() - done, kFlags);
        if (sent > 0) {
            done += static_cast<size_t>(sent);
        } else if (sent == 0 || (errno != EINTR && errno != EAGAIN)) {
            return false;
        }
    }
    return true;
}

bool RTSPClient::receiveMore(std::string& text) {
    char buffer[4096];
    while (waitFor(POLLIN)) {
        const ssize_t bytesRead = ::recv(socket_, buffer, sizeof(buffer), 0);
        if (bytesRead > 0) {
            text.append(buffer, static_cast<size_t>(bytesRead));
            return true;
        }
        if (bytesRead == 0 || (errno != EINTR && errno != EAGAIN)) {
            return false;
        }
    }
    return false;
}

//
// Read response from socket
//
std::optional<std::string> RTSPClient::readResponse() {
    if (socket_ < 0) {
        return std::nullopt;
    }

    std::string response;

    // Read the status line and headers, up to the blank line after them. A
    // server that never ends them would otherwise fill memory.
    size_t headEnd = std::string::npos;
    while ((headEnd = endOfHead(response)) == std::string::npos) {
        if (response.size() > kMaxHeadBytes) {
            return std::nullopt;
        }
        if (!receiveMore(response)) {
            return std::nullopt;
        }
    }
    if (headEnd > kMaxHeadBytes) {
        return std::nullopt;
    }

    // The headers are parsed as parseResponse parses them, so a
    // Content-Length in any case is read
    RTSPResponse head;
    std::istringstream headStream(response.substr(0, headEnd));
    if (!parseHead(headStream, head)) {
        return std::nullopt;
    }
    const auto contentLength = declaredBodyLength(head);
    if (!contentLength) {
        return std::nullopt;  // parseResponse rejects it too
    }

    // Read the body
    while (response.size() - headEnd < *contentLength) {
        if (!receiveMore(response)) {
            return std::nullopt;
        }
    }

    return response;
}

} // namespace AES67
