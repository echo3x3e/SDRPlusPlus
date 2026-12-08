#include "sdrpp_server_client.h"
#include "sdrpp_server_interface.h"
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/style.h>
#include <config.h>
#include <gui/widgets/stepped_slider.h>
#include <utils/optionlist.h>
#include <gui/dialogs/dialog_box.h>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "sdrpp_server_source",
    /* Description:     */ "SDR++ Server source module for SDR++",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 2, 0,
    /* Max instances    */ 1
};

ConfigManager config;

class SDRPPServerSourceModule : public ModuleManager::Instance {
public:
    SDRPPServerSourceModule(std::string name) {
        this->name = name;

        // Yeah no server-ception, sorry...
        if (core::args["server"].b()) { return; }

        // Initialize lists
        sampleTypeList.define("Int8", dsp::compression::PCM_TYPE_I8);
        sampleTypeList.define("Int16", dsp::compression::PCM_TYPE_I16);
        sampleTypeList.define("Float32", dsp::compression::PCM_TYPE_F32);
        sampleTypeId = sampleTypeList.valueId(dsp::compression::PCM_TYPE_I16);

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        // Load config
        config.acquire();
        std::string hostStr = config.conf["hostname"];
        strcpy(hostname, hostStr.c_str());
        port = config.conf["port"];
        config.release();

        sigpath::sourceManager.registerSource("SDR++ Server", &handler);
        core::modComManager.registerInterface("sdrpp_server_source", name, moduleInterfaceHandler, this);
    }

    ~SDRPPServerSourceModule() {
        core::modComManager.unregisterInterface(name);
        stop(this);
        sigpath::sourceManager.unregisterSource("SDR++ Server");
    }

    void postInit() {}

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    std::string getBandwdithScaled(double bw) {
        char buf[1024];
        if (bw >= 1000000.0) {
            sprintf(buf, "%.1lfMHz", bw / 1000000.0);
        }
        else if (bw >= 1000.0) {
            sprintf(buf, "%.1lfKHz", bw / 1000.0);
        }
        else {
            sprintf(buf, "%.1lfHz", bw);
        }
        return std::string(buf);
    }

    static void menuSelected(void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;
        if (_this->client) {
            core::setInputSampleRate(_this->client->getSampleRate());
        }
        gui::mainWindow.playButtonLocked = !(_this->client && _this->client->isOpen());
        flog::info("SDRPPServerSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;
        gui::mainWindow.playButtonLocked = false;
        flog::info("SDRPPServerSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;
        if (_this->running) { return; }

        // Try to connect if not already connected (Play button is locked anyway so not sure why I put this here)
        if (!_this->connected()) {
            _this->tryConnect();
            if (!_this->connected()) { return; }
        }

        // Set configuration
        _this->client->setFrequency(_this->freq);
        _this->client->start();

        _this->running = true;
        flog::info("SDRPPServerSourceModule '{0}': Start!", _this->name);
    }

    static void stop(void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;
        if (!_this->running) { return; }

        if (_this->connected()) { _this->client->stop(); }

        _this->running = false;
        flog::info("SDRPPServerSourceModule '{0}': Stop!", _this->name);
    }

    static void tune(double freq, void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;
        if (_this->running && _this->connected()) {
            _this->client->setFrequency(freq);
        }
        _this->freq = freq;
        flog::info("SDRPPServerSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;

        bool connected = _this->connected();
        gui::mainWindow.playButtonLocked = !connected;

        ImGui::GenericDialog("##sdrpp_srv_src_err_dialog", _this->serverBusy, GENERIC_DIALOG_BUTTONS_OK, [=](){
            ImGui::TextUnformatted("This server is already in use.");
        });

        if (connected) { style::beginDisabled(); }
        if (ImGui::InputText(CONCAT("##sdrpp_srv_srv_host_", _this->name), _this->hostname, 1023)) {
            config.acquire();
            config.conf["hostname"] = _this->hostname;
            config.release(true);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt(CONCAT("##sdrpp_srv_srv_port_", _this->name), &_this->port, 0, 0)) {
            config.acquire();
            config.conf["port"] = _this->port;
            config.release(true);
        }
        if (connected) { style::endDisabled(); }

        if (_this->running) { style::beginDisabled(); }
        if (!connected && ImGui::Button("Connect##sdrpp_srv_source", ImVec2(menuWidth, 0))) {
            _this->tryConnect();
        }
        else if (connected && ImGui::Button("Disconnect##sdrpp_srv_source", ImVec2(menuWidth, 0))) {
            _this->client->close();
        }
        if (_this->running) { style::endDisabled(); }


        if (connected) {
            ImGui::LeftLabel("Sample type");
            ImGui::FillWidth();
            if (ImGui::Combo("##sdrpp_srv_source_samp_type", &_this->sampleTypeId, _this->sampleTypeList.txt)) {
                _this->client->setSampleType(_this->sampleTypeList[_this->sampleTypeId]);

                // Save config
                config.acquire();
                config.conf["servers"][_this->devConfName]["sampleType"] = _this->sampleTypeList.key(_this->sampleTypeId);
                config.release(true);
            }
            
            if (ImGui::Checkbox("Compression", &_this->compression)) {
                _this->client->setCompression(_this->compression);

                // Save config
                config.acquire();
                config.conf["servers"][_this->devConfName]["compression"] = _this->compression;
                config.release(true);
            }

            bool dummy = true;
            style::beginDisabled();
            ImGui::Checkbox("Full IQ", &dummy);
            style::endDisabled();

            // Calculate datarate
            _this->frametimeCounter += ImGui::GetIO().DeltaTime;
            if (_this->frametimeCounter >= 0.2f) {
                _this->datarate = ((float)_this->client->bytes / (_this->frametimeCounter * 1024.0f * 1024.0f)) * 8;
                _this->frametimeCounter = 0;
                _this->client->bytes = 0;
            }

            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "Connected (%.3f Mbit/s)", _this->datarate);

            ImGui::CollapsingHeader("Source [REMOTE]", ImGuiTreeNodeFlags_DefaultOpen);

            _this->client->showMenu();
        }
        else {
            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            ImGui::TextUnformatted("Not connected (--.--- Mbit/s)");
        }
    }

    bool connected() {
        return client && client->isOpen();
    }

    void tryConnect() {
        try {
            if (client) { client.reset(); }
            client = server::connect(hostname, port, &stream);
            deviceInit();
        }
        catch (const std::exception& e) {
            flog::error("Could not connect to SDR: {}", e.what());
            if (!strcmp(e.what(), "Server busy")) { serverBusy = true; }
        }
    }

    void deviceInit() {
        // Generate the config name
        char buf[4096];
        sprintf(buf, "%s:%05d", hostname, port);
        devConfName = buf;

        // Load settings
        sampleTypeId = sampleTypeList.valueId(dsp::compression::PCM_TYPE_I16);
        if (config.conf["servers"][devConfName].contains("sampleType")) {
            std::string key = config.conf["servers"][devConfName]["sampleType"];
            if (sampleTypeList.keyExists(key)) { sampleTypeId = sampleTypeList.keyId(key); }
        }
        if (config.conf["servers"][devConfName].contains("compression")) {
            compression = config.conf["servers"][devConfName]["compression"];
        }

        // Set settings
        client->setSampleType(sampleTypeList[sampleTypeId]);
        client->setCompression(compression);
    }

    static std::string toLowerStr(std::string s) {
        for (auto& c : s) { c = (char)tolower((unsigned char)c); }
        return s;
    }

    static std::string humanRateOption(const nlohmann::json& v) {
        if (v.is_string()) { return v.get<std::string>(); }
        if (v.is_number()) {
            double hz = v.get<double>();
            if (hz >= 1e6) {
                char buf[32];
                if (fabs(hz - round(hz / 1e6) * 1e6) < 1.0) {
                    snprintf(buf, sizeof(buf), "%.0fMHz", hz / 1e6);
                } else {
                    snprintf(buf, sizeof(buf), "%.2fMHz", hz / 1e6);
                }
                return std::string(buf);
            }
        }
        return "";
    }

    static void moduleInterfaceHandler(int code, void* in, void* out, void* ctx) {
        SDRPPServerSourceModule* _this = (SDRPPServerSourceModule*)ctx;

        if (code == SDRPP_SRV_IFACE_CMD_GET_STATUS_JSON && out) {
            std::string* _out = (std::string*)out;
            bool conn = _this->connected();
            nlohmann::json st;
            st["enabled"] = _this->enabled;
            st["running"] = _this->running;
            st["connected"] = conn;
            st["hostname"] = std::string(_this->hostname);
            st["port"] = _this->port;
            st["datarate_mbps"] = _this->datarate;
            st["sample_type"] = _this->sampleTypeList.key(_this->sampleTypeId);
            st["compression"] = _this->compression;
            if (conn) {
                st["sample_rate_hz"] = _this->client->getSampleRate();
                nlohmann::json widgets = _this->client->getUIJson();
                st["widgets"] = widgets;
                nlohmann::json remote = nlohmann::json::object();
                for (const auto& w : widgets) {
                    std::string id = w.value("id", "");
                    if (id.find("_hackrf_lna_") != std::string::npos) { remote["lna_gain"] = w["value"]; }
                    else if (id.find("_hackrf_vga_") != std::string::npos) { remote["vga_gain"] = w["value"]; }
                    else if (id.find("_hackrf_amp_") != std::string::npos) { remote["amp"] = w["value"]; }
                    else if (id.find("_hackrf_bt_") != std::string::npos) { remote["bias_t"] = w["value"]; }
                    else if (id.find("_hackrf_bw_sel_") != std::string::npos) { remote["bandwidth"] = w["value"]; remote["bandwidth_idx"] = w["index"]; }
                    else if (id.find("_hackrf_sr_sel_") != std::string::npos) { remote["sample_rate"] = w["value"]; remote["sample_rate_idx"] = w["index"]; }
                    else if (id.find("_hackrf_dev_sel_") != std::string::npos) { remote["device"] = w["value"]; }
                    else if (id.find("sdrpp_server_src_sel") != std::string::npos) { remote["source"] = w["value"]; }
                }
                st["hackrf"] = remote;
            }
            *_out = st.dump();
        }
        else if (code == SDRPP_SRV_IFACE_CMD_CONNECT) {
            if (!_this->connected()) { _this->tryConnect(); }
            if (out) { *(bool*)out = _this->connected(); }
        }
        else if (code == SDRPP_SRV_IFACE_CMD_DISCONNECT) {
            if (_this->connected()) { _this->client->close(); }
            if (out) { *(bool*)out = !_this->connected(); }
        }
        else if (code == SDRPP_SRV_IFACE_CMD_SET_PARAM && in) {
            nlohmann::json res = {{"ok", true}, {"errors", nlohmann::json::array()}};
            try {
                nlohmann::json p = nlohmann::json::parse(*(std::string*)in);
                if (p.value("connect", false) && !_this->connected()) {
                    _this->tryConnect();
                }
                if (p.value("disconnect", false) && _this->connected()) {
                    _this->client->close();
                }
                if (!_this->connected()) {
                    res["ok"] = false;
                    res["errors"].push_back("not connected to SDR++ server");
                    if (out) { *(std::string*)out = res.dump(); }
                    return;
                }
                if (p.contains("sample_type") && p["sample_type"].is_string()) {
                    std::string key = p["sample_type"];
                    if (_this->sampleTypeList.keyExists(key)) {
                        _this->sampleTypeId = _this->sampleTypeList.keyId(key);
                        _this->client->setSampleType(_this->sampleTypeList[_this->sampleTypeId]);
                        config.acquire();
                        config.conf["servers"][_this->devConfName]["sampleType"] = key;
                        config.release(true);
                    }
                }
                if (p.contains("compression") && p["compression"].is_boolean()) {
                    _this->compression = p["compression"];
                    _this->client->setCompression(_this->compression);
                    config.acquire();
                    config.conf["servers"][_this->devConfName]["compression"] = _this->compression;
                    config.release(true);
                }

                // Sample rate change requires pausing active streaming first so hackrf_source accepts it
                if (p.contains("sample_rate")) {
                    std::string err;
                    nlohmann::json srVal = p["sample_rate"];
                    if (srVal.is_number() && srVal.get<double>() > 10000.0) {
                        srVal = humanRateOption(srVal);
                    }
                    bool wasPlaying = gui::mainWindow.isPlaying();
                    if (wasPlaying) { gui::mainWindow.setPlayState(false); }
                    if (!_this->client->setUIWidget("_hackrf_sr_sel_", srVal, err)) {
                        res["ok"] = false;
                        res["errors"].push_back(err);
                    }
                    if (wasPlaying) { gui::mainWindow.setPlayState(true); }
                }

                auto applyWidget = [&](const char* keyMatch, const nlohmann::json& val) {
                    std::string err;
                    if (!_this->client->setUIWidget(keyMatch, val, err)) {
                        res["ok"] = false;
                        res["errors"].push_back(err);
                    }
                };
                if (p.contains("lna_gain")) { applyWidget("_hackrf_lna_", p["lna_gain"]); }
                if (p.contains("lna"))      { applyWidget("_hackrf_lna_", p["lna"]); }
                if (p.contains("vga_gain")) { applyWidget("_hackrf_vga_", p["vga_gain"]); }
                if (p.contains("vga"))      { applyWidget("_hackrf_vga_", p["vga"]); }
                if (p.contains("amp"))      { applyWidget("_hackrf_amp_", p["amp"]); }
                if (p.contains("bias_t"))   { applyWidget("_hackrf_bt_", p["bias_t"]); }
                if (p.contains("bandwidth")) {
                    nlohmann::json bwVal = p["bandwidth"];
                    if (bwVal.is_number() && bwVal.get<double>() >= 1000000.0) {
                        bwVal = humanRateOption(bwVal);
                    }
                    applyWidget("_hackrf_bw_sel_", bwVal);
                }
                if (p.contains("widget_id") && p.contains("value")) {
                    applyWidget(p["widget_id"].get<std::string>().c_str(), p["value"]);
                }
            }
            catch (const std::exception& e) {
                res["ok"] = false;
                res["errors"].push_back(e.what());
            }
            if (out) { *(std::string*)out = res.dump(); }
        }
    }

    std::string name;
    bool enabled = true;
    bool running = false;
    
    double freq;
    bool serverBusy = false;

    float datarate = 0;
    float frametimeCounter = 0;

    char hostname[1024];
    int port = 50000;
    std::string devConfName = "";

    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler;

    OptionList<std::string, dsp::compression::PCMType> sampleTypeList;
    int sampleTypeId;
    bool compression = false;

    std::shared_ptr<server::Client> client;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["hostname"] = "localhost";
    def["port"] = 5259;
    def["servers"] = json::object();
    config.setPath(core::args["root"].s() + "/sdrpp_server_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SDRPPServerSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (SDRPPServerSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}