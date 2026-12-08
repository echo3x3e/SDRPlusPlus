#include "ws_client.h"

#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/colormaps.h>
#include <gui/main_window.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <config.h>
#include <utils/flog.h>
#include <utils/opengl_include_code.h>
#include <radio_interface.h>

#include <curl/curl.h>
#include <json.hpp>
#include <openssl/evp.h>

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "websdr_source",
    /* Description:     */ "WebSDR Source (Uni Twente & PA3FWM WebSDR via Chromium + PipeWire)",
    /* Author:          */ "Antigravity WebSDR Integration",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {

struct WebSdrPreset {
    const char* name;
    const char* url;
};

static const WebSdrPreset WEBSDR_SITES[] = {
    { "Uni Twente (NL, 0-29 MHz)", "http://websdr.ewi.utwente.nl:8901/" },
    { "HackGreen (UK, 0-30 MHz)",  "http://hackgreensdr.org:8901/" },
    { "K3FEF (USA, 0-30 MHz)",     "http://websdr.k3fef.com:8901/" },
};

struct WebSdrModeBtn {
    const char* label;
    const char* jsMode;
};

static const WebSdrModeBtn WEBSDR_MODES[] = {
    { "AM",  "am" },
    { "USB", "usb" },
    { "LSB", "lsb" },
    { "CW",  "cw" },
    { "FM",  "fm" },
    { "AMS", "amsync" },
};

struct HfBandSpan {
    double minKHz;
    double maxKHz;
    const char* label;
};

static const HfBandSpan HF_BAND_SPANS[] = {
    {    75.0,    80.0, "DCF77" },
    {   148.0,   283.0, "LW" },
    {   531.0,  1602.0, "MW" },
    {  1810.0,  2000.0, "160m" },
    {  3500.0,  3800.0, "80m" },
    {  4620.0,  4635.0, "UVB76" },
    {  5900.0,  6200.0, "49m" },
    {  7000.0,  7200.0, "40m" },
    {  9400.0,  9900.0, "31m" },
    { 10100.0, 10150.0, "30m" },
    { 11600.0, 12100.0, "25m" },
    { 14000.0, 14350.0, "20m" },
    { 17480.0, 17900.0, "16m" },
    { 21000.0, 21450.0, "15m" },
    { 26965.0, 27405.0, "CB" },
    { 28000.0, 29700.0, "10m" },
};

static const char* autoModeForKHz(double kHz) {
    if (kHz >= 65.0 && kHz <= 95.0) return "cw";
    if (kHz <= 1710.0) return "am";
    if (kHz >= 3500.0 && kHz <= 4000.0) return "lsb";
    if (kHz >= 4620.0 && kHz <= 4635.0) return "usb";
    if (kHz >= 5800.0 && kHz <= 6300.0) return "am";
    if (kHz >= 7040.0 && kHz <= 7085.0) return "usb";
    if (kHz >= 7000.0 && kHz < 7200.0) return "lsb";
    if (kHz >= 7200.0 && kHz <= 9950.0) return "am";
    if (kHz >= 14000.0 && kHz < 26500.0) return "usb";
    if (kHz >= 26900.0 && kHz <= 27500.0) return "am";
    if (kHz >= 28000.0) return "usb";
    return nullptr;
}

static const int CDP_PORT = 19222;
static const char* PW_SINK_NAME = "sdrpp_websdr_sink";

size_t curlWriteCb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(static_cast<const char*>(ptr), size * nmemb);
    return size * nmemb;
}

std::string httpGetLocal(const std::string& url) {
    std::string body;
    CURL* curl = curl_easy_init();
    if (!curl) { return body; }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) { body.clear(); }
    curl_easy_cleanup(curl);
    return body;
}

std::vector<uint8_t> base64Decode(const std::string& input) {
    std::string clean;
    clean.reserve(input.size());
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=') {
            clean.push_back((char)c);
        }
    }
    if (clean.empty() || (clean.size() % 4) != 0) { return {}; }
    std::vector<uint8_t> out((clean.size() / 4) * 3 + 4);
    int len = EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char*>(clean.data()), (int)clean.size());
    if (len < 0) { return {}; }
    size_t pad = 0;
    if (!clean.empty() && clean[clean.size() - 1] == '=') { pad++; }
    if (clean.size() >= 2 && clean[clean.size() - 2] == '=') { pad++; }
    if ((size_t)len >= pad) { len -= (int)pad; }
    out.resize((size_t)len);
    return out;
}

#ifndef _WIN32
bool ensurePipewireNullSink() {
    std::string check = "pactl list short sinks 2>/dev/null | grep -q " + std::string(PW_SINK_NAME);
    if (std::system(check.c_str()) == 0) { return true; }
    std::string cmd = "pactl load-module module-null-sink sink_name=" + std::string(PW_SINK_NAME) +
                      " sink_properties=device.description=SDRpp_WebSDR >/dev/null 2>&1";
    return std::system(cmd.c_str()) == 0;
}

void killProcessGroupClean(std::atomic<pid_t>& pidAtom) {
    pid_t p = pidAtom.exchange(-1);
    if (p <= 0) { return; }
    kill(-p, SIGTERM);
    kill(p, SIGTERM);
    for (int i = 0; i < 15; i++) {
        int status = 0;
        pid_t r = waitpid(p, &status, WNOHANG);
        if (r == p || r < 0) { return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    kill(-p, SIGKILL);
    kill(p, SIGKILL);
    int status = 0;
    waitpid(p, &status, 0);
}
#endif

struct PendingCmd {
    enum Type { EVAL_JS, CLICK_WF } type = EVAL_JS;
    std::string js;
    float relX = 0.5f;
    float relY = 0.5f;
};

} // namespace

class WebSDRSourceModule : public ModuleManager::Instance {
public:
    WebSDRSourceModule(std::string name) {
        this->name = name;

        config.acquire();
        bool changed = false;
        if (!config.conf.contains("url")) { config.conf["url"] = "http://websdr.ewi.utwente.nl:8901/"; changed = true; }
        if (!config.conf.contains("mode")) { config.conf["mode"] = "am"; changed = true; }
        if (!config.conf.contains("showWfWindow")) { config.conf["showWfWindow"] = true; changed = true; }
        if (!config.conf.contains("squelch")) { config.conf["squelch"] = false; changed = true; }
        if (!config.conf.contains("autonotch")) { config.conf["autonotch"] = false; changed = true; }
        if (!config.conf.contains("noisered")) { config.conf["noisered"] = false; changed = true; }

        std::string u = config.conf["url"];
        snprintf(urlBuf, sizeof(urlBuf), "%s", u.c_str());
        currentMode = config.conf["mode"];
        showWfWindow = config.conf["showWfWindow"];
        squelchOn = config.conf["squelch"];
        autonotchOn = config.conf["autonotch"];
        noiseredOn = config.conf["noisered"];
        config.release(changed);

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        sigpath::sourceManager.registerSource("WebSDR (Uni Twente)", &handler);
    }

    ~WebSDRSourceModule() {
        MainWindow::clearDockedTopPanel(this);
        stop(this);
        if (wfTexId != 0) {
            glDeleteTextures(1, &wfTexId);
            wfTexId = 0;
        }
        sigpath::sourceManager.unregisterSource("WebSDR (Uni Twente)");
    }

    void postInit() override {}

    void enable() override { enabled = true; }

    void disable() override {
        stop(this);
        enabled = false;
    }

    bool isEnabled() override { return enabled; }

private:
    static void drawDockedWaterfallStatic(float availW, void* ctx) {
        ((WebSDRSourceModule*)ctx)->drawDockedWaterfall(availW);
    }

    void syncDockedPanel() {
        if (showWfWindow) {
            MainWindow::setDockedTopPanel(drawDockedWaterfallStatic, this);
        } else {
            MainWindow::clearDockedTopPanel(this);
        }
    }

    static void menuSelected(void* ctx) {
        auto* _this = (WebSDRSourceModule*)ctx;
        core::setInputSampleRate(12000.0);
        _this->syncDockedPanel();
        flog::info("WebSDRSourceModule '{}': Menu Select (12000 Hz Native Baseband)", _this->name);
    }

    static void menuDeselected(void* ctx) {
        auto* _this = (WebSDRSourceModule*)ctx;
        MainWindow::clearDockedTopPanel(_this);
        flog::info("WebSDRSourceModule '{}': Menu Deselect", _this->name);
    }

    static void start(void* ctx) {
        auto* _this = (WebSDRSourceModule*)ctx;
        if (_this->running.load()) { return; }

        if (gui::waterfall.vfos.count("Radio")) {
            gui::waterfall.selectedVFO = "Radio";
            gui::waterfall.selectedVFOChanged = true;
            tuner::centerTuning("Radio", _this->freq.load());
        }
        gui::waterfall.setViewBandwidth(12000.0);
        gui::waterfall.setViewOffset(0.0);
        if (core::modComManager.interfaceExists("Radio") &&
            core::modComManager.getModuleName("Radio") == "radio") {
            int rawMode = RADIO_IFACE_MODE_RAW;
            float rawBw = 3500.0f;
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_MODE, &rawMode, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_BANDWIDTH, &rawBw, NULL);
        }

        _this->stream.clearWriteStop();
        _this->abortRequested.store(false);
        _this->running.store(true);
        _this->cdpReady.store(false);

        {
            std::lock_guard<std::mutex> lk(_this->cmdMtx);
            _this->cmdQueue.clear();
        }
        {
            std::lock_guard<std::mutex> lk(_this->statusMtx);
            _this->statusMsg = "Starte Headless Chromium & PipeWire...";
            _this->smeterText = "--";
            _this->smeterPeakText = "--";
            _this->bwText = "--";
            _this->usersText = "--";
            _this->webAudioState = "starting";
        }

        _this->audioThread = std::thread(&WebSDRSourceModule::audioWorker, _this);
        _this->cdpThread = std::thread(&WebSDRSourceModule::cdpWorker, _this);
        flog::info("WebSDRSourceModule '{}': Start ({})", _this->name, _this->urlBuf);
    }

    void cleanupProcesses() {
#ifdef _WIN32
        std::lock_guard<std::mutex> lk(winProcMtx);
        if (chromeProcHandle != NULL) {
            ::TerminateProcess(chromeProcHandle, 0);
            ::WaitForSingleObject(chromeProcHandle, 1500);
            ::CloseHandle(chromeProcHandle);
            chromeProcHandle = NULL;
        }
#else
        killProcessGroupClean(parecPid);
        killProcessGroupClean(chromePid);
#endif
    }

    static void stop(void* ctx) {
        auto* _this = (WebSDRSourceModule*)ctx;
        if (!_this->running.load() && !_this->audioThread.joinable() && !_this->cdpThread.joinable()) {
            _this->cleanupProcesses();
            return;
        }

        _this->running.store(false);
        _this->abortRequested.store(true);
        _this->cdpReady.store(false);
        _this->stream.stopWriter();
        _this->cdpWs.abort();
        _this->cmdCv.notify_all();

        _this->cleanupProcesses();

        if (_this->audioThread.joinable()) { _this->audioThread.join(); }
        if (_this->cdpThread.joinable()) { _this->cdpThread.join(); }
        _this->cdpWs.disconnect();
        _this->stream.clearWriteStop();

        {
            std::lock_guard<std::mutex> lk(_this->statusMtx);
            if (_this->statusMsg.rfind("Fehler:", 0) != 0) {
                _this->statusMsg = "Getrennt";
            }
        }
        flog::info("WebSDRSourceModule '{}': Stop", _this->name);
    }

    static void tune(double freqHz, void* ctx) {
        auto* _this = (WebSDRSourceModule*)ctx;
        double prevKHz = _this->freq.load() / 1000.0;
        double clampedHz = std::clamp(freqHz, 0.0, 30000000.0);
        _this->freq.store(clampedHz);

        double kHz = clampedHz / 1000.0;
        // Ignore echo back from WebSDR waterfall click that already updated webFreqKHz
        if (std::fabs(kHz - _this->lastWebClickedKHz.load()) < 0.05) {
            return;
        }
        std::string newModeJs;
        if (std::fabs(kHz - prevKHz) > 25.0) {
            if (const char* m = autoModeForKHz(kHz)) {
                if (_this->currentMode != m) {
                    _this->currentMode = m;
                    config.acquire();
                    config.conf["mode"] = _this->currentMode;
                    config.release(true);
                    newModeJs = std::string("if(typeof set_mode==='function')set_mode('") + m + "');";
                }
            }
        }
        if (_this->running.load()) {
            char js[256];
            snprintf(js, sizeof(js), "%sif(typeof setfreqb==='function')setfreqb(%.3f);",
                     newModeJs.c_str(), kHz);
            _this->enqueueJs(js);
        }
    }

    void enqueueJs(const std::string& js) {
        {
            std::lock_guard<std::mutex> lk(cmdMtx);
            cmdQueue.push_back({ PendingCmd::EVAL_JS, js, 0.0f, 0.0f });
        }
        cmdCv.notify_all();
    }

    void enqueueWfClick(float relX, float relY) {
        {
            std::lock_guard<std::mutex> lk(cmdMtx);
            cmdQueue.push_back({ PendingCmd::CLICK_WF, "", relX, relY });
        }
        cmdCv.notify_all();
    }

    void setStatus(const std::string& msg) {
        std::lock_guard<std::mutex> lk(statusMtx);
        statusMsg = msg;
    }

    void audioWorker() {
#ifdef _WIN32
        // On Windows, headless Chrome/Edge plays WebAudio directly to the system audio output;
        // feed paced 12 kHz baseband timing frames into SDR++ so the waterfall and DSP stay active.
        const size_t chunkFrames = 256;
        while (running.load() && !abortRequested.load()) {
            std::memset(stream.writeBuf, 0, chunkFrames * sizeof(dsp::complex_t));
            audioRmsDb.store(-60.0f);
            if (!stream.swap((int)chunkFrames)) {
                break;
            }
            audioFrames.fetch_add(chunkFrames);
            std::this_thread::sleep_for(std::chrono::milliseconds(21));
        }
#else
        if (!ensurePipewireNullSink()) {
            flog::warn("WebSDRSourceModule: pactl module-null-sink fehlgeschlagen");
        }

        int pipefd[2];
        if (pipe(pipefd) != 0) {
            setStatus("Fehler: Audio-Pipe fehlgeschlagen");
            return;
        }

        std::string monitorDev = std::string(PW_SINK_NAME) + ".monitor";
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            close(pipefd[1]);
            for (int fd = 3; fd < 1024; fd++) {
                ::close(fd);
            }
            const char* argv[] = {
                "parec",
                "-d", monitorDev.c_str(),
                "--format=float32le",
                "--rate=12000",
                "--channels=2",
                "--latency-msec=35",
                nullptr
            };
            execvp("parec", const_cast<char* const*>(argv));
            _exit(127);
        }

        close(pipefd[1]);
        if (pid < 0) {
            close(pipefd[0]);
            setStatus("Fehler: fork(parec) fehlgeschlagen");
            return;
        }
        parecPid.store(pid);

        const size_t chunkFrames = 256;
        const size_t chunkBytes = chunkFrames * sizeof(dsp::complex_t);
        std::vector<uint8_t> rawBuf(chunkBytes);
        size_t fill = 0;

        while (running.load() && !abortRequested.load()) {
            struct pollfd pfd{pipefd[0], POLLIN, 0};
            int pr = ::poll(&pfd, 1, 200);
            if (pr < 0) {
                if (errno == EINTR) { continue; }
                break;
            }
            if (pr == 0) { continue; }

            ssize_t n = ::read(pipefd[0], rawBuf.data() + fill, chunkBytes - fill);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) { continue; }
                break;
            }
            fill += (size_t)n;
            if (fill < chunkBytes) { continue; }

            std::memcpy(stream.writeBuf, rawBuf.data(), chunkBytes);
            fill = 0;

            double sumSq = 0.0;
            for (size_t i = 0; i < chunkFrames; i++) {
                float l = std::clamp(stream.writeBuf[i].re * 2.0f, -0.98f, 0.98f);
                float r = std::clamp(stream.writeBuf[i].im * 2.0f, -0.98f, 0.98f);
                stream.writeBuf[i].re = l;
                stream.writeBuf[i].im = r;
                sumSq += (double)(l * l + r * r) * 0.5;
            }
            float rms = (float)std::sqrt(sumSq / (double)chunkFrames);
            audioRmsDb.store(20.0f * std::log10(std::max(rms, 1e-6f)));

            if (!stream.swap((int)chunkFrames)) {
                break;
            }
            audioFrames.fetch_add(chunkFrames);
        }

        close(pipefd[0]);
        killProcessGroupClean(parecPid);
#endif
    }

    bool spawnChromium(const std::string& targetUrl) {
#ifdef _WIN32
        cleanupProcesses();
        char tmpDir[MAX_PATH] = "";
        ::GetTempPathA(MAX_PATH, tmpDir);
        std::string profileDir = std::string(tmpDir) + "sdrpp_websdr_profile";

        std::vector<std::string> candidates = {
            "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
            "C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
            "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
            "C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe"
        };
        if (const char* localApp = std::getenv("LOCALAPPDATA")) {
            candidates.push_back(std::string(localApp) + "\\Google\\Chrome\\Application\\chrome.exe");
            candidates.push_back(std::string(localApp) + "\\Microsoft\\Edge\\Application\\msedge.exe");
        }
        std::string exePath = "msedge.exe";
        for (const auto& c : candidates) {
            if (::GetFileAttributesA(c.c_str()) != INVALID_FILE_ATTRIBUTES) {
                exePath = c;
                break;
            }
        }

        std::ostringstream cmd;
        cmd << "\"" << exePath << "\" --headless=new --remote-debugging-port=" << CDP_PORT
            << " --remote-allow-origins=* --autoplay-policy=no-user-gesture-required"
            << " --no-first-run --no-default-browser-check"
            << " --disable-background-timer-throttling --disable-renderer-backgrounding"
            << " --disable-features=CalculateNativeWinOcclusion"
            << " --user-data-dir=\"" << profileDir << "\" --window-size=1280,840 \"" << targetUrl << "\"";
        std::string cmdStr = cmd.str();
        std::vector<char> cmdMutable(cmdStr.begin(), cmdStr.end());
        cmdMutable.push_back('\0');

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        BOOL ok = ::CreateProcessA(
            NULL, cmdMutable.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi
        );
        if (!ok) {
            return false;
        }
        ::CloseHandle(pi.hThread);
        {
            std::lock_guard<std::mutex> lk(winProcMtx);
            chromeProcHandle = pi.hProcess;
        }
        return true;
#else
        std::system("pkill -f '/tmp/sdrpp_websdr[_]profile' 2>/dev/null || true");
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        std::string portArg = "--remote-debugging-port=" + std::to_string(CDP_PORT);
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            setenv("PULSE_SINK", PW_SINK_NAME, 1);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            for (int fd = 3; fd < 1024; fd++) {
                ::close(fd);
            }
            const char* argv[] = {
                "chromium",
                "--headless=new",
                portArg.c_str(),
                "--remote-allow-origins=*",
                "--autoplay-policy=no-user-gesture-required",
                "--no-first-run",
                "--no-default-browser-check",
                "--disable-background-timer-throttling",
                "--disable-renderer-backgrounding",
                "--disable-features=CalculateNativeWinOcclusion",
                "--user-data-dir=/tmp/sdrpp_websdr_profile",
                "--window-size=1280,840",
                targetUrl.c_str(),
                nullptr
            };
            execvp("chromium", const_cast<char* const*>(argv));
            _exit(127);
        }
        if (pid < 0) { return false; }
        chromePid.store(pid);
        return true;
#endif
    }

    bool cdpCall(const std::string& method, const nlohmann::json& params, nlohmann::json& outResult, int timeoutMs = 4000) {
        if (!cdpWs.isConnected()) { return false; }
        int id = nextCdpId++;
        nlohmann::json msg = {
            {"id", id},
            {"method", method},
            {"params", params}
        };
        if (!cdpWs.sendText(msg.dump())) { return false; }

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        std::vector<uint8_t> payload;
        uint8_t op = 0;

        while (running.load() && !abortRequested.load() && std::chrono::steady_clock::now() < deadline) {
            int rem = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            int rc = cdpWs.recvFrame(op, payload, std::clamp(rem, 50, 300));
            if (rc == 0) { continue; }
            if (rc < 0) { return false; }
            if (op != 0x01 || payload.empty()) { continue; }
            try {
                auto j = nlohmann::json::parse(payload.begin(), payload.end());
                if (j.contains("id") && j["id"].get<int>() == id) {
                    if (j.contains("error")) { return false; }
                    outResult = j.value("result", nlohmann::json::object());
                    return true;
                }
            } catch (...) {}
        }
        return false;
    }

    bool cdpEvalJson(const std::string& expr, nlohmann::json& outVal, int timeoutMs = 3000) {
        nlohmann::json params = {
            {"expression", expr},
            {"returnByValue", true},
            {"awaitPromise", false}
        };
        nlohmann::json res;
        if (!cdpCall("Runtime.evaluate", params, res, timeoutMs)) { return false; }
        if (res.contains("result") && res["result"].contains("value")) {
            outVal = res["result"]["value"];
            return true;
        }
        return false;
    }

    void cdpWorker() {
        std::string url = urlBuf;
        if (!spawnChromium(url)) {
            setStatus("Fehler: Chromium konnte nicht gestartet werden");
            running.store(false);
            return;
        }

        // Wait for DevTools page target
        std::string wsPath;
        char listUrl[64];
        snprintf(listUrl, sizeof(listUrl), "http://127.0.0.1:%d/json/list", CDP_PORT);

        for (int i = 0; i < 45 && running.load() && !abortRequested.load(); i++) {
            std::string body = httpGetLocal(listUrl);
            if (!body.empty()) {
                try {
                    auto arr = nlohmann::json::parse(body);
                    if (arr.is_array()) {
                        for (const auto& t : arr) {
                            if (t.value("type", "") == "page") {
                                std::string wsUrl = t.value("webSocketDebuggerUrl", "");
                                size_t p = wsUrl.find("/devtools/");
                                if (p != std::string::npos) {
                                    wsPath = wsUrl.substr(p);
                                    break;
                                }
                            }
                        }
                    }
                } catch (...) {}
            }
            if (!wsPath.empty()) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        if (wsPath.empty() || !running.load() || abortRequested.load()) {
            setStatus("Fehler: Chromium DevTools nicht erreichbar");
            running.store(false);
            return;
        }

        std::string wsErr;
        if (!cdpWs.connect("127.0.0.1", CDP_PORT, wsPath, false, wsErr)) {
            setStatus("Fehler: CDP-WebSocket (" + wsErr + ")");
            running.store(false);
            return;
        }

        setStatus("Lade WebSDR-Seite...");

        // Wait until PA3FWM scripts finish loading
        bool pageLoaded = false;
        for (int i = 0; i < 40 && running.load() && !abortRequested.load(); i++) {
            nlohmann::json v;
            if (cdpEvalJson("typeof setfreqb === 'function' && !!document.getElementById('wfcontainer')", v, 1500) &&
                v.is_boolean() && v.get<bool>()) {
                pageLoaded = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        if (!pageLoaded || !running.load() || abortRequested.load()) {
            setStatus("Fehler: WebSDR-Seite reagierte nicht rechtzeitig");
            running.store(false);
            return;
        }

        // Initial resume audio + tune + mode + zoom waterfall setup
        {
            double initKHz = std::clamp(freq.load() / 1000.0, 0.0, 30000.0);
            if (const char* initAuto = autoModeForKHz(initKHz)) {
                if (currentMode != initAuto) {
                    currentMode = initAuto;
                }
            }
            char initJs[1024];
            snprintf(initJs, sizeof(initJs),
                "try{if(window.soundapplet&&soundapplet.audioresume)soundapplet.audioresume();}catch(e){}"
                "try{if(document.ct&&document.ct.state==='suspended')document.ct.resume();}catch(e){}"
                "try{var sbtn=document.getElementById('audiostartbutton');if(sbtn&&sbtn.style.display!=='none'){var b=sbtn.querySelector('input');if(b)b.click();}}catch(e){}"
                "try{if(typeof set_mode==='function')set_mode('%s');}catch(e){}"
                "try{if(typeof setfreqb==='function')setfreqb(%.3f);}catch(e){}"
                "try{if(typeof waterfallspeed==='function')waterfallspeed(2);}catch(e){}"
                "try{if(typeof waterfallheight==='function')waterfallheight(200);}catch(e){}"
                "try{var wc=document.getElementById('wfcontainer');if(wc)wc.scrollIntoView({block:'nearest'});}catch(e){}",
                currentMode.c_str(), initKHz);
            nlohmann::json dummy;
            cdpEvalJson(initJs, dummy, 2500);
        }

        // Apply saved DSP checkboxes if needed
        if (squelchOn) { enqueueJs("var e=document.getElementById('squelchcheckbox');if(e&&!e.checked)e.click();"); }
        if (autonotchOn) { enqueueJs("var e=document.getElementById('autonotchcheckbox');if(e&&!e.checked)e.click();"); }
        if (noiseredOn) { enqueueJs("var e=document.getElementById('noiseredcheckbox');if(e&&!e.checked)e.click();"); }

        cdpReady.store(true);
        setStatus("Verbunden (Uni Twente Live)");
        flog::info("WebSDRSourceModule: Uni Twente HTML5 Client aktiv");

        auto lastPoll = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);
        uint32_t lutRgba[256];
        auto buildLut = [&]() {
            auto it = colormaps::maps.find("Turbo");
            if (it == colormaps::maps.end() && !colormaps::maps.empty()) {
                it = colormaps::maps.begin();
            }
            if (it != colormaps::maps.end() && it->second.entryCount > 1 && it->second.map != nullptr) {
                float* m = it->second.map;
                int cnt = it->second.entryCount;
                for (int i = 0; i < 256; i++) {
                    float pos = ((float)i / 255.0f) * (float)(cnt - 1);
                    int i0 = std::clamp((int)pos, 0, cnt - 1);
                    int i1 = std::min(i0 + 1, cnt - 1);
                    float f = pos - (float)i0;
                    uint8_t r = (uint8_t)std::clamp(m[i0 * 3]     * (1.0f - f) + m[i1 * 3]     * f, 0.0f, 255.0f);
                    uint8_t g = (uint8_t)std::clamp(m[i0 * 3 + 1] * (1.0f - f) + m[i1 * 3 + 1] * f, 0.0f, 255.0f);
                    uint8_t b = (uint8_t)std::clamp(m[i0 * 3 + 2] * (1.0f - f) + m[i1 * 3 + 2] * f, 0.0f, 255.0f);
                    lutRgba[i] = ((uint32_t)255 << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
                }
            } else {
                for (int i = 0; i < 256; i++) {
                    uint8_t r = (uint8_t)(i > 150 ? std::min(255, (i - 150) * 2) : 0);
                    uint8_t g = (uint8_t)(i > 60 ? std::min(255, (i - 60) * 2) : 0);
                    uint8_t b = (uint8_t)std::min(255, i * 2);
                    lutRgba[i] = ((uint32_t)255 << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
                }
            }
        };
        buildLut();
        double lastFmin = -1.0, lastFmax = -1.0;

        while (running.load() && !abortRequested.load() && cdpWs.isConnected()) {
            std::vector<PendingCmd> cmds;
            {
                std::unique_lock<std::mutex> lk(cmdMtx);
                if (cmdQueue.empty()) {
                    cmdCv.wait_for(lk, std::chrono::milliseconds(90));
                }
                cmds.swap(cmdQueue);
            }

            if (!running.load() || abortRequested.load()) { break; }

            for (const auto& c : cmds) {
                if (c.type == PendingCmd::EVAL_JS) {
                    nlohmann::json dummy;
                    cdpEvalJson(c.js, dummy, 2000);
                }
            }

            auto now = std::chrono::steady_clock::now();
            if (now - lastPoll >= std::chrono::milliseconds(130)) {
                lastPoll = now;
                nlohmann::json infoVal;
                const char* probeExpr =
                    "(function(){"
                    "try{if(document.ct&&document.ct.state==='suspended')document.ct.resume();}catch(e){}"
                    "try{if(window.soundapplet&&soundapplet.audioresume&&document.ct&&document.ct.state!=='running')soundapplet.audioresume();}catch(e){}"
                    "var b=(typeof band!=='undefined')?band:0;"
                    "var info=(typeof bi!=='undefined'&&bi[b])?bi[b]:null;"
                    "var ec=info?(info.effcenterfreq||14579.8):14579.8;"
                    "var esr=info?(info.effsamplerate||29159.6):29159.6;"
                    "var fmin=ec-esr*0.5, fmax=ec+esr*0.5;"
                    "var fi=document.querySelector('input[name=frequency]');"
                    "var fk=fi?(parseFloat(fi.value)||0):0;"
                    "var sm=document.getElementById('numericalsmeter');"
                    "var sp=document.getElementById('numericalsmeterpeak');"
                    "var bw=document.getElementById('numericalbandwidth6');"
                    "var us=document.getElementById('numusers2');"
                    "var b64=''; var w=1024; var rows=0; var full=false;"
                    "var div=document.getElementById('wfcdiv0')||document.getElementById('wfcontainer');"
                    "var c1=document.getElementById('wf1canvas0'); var c2=document.getElementById('wf2canvas0');"
                    "if(div&&(c1||c2)){"
                    "  w=(c1&&c1.width>0)?c1.width:((c2&&c2.width>0)?c2.width:1024);"
                    "  var dRect=div.getBoundingClientRect();"
                    "  var key=fmin.toFixed(2)+':'+fmax.toFixed(2);"
                    "  full=(window._sdrppSpanKey!==key);"
                    "  window._sdrppSpanKey=key;"
                    "  var r1=c1?c1.getBoundingClientRect():null;"
                    "  var r2=c2?c2.getBoundingClientRect():null;"
                    "  var d1=full&&c1&&c1.width>0&&c1.height>0?c1.getContext('2d').getImageData(0,0,c1.width,c1.height).data:null;"
                    "  var d2=full&&c2&&c2.width>0&&c2.height>0?c2.getContext('2d').getImageData(0,0,c2.width,c2.height).data:null;"
                    "  function rgbInt(d,i){"
                    "    var r=d[i],g=d[i+1],bl=d[i+2];"
                    "    if(r>220&&g>220&&bl>220)return 246;"
                    "    if(r>bl+40&&r>=g)return Math.min(242,Math.max(180,Math.round(235-(g*40/255))));"
                    "    if(g>=bl&&g>r)return Math.min(185,Math.max(140,Math.round(145+(r*40/255))));"
                    "    if(bl>=g&&g>r+20&&bl>70)return Math.min(140,Math.max(80,Math.round(80+(g*60/255))));"
                    "    return Math.min(80,Math.round((bl*80)/255));"
                    "  }"
                    "  var nRows=full?96:1;"
                    "  var out=new Uint8Array(w*nRows);"
                    "  for(var row=0;row<nRows;row++){"
                    "    var ys=dRect.top+(full?(row*2):2);"
                    "    var src=null; var baseOff=0;"
                    "    if(c1&&r1&&ys>=r1.top&&ys<r1.bottom){"
                    "      var ly1=Math.max(0,Math.min(c1.height-1,Math.floor(ys-r1.top)));"
                    "      if(full&&d1){src=d1;baseOff=ly1*w*4;}else{src=c1.getContext('2d').getImageData(0,ly1,w,1).data;baseOff=0;}"
                    "    }else if(c2&&r2&&ys>=r2.top&&ys<r2.bottom){"
                    "      var ly2=Math.max(0,Math.min(c2.height-1,Math.floor(ys-r2.top)));"
                    "      if(full&&d2){src=d2;baseOff=ly2*w*4;}else{src=c2.getContext('2d').getImageData(0,ly2,w,1).data;baseOff=0;}"
                    "    }"
                    "    if(!src)break;"
                    "    var dstOff=rows*w;"
                    "    for(var x=0;x<w;x++)out[dstOff+x]=rgbInt(src,baseOff+x*4);"
                    "    rows++;"
                    "  }"
                    "  var s='';for(var k=0;k<rows*w;k++)s+=String.fromCharCode(out[k]);"
                    "  b64=btoa(s);"
                    "}"
                    "return JSON.stringify({"
                    "sm:sm?sm.textContent:'?',sp:sp?sp.textContent:'?',"
                    "bw:bw?bw.textContent:'?',us:us?us.textContent:'?',"
                    "fk:fk,fmin:fmin,fmax:fmax,"
                    "md:(typeof mode!=='undefined')?mode:'',"
                    "lo:(typeof lo!=='undefined')?lo:-2.4,hi:(typeof hi!=='undefined')?hi:2.4,"
                    "au:document.ct?document.ct.state:'none',"
                    "w:w,rows:rows,full:full,b64:b64"
                    "});})()";

                if (cdpEvalJson(probeExpr, infoVal, 2000) && infoVal.is_string()) {
                    try {
                        auto j = nlohmann::json::parse(infoVal.get<std::string>());
                        double fk = j.value("fk", 0.0);
                        double fmin = j.value("fmin", 0.0);
                        double fmax = j.value("fmax", 29159.6);
                        double vlo = j.value("lo", -2.4);
                        double vhi = j.value("hi", 2.4);
                        std::string md = j.value("md", "");
                        std::string au = j.value("au", "none");
                        int rw = j.value("w", 1024);
                        int rcnt = j.value("rows", 0);
                        bool isFull = j.value("full", false);
                        std::string b64 = j.value("b64", "");

                        {
                            std::lock_guard<std::mutex> lk(statusMtx);
                            smeterText = j.value("sm", "?");
                            smeterPeakText = j.value("sp", "?");
                            bwText = j.value("bw", "?");
                            usersText = j.value("us", "?");
                            webAudioState = au;
                            statusMsg = (au == "running")
                                ? "Verbunden | 12 kHz WebAudio & Native Panorama"
                                : ("Verbunden (Audio: " + au + ")");
                        }

                        if (!b64.empty() && rw == 1024 && rcnt > 0) {
                            auto bytes = base64Decode(b64);
                            if ((int)bytes.size() >= rw * rcnt) {
                                std::lock_guard<std::mutex> lk(wfMtx);
                                const int W = 1024;
                                const int H = 96;
                                if (wfIntBuf.size() != (size_t)(W * H)) {
                                    wfIntBuf.assign(W * H, 0);
                                    wfRgba.assign(W * H * 4, 0);
                                    specLive.assign(W, 0.0f);
                                    specPeak.assign(W, 0.0f);
                                }
                                bool rangeChanged = (std::fabs(fmin - lastFmin) > 0.1 || std::fabs(fmax - lastFmax) > 0.1);
                                lastFmin = fmin;
                                lastFmax = fmax;
                                viewFMinKHz = fmin;
                                viewFMaxKHz = fmax;
                                webLoKHz = vlo;
                                webHiKHz = vhi;
                                if (!md.empty()) { webReportedMode = md; }

                                if (isFull || rangeChanged) {
                                    std::fill(wfIntBuf.begin(), wfIntBuf.end(), 0);
                                    std::fill(specPeak.begin(), specPeak.end(), 0.0f);
                                    int copyRows = std::min(rcnt, H);
                                    for (int r = 0; r < copyRows; r++) {
                                        std::memcpy(&wfIntBuf[r * W], &bytes[r * W], W);
                                    }
                                    for (int x = 0; x < W; x++) {
                                        float v = (float)wfIntBuf[x];
                                        specLive[x] = v;
                                        specPeak[x] = v;
                                    }
                                } else {
                                    // Scroll waterfall down 1 row and insert newest row at top
                                    std::memmove(&wfIntBuf[W], &wfIntBuf[0], (size_t)((H - 1) * W));
                                    std::memcpy(&wfIntBuf[0], bytes.data(), W);
                                    for (int x = 0; x < W; x++) {
                                        float v = (float)bytes[x];
                                        specLive[x] = specLive[x] * 0.45f + v * 0.55f;
                                        specPeak[x] = std::max(specPeak[x] - 0.7f, specLive[x]);
                                    }
                                }

                                // Rebuild RGBA using cached Turbo colormap LUT
                                uint32_t* dst = reinterpret_cast<uint32_t*>(wfRgba.data());
                                for (int idx = 0; idx < W * H; idx++) {
                                    dst[idx] = lutRgba[wfIntBuf[idx]];
                                }
                                wfImgW = W;
                                wfImgH = H;
                                wfDirty = true;
                            }
                        }

                        if (fk > 0.0 && std::fabs(fk - (freq.load() / 1000.0)) > 0.15) {
                            lastWebClickedKHz.store(fk);
                            freq.store(fk * 1000.0);
                            pendingGuiFreqHz.store(fk * 1000.0);
                        }
                    } catch (...) {}
                }
            }
        }

        cdpReady.store(false);
        cdpWs.disconnect();
        if (running.load() && !abortRequested.load()) {
            setStatus("Fehler: WebSDR-Verbindung verloren");
        }
    }

    void tunePreset(double freqHz, const std::string& modeStr) {
        currentMode = modeStr;
        config.acquire();
        config.conf["mode"] = currentMode;
        config.release(true);

        if (running.load()) {
            enqueueJs("if(typeof set_mode==='function')set_mode('" + currentMode + "');");
        }

        if (gui::waterfall.vfos.count("Radio")) {
            gui::waterfall.selectedVFO = "Radio";
            gui::waterfall.selectedVFOChanged = true;
            tuner::centerTuning("Radio", freqHz);
        } else {
            tuner::iqTuning(freqHz);
        }
    }

    void applyPendingGuiFreq() {
        double pf = pendingGuiFreqHz.exchange(-1.0);
        if (pf > 0.0) {
            if (gui::waterfall.vfos.count("Radio")) {
                tuner::centerTuning("Radio", pf);
            } else {
                tuner::iqTuning(pf);
            }
        }
    }

    void drawDockedWaterfall(float availW) {
        if (!showWfWindow) { return; }
        applyPendingGuiFreq();

        int texW = 0, texH = 0;
        double fmin = 0.0, fmax = 29159.6, vlo = -2.4, vhi = 2.4;
        std::vector<float> localLive, localPeak;
        {
            std::lock_guard<std::mutex> lk(wfMtx);
            texW = wfImgW;
            texH = wfImgH;
            fmin = viewFMinKHz;
            fmax = viewFMaxKHz;
            vlo = webLoKHz;
            vhi = webHiKHz;
            localLive = specLive;
            localPeak = specPeak;
            if (wfDirty && !wfRgba.empty() && texW > 0 && texH > 0) {
                if (wfTexId == 0) {
                    glGenTextures(1, &wfTexId);
                }
                glBindTexture(GL_TEXTURE_2D, wfTexId);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, texW, texH, 0, GL_RGBA, GL_UNSIGNED_BYTE, wfRgba.data());
                wfDirty = false;
            }
        }

        float dispW = std::max(280.0f, availW - 14.0f * style::uiScale);
        float gutterW = 34.0f * style::uiScale;
        float plotW = std::max(220.0f, dispW - gutterW);
        float specH = 84.0f * style::uiScale;
        float wfH = 108.0f * style::uiScale;
        float panelH = specH + wfH + 44.0f * style::uiScale;

        ImGui::BeginChild("##_utw_docked_wf", ImVec2(availW, panelH), true, ImGuiWindowFlags_NoScrollbar);

        // Single clean Panorama Toolbar
        ImGui::TextColored(cdpReady.load() ? ImVec4(0.22f, 0.78f, 0.96f, 1.0f) : ImVec4(0.95f, 0.62f, 0.25f, 1.0f),
                           "Uni Twente");
        ImGui::SameLine();
        char spanBuf[48];
        if ((fmax - fmin) >= 2000.0) {
            snprintf(spanBuf, sizeof(spanBuf), "%.1f-%.1f MHz", fmin / 1000.0, fmax / 1000.0);
        } else {
            snprintf(spanBuf, sizeof(spanBuf), "%.0f-%.0f kHz", fmin, fmax);
        }
        ImGui::TextDisabled("%s", spanBuf);

        ImGui::SameLine(0.0f, 10.0f * style::uiScale);
        if (ImGui::SmallButton("0-29M##_utw_wzall")) { enqueueJs("if(typeof wfset==='function')wfset(4);"); }
        ImGui::SameLine();
        if (ImGui::SmallButton("LW/MW##_utw_lwmw")) { enqueueJs("if(typeof setfreqb==='function')setfreqb(198);if(typeof set_mode==='function')set_mode('am');if(typeof wfset==='function')wfset(2);"); }
        ImGui::SameLine();
        if (ImGui::SmallButton("Band##_utw_wzbd")) { enqueueJs("if(typeof wfset==='function')wfset(3);"); }
        ImGui::SameLine();
        if (ImGui::SmallButton("+##_utw_wzp")) { enqueueJs("if(typeof wfset==='function')wfset(0);"); }
        ImGui::SameLine();
        if (ImGui::SmallButton("-##_utw_wzm")) { enqueueJs("if(typeof wfset==='function')wfset(1);"); }

        ImGui::SameLine(0.0f, 12.0f * style::uiScale);
        for (int m = 0; m < (int)(sizeof(WEBSDR_MODES) / sizeof(WEBSDR_MODES[0])); m++) {
            if (m > 0) { ImGui::SameLine(); }
            bool act = (currentMode == WEBSDR_MODES[m].jsMode);
            if (act) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.04f, 0.56f, 0.84f, 1.0f)); }
            if (ImGui::SmallButton(CONCAT(WEBSDR_MODES[m].label, "##_utw_wm"))) {
                currentMode = WEBSDR_MODES[m].jsMode;
                config.acquire();
                config.conf["mode"] = currentMode;
                config.release(true);
                enqueueJs("if(typeof set_mode==='function')set_mode('" + currentMode + "');");
            }
            if (act) { ImGui::PopStyleColor(); }
        }

        float rightBtnsX = availW - 114.0f * style::uiScale;
        if (rightBtnsX > ImGui::GetCursorPosX() + 12.0f) {
            ImGui::SameLine(rightBtnsX);
        } else {
            ImGui::SameLine();
        }
        if (showPeakHold) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.48f, 0.08f, 0.90f)); }
        if (ImGui::SmallButton("Spitze##_utw_pk")) {
            showPeakHold = !showPeakHold;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Maximalwert-Kurve ein/aus (Rechtsklick = Zuruecksetzen)");
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                std::lock_guard<std::mutex> lk(wfMtx);
                std::fill(specPeak.begin(), specPeak.end(), 0.0f);
            }
        }
        if (showPeakHold) { ImGui::PopStyleColor(); }
        ImGui::SameLine();
        if (ImGui::SmallButton("Aus##_utw_wclose")) {
            showWfWindow = false;
            MainWindow::clearDockedTopPanel(this);
            config.acquire();
            config.conf["showWfWindow"] = false;
            config.release(true);
        }

        // Upper Native Vector Live Spectrum Plot (86px) with dedicated 34px Y-Axis Gutter
        ImVec2 rowOrigin = ImGui::GetCursorScreenPos();
        ImVec2 gMin = rowOrigin;
        ImVec2 sMin(rowOrigin.x + gutterW, rowOrigin.y);
        ImVec2 sMax(sMin.x + plotW, sMin.y + specH);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(gMin, sMax, IM_COL32(6, 10, 17, 255));
        dl->AddRectFilled(gMin, ImVec2(sMin.x, sMax.y), IM_COL32(10, 15, 24, 255));
        dl->AddLine(ImVec2(sMin.x, sMin.y), ImVec2(sMin.x, sMax.y), IM_COL32(37, 53, 77, 220), 1.0f);
        dl->AddRect(gMin, sMax, IM_COL32(37, 53, 77, 220));

        // Horizontal dB Grid Lines & Gutter-Aligned Labels
        for (int g = 1; g <= 3; g++) {
            float gy = sMin.y + (specH * (float)g) / 4.0f;
            dl->AddLine(ImVec2(sMin.x, gy), ImVec2(sMax.x, gy), IM_COL32(30, 44, 66, 160), 1.0f);
            char dbLbl[12];
            snprintf(dbLbl, sizeof(dbLbl), "%d", -25 - g * 20);
            ImVec2 dSz = ImGui::CalcTextSize(dbLbl);
            dl->AddText(ImVec2(gMin.x + (gutterW - dSz.x) * 0.5f, gy - dSz.y * 0.5f),
                        IM_COL32(148, 163, 184, 210), dbLbl);
        }

        double span = std::max(1.0, fmax - fmin);
        // Collision-free HF Vector Band Labels along top ribbon (min 16px gap)
        float lastLabelRight = sMin.x + 2.0f;
        for (const auto& bs : HF_BAND_SPANS) {
            if (bs.maxKHz < fmin || bs.minKHz > fmax) { continue; }
            float x0 = sMin.x + (float)((std::max(bs.minKHz, fmin) - fmin) / span) * plotW;
            float x1 = sMin.x + (float)((std::min(bs.maxKHz, fmax) - fmin) / span) * plotW;
            dl->AddRectFilled(ImVec2(x0, sMin.y), ImVec2(std::max(x1, x0 + 2.0f), sMin.y + 14.0f),
                              IM_COL32(14, 165, 233, 38));
            ImVec2 tSz = ImGui::CalcTextSize(bs.label);
            float tx = std::clamp((x0 + x1) * 0.5f - tSz.x * 0.5f, sMin.x + 2.0f, sMax.x - tSz.x - 2.0f);
            if (tx > lastLabelRight + (16.0f * style::uiScale)) {
                dl->AddText(ImVec2(tx, sMin.y + 1.0f), IM_COL32(180, 194, 214, 225), bs.label);
                lastLabelRight = tx + tSz.x;
            }
        }

        // Amber Peak-Hold & Cyan Live RF Spectrum Traces
        if (localLive.size() == 1024) {
            const float padTop = 17.0f * style::uiScale;
            const float padBot = 3.0f * style::uiScale;
            const float plotH = std::max(20.0f, specH - padTop - padBot);
            const int step = 2; // 512 polyline vertices for crisp speed
            std::vector<ImVec2> livePts;
            std::vector<ImVec2> peakPts;
            livePts.reserve(512);
            peakPts.reserve(512);
            for (int i = 0; i < 1024; i += step) {
                float px = sMin.x + ((float)i / 1023.0f) * plotW;
                float nv = std::clamp(localLive[i] / 255.0f, 0.0f, 1.0f);
                float py = sMax.y - padBot - nv * plotH;
                livePts.push_back(ImVec2(px, py));
                if (showPeakHold && localPeak.size() == 1024) {
                    float pv = std::clamp(localPeak[i] / 255.0f, 0.0f, 1.0f);
                    peakPts.push_back(ImVec2(px, sMax.y - padBot - pv * plotH));
                }
            }
            if (showPeakHold && peakPts.size() > 1) {
                dl->AddPolyline(peakPts.data(), (int)peakPts.size(), IM_COL32(245, 158, 11, 185), ImDrawFlags_None, 1.2f);
            }
            if (livePts.size() > 1) {
                // Translucent cyan fill under live curve
                for (size_t k = 0; k + 1 < livePts.size(); k++) {
                    dl->AddQuadFilled(livePts[k], livePts[k + 1],
                                      ImVec2(livePts[k + 1].x, sMax.y - padBot),
                                      ImVec2(livePts[k].x, sMax.y - padBot),
                                      IM_COL32(14, 165, 233, 42));
                }
                dl->AddPolyline(livePts.data(), (int)livePts.size(), IM_COL32(56, 189, 248, 255), ImDrawFlags_None, 1.5f);
            }
        }

        ImGui::Dummy(ImVec2(dispW, specH));
        bool specHovered = ImGui::IsItemHovered();

        // Lower Native SDR++ Turbo Waterfall (118px) aligned under plotW
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + gutterW);
        ImVec2 wMin = ImGui::GetCursorScreenPos();
        ImVec2 wMax(wMin.x + plotW, wMin.y + wfH);
        dl->AddRectFilled(ImVec2(gMin.x, wMin.y), ImVec2(sMin.x, wMax.y), IM_COL32(10, 15, 24, 255));
        dl->AddText(ImVec2(gMin.x + 5.0f * style::uiScale, wMin.y + 4.0f), IM_COL32(100, 116, 139, 190), "dB");
        if (wfTexId != 0 && texW > 0 && texH > 0) {
            ImGui::Image((ImTextureID)(uintptr_t)wfTexId, ImVec2(plotW, wfH));
        } else {
            dl->AddRectFilled(wMin, wMax, IM_COL32(5, 8, 14, 255));
            ImGui::Dummy(ImVec2(plotW, wfH));
            dl->AddText(ImVec2(wMin.x + 12.0f, wMin.y + wfH * 0.45f), IM_COL32(148, 163, 184, 220),
                        "Empfange natives Uni-Twente-Spektrum...");
        }
        bool wfHovered = ImGui::IsItemHovered();

        // VFO Passband Highlight + Carrier Line across Spectrum & Waterfall
        double curKHz = freq.load() / 1000.0;
        if (curKHz >= fmin && curKHz <= fmax) {
            float cx = sMin.x + (float)((curKHz - fmin) / span) * plotW;
            float pb0 = std::clamp(sMin.x + (float)((curKHz + vlo - fmin) / span) * plotW, sMin.x, sMax.x);
            float pb1 = std::clamp(sMin.x + (float)((curKHz + vhi - fmin) / span) * plotW, sMin.x, sMax.x);
            if (pb1 > pb0 + 1.0f) {
                dl->AddRectFilled(ImVec2(pb0, sMin.y), ImVec2(pb1, wMax.y), IM_COL32(250, 204, 21, 36));
            }
            dl->AddLine(ImVec2(cx, sMin.y), ImVec2(cx, wMax.y), IM_COL32(239, 68, 68, 225), 1.5f);
        }

        // Crosshair, Exact 0.1 kHz Click-to-Tune & Mouse-Wheel Zoom
        if (specHovered || wfHovered) {
            ImVec2 mp = ImGui::GetIO().MousePos;
            float mx = std::clamp(mp.x, sMin.x, sMax.x);
            float relX = std::clamp((mx - sMin.x) / plotW, 0.0f, 1.0f);
            double hoverKHz = std::round((fmin + relX * span) * 10.0) / 10.0;
            dl->AddLine(ImVec2(mx, sMin.y), ImVec2(mx, wMax.y), IM_COL32(248, 250, 252, 165), 1.0f);

            char tipBuf[40];
            snprintf(tipBuf, sizeof(tipBuf), "%.1f kHz", hoverKHz);
            ImVec2 tSz = ImGui::CalcTextSize(tipBuf);
            float bx = std::clamp(mx + 6.0f, sMin.x + 2.0f, sMax.x - tSz.x - 10.0f);
            dl->AddRectFilled(ImVec2(bx, sMin.y + 16.0f), ImVec2(bx + tSz.x + 8.0f, sMin.y + tSz.y + 20.0f),
                              IM_COL32(15, 23, 36, 235), 3.0f);
            dl->AddText(ImVec2(bx + 4.0f, sMin.y + 18.0f), IM_COL32(56, 189, 248, 255), tipBuf);

            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                lastWebClickedKHz.store(hoverKHz);
                freq.store(hoverKHz * 1000.0);
                pendingGuiFreqHz.store(hoverKHz * 1000.0);
                char js[160];
                snprintf(js, sizeof(js), "if(typeof setfreqb==='function')setfreqb(%.1f);", hoverKHz);
                enqueueJs(js);
            }
            float wheel = ImGui::GetIO().MouseWheel;
            if (wheel > 0.0f) { enqueueJs("if(typeof wfset==='function')wfset(0);"); }
            else if (wheel < 0.0f) { enqueueJs("if(typeof wfset==='function')wfset(1);"); }
        }

        ImGui::EndChild();
    }

    static void menuHandler(void* ctx) {
        auto* _this = (WebSDRSourceModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        _this->applyPendingGuiFreq();

        bool isRunning = _this->running.load();

        float gap = ImGui::GetStyle().ItemSpacing.x;
        float preW = std::floor((menuWidth - 2.0f * gap) / 3.0f);
        const char* shortLbls[] = { "Uni Twente", "HackGreen", "K3FEF USA" };
        for (int i = 0; i < 3; i++) {
            if (i > 0) { ImGui::SameLine(); }
            bool activeSite = (std::string(_this->urlBuf) == WEBSDR_SITES[i].url);
            if (activeSite) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.03f, 0.54f, 0.80f, 1.0f)); }
            if (ImGui::Button(CONCAT(shortLbls[i], "##_utw_site"), ImVec2(preW, 0))) {
                bool wasPlaying = gui::mainWindow.isPlaying();
                if (wasPlaying) { gui::mainWindow.setPlayState(false); }
                snprintf(_this->urlBuf, sizeof(_this->urlBuf), "%s", WEBSDR_SITES[i].url);
                config.acquire();
                config.conf["url"] = std::string(_this->urlBuf);
                config.release(true);
                if (wasPlaying) { gui::mainWindow.setPlayState(true); }
            }
            if (activeSite) { ImGui::PopStyleColor(); }
        }

        if (isRunning) { style::beginDisabled(); }
        ImGui::LeftLabel("WebSDR URL");
        ImGui::FillWidth();
        if (ImGui::InputText("##_utw_url", _this->urlBuf, sizeof(_this->urlBuf))) {
            config.acquire();
            config.conf["url"] = std::string(_this->urlBuf);
            config.release(true);
        }
        if (isRunning) { style::endDisabled(); }

        // Telemetry Card
        std::string st, sm, sp, bw, us;
        {
            std::lock_guard<std::mutex> lk(_this->statusMtx);
            st = _this->statusMsg;
            sm = _this->smeterText;
            sp = _this->smeterPeakText;
            bw = _this->bwText;
            us = _this->usersText;
        }
        ImGui::BeginChild("##_utw_telem", ImVec2(menuWidth, 76.0f * style::uiScale), true, ImGuiWindowFlags_NoScrollbar);
        ImGui::Dummy(ImVec2(0.0f, 2.0f * style::uiScale));
        ImGui::TextColored(_this->cdpReady.load() ? ImVec4(0.22f, 0.78f, 0.96f, 1.0f) : ImVec4(0.95f, 0.62f, 0.25f, 1.0f),
                           "%s", st.c_str());
        if (_this->cdpReady.load()) {
            ImGui::Text("S-Meter: %s dBm (Spitze %s)", sm.c_str(), sp.c_str());
            ImGui::TextDisabled("BW: %s kHz | Nutzer: %s | Audio: %.1f dBFS", bw.c_str(), us.c_str(), _this->audioRmsDb.load());
        } else {
            ImGui::TextDisabled("Warte auf WebSDR-Stream & CDP-Verbindung...");
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0.0f, 6.0f * style::uiScale));

        // Calm Panorama Toggle
        bool prevWf = _this->showWfWindow;
        ImGui::PushStyleColor(ImGuiCol_Button, _this->showWfWindow ? ImVec4(0.11f, 0.25f, 0.36f, 0.94f) : ImVec4(0.03f, 0.50f, 0.74f, 1.0f));
        if (ImGui::Button(_this->showWfWindow ? "0-29 MHz Panorama ausblenden##_utw_wft"
                                              : "0-29 MHz Panorama andocken##_utw_wft",
                          ImVec2(menuWidth, 0))) {
            _this->showWfWindow = !_this->showWfWindow;
            _this->syncDockedPanel();
            if (prevWf != _this->showWfWindow) {
                config.acquire();
                config.conf["showWfWindow"] = _this->showWfWindow;
                config.release(true);
            }
        }
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0.0f, 4.0f * style::uiScale));

        // Clean 2x2 German DSP Toggles
        float chkCol2 = menuWidth * 0.52f;
        if (ImGui::Checkbox("Rauschsperre##_utw_sq", &_this->squelchOn)) {
            config.acquire(); config.conf["squelch"] = _this->squelchOn; config.release(true);
            if (isRunning) {
                _this->enqueueJs(std::string("var e=document.getElementById('squelchcheckbox');if(e&&e.checked!==") +
                                 (_this->squelchOn ? "true" : "false") + ")e.click();");
            }
        }
        ImGui::SameLine(chkCol2);
        if (ImGui::Checkbox("Auto-Notch##_utw_an", &_this->autonotchOn)) {
            config.acquire(); config.conf["autonotch"] = _this->autonotchOn; config.release(true);
            if (isRunning) {
                _this->enqueueJs(std::string("var e=document.getElementById('autonotchcheckbox');if(e&&e.checked!==") +
                                 (_this->autonotchOn ? "true" : "false") + ")e.click();");
            }
        }
        if (ImGui::Checkbox("Rauschfilter##_utw_nr", &_this->noiseredOn)) {
            config.acquire(); config.conf["noisered"] = _this->noiseredOn; config.release(true);
            if (isRunning) {
                _this->enqueueJs(std::string("var e=document.getElementById('noiseredcheckbox');if(e&&e.checked!==") +
                                 (_this->noiseredOn ? "true" : "false") + ")e.click();");
            }
        }
        ImGui::SameLine(chkCol2);
        if (ImGui::Checkbox("Ton Stumm##_utw_mu", &_this->muteOn)) {
            if (isRunning) {
                _this->enqueueJs(std::string("if(typeof setmute==='function')setmute(") +
                                 (_this->muteOn ? "true" : "false") + ");");
            }
        }
    }

    std::string name;
    bool enabled = true;
    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler{};

    std::atomic<bool> running{false};
    std::atomic<bool> abortRequested{false};
    std::atomic<bool> cdpReady{false};
    std::atomic<double> freq{6070000.0};
    std::atomic<double> lastWebClickedKHz{-1.0};
    std::atomic<double> pendingGuiFreqHz{-1.0};
    std::atomic<float> audioRmsDb{-120.0f};
    std::atomic<uint64_t> audioFrames{0};

#ifdef _WIN32
    std::mutex winProcMtx;
    HANDLE chromeProcHandle = NULL;
#else
    std::atomic<pid_t> chromePid{-1};
    std::atomic<pid_t> parecPid{-1};
#endif

    char urlBuf[512] = "http://websdr.ewi.utwente.nl:8901/";
    std::string currentMode = "am";
    bool showWfWindow = true;
    bool squelchOn = false;
    bool autonotchOn = false;
    bool noiseredOn = false;
    bool muteOn = false;

    WsClient cdpWs;
    int nextCdpId = 1;
    std::thread audioThread;
    std::thread cdpThread;

    std::mutex cmdMtx;
    std::condition_variable cmdCv;
    std::vector<PendingCmd> cmdQueue;

    std::mutex statusMtx;
    std::string statusMsg = "Bereit (Play startet Uni Twente)";
    std::string smeterText = "--";
    std::string smeterPeakText = "--";
    std::string bwText = "--";
    std::string usersText = "--";
    std::string webAudioState = "stopped";

    std::mutex wfMtx;
    std::vector<uint8_t> wfIntBuf;
    std::vector<float> specLive;
    std::vector<float> specPeak;
    std::vector<uint8_t> wfRgba;
    int wfImgW = 0;
    int wfImgH = 0;
    bool wfDirty = false;
    bool showPeakHold = true;
    double viewFMinKHz = 0.0;
    double viewFMaxKHz = 29159.6;
    double webLoKHz = -2.4;
    double webHiKHz = 2.4;
    std::string webReportedMode = "am";
    GLuint wfTexId = 0;
};

MOD_EXPORT void _INIT_() {
    nlohmann::json def = nlohmann::json::object();
    config.setPath(core::args["root"].s() + "/websdr_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new WebSDRSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (WebSDRSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
