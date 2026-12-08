#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct ssl_ctx_st;
struct ssl_st;

class WsClient {
public:
    WsClient() = default;
    ~WsClient();

    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    // Connects via RFC 6455 WebSocket (supports ws://, wss://, and HTTP 301/302/307/308 redirects).
    bool connect(const std::string& host, int port, const std::string& path, bool useTls, std::string& errOut);

    // Requests an active recv/poll loop to abort cleanly via shutdown().
    void abort();

    // Closes socket and frees TLS resources (must be called after worker thread stops using recvFrame).
    void disconnect();

    bool isConnected() const { return connected.load() && !aborted.load(); }

    // Thread-safe masked text frame transmit.
    bool sendText(const std::string& text);

    // Receives one complete WebSocket frame (reassembles fragments, auto-replies to PING).
    // Returns: 1 = frame received, 0 = timeout (no data yet), -1 = closed / error.
    int recvFrame(uint8_t& opcodeOut, std::vector<uint8_t>& payloadOut, int timeoutMs = 250);

private:
    bool connectTcpAndHandshake(const std::string& host, int port, const std::string& path, bool useTls, int hopsLeft, std::string& errOut);
    bool sendRawFrame(uint8_t opcode, const uint8_t* data, size_t len);
    bool writeAllRaw(const uint8_t* data, size_t len);
    int readSomeRaw(uint8_t* dst, size_t cap, int timeoutMs);
    int readExactRaw(uint8_t* dst, size_t len, int timeoutMs, bool allowZeroOnFirstByte);
    void closeRaw();

    intptr_t sockFd = -1;
    ssl_ctx_st* sslCtx = nullptr;
    ssl_st* ssl = nullptr;
    bool tlsActive = false;

    std::atomic<bool> connected{false};
    std::atomic<bool> aborted{false};

    std::mutex sendMtx;
    std::vector<uint8_t> rxStash;
    size_t rxStashOff = 0;
};
