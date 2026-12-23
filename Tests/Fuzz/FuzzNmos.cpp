// Fuzzes what aes67ctl browse reads from an NMOS registry or device: the TXT
// record that says how to ask it, its pages of senders with their paging
// header, redirects, the addresses it gives, and the SDPs behind them (#556).
//
// The input is text, in parts with the byte 0x1E between them. The first part
// is the service: "registry" or "device", and then a "key=value" line for each
// TXT record. The others are HTTP responses, in the order they are asked for.
// Splitting the TXT record itself is done by macOS, so that isn't covered.
//
// There is no network and no libcurl. The part of it that HttpGet.cpp uses is
// at the end of this file and hands over the responses.

#include "../../Tools/aes67ctl/HttpGet.h"
#include "../../Tools/aes67ctl/Nmos.h"
#include "FuzzCheck.h"

#include <curl/curl.h>
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace AES67 {
namespace Ctl {

struct NmosStreamsTestAccess {
    using Clock = NmosStreams::Clock;
    static auto readSenders(const MdnsService& mdns, bool registry, Clock::time_point deadline) {
        return NmosStreams::readSenders(NmosStreams::Service{mdns, registry}, mdns.addresses.front(), "192.0.2.10",
                                        deadline);
    }
    static auto describe(const std::string& href, Clock::time_point deadline) {
        return NmosStreams::describe(href, "192.0.2.10", deadline);
    }
};

} // namespace Ctl
} // namespace AES67

namespace {

using AES67::Ctl::NmosStreamsTestAccess;

constexpr char kBetweenParts = '\x1e';
constexpr const char* kServer = "10.0.0.5";
constexpr size_t kBodyPiece = 700;   // libcurl hands over a body in pieces
constexpr size_t kMostDescribed = 8;
// 64 pages, one of them asked for again without a query, each with 3 redirects
constexpr size_t kMostRequests = (64 + 1) * 4;

std::deque<std::string> responses;
size_t requests = 0;

std::deque<std::string> partsOf(const std::string& text) {
    std::deque<std::string> parts;
    size_t start = 0;
    for (size_t end; (end = text.find(kBetweenParts, start)) != std::string::npos; start = end + 1) {
        parts.push_back(text.substr(start, end - start));
    }
    parts.push_back(text.substr(start));
    return parts;
}

/// Text from the network that is printed must not hold control characters
bool isPrintable(const std::string& text) {
    for (size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        const auto next = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0;
        if (byte < 0x20 || byte == 0x7F || (byte == 0xC2 && next >= 0x80 && next <= 0x9F)) return false;
    }
    return true;
}

/// Every address that is asked for, whoever gave it
void checkUrl(const std::string& url) {
    const auto host = AES67::Ctl::httpHost(url);
    FUZZ_CHECK(host && !host->empty(), "asked for an address that isn't plain http");
    constexpr size_t kSchemeLength = 7;
    FUZZ_CHECK(url.compare(kSchemeLength, host->size(), *host) == 0, "the host isn't the one in the address");
    const size_t end = kSchemeLength + host->size();
    FUZZ_CHECK(end == url.size() || std::string(":/?#").find(url[end]) != std::string::npos,
               "the host in the address goes on");
    FUZZ_CHECK(std::all_of(url.begin(), url.end(), [](char c) { return c > ' ' && c <= '~'; }),
               "asked for an address with bytes that aren't printable ASCII");
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    responses = partsOf(std::string(reinterpret_cast<const char*>(data), size));
    requests = 0;

    AES67::Ctl::MdnsService service;
    service.name = "Fuzz";
    service.addresses = {kServer};
    service.port = 8080;
    std::istringstream lines(responses.front());
    responses.pop_front();
    std::string kind;
    std::getline(lines, kind);
    for (std::string line; std::getline(lines, line);) {
        const size_t equals = line.find('=');
        if (equals != std::string::npos) service.txt[line.substr(0, equals)] = line.substr(equals + 1);
    }

    const auto deadline = NmosStreamsTestAccess::Clock::now() + std::chrono::hours(1);
    const auto list = NmosStreamsTestAccess::readSenders(service, kind == "registry", deadline);
    FUZZ_CHECK(requests <= kMostRequests, "a list of senders took too many requests");
    size_t described = 0;
    for (const auto& sender : list.senders) {
        FUZZ_CHECK(!sender.href.empty(), "a sender without an address");
        FUZZ_CHECK(isPrintable(sender.label), "a name with control characters");
        if (described++ >= kMostDescribed) continue;
        const auto description = NmosStreamsTestAccess::describe(sender.href, deadline);
        FUZZ_CHECK(!description.session || (description.problem.empty() && description.session->sourceAddress == kServer),
                   "a stream that also has a problem, or is from nowhere");
    }
    return 0;
}

// libcurl's place, with one request at a time

#undef curl_easy_setopt
#undef curl_easy_getinfo

namespace {

struct Transfer {
    std::string url;
    curl_write_callback onHeader{nullptr};
    curl_write_callback onBody{nullptr};
    void* headerContext{nullptr};
    void* bodyContext{nullptr};
    long status{0};
    std::string redirect;
};
Transfer transfer;

/// The digits after the first space, as in "HTTP/1.1 200 OK"
long statusOf(const std::string& line) {
    const size_t space = line.find(' ');
    long status = 0;
    for (size_t i = 1; space != std::string::npos && i <= 3 && space + i < line.size(); ++i) {
        const char c = line[space + i];
        if (c < '0' || c > '9') break;
        status = status * 10 + (c - '0');
    }
    return status;
}

/// Hands over `text` as libcurl does. False if the callback gives up.
bool handOver(curl_write_callback callback, void* context, std::string text) {
    return callback(text.data(), 1, text.size(), context) == text.size();
}

} // namespace

// curl.h declares the two functions with an enum before the "...", and libcurl's
// own ones call va_start with it too. Clang warns because an enum is promoted
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wvarargs"

extern "C" {

CURLcode curl_global_init(long) { return CURLE_OK; }

CURL* curl_easy_init(void) {
    transfer = Transfer{};
    return reinterpret_cast<CURL*>(&transfer);
}

void curl_easy_cleanup(CURL*) {}

const char* curl_easy_strerror(CURLcode) { return "failed"; }

CURLcode curl_easy_setopt(CURL*, CURLoption option, ...) {
    va_list value;
    va_start(value, option);
    if (option == CURLOPT_URL) transfer.url = va_arg(value, const char*);
    if (option == CURLOPT_HEADERFUNCTION) transfer.onHeader = va_arg(value, curl_write_callback);
    if (option == CURLOPT_HEADERDATA) transfer.headerContext = va_arg(value, void*);
    if (option == CURLOPT_WRITEFUNCTION) transfer.onBody = va_arg(value, curl_write_callback);
    if (option == CURLOPT_WRITEDATA) transfer.bodyContext = va_arg(value, void*);
    va_end(value);
    return CURLE_OK;
}

CURLcode curl_easy_perform(CURL*) {
    static const std::string kLocation = "Location: ";
    ++requests;
    checkUrl(transfer.url);
    if (responses.empty()) return CURLE_COULDNT_CONNECT;
    const std::string response = std::move(responses.front());
    responses.pop_front();

    size_t at = 0;
    for (bool isFirst = true; at < response.size(); isFirst = false) {
        const size_t end = std::min(response.find('\n', at), response.size() - 1) + 1;
        const std::string line = response.substr(at, end - at);
        at = end;
        if (isFirst) transfer.status = statusOf(line);
        if (!handOver(transfer.onHeader, transfer.headerContext, line)) return CURLE_WRITE_ERROR;
        if (line == "\n" || line == "\r\n") break;
        if (transfer.status / 100 == 3 && line.compare(0, kLocation.size(), kLocation) == 0) {
            transfer.redirect = line.substr(kLocation.size(), line.find_last_not_of("\r\n") + 1 - kLocation.size());
        }
    }
    for (; at < response.size(); at += kBodyPiece) {
        if (!handOver(transfer.onBody, transfer.bodyContext, response.substr(at, kBodyPiece))) return CURLE_WRITE_ERROR;
    }
    return CURLE_OK;
}

CURLcode curl_easy_getinfo(CURL*, CURLINFO info, ...) {
    va_list value;
    va_start(value, info);
    if (info == CURLINFO_RESPONSE_CODE) *va_arg(value, long*) = transfer.status;
    if (info == CURLINFO_PRIMARY_IP) *va_arg(value, const char**) = kServer;
    if (info == CURLINFO_REDIRECT_URL) {
        *va_arg(value, const char**) = transfer.redirect.empty() ? nullptr : transfer.redirect.c_str();
    }
    va_end(value);
    return CURLE_OK;
}

} // extern "C"

#pragma clang diagnostic pop
