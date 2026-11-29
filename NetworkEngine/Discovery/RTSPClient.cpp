//
// RTSPClient.cpp
// AES67 macOS Driver - Build #16
// RTSP client implementation for stream control
// RFC 2326 - Real Time Streaming Protocol
//

#include "RTSPClient.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <cstring>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <iterator>
#include <utility>

namespace AES67 {

namespace {

constexpr size_t kMaxBodyBytes = 1u << 20;  // SDP descriptions are kilobytes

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
    request << "CSeq: " << cseq_++ << "\r\n";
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
    ssize_t sent = send(socket_, requestStr.c_str(), requestStr.length(), 0);
    if (sent < 0) {
        std::cerr << "RTSPClient: Failed to send request" << std::endl;
        return std::nullopt;
    }

    // Read response
    auto responseStr = readResponse();
    if (!responseStr) {
        return std::nullopt;
    }

    // Parse response
    auto response = parseResponse(*responseStr);
    if (response) {
        lastResponse_ = *response;
    }

    return response;
}

//
// Parse RTSP response
//
std::optional<RTSPResponse> RTSPClient::parseResponse(const std::string& responseStr) {
    RTSPResponse response;

    std::istringstream stream(responseStr);
    std::string line;

    // Parse status line: RTSP/1.0 200 OK
    if (!std::getline(stream, line)) {
        return std::nullopt;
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
        return std::nullopt;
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

    // Read body if Content-Length is present. The value comes from the other
    // end of the connection: a malformed or absurd length must fail the
    // response, not throw out of the caller or allocate what it asks for.
    auto contentLengthIt = response.headers.find("Content-Length");
    if (contentLengthIt != response.headers.end()) {
        const auto parsedLength = parseNumber<size_t>(contentLengthIt->second);
        if (!parsedLength || *parsedLength > kMaxBodyBytes) {
            return std::nullopt;
        }
        const size_t contentLength = *parsedLength;
        std::string body((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        if (body.size() < contentLength) {
            return std::nullopt;  // truncated: fewer bytes than the header promised
        }
        body.resize(contentLength);
        response.body = std::move(body);
    } else {
        // Read remaining as body
        std::string remaining((std::istreambuf_iterator<char>(stream)),
                             std::istreambuf_iterator<char>());
        response.body = remaining;
    }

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
        std::cerr << "RTSPClient: Failed to resolve host " << host_ << std::endl;
        return false;
    }
    sockaddr_in serverAddr{};
    memcpy(&serverAddr, resolved->ai_addr, sizeof(serverAddr));
    freeaddrinfo(resolved);

    // Create socket
    socket_ = socket(AF_INET, SOCK_STREAM, 0);
    if (socket_ < 0) {
        std::cerr << "RTSPClient: Failed to create socket" << std::endl;
        return false;
    }

    // Set timeout
    struct timeval timeout;
    timeout.tv_sec = timeoutMs_ / 1000;
    timeout.tv_usec = (timeoutMs_ % 1000) * 1000;
    setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    // Connect
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port_);

    if (::connect(socket_, (sockaddr*)&serverAddr, sizeof(serverAddr)) < 0) {
        std::cerr << "RTSPClient: Failed to connect to " << host_ << ":" << port_ << std::endl;
        close(socket_);
        socket_ = -1;
        return false;
    }

    std::cout << "RTSPClient: Connected to " << host_ << ":" << port_ << std::endl;
    return true;
}

//
// Disconnect from server
//
void RTSPClient::disconnect() {
    if (socket_ >= 0) {
        close(socket_);
        socket_ = -1;
    }
    sessionID_.clear();
}

//
// Read response from socket
//
std::optional<std::string> RTSPClient::readResponse() {
    if (socket_ < 0) {
        return std::nullopt;
    }

    std::string response;
    char buffer[4096];
    ssize_t bytesRead;

    // Read until we get end of headers (\r\n\r\n)
    bool headersComplete = false;
    size_t contentLength = 0;

    while (!headersComplete) {
        bytesRead = recv(socket_, buffer, sizeof(buffer) - 1, 0);
        if (bytesRead <= 0) {
            return std::nullopt;
        }

        buffer[bytesRead] = '\0';
        response.append(buffer, bytesRead);

        // Check for end of headers
        size_t headerEnd = response.find("\r\n\r\n");
        if (headerEnd != std::string::npos) {
            headersComplete = true;

            // Extract Content-Length if present
            size_t clPos = response.find("Content-Length:");
            if (clPos != std::string::npos && clPos < headerEnd) {
                size_t clStart = clPos + 15;  // Length of "Content-Length:"
                size_t clEnd = response.find("\r\n", clStart);
                if (clEnd != std::string::npos) {
                    std::string clStr = response.substr(clStart, clEnd - clStart);
                    // Trim whitespace
                    size_t start = clStr.find_first_not_of(" \t");
                    size_t end = clStr.find_last_not_of(" \t");
                    if (start != std::string::npos) {
                        const auto parsed = parseNumber<size_t>(clStr.substr(start, end - start + 1));
                        if (!parsed || *parsed > kMaxBodyBytes) {
                            return std::nullopt;  // parseResponse rejects it too
                        }
                        contentLength = *parsed;
                    }
                }
            }
        }
    }

    // Read body if Content-Length specified
    if (contentLength > 0) {
        size_t bodyStart = response.find("\r\n\r\n") + 4;
        size_t currentBodySize = response.size() - bodyStart;

        while (currentBodySize < contentLength) {
            bytesRead = recv(socket_, buffer, sizeof(buffer) - 1, 0);
            if (bytesRead <= 0) {
                break;
            }
            buffer[bytesRead] = '\0';
            response.append(buffer, bytesRead);
            currentBodySize += bytesRead;
        }
    }

    return response;
}

} // namespace AES67
