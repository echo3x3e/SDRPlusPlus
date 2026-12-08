#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <signal_path/signal_path.h>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>
#include <string>

SDRPP_MOD_INFO{
    /* Name:            */ "scanner",
    /* Description:     */ "Frequency scanner for SDR++",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

class ScannerModule : public ModuleManager::Instance {
public:
    ScannerModule(std::string name) {
        this->name = name;
        gui::menu.registerEntry(name, menuHandler, this, NULL);
    }

    ~ScannerModule() {
        gui::menu.removeEntry(name);
        stop();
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
    static void menuHandler(void* ctx) {
        ScannerModule* _this = (ScannerModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        float gap = ImGui::GetStyle().ItemSpacing.x;

        // 1-Click Band Scan Presets
        struct ScanPreset { const char* label; double start; double stop; double step; };
        static const ScanPreset kScanPresets[] = {
            { "UKW",     87500000.0,  108000000.0, 100000.0 },
            { "Flugfunk",118000000.0, 137000000.0, 25000.0 },
            { "2m Rel",  145600000.0, 145800000.0, 12500.0 },
            { "PMR446",  446006250.0, 446193750.0, 12500.0 },
            { "70cm",    438000000.0, 439500000.0, 12500.0 },
            { "CB 27M",  26965000.0,  27405000.0,  10000.0 },
        };
        if (_this->running) { ImGui::BeginDisabled(); }
        float pBtnW = std::floor((menuWidth - gap * 2.0f) / 3.0f);
        for (int p = 0; p < 6; p++) {
            if (p % 3 != 0) { ImGui::SameLine(); }
            if (ImGui::Button((std::string(kScanPresets[p].label) + "##_scn_pre_" + std::to_string(p)).c_str(), ImVec2(pBtnW, 0))) {
                _this->startFreq = kScanPresets[p].start;
                _this->stopFreq  = kScanPresets[p].stop;
                _this->interval  = kScanPresets[p].step;
                _this->current   = kScanPresets[p].start;
            }
        }
        ImGui::LeftLabel("Start");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##start_freq_scanner", &_this->startFreq, 100.0, 100000.0, "%0.0f")) {
            _this->startFreq = round(_this->startFreq);
        }
        ImGui::LeftLabel("Stop");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##stop_freq_scanner", &_this->stopFreq, 100.0, 100000.0, "%0.0f")) {
            _this->stopFreq = round(_this->stopFreq);
        }
        ImGui::LeftLabel("Interval");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##interval_scanner", &_this->interval, 100.0, 100000.0, "%0.0f")) {
            _this->interval = round(_this->interval);
        }
        ImGui::LeftLabel("Passband Ratio (%)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##pb_ratio_scanner", &_this->passbandRatio, 1.0, 10.0, "%0.0f")) {
            _this->passbandRatio = std::clamp<double>(round(_this->passbandRatio), 1.0, 100.0);
        }
        ImGui::LeftLabel("Tuning Time (ms)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##tuning_time_scanner", &_this->tuningTime, 100, 1000)) {
            _this->tuningTime = std::clamp<int>(_this->tuningTime, 100, 10000.0);
        }
        ImGui::LeftLabel("Linger Time (ms)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##linger_time_scanner", &_this->lingerTime, 100, 1000)) {
            _this->lingerTime = std::clamp<int>(_this->lingerTime, 100, 10000.0);
        }
        if (_this->running) { ImGui::EndDisabled(); }

        ImGui::LeftLabel("Schwelle");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        ImGui::SliderFloat("##scanner_level", &_this->level, -150.0, 0.0, "%.1f dB");

        ImGui::Checkbox("Auto-Mute beim Suchen##_scn_amute", &_this->autoMuteWhileSeeking);

        ImGui::BeginTable(("scanner_bottom_btn_table" + _this->name).c_str(), 2);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (ImGui::Button(("<<##scanner_back_" + _this->name).c_str(), ImVec2(ImGui::GetContentRegionAvail().x, 0))) {
            std::lock_guard<std::mutex> lck(_this->scanMtx);
            _this->reverseLock = true;
            _this->receiving = false;
            _this->scanUp = false;
        }
        ImGui::TableSetColumnIndex(1);
        if (ImGui::Button((">>##scanner_forw_" + _this->name).c_str(), ImVec2(ImGui::GetContentRegionAvail().x, 0))) {
            std::lock_guard<std::mutex> lck(_this->scanMtx);
            _this->reverseLock = true;
            _this->receiving = false;
            _this->scanUp = true;
        }
        ImGui::EndTable();

        // Lockout controls
        {
            float halfW = std::floor((menuWidth - gap) * 0.5f);
            if (ImGui::Button("Frequenz sperren##_scn_lock", ImVec2(halfW, 0))) {
                std::lock_guard<std::mutex> lck(_this->scanMtx);
                double f = _this->current;
                _this->lockouts.push_back(f);
                _this->receiving = false;
            }
            ImGui::SameLine();
            char clrBuf[48];
            snprintf(clrBuf, sizeof(clrBuf), "Sperren leeren (%zu)##_scn_clrlk", _this->lockouts.size());
            if (ImGui::Button(clrBuf, ImVec2(halfW, 0))) {
                std::lock_guard<std::mutex> lck(_this->scanMtx);
                _this->lockouts.clear();
            }
        }

        if (!_this->running) {
            if (ImGui::Button("Start##scanner_start", ImVec2(menuWidth, 0))) {
                _this->start();
            }
            ImGui::TextDisabled("Status: Bereit");
        }
        else {
            if (ImGui::Button("Stop##scanner_start", ImVec2(menuWidth, 0))) {
                _this->stop();
            }
            if (_this->receiving) {
                ImGui::TextColored(ImVec4(0.18f, 0.90f, 0.62f, 1.0f), "Status: Empfang (%.4f MHz)", _this->current / 1e6);
            }
            else if (_this->tuning) {
                ImGui::TextColored(ImVec4(0.22f, 0.78f, 0.96f, 1.0f), "Status: Abstimmen...");
            }
            else {
                ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.15f, 1.0f), "Status: Suche (%.4f MHz)", _this->current / 1e6);
            }
        }

        // Treffer-Protokoll (Hit Log)
        ImGui::Separator();
        std::vector<HitEntry> hitsCopy;
        {
            std::lock_guard<std::mutex> lck(_this->scanMtx);
            hitsCopy = _this->hitLog;
        }
        ImGui::Text("Treffer-Protokoll (%zu):", hitsCopy.size());
        ImGui::BeginChild("##_scn_hitlog", ImVec2(menuWidth, 90.0f * style::uiScale), true);
        for (int i = (int)hitsCopy.size() - 1; i >= 0; i--) {
            char row[64];
            snprintf(row, sizeof(row), "%.4f MHz  (%.1f dB)##_scn_hit_%d", hitsCopy[i].freqHz / 1e6, hitsCopy[i].peakDb, i);
            if (ImGui::Selectable(row)) {
                if (!gui::waterfall.selectedVFO.empty()) {
                    tuner::normalTuning(gui::waterfall.selectedVFO, hitsCopy[i].freqHz);
                }
            }
        }
        if (hitsCopy.empty()) {
            ImGui::TextDisabled("Noch keine Signaltreffer aufgezeichnet");
        }
        ImGui::EndChild();
    }

    void start() {
        if (running) { return; }
        current = startFreq;
        running = true;
        workerThread = std::thread(&ScannerModule::worker, this);
    }

    void stop() {
        if (!running) { return; }
        running = false;
        if (workerThread.joinable()) {
            workerThread.join();
        }
        if (autoMutedActive && !gui::waterfall.selectedVFO.empty()) {
            sigpath::sinkManager.setStreamMuted(gui::waterfall.selectedVFO, false);
            autoMutedActive = false;
        }
    }

    bool isLockedOut(double freqHz) {
        for (double f : lockouts) {
            if (std::fabs(freqHz - f) <= 5000.0) { return true; }
        }
        return false;
    }

    void recordHit(double freqHz, float peakDb) {
        if (!hitLog.empty() && std::fabs(hitLog.back().freqHz - freqHz) < 5000.0) {
            hitLog.back().peakDb = std::max(hitLog.back().peakDb, peakDb);
            return;
        }
        hitLog.push_back({ freqHz, peakDb });
        if (hitLog.size() > 16) {
            hitLog.erase(hitLog.begin());
        }
    }

    void syncAutoMute(bool wantMute) {
        if (gui::waterfall.selectedVFO.empty()) { return; }
        if (wantMute && !autoMutedActive) {
            sigpath::sinkManager.setStreamMuted(gui::waterfall.selectedVFO, true);
            autoMutedActive = true;
        } else if (!wantMute && autoMutedActive) {
            sigpath::sinkManager.setStreamMuted(gui::waterfall.selectedVFO, false);
            autoMutedActive = false;
        }
    }

    void worker() {
        // 10Hz scan loop
        while (running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            {
                std::lock_guard<std::mutex> lck(scanMtx);
                auto now = std::chrono::high_resolution_clock::now();

                // Enforce tuning
                if (gui::waterfall.selectedVFO.empty()) {
                    running = false;
                    return;
                }
                tuner::normalTuning(gui::waterfall.selectedVFO, current);

                // Check if we are waiting for a tune
                if (tuning) {
                    flog::warn("Tuning");
                    if ((std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTuneTime)).count() > tuningTime) {
                        tuning = false;
                    }
                    continue;
                }

                // Get FFT data
                int dataWidth = 0;
                float* data = gui::waterfall.acquireLatestFFT(dataWidth);
                if (!data) { continue; }

                // Get gather waterfall data
                double wfCenter = gui::waterfall.getViewOffset() + gui::waterfall.getCenterFrequency();
                double wfWidth = gui::waterfall.getViewBandwidth();
                double wfStart = wfCenter - (wfWidth / 2.0);
                double wfEnd = wfCenter + (wfWidth / 2.0);

                // Gather VFO data
                double vfoWidth = sigpath::vfoManager.getBandwidth(gui::waterfall.selectedVFO);

                if (receiving) {
                    syncAutoMute(false);
                    float maxLevel = getMaxLevel(data, current, vfoWidth, dataWidth, wfStart, wfWidth);
                    if (maxLevel >= level && !isLockedOut(current)) {
                        lastSignalTime = now;
                    }
                    else if (isLockedOut(current) || (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSignalTime)).count() > lingerTime) {
                        receiving = false;
                    }
                }
                else {
                    if (autoMuteWhileSeeking) { syncAutoMute(true); }
                    double bottomLimit = current;
                    double topLimit = current;
                    
                    // Search for a signal in scan direction
                    if (findSignal(scanUp, bottomLimit, topLimit, wfStart, wfEnd, wfWidth, vfoWidth, data, dataWidth)) {
                        gui::waterfall.releaseLatestFFT();
                        continue;
                    }
                    
                    // Search for signal in the inverse scan direction if direction isn't enforced
                    if (!reverseLock) {
                        if (findSignal(!scanUp, bottomLimit, topLimit, wfStart, wfEnd, wfWidth, vfoWidth, data, dataWidth)) {
                            gui::waterfall.releaseLatestFFT();
                            continue;
                        }
                    }
                    else { reverseLock = false; }
                    

                    // There is no signal on the visible spectrum, tune in scan direction and retry
                    if (scanUp) {
                        current = topLimit + interval;
                        if (current > stopFreq) { current = startFreq; }
                    }
                    else {
                        current = bottomLimit - interval;
                        if (current < startFreq) { current = stopFreq; }
                    }

                    // If the new current frequency is outside the visible bandwidth, wait for retune
                    if (current - (vfoWidth/2.0) < wfStart || current + (vfoWidth/2.0) > wfEnd) {
                        lastTuneTime = now;
                        tuning = true;
                    }
                }

                // Release FFT Data
                gui::waterfall.releaseLatestFFT();
            }
        }
    }

    bool findSignal(bool scanDir, double& bottomLimit, double& topLimit, double wfStart, double wfEnd, double wfWidth, double vfoWidth, float* data, int dataWidth) {
        bool found = false;
        double freq = current;
        for (freq += scanDir ? interval : -interval;
            scanDir ? (freq <= stopFreq) : (freq >= startFreq);
            freq += scanDir ? interval : -interval) {

            // Check if signal is within bounds
            if (freq - (vfoWidth/2.0) < wfStart) { break; }
            if (freq + (vfoWidth/2.0) > wfEnd) { break; }

            if (freq < bottomLimit) { bottomLimit = freq; }
            if (freq > topLimit) { topLimit = freq; }
            
            // Check signal level (skip locked frequencies)
            if (isLockedOut(freq)) { continue; }
            float maxLevel = getMaxLevel(data, freq, vfoWidth * (passbandRatio * 0.01f), dataWidth, wfStart, wfWidth);
            if (maxLevel >= level) {
                found = true;
                receiving = true;
                current = freq;
                recordHit(freq, maxLevel);
                break;
            }
        }
        return found;
    }

    float getMaxLevel(float* data, double freq, double width, int dataWidth, double wfStart, double wfWidth) {
        double low = freq - (width/2.0);
        double high = freq + (width/2.0);
        int lowId = std::clamp<int>((low - wfStart) * (double)dataWidth / wfWidth, 0, dataWidth - 1);
        int highId = std::clamp<int>((high - wfStart) * (double)dataWidth / wfWidth, 0, dataWidth - 1);
        float max = -INFINITY;
        for (int i = lowId; i <= highId; i++) {
            if (data[i] > max) { max = data[i]; }
        }
        return max;
    }

    std::string name;
    bool enabled = true;
    
    bool running = false;
    //std::string selectedVFO = "Radio";
    double startFreq = 88000000.0;
    double stopFreq = 108000000.0;
    double interval = 100000.0;
    double current = 88000000.0;
    double passbandRatio = 10.0;
    int tuningTime = 250;
    int lingerTime = 1000.0;
    float level = -50.0;
    bool receiving = true;
    bool tuning = false;
    bool scanUp = true;
    bool reverseLock = false;
    std::chrono::time_point<std::chrono::high_resolution_clock> lastSignalTime;
    std::chrono::time_point<std::chrono::high_resolution_clock> lastTuneTime;
    std::thread workerThread;
    std::mutex scanMtx;

    struct HitEntry { double freqHz; float peakDb; };
    bool autoMuteWhileSeeking = true;
    bool autoMutedActive = false;
    std::vector<double> lockouts;
    std::vector<HitEntry> hitLog;
};

MOD_EXPORT void _INIT_() {
    // Nothing here
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new ScannerModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (ScannerModule*)instance;
}

MOD_EXPORT void _END_() {
    // Nothing here
}