#include "ws_client.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define WS_SHUTDOWN_BOTH SD_BOTH
#define WS_MSG_NOSIGNAL 0
static void wsCloseSocket(intptr_t fd) {
    if (fd >= 0) { ::closesocket((SOCKET)fd); }
}
static int wsPoll(struct pollfd* fds, unsigned long nfds, int timeoutMs) {
    return ::WSAPoll(fds, nfds, timeoutMs);
}
static void wsEnsureInit() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        ::WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}
static bool wsIsWouldBlockOrIntr() {
    int e = ::WSAGetLastError();
    return (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR);
}
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#define WS_SHUTDOWN_BOTH SHUT_RDWR
#define WS_MSG_NOSIGNAL MSG_NOSIGNAL
static void wsCloseSocket(intptr_t fd) {
    if (fd >= 0) { ::close((int)fd); }
}
static int wsPoll(struct pollfd* fds, unsigned long nfds, int timeoutMs) {
    return ::poll(fds, (nfds_t)nfds, timeoutMs);
}
static void wsEnsureInit() {}
static bool wsIsWouldBlockOrIntr() {
    return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
}
#endif

#include <cctype>
#include <cerrno>
#include <cstring>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <sstream>

namespace {
std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = (char)std::tolower((unsigned char)c);
    }
    return s;
}

std::string trimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) { a++; }
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) { b--; }
    return s.substr(a, b - a);
}

bool parseRedirectLocation(const std::string& loc, const std::string& curHost, int curPort, bool curTls,
                           std::string& outHost, int& outPort, std::string& outPath, bool& outTls) {
    std::string s = trimAscii(loc);
    outTls = curTls;
    outHost = curHost;
    outPort = curPort;
    outPath = "/";

    size_t pos = 0;
    if (s.rfind("http://", 0) == 0 || s.rfind("ws://", 0) == 0) {
        outTls = false;
        pos = s.find("://") + 3;
    } else if (s.rfind("https://", 0) == 0 || s.rfind("wss://", 0) == 0) {
        outTls = true;
        pos = s.find("://") + 3;
    } else if (!s.empty() && s[0] == '/') {
        outPath = s;
        return true;
    } else {
        return false;
    }

    size_t slash = s.find('/', pos);
    std::string hostPort = (slash == std::string::npos) ? s.substr(pos) : s.substr(pos, slash - pos);
    outPath = (slash == std::string::npos) ? "/" : s.substr(slash);

    size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos && hostPort.find(']') == std::string::npos) {
        outHost = hostPort.substr(0, colon);
        outPort = std::atoi(hostPort.substr(colon + 1).c_str());
        if (outPort <= 0 || outPort > 65535) { outPort = outTls ? 443 : 80; }
    } else {
        outHost = hostPort;
        outPort = outTls ? 443 : 8073;
    }
    return !outHost.empty();
}
} // namespace

WsClient::~WsClient() {
    disconnect();
}

void WsClient::abort() {
    aborted.store(true);
    intptr_t fd = sockFd;
    if (fd >= 0) {
#ifdef _WIN32
        ::shutdown((SOCKET)fd, WS_SHUTDOWN_BOTH);
#else
        ::shutdown((int)fd, WS_SHUTDOWN_BOTH);
#endif
    }
}

void WsClient::disconnect() {
    aborted.store(true);
    connected.store(false);
    closeRaw();
}

void WsClient::closeRaw() {
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
        ssl = nullptr;
    }
    if (sslCtx) {
        SSL_CTX_free(sslCtx);
        sslCtx = nullptr;
    }
    if (sockFd >= 0) {
#ifdef _WIN32
        ::shutdown((SOCKET)sockFd, WS_SHUTDOWN_BOTH);
#else
        ::shutdown((int)sockFd, WS_SHUTDOWN_BOTH);
#endif
        wsCloseSocket(sockFd);
        sockFd = -1;
    }
    tlsActive = false;
    rxStash.clear();
    rxStashOff = 0;
}

bool WsClient::connect(const std::string& host, int port, const std::string& path, bool useTls, std::string& errOut) {
    wsEnsureInit();
    disconnect();
    aborted.store(false);
    return connectTcpAndHandshake(host, port, path, useTls, 3, errOut);
}

bool WsClient::connectTcpAndHandshake(const std::string& host, int port, const std::string& path, bool useTls, int hopsLeft, std::string& errOut) {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char portStr[16];
    snprintf(portStr, sizeof(portStr), "%d", port);

    struct addrinfo* res = nullptr;
    int gaiErr = ::getaddrinfo(host.c_str(), portStr, &hints, &res);
    if (gaiErr != 0 || !res) {
#ifdef _WIN32
        errOut = std::string("DNS-Fehler: ") + gai_strerrorA(gaiErr);
#else
        errOut = std::string("DNS-Fehler: ") + gai_strerror(gaiErr);
#endif
        return false;
    }

    intptr_t fd = -1;
    for (struct addrinfo* p = res; p && !aborted.load(); p = p->ai_next) {
#ifdef _WIN32
        SOCKET s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) { continue; }
        fd = (intptr_t)s;
        u_long nb = 1;
        ::ioctlsocket(s, FIONBIO, &nb);
        int rc = ::connect(s, p->ai_addr, (int)p->ai_addrlen);
        if (rc == SOCKET_ERROR && !wsIsWouldBlockOrIntr()) {
            wsCloseSocket(fd);
            fd = -1;
            continue;
        }
        if (rc != 0) {
            WSAPOLLFD pfd{s, POLLOUT, 0};
            int pr = wsPoll(&pfd, 1, 5000);
            int soErr = 0;
            socklen_t sl = sizeof(soErr);
            if (pr <= 0 || ::getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soErr, &sl) < 0 || soErr != 0) {
                wsCloseSocket(fd);
                fd = -1;
                continue;
            }
        }
#else
        int s = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s < 0) { continue; }
        fd = s;
        int flags = ::fcntl(s, F_GETFL, 0);
        ::fcntl(s, F_SETFL, flags | O_NONBLOCK);
        int rc = ::connect(s, p->ai_addr, p->ai_addrlen);
        if (rc < 0 && errno != EINPROGRESS) {
            wsCloseSocket(fd);
            fd = -1;
            continue;
        }
        if (rc != 0) {
            struct pollfd pfd{s, POLLOUT, 0};
            int pr = wsPoll(&pfd, 1, 5000);
            int soErr = 0;
            socklen_t sl = sizeof(soErr);
            if (pr <= 0 || ::getsockopt(s, SOL_SOCKET, SO_ERROR, &soErr, &sl) < 0 || soErr != 0) {
                wsCloseSocket(fd);
                fd = -1;
                continue;
            }
        }
#endif
        // Keep socket non-blocking for controlled poll() reads
        break;
    }
    ::freeaddrinfo(res);

    if (fd < 0) {
        errOut = "TCP-Verbindung zu " + host + ":" + std::to_string(port) + " fehlgeschlagen";
        return false;
    }

    sockFd = fd;
    tlsActive = useTls;

    if (useTls) {
        sslCtx = SSL_CTX_new(TLS_client_method());
        if (!sslCtx) {
            errOut = "OpenSSL CTX-Fehler";
            closeRaw();
            return false;
        }
        ssl = SSL_new(sslCtx);
        if (!ssl) {
            errOut = "OpenSSL Session-Fehler";
            closeRaw();
            return false;
        }
        SSL_set_tlsext_host_name(ssl, host.c_str());
        SSL_set_fd(ssl, (int)sockFd);

        while (!aborted.load()) {
            int r = SSL_connect(ssl);
            if (r == 1) { break; }
            int sslErr = SSL_get_error(ssl, r);
            if (sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE) {
                short ev = (sslErr == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
#ifdef _WIN32
                WSAPOLLFD pfd{(SOCKET)sockFd, ev, 0};
#else
                struct pollfd pfd{(int)sockFd, ev, 0};
#endif
                if (wsPoll(&pfd, 1, 5000) <= 0) {
                    errOut = "TLS-Handshake Timeout";
                    closeRaw();
                    return false;
                }
                continue;
            }
            errOut = "TLS-Handshake fehlgeschlagen";
            closeRaw();
            return false;
        }
    }

    uint8_t nonce[16];
    if (RAND_bytes(nonce, sizeof(nonce)) != 1) {
        for (int i = 0; i < 16; i++) { nonce[i] = (uint8_t)(i * 37 + 19); }
    }
    char keyB64[64];
    EVP_EncodeBlock((unsigned char*)keyB64, nonce, sizeof(nonce));

    std::ostringstream req;
    req << "GET " << path << " HTTP/1.1\r\n"
        << "Host: " << host << ":" << port << "\r\n"
        << "Upgrade: websocket\r\n"
        << "Connection: Upgrade\r\n"
        << "Sec-WebSocket-Key: " << keyB64 << "\r\n"
        << "Sec-WebSocket-Version: 13\r\n"
        << "Origin: " << (useTls ? "https://" : "http://") << host << ":" << port << "\r\n"
        << "\r\n";

    std::string reqStr = req.str();
    if (!writeAllRaw((const uint8_t*)reqStr.data(), reqStr.size())) {
        errOut = "WebSocket-Request konnte nicht gesendet werden";
        closeRaw();
        return false;
    }

    std::string headerStr;
    uint8_t tmp[2048];
    size_t hdrEnd = std::string::npos;
    while (!aborted.load()) {
        int n = readSomeRaw(tmp, sizeof(tmp), 5000);
        if (n <= 0) {
            errOut = "Keine WebSocket-Antwort vom Server";
            closeRaw();
            return false;
        }
        headerStr.append((const char*)tmp, (size_t)n);
        hdrEnd = headerStr.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) {
            size_t bodyOff = hdrEnd + 4;
            if (bodyOff < headerStr.size()) {
                rxStash.assign(headerStr.begin() + bodyOff, headerStr.end());
                rxStashOff = 0;
            }
            headerStr.resize(hdrEnd);
            break;
        }
        if (headerStr.size() > 16384) {
            errOut = "HTTP-Header zu gross";
            closeRaw();
            return false;
        }
    }

    if (aborted.load()) {
        errOut = "Abgebrochen";
        closeRaw();
        return false;
    }

    std::istringstream hss(headerStr);
    std::string statusLine;
    std::getline(hss, statusLine);
    int httpCode = 0;
    {
        std::istringstream sls(statusLine);
        std::string httpVer;
        sls >> httpVer >> httpCode;
    }

    if (httpCode == 301 || httpCode == 302 || httpCode == 303 || httpCode == 307 || httpCode == 308) {
        if (hopsLeft <= 0) {
            errOut = "Zu viele HTTP-Redirects";
            closeRaw();
            return false;
        }
        std::string line, location;
        while (std::getline(hss, line)) {
            if (toLowerAscii(line).rfind("location:", 0) == 0) {
                location = trimAscii(line.substr(9));
                break;
            }
        }
        std::string nhost, npath;
        int nport = port;
        bool ntls = useTls;
        if (!location.empty() && parseRedirectLocation(location, host, port, useTls, nhost, nport, npath, ntls)) {
            closeRaw();
            return connectTcpAndHandshake(nhost, nport, npath, ntls, hopsLeft - 1, errOut);
        }
    }

    if (httpCode != 101) {
        errOut = "WebSocket abgelehnt (HTTP " + std::to_string(httpCode) + ")";
        closeRaw();
        return false;
    }

    connected.store(true);
    return true;
}

bool WsClient::writeAllRaw(const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len && !aborted.load()) {
        if (tlsActive) {
            int w = SSL_write(ssl, data + sent, (int)(len - sent));
            if (w > 0) {
                sent += (size_t)w;
                continue;
            }
            int sslErr = SSL_get_error(ssl, w);
            if (sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE) {
                short ev = (sslErr == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
#ifdef _WIN32
                WSAPOLLFD pfd{(SOCKET)sockFd, ev, 0};
#else
                struct pollfd pfd{(int)sockFd, ev, 0};
#endif
                if (wsPoll(&pfd, 1, 3000) <= 0) { return false; }
                continue;
            }
            return false;
        } else {
#ifdef _WIN32
            int w = ::send((SOCKET)sockFd, reinterpret_cast<const char*>(data + sent), (int)(len - sent), 0);
            if (w > 0) {
                sent += (size_t)w;
                continue;
            }
            if (w < 0 && wsIsWouldBlockOrIntr()) {
                WSAPOLLFD pfd{(SOCKET)sockFd, POLLOUT, 0};
                if (wsPoll(&pfd, 1, 3000) <= 0) { return false; }
                continue;
            }
#else
            ssize_t w = ::send((int)sockFd, data + sent, len - sent, MSG_NOSIGNAL);
            if (w > 0) {
                sent += (size_t)w;
                continue;
            }
            if (w < 0 && wsIsWouldBlockOrIntr()) {
                struct pollfd pfd{(int)sockFd, POLLOUT, 0};
                if (wsPoll(&pfd, 1, 3000) <= 0) { return false; }
                continue;
            }
#endif
            return false;
        }
    }
    return sent == len;
}

int WsClient::readSomeRaw(uint8_t* dst, size_t cap, int timeoutMs) {
    if (rxStashOff < rxStash.size()) {
        size_t avail = rxStash.size() - rxStashOff;
        size_t take = std::min(avail, cap);
        std::memcpy(dst, rxStash.data() + rxStashOff, take);
        rxStashOff += take;
        if (rxStashOff >= rxStash.size()) {
            rxStash.clear();
            rxStashOff = 0;
        }
        return (int)take;
    }

    while (!aborted.load()) {
        if (tlsActive && ssl && SSL_pending(ssl) > 0) {
            int r = SSL_read(ssl, dst, (int)cap);
            return (r > 0) ? r : -1;
        }

#ifdef _WIN32
        WSAPOLLFD pfd{(SOCKET)sockFd, POLLIN, 0};
#else
        struct pollfd pfd{(int)sockFd, POLLIN, 0};
#endif
        int pr = wsPoll(&pfd, 1, timeoutMs);
        if (aborted.load()) { return -1; }
        if (pr == 0) { return 0; } // Timeout
        if (pr < 0) {
            if (wsIsWouldBlockOrIntr()) { continue; }
            return -1;
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) { return -1; }

        if (tlsActive) {
            int r = SSL_read(ssl, dst, (int)cap);
            if (r > 0) { return r; }
            int sslErr = SSL_get_error(ssl, r);
            if (sslErr == SSL_ERROR_WANT_READ || sslErr == SSL_ERROR_WANT_WRITE) { continue; }
            return -1;
        } else {
#ifdef _WIN32
            int r = ::recv((SOCKET)sockFd, reinterpret_cast<char*>(dst), (int)cap, 0);
            if (r > 0) { return r; }
            if (r == 0) { return -1; }
            if (wsIsWouldBlockOrIntr()) { continue; }
#else
            ssize_t r = ::recv((int)sockFd, dst, cap, 0);
            if (r > 0) { return (int)r; }
            if (r == 0) { return -1; }
            if (wsIsWouldBlockOrIntr()) { continue; }
#endif
            return -1;
        }
    }
    return -1;
}

int WsClient::readExactRaw(uint8_t* dst, size_t len, int timeoutMs, bool allowZeroOnFirstByte) {
    size_t got = 0;
    while (got < len && !aborted.load()) {
        int r = readSomeRaw(dst + got, len - got, (got == 0) ? timeoutMs : 5000);
        if (r < 0) { return -1; }
        if (r == 0) {
            if (got == 0 && allowZeroOnFirstByte) { return 0; }
            return -1;
        }
        got += (size_t)r;
    }
    return (got == len) ? 1 : -1;
}

bool WsClient::sendRawFrame(uint8_t opcode, const uint8_t* data, size_t len) {
    if (!isConnected()) { return false; }
    std::lock_guard<std::mutex> lk(sendMtx);
    if (!isConnected()) { return false; }

    std::vector<uint8_t> pkt;
    pkt.reserve(14 + len);
    pkt.push_back((uint8_t)(0x80 | (opcode & 0x0F)));

    if (len < 126) {
        pkt.push_back((uint8_t)(0x80 | len));
    } else if (len <= 0xFFFF) {
        pkt.push_back(0x80 | 126);
        pkt.push_back((uint8_t)((len >> 8) & 0xFF));
        pkt.push_back((uint8_t)(len & 0xFF));
    } else {
        pkt.push_back(0x80 | 127);
        for (int s = 56; s >= 0; s -= 8) {
            pkt.push_back((uint8_t)((len >> s) & 0xFF));
        }
    }

    uint8_t mask[4];
    if (RAND_bytes(mask, sizeof(mask)) != 1) {
        mask[0] = 0x5A; mask[1] = 0xA5; mask[2] = 0x3C; mask[3] = 0xC3;
    }
    pkt.insert(pkt.end(), mask, mask + 4);

    size_t off = pkt.size();
    pkt.resize(off + len);
    for (size_t i = 0; i < len; i++) {
        pkt[off + i] = data[i] ^ mask[i & 3];
    }

    bool ok = writeAllRaw(pkt.data(), pkt.size());
    if (!ok) {
        connected.store(false);
    }
    return ok;
}

bool WsClient::sendText(const std::string& text) {
    return sendRawFrame(0x01, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

int WsClient::recvFrame(uint8_t& opcodeOut, std::vector<uint8_t>& payloadOut, int timeoutMs) {
    payloadOut.clear();
    uint8_t assembledOpcode = 0;
    bool inFragment = false;

    while (!aborted.load()) {
        uint8_t hdr[2];
        int hr = readExactRaw(hdr, 2, timeoutMs, !inFragment);
        if (hr <= 0) {
            if (hr < 0) { connected.store(false); }
            return hr;
        }

        bool fin = (hdr[0] & 0x80) != 0;
        uint8_t op = hdr[0] & 0x0F;
        bool masked = (hdr[1] & 0x80) != 0;
        uint64_t plen = hdr[1] & 0x7F;

        if (plen == 126) {
            uint8_t ext[2];
            if (readExactRaw(ext, 2, 5000, false) <= 0) { connected.store(false); return -1; }
            plen = ((uint64_t)ext[0] << 8) | ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (readExactRaw(ext, 8, 5000, false) <= 0) { connected.store(false); return -1; }
            plen = 0;
            for (int i = 0; i < 8; i++) { plen = (plen << 8) | ext[i]; }
        }

        if (plen > 8 * 1024 * 1024) {
            connected.store(false);
            return -1;
        }

        uint8_t maskKey[4] = {0, 0, 0, 0};
        if (masked) {
            if (readExactRaw(maskKey, 4, 5000, false) <= 0) { connected.store(false); return -1; }
        }

        std::vector<uint8_t> frag((size_t)plen);
        if (plen > 0) {
            if (readExactRaw(frag.data(), (size_t)plen, 5000, false) <= 0) { connected.store(false); return -1; }
            if (masked) {
                for (size_t i = 0; i < frag.size(); i++) {
                    frag[i] ^= maskKey[i & 3];
                }
            }
        }

        // Control frames (PING / PONG / CLOSE)
        if (op == 0x08) {
            connected.store(false);
            return -1;
        }
        if (op == 0x09) {
            sendRawFrame(0x0A, frag.data(), frag.size());
            continue;
        }
        if (op == 0x0A) {
            continue;
        }

        if (op != 0x00) {
            assembledOpcode = op;
        }
        payloadOut.insert(payloadOut.end(), frag.begin(), frag.end());

        if (fin) {
            opcodeOut = assembledOpcode;
            return 1;
        }
        inFragment = true;
    }

    return -1;
}
