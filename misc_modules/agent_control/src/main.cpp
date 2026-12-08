#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <config.h>
#include <utils/net.h>
#include <radio_interface.h>
#include <sdrpp_server_interface.h>
#include <algorithm>
#include <cmath>
#include <sstream>
#include <thread>
#include <atomic>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "agent_control",
    /* Description:     */ "Local HTTP/JSON telemetry and control bridge for automation",
    /* Author:          */ "Local Setup",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

class AgentControlModule : public ModuleManager::Instance {
public:
    AgentControlModule(std::string name) {
        this->name = name;

        config.acquire();
        if (!config.conf.contains(name)) {
            config.conf[name]["host"] = "127.0.0.1";
            config.conf[name]["port"] = 18080;
            config.conf[name]["autoStart"] = true;
        }
        host = config.conf[name]["host"].get<std::string>();
        port = config.conf[name]["port"].get<int>();
        autoStart = config.conf[name]["autoStart"].get<bool>();
        config.release(true);

        gui::menu.registerEntry(name, menuHandler, this, NULL);
    }

    ~AgentControlModule() {
        stopServer();
        gui::menu.removeEntry(name);
    }

    void postInit() {
        if (autoStart && enabled) {
            startServer();
        }
    }

    void enable() {
        enabled = true;
        if (autoStart) { startServer(); }
    }

    void disable() {
        enabled = false;
        stopServer();
    }

    bool isEnabled() { return enabled; }

private:
    static void menuHandler(void* ctx) {
        AgentControlModule* _this = (AgentControlModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        ImGui::Text("HTTP API: http://%s:%d", _this->host.c_str(), _this->port);
        ImGui::Text("Status: %s", _this->running ? "Listening" : "Stopped");
        if (_this->running) {
            if (ImGui::Button(CONCAT("Stop##_agent_ctl_stop_", _this->name), ImVec2(menuWidth, 0))) {
                _this->stopServer();
            }
        } else {
            if (ImGui::Button(CONCAT("Start##_agent_ctl_start_", _this->name), ImVec2(menuWidth, 0))) {
                _this->startServer();
            }
        }
    }

    void startServer() {
        if (running) { return; }
        try {
            listener = net::listen(host, port);
            running = true;
            acceptThread = std::thread(&AgentControlModule::acceptLoop, this);
            flog::info("AgentControl HTTP bridge listening on http://{0}:{1}", host, port);
        }
        catch (const std::exception& e) {
            flog::error("AgentControl failed to listen on {0}:{1}: {2}", host, port, e.what());
        }
    }

    void stopServer() {
        running = false;
        if (listener) {
            listener->stop();
        }
        if (acceptThread.joinable()) {
            acceptThread.join();
        }
        listener.reset();
    }

    json buildStatusJson() {
        json st;
        st["playing"] = gui::mainWindow.isPlaying();
        double cf = gui::waterfall.getCenterFrequency();
        double bw = gui::waterfall.getBandwidth();
        double vbw = gui::waterfall.getViewBandwidth();
        double voff = gui::waterfall.getViewOffset();
        st["center_freq_hz"] = cf;
        st["bandwidth_hz"] = bw;
        st["view_bandwidth_hz"] = vbw;
        st["view_offset_hz"] = voff;
        st["sample_rate_hz"] = sigpath::iqFrontEnd.getSampleRate();
        st["effective_samplerate_hz"] = sigpath::iqFrontEnd.getEffectiveSamplerate();
        st["selected_vfo"] = gui::waterfall.selectedVFO;
        st["vfo_snr_db"] = gui::waterfall.selectedVFOSNR;

        std::string vfoName = gui::waterfall.selectedVFO;
        double vfoOff = 0.0;
        double vfoBw = 0.0;
        if (!vfoName.empty() && gui::waterfall.vfos.find(vfoName) != gui::waterfall.vfos.end()) {
            auto* vfo = gui::waterfall.vfos[vfoName];
            vfoOff = vfo->generalOffset;
            vfoBw = vfo->bandwidth;
        }
        double tuned = cf + vfoOff;
        st["vfo_offset_hz"] = vfoOff;
        st["vfo_bandwidth_hz"] = vfoBw;
        st["tuned_freq_hz"] = tuned;

        core::configManager.acquire();
        st["source"] = core::configManager.conf.value("source", "");
        st["center_tuning"] = core::configManager.conf.value("centerTuning", false);
        st["iq_correction"] = core::configManager.conf.value("iqCorrection", false);
        st["decimation"] = core::configManager.conf.value("decimation", 1);
        if (core::configManager.conf.contains("streams")) {
            st["streams"] = core::configManager.conf["streams"];
        }
        core::configManager.release();

        // FFT peak & noise floor summary
        int fftW = 0;
        float* fft = gui::waterfall.acquireLatestFFT(fftW);
        if (fft && fftW > 4 && vbw > 0) {
            double lower = (cf + voff) - (vbw / 2.0);
            std::vector<float> vals(fft, fft + fftW);
            std::vector<float> sorted = vals;
            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            float nf = sorted[sorted.size() / 2];

            int pkIdx = 0;
            float pkDb = -999.0f;
            float vfoPkDb = -999.0f;
            double vfoLow = tuned - std::max(50000.0, vfoBw / 2.0);
            double vfoHigh = tuned + std::max(50000.0, vfoBw / 2.0);
            for (int i = 0; i < fftW; i++) {
                float db = vals[i];
                if (db > pkDb) { pkDb = db; pkIdx = i; }
                double binF = lower + ((double)i / (double)fftW) * vbw;
                if (binF >= vfoLow && binF <= vfoHigh && db > vfoPkDb) {
                    vfoPkDb = db;
                }
            }
            st["fft_summary"] = {
                {"width_bins", fftW},
                {"noise_floor_db", nf},
                {"global_peak_db", pkDb},
                {"global_peak_freq_hz", lower + ((double)pkIdx / (double)fftW) * vbw},
                {"vfo_peak_db", vfoPkDb}
            };
        }
        gui::waterfall.releaseLatestFFT();

        // Radio module status (incl. RDS)
        std::string radioTarget = (!vfoName.empty() && core::modComManager.getModuleName(vfoName) == "radio") ? vfoName : "Radio";
        if (core::modComManager.interfaceExists(radioTarget) && core::modComManager.getModuleName(radioTarget) == "radio") {
            std::string rJson;
            core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_GET_STATUS_JSON, NULL, &rJson);
            if (!rJson.empty()) {
                st["radio"] = json::parse(rJson);
            }
        }

        // SDR++ Server Source status (incl. remote HackRF controls)
        if (core::modComManager.interfaceExists("SDR++ Server Source")) {
            std::string sJson;
            core::modComManager.callInterface("SDR++ Server Source", SDRPP_SRV_IFACE_CMD_GET_STATUS_JSON, NULL, &sJson);
            if (!sJson.empty()) {
                st["remote_server"] = json::parse(sJson);
            }
        }

        return st;
    }

    json buildSpectrumJson() {
        json sp;
        double cf = gui::waterfall.getCenterFrequency();
        double vbw = gui::waterfall.getViewBandwidth();
        double voff = gui::waterfall.getViewOffset();
        double lower = (cf + voff) - (vbw / 2.0);
        sp["center_freq_hz"] = cf;
        sp["lower_freq_hz"] = lower;
        sp["upper_freq_hz"] = lower + vbw;
        sp["view_bandwidth_hz"] = vbw;
        json bins = json::array();
        int fftW = 0;
        float* fft = gui::waterfall.acquireLatestFFT(fftW);
        if (fft && fftW > 0 && vbw > 0) {
            int target = std::min(fftW, 256);
            int step = std::max(1, fftW / target);
            for (int i = 0; i < fftW; i += step) {
                int end = std::min(fftW, i + step);
                float mx = fft[i];
                int mxIdx = i;
                for (int k = i + 1; k < end; k++) {
                    if (fft[k] > mx) { mx = fft[k]; mxIdx = k; }
                }
                double binF = lower + ((double)mxIdx / (double)fftW) * vbw;
                bins.push_back({{"f", binF}, {"db", mx}});
            }
        }
        gui::waterfall.releaseLatestFFT();
        sp["bins"] = bins;
        return sp;
    }

    json applyControl(const json& cmd) {
        json res = {{"ok", true}, {"actions", json::array()}};

        if (cmd.contains("playing") && cmd["playing"].is_boolean()) {
            bool want = cmd["playing"].get<bool>();
            gui::mainWindow.setPlayState(want);
            res["actions"].push_back(want ? "play" : "stop");
        }

        // Handle remote SDR++ server parameters (LNA, VGA, AMP, Bandwidth, SampleRate, etc.)
        if (cmd.contains("remote") && cmd["remote"].is_object()) {
            if (core::modComManager.interfaceExists("SDR++ Server Source")) {
                std::string inStr = cmd["remote"].dump();
                std::string outStr;
                core::modComManager.callInterface("SDR++ Server Source", SDRPP_SRV_IFACE_CMD_SET_PARAM, &inStr, &outStr);
                if (!outStr.empty()) {
                    json rres = json::parse(outStr);
                    res["remote_result"] = rres;
                    if (!rres.value("ok", true)) { res["ok"] = false; }
                }
                res["actions"].push_back("remote");
            }
        }

        // Handle explicit LO center frequency and/or VFO offset
        std::string vfoName = gui::waterfall.selectedVFO;
        if (vfoName.empty() && !gui::waterfall.vfos.empty()) {
            vfoName = gui::waterfall.vfos.begin()->first;
        }
        if (cmd.contains("center_freq_hz") && cmd["center_freq_hz"].is_number()) {
            double cf = cmd["center_freq_hz"].get<double>();
            tuner::tune(tuner::TUNER_MODE_IQ_ONLY, "", cf);
            core::configManager.acquire();
            core::configManager.conf["frequency"] = cf;
            core::configManager.release(true);
            res["actions"].push_back("center_freq");
        }
        if (cmd.contains("vfo_offset_hz") && cmd["vfo_offset_hz"].is_number() && !vfoName.empty()) {
            double off = cmd["vfo_offset_hz"].get<double>();
            sigpath::vfoManager.setOffset(vfoName, off);
            double cf = gui::waterfall.getCenterFrequency();
            gui::freqSelect.setFrequency(cf + off);
            core::configManager.acquire();
            core::configManager.conf["vfoOffsets"][vfoName] = off;
            core::configManager.release(true);
            res["actions"].push_back("vfo_offset");
        }
        if (cmd.contains("tune_hz") && cmd["tune_hz"].is_number()) {
            double f = cmd["tune_hz"].get<double>();
            core::configManager.acquire();
            bool ct = core::configManager.conf.value("centerTuning", false);
            core::configManager.release();
            tuner::tune(ct ? tuner::TUNER_MODE_CENTER : tuner::TUNER_MODE_NORMAL, vfoName, f);
            gui::freqSelect.setFrequency(f);
            core::configManager.acquire();
            core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
            if (!vfoName.empty() && gui::waterfall.vfos.find(vfoName) != gui::waterfall.vfos.end()) {
                core::configManager.conf["vfoOffsets"][vfoName] = gui::waterfall.vfos[vfoName]->generalOffset;
            }
            core::configManager.release(true);
            res["actions"].push_back("tune");
        }

        // Radio demodulator settings
        json rcmd = cmd.contains("radio") && cmd["radio"].is_object() ? cmd["radio"] : cmd;
        std::string radioTarget = (!vfoName.empty() && core::modComManager.getModuleName(vfoName) == "radio") ? vfoName : "Radio";
        if (core::modComManager.interfaceExists(radioTarget) && core::modComManager.getModuleName(radioTarget) == "radio") {
            if (rcmd.contains("mode") && rcmd["mode"].is_string()) {
                std::string ms = rcmd["mode"];
                int id = -1;
                if (ms == "NFM" || ms == "FM") id = RADIO_IFACE_MODE_NFM;
                else if (ms == "WFM") id = RADIO_IFACE_MODE_WFM;
                else if (ms == "AM")  id = RADIO_IFACE_MODE_AM;
                else if (ms == "DSB") id = RADIO_IFACE_MODE_DSB;
                else if (ms == "USB") id = RADIO_IFACE_MODE_USB;
                else if (ms == "CW")  id = RADIO_IFACE_MODE_CW;
                else if (ms == "LSB") id = RADIO_IFACE_MODE_LSB;
                else if (ms == "RAW") id = RADIO_IFACE_MODE_RAW;
                if (id >= 0) {
                    core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_MODE, &id, NULL);
                    res["actions"].push_back("radio.mode");
                }
            }
            if (rcmd.contains("bandwidth") && rcmd["bandwidth"].is_number()) {
                float bw = rcmd["bandwidth"].get<float>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_BANDWIDTH, &bw, NULL);
                res["actions"].push_back("radio.bandwidth");
            }
            if (rcmd.contains("fmifnr") && rcmd["fmifnr"].is_boolean()) {
                bool v = rcmd["fmifnr"].get<bool>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_FMIFNR, &v, NULL);
                res["actions"].push_back("radio.fmifnr");
            }
            if (rcmd.contains("stereo") && rcmd["stereo"].is_boolean()) {
                bool v = rcmd["stereo"].get<bool>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_STEREO, &v, NULL);
                res["actions"].push_back("radio.stereo");
            }
            if (rcmd.contains("low_pass") && rcmd["low_pass"].is_boolean()) {
                bool v = rcmd["low_pass"].get<bool>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_LOWPASS, &v, NULL);
                res["actions"].push_back("radio.low_pass");
            }
            if (rcmd.contains("rds") && rcmd["rds"].is_boolean()) {
                bool v = rcmd["rds"].get<bool>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_RDS, &v, NULL);
                res["actions"].push_back("radio.rds");
            }
            if (rcmd.contains("rds_info") && rcmd["rds_info"].is_boolean()) {
                bool v = rcmd["rds_info"].get<bool>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_RDS_INFO, &v, NULL);
                res["actions"].push_back("radio.rds_info");
            }
            if (rcmd.contains("rds_region") && rcmd["rds_region"].is_string()) {
                std::string s = rcmd["rds_region"];
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_RDS_REGION, &s, NULL);
                res["actions"].push_back("radio.rds_region");
            }
            if (rcmd.contains("deemp") && rcmd["deemp"].is_string()) {
                std::string s = rcmd["deemp"];
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_DEEMP, &s, NULL);
                res["actions"].push_back("radio.deemp");
            }
            if (rcmd.contains("high_pass") && rcmd["high_pass"].is_boolean()) {
                bool v = rcmd["high_pass"].get<bool>();
                core::modComManager.callInterface(radioTarget, RADIO_IFACE_CMD_SET_HIGHPASS, &v, NULL);
                res["actions"].push_back("radio.high_pass");
            }
        }

        res["status"] = buildStatusJson();
        return res;
    }

    static void sendHttpResponse(std::shared_ptr<net::Socket> sock, int status, const std::string& body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << status << (status == 200 ? " OK" : " Bad Request") << "\r\n"
            << "Content-Type: application/json\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n"
            << body;
        sock->sendstr(oss.str());
    }

    void handleClient(std::shared_ptr<net::Socket> sock) {
        std::string reqLine;
        if (sock->recvline(reqLine, 4096, 1000) <= 0) { return; }
        std::istringstream iss(reqLine);
        std::string method, path;
        iss >> method >> path;

        int contentLen = 0;
        std::string line;
        while (sock->recvline(line, 4096, 1000) > 0) {
            std::string trimmed = line;
            while (!trimmed.empty() && (trimmed.back() == '\r' || trimmed.back() == '\n')) {
                trimmed.pop_back();
            }
            if (trimmed.empty()) { break; }
            std::string lower = trimmed;
            for (auto& c : lower) c = (char)tolower((unsigned char)c);
            if (lower.rfind("content-length:", 0) == 0) {
                contentLen = std::atoi(lower.substr(15).c_str());
            }
        }

        std::string body;
        if (contentLen > 0 && contentLen < 1048576) {
            body.resize(contentLen);
            int got = 0;
            while (got < contentLen) {
                int r = sock->recv((uint8_t*)&body[got], contentLen - got, false, 1000);
                if (r <= 0) break;
                got += r;
            }
            body.resize(got);
        }

        try {
            if (method == "GET" && (path == "/api/status" || path == "/status")) {
                sendHttpResponse(sock, 200, buildStatusJson().dump(2));
            }
            else if (method == "GET" && (path == "/api/spectrum" || path == "/spectrum")) {
                sendHttpResponse(sock, 200, buildSpectrumJson().dump());
            }
            else if (method == "POST" && (path == "/api/control" || path == "/control")) {
                json cmd = body.empty() ? json::object() : json::parse(body);
                sendHttpResponse(sock, 200, applyControl(cmd).dump(2));
            }
            else {
                sendHttpResponse(sock, 404, "{\"ok\":false,\"error\":\"not found\"}");
            }
        }
        catch (const std::exception& e) {
            json err = {{"ok", false}, {"error", e.what()}};
            sendHttpResponse(sock, 400, err.dump());
        }
    }

    void acceptLoop() {
        while (running && listener && listener->listening()) {
            auto sock = listener->accept(NULL, 250);
            if (!sock) { continue; }
            try {
                handleClient(sock);
                sock->close();
            }
            catch (...) {}
        }
    }

    std::string name;
    bool enabled = true;
    std::string host = "127.0.0.1";
    int port = 18080;
    bool autoStart = true;

    std::atomic<bool> running{false};
    std::shared_ptr<net::Listener> listener;
    std::thread acceptThread;
};

MOD_EXPORT void _INIT_() {
    json def = json::object();
    config.setPath(core::args["root"].s() + "/agent_control_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new AgentControlModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (AgentControlModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
