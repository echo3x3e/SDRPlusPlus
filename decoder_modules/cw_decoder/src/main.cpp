#include <imgui.h>
#include <config.h>
#include <core.h>
#include <gui/style.h>
#include <gui/gui.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <module.h>
#include <dsp/sink/handler_sink.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

SDRPP_MOD_INFO{
    /* Name:            */ "cw_decoder",
    /* Description:     */ "Live CW / Morse Decoder with Adaptive WPM & Goertzel Tone Filter",
    /* Author:          */ "Antigravity DSP",
    /* Version:         */ 1, 0, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {

static const std::unordered_map<std::string, char>& morseTable() {
    static const std::unordered_map<std::string, char> tbl = {
        {".-", 'A'}, {"-...", 'B'}, {"-.-.", 'C'}, {"-..", 'D'}, {".", 'E'},
        {"..-.", 'F'}, {"--.", 'G'}, {"....", 'H'}, {"..", 'I'}, {".---", 'J'},
        {"-.-", 'K'}, {".-..", 'L'}, {"--", 'M'}, {"-.", 'N'}, {"---", 'O'},
        {".--.", 'P'}, {"--.-", 'Q'}, {".-.", 'R'}, {"...", 'S'}, {"-", 'T'},
        {"..-", 'U'}, {"...-", 'V'}, {".--", 'W'}, {"-..-", 'X'}, {"-.--", 'Y'},
        {"--..", 'Z'},
        {"-----", '0'}, {".----", '1'}, {"..---", '2'}, {"...--", '3'}, {"....-", '4'},
        {".....", '5'}, {"-....", '6'}, {"--...", '7'}, {"---..", '8'}, {"----.", '9'},
        {".-.-.-", '.'}, {"--..--", ','}, {"..--..", '?'}, {"-..-.", '/'}, {"-...-", '='},
        {".-.-.", '+'}, {"-....-", '-'}
    };
    return tbl;
}

class CWDecoderModule : public ModuleManager::Instance {
public:
    CWDecoderModule(std::string name) {
        this->name = name;

        config.acquire();
        if (config.conf.contains(name)) {
            if (config.conf[name].contains("pitchHz")) {
                pitchHz.store(std::clamp<float>(config.conf[name]["pitchHz"], 300.0f, 1200.0f));
            }
            if (config.conf[name].contains("snrThresh")) {
                snrThresh.store(std::clamp<float>(config.conf[name]["snrThresh"], 1.5f, 10.0f));
            }
        }
        config.release(false);

        handlerSink.init(NULL, dspHandlerStatic, this);
        gui::menu.registerEntry(name, menuHandler, this, this);
    }

    ~CWDecoderModule() {
        gui::menu.removeEntry(name);
        disable();
    }

    void postInit() override {}

    void enable() override {
        if (enabled) { return; }
        double bw = gui::waterfall.getBandwidth();
        vfo = sigpath::vfoManager.createVFO(
            name, ImGui::WaterfallVFO::REF_CENTER,
            std::clamp<double>(0.0, -bw / 2.0, bw / 2.0),
            1200.0, 8000.0, 1200.0, 1200.0, true
        );
        vfo->setSnapInterval(10);
        resetDecoderState();
        handlerSink.setInput(vfo->output);
        handlerSink.start();
        enabled = true;
    }

    void disable() override {
        if (!enabled) { return; }
        enabled = false;
        handlerSink.stop();
        if (vfo) {
            sigpath::vfoManager.deleteVFO(vfo);
            vfo = nullptr;
        }
    }

    bool isEnabled() override { return enabled; }

private:
    static void dspHandlerStatic(dsp::complex_t* data, int count, void* ctx) {
        ((CWDecoderModule*)ctx)->processIQ(data, count);
    }

    void resetDecoderState() {
        std::lock_guard<std::mutex> lk(stateMtx);
        goertzelIdx = 0;
        s1 = s2 = 0.0f;
        noiseFloor = 0.01f;
        peakSig = 0.1f;
        keyDown = false;
        markFrames = 0;
        spaceFrames = 0;
        dotFrames = 6.0f; // 20 WPM baseline at 10ms frames
        curSymbol.clear();
    }

    void appendCharLocked(char c) {
        decodedText.push_back(c);
        if (decodedText.size() > 420) {
            decodedText.erase(0, decodedText.size() - 420);
        }
    }

    void flushSymbolLocked() {
        if (curSymbol.empty()) { return; }
        const auto& tbl = morseTable();
        auto it = tbl.find(curSymbol);
        appendCharLocked((it != tbl.end()) ? it->second : '*');
        curSymbol.clear();
    }

    void processIQ(dsp::complex_t* data, int count) {
        const double sr = 8000.0;
        const int blockN = 80; // 10 ms frame
        const double w = 2.0 * 3.14159265358979323846 * (double)pitchHz.load() / sr;
        const float coeff = (float)(2.0 * std::cos(w));
        const float thrMul = snrThresh.load();

        for (int i = 0; i < count; i++) {
            float sample = data[i].re;
            float s0 = sample + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
            goertzelIdx++;

            if (goertzelIdx >= blockN) {
                float mag = std::sqrt(std::max(0.0f, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / (float)blockN;
                goertzelIdx = 0;
                s1 = s2 = 0.0f;

                if (mag < noiseFloor) {
                    noiseFloor = noiseFloor * 0.96f + mag * 0.04f;
                } else {
                    noiseFloor = noiseFloor * 0.996f + mag * 0.004f;
                }
                peakSig = std::max(peakSig * 0.985f, mag);

                float relSnr = mag / std::max(noiseFloor, 1e-6f);
                bool nextKey = keyDown ? (relSnr > thrMul * 0.65f) : (relSnr > thrMul);
                keyActive.store(nextKey);
                lastLevel.store(relSnr);

                std::lock_guard<std::mutex> lk(stateMtx);
                if (nextKey) {
                    if (!keyDown && spaceFrames > 0) {
                        if (spaceFrames > (int)(dotFrames * 2.2f)) {
                            flushSymbolLocked();
                        }
                        if (spaceFrames > (int)(dotFrames * 5.6f)) {
                            if (decodedText.empty() || decodedText.back() != ' ') {
                                appendCharLocked(' ');
                            }
                        }
                    }
                    spaceFrames = 0;
                    markFrames++;
                } else {
                    if (keyDown && markFrames >= 2) {
                        float mf = (float)markFrames;
                        if (mf < dotFrames * 2.0f) {
                            curSymbol.push_back('.');
                            dotFrames = std::clamp(dotFrames * 0.85f + mf * 0.15f, 2.5f, 16.0f);
                        } else {
                            curSymbol.push_back('-');
                            dotFrames = std::clamp(dotFrames * 0.85f + (mf / 3.0f) * 0.15f, 2.5f, 16.0f);
                        }
                        estWpm.store(std::clamp(120.0f / std::max(dotFrames, 2.0f), 6.0f, 45.0f));
                    }
                    markFrames = 0;
                    spaceFrames++;
                    if (spaceFrames == (int)(dotFrames * 2.6f)) {
                        flushSymbolLocked();
                    } else if (spaceFrames == (int)(dotFrames * 6.5f)) {
                        if (!decodedText.empty() && decodedText.back() != ' ') {
                            appendCharLocked(' ');
                        }
                    }
                }
                keyDown = nextKey;
            }
        }
    }

    static void menuHandler(void* ctx) {
        CWDecoderModule* _this = (CWDecoderModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        if (!_this->enabled) { style::beginDisabled(); }

        // Status & Live CW Tone LED + WPM
        bool tone = _this->keyActive.load();
        ImGui::TextColored(tone ? ImVec4(0.22f, 0.92f, 0.52f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled),
                           tone ? "[TON]" : "[---]");
        ImGui::SameLine();
        ImGui::Text("Tempo: %.0f WPM | Signal/Rausch: %.1fx", _this->estWpm.load(), _this->lastLevel.load());

        // Live Decoded Text Console
        std::string txtCopy;
        {
            std::lock_guard<std::mutex> lk(_this->stateMtx);
            txtCopy = _this->decodedText + _this->curSymbol;
        }
        ImGui::BeginChild("##_cw_out", ImVec2(menuWidth, 72.0f * style::uiScale), true);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(txtCopy.empty() ? "Warte auf Morsezeichen (CW)..." : txtCopy.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) {
            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::EndChild();

        float p = _this->pitchHz.load();
        ImGui::LeftLabel("Tonhoehe (Hz)");
        ImGui::FillWidth();
        if (ImGui::SliderFloat("##_cw_pitch", &p, 400.0f, 1000.0f, "%.0f Hz")) {
            _this->pitchHz.store(p);
            config.acquire();
            config.conf[_this->name]["pitchHz"] = p;
            config.release(true);
        }

        float th = _this->snrThresh.load();
        ImGui::LeftLabel("Empfindlichkeit");
        ImGui::FillWidth();
        if (ImGui::SliderFloat("##_cw_thr", &th, 1.8f, 8.0f, "%.1fx")) {
            _this->snrThresh.store(th);
            config.acquire();
            config.conf[_this->name]["snrThresh"] = th;
            config.release(true);
        }

        // 1-Click CW Presets + Clear
        float gap = ImGui::GetStyle().ItemSpacing.x;
        float btnW = std::floor((menuWidth - gap * 3.0f) / 4.0f);
        struct CwPre { const char* lbl; double freq; };
        static const CwPre kCwPre[] = {
            { "80m CW", 3530000.0 }, { "40m CW", 7030000.0 },
            { "20m CW", 14030000.0 }, { "DCF77", 77500.0 }
        };
        for (int i = 0; i < 4; i++) {
            if (i > 0) { ImGui::SameLine(); }
            if (ImGui::Button((std::string(kCwPre[i].lbl) + "##_cw_pre_" + std::to_string(i)).c_str(), ImVec2(btnW, 0))) {
                if (_this->vfo) {
                    tuner::centerTuning(_this->name, kCwPre[i].freq);
                } else {
                    tuner::iqTuning(kCwPre[i].freq);
                }
            }
        }
        if (ImGui::Button("Text leeren##_cw_clr", ImVec2(menuWidth, 0))) {
            std::lock_guard<std::mutex> lk(_this->stateMtx);
            _this->decodedText.clear();
            _this->curSymbol.clear();
        }

        if (!_this->enabled) { style::endDisabled(); }
    }

    std::string name;
    bool enabled = false;
    VFOManager::VFO* vfo = nullptr;
    dsp::sink::Handler<dsp::complex_t> handlerSink;

    std::atomic<float> pitchHz{700.0f};
    std::atomic<float> snrThresh{3.2f};
    std::atomic<bool> keyActive{false};
    std::atomic<float> estWpm{20.0f};
    std::atomic<float> lastLevel{0.0f};

    std::mutex stateMtx;
    int goertzelIdx = 0;
    float s1 = 0.0f, s2 = 0.0f;
    float noiseFloor = 0.01f;
    float peakSig = 0.1f;
    bool keyDown = false;
    int markFrames = 0;
    int spaceFrames = 0;
    float dotFrames = 6.0f;
    std::string curSymbol;
    std::string decodedText;
};

} // namespace

MOD_EXPORT void _INIT_() {
    json def = json::object();
    config.setPath(core::args["root"].s() + "/cw_decoder_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new CWDecoderModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (CWDecoderModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
