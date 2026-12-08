#include <imgui.h>
#include <imgui_internal.h>
#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <gui/menus/source.h>
#include <gui/colormaps.h>
#include <signal_path/signal_path.h>
#include <module.h>
#include <utils/flog.h>
#include <utils/opengl_include_code.h>
#include <json.hpp>

#include <radio_interface.h>
#include <sdrpp_server_interface.h>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "vip_workbench",
    /* Description:     */ "0-6 GHz Live Panorama, Auto-Band-Pilot & Search for SDR++",
    /* Author:          */ "Antigravity VIP Workbench",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

struct BandRange {
    double fStartMHz;
    double fEndMHz;
};

struct BandProfile {
    const char* id;
    const char* shortName;
    const char* fullName;
    std::vector<BandRange> ranges;
    double defaultFreqHz;
    int radioMode;
    float bandwidthHz;
    bool rds;
    bool stereo;
    bool squelchOn;
    float squelchDb;
    float lnaDb;
    float vgaDb;
    const char* sampleRateStr;
    bool useDabVfo;
    bool isPassiveOnly;
    ImVec4 accentColor;
};

struct SearchEntry {
    std::string label;
    std::string category;
    double freqHz = 0.0;
    bool isBookmark = false;
    int modeHint = -1;
    float bwHint = 0.0f;
};

struct PanoRangePreset {
    const char* label;
    int startMHz;
    int stopMHz;
    int binHz;
};

static const PanoRangePreset PANO_PRESETS[] = {
    { "0-6 GHz",    1,    6000, 1000000 },
    { "30-300 MHz", 30,   300,  200000  },
    { "300-1000",   300,  1000, 400000  },
    { "1-3 GHz",    1000, 3000, 750000  },
    { "3-6 GHz",    3000, 6000, 1000000 },
};

static const int PANO_BINS = 1200;
static const int PANO_WF_ROWS = 160;

// Common local Pi / USB / Ethernet clock harmonics flagged as RFI spurs when narrowband
static const double RFI_CLOCK_SPURS_MHZ[] = {
    160.0, 200.0, 280.0, 320.0, 360.0, 400.0, 440.0, 480.0, 560.0, 640.0, 660.0, 860.0, 1060.0, 1080.0
};

static const std::vector<BandProfile> BAND_PROFILES = {
    { "ukw", "UKW", "UKW Rundfunk (WFM + RDS)",
      {{ 87.5, 108.0 }}, 102300000.0,
      RADIO_IFACE_MODE_WFM, 150000.0f, true, true, false, -100.0f,
      16.0f, 18.0f, "4MHz", false, false, ImVec4(0.96f, 0.45f, 0.71f, 1.0f) },

    { "vor", "VOR", "Flugfunk VOR-Navigation (AM)",
      {{ 108.0, 118.0 }}, 116600000.0,
      RADIO_IFACE_MODE_AM, 12500.0f, false, false, false, -100.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.22f, 0.74f, 0.97f, 1.0f) },

    { "air", "Flug", "Flugfunk Sprechfunk (AM)",
      {{ 118.0, 137.0 }}, 126130000.0,
      RADIO_IFACE_MODE_AM, 10000.0f, false, false, true, -65.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.22f, 0.74f, 0.97f, 1.0f) },

    { "sat", "Wetter", "Wettersatelliten NOAA / Meteor",
      {{ 137.0, 138.0 }}, 137900000.0,
      RADIO_IFACE_MODE_NFM, 40000.0f, false, false, false, -100.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.18f, 0.83f, 0.75f, 1.0f) },

    { "2m", "2m", "2m Amateurfunk (NFM)",
      {{ 144.0, 146.0 }}, 145650000.0,
      RADIO_IFACE_MODE_NFM, 12500.0f, false, false, true, -72.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.97f, 0.44f, 0.44f, 1.0f) },

    { "dab", "DAB+", "DAB+ Digitalradio (Band III)",
      {{ 174.0, 232.0 }}, 187072000.0,
      RADIO_IFACE_MODE_RAW, 250000.0f, false, false, false, -100.0f,
      24.0f, 20.0f, "4MHz", true, false, ImVec4(0.65f, 0.55f, 0.98f, 1.0f) },

    { "tetra", "TETRA", "TETRA / BOS UHF (nur passiv)",
      {{ 380.0, 400.0 }}, 390870000.0,
      RADIO_IFACE_MODE_RAW, 25000.0f, false, false, false, -100.0f,
      16.0f, 18.0f, "4MHz", false, true, ImVec4(0.98f, 0.57f, 0.24f, 1.0f) },

    { "70cm", "70cm", "70cm Amateurfunk (NFM)",
      {{ 430.0, 433.05 }, { 434.79, 440.0 }}, 438900000.0,
      RADIO_IFACE_MODE_NFM, 12500.0f, false, false, true, -72.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.97f, 0.44f, 0.44f, 1.0f) },

    { "ism433", "433", "ISM 433 MHz Sensoren / SRD",
      {{ 433.05, 434.79 }}, 433920000.0,
      RADIO_IFACE_MODE_NFM, 25000.0f, false, false, false, -100.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.66f, 0.33f, 0.97f, 1.0f) },

    { "pmr", "PMR", "PMR446 Sprechfunk (NFM)",
      {{ 446.0, 446.25 }}, 446006250.0,
      RADIO_IFACE_MODE_NFM, 12500.0f, false, false, true, -72.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.38f, 0.65f, 0.98f, 1.0f) },

    { "tv", "TV", "DVB-T2 / UHF Fernsehen",
      {{ 470.0, 694.0 }}, 538000000.0,
      RADIO_IFACE_MODE_RAW, 250000.0f, false, false, false, -100.0f,
      16.0f, 18.0f, "8MHz", false, false, ImVec4(0.98f, 0.57f, 0.24f, 1.0f) },

    { "lte", "LTE", "Mobilfunk LTE / 5G (A1/Mag/Drei)",
      {{ 758.0, 862.0 }, { 880.0, 960.0 }, { 1805.0, 1880.0 }, { 2110.0, 2170.0 }, { 2620.0, 2690.0 }, { 3400.0, 3800.0 }}, 801000000.0,
      RADIO_IFACE_MODE_RAW, 250000.0f, false, false, false, -100.0f,
      16.0f, 16.0f, "8MHz", false, true, ImVec4(0.29f, 0.87f, 0.50f, 1.0f) },

    { "ism868", "ISM868", "ISM 868 MHz / LoRa / SRD",
      {{ 863.0, 870.0 }}, 868300000.0,
      RADIO_IFACE_MODE_NFM, 50000.0f, false, false, false, -100.0f,
      24.0f, 20.0f, "2MHz", false, false, ImVec4(0.66f, 0.33f, 0.97f, 1.0f) },

    { "adsb", "ADS-B", "ADS-B 1090 MHz Flugzeuge",
      {{ 1088.0, 1092.0 }}, 1090000000.0,
      RADIO_IFACE_MODE_RAW, 250000.0f, false, false, false, -100.0f,
      24.0f, 24.0f, "2MHz", false, false, ImVec4(0.22f, 0.74f, 0.97f, 1.0f) },

    { "wlan", "WLAN", "DECT / 2.4 & 5 GHz WLAN / BT",
      {{ 1880.0, 1900.0 }, { 2400.0, 2483.5 }, { 5150.0, 5850.0 }}, 2437000000.0,
      RADIO_IFACE_MODE_RAW, 250000.0f, false, false, false, -100.0f,
      16.0f, 16.0f, "10MHz", false, true, ImVec4(0.98f, 0.80f, 0.08f, 1.0f) },
};

static const char* RIBBON_IDS[12] = {
    "ukw", "air", "sat", "2m", "dab", "70cm",
    "ism433", "pmr", "tv", "lte", "adsb", "wlan"
};

class VipWorkbenchModule : public ModuleManager::Instance {
public:
    VipWorkbenchModule(std::string name) {
        this->name = name;

        liveDb.assign(PANO_BINS, -110.0f);
        peakDb.assign(PANO_BINS, -110.0f);
        avgDb.assign(PANO_BINS, -110.0f);
        hasBin.assign(PANO_BINS, 0);
        wfPixels.assign((size_t)PANO_BINS * PANO_WF_ROWS * 4, 0);

        config.acquire();
        if (!config.conf.contains(name)) {
            config.conf[name]["autoBandPilot"] = true;
            config.conf[name]["panoPresetIdx"] = 0;
            config.conf[name]["panoMinDb"] = -95.0f;
            config.conf[name]["panoMaxDb"] = -20.0f;
            config.conf[name]["panoPeakHold"] = true;
        }
        autoBandPilot = config.conf[name].value("autoBandPilot", true);
        panoPresetIdx = std::clamp(config.conf[name].value("panoPresetIdx", 0), 0, 4);
        panoMinDb = config.conf[name].value("panoMinDb", -95.0f);
        panoMaxDb = config.conf[name].value("panoMaxDb", -20.0f);
        panoPeakHold = config.conf[name].value("panoPeakHold", true);
        config.release(true);

        applyPanoPreset(panoPresetIdx, false);
        reloadSearchCatalog();

        fftRedrawHandler.handler = fftRedraw;
        fftRedrawHandler.ctx = this;
        gui::waterfall.onFFTRedraw.bindHandler(&fftRedrawHandler);

        gui::menu.registerEntry(name, menuHandler, this, this);
    }

    ~VipWorkbenchModule() {
        stopSweep(false);
        gui::waterfall.onFFTRedraw.unbindHandler(&fftRedrawHandler);
        gui::menu.removeEntry(name);
        if (wfTexId != 0) {
            glDeleteTextures(1, &wfTexId);
            wfTexId = 0;
        }
    }

    void postInit() override {
        startupTime = std::chrono::steady_clock::now();
    }

    void enable() override { enabled = true; }

    void disable() override {
        stopSweep(false);
        enabled = false;
    }

    bool isEnabled() override { return enabled; }

private:
    static std::string toLowerCopy(std::string s) {
        for (char& c : s) {
            c = (char)std::tolower((unsigned char)c);
        }
        return s;
    }

    static bool isNearRfiSpur(double freqMHz, double* matchedMHz = nullptr) {
        for (double s : RFI_CLOCK_SPURS_MHZ) {
            if (std::abs(freqMHz - s) <= 0.25) {
                if (matchedMHz) { *matchedMHz = s; }
                return true;
            }
        }
        return false;
    }

    static const char* radioModeName(int mode) {
        switch (mode) {
            case RADIO_IFACE_MODE_NFM: return "NFM";
            case RADIO_IFACE_MODE_WFM: return "WFM";
            case RADIO_IFACE_MODE_AM:  return "AM";
            case RADIO_IFACE_MODE_DSB: return "DSB";
            case RADIO_IFACE_MODE_USB: return "USB";
            case RADIO_IFACE_MODE_CW:  return "CW";
            case RADIO_IFACE_MODE_LSB: return "LSB";
            case RADIO_IFACE_MODE_RAW: return "RAW";
            default: return "-";
        }
    }

    static const BandProfile* findBandProfile(double freqMHz) {
        for (const auto& p : BAND_PROFILES) {
            for (const auto& r : p.ranges) {
                if (freqMHz >= r.fStartMHz && freqMHz <= r.fEndMHz) {
                    return &p;
                }
            }
        }
        return nullptr;
    }

    static const BandProfile* findBandById(const char* id) {
        for (const auto& p : BAND_PROFILES) {
            if (std::strcmp(p.id, id) == 0) { return &p; }
        }
        return nullptr;
    }

    std::string findBandLabelForFreq(double freqMHz) const {
        if (const BandProfile* p = findBandProfile(freqMHz)) {
            return p->fullName;
        }
        for (const auto& e : catalog) {
            if (!e.isBookmark && e.bwHint > 0.0f) {
                double lo = (e.freqHz - e.bwHint * 0.5) / 1e6;
                double hi = (e.freqHz + e.bwHint * 0.5) / 1e6;
                if (freqMHz >= lo && freqMHz <= hi) {
                    return e.label;
                }
            }
        }
        return "Freies Spektrum";
    }

    double getCurrentVfoFreqHz() {
        double cf = gui::waterfall.getCenterFrequency();
        const std::string& vfoName = gui::waterfall.selectedVFO;
        if (!vfoName.empty()) {
            auto it = gui::waterfall.vfos.find(vfoName);
            if (it != gui::waterfall.vfos.end() && it->second) {
                return cf + it->second->generalOffset;
            }
        }
        return cf;
    }

    void applyProfile(const BandProfile& p) {
        // STRICT HARDWARE SAFETY: ALWAYS keep AMP=false & Bias-T=false with external RF AMP 04!
        // Only send parameters once SDR++ Server Source is actively connected.
        if (core::modComManager.interfaceExists("SDR++ Server Source")) {
            std::string stJson;
            core::modComManager.callInterface("SDR++ Server Source", SDRPP_SRV_IFACE_CMD_GET_STATUS_JSON, NULL, &stJson);
            bool srvConnected = false;
            if (!stJson.empty()) {
                try {
                    auto sj = nlohmann::json::parse(stJson);
                    srvConnected = sj.value("connected", false);
                } catch (...) {}
            }
            if (!srvConnected) { return; }

            nlohmann::json req = {
                {"amp", false},
                {"bias_t", false},
                {"lna_gain", p.lnaDb},
                {"vga_gain", p.vgaDb}
            };
            std::string inStr = req.dump();
            std::string outStr;
            core::modComManager.callInterface("SDR++ Server Source", SDRPP_SRV_IFACE_CMD_SET_PARAM, &inStr, &outStr);
        }

        if (!p.useDabVfo && core::modComManager.interfaceExists("Radio") &&
            core::modComManager.getModuleName("Radio") == "radio") {
            int mode = p.radioMode;
            float bw = p.bandwidthHz;
            bool rds = p.rds;
            bool rdsInfo = p.rds;
            bool stereo = p.stereo;
            int sqMode = p.squelchOn ? 1 : 0; // SQUELCH_MODE_POWER : SQUELCH_MODE_OFF
            float sqLvl = p.squelchDb;

            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_MODE, &mode, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_BANDWIDTH, &bw, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_RDS, &rds, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_RDS_INFO, &rdsInfo, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_STEREO, &stereo, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_SQUELCH_MODE, &sqMode, NULL);
            core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_SQUELCH_LEVEL, &sqLvl, NULL);
        }

        lastAutoBandId = p.id;
        lastAutoBanner = std::string(p.shortName) + " (" +
                         (p.useDabVfo ? "DAB+" : radioModeName(p.radioMode)) +
                         ", LNA " + std::to_string((int)p.lnaDb) +
                         " / VGA " + std::to_string((int)p.vgaDb) + ")";
        flog::info("VIP Workbench: Auto-Profil aktiv -> {}", lastAutoBanner);
    }

    void tuneWithAutoPilot(double freqHz, int modeOverride = -1, float bwOverride = 0.0f) {
        const BandProfile* prof = findBandProfile(freqHz / 1e6);
        bool wantDab = (prof && prof->useDabVfo && gui::waterfall.vfos.count("DAB+ Decoder"));
        std::string targetVfo = wantDab ? "DAB+ Decoder" : (gui::waterfall.vfos.count("Radio") ? "Radio" : gui::waterfall.selectedVFO);

        if (!targetVfo.empty()) {
            gui::waterfall.selectedVFO = targetVfo;
            gui::waterfall.selectedVFOChanged = true;
            tuner::centerTuning(targetVfo, freqHz);
        } else {
            tuner::iqTuning(freqHz);
        }

        if (autoBandPilot && prof) {
            applyProfile(*prof);
        }

        // Apply specific bookmark mode/bandwidth override if provided and not DAB+
        if (!wantDab && core::modComManager.interfaceExists("Radio") &&
            core::modComManager.getModuleName("Radio") == "radio") {
            if (modeOverride >= 0) {
                core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_MODE, &modeOverride, NULL);
            }
            if (bwOverride > 0.0f) {
                core::modComManager.callInterface("Radio", RADIO_IFACE_CMD_SET_BANDWIDTH, &bwOverride, NULL);
            }
        }
    }

    void huntNextStrongestPeak() {
        double cf = gui::waterfall.getCenterFrequency();
        double vbw = gui::waterfall.getViewBandwidth();
        double voff = gui::waterfall.getViewOffset();
        double curF = getCurrentVfoFreqHz();
        double lower = (cf + voff) - (vbw * 0.5);

        int fftW = 0;
        float* fft = gui::waterfall.acquireLatestFFT(fftW);
        double bestF = -1.0;
        float bestDb = -999.0f;
        float floorDb = -999.0f;

        if (fft && fftW > 32 && vbw > 0.0) {
            std::vector<float> tmp(fft, fft + fftW);
            std::nth_element(tmp.begin(), tmp.begin() + fftW / 2, tmp.end());
            floorDb = tmp[fftW / 2];

            for (int i = 2; i < fftW - 2; i++) {
                double f = lower + ((double)i / (double)fftW) * vbw;
                if (std::abs(f - curF) < 150000.0) { continue; }
                if (fft[i] > floorDb + 10.0f && fft[i] > bestDb && !isNearRfiSpur(f / 1e6)) {
                    bestDb = fft[i];
                    bestF = f;
                }
            }
        }
        gui::waterfall.releaseLatestFFT();

        if (bestF > 0.0) {
            tuneWithAutoPilot(bestF);
        }
    }

    void reloadSearchCatalog() {
        std::vector<SearchEntry> items;
        const char* homeEnv = std::getenv("HOME");
#ifdef _WIN32
        if (!homeEnv) { homeEnv = std::getenv("USERPROFILE"); }
#endif
        std::string home = homeEnv ? homeEnv : ".";

        // 1. Load SDR++ bookmarks
        std::string bmPath = home + "/.config/sdrpp/frequency_manager_config.json";
        if (std::ifstream f{ bmPath }) {
            try {
                nlohmann::json j = nlohmann::json::parse(f);
                if (j.contains("lists") && j["lists"].is_object()) {
                    for (auto& [listName, listObj] : j["lists"].items()) {
                        if (!listObj.contains("bookmarks") || !listObj["bookmarks"].is_object()) { continue; }
                        for (auto& [bmName, bm] : listObj["bookmarks"].items()) {
                            SearchEntry e;
                            e.label = bmName;
                            e.category = listName;
                            e.freqHz = bm.value("frequency", 0.0);
                            e.modeHint = bm.value("mode", -1);
                            e.bwHint = bm.value("bandwidth", 0.0f);
                            e.isBookmark = true;
                            if (e.freqHz > 0.0) {
                                items.push_back(std::move(e));
                            }
                        }
                    }
                }
            } catch (...) {}
        }

        // 2. Load Kirchdorf band plan entries
        std::string bpPath = home + "/.local/share/sdrpp/bandplans/austria-kirchdorf.json";
        if (std::ifstream bf{ bpPath }) {
            try {
                nlohmann::json bj = nlohmann::json::parse(bf);
                if (bj.contains("bands") && bj["bands"].is_array()) {
                    for (auto& b : bj["bands"]) {
                        double s = b.value("start", 0.0);
                        double eFreq = b.value("end", 0.0);
                        if (eFreq > s && s > 0.0) {
                            SearchEntry e;
                            e.label = b.value("name", "Band");
                            e.category = "Bandplan";
                            e.freqHz = 0.5 * (s + eFreq);
                            e.bwHint = (float)(eFreq - s);
                            e.isBookmark = false;
                            items.push_back(std::move(e));
                        }
                    }
                }
            } catch (...) {}
        }

        catalog = std::move(items);
    }

    // ================= 0-6 GHz Live Panorama Sweep (fork/exec non-blocking) =================
    void applyPanoPreset(int idx, bool restartIfRunning) {
        panoPresetIdx = std::clamp(idx, 0, 4);
        const auto& pr = PANO_PRESETS[panoPresetIdx];
        bool wasRun = sweepRunning.load();
        if (wasRun && restartIfRunning) {
            stopSweep(false);
        }
        {
            std::lock_guard<std::mutex> lk(panoMtx);
            sweepStartMHz = pr.startMHz;
            sweepStopMHz = pr.stopMHz;
            sweepBinHz = pr.binHz;
            resetPanoramaBuffersLocked();
        }
        config.acquire();
        config.conf[name]["panoPresetIdx"] = panoPresetIdx;
        config.release(true);
        if (wasRun && restartIfRunning) {
            startSweep();
        }
    }

    void resetPanoramaBuffersLocked() {
        std::fill(liveDb.begin(), liveDb.end(), -110.0f);
        std::fill(peakDb.begin(), peakDb.end(), -110.0f);
        std::fill(avgDb.begin(), avgDb.end(), -110.0f);
        std::fill(hasBin.begin(), hasBin.end(), 0);
        std::fill(wfPixels.begin(), wfPixels.end(), 0);
        wfDirty = true;
        sweepCount = 0;
        sweepsPerSec = 0.0f;
    }

    void mapDbToTurboRgba(float db, uint8_t* rgba) const {
        float t = std::clamp((db - panoMinDb) / std::max(5.0f, panoMaxDb - panoMinDb), 0.0f, 1.0f);
        auto it = colormaps::maps.find("Turbo");
        if (it != colormaps::maps.end() && it->second.map && it->second.entryCount > 1) {
            int idx = std::clamp((int)std::lround(t * (it->second.entryCount - 1)), 0, it->second.entryCount - 1);
            rgba[0] = (uint8_t)std::clamp((int)(it->second.map[idx * 3 + 0] * 255.0f), 0, 255);
            rgba[1] = (uint8_t)std::clamp((int)(it->second.map[idx * 3 + 1] * 255.0f), 0, 255);
            rgba[2] = (uint8_t)std::clamp((int)(it->second.map[idx * 3 + 2] * 255.0f), 0, 255);
            rgba[3] = 255;
            return;
        }
        // Fallback crisp dark->cyan->yellow->red ramp
        rgba[0] = (uint8_t)(255.0f * std::clamp((t - 0.5f) * 2.0f, 0.0f, 1.0f));
        rgba[1] = (uint8_t)(255.0f * std::sin(t * 3.14159f));
        rgba[2] = (uint8_t)(255.0f * std::clamp(1.0f - t * 1.4f, 0.1f, 1.0f));
        rgba[3] = 255;
    }

    void pushWaterfallRowLocked() {
        const size_t rowBytes = (size_t)PANO_BINS * 4;
        std::memmove(wfPixels.data() + rowBytes, wfPixels.data(), rowBytes * (PANO_WF_ROWS - 1));
        for (int x = 0; x < PANO_BINS; x++) {
            float v = hasBin[x] ? liveDb[x] : panoMinDb;
            mapDbToTurboRgba(v, &wfPixels[x * 4]);
        }
        wfDirty = true;
    }

    void startSweep() {
        if (sweepRunning.load()) { return; }
        showPanoWindow = true;
        wasPlayingBeforeSweep = gui::mainWindow.isPlaying();
        if (wasPlayingBeforeSweep) {
            gui::mainWindow.setPlayState(false);
        }
        {
            std::lock_guard<std::mutex> lk(panoMtx);
            sweepStatusMsg = "Starte Live-Sweep über HackRF...";
        }
        sweepRunning.store(true);
        sweepThread = std::thread(&VipWorkbenchModule::sweepWorkerLoop, this);
    }

    void stopSweep(bool resumeSdrpp, double tuneAfterHz = -1.0) {
        if (sweepRunning.load() || sweepThread.joinable()) {
            sweepRunning.store(false);
#ifndef _WIN32
            pid_t pid = sweepChildPid.load();
            if (pid > 0) {
                kill(-pid, SIGTERM);
                kill(pid, SIGTERM);
            }
#endif
            if (sweepThread.joinable()) {
                sweepThread.join();
            }
#ifndef _WIN32
            // Ask Pi container to ensure hackrf_sweep exited cleanly so USB is immediately free
            std::system("ssh -4 -o BatchMode=yes -o ConnectTimeout=3 -p 22222 root@homeassistant.local \"docker exec hackrf-net pkill -f hackrf_sweep 2>/dev/null || true\" >/dev/null 2>&1");
#endif
        }

        if (resumeSdrpp) {
            if (tuneAfterHz > 0.0) {
                tuneWithAutoPilot(tuneAfterHz);
                if (!gui::mainWindow.isPlaying()) {
                    gui::mainWindow.setPlayState(true);
                }
            } else if (wasPlayingBeforeSweep && !gui::mainWindow.isPlaying()) {
                gui::mainWindow.setPlayState(true);
            }
        }
    }

    void sweepWorkerLoop() {
#ifdef _WIN32
        {
            std::lock_guard<std::mutex> lk(panoMtx);
            sweepStatusMsg = "0-6 GHz Pi-SSH-Sweep ist nur unter Linux verfuegbar";
        }
        sweepRunning.store(false);
        return;
#else
        // Wait briefly for SDR++ Server to release HackRF USB handle
        for (int i = 0; i < 10 && sweepRunning.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!sweepRunning.load()) { return; }

        int fLo = 1, fHi = 6000, binHz = 1000000;
        {
            std::lock_guard<std::mutex> lk(panoMtx);
            fLo = sweepStartMHz;
            fHi = sweepStopMHz;
            binHz = sweepBinHz;
        }

        // Strict safe gain args for RF AMP 04: AMP=0, Bias-T=0!
        std::ostringstream remoteCmd;
        remoteCmd << "docker exec hackrf-net hackrf_sweep -a 0 -l 16 -g 18 -f "
                  << fLo << ":" << fHi << " -w " << binHz;
        std::string cmdStr = remoteCmd.str();

        int pipefd[2];
        if (pipe(pipefd) != 0) {
            std::lock_guard<std::mutex> lk(panoMtx);
            sweepStatusMsg = "Fehler: pipe() fehlgeschlagen";
            sweepRunning.store(false);
            return;
        }

        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            close(pipefd[0]);
            dup2(pipefd[1], STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            close(pipefd[1]);
            const char* argv[] = {
                "ssh", "-4", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6",
                "-p", "22222", "root@homeassistant.local", cmdStr.c_str(), nullptr
            };
            execvp("ssh", const_cast<char* const*>(argv));
            _exit(127);
        }

        close(pipefd[1]);
        if (pid < 0) {
            close(pipefd[0]);
            std::lock_guard<std::mutex> lk(panoMtx);
            sweepStatusMsg = "Fehler: fork() fehlgeschlagen";
            sweepRunning.store(false);
            return;
        }
        sweepChildPid.store(pid);

        FILE* fp = fdopen(pipefd[0], "r");
        if (!fp) {
            close(pipefd[0]);
            kill(pid, SIGTERM);
            waitpid(pid, nullptr, 0);
            sweepChildPid.store(-1);
            sweepRunning.store(false);
            return;
        }

        {
            std::lock_guard<std::mutex> lk(panoMtx);
            sweepStatusMsg = "Live-Sweep aktiv (AMP=OFF, LNA=16, VGA=18)";
        }

        char lineBuf[8192];
        double prevLowHz = -1.0;
        auto fpsWinStart = std::chrono::steady_clock::now();
        int sweepsInWin = 0;

        while (sweepRunning.load() && fgets(lineBuf, sizeof(lineBuf), fp) != nullptr) {
            // Parse hackrf_sweep CSV: date, time, hz_low, hz_high, bin_width, num_samples, dB0, dB1, ...
            char* saveptr = nullptr;
            char* toks[8];
            int idx = 0;
            double hzLow = 0.0, hzHigh = 0.0;
            std::vector<float> vals;
            vals.reserve(64);

            char* tok = strtok_r(lineBuf, ",", &saveptr);
            while (tok) {
                if (idx == 2) { hzLow = std::atof(tok); }
                else if (idx == 3) { hzHigh = std::atof(tok); }
                else if (idx >= 6) {
                    while (*tok == ' ') { tok++; }
                    if (*tok && *tok != '\n' && *tok != '\r') {
                        vals.push_back((float)std::atof(tok));
                    }
                }
                idx++;
                tok = strtok_r(nullptr, ",", &saveptr);
            }

            if (vals.empty() || hzHigh <= hzLow) { continue; }

            std::lock_guard<std::mutex> lk(panoMtx);
            double spanMHz = std::max(1.0, (double)(sweepStopMHz - sweepStartMHz));
            double startHz = (double)sweepStartMHz * 1e6;

            // Detect wrap-around to start of sweep -> push completed waterfall row!
            if (prevLowHz > 0.0 && hzLow + 5e6 < prevLowHz) {
                pushWaterfallRowLocked();
                sweepCount++;
                sweepsInWin++;
                auto now = std::chrono::steady_clock::now();
                double dt = std::chrono::duration<double>(now - fpsWinStart).count();
                if (dt >= 1.0) {
                    sweepsPerSec = (float)((double)sweepsInWin / dt);
                    sweepsInWin = 0;
                    fpsWinStart = now;
                }
            }
            prevLowHz = hzLow;

            double stepHz = (hzHigh - hzLow) / (double)vals.size();
            for (size_t i = 0; i < vals.size(); i++) {
                double fMHz = (hzLow + ((double)i + 0.5) * stepHz) / 1e6;
                int b = (int)((fMHz - (double)sweepStartMHz) / spanMHz * (double)PANO_BINS);
                if (b < 0 || b >= PANO_BINS) { continue; }
                float db = vals[i];
                if (!hasBin[b]) {
                    liveDb[b] = db;
                    peakDb[b] = db;
                    avgDb[b] = db;
                    hasBin[b] = 1;
                } else {
                    liveDb[b] = db;
                    avgDb[b] = 0.80f * avgDb[b] + 0.20f * db;
                    if (db > peakDb[b]) { peakDb[b] = db; }
                }
            }
            (void)startHz;
        }

        fclose(fp);
        int status = 0;
        waitpid(pid, &status, 0);
        sweepChildPid.store(-1);
        sweepRunning.store(false);
        {
            std::lock_guard<std::mutex> lk(panoMtx);
            if (sweepStatusMsg.find("Fehler") == std::string::npos) {
                sweepStatusMsg = "Sweep gestoppt";
            }
        }
#endif
    }

    void drawPanoramaWindow() {
        if (!showPanoWindow) { return; }

        ImGui::SetNextWindowSize(ImVec2(1180.0f, 580.0f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("0-6 GHz Live Panoramic Spectrum Analyzer (HackRF)##_vip_pano", &showPanoWindow)) {
            ImGui::End();
            return;
        }

        bool isRunning = sweepRunning.load();
        // 1. Controls Toolbar
        if (isRunning) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.18f, 0.22f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.92f, 0.24f, 0.28f, 1.0f));
            if (ImGui::Button("STOP SWEEP##_vip_stop")) {
                stopSweep(true);
            }
            ImGui::PopStyleColor(2);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.06f, 0.65f, 0.45f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.09f, 0.78f, 0.54f, 1.0f));
            if (ImGui::Button("START LIVE SWEEP##_vip_start")) {
                startSweep();
            }
            ImGui::PopStyleColor(2);
        }

        ImGui::SameLine();
        for (int i = 0; i < 5; i++) {
            if (i > 0) { ImGui::SameLine(); }
            bool active = (panoPresetIdx == i);
            if (active) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.02f, 0.52f, 0.78f, 1.0f)); }
            if (ImGui::Button(CONCAT(PANO_PRESETS[i].label, "##_vip_rng"))) {
                applyPanoPreset(i, true);
            }
            if (active) { ImGui::PopStyleColor(); }
        }

        ImGui::SameLine();
        ImGui::Checkbox("Peak Hold##_vip_pkhold", &panoPeakHold);
        ImGui::SameLine();
        if (ImGui::Button("Reset Peak##_vip_rstpk")) {
            std::lock_guard<std::mutex> lk(panoMtx);
            for (int i = 0; i < PANO_BINS; i++) {
                peakDb[i] = hasBin[i] ? liveDb[i] : -110.0f;
            }
        }

        ImGui::SameLine();
        ImGui::SetNextItemWidth(75.0f);
        if (ImGui::SliderFloat("Min##_vip_min", &panoMinDb, -115.0f, -40.0f, "%.0f")) {
            panoMinDb = std::min(panoMinDb, panoMaxDb - 10.0f);
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(75.0f);
        if (ImGui::SliderFloat("Max##_vip_max", &panoMaxDb, -60.0f, 0.0f, "%.0f")) {
            panoMaxDb = std::max(panoMaxDb, panoMinDb + 10.0f);
        }

        std::vector<float> liveCopy, peakCopy;
        int sStart = 1, sStop = 6000;
        uint64_t swCnt = 0;
        float swFps = 0.0f;
        std::string statusCopy;
        {
            std::lock_guard<std::mutex> lk(panoMtx);
            liveCopy = liveDb;
            peakCopy = peakDb;
            sStart = sweepStartMHz;
            sStop = sweepStopMHz;
            swCnt = sweepCount;
            swFps = sweepsPerSec;
            statusCopy = sweepStatusMsg;
            if (wfDirty) {
                if (wfTexId == 0) {
                    glGenTextures(1, &wfTexId);
                }
                glBindTexture(GL_TEXTURE_2D, wfTexId);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, PANO_BINS, PANO_WF_ROWS, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, wfPixels.data());
                wfDirty = false;
            }
        }

        ImGui::TextColored(isRunning ? ImVec4(0.18f, 0.90f, 0.62f, 1.0f) : ImVec4(0.65f, 0.72f, 0.80f, 1.0f),
                           "%s | Sweeps: %llu (%.1f/s) | Links-Klick ins Spektrum = Sofort in SDR++ tunen & Auto-Profil aktivieren",
                           statusCopy.c_str(), (unsigned long long)swCnt, swFps);

        ImVec2 avail = ImGui::GetContentRegionAvail();
        float plotW = std::max(300.0f, avail.x);
        float specH = std::clamp(avail.y * 0.50f, 140.0f, 280.0f);
        float wfH = std::max(100.0f, avail.y - specH - 12.0f);

        // 2. Upper Panorama Spectrum Graph
        ImVec2 pMin = ImGui::GetCursorScreenPos();
        ImVec2 pMax(pMin.x + plotW, pMin.y + specH);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pMin, pMax, IM_COL32(7, 10, 17, 255));
        dl->AddRect(pMin, pMax, IM_COL32(45, 65, 92, 220));

        double spanMHz = std::max(1.0, (double)(sStop - sStart));

        // Band overlays
        for (const auto& bp : BAND_PROFILES) {
            for (const auto& r : bp.ranges) {
                if (r.fEndMHz < sStart || r.fStartMHz > sStop) { continue; }
                float x1 = pMin.x + (float)((std::max(r.fStartMHz, (double)sStart) - sStart) / spanMHz) * plotW;
                float x2 = pMin.x + (float)((std::min(r.fEndMHz, (double)sStop) - sStart) / spanMHz) * plotW;
                x2 = std::max(x2, x1 + 2.0f);
                ImU32 fillCol = ImGui::ColorConvertFloat4ToU32(ImVec4(bp.accentColor.x, bp.accentColor.y, bp.accentColor.z, 0.14f));
                ImU32 txtCol = ImGui::ColorConvertFloat4ToU32(ImVec4(bp.accentColor.x, bp.accentColor.y, bp.accentColor.z, 0.90f));
                dl->AddRectFilled(ImVec2(x1, pMin.y), ImVec2(x2, pMax.y), fillCol);
                if (x2 - x1 >= 26.0f) {
                    dl->AddText(ImVec2(x1 + 3.0f, pMin.y + 3.0f), txtCol, bp.shortName);
                }
            }
        }

        // Grid lines
        for (int g = 1; g < 10; g++) {
            float gx = pMin.x + plotW * (float)g / 10.0f;
            dl->AddLine(ImVec2(gx, pMin.y), ImVec2(gx, pMax.y), IM_COL32(38, 50, 68, 120));
            double fLbl = sStart + spanMHz * (double)g / 10.0;
            char fb[32];
            snprintf(fb, sizeof(fb), "%.0fM", fLbl);
            dl->AddText(ImVec2(gx + 2.0f, pMax.y - 15.0f), IM_COL32(150, 170, 195, 200), fb);
        }
        float dbRange = std::max(5.0f, panoMaxDb - panoMinDb);
        for (float d = std::ceil(panoMinDb / 10.0f) * 10.0f; d < panoMaxDb; d += 10.0f) {
            float gy = pMax.y - ((d - panoMinDb) / dbRange) * specH;
            dl->AddLine(ImVec2(pMin.x, gy), ImVec2(pMax.x, gy), IM_COL32(38, 50, 68, 120));
            char dbBuf[16];
            snprintf(dbBuf, sizeof(dbBuf), "%.0f", d);
            dl->AddText(ImVec2(pMin.x + 4.0f, gy - 12.0f), IM_COL32(140, 160, 185, 190), dbBuf);
        }

        auto toScreenY = [&](float db) {
            float t = std::clamp((db - panoMinDb) / dbRange, 0.0f, 1.0f);
            return pMax.y - t * (specH - 4.0f) - 2.0f;
        };

        // Peak-Hold trace
        if (panoPeakHold) {
            for (int i = 1; i < PANO_BINS; i++) {
                float x0 = pMin.x + ((float)(i - 1) / (PANO_BINS - 1)) * plotW;
                float x1 = pMin.x + ((float)i / (PANO_BINS - 1)) * plotW;
                dl->AddLine(ImVec2(x0, toScreenY(peakCopy[i - 1])),
                            ImVec2(x1, toScreenY(peakCopy[i])),
                            IM_COL32(245, 158, 11, 210), 1.3f);
            }
        }
        // Live trace
        for (int i = 1; i < PANO_BINS; i++) {
            float x0 = pMin.x + ((float)(i - 1) / (PANO_BINS - 1)) * plotW;
            float x1 = pMin.x + ((float)i / (PANO_BINS - 1)) * plotW;
            dl->AddLine(ImVec2(x0, toScreenY(liveCopy[i - 1])),
                        ImVec2(x1, toScreenY(liveCopy[i])),
                        IM_COL32(34, 211, 238, 245), 1.6f);
        }

        ImGui::InvisibleButton("##_vip_spec_hit", ImVec2(plotW, specH));
        bool specHovered = ImGui::IsItemHovered();
        bool specClicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

        // 3. Lower Scrolling Color Waterfall
        ImVec2 wMin = ImGui::GetCursorScreenPos();
        ImVec2 wMax(wMin.x + plotW, wMin.y + wfH);
        if (wfTexId != 0) {
            ImGui::Image((ImTextureID)(uintptr_t)wfTexId, ImVec2(plotW, wfH));
        } else {
            dl->AddRectFilled(wMin, wMax, IM_COL32(5, 8, 14, 255));
        }
        bool wfHovered = ImGui::IsItemHovered();
        bool wfClicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);

        // 4. Crosshair + Tooltip + 1-Click Tune
        if (specHovered || wfHovered) {
            ImVec2 mp = ImGui::GetIO().MousePos;
            float relX = std::clamp((mp.x - pMin.x) / plotW, 0.0f, 1.0f);
            double hoverMHz = sStart + (double)relX * spanMHz;
            int binIdx = std::clamp((int)(relX * (PANO_BINS - 1)), 0, PANO_BINS - 1);

            dl->AddLine(ImVec2(mp.x, pMin.y), ImVec2(mp.x, wMax.y), IM_COL32(255, 255, 255, 160), 1.0f);
            std::string bandDesc = findBandLabelForFreq(hoverMHz);
            double rfiFreq = 0.0;
            bool isRfi = isNearRfiSpur(hoverMHz, &rfiFreq);

            if (isRfi) {
                ImGui::SetTooltip("%.2f MHz | Live: %.1f dBFS | Peak: %.1f dBFS\n%s\n[!] Lokaler Elektronik-Takt (~%.0f MHz RFI)",
                                  hoverMHz, liveCopy[binIdx], peakCopy[binIdx], bandDesc.c_str(), rfiFreq);
            } else {
                ImGui::SetTooltip("%.2f MHz | Live: %.1f dBFS | Peak: %.1f dBFS\n%s\nKlick = Direkt in SDR++ tunen",
                                  hoverMHz, liveCopy[binIdx], peakCopy[binIdx], bandDesc.c_str());
            }

            if (specClicked || wfClicked) {
                double targetHz = hoverMHz * 1e6;
                ImGui::End();
                stopSweep(true, targetHz);
                return;
            }
        }

        ImGui::End();
    }

    // ================= FFT Redraw Hook (Auto-Band-Pilot + Live SNR Stats) =================
    static void fftRedraw(ImGui::WaterFall::FFTRedrawArgs args, void* ctx) {
        (void)args;
        VipWorkbenchModule* _this = (VipWorkbenchModule*)ctx;
        if (!_this->enabled) { return; }

        double curFreqHz = _this->getCurrentVfoFreqHz();
        double curMHz = curFreqHz / 1e6;
        const BandProfile* prof = findBandProfile(curMHz);
        std::string curId = prof ? prof->id : "";

        // Periodically compute FFT Floor & Peak dB for HUD (throttle ~5 Hz)
        auto now = std::chrono::steady_clock::now();
        if (now - _this->lastHudUpdate >= std::chrono::milliseconds(200)) {
            _this->lastHudUpdate = now;
            int fftW = 0;
            float* fft = gui::waterfall.acquireLatestFFT(fftW);
            if (fft && fftW > 8) {
                float mx = fft[0];
                std::vector<float> s(fft, fft + fftW);
                std::nth_element(s.begin(), s.begin() + fftW / 2, s.end());
                _this->cachedFloorDb = s[fftW / 2];
                for (int i = 1; i < fftW; i++) {
                    if (fft[i] > mx) { mx = fft[i]; }
                }
                _this->cachedPeakDb = mx;
            }
            gui::waterfall.releaseLatestFFT();
        }

        // Auto-Band-Pilot: wait 4s post-startup until SDR++ Server UI handshake is complete & FFT is live
        if (_this->autoBandPilot && prof && curId != _this->lastAutoBandId &&
            gui::mainWindow.isPlaying() &&
            (now - _this->startupTime >= std::chrono::seconds(4)) &&
            _this->cachedFloorDb > -500.0f) {
            if (curId != _this->pendingBandId) {
                _this->pendingBandId = curId;
                _this->pendingBandSince = now;
            } else if (now - _this->pendingBandSince >= std::chrono::milliseconds(400)) {
                _this->applyProfile(*prof);
            }
        } else if (!prof) {
            _this->pendingBandId.clear();
        }
    }

    // ================= Sidebar Menu UI =================
    static void menuHandler(void* ctx) {
        VipWorkbenchModule* _this = (VipWorkbenchModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        if (!_this->enabled) { style::beginDisabled(); }

        std::string activeSrc = sourcemenu::getSelectedSource();
        bool isHfWeb = (activeSrc.find("WebSDR") != std::string::npos ||
                        activeSrc.find("KiwiSDR") != std::string::npos);

        // Draw floating 0-6 GHz Panorama window only when HackRF source is active
        if (!isHfWeb) {
            _this->drawPanoramaWindow();
        }

        if (!isHfWeb) {
            // 1. Prominent 0-6 GHz Live Panorama Launch Button
            bool isSweeping = _this->sweepRunning.load();
            ImGui::PushStyleColor(ImGuiCol_Button, isSweeping ? ImVec4(0.78f, 0.18f, 0.22f, 1.0f) : ImVec4(0.04f, 0.48f, 0.72f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, isSweeping ? ImVec4(0.90f, 0.24f, 0.28f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered));
            const char* panoBtnLbl = isSweeping
                ? "0-6 GHz LIVE PANORAMA AKTIV (Oeffnen)##_vip_panobtn"
                : "0-6 GHz LIVE PANORAMA STARTEN##_vip_panobtn";
            if (ImGui::Button(panoBtnLbl, ImVec2(menuWidth, 28.0f))) {
                _this->showPanoWindow = true;
                if (!isSweeping) {
                    _this->startSweep();
                }
            }
            ImGui::PopStyleColor(2);
        } else {
            ImGui::TextColored(ImVec4(0.22f, 0.78f, 0.96f, 1.0f), "Aktive Quelle: %s (0-30 MHz HF)", activeSrc.c_str());
        }

        // 2. Live Signal Intelligence HUD Card
        double curFreqHz = _this->getCurrentVfoFreqHz();
        double curMHz = curFreqHz / 1e6;
        const BandProfile* prof = findBandProfile(curMHz);
        double rfiHit = 0.0;
        bool isRfi = !isHfWeb && isNearRfiSpur(curMHz, &rfiHit);

        ImGui::Spacing();
        float hudH = (isHfWeb ? 52.0f : (isRfi ? 84.0f : 68.0f)) * style::uiScale;
        ImGui::BeginChild("##_vip_hud", ImVec2(menuWidth, hudH), true, ImGuiWindowFlags_NoScrollbar);
        if (prof && !isHfWeb) {
            ImGui::TextColored(prof->accentColor, "%s | %.3f MHz%s",
                               prof->fullName, curMHz,
                               prof->isPassiveOnly ? " [PASSIV]" : "");
        } else {
            ImGui::TextColored(ImVec4(0.78f, 0.85f, 0.94f, 1.0f),
                               isHfWeb ? "Kurzwelle / MW | %.2f kHz" : "Freie Frequenz | %.3f MHz",
                               isHfWeb ? (curFreqHz / 1000.0) : curMHz);
        }
        if (isRfi) {
            ImGui::TextColored(ImVec4(0.98f, 0.80f, 0.15f, 1.0f),
                               "[!] Naehe Takt-Spur (~%.0f MHz RFI)", rfiHit);
        }
        float vfoSnr = gui::waterfall.selectedVFOSNR;
        bool validSnr = std::isfinite(vfoSnr) && vfoSnr >= -10.0f && vfoSnr <= 75.0f;
        float dispSnr = validSnr ? vfoSnr
                                 : ((_this->cachedPeakDb > -145.0f && _this->cachedFloorDb > -155.0f)
                                        ? std::clamp(_this->cachedPeakDb - _this->cachedFloorDb, 0.0f, 60.0f)
                                        : 0.0f);
        ImGui::Text("VFO-SNR: %.1f dB | Spitze: %.1f | Basis: %.1f dBFS",
                    dispSnr, _this->cachedPeakDb, _this->cachedFloorDb);
        if (!isHfWeb && !_this->lastAutoBanner.empty()) {
            ImGui::TextDisabled("Profil: %s", _this->lastAutoBanner.c_str());
        }
        ImGui::EndChild();

        if (!isHfWeb) {
            // Auto-Pilot Toggle + Peak Hunter
            float halfW = (menuWidth - ImGui::GetStyle().ItemSpacing.x) * 0.62f;
            if (ImGui::Checkbox("Auto-Band-Pilot##_vip_ap", &_this->autoBandPilot)) {
                config.acquire();
                config.conf[_this->name]["autoBandPilot"] = _this->autoBandPilot;
                config.release(true);
                if (_this->autoBandPilot && prof) {
                    _this->applyProfile(*prof);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Naechster Peak##_vip_pk", ImVec2(menuWidth - halfW - 32.0f > 75.0f ? ImGui::GetContentRegionAvail().x : 0.0f, 0))) {
                _this->huntNextStrongestPeak();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Springt zum staerksten realen Signal im aktuellen Spektrum (ignoriert RFI-Spurs)");
            }

            // 3. 1-Click VHF/UHF/SHF Band Ribbon (3 rows x 4 spacious buttons)
            ImGui::Separator();
            ImGui::TextUnformatted("1-Klick Band-Schnellwahl (Auto-Profil):");
            float colSp = ImGui::GetStyle().ItemSpacing.x;
            float rBtnW = std::floor((menuWidth - colSp * 3.0f) / 4.0f);
            for (int i = 0; i < 12; i++) {
                const BandProfile* bp = findBandById(RIBBON_IDS[i]);
                if (!bp) { continue; }
                if (i % 4 != 0) { ImGui::SameLine(); }
                bool isCur = (prof && std::strcmp(prof->id, bp->id) == 0);
                if (isCur) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(bp->accentColor.x * 0.45f, bp->accentColor.y * 0.45f, bp->accentColor.z * 0.45f, 1.0f));
                }
                if (ImGui::Button(CONCAT(bp->shortName, "##_vip_rb"), ImVec2(rBtnW, 0))) {
                    _this->tuneWithAutoPilot(bp->defaultFreqHz);
                }
                if (isCur) { ImGui::PopStyleColor(); }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s\nDemod: %s | BW: %.1f kHz | LNA %.0f / VGA %.0f | SR %s",
                                      bp->fullName, radioModeName(bp->radioMode),
                                      bp->bandwidthHz / 1000.0f, bp->lnaDb, bp->vgaDb, bp->sampleRateStr);
                }
            }
        } else {
            // 3b. HF Quick Ribbon when Uni Twente or KiwiSDR is active (3 rows x 4 spacious buttons)
            struct HfRibbonItem { const char* label; double freqHz; };
            static const HfRibbonItem kHfRibbon[12] = {
                { "DCF77 77k", 77500.0 },    { "LW 198k",   198000.0 },  { "MW 1440",   1440000.0 }, { "160m",    1850000.0 },
                { "80m SSB",   3650000.0 },  { "UVB-76",    4625000.0 }, { "49m Ch292", 6070000.0 }, { "40m FT8", 7074000.0 },
                { "31m 9500",  9500000.0 },  { "20m FT8",   14074000.0 },{ "CB 27M",    27185000.0 },{ "10m 28M", 28400000.0 }
            };
            ImGui::Separator();
            ImGui::TextUnformatted("HF / Kurzwellen-Baender (1-Klick):");
            float colSp = ImGui::GetStyle().ItemSpacing.x;
            float rBtnW = std::floor((menuWidth - colSp * 3.0f) / 4.0f);
            for (int i = 0; i < 12; i++) {
                if (i % 4 != 0) { ImGui::SameLine(); }
                bool isCur = std::fabs(curFreqHz - kHfRibbon[i].freqHz) < 5000.0;
                if (isCur) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.03f, 0.54f, 0.80f, 1.0f)); }
                if (ImGui::Button(CONCAT(kHfRibbon[i].label, "##_vip_hf"), ImVec2(rBtnW, 0))) {
                    std::string targetVfo = gui::waterfall.vfos.count("Radio") ? "Radio" : gui::waterfall.selectedVFO;
                    if (!targetVfo.empty()) {
                        gui::waterfall.selectedVFO = targetVfo;
                        gui::waterfall.selectedVFOChanged = true;
                        tuner::centerTuning(targetVfo, kHfRibbon[i].freqHz);
                    } else {
                        tuner::iqTuning(kHfRibbon[i].freqHz);
                    }
                }
                if (isCur) { ImGui::PopStyleColor(); }
            }
        }

        // 4. VIP Instant Fuzzy Search across Bookmarks + Bandplan (context-aware on HF!)
        ImGui::Separator();
        ImGui::TextUnformatted("Sofort-Suche (Sender / Band / MHz):");
        float relW = 42.0f * style::uiScale;
        ImGui::SetNextItemWidth(std::max(80.0f, menuWidth - relW - ImGui::GetStyle().ItemSpacing.x - 4.0f));
        bool enterPressed = ImGui::InputTextWithHint("##_vip_search", "Sender, Band oder kHz suchen...",
                                                     _this->searchBuf, sizeof(_this->searchBuf),
                                                     ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button("Neu##_vip_reload", ImVec2(relW, 0))) {
            _this->reloadSearchCatalog();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Bookmarks & Bandplan neu laden (%zu Eintraege)", _this->catalog.size());
        }

        std::string q = toLowerCopy(std::string(_this->searchBuf));
        std::vector<const SearchEntry*> matches;
        for (const auto& item : _this->catalog) {
            if (q.empty()) {
                if (!item.isBookmark) { continue; }
                if (isHfWeb && item.freqHz >= 30e6) { continue; }
            } else {
                char fStr[32];
                snprintf(fStr, sizeof(fStr), "%.3f", item.freqHz / 1e6);
                std::string hay = toLowerCopy(item.label + " " + item.category + " " + fStr);
                if (hay.find(q) == std::string::npos) { continue; }
            }
            matches.push_back(&item);
            if (matches.size() >= 30) { break; }
        }

        struct CuratedHfStation { const char* label; const char* cat; double freqHz; };
        static const CuratedHfStation kCuratedHf[] = {
            { "DDH47 Wetterfax",     "Seewetter RTTY",  3855000.0 },
            { "Shannon VOLMET",      "Flugwetter USB",  5505000.0 },
            { "RWM Zeitzeichen",     "Referenz CW/AM",  4996000.0 },
            { "NAVTEX Seewetter",    "Maritim 518k",     518000.0 },
            { "BBC World Service",   "Rundfunk AM",     9410000.0 },
            { "40m CW Anruf",        "Amateurfunk CW",  7030000.0 },
            { "20m SSB Europa",      "Amateurfunk USB", 14200000.0 },
            { "15m FT8 DX",          "Amateurfunk USB", 21074000.0 },
        };

        if (enterPressed && !matches.empty()) {
            const SearchEntry* first = matches[0];
            _this->tuneWithAutoPilot(first->freqHz, first->isBookmark ? first->modeHint : -1,
                                     first->isBookmark ? first->bwHint : 0.0f);
        }

        float listH = q.empty() ? (86.0f * style::uiScale)
                                : std::clamp((float)matches.size() * 22.0f + 10.0f, 52.0f, 160.0f);
        ImGui::BeginChild("##_vip_search_list", ImVec2(menuWidth, listH), true);
        if (isHfWeb && q.empty()) {
            for (size_t i = 0; i < sizeof(kCuratedHf) / sizeof(kCuratedHf[0]); i++) {
                char row[160];
                snprintf(row, sizeof(row), "%s  [%.1f kHz]##_vip_hfcur_%zu", kCuratedHf[i].label, kCuratedHf[i].freqHz / 1e3, i);
                if (ImGui::Selectable(row)) {
                    std::string targetVfo = gui::waterfall.vfos.count("Radio") ? "Radio" : gui::waterfall.selectedVFO;
                    if (!targetVfo.empty()) {
                        gui::waterfall.selectedVFO = targetVfo;
                        gui::waterfall.selectedVFOChanged = true;
                        tuner::centerTuning(targetVfo, kCuratedHf[i].freqHz);
                    } else {
                        tuner::iqTuning(kCuratedHf[i].freqHz);
                    }
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Kategorie: %s\nFrequenz: %.2f kHz", kCuratedHf[i].cat, kCuratedHf[i].freqHz / 1e3);
                }
            }
        }
        for (size_t i = 0; i < matches.size(); i++) {
            const SearchEntry* e = matches[i];
            char row[192];
            if (isHfWeb && e->freqHz < 30e6) {
                snprintf(row, sizeof(row), "%s  [%.1f kHz]##_vip_sr_%zu", e->label.c_str(), e->freqHz / 1e3, i);
            } else {
                snprintf(row, sizeof(row), "%s  [%.3f MHz]##_vip_sr_%zu", e->label.c_str(), e->freqHz / 1e6, i);
            }
            if (ImGui::Selectable(row)) {
                _this->tuneWithAutoPilot(e->freqHz, e->isBookmark ? e->modeHint : -1,
                                         e->isBookmark ? e->bwHint : 0.0f);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Kategorie: %s\nFrequenz: %.4f MHz\nKlick = Direkt tunen + Auto-Profil",
                                  e->category.c_str(), e->freqHz / 1e6);
            }
        }
        if (matches.empty() && !(isHfWeb && q.empty())) {
            ImGui::TextDisabled("Keine Treffer fuer '%s'", _this->searchBuf);
        }
        ImGui::EndChild();

        if (!_this->enabled) { style::endDisabled(); }
    }

    std::string name;
    bool enabled = true;
    bool autoBandPilot = true;
    bool showPanoWindow = false;
    bool panoPeakHold = true;
    bool wasPlayingBeforeSweep = false;

    int panoPresetIdx = 0;
    int sweepStartMHz = 1;
    int sweepStopMHz = 6000;
    int sweepBinHz = 1000000;
    float panoMinDb = -95.0f;
    float panoMaxDb = -20.0f;

    float cachedPeakDb = -100.0f;
    float cachedFloorDb = -100.0f;
    std::string lastAutoBandId;
    std::string pendingBandId;
    std::string lastAutoBanner;
    std::chrono::steady_clock::time_point lastHudUpdate{};
    std::chrono::steady_clock::time_point pendingBandSince{};
    std::chrono::steady_clock::time_point startupTime = std::chrono::steady_clock::now();

    char searchBuf[128] = "";
    std::vector<SearchEntry> catalog;

    EventHandler<ImGui::WaterFall::FFTRedrawArgs> fftRedrawHandler;

    std::atomic<bool> sweepRunning{ false };
#ifndef _WIN32
    std::atomic<pid_t> sweepChildPid{ -1 };
#endif
    std::thread sweepThread;
    std::mutex panoMtx;
    std::vector<float> liveDb;
    std::vector<float> peakDb;
    std::vector<float> avgDb;
    std::vector<uint8_t> hasBin;
    std::vector<uint8_t> wfPixels;
    bool wfDirty = false;
    GLuint wfTexId = 0;
    uint64_t sweepCount = 0;
    float sweepsPerSec = 0.0f;
    std::string sweepStatusMsg = "Bereit";
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    config.setPath(core::args["root"].s() + "/vip_workbench_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new VipWorkbenchModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (VipWorkbenchModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
