#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using EmuSocket = SOCKET;
static constexpr EmuSocket kInvalidSock = INVALID_SOCKET;
static inline void closeSock(EmuSocket s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using EmuSocket = int;
static constexpr EmuSocket kInvalidSock = -1;
static inline void closeSock(EmuSocket s) { ::close(s); }
#endif

namespace {
int waitSocketRaw(EmuSocket s, bool wantRead, bool wantWrite, int realMs) {
    fd_set rfds, wfds, efds;
    FD_ZERO(&rfds); FD_ZERO(&wfds); FD_ZERO(&efds);
    if (wantRead) FD_SET(s, &rfds);
    if (wantWrite) FD_SET(s, &wfds);
    FD_SET(s, &efds);
    struct timeval tv{};
    tv.tv_sec = realMs / 1000;
    tv.tv_usec = (realMs % 1000) * 1000;
    int nfds = 0;
#ifndef _WIN32
    nfds = s + 1;
#endif
    return ::select(nfds, wantRead ? &rfds : nullptr, wantWrite ? &wfds : nullptr, &efds, &tv);
}
} // namespace

#include "http_client.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace emu {

namespace {

bool setNonBlocking(EmuSocket s) {
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

bool sockInProgress() {
#ifdef _WIN32
    int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
    return errno == EINPROGRESS || errno == EWOULDBLOCK || errno == EAGAIN;
#endif
}

bool sockWouldBlock() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR;
#endif
}

struct ParsedUrl { std::string host, path; uint16_t port = 80; };

bool parseHttpUrl(const std::string& url, ParsedUrl& out) {
    if (url.rfind("http://", 0) != 0) return false;
    size_t ps = url.find('/', 7);
    std::string auth = ps == std::string::npos ? url.substr(7) : url.substr(7, ps - 7);
    out.path = ps == std::string::npos ? "/" : url.substr(ps);
    if (auth.empty()) return false;
    if (auth.front() == '[') {
        size_t cl = auth.find(']');
        if (cl == std::string::npos) return false;
        out.host = auth.substr(1, cl - 1);
        if (cl + 1 < auth.size() && auth[cl + 1] == ':') out.port = static_cast<uint16_t>(std::atoi(auth.c_str() + cl + 2));
    } else if (size_t col = auth.rfind(':'); col != std::string::npos) {
        out.host = auth.substr(0, col);
        out.port = static_cast<uint16_t>(std::atoi(auth.c_str() + col + 1));
    } else {
        out.host = auth;
    }
    return !out.host.empty() && out.port > 0;
}

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool sendAll(EmuSocket s, WiFiClient* client, const char* data, size_t len, uint32_t timeoutMs) {
    size_t sent = 0;
    const uint32_t t0 = millis();
    while (sent < len) {
        if ((client && !client->connected()) || uint32_t(millis() - t0) >= timeoutMs) return false;
        int n = ::send(s, data + sent, static_cast<int>(len - sent), 0);
        if (n > 0) { sent += static_cast<size_t>(n); continue; }
        if (n == 0 || !sockWouldBlock()) return false;
        int r = waitSocketRaw(s, false, true, 10);
        if (r < 0) return false;
        if (r == 0) vTaskDelay(10);
    }
    return true;
}

} // namespace

SocketHttpTransport::SocketHttpTransport(std::string allowedRemoteHost, uint32_t uploadBytesPerSec)
    : allowedRemoteHost_(std::move(allowedRemoteHost)),
      uploadBytesPerSec_(uploadBytesPerSec ? uploadBytesPerSec : 50000) {
#ifdef _WIN32
    WSADATA wsa{};
    wsaInitialized_ = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#else
    wsaInitialized_ = true;
#endif
}

SocketHttpTransport::~SocketHttpTransport() {
#ifdef _WIN32
    if (wsaInitialized_) WSACleanup();
#endif
}

bool SocketHttpTransport::isHostAllowed(const std::string& host) const {
    std::string h = toLower(host);
    if (h == "127.0.0.1" || h == "localhost" || h == "::1") return true;
    return !allowedRemoteHost_.empty() && h == toLower(allowedRemoteHost_);
}

int SocketHttpTransport::getSize(HTTPClient& http) { return http.responseSize; }
void SocketHttpTransport::end(HTTPClient& http) { if (http.client) http.client->stop(); }

int SocketHttpTransport::sendRequest(HTTPClient& http, const char* method, Stream* body, size_t size) {
    if (!wsaInitialized_ || !http.client) return -1;
    WiFiClient* client = http.client;
    client->response.clear(); client->position = 0; client->open = true;
    http.responseSize = -1;
    if (!client->connected()) return -1;

    ParsedUrl u;
    if (!parseHttpUrl(http.url, u)) return -1;
    if (!isHostAllowed(u.host)) {
        std::fprintf(stderr, "HTTP blocked non-loopback host: %s (use --allow-remote %s)\n",
                     u.host.c_str(), u.host.c_str());
        return -1;
    }

    struct addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM;
    std::string portStr = std::to_string(u.port);
    if (getaddrinfo(u.host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) return -1;

    EmuSocket sock = kInvalidSock;
    auto fail = [&](int code) {
        if (sock != kInvalidSock) closeSock(sock);
        client->open = false;
        return code;
    };

    const uint32_t connectStart = millis();
    bool connected = false;
    for (auto* ai = res; ai && !connected; ai = ai->ai_next) {
        sock = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock == kInvalidSock) continue;
        setNonBlocking(sock);
        int rc = ::connect(sock, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (rc == 0) { connected = true; break; }
        if (sockInProgress()) {
            while (client->connected() && uint32_t(millis() - connectStart) < http.connectTimeout) {
                int sel = waitSocketRaw(sock, false, true, 20);
                if (sel < 0) break;
                if (sel == 0) { vTaskDelay(20); continue; }
                int err = 0; socklen_t errLen = sizeof(err);
                if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &errLen) == 0 && err == 0) {
                    connected = true;
                }
                break;
            }
        }
        if (!connected) { closeSock(sock); sock = kInvalidSock; }
    }
    freeaddrinfo(res);
    if (!connected) return fail(-1);

    vTaskDelay(5);
    if (!client->connected()) return fail(-1);

    std::string req = std::string(method ? method : "POST") + " " + u.path + " HTTP/1.1\r\n" +
                      "Host: " + u.host + ":" + portStr + "\r\nConnection: close\r\n" +
                      "Content-Length: " + std::to_string(size) + "\r\n";
    for (const auto& kv : http.headers) req += kv.first + ": " + kv.second + "\r\n";
    req += "\r\n";
    if (!sendAll(sock, client, req.data(), req.size(), http.readTimeout)) return fail(-2);

    size_t sentBytes = 0;
    double msRem = 0.0;
    char buf[1436];
    while (body && sentBytes < size) {
        int avail = body->available();
        if (avail < 0 || !client->connected()) return fail(-3);
        if (avail == 0) break;
        size_t n = body->readBytes(buf, std::min(sizeof(buf), size - sentBytes));
        if (n == 0) break;
        if (!sendAll(sock, client, buf, n, http.readTimeout)) return fail(-3);
        sentBytes += n;
        double ms = (double(n) * 1000.0) / double(uploadBytesPerSec_) + msRem;
        uint32_t ticks = static_cast<uint32_t>(ms);
        msRem = ms - double(ticks);
        vTaskDelay(ticks > 0 ? ticks : 1);
    }
    if ((body && body->available() < 0) || sentBytes != size || !client->connected()) return fail(-3);

    std::string rawResp;
    size_t headerEnd = std::string::npos;
    const uint32_t replyStart = millis();
    bool eof = false;
    while (headerEnd == std::string::npos && !eof) {
        if (!client->connected() || uint32_t(millis() - replyStart) >= http.readTimeout) return fail(-11);
        int sel = waitSocketRaw(sock, true, false, 50);
        if (sel < 0) return fail(-11);
        if (sel == 0) { vTaskDelay(50); continue; }
        char rbuf[1024];
        int n = ::recv(sock, rbuf, sizeof(rbuf), 0);
        if (n > 0) {
            rawResp.append(rbuf, static_cast<size_t>(n));
            headerEnd = rawResp.find("\r\n\r\n");
            if (rawResp.size() > 32768 && headerEnd == std::string::npos) return fail(-4);
        } else if (n == 0) eof = true;
        else if (!sockWouldBlock()) return fail(-11);
    }
    if (headerEnd == std::string::npos) return fail(-11);

    std::string hdrs = rawResp.substr(0, headerEnd);
    size_t eol = hdrs.find("\r\n");
    std::string statusLine = eol == std::string::npos ? hdrs : hdrs.substr(0, eol);
    int httpCode = -4;
    if (statusLine.rfind("HTTP/", 0) == 0) {
        if (size_t sp = statusLine.find(' '); sp != std::string::npos) httpCode = std::atoi(statusLine.c_str() + sp + 1);
    }
    if (httpCode <= 0) return fail(-4);

    int contentLen = -1;
    bool chunked = false;
    for (size_t pos = eol == std::string::npos ? hdrs.size() : eol + 2; pos < hdrs.size(); ) {
        size_t nxt = hdrs.find("\r\n", pos);
        std::string hline = nxt == std::string::npos ? hdrs.substr(pos) : hdrs.substr(pos, nxt - pos);
        if (size_t col = hline.find(':'); col != std::string::npos) {
            std::string name = toLower(hline.substr(0, col));
            std::string val = hline.substr(col + 1);
            size_t vs = val.find_first_not_of(" \t");
            val = vs == std::string::npos ? "" : val.substr(vs);
            if (name == "content-length") contentLen = std::atoi(val.c_str());
            else if (name == "transfer-encoding" && toLower(val).find("chunked") != std::string::npos) chunked = true;
        }
        if (nxt == std::string::npos) break;
        pos = nxt + 2;
    }

    http.responseSize = chunked ? -1 : contentLen;
    std::string respBody = rawResp.substr(headerEnd + 4);
    size_t wantBody = contentLen >= 0 ? std::min(static_cast<size_t>(contentLen), size_t(16384)) : 0;
    while (!eof && contentLen > 0 && respBody.size() < wantBody) {
        if (!client->connected() || uint32_t(millis() - replyStart) >= http.readTimeout) break;
        int sel = waitSocketRaw(sock, true, false, 50);
        if (sel < 0) break;
        if (sel == 0) { vTaskDelay(50); continue; }
        char rbuf[1024];
        int n = ::recv(sock, rbuf, static_cast<int>(std::min(sizeof(rbuf), wantBody - respBody.size())), 0);
        if (n > 0) respBody.append(rbuf, static_cast<size_t>(n));
        else if (n == 0) eof = true;
        else if (!sockWouldBlock()) break;
    }

    closeSock(sock);
    vTaskDelay(10);
    client->response = std::move(respBody);
    client->position = 0;
    client->nextByte = g_millis;
    client->open = true;
    return httpCode;
}

} // namespace emu
