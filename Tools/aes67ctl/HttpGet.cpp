#include "HttpGet.h"

#include "../../NetworkEngine/NetworkUtils.h"
#include <arpa/inet.h>
#include <curl/curl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include <memory>

namespace AES67 {
namespace Ctl {

namespace {

constexpr size_t kMaxUrlLength = 2048;
constexpr size_t kMaxHeadBytes = 64u << 10;
/// IS-04 lets a server redirect between the forms of a path with and without
/// a slash at the end
constexpr int kMaxRedirects = 3;

/// One request, as libcurl's callbacks see it
struct Request {
    const std::string& interfaceAddress;
    size_t maxBody;
    size_t headBytes{0};
    bool refused{false};
    HttpReply reply{};
};

bool isLoopback(const std::string& address) { return address.rfind("127.", 0) == 0; }

/// Keep the socket on the interface that has `address`
bool bindToInterface(int socket, const std::string& address) {
#ifdef IP_BOUND_IF
    if (isLoopback(address)) return true;
    for (const auto& [name, ip] : NetworkUtils::getActiveInterfacesWithIPs()) {
        if (ip != address) continue;
        const unsigned int index = if_nametoindex(name.c_str());
        return index != 0 && ::setsockopt(socket, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) == 0;
    }
    return false;
#else
    (void)socket;
    (void)address;
    return true;
#endif
}

/// libcurl calls this with each address it is about to connect to, after any
/// name lookup, so a name can't get past the check
curl_socket_t openSocket(void* context, curlsocktype, curl_sockaddr* address) {
    auto& request = *static_cast<Request*>(context);
    request.refused = true;
    if (address->family != AF_INET) return CURL_SOCKET_BAD;
    const auto ip = ntohl(reinterpret_cast<const sockaddr_in*>(&address->addr)->sin_addr.s_addr);
    const unsigned int first = ip >> 24;
    const bool loopback = first == 127;
    if (first == 0 || first >= 224 || (loopback && !isLoopback(request.interfaceAddress))) return CURL_SOCKET_BAD;
    const int opened = ::socket(address->family, address->socktype, address->protocol);
    if (opened < 0) return CURL_SOCKET_BAD;
    if (!bindToInterface(opened, request.interfaceAddress)) {
        ::close(opened);
        return CURL_SOCKET_BAD;
    }
    request.refused = false;
    return opened;
}

/// Returning less than it was given makes libcurl give up
size_t onBody(char* data, size_t size, size_t count, void* context) {
    auto& request = *static_cast<Request*>(context);
    const size_t bytes = size * count;
    if (bytes > request.maxBody - request.reply.body.size()) return 0;
    request.reply.body.append(data, bytes);
    return bytes;
}

size_t onHeader(char* data, size_t size, size_t count, void* context) {
    static const std::string kPagingSince = "X-Paging-Since:";
    auto& request = *static_cast<Request*>(context);
    const size_t bytes = size * count;
    request.headBytes += bytes;
    if (request.headBytes > kMaxHeadBytes) return 0;
    const std::string line(data, bytes);
    if (strncasecmp(line.c_str(), kPagingSince.c_str(), kPagingSince.size()) == 0) {
        const size_t start = line.find_first_not_of(" \t", kPagingSince.size());
        const size_t end = line.find_last_not_of(" \t\r\n");
        request.reply.pagingSince = start <= end ? line.substr(start, end - start + 1) : "";
    }
    return bytes;
}

std::string problemWith(CURLcode code, const Request& request) {
    if (code == CURLE_OK) {
        const int status = request.reply.status;
        return status >= 200 && status < 300 ? "" : "HTTP " + std::to_string(status);
    }
    if (request.refused) return "its address is not one browse connects to";
    if (code == CURLE_OPERATION_TIMEDOUT) return "no answer in time";
    if (code == CURLE_WRITE_ERROR) return "the answer is too long";
    return curl_easy_strerror(code);
}

/// `next` is set to where a redirect points
HttpReply getOnce(const std::string& url, const std::string& interfaceAddress, size_t maxBody, long milliseconds,
                  std::string& next) {
    static const CURLcode ready = curl_global_init(CURL_GLOBAL_DEFAULT);  // once, before any thread uses libcurl
    Request request{interfaceAddress, maxBody};
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    if (ready != CURLE_OK || !handle) {
        request.reply.problem = "can't start an HTTP request";
        return request.reply;
    }
    CURL* const curl = handle.get();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, milliseconds);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, static_cast<long>(CURL_IPRESOLVE_V4));
#if LIBCURL_VERSION_NUM >= 0x075700
    // Don't wait for a name lookup that is slower than the timeout. An older
    // libcurl than the headers refuses the option, which does no harm.
    curl_easy_setopt(curl, CURLOPT_QUICK_EXIT, 1L);
#endif
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, openSocket);
    curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, &request);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, onBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &request);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, onHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &request);
    const CURLcode code = curl_easy_perform(curl);

    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    request.reply.status = static_cast<int>(status);
    const char* text = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_PRIMARY_IP, &text) == CURLE_OK && text) request.reply.peer = text;
    text = nullptr;
    if (code == CURLE_OK && curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &text) == CURLE_OK && text) next = text;
    request.reply.problem = problemWith(code, request);
    return request.reply;
}

}  // namespace

std::optional<std::string> httpHost(const std::string& url) {
    static const std::string kScheme = "http://";
    static const std::string kDigits = "0123456789";
    static const std::string kHostBytes = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._";
    if (url.size() > kMaxUrlLength || strncasecmp(url.c_str(), kScheme.c_str(), kScheme.size()) != 0) {
        return std::nullopt;
    }
    for (const char c : url) {
        if (c < 0x21 || c > 0x7e) return std::nullopt;
    }
    const size_t end = url.find_first_of("/?#", kScheme.size());
    const std::string authority = url.substr(kScheme.size(), end == std::string::npos ? end : end - kScheme.size());
    const size_t colon = authority.find(':');
    const std::string host = authority.substr(0, colon);
    if (host.empty() || host.find_first_not_of(kHostBytes) != std::string::npos) return std::nullopt;
    if (colon != std::string::npos) {
        const std::string port = authority.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of(kDigits) != std::string::npos) {
            return std::nullopt;
        }
        const int number = std::stoi(port);
        if (number < 1 || number > 65535) return std::nullopt;
    }
    return host;
}

HttpReply httpGet(const std::string& url, const std::string& interfaceAddress, size_t maxBody,
                  std::chrono::steady_clock::time_point deadline) {
    std::string next = url;
    for (int request = 0; request <= kMaxRedirects; ++request) {
        const std::string asked = next;
        next.clear();
        HttpReply reply;
        if (!httpHost(asked)) {
            reply.problem = "its address is not a plain http one";
            return reply;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            reply.problem = "no answer in time";
            return reply;
        }
        reply = getOnce(asked, interfaceAddress, maxBody, static_cast<long>(left.count()), next);
        if (next.empty()) return reply;
    }
    HttpReply reply;
    reply.problem = "too many redirects";
    return reply;
}

}  // namespace Ctl
}  // namespace AES67
