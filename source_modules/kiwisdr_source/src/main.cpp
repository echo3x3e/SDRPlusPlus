#include "ws_client.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <gui/colormaps.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <config.h>
#include <utils/flog.h>
#include <utils/opengl_include_code.h>
#include <radio_interface.h>

#include <curl/curl.h>
#include <json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "kiwisdr_source",
    /* Description:     */ "KiwiSDR / Web-888 Web Receiver Source (IQ + 0-30 MHz Waterfall)",
    /* Author:          */ "Antigravity WebSDR Integration",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {

struct KiwiServerEntry {
    std::string host;
    int port = 8073;
    bool useTls = false;
    std::string name;
    std::string location;
    std::string hardware;
    int users = 0;
    int usersMax = 0;
    int snr = 0;
    bool online = true;
};

struct HfPreset {
    const char* label;
    double freqHz;
    int radioMode;
    float bwHz;
};

static const HfPreset HF_PRESETS[] = {
    { "DCF77",  77500.0,    RADIO_IFACE_MODE_CW,  600.0f },
    { "LW 198", 198000.0,   RADIO_IFACE_MODE_AM,  6000.0f },
    { "MW 1440",1440000.0,  RADIO_IFACE_MODE_AM,  8000.0f },
    { "80m",    3650000.0,  RADIO_IFACE_MODE_LSB, 2800.0f },
    { "UVB-76", 4625000.0,  RADIO_IFACE_MODE_USB, 2800.0f },
    { "Ch292",  6070000.0,  RADIO_IFACE_MODE_AM,  6000.0f },
    { "40m",    7074000.0,  RADIO_IFACE_MODE_USB, 3000.0f },
    { "20m",    14074000.0, RADIO_IFACE_MODE_USB, 3000.0f },
    { "CB 27",  27185000.0, RADIO_IFACE_MODE_AM,  6000.0f },
    { "10m",    28400000.0, RADIO_IFACE_MODE_USB, 2800.0f },
};

struct WfZoomPreset {
    const char* label;
    int zoom;
    double cfKHz;
};

static const WfZoomPreset WF_PRESETS[] = {
    { "0-30M",  0, 15000.0 },
    { "LW/MW",  5,   950.0 },
    { "80m",    7,  3650.0 },
    { "49m",    5,  6050.0 },
    { "40m",    7,  7100.0 },
    { "20m",    6, 14175.0 },
    { "10m/CB", 4, 27500.0 },
};

static const int KIWI_WF_BINS = 1024;
static const int KIWI_WF_ROWS = 160;

std::string sanitizeUiText(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool lastSpace = true;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x20 && c < 0x7F) {
            if (c == ' ') {
                if (!lastSpace) { out.push_back(' '); lastSpace = true; }
            } else {
                out.push_back((char)c);
                lastSpace = false;
            }
            i++;
        } else if ((c == 0xC2 || c == 0xC3) && i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0) == 0x80) {
            out.push_back((char)c);
            out.push_back(s[i + 1]);
            lastSpace = false;
            i += 2;
        } else {
            size_t adv = 1;
            if ((c & 0xE0) == 0xC0) adv = 2;
            else if ((c & 0xF0) == 0xE0) adv = 3;
            else if ((c & 0xF8) == 0xF0) adv = 4;
            i = std::min(s.size(), i + adv);
            if (!lastSpace) { out.push_back(' '); lastSpace = true; }
        }
    }
    while (!out.empty() && out.back() == ' ') { out.pop_back(); }
    return out;
}

std::string toLowerStr(std::string s) {
    for (char& c : s) {
        c = (char)std::tolower((unsigned char)c);
    }
    return s;
}

bool parseServerUrl(const std::string& url, std::string& hostOut, int& portOut, bool& tlsOut) {
    std::string s = url;
    tlsOut = false;
    portOut = 8073;
    size_t pos = 0;
    if (s.rfind("https://", 0) == 0 || s.rfind("wss://", 0) == 0) {
        tlsOut = true;
        portOut = 443;
        pos = s.find("://") + 3;
    } else if (s.rfind("http://", 0) == 0 || s.rfind("ws://", 0) == 0) {
        tlsOut = false;
        portOut = 80;
        pos = s.find("://") + 3;
    }
    size_t slash = s.find('/', pos);
    std::string hp = (slash == std::string::npos) ? s.substr(pos) : s.substr(pos, slash - pos);
    size_t colon = hp.rfind(':');
    if (colon != std::string::npos && hp.find(']') == std::string::npos) {
        hostOut = hp.substr(0, colon);
        int parsed = std::atoi(hp.substr(colon + 1).c_str());
        if (parsed > 0 && parsed <= 65535) { portOut = parsed; }
    } else {
        hostOut = hp;
        // Default 8073 when port was omitted on proxy hosts (http://xyz.proxy.kiwisdr.com uses port 80)
        if (s.rfind("http://", 0) == 0) { portOut = 80; }
    }
    return !hostOut.empty();
}

size_t curlWriteCallback(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(static_cast<const char*>(ptr), size * nmemb);
    return size * nmemb;
}

double snapKiwiSampleRate(double rawSr) {
    if (std::fabs(rawSr - 12000.0) < 350.0) { return 12000.0; }
    if (std::fabs(rawSr - 20250.0) < 400.0) { return 20000.0; }
    if (rawSr > 15000.0 && rawSr < 25000.0) { return 20000.0; }
    return 12000.0;
}

void openUrlInBrowser(const std::string& url) {
#ifdef _WIN32
    ShellExecuteA(NULL, "open", url.c_str(), NULL, NULL, SW_SHOWNORMAL);
#else
    pid_t pid = fork();
    if (pid == 0) {
        // Double-fork so child is reparented to init (no zombie)
        pid_t pid2 = fork();
        if (pid2 == 0) {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            const char* argv[] = { "xdg-open", url.c_str(), nullptr };
            execvp("xdg-open", const_cast<char* const*>(argv));
            _exit(127);
        }
        _exit(0);
    }
#endif
}

} // namespace

class KiwiSDRSourceModule : public ModuleManager::Instance {
public:
    KiwiSDRSourceModule(std::string name) {
        this->name = name;

        wfLiveDb.assign(KIWI_WF_BINS, -120.0f);
        wfPixels.assign((size_t)KIWI_WF_BINS * KIWI_WF_ROWS * 4, 0);

        config.acquire();
        bool changed = false;
        if (!config.conf.contains("host")) { config.conf["host"] = "oe3akb.ddns.net"; changed = true; }
        if (!config.conf.contains("port")) { config.conf["port"] = 8073; changed = true; }
        if (!config.conf.contains("useTls")) { config.conf["useTls"] = false; changed = true; }
        if (!config.conf.contains("password")) { config.conf["password"] = ""; changed = true; }
        if (!config.conf.contains("remoteAgc")) { config.conf["remoteAgc"] = true; changed = true; }
        if (!config.conf.contains("manGain")) { config.conf["manGain"] = 50; changed = true; }
        if (!config.conf.contains("invertIQ")) { config.conf["invertIQ"] = false; changed = true; }
        if (!config.conf.contains("regionIdx")) { config.conf["regionIdx"] = 0; changed = true; }
        if (!config.conf.contains("onlyFree")) { config.conf["onlyFree"] = true; changed = true; }

        std::string h = config.conf["host"];
        snprintf(hostBuf, sizeof(hostBuf), "%s", h.c_str());
        port = std::clamp<int>(config.conf["port"], 1, 65535);
        useTls = config.conf["useTls"];
        std::string p = config.conf["password"];
        snprintf(passBuf, sizeof(passBuf), "%s", p.c_str());
        remoteAgc = config.conf["remoteAgc"];
        manGain = std::clamp<int>(config.conf["manGain"], 0, 120);
        invertIQ = config.conf["invertIQ"];
        regionIdx = std::clamp<int>(config.conf["regionIdx"], 0, 4);
        onlyFree = config.conf["onlyFree"];
        config.release(changed);

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        sigpath::sourceManager.registerSource("KiwiSDR (Web)", &handler);
    }

    ~KiwiSDRSourceModule() {
        stop(this);
        dirStop.store(true);
        if (dirThread.joinable()) { dirThread.join(); }
        if (wfTexId != 0) {
            glDeleteTextures(1, &wfTexId);
            wfTexId = 0;
        }
        sigpath::sourceManager.unregisterSource("KiwiSDR (Web)");
    }

    void postInit() override {}

    void enable() override { enabled = true; }

    void disable() override {
        stop(this);
        enabled = false;
    }

    bool isEnabled() override { return enabled; }

private:
    static void menuSelected(void* ctx) {
        auto* _this = (KiwiSDRSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate.load());
        flog::info("KiwiSDRSourceModule '{}': Menu Select (SR={} Hz)", _this->name, _this->sampleRate.load());
    }

    static void menuDeselected(void* ctx) {
        auto* _this = (KiwiSDRSourceModule*)ctx;
        _this->showWfWindow = false;
        flog::info("KiwiSDRSourceModule '{}': Menu Deselect", _this->name);
    }

    static void start(void* ctx) {
        auto* _this = (KiwiSDRSourceModule*)ctx;
        if (_this->running.load()) { return; }

        if (gui::waterfall.selectedVFO != "Radio" && gui::waterfall.vfos.count("Radio")) {
            gui::waterfall.selectedVFO = "Radio";
            gui::waterfall.selectedVFOChanged = true;
        }
        if (core::modComManager.interfaceExists("Radio") &&
            core::modComManager.getModuleName("Radio") == "radio") {
            int curMode = -1;
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_GET_MODE, NULL, &curMode);
            if (curMode == RADIO_IFACE_MODE_WFM || curMode == RADIO_IFACE_MODE_RAW) {
                int amMode = RADIO_IFACE_MODE_AM;
                float bw = 6000.0f;
                core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_MODE, &amMode, NULL);
                core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_BANDWIDTH, &bw, NULL);
            }
        }

        _this->stream.clearWriteStop();
        _this->sessionTs.store((uint64_t)std::time(nullptr));
        _this->sndAbortRequested.store(false);
        _this->wfAbortRequested.store(false);
        _this->running.store(true);

        {
            std::lock_guard<std::mutex> lk(_this->statusMtx);
            _this->statusMsg = "Verbinde mit KiwiSDR...";
            _this->sndConnected = false;
        }

        _this->sndThread = std::thread(&KiwiSDRSourceModule::sndWorker, _this);
        if (_this->showWfWindow) {
            _this->startWaterfallWorker();
        }
        flog::info("KiwiSDRSourceModule '{}': Start ({}:{})", _this->name, _this->hostBuf, _this->port);
    }

    static void stop(void* ctx) {
        auto* _this = (KiwiSDRSourceModule*)ctx;
        if (!_this->running.load() && !_this->sndThread.joinable() && !_this->wfThread.joinable()) { return; }

        _this->running.store(false);
        _this->sndAbortRequested.store(true);
        _this->stream.stopWriter();
        _this->sndWs.abort();
        _this->stopWaterfallWorker();

        if (_this->sndThread.joinable()) {
            _this->sndThread.join();
        }
        _this->sndWs.disconnect();
        _this->stream.clearWriteStop();

        {
            std::lock_guard<std::mutex> lk(_this->statusMtx);
            _this->sndConnected = false;
            if (_this->statusMsg.rfind("Fehler:", 0) != 0) {
                _this->statusMsg = "Getrennt";
            }
        }
        flog::info("KiwiSDRSourceModule '{}': Stop", _this->name);
    }

    static void tune(double freq, void* ctx) {
        auto* _this = (KiwiSDRSourceModule*)ctx;
        double maxHz = _this->maxFreqKHz.load() * 1000.0;
        double clampedHz = std::clamp(freq, 0.0, maxHz);
        _this->freq.store(clampedHz);
        if (_this->running.load() && _this->sndWs.isConnected()) {
            _this->sendTuneAndGain();
        }
    }

    void startWaterfallWorker() {
        if (wfThread.joinable()) { return; }
        wfAbortRequested.store(false);
        wfThread = std::thread(&KiwiSDRSourceModule::wfWorker, this);
    }

    void stopWaterfallWorker() {
        wfAbortRequested.store(true);
        wfWs.abort();
        if (wfThread.joinable()) {
            wfThread.join();
        }
        wfWs.disconnect();
    }

    void sendTuneAndGain() {
        double sr = sampleRate.load();
        int half = std::max(1000, (int)std::lround(sr * 0.48));
        double fKHz = std::clamp(freq.load() / 1000.0, 0.0, maxFreqKHz.load());
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "SET mod=iq low_cut=%d high_cut=%d freq=%.3f", -half, half, fKHz);
        sndWs.sendText(cmd);
    }

    void sendRemoteAgc() {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "SET agc=%d hang=0 thresh=-100 slope=6 decay=1000 manGain=%d",
                 remoteAgc ? 1 : 0, manGain);
        sndWs.sendText(cmd);
    }

    void sendWfViewParams() {
        if (!wfWs.isConnected()) { return; }
        double b = maxFreqKHz.load();
        int z = std::clamp(wfZoom.load(), 0, wfMaxZoom.load());
        double span = b / (double)(1 << z);
        double cf = std::clamp(wfCenterKHz.load(), span * 0.5, b - span * 0.5);
        wfCenterKHz.store(cf);
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "SET zoom=%d cf=%.3f", z, cf);
        wfWs.sendText(cmd);
    }

    void setStatus(const std::string& msg, bool conn) {
        std::lock_guard<std::mutex> lk(statusMtx);
        statusMsg = msg;
        sndConnected = conn;
    }

    static std::string describeBadp(const std::string& code) {
        if (code == "1") return "Fehler: Falsches Passwort oder alle freien Kanaele belegt";
        if (code == "2") return "Server startet noch (bitte kurz warten)";
        if (code == "5") return "Fehler: Mehrfachverbindung von gleicher IP gesperrt";
        return "Verbindung abgelehnt (badp=" + code + ")";
    }

    void sndWorker() {
        std::string host;
        int srvPort = 8073;
        bool tls = false;
        std::string pwd;
        {
            host = hostBuf;
            srvPort = port;
            tls = useTls;
            pwd = passBuf;
        }
        if (pwd.empty()) { pwd = "#"; }

        char path[64];
        snprintf(path, sizeof(path), "/kiwi/%llu/SND", (unsigned long long)sessionTs.load());

        std::string err;
        if (!sndWs.connect(host, srvPort, path, tls, err)) {
            setStatus("Fehler: " + err, false);
            running.store(false);
            return;
        }

        sndWs.sendText("SET auth t=kiwi p=" + pwd);
        sndWs.sendText("SET ident_user=SDRPlusPlus");

        setStatus("Handshake...", false);

        std::vector<uint8_t> payload;
        uint8_t opcode = 0;
        auto lastKeepalive = std::chrono::steady_clock::now();
        bool iqActive = false;

        while (running.load() && !sndAbortRequested.load()) {
            auto now = std::chrono::steady_clock::now();
            if (now - lastKeepalive >= std::chrono::seconds(1)) {
                sndWs.sendText("SET keepalive");
                lastKeepalive = now;
            }

            int rc = sndWs.recvFrame(opcode, payload, 250);
            if (rc == 0) { continue; }
            if (rc < 0) {
                if (!sndAbortRequested.load() && running.load()) {
                    setStatus("Fehler: WebSocket-Stream getrennt", false);
                }
                break;
            }

            if (payload.size() < 4) { continue; }

            if (std::memcmp(payload.data(), "MSG", 3) == 0) {
                std::string msg((const char*)payload.data() + 4, payload.size() - 4);
                std::istringstream mss(msg);
                std::string pair;
                while (mss >> pair) {
                    size_t eq = pair.find('=');
                    std::string k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
                    std::string v = (eq == std::string::npos) ? "" : pair.substr(eq + 1);

                    if (k == "too_busy") {
                        setStatus("Fehler: Server voll (" + v + " Kanaele belegt)", false);
                        sndAbortRequested.store(true);
                        break;
                    } else if (k == "down") {
                        setStatus("Fehler: Server offline/Wartung", false);
                        sndAbortRequested.store(true);
                        break;
                    } else if (k == "badp" && v != "0") {
                        setStatus(describeBadp(v), false);
                        sndAbortRequested.store(true);
                        break;
                    } else if (k == "bandwidth" && !v.empty()) {
                        double bwKHz = std::clamp(std::atof(v.c_str()) / 1000.0, 1000.0, 65000.0);
                        maxFreqKHz.store(bwKHz);
                    } else if (k == "audio_rate" && !v.empty()) {
                        int ar = std::atoi(v.c_str());
                        if (ar > 0) {
                            char arCmd[64];
                            snprintf(arCmd, sizeof(arCmd), "SET AR OK in=%d out=44100", ar);
                            sndWs.sendText(arCmd);
                        }
                    } else if (k == "sample_rate" && !v.empty()) {
                        double rawSr = std::atof(v.c_str());
                        double snapped = snapKiwiSampleRate(rawSr);
                        double prevSr = sampleRate.exchange(snapped);
                        if (std::fabs(prevSr - snapped) > 1.0) {
                            core::setInputSampleRate(snapped);
                        }
                        sndWs.sendText("SET squelch=0 max=0");
                        sndWs.sendText("SET gen=0 mix=-1");
                        sndWs.sendText("SET compression=0");
                        sendRemoteAgc();
                        sendTuneAndGain();
                        sndWs.sendText("SET keepalive");
                        iqActive = true;
                        setStatus("Live I/Q aktiv (" + host + ")", true);
                    }
                }
            } else if (std::memcmp(payload.data(), "SND", 3) == 0 && payload.size() >= 10) {
                uint8_t flags = payload[3];
                uint16_t smeter = (uint16_t)(((uint16_t)payload[8] << 8) | payload[9]);
                rssiDbm.store(0.1f * (float)smeter - 127.0f);

                bool isStereo = (flags & 0x08) != 0;
                if (!iqActive && !isStereo) { continue; }

                const size_t hdrOff = isStereo ? 20 : 10;
                if (payload.size() <= hdrOff) { continue; }

                const uint8_t* pcm = payload.data() + hdrOff;
                size_t remBytes = payload.size() - hdrOff;
                bool littleEndian = (flags & 0x80) != 0;
                bool invQ = invertIQ.load();

                if (isStereo) {
                    int nSamples = (int)(remBytes / 4);
                    if (nSamples <= 0) { continue; }
                    int pos = 0;
                    while (pos < nSamples && running.load() && !sndAbortRequested.load()) {
                        int chunk = std::min(nSamples - pos, 512);
                        for (int i = 0; i < chunk; i++) {
                            size_t b = (size_t)(pos + i) * 4;
                            int16_t i16 = littleEndian
                                ? (int16_t)((uint16_t)pcm[b] | ((uint16_t)pcm[b + 1] << 8))
                                : (int16_t)(((uint16_t)pcm[b] << 8) | pcm[b + 1]);
                            int16_t q16 = littleEndian
                                ? (int16_t)((uint16_t)pcm[b + 2] | ((uint16_t)pcm[b + 3] << 8))
                                : (int16_t)(((uint16_t)pcm[b + 2] << 8) | pcm[b + 3]);
                            stream.writeBuf[i].re = (float)i16 / 32768.0f;
                            stream.writeBuf[i].im = (invQ ? -(float)q16 : (float)q16) / 32768.0f;
                        }
                        if (!stream.swap(chunk)) {
                            running.store(false);
                            break;
                        }
                        pos += chunk;
                    }
                    pktCount.fetch_add(1);
                }
            }
        }

        sndWs.disconnect();
        if (!sndAbortRequested.load()) {
            running.store(false);
        }
    }

    void mapDbToTurboRgba(float db, uint8_t* rgba) const {
        float t = std::clamp((db - wfMinDb) / std::max(5.0f, wfMaxDb - wfMinDb), 0.0f, 1.0f);
        auto it = colormaps::maps.find("Turbo");
        if (it != colormaps::maps.end() && it->second.map && it->second.entryCount > 1) {
            int idx = std::clamp((int)std::lround(t * (it->second.entryCount - 1)), 0, it->second.entryCount - 1);
            rgba[0] = (uint8_t)std::clamp((int)(it->second.map[idx * 3 + 0] * 255.0f), 0, 255);
            rgba[1] = (uint8_t)std::clamp((int)(it->second.map[idx * 3 + 1] * 255.0f), 0, 255);
            rgba[2] = (uint8_t)std::clamp((int)(it->second.map[idx * 3 + 2] * 255.0f), 0, 255);
            rgba[3] = 255;
            return;
        }
        rgba[0] = (uint8_t)(255.0f * std::clamp((t - 0.5f) * 2.0f, 0.0f, 1.0f));
        rgba[1] = (uint8_t)(255.0f * std::sin(t * 3.14159f));
        rgba[2] = (uint8_t)(255.0f * std::clamp(1.0f - t * 1.4f, 0.1f, 1.0f));
        rgba[3] = 255;
    }

    void wfWorker() {
        std::string host = hostBuf;
        int srvPort = port;
        bool tls = useTls;
        std::string pwd = passBuf;
        if (pwd.empty()) { pwd = "#"; }

        char path[64];
        snprintf(path, sizeof(path), "/kiwi/%llu/W/F", (unsigned long long)sessionTs.load());

        std::string err;
        if (!wfWs.connect(host, srvPort, path, tls, err)) {
            return;
        }

        wfWs.sendText("SET auth t=kiwi p=" + pwd);
        wfWs.sendText("SET ident_user=SDRPlusPlus");

        std::vector<uint8_t> payload;
        uint8_t opcode = 0;
        auto lastKeepalive = std::chrono::steady_clock::now();

        while (running.load() && !wfAbortRequested.load()) {
            auto now = std::chrono::steady_clock::now();
            if (now - lastKeepalive >= std::chrono::seconds(1)) {
                wfWs.sendText("SET keepalive");
                lastKeepalive = now;
            }

            int rc = wfWs.recvFrame(opcode, payload, 250);
            if (rc == 0) { continue; }
            if (rc < 0) { break; }
            if (payload.size() < 4) { continue; }

            if (std::memcmp(payload.data(), "MSG", 3) == 0) {
                std::string msg((const char*)payload.data() + 4, payload.size() - 4);
                std::istringstream mss(msg);
                std::string pair;
                while (mss >> pair) {
                    size_t eq = pair.find('=');
                    std::string k = (eq == std::string::npos) ? pair : pair.substr(0, eq);
                    std::string v = (eq == std::string::npos) ? "" : pair.substr(eq + 1);
                    if (k == "maxzoom" && !v.empty()) {
                        wfMaxZoom.store(std::clamp(std::atoi(v.c_str()), 1, 14));
                    } else if (k == "wf_setup") {
                        wfWs.sendText("SET wf_comp=0");
                        wfWs.sendText("SET maxdb=-10 mindb=-120");
                        wfWs.sendText("SET wf_speed=2");
                        wfWs.sendText("SET interp=13");
                        sendWfViewParams();
                        wfWs.sendText("SET keepalive");
                    }
                }
            } else if (std::memcmp(payload.data(), "W/F", 3) == 0 && payload.size() > 16) {
                const uint8_t* bins = payload.data() + 16;
                int nBins = (int)(payload.size() - 16);
                std::lock_guard<std::mutex> lk(wfMtx);
                const size_t rowBytes = (size_t)KIWI_WF_BINS * 4;
                std::memmove(wfPixels.data() + rowBytes, wfPixels.data(), rowBytes * (KIWI_WF_ROWS - 1));
                for (int x = 0; x < KIWI_WF_BINS; x++) {
                    int srcIdx = std::clamp((x * nBins) / KIWI_WF_BINS, 0, nBins - 1);
                    float db = (float)bins[srcIdx] - 255.0f;
                    wfLiveDb[x] = db;
                    mapDbToTurboRgba(db, &wfPixels[x * 4]);
                }
                wfDirty = true;
            }
        }

        wfWs.disconnect();
    }

    void triggerDirectoryRefresh() {
        if (dirLoading.load()) { return; }
        if (dirThread.joinable()) { dirThread.join(); }
        dirStop.store(false);
        dirLoading.store(true);
        dirThread = std::thread([this]() {
            std::string body;
            CURL* curl = curl_easy_init();
            std::string errTxt;
            if (curl) {
                curl_easy_setopt(curl, CURLOPT_URL, "http://rx.linkfanel.net/kiwisdr_com.js");
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
                curl_easy_setopt(curl, CURLOPT_USERAGENT, "SDRPlusPlus-KiwiSDR/1.0");
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
                CURLcode res = curl_easy_perform(curl);
                if (res != CURLE_OK) {
                    errTxt = curl_easy_strerror(res);
                }
                curl_easy_cleanup(curl);
            } else {
                errTxt = "CURL init fehlgeschlagen";
            }

            std::vector<KiwiServerEntry> parsed;
            if (errTxt.empty() && !body.empty() && !dirStop.load()) {
                size_t lb = body.find('[');
                size_t rb = body.rfind(']');
                if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
                    std::string arr = body.substr(lb, rb - lb + 1);
                    // Remove trailing comma before final closing bracket from kiwisdr_com.js
                    size_t lastBrace = arr.rfind('}');
                    if (lastBrace != std::string::npos) {
                        size_t comma = arr.find(',', lastBrace);
                        if (comma != std::string::npos) {
                            arr.erase(comma, 1);
                        }
                    }
                    try {
                        auto j = nlohmann::json::parse(arr);
                        if (j.is_array()) {
                            for (const auto& item : j) {
                                if (item.value("offline", "yes") != "no") { continue; }
                                KiwiServerEntry e;
                                std::string u = item.value("url", "");
                                if (!parseServerUrl(u, e.host, e.port, e.useTls)) { continue; }
                                e.name = sanitizeUiText(item.value("name", ""));
                                e.location = sanitizeUiText(item.value("loc", ""));
                                e.hardware = sanitizeUiText(item.value("sdr_hw", ""));
                                e.users = std::atoi(item.value("users", "0").c_str());
                                e.usersMax = std::atoi(item.value("users_max", "0").c_str());
                                std::string snrStr = item.value("snr", "0");
                                e.snr = std::atoi(snrStr.c_str());
                                parsed.push_back(std::move(e));
                            }
                            std::sort(parsed.begin(), parsed.end(), [](const KiwiServerEntry& a, const KiwiServerEntry& b) {
                                return a.snr > b.snr;
                            });
                        }
                    } catch (const std::exception& ex) {
                        errTxt = std::string("JSON-Parse: ") + ex.what();
                    }
                } else {
                    errTxt = "Unerwartetes Verzeichnis-Format";
                }
            }

            {
                std::lock_guard<std::mutex> lk(dirMtx);
                if (!parsed.empty()) {
                    directory = std::move(parsed);
                    dirStatus = std::to_string(directory.size()) + " Online-KiwiSDRs geladen";
                    flog::info("KiwiSDR Directory: {}", dirStatus);
                } else if (!errTxt.empty()) {
                    dirStatus = "Verzeichnis-Fehler: " + errTxt;
                }
            }
            dirLoading.store(false);
        });
    }

    void tuneRadioPreset(double freqHz, int mode, float bwHz) {
        if (gui::waterfall.vfos.count("Radio")) {
            gui::waterfall.selectedVFO = "Radio";
            gui::waterfall.selectedVFOChanged = true;
            tuner::centerTuning("Radio", freqHz);
        } else {
            tuner::iqTuning(freqHz);
        }

        if (mode >= 0 && core::modComManager.interfaceExists("Radio") &&
            core::modComManager.getModuleName("Radio") == "radio") {
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_MODE, &mode, NULL);
            if (bwHz > 0.0f) {
                core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_BANDWIDTH, &bwHz, NULL);
            }
        }
    }

    void switchToServer(const KiwiServerEntry& e) {
        bool wasPlaying = gui::mainWindow.isPlaying();
        if (wasPlaying) {
            gui::mainWindow.setPlayState(false);
        }
        snprintf(hostBuf, sizeof(hostBuf), "%s", e.host.c_str());
        port = e.port;
        useTls = e.useTls;

        config.acquire();
        config.conf["host"] = std::string(hostBuf);
        config.conf["port"] = port;
        config.conf["useTls"] = useTls;
        config.release(true);

        if (wasPlaying) {
            gui::mainWindow.setPlayState(true);
        }
    }

    void drawWfWindow() {
        if (!showWfWindow) {
            if (wfThread.joinable()) {
                stopWaterfallWorker();
            }
            return;
        }
        if (running.load() && !wfThread.joinable()) {
            startWaterfallWorker();
        }

        ImGui::SetNextWindowSize(ImVec2(920, 460), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("KiwiSDR 0-30 MHz HF-Panorama & Wasserfall##_kiwi_wfwin", &showWfWindow)) {
            ImGui::End();
            return;
        }

        // Top control bar
        int z = wfZoom.load();
        double b = maxFreqKHz.load();
        double spanKHz = b / (double)(1 << z);
        double startKHz = std::clamp(wfCenterKHz.load() - spanKHz * 0.5, 0.0, b - spanKHz);
        double stopKHz = startKHz + spanKHz;

        for (int i = 0; i < (int)(sizeof(WF_PRESETS) / sizeof(WF_PRESETS[0])); i++) {
            if (i > 0) { ImGui::SameLine(); }
            bool act = (wfZoom.load() == WF_PRESETS[i].zoom && std::fabs(wfCenterKHz.load() - WF_PRESETS[i].cfKHz) < 100.0);
            if (act) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.04f, 0.52f, 0.78f, 1.0f)); }
            if (ImGui::Button(CONCAT(WF_PRESETS[i].label, "##_kiwi_zpre"))) {
                wfZoom.store(WF_PRESETS[i].zoom);
                wfCenterKHz.store(WF_PRESETS[i].cfKHz);
                sendWfViewParams();
            }
            if (act) { ImGui::PopStyleColor(); }
        }

        ImGui::SameLine();
        if (ImGui::Button("+##_kiwi_zin", ImVec2(26, 0))) {
            wfZoom.store(std::min(z + 1, wfMaxZoom.load()));
            wfCenterKHz.store(freq.load() / 1000.0);
            sendWfViewParams();
        }
        ImGui::SameLine();
        if (ImGui::Button("-##_kiwi_zout", ImVec2(26, 0))) {
            wfZoom.store(std::max(0, z - 1));
            sendWfViewParams();
        }

        ImGui::SameLine();
        ImGui::SetNextItemWidth(75.0f);
        if (ImGui::SliderFloat("Min##_kiwi_min", &wfMinDb, -150.0f, -60.0f, "%.0f")) {
            wfMinDb = std::min(wfMinDb, wfMaxDb - 10.0f);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(75.0f);
        if (ImGui::SliderFloat("Max##_kiwi_max", &wfMaxDb, -90.0f, -10.0f, "%.0f")) {
            wfMaxDb = std::max(wfMaxDb, wfMinDb + 10.0f);
        }

        std::vector<float> specCopy;
        {
            std::lock_guard<std::mutex> lk(wfMtx);
            specCopy = wfLiveDb;
            if (wfDirty) {
                if (wfTexId == 0) {
                    glGenTextures(1, &wfTexId);
                }
                glBindTexture(GL_TEXTURE_2D, wfTexId);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, KIWI_WF_BINS, KIWI_WF_ROWS, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, wfPixels.data());
                wfDirty = false;
            }
        }

        ImGui::Text("Bereich: %.1f - %.1f kHz (Zoom %d) | Getunt: %.3f kHz | RSSI: %.1f dBm | Linksklick = Sofort auf Signal tunen",
                    startKHz, stopKHz, z, freq.load() / 1000.0, rssiDbm.load());

        ImVec2 avail = ImGui::GetContentRegionAvail();
        float plotW = std::max(300.0f, avail.x);
        float specH = std::clamp(avail.y * 0.45f, 110.0f, 220.0f);
        float wfH = std::max(100.0f, avail.y - specH - 12.0f);

        ImVec2 pMin = ImGui::GetCursorScreenPos();
        ImVec2 pMax(pMin.x + plotW, pMin.y + specH);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pMin, pMax, IM_COL32(7, 10, 17, 255));
        dl->AddRect(pMin, pMax, IM_COL32(45, 65, 92, 220));

        for (int g = 1; g < 10; g++) {
            float gx = pMin.x + plotW * (float)g / 10.0f;
            dl->AddLine(ImVec2(gx, pMin.y), ImVec2(gx, pMax.y), IM_COL32(38, 50, 68, 120));
            double fk = startKHz + spanKHz * (double)g / 10.0;
            char kb[32];
            snprintf(kb, sizeof(kb), "%.0fk", fk);
            dl->AddText(ImVec2(gx + 2.0f, pMax.y - 15.0f), IM_COL32(150, 170, 195, 200), kb);
        }

        float dbRange = std::max(5.0f, wfMaxDb - wfMinDb);
        for (int i = 1; i < KIWI_WF_BINS; i++) {
            float x0 = pMin.x + ((float)(i - 1) / (KIWI_WF_BINS - 1)) * plotW;
            float x1 = pMin.x + ((float)i / (KIWI_WF_BINS - 1)) * plotW;
            float t0 = std::clamp((specCopy[i - 1] - wfMinDb) / dbRange, 0.0f, 1.0f);
            float t1 = std::clamp((specCopy[i] - wfMinDb) / dbRange, 0.0f, 1.0f);
            float y0 = pMax.y - t0 * (specH - 4.0f) - 2.0f;
            float y1 = pMax.y - t1 * (specH - 4.0f) - 2.0f;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(34, 211, 238, 240), 1.4f);
        }

        // Tuned frequency marker
        double tunedKHz = freq.load() / 1000.0;
        if (tunedKHz >= startKHz && tunedKHz <= stopKHz) {
            float tx = pMin.x + (float)((tunedKHz - startKHz) / spanKHz) * plotW;
            dl->AddLine(ImVec2(tx, pMin.y), ImVec2(tx, pMax.y), IM_COL32(250, 204, 21, 220), 1.5f);
        }

        ImGui::InvisibleButton("##_kiwi_spec_hit", ImVec2(plotW, specH));
        bool sHov = ImGui::IsItemHovered();
        bool sClk = ImGui::IsItemClicked(ImGuiMouseButton_Left);

        ImVec2 wMin = ImGui::GetCursorScreenPos();
        ImVec2 wMax(wMin.x + plotW, wMin.y + wfH);
        if (wfTexId != 0) {
            ImGui::Image((ImTextureID)(uintptr_t)wfTexId, ImVec2(plotW, wfH));
        } else {
            dl->AddRectFilled(wMin, wMax, IM_COL32(5, 8, 14, 255));
        }
        bool wHov = ImGui::IsItemHovered();
        bool wClk = ImGui::IsItemClicked(ImGuiMouseButton_Left);

        if (sHov || wHov) {
            ImVec2 mp = ImGui::GetIO().MousePos;
            float relX = std::clamp((mp.x - pMin.x) / plotW, 0.0f, 1.0f);
            double hovKHz = startKHz + (double)relX * spanKHz;
            int binIdx = std::clamp((int)(relX * (KIWI_WF_BINS - 1)), 0, KIWI_WF_BINS - 1);
            dl->AddLine(ImVec2(mp.x, pMin.y), ImVec2(mp.x, wMax.y), IM_COL32(255, 255, 255, 160), 1.0f);
            ImGui::SetTooltip("%.2f kHz | Pegel: %.1f dB\nLinksklick = Direkt in SDR++ tunen", hovKHz, specCopy[binIdx]);
            if (sClk || wClk) {
                tuneRadioPreset(hovKHz * 1000.0, -1, 0.0f);
            }
        }

        ImGui::End();
    }

    static void menuHandler(void* ctx) {
        auto* _this = (KiwiSDRSourceModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;

        if (!_this->autoLoadedDir) {
            _this->autoLoadedDir = true;
            _this->triggerDirectoryRefresh();
        }

        _this->drawWfWindow();

        bool isRunning = _this->running.load();
        if (isRunning) { style::beginDisabled(); }

        ImGui::LeftLabel("Server");
        ImGui::SetNextItemWidth(std::max(80.0f, menuWidth - ImGui::GetCursorPosX() - 62.0f));
        if (ImGui::InputText("##_kiwi_host", _this->hostBuf, sizeof(_this->hostBuf))) {
            config.acquire();
            config.conf["host"] = std::string(_this->hostBuf);
            config.release(true);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(54.0f);
        if (ImGui::InputInt("##_kiwi_port", &_this->port, 0, 0)) {
            _this->port = std::clamp(_this->port, 1, 65535);
            config.acquire();
            config.conf["port"] = _this->port;
            config.release(true);
        }

        ImGui::LeftLabel("Passwort");
        ImGui::SetNextItemWidth(std::max(80.0f, menuWidth - ImGui::GetCursorPosX() - 56.0f));
        if (ImGui::InputText("##_kiwi_pass", _this->passBuf, sizeof(_this->passBuf), ImGuiInputTextFlags_Password)) {
            config.acquire();
            config.conf["password"] = std::string(_this->passBuf);
            config.release(true);
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("TLS##_kiwi_tls", &_this->useTls)) {
            config.acquire();
            config.conf["useTls"] = _this->useTls;
            config.release(true);
        }

        if (isRunning) { style::endDisabled(); }

        // Status & Live Telemetry
        std::string stCopy;
        bool connCopy = false;
        {
            std::lock_guard<std::mutex> lk(_this->statusMtx);
            stCopy = _this->statusMsg;
            connCopy = _this->sndConnected;
        }
        ImGui::TextColored(connCopy ? ImVec4(0.18f, 0.90f, 0.62f, 1.0f) : ImVec4(0.95f, 0.62f, 0.25f, 1.0f),
                           "%s", stCopy.c_str());
        if (connCopy) {
            ImGui::Text("RSSI: %.1f dBm | SR: %.0f Hz | Pakete: %llu",
                        _this->rssiDbm.load(), _this->sampleRate.load(),
                        (unsigned long long)_this->pktCount.load());
        }

        // Gain & IQ controls
        if (ImGui::Checkbox("Remote AGC##_kiwi_agc", &_this->remoteAgc)) {
            config.acquire();
            config.conf["remoteAgc"] = _this->remoteAgc;
            config.release(true);
            if (_this->sndWs.isConnected()) { _this->sendRemoteAgc(); }
        }
        ImGui::SameLine();
        bool inv = _this->invertIQ.load();
        if (ImGui::Checkbox("IQ Invert##_kiwi_inviq", &inv)) {
            _this->invertIQ.store(inv);
            config.acquire();
            config.conf["invertIQ"] = inv;
            config.release(true);
        }

        if (!_this->remoteAgc) {
            ImGui::LeftLabel("RF Gain");
            ImGui::FillWidth();
            if (ImGui::SliderInt("##_kiwi_mangain", &_this->manGain, 0, 120)) {
                config.acquire();
                config.conf["manGain"] = _this->manGain;
                config.release(true);
                if (_this->sndWs.isConnected()) { _this->sendRemoteAgc(); }
            }
        }

        // 0-30 MHz Live Waterfall toggle
        ImGui::PushStyleColor(ImGuiCol_Button, _this->showWfWindow ? ImVec4(0.11f, 0.25f, 0.36f, 0.94f) : ImVec4(0.04f, 0.48f, 0.72f, 1.0f));
        if (ImGui::Button(_this->showWfWindow ? "0-30 MHz HF-Wasserfall ausblenden##_kiwi_wfbtn"
                                              : "0-30 MHz HF-Wasserfall oeffnen##_kiwi_wfbtn",
                          ImVec2(menuWidth, 0))) {
            _this->showWfWindow = !_this->showWfWindow;
            if (!_this->showWfWindow) {
                _this->stopWaterfallWorker();
            } else if (_this->running.load()) {
                _this->startWaterfallWorker();
            }
        }
        ImGui::PopStyleColor();

        // Live KiwiSDR Directory Browser
        ImGui::Separator();
        ImGui::TextUnformatted("Weltweite Empfaenger:");
        ImGui::SameLine();
        bool busyDir = _this->dirLoading.load();
        if (busyDir) { style::beginDisabled(); }
        if (ImGui::SmallButton("Refresh##_kiwi_refdir")) {
            _this->triggerDirectoryRefresh();
        }
        if (busyDir) { style::endDisabled(); }

        const char* regions[] = { "AT", "NL", "DE", "CH", "Alle" };
        for (int r = 0; r < 5; r++) {
            if (r > 0) { ImGui::SameLine(); }
            bool sel = (_this->regionIdx == r);
            if (sel) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.04f, 0.52f, 0.78f, 1.0f)); }
            if (ImGui::SmallButton(CONCAT(regions[r], "##_kiwi_reg"))) {
                _this->regionIdx = r;
                config.acquire();
                config.conf["regionIdx"] = r;
                config.release(true);
            }
            if (sel) { ImGui::PopStyleColor(); }
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Frei##_kiwi_free", &_this->onlyFree)) {
            config.acquire();
            config.conf["onlyFree"] = _this->onlyFree;
            config.release(true);
        }

        ImGui::FillWidth();
        ImGui::InputTextWithHint("##_kiwi_dirq", "Suche Empfaenger / Land / Antenne...", _this->dirFilterBuf, sizeof(_this->dirFilterBuf));

        std::string qLow = toLowerStr(_this->dirFilterBuf);
        std::vector<KiwiServerEntry> dirCopy;
        std::string dirStCopy;
        {
            std::lock_guard<std::mutex> lk(_this->dirMtx);
            dirCopy = _this->directory;
            dirStCopy = _this->dirStatus;
        }
        ImGui::TextDisabled("%s", dirStCopy.c_str());

        auto matchesRegion = [&](const KiwiServerEntry& e) {
            std::string hay = toLowerStr(e.name + " " + e.location + " " + e.host);
            switch (_this->regionIdx) {
            case 0: return hay.find("austria") != std::string::npos || hay.find("oesterreich") != std::string::npos || hay.find("oe3") != std::string::npos || hay.find("oe5") != std::string::npos || hay.find("oe9") != std::string::npos || hay.find("kufstein") != std::string::npos;
            case 1: return hay.find("netherlands") != std::string::npos || hay.find("holland") != std::string::npos || hay.find("enschede") != std::string::npos || hay.find("pa") != std::string::npos || hay.find("pe1") != std::string::npos;
            case 2: return hay.find("germany") != std::string::npos || hay.find("deutschland") != std::string::npos || hay.find("dl") != std::string::npos || hay.find("df") != std::string::npos;
            case 3: return hay.find("switzerland") != std::string::npos || hay.find("schweiz") != std::string::npos || hay.find("hb9") != std::string::npos;
            default: return true;
            }
        };

        ImGui::BeginChild("##_kiwi_dirlist", ImVec2(menuWidth, 165.0f), true);
        int shown = 0;
        for (const auto& e : dirCopy) {
            if (_this->onlyFree && e.users >= e.usersMax) { continue; }
            if (!matchesRegion(e)) { continue; }
            if (!qLow.empty()) {
                std::string hay = toLowerStr(e.name + " " + e.location + " " + e.host + " " + e.hardware);
                if (hay.find(qLow) == std::string::npos) { continue; }
            }
            bool isCur = (e.host == _this->hostBuf && e.port == _this->port);
            char rowLbl[256];
            snprintf(rowLbl, sizeof(rowLbl), "[%d/%d SNR%d] %s (%s)##%s:%d",
                     e.users, e.usersMax, e.snr,
                     e.name.empty() ? e.host.c_str() : e.name.c_str(),
                     e.location.c_str(), e.host.c_str(), e.port);
            if (ImGui::Selectable(rowLbl, isCur)) {
                _this->switchToServer(e);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s:%d\n%s\n%s\nHardware: %s\nKlick = Auf diesen Empfaenger umschalten",
                                  e.host.c_str(), e.port, e.name.c_str(), e.location.c_str(), e.hardware.c_str());
            }
            if (++shown >= 80) { break; }
        }
        if (shown == 0) {
            ImGui::TextDisabled("Keine passenden Empfaenger gefunden.");
        }
        ImGui::EndChild();
    }

    std::string name;
    bool enabled = true;
    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler{};

    std::atomic<bool> running{false};
    std::atomic<bool> sndAbortRequested{false};
    std::atomic<bool> wfAbortRequested{false};
    std::atomic<uint64_t> sessionTs{0};
    std::atomic<double> freq{6070000.0};
    std::atomic<double> sampleRate{12000.0};
    std::atomic<double> maxFreqKHz{30000.0};
    std::atomic<float> rssiDbm{-120.0f};
    std::atomic<uint64_t> pktCount{0};
    std::atomic<bool> invertIQ{false};

    char hostBuf[256] = "oe3akb.ddns.net";
    int port = 8073;
    bool useTls = false;
    char passBuf[128] = "";
    bool remoteAgc = true;
    int manGain = 50;

    WsClient sndWs;
    WsClient wfWs;
    std::thread sndThread;
    std::thread wfThread;

    std::mutex statusMtx;
    std::string statusMsg = "Bereit (Klick auf Play startet KiwiSDR)";
    bool sndConnected = false;

    // 0-30 MHz Panoramic Waterfall
    bool showWfWindow = false;
    std::atomic<int> wfZoom{0};
    std::atomic<int> wfMaxZoom{14};
    std::atomic<double> wfCenterKHz{15000.0};
    float wfMinDb = -125.0f;
    float wfMaxDb = -45.0f;
    std::mutex wfMtx;
    std::vector<float> wfLiveDb;
    std::vector<uint8_t> wfPixels;
    bool wfDirty = false;
    GLuint wfTexId = 0;

    // Live Directory Browser
    std::mutex dirMtx;
    std::vector<KiwiServerEntry> directory;
    std::string dirStatus = "Lade Verzeichnis...";
    std::atomic<bool> dirLoading{false};
    std::atomic<bool> dirStop{false};
    std::thread dirThread;
    bool autoLoadedDir = false;
    int regionIdx = 0;
    bool onlyFree = true;
    char dirFilterBuf[128] = "";
};

MOD_EXPORT void _INIT_() {
    nlohmann::json def = nlohmann::json::object();
    config.setPath(core::args["root"].s() + "/kiwisdr_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new KiwiSDRSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (KiwiSDRSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
