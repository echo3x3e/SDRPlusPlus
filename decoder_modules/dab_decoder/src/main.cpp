#include <imgui.h>
#include <imgui_internal.h>
#include <config.h>
#include <core.h>
#include <gui/style.h>
#include <gui/gui.h>
#include <gui/tuner.h>
#include <gui/widgets/constellation_diagram.h>
#include <signal_path/signal_path.h>
#include <module.h>
#include <utils/flog.h>
#include <utils/opengl_include_code.h>
#include <dsp/stream.h>
#include <dsp/sink/handler_sink.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <imgui/stb_image.h>

#include <radio-receiver.h>
#include <radio-controller.h>
#include <dab-constants.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "dab_decoder",
    /* Description:     */ "DAB/DAB+ Receiver for SDR++ (welle.io)",
    /* Author:          */ "Ryzerth / welle.io",
    /* Version:         */ 1, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

#define INPUT_SAMPLE_RATE 2048000.0
#define VFO_BANDWIDTH     1560000.0

struct DabPresetChannel {
    const char* label;
    const char* desc;
    double freqHz;
};

static const DabPresetChannel DAB_PRESETS[] = {
    { "6D",  "6D: DAB+ Austria (17)",    187072000.0 },
    { "8B",  "8B: MUX 3-OS (16)",        197648000.0 },
    { "12A", "12A: MUX 2-OS OE3/Life",   223936000.0 },
    { "7D",  "7D: Niederbayern (13)",    194064000.0 },
};

class SDRPPDabInput : public InputInterface {
public:
    SDRPPDabInput(size_t capacity = 1048576) : ring(capacity), cap(capacity) {}

    void setActive(bool on) {
        active.store(on);
        if (!on) {
            flush();
        }
    }

    void flush() {
        std::lock_guard<std::mutex> lk(mtx);
        head = 0;
        tail = 0;
        avail = 0;
        droppedSamples.store(0);
    }

    uint64_t getDroppedSamples() const { return droppedSamples.load(); }

    void pushSamples(const dsp::complex_t* data, int count) {
        if (!active.load() || count <= 0) { return; }
        std::lock_guard<std::mutex> lk(mtx);
        if (count >= (int)cap) {
            droppedSamples.fetch_add((uint64_t)(count - (int)cap + avail));
            data += (count - (int)cap);
            count = (int)cap;
            head = 0;
            tail = 0;
            avail = 0;
        }
        // Drop oldest samples if buffer is nearly full so SDR++ DSP never blocks
        if (avail + (size_t)count > cap) {
            size_t drop = avail + (size_t)count - cap;
            tail = (tail + drop) % cap;
            avail -= drop;
            droppedSamples.fetch_add((uint64_t)drop);
        }
        for (int i = 0; i < count; i++) {
            ring[head] = DSPCOMPLEX(data[i].re, data[i].im);
            head = (head + 1) % cap;
        }
        avail += (size_t)count;
    }

    void setFrequency(int frequency) override { freqHz = frequency; }
    int getFrequency(void) const override { return freqHz; }
    bool is_ok(void) override { return active.load(); }
    bool isConnected(void) const override { return active.load(); }
    bool restart(void) override { active.store(true); return true; }
    void stop(void) override { active.store(false); }
    void reset(void) override { flush(); }

    int32_t getSamples(DSPCOMPLEX* buffer, int32_t size) override {
        std::lock_guard<std::mutex> lk(mtx);
        int32_t toRead = std::min<int32_t>(size, (int32_t)avail);
        for (int32_t i = 0; i < toRead; i++) {
            buffer[i] = ring[tail];
            tail = (tail + 1) % cap;
        }
        avail -= (size_t)toRead;
        return toRead;
    }

    std::vector<DSPCOMPLEX> getSpectrumSamples(int size) override {
        return std::vector<DSPCOMPLEX>(std::max(0, size), DSPCOMPLEX(0.0f, 0.0f));
    }

    int32_t getSamplesToRead(void) override {
        size_t n = 0;
        {
            std::lock_guard<std::mutex> lk(mtx);
            n = avail;
        }
        if (n == 0 && active.load()) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        return (int32_t)n;
    }

    float setGain(int gain) override { (void)gain; return 0.0f; }
    float getGain(void) const override { return 0.0f; }
    int getGainCount(void) override { return 0; }
    void setAgc(bool agc) override { (void)agc; }
    std::string getDescription(void) override { return "SDR++ VFO Stream"; }

private:
    std::vector<DSPCOMPLEX> ring;
    size_t cap = 0;
    size_t head = 0;
    size_t tail = 0;
    size_t avail = 0;
    int freqHz = 0;
    std::atomic<bool> active{ false };
    std::atomic<uint64_t> droppedSamples{ 0 };
    std::mutex mtx;
};

// Decouples bursty welle.io superframe output from SDR++'s 16ms RtAudio/ALSA sink callback
class AudioJitterBuffer {
public:
    AudioJitterBuffer(size_t capacity = 96000) : ring(capacity), cap(capacity) {}

    void clear() {
        std::lock_guard<std::mutex> lk(mtx);
        head = 0;
        tail = 0;
        avail = 0;
        phase = 0.0;
        buffering = true;
        fadeInPos = 0;
        fillMsCached.store(0);
    }

    void resetStats() {
        underruns.store(0);
        overflows.store(0);
    }

    void pushInt16(const int16_t* interleaved, int pairs, int inSampleRate) {
        if (!interleaved || pairs <= 0) { return; }
        std::lock_guard<std::mutex> lk(mtx);
        if (inSampleRate > 0) {
            inSR = inSampleRate;
        }
        if (pairs >= (int)cap) {
            interleaved += 2 * (pairs - (int)cap);
            pairs = (int)cap;
            head = 0;
            tail = 0;
            avail = 0;
            phase = 0.0;
            overflows.fetch_add(1);
        }
        for (int i = 0; i < pairs; i++) {
            ring[head].l = (float)interleaved[2 * i] / 32768.0f;
            ring[head].r = (float)interleaved[2 * i + 1] / 32768.0f;
            head = (head + 1) % cap;
        }
        avail += (size_t)pairs;

        // Trim oldest samples back to target fill if decoder bursts above 850 ms
        size_t highWater = std::max<size_t>(16384, (size_t)(inSR * 0.85));
        size_t targetFill = std::max<size_t>(2048, (size_t)(inSR * 0.25));
        if (avail > highWater && avail > cap / 2) {
            size_t drop = avail - targetFill;
            tail = (tail + drop) % cap;
            avail -= drop;
            overflows.fetch_add(1);
        }
        if (inSR > 0) {
            fillMsCached.store((int)((avail * 1000ULL) / (size_t)inSR));
        }
    }

    void pullResampled(dsp::stereo_t* out, int outCount, double outSampleRate) {
        if (!out || outCount <= 0) { return; }
        if (outSampleRate <= 1000.0) { outSampleRate = 48000.0; }

        std::lock_guard<std::mutex> lk(mtx);
        int curInSR = (inSR > 1000) ? inSR : 48000;
        size_t targetFill = std::max<size_t>(2048, (size_t)(curInSR * 0.25));

        if (buffering) {
            if (avail >= targetFill) {
                buffering = false;
                fadeInPos = 0;
                phase = 0.0;
            } else {
                std::memset(out, 0, (size_t)outCount * sizeof(dsp::stereo_t));
                fillMsCached.store((int)((avail * 1000ULL) / (size_t)curInSR));
                return;
            }
        }

        if (avail < 64) {
            buffering = true;
            underruns.fetch_add(1);
            int fadeOut = std::min<int>(outCount, (int)avail);
            for (int i = 0; i < fadeOut; i++) {
                float g = (fadeOut > 0) ? (1.0f - (float)i / (float)fadeOut) : 0.0f;
                out[i].l = ring[tail].l * g;
                out[i].r = ring[tail].r * g;
                tail = (tail + 1) % cap;
            }
            avail -= (size_t)fadeOut;
            for (int i = fadeOut; i < outCount; i++) {
                out[i].l = 0.0f;
                out[i].r = 0.0f;
            }
            phase = 0.0;
            fadeInPos = 0;
            fillMsCached.store((int)((avail * 1000ULL) / (size_t)curInSR));
            return;
        }

        double fillErr = std::clamp(((double)avail - (double)targetFill) / (double)targetFill, -1.0, 1.0);
        double step = ((double)curInSR / outSampleRate) * (1.0 + 0.002 * fillErr);

        for (int i = 0; i < outCount; i++) {
            if (avail < 2) {
                buffering = true;
                underruns.fetch_add(1);
                fadeInPos = 0;
                phase = 0.0;
                for (int j = i; j < outCount; j++) {
                    out[j].l = 0.0f;
                    out[j].r = 0.0f;
                }
                break;
            }
            size_t i0 = tail;
            size_t i1 = (tail + 1) % cap;
            float frac = (float)phase;
            float l = ring[i0].l + (ring[i1].l - ring[i0].l) * frac;
            float r = ring[i0].r + (ring[i1].r - ring[i0].r) * frac;
            if (fadeInPos < 64) {
                float g = (float)fadeInPos / 64.0f;
                l *= g;
                r *= g;
                fadeInPos++;
            }
            out[i].l = l;
            out[i].r = r;

            phase += step;
            size_t adv = (size_t)phase;
            if (adv > 0) {
                size_t drop = std::min(avail, adv);
                tail = (tail + drop) % cap;
                avail -= drop;
                phase -= (double)adv;
            }
        }
        fillMsCached.store((int)((avail * 1000ULL) / (size_t)curInSR));
    }

    int getFillMs() const { return fillMsCached.load(); }
    uint64_t getUnderruns() const { return underruns.load(); }
    uint64_t getOverflows() const { return overflows.load(); }

private:
    std::vector<dsp::stereo_t> ring;
    size_t cap = 0;
    size_t head = 0;
    size_t tail = 0;
    size_t avail = 0;
    int inSR = 48000;
    double phase = 0.0;
    bool buffering = true;
    int fadeInPos = 0;
    std::atomic<int> fillMsCached{ 0 };
    std::atomic<uint64_t> underruns{ 0 };
    std::atomic<uint64_t> overflows{ 0 };
    std::mutex mtx;
};

struct DabServiceItem {
    uint32_t sId = 0;
    std::string label;
    int bitrate = 0;
    int subChId = -1;
    int startAddr = 0;
    int numCU = 0;
    std::string protection;
    std::string pty;
    std::string lang;
    bool isDabPlus = true;
    bool hasAudio = false;
    bool hasMot = false;
    Service rawService{ 0 };
};

struct TiiEntry {
    int mainId = 0;
    int subId = 0;
    float delayKm = 0.0f;
    float error = 0.0f;
    std::chrono::steady_clock::time_point lastSeen;
};

struct DecodedImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
    std::string title;
    std::string category;
    std::string url;
    bool isLogo = false;
    uint32_t sId = 0;
};

class DABDecoderModule : public ModuleManager::Instance,
                         public RadioControllerInterface,
                         public ProgrammeHandlerInterface,
                         public DataServiceHandlerInterface {
public:
    DABDecoderModule(std::string name) : dabInput(1048576) {
        this->name = name;
        cirBins.assign(128, 0.0f);

        config.acquire();
        if (!config.conf.contains(name)) {
            config.conf[name]["autoPlayFirst"] = true;
        }
        autoPlayFirst = config.conf[name].value("autoPlayFirst", true);
        config.release(true);

        // Audio output chain -> SDR++ SinkManager (fed continuously by audioFeederThread)
        srChangeHandler.ctx = this;
        srChangeHandler.handler = sampleRateChangeHandler;
        stream.init(&audioStream, &srChangeHandler, audioOutSR.load());
        sigpath::sinkManager.registerStream(name, &stream);
        stream.start();
        startAudioFeeder();

        // Initialize VFO and IQ sink
        createVfoIfNeeded();
        iqSink.init(vfo->output, iqHandler, this);
        iqSink.start();

        // Watch waterfall tune changes to switch between Standby (outside VHF-III) and active DAB+ sync
        fftRedrawHandler.handler = fftRedraw;
        fftRedrawHandler.ctx = this;
        gui::waterfall.onFFTRedraw.bindHandler(&fftRedrawHandler);

        gui::menu.registerEntry(name, menuHandler, this, this);
        updateTuneState(getCurrentVfoFreqHz(), true);
    }

    ~DABDecoderModule() {
        gui::waterfall.onFFTRedraw.unbindHandler(&fftRedrawHandler);
        gui::menu.removeEntry(name);
        stopReceiver();
        iqSink.stop();
        if (enabled && vfo) {
            sigpath::vfoManager.deleteVFO(vfo);
            vfo = nullptr;
        }
        stopAudioFeeder();
        stream.stop();
        sigpath::sinkManager.unregisterStream(name);
        if (motTexId != 0) {
            glDeleteTextures(1, &motTexId);
            motTexId = 0;
        }
    }

    void postInit() override {
        if (receiverRunning.load()) {
            sigpath::sinkManager.setStreamSink(name, "Audio");
            if (hasAudioStream("Radio")) {
                sigpath::sinkManager.setStreamSink("Radio", "None");
                radioStoppedByUs = true;
            }
        } else {
            sigpath::sinkManager.setStreamSink(name, "None");
        }
    }

    void enable() override {
        if (enabled) { return; }
        createVfoIfNeeded();
        iqSink.setInput(vfo->output);
        iqSink.start();
        audioStream.clearWriteStop();
        stream.start();
        startAudioFeeder();
        enabled = true;
        updateTuneState(getCurrentVfoFreqHz(), true);
    }

    void disable() override {
        if (!enabled) { return; }
        enabled = false;
        stopReceiver();
        iqSink.stop();
        if (vfo) {
            sigpath::vfoManager.deleteVFO(vfo);
            vfo = nullptr;
        }
        stopAudioFeeder();
        stream.stop();
    }

    bool isEnabled() override { return enabled; }

    // ================= RadioControllerInterface =================
    // NOTE: Never call rx->*() inside these callbacks (fib-processor holds its mutex).

    void onSNR(float snr) override {
        snrDb.store(snr);
    }

    void onFrequencyCorrectorChange(int fine, int coarse) override {
        freqFineHz.store(fine);
        freqCoarseHz.store(coarse);
    }

    void onSyncChange(char isSync) override {
        bool was = synced.exchange(isSync != 0);
        if (!was && isSync) {
            flog::info("DAB+ Decoder: OFDM Sync erreicht");
        }
    }

    void onSignalPresence(bool isSignal) override { (void)isSignal; }

    void onServiceDetected(uint32_t sId) override {
        (void)sId;
        servicesDirty.store(true);
    }

    void onNewEnsemble(uint16_t eId) override {
        ensembleId.store(eId);
    }

    void onSetEnsembleLabel(DabLabel& label) override {
        std::string utf = trimCopy(label.utf8_label());
        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(stateMtx);
            if (utf != ensembleLabel) {
                ensembleLabel = utf;
                changed = true;
            }
        }
        if (changed) {
            flog::info("DAB+ Decoder: Ensemble '{}'", utf);
        }
        servicesDirty.store(true);
    }

    void onDateTimeUpdate(const dab_date_time_t& dt) override {
        if (dt.year <= 0) { return; }
        std::tm utcTm{};
        utcTm.tm_year = dt.year - 1900;
        utcTm.tm_mon = std::clamp(dt.month - 1, 0, 11);
        utcTm.tm_mday = std::clamp(dt.day, 1, 31);
        utcTm.tm_hour = std::clamp(dt.hour, 0, 23);
        utcTm.tm_min = std::clamp(dt.minutes, 0, 59);
        utcTm.tm_sec = std::clamp(dt.seconds, 0, 59);

        time_t t = timegm(&utcTm);
        int ltoSec = dt.hourOffset * 3600 + dt.minuteOffset * 60;
        t += ltoSec;

        std::tm locTm{};
        gmtime_r(&t, &locTm);

        char buf[64];
        if (dt.minuteOffset != 0) {
            snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d (UTC%+d:%02d)",
                     locTm.tm_year + 1900, locTm.tm_mon + 1, locTm.tm_mday,
                     locTm.tm_hour, locTm.tm_min, locTm.tm_sec,
                     dt.hourOffset, std::abs(dt.minuteOffset));
        } else {
            snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d (UTC%+d)",
                     locTm.tm_year + 1900, locTm.tm_mon + 1, locTm.tm_mday,
                     locTm.tm_hour, locTm.tm_min, locTm.tm_sec, dt.hourOffset);
        }

        std::lock_guard<std::mutex> lk(stateMtx);
        dabTimeStr = buf;
    }

    void onFIBDecodeSuccess(bool crcCheckOk, const uint8_t* fib) override {
        (void)fib;
        std::lock_guard<std::mutex> lk(fibMtx);
        if (fibFilled == fibWindow.size()) {
            fibOkCount -= fibWindow[fibPos] ? 1 : 0;
        } else {
            fibFilled++;
        }
        fibWindow[fibPos] = crcCheckOk ? 1 : 0;
        fibOkCount += crcCheckOk ? 1 : 0;
        fibPos = (fibPos + 1) % fibWindow.size();
        if (fibFilled > 0) {
            ficQualityPct.store((100 * fibOkCount) / (int)fibFilled);
        }
    }

    void onNewImpulseResponse(std::vector<float>&& data) override {
        if (data.empty()) { return; }
        auto now = std::chrono::steady_clock::now();
        if (now - lastCirUpdate < std::chrono::milliseconds(100)) { return; }
        lastCirUpdate = now;

        const size_t outBins = 128;
        std::vector<float> binned(outBins, 0.0f);
        size_t n = data.size();
        float maxVal = 1e-6f;
        for (size_t i = 0; i < outBins; i++) {
            size_t a = (i * n) / outBins;
            size_t b = std::max(a + 1, ((i + 1) * n) / outBins);
            b = std::min(b, n);
            float peak = 0.0f;
            for (size_t j = a; j < b; j++) {
                peak = std::max(peak, data[j]);
            }
            binned[i] = peak;
            maxVal = std::max(maxVal, peak);
        }
        for (float& v : binned) {
            v /= maxVal;
        }
        std::lock_guard<std::mutex> lk(cirMtx);
        cirBins = std::move(binned);
    }

    void onConstellationPoints(std::vector<DSPCOMPLEX>&& data) override {
        if (data.empty()) { return; }
        auto now = std::chrono::steady_clock::now();
        if (now - lastConstUpdate < std::chrono::milliseconds(100)) { return; }
        lastConstUpdate = now;

        size_t count = std::min<size_t>(1024, data.size());
        float maxAbs = 0.0f;
        for (size_t i = 0; i < count; i++) {
            maxAbs = std::max(maxAbs, std::abs(data[i].real()));
            maxAbs = std::max(maxAbs, std::abs(data[i].imag()));
        }
        float scale = (maxAbs > 1e-4f) ? (0.85f / maxAbs) : 1.0f;

        dsp::complex_t* buf = constDiagram.acquireBuffer();
        for (size_t i = 0; i < count; i++) {
            buf[i].re = data[i].real() * scale;
            buf[i].im = data[i].imag() * scale;
        }
        for (size_t i = count; i < 1024; i++) {
            buf[i].re = 2.0f; // outside [-1.5, 1.5] -> ignored cleanly by ConstellationDiagram::draw
            buf[i].im = 2.0f;
        }
        constDiagram.releaseBuffer();
    }

    void onNewNullSymbol(std::vector<DSPCOMPLEX>&& data) override { (void)data; }

    void onTIIMeasurement(tii_measurement_t&& m) override {
        if (m.comb < 0 || m.pattern < 0) { return; }
        auto now = std::chrono::steady_clock::now();
        int key = (m.comb << 8) | (m.pattern & 0xFF);
        std::lock_guard<std::mutex> lk(stateMtx);
        tiiMap[key] = TiiEntry{ m.comb, m.pattern, m.getDelayKm(), m.error, now };
        for (auto it = tiiMap.begin(); it != tiiMap.end(); ) {
            if (now - it->second.lastSeen > std::chrono::seconds(15)) {
                it = tiiMap.erase(it);
            } else {
                ++it;
            }
        }
    }

    void onMessage(message_level_t level, const std::string& text, const std::string& text2) override {
        (void)level; (void)text; (void)text2;
    }

    void onRestartService(void) override {
        servicesDirty.store(true);
    }

    // ================= ProgrammeHandlerInterface =================
    void onFrameErrors(int n) override {
        if (n > 0) { frameErrors.fetch_add((uint64_t)n); }
    }

    void onNewAudio(std::vector<int16_t>&& audioData, int sampleRate, const std::string& mode) override {
        if (!receiverRunning.load() || !enabled) { return; }
        int pairs = (int)audioData.size() / 2;
        if (pairs <= 0) { return; }

        {
            std::lock_guard<std::mutex> slk(stateMtx);
            audioMode = mode;
        }
        audioFifo.pushInt16(audioData.data(), pairs, (sampleRate > 0) ? sampleRate : 48000);

        uint64_t n = audioFrames.fetch_add(1) + 1;
        if (n == 1) {
            flog::info("DAB+ Decoder: Live-Audio aktiv ({} Hz, {})", sampleRate, mode);
        }
    }

    void onRsErrors(bool uncorrectedErrors, int numCorrectedErrors) override {
        if (uncorrectedErrors) { rsUncorrErrors.fetch_add(1); }
        if (numCorrectedErrors > 0) { rsCorrErrors.fetch_add((uint64_t)numCorrectedErrors); }
    }

    void onAacErrors(int n) override {
        if (n > 0) { aacErrors.fetch_add((uint64_t)n); }
    }

    void onNewDynamicLabel(const std::string& label) override {
        std::string clean = trimCopy(label);
        std::lock_guard<std::mutex> lk(stateMtx);
        dlsText = clean;
        if (!clean.empty() && (dlsHistory.empty() || dlsHistory.front() != clean)) {
            dlsHistory.push_front(clean);
            if (dlsHistory.size() > 6) {
                dlsHistory.pop_back();
            }
        }
    }

    void onMOT(const mot_file_t& mot_file) override {
        DecodedImage img;
        if (!decodeImageBytes(mot_file.data, img)) { return; }
        img.title = trimCopy(mot_file.content_name);
        img.category = trimCopy(mot_file.category_title);
        img.url = trimCopy(mot_file.click_through_url);
        img.isLogo = false;
        img.sId = currentSidAtomic.load();

        uint64_t cnt = motSlideCount.fetch_add(1) + 1;
        {
            std::lock_guard<std::mutex> lk(motMtx);
            pendingImage = std::move(img);
            motDirty = true;
            clearMotTexture = false;
            hasMotForCurrentSid = true;
        }
        flog::info("DAB+ Decoder: MOT Bild #{} ({}x{}, {})",
                   cnt, pendingImageWidth(), pendingImageHeight(),
                   mot_file.content_name.empty() ? "Slide" : mot_file.content_name);
    }

    void onPADLengthError(size_t announced_xpad_len, size_t xpad_len) override {
        (void)announced_xpad_len; (void)xpad_len;
    }

    // ================= DataServiceHandlerInterface =================
    void onServiceLogo(const service_logo_t& logo) override {
        DecodedImage img;
        if (!decodeImageBytes(logo.data, img)) { return; }
        img.title = "SPI Senderlogo";
        img.isLogo = true;
        img.sId = logo.sId;

        std::lock_guard<std::mutex> lk(motMtx);
        auto it = spiLogos.find(logo.sId);
        // Prefer larger logo if one already exists
        if (it == spiLogos.end() || (img.width * img.height >= it->second.width * it->second.height)) {
            spiLogos[logo.sId] = img;
            if (logo.sId == currentSidAtomic.load() && !hasMotForCurrentSid) {
                pendingImage = img;
                motDirty = true;
                clearMotTexture = false;
            }
        }
    }

private:
    static bool decodeImageBytes(const std::vector<uint8_t>& raw, DecodedImage& out) {
        if (raw.empty() || raw.size() > 8 * 1024 * 1024) { return false; }
        int w = 0, h = 0, comp = 0;
        stbi_uc* pixels = stbi_load_from_memory(raw.data(), (int)raw.size(), &w, &h, &comp, 4);
        if (!pixels || w <= 0 || h <= 0 || w > 2048 || h > 2048) {
            if (pixels) { stbi_image_free(pixels); }
            return false;
        }
        size_t byteLen = (size_t)w * (size_t)h * 4;
        out.width = w;
        out.height = h;
        out.rgba.assign(pixels, pixels + byteLen);
        stbi_image_free(pixels);
        return true;
    }

    int pendingImageWidth() {
        std::lock_guard<std::mutex> lk(motMtx);
        return pendingImage.width;
    }

    int pendingImageHeight() {
        std::lock_guard<std::mutex> lk(motMtx);
        return pendingImage.height;
    }

    static std::string trimCopy(const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) { return ""; }
        size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    }

    static std::string toLowerCopy(std::string s) {
        for (char& c : s) {
            c = (char)std::tolower((unsigned char)c);
        }
        return s;
    }

    void createVfoIfNeeded() {
        if (vfo) { return; }
        double bw = gui::waterfall.getBandwidth();
        double off = (bw > 0.0) ? std::clamp<double>(0.0, -bw / 2.0, bw / 2.0) : 0.0;
        vfo = sigpath::vfoManager.createVFO(
            name, ImGui::WaterfallVFO::REF_CENTER, off,
            VFO_BANDWIDTH, INPUT_SAMPLE_RATE, VFO_BANDWIDTH, VFO_BANDWIDTH, true
        );
        vfo->setSnapInterval(16000);
    }

    double getCurrentVfoFreqHz() {
        double cf = gui::waterfall.getCenterFrequency();
        if (vfo && vfo->wtfVFO) {
            return cf + vfo->wtfVFO->generalOffset;
        }
        return cf;
    }

    static bool isDabFrequency(double freqHz) {
        return freqHz >= 170000000.0 && freqHz <= 245000000.0;
    }

    static bool hasAudioStream(const std::string& target) {
        auto names = sigpath::sinkManager.getStreamNames();
        return std::find(names.begin(), names.end(), target) != names.end();
    }

    void startReceiver() {
        std::lock_guard<std::mutex> lk(rxCtrlMtx);
        if (receiverRunning.load()) { return; }
        clearMuxState();
        dabInput.flush();
        dabInput.setActive(true);

        // Silence UKW static cleanly using NullSink ("None") without blocking iqFrontEnd Splitter
        if (!radioStoppedByUs && hasAudioStream("Radio")) {
            sigpath::sinkManager.setStreamSink("Radio", "None");
            radioStoppedByUs = true;
        }
        sigpath::sinkManager.setStreamSink(name, "Audio");

        RadioReceiverOptions rro{};
        rro.decodeTII = true;
        rro.disableCoarseCorrector = false;
        rx = std::make_unique<RadioReceiver>(*this, dabInput, rro, 1);
        receiverRunning.store(true);
        rx->restart(false);
        flog::info("DAB+ Decoder: Receiver gestartet (TII aktiv)");
    }

    void stopReceiver() {
        std::lock_guard<std::mutex> lk(rxCtrlMtx);
        if (!receiverRunning.load() && !rx) { return; }
        receiverRunning.store(false);
        dabInput.setActive(false);
        if (rx) {
            rx->stop();
            rx.reset();
        }
        clearMuxState();
        sigpath::sinkManager.setStreamSink(name, "None");
        if (radioStoppedByUs && hasAudioStream("Radio")) {
            sigpath::sinkManager.setStreamSink("Radio", "Audio");
            radioStoppedByUs = false;
        }
    }

    void restartMuxDecode() {
        std::lock_guard<std::mutex> lk(rxCtrlMtx);
        clearMuxState();
        dabInput.flush();
        if (rx && receiverRunning.load()) {
            rx->restart(false);
        }
    }

    void resetServiceCounters(uint32_t newSid) {
        currentSidAtomic.store(newSid);
        audioFrames.store(0);
        frameErrors.store(0);
        rsCorrErrors.store(0);
        rsUncorrErrors.store(0);
        aacErrors.store(0);
        motSlideCount.store(0);
        audioFifo.clear();
        audioFifo.resetStats();

        std::lock_guard<std::mutex> mlk(motMtx);
        hasMotForCurrentSid = false;
        auto it = (newSid != 0) ? spiLogos.find(newSid) : spiLogos.end();
        if (it != spiLogos.end()) {
            pendingImage = it->second;
            motDirty = true;
            clearMotTexture = false;
        } else {
            motDirty = false;
            clearMotTexture = true;
        }
    }

    void clearMuxState() {
        synced.store(false);
        snrDb.store(0.0f);
        ensembleId.store(0);
        ensembleEcc.store(0);
        ficQualityPct.store(0);
        freqFineHz.store(0);
        freqCoarseHz.store(0);
        dataServiceCount.store(0);
        spiStarted = false;

        {
            std::lock_guard<std::mutex> flk(fibMtx);
            fibWindow.fill(0);
            fibPos = 0;
            fibFilled = 0;
            fibOkCount = 0;
        }
        {
            std::lock_guard<std::mutex> clk(cirMtx);
            std::fill(cirBins.begin(), cirBins.end(), 0.0f);
        }
        {
            std::lock_guard<std::mutex> lk(stateMtx);
            ensembleLabel.clear();
            dabTimeStr.clear();
            dlsText.clear();
            dlsHistory.clear();
            audioMode.clear();
            selectedSid = 0;
            selectedItem = DabServiceItem{};
            services.clear();
            tiiMap.clear();
        }
        {
            std::lock_guard<std::mutex> mlk(motMtx);
            spiLogos.clear();
        }
        resetServiceCounters(0);
    }

    void refreshServicesFromRx() {
        if (!receiverRunning.load()) { return; }
        std::vector<DabServiceItem> updated;
        int nData = 0;
        uint8_t ecc = 0;

        {
            std::lock_guard<std::mutex> rlk(rxCtrlMtx);
            if (!rx || !receiverRunning.load()) { return; }
            ecc = rx->getEnsembleEcc();
            auto svcList = rx->getServiceList();
            for (const auto& s : svcList) {
                DabServiceItem item;
                item.sId = s.serviceId;
                item.label = trimCopy(s.serviceLabel.utf8_label());
                if (item.label.empty()) {
                    char buf[32];
                    snprintf(buf, sizeof(buf), "Service 0x%X", s.serviceId);
                    item.label = buf;
                }
                item.pty = trimCopy(DABConstants::getProgramTypeName(s.programType));
                if (item.pty == "unknown programme type" || item.pty == "None") {
                    item.pty.clear();
                }
                item.lang = trimCopy(DABConstants::getLanguageName(s.language));
                if (item.lang == "Unknown/not applicable" || item.lang == "None") {
                    item.lang.clear();
                }
                item.rawService = s;
                item.hasAudio = rx->serviceHasAudioComponent(s);
                if (!item.hasAudio) {
                    nData++;
                }

                for (const auto& sc : rx->getComponents(s)) {
                    if (sc.hasUserApplication(0x002)) {
                        item.hasMot = true;
                    }
                    if (item.subChId < 0 || sc.transportMode() == TransportMode::Audio) {
                        const auto sub = rx->getSubchannel(sc);
                        if (sub.subChId >= 0) {
                            item.subChId = sub.subChId;
                            item.startAddr = sub.startAddr;
                            item.numCU = sub.numCU();
                            item.bitrate = sub.bitrate();
                            item.protection = sub.protection();
                        }
                        item.isDabPlus = (sc.audioType() == AudioServiceComponentType::DABPlus);
                        if (sc.transportMode() == TransportMode::Audio) {
                            // keep iterating only to catch any MOT userApp on secondary components if needed
                        }
                    }
                }
                updated.push_back(std::move(item));
            }

            if (!spiStarted && !updated.empty()) {
                spiStarted = true;
                rx->startSpiDecoding(*this);
            }
        }

        ensembleEcc.store(ecc);
        dataServiceCount.store(nData);

        std::sort(updated.begin(), updated.end(), [](const DabServiceItem& a, const DabServiceItem& b) {
            return toLowerCopy(a.label) < toLowerCopy(b.label);
        });

        uint32_t autoTuneSid = 0;
        DabServiceItem autoTuneItem;
        DabServiceItem refreshedSelected;
        bool updateSelectedMeta = false;

        {
            std::lock_guard<std::mutex> lk(stateMtx);
            services = updated;
            for (const auto& s : services) {
                if (selectedSid != 0 && s.sId == selectedSid) {
                    refreshedSelected = s;
                    updateSelectedMeta = true;
                }
                if (autoPlayFirst && selectedSid == 0 && autoTuneSid == 0 &&
                    s.hasAudio && !s.rawService.serviceLabel.utf8_label().empty()) {
                    autoTuneSid = s.sId;
                    autoTuneItem = s;
                }
            }
            if (updateSelectedMeta) {
                selectedItem = refreshedSelected;
            }
        }

        if (autoTuneSid != 0) {
            selectService(autoTuneItem);
        }
    }

    void selectService(const DabServiceItem& item) {
        std::lock_guard<std::mutex> rlk(rxCtrlMtx);
        if (!rx || !receiverRunning.load()) { return; }
        {
            std::lock_guard<std::mutex> lk(stateMtx);
            selectedSid = item.sId;
            selectedItem = item;
            dlsText.clear();
            dlsHistory.clear();
        }
        resetServiceCounters(item.sId);
        bool ok = rx->playSingleProgramme(*this, "", item.rawService);
        flog::info("DAB+ Decoder: Sender '{}' ({} kbps, {}) -> {}",
                   item.label, item.bitrate, item.protection, ok ? "OK" : "Fehler");
    }

    void updateTuneState(double curFreq, bool force) {
        if (!enabled) { return; }
        bool wantDab = isDabFrequency(curFreq);
        if (wantDab) {
            if (!receiverRunning.load()) {
                lastFreqHz = curFreq;
                startReceiver();
            } else if (force || (lastFreqHz > 0.0 && std::abs(curFreq - lastFreqHz) > 100000.0)) {
                lastFreqHz = curFreq;
                restartMuxDecode();
            }
        } else {
            lastFreqHz = curFreq;
            if (receiverRunning.load()) {
                stopReceiver();
            }
        }
    }

    static void tuneToChannel(DABDecoderModule* _this, double freqHz) {
        tuner::centerTuning(_this->name, freqHz);
        _this->updateTuneState(freqHz, true);
    }

    void startAudioFeeder() {
        if (feederRunning.exchange(true)) { return; }
        feederThread = std::thread(&DABDecoderModule::audioFeederLoop, this);
    }

    void stopAudioFeeder() {
        feederRunning.store(false);
        audioStream.stopWriter();
        if (feederThread.joinable()) {
            feederThread.join();
        }
    }

    void audioFeederLoop() {
        const int block = 512;
        while (feederRunning.load()) {
            if (!receiverRunning.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                continue;
            }
            audioFifo.pullResampled(audioStream.writeBuf, block, audioOutSR.load());
            if (!audioStream.swap(block)) {
                break;
            }
        }
    }

    static void sampleRateChangeHandler(float sampleRate, void* ctx) {
        DABDecoderModule* _this = (DABDecoderModule*)ctx;
        _this->audioOutSR.store((double)sampleRate);
    }

    static void iqHandler(dsp::complex_t* data, int count, void* ctx) {
        DABDecoderModule* _this = (DABDecoderModule*)ctx;
        if (_this->receiverRunning.load()) {
            _this->dabInput.pushSamples(data, count);
        }
    }

    static void fftRedraw(ImGui::WaterFall::FFTRedrawArgs args, void* ctx) {
        (void)args;
        DABDecoderModule* _this = (DABDecoderModule*)ctx;
        if (!_this->enabled) { return; }
        double curFreq = _this->getCurrentVfoFreqHz();
        _this->updateTuneState(curFreq, false);

        // Periodically refresh service labels & ECC/metadata as FIC completes (outside FIB mutex!)
        if (_this->receiverRunning.load()) {
            if (!_this->radioStoppedByUs && hasAudioStream("Radio")) {
                sigpath::sinkManager.setStreamSink("Radio", "None");
                _this->radioStoppedByUs = true;
            }
            auto now = std::chrono::steady_clock::now();
            if (_this->servicesDirty.exchange(false) || (now - _this->lastServiceRefresh > std::chrono::milliseconds(800))) {
                _this->lastServiceRefresh = now;
                _this->refreshServicesFromRx();
            }
        }
    }

    void syncMotTextureOnGuiThread() {
        std::lock_guard<std::mutex> lk(motMtx);
        if (clearMotTexture) {
            clearMotTexture = false;
            motDirty = false;
            motTexValid = false;
            motMetaTitle.clear();
            motMetaCategory.clear();
            motMetaUrl.clear();
            motMetaIsLogo = false;
            return;
        }
        if (!motDirty || pendingImage.rgba.empty() || pendingImage.width <= 0 || pendingImage.height <= 0) {
            return;
        }
        if (motTexId == 0) {
            glGenTextures(1, &motTexId);
        }
        glBindTexture(GL_TEXTURE_2D, motTexId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                     pendingImage.width, pendingImage.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, pendingImage.rgba.data());

        motTexW = pendingImage.width;
        motTexH = pendingImage.height;
        motMetaTitle = pendingImage.title;
        motMetaCategory = pendingImage.category;
        motMetaUrl = pendingImage.url;
        motMetaIsLogo = pendingImage.isLogo;
        motTexValid = true;
        motDirty = false;
    }

    static void menuHandler(void* ctx) {
        DABDecoderModule* _this = (DABDecoderModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        if (!_this->enabled) { style::beginDisabled(); }

        // Upload any newly decoded MOT/SPI RGBA buffer on the GUI thread
        _this->syncMotTextureOnGuiThread();

        // Quick-tune buttons for local DAB+ multiplexes + return to UKW
        ImGui::TextUnformatted("Kanal-Schnellwahl:");
        float btnW = (menuWidth - ImGui::GetStyle().ItemSpacing.x * 3.0f) / 4.0f;
        for (int i = 0; i < 4; i++) {
            if (i > 0) { ImGui::SameLine(); }
            if (ImGui::Button(CONCAT(_this->DAB_BTN_IDS[i], _this->name), ImVec2(btnW, 0))) {
                tuneToChannel(_this, DAB_PRESETS[i].freqHz);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s (%.3f MHz)", DAB_PRESETS[i].desc, DAB_PRESETS[i].freqHz / 1e6);
            }
        }
        if (ImGui::Button(CONCAT("Zurueck zu UKW 102.3##_dab_ukw_", _this->name), ImVec2(menuWidth, 0))) {
            tuner::centerTuning("Radio", 102300000.0);
        }
        sigpath::sinkManager.showVolumeSlider(_this->name, CONCAT("##_dab_vol_", _this->name), menuWidth);

        if (!_this->inBandCached()) {
            ImGui::TextColored(ImVec4(0.65f, 0.72f, 0.80f, 1.0f),
                               "Standby (UKW/anderes Band aktiv).\nOben Kanal 6D/8B/12A/7D waehlen.");
        } else {
            bool isSync = _this->synced.load();
            float snr = _this->snrDb.load();
            int ficPct = _this->ficQualityPct.load();
            int freqOffHz = _this->freqFineHz.load() + _this->freqCoarseHz.load();
            uint16_t eId = _this->ensembleId.load();
            uint8_t ecc = _this->ensembleEcc.load();
            int nData = _this->dataServiceCount.load();
            uint64_t rsCorr = _this->rsCorrErrors.load();
            uint64_t rsUncorr = _this->rsUncorrErrors.load();
            uint64_t aacErr = _this->aacErrors.load();
            uint64_t motCnt = _this->motSlideCount.load();

            std::string ens, timeStr, dls, modeStr;
            DabServiceItem curSvc;
            uint32_t curSid = 0;
            std::vector<DabServiceItem> listCopy;
            std::vector<TiiEntry> tiiCopy;
            std::vector<std::string> dlsHistCopy;
            {
                std::lock_guard<std::mutex> lk(_this->stateMtx);
                ens = _this->ensembleLabel;
                timeStr = _this->dabTimeStr;
                dls = _this->dlsText;
                modeStr = _this->audioMode;
                curSid = _this->selectedSid;
                curSvc = _this->selectedItem;
                listCopy = _this->services;
                dlsHistCopy.assign(_this->dlsHistory.begin(), _this->dlsHistory.end());
                for (const auto& kv : _this->tiiMap) {
                    tiiCopy.push_back(kv.second);
                }
            }
            std::sort(tiiCopy.begin(), tiiCopy.end(), [](const TiiEntry& a, const TiiEntry& b) {
                return a.error < b.error;
            });

            // 1. Signal & Mux Header
            if (isSync) {
                ImGui::TextColored(ImVec4(0.25f, 0.90f, 0.45f, 1.0f),
                                   "SYNC  SNR: %.1f dB  FIC: %d%%  dF: %+d Hz",
                                   snr, ficPct, freqOffHz);
            } else {
                ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.25f, 1.0f),
                                   "Suche OFDM-Sync... (FIC: %d%%)", ficPct);
            }

            ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + menuWidth);
            if (!ens.empty()) {
                int nAudio = (int)listCopy.size() - nData;
                if (ecc != 0) {
                    ImGui::Text("Mux: %s (0x%04X / ECC 0x%02X | %d+%d)",
                                ens.c_str(), (unsigned)eId, (unsigned)ecc, std::max(0, nAudio), nData);
                } else {
                    ImGui::Text("Mux: %s (0x%04X | %d+%d)",
                                ens.c_str(), (unsigned)eId, std::max(0, nAudio), nData);
                }
            }
            if (!timeStr.empty()) {
                ImGui::TextColored(ImVec4(0.78f, 0.84f, 0.90f, 1.0f), "Zeit: %s", timeStr.c_str());
            }
            if (!tiiCopy.empty()) {
                std::string tiiStr = "TII:";
                int shown = 0;
                for (const auto& t : tiiCopy) {
                    if (shown >= 3) { break; }
                    char tb[48];
                    snprintf(tb, sizeof(tb), " %02d/%02d(%.1fkm)", t.mainId, t.subId, t.delayKm);
                    tiiStr += tb;
                    shown++;
                }
                ImGui::TextUnformatted(tiiStr.c_str());
            }

            // 2. Active Station Details & DLS
            if (curSid != 0) {
                ImGui::Separator();
                ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.45f, 1.0f), "%s", curSvc.label.c_str());
                ImGui::Text("%s | %s",
                            modeStr.empty() ? (curSvc.isDabPlus ? "DAB+" : "DAB") : modeStr.c_str(),
                            curSvc.protection.empty() ? "-" : curSvc.protection.c_str());
                ImGui::Text("SubCh %d (%d CU, SAd %d)%s%s",
                            curSvc.subChId, curSvc.numCU, curSvc.startAddr,
                            curSvc.pty.empty() ? "" : " | ",
                            curSvc.pty.c_str());
                if (!curSvc.lang.empty()) {
                    ImGui::Text("Sprache: %s | RS: %llu/%llu | AAC: %llu | Buf: %dms (UR %llu)",
                                curSvc.lang.c_str(),
                                (unsigned long long)rsCorr,
                                (unsigned long long)rsUncorr,
                                (unsigned long long)aacErr,
                                _this->audioFifo.getFillMs(),
                                (unsigned long long)_this->audioFifo.getUnderruns());
                } else {
                    ImGui::Text("RS: %llu/%llu | AAC: %llu | Buf: %dms (UR %llu)",
                                (unsigned long long)rsCorr,
                                (unsigned long long)rsUncorr,
                                (unsigned long long)aacErr,
                                _this->audioFifo.getFillMs(),
                                (unsigned long long)_this->audioFifo.getUnderruns());
                }
                if (!dls.empty()) {
                    ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "DLS: %s", dls.c_str());
                }
            }
            ImGui::PopTextWrapPos();
            if (curSid != 0) {

                // 3. MOT Slideshow / SPI Station Logo
                if (_this->motTexValid && _this->motTexId != 0 && _this->motTexW > 0 && _this->motTexH > 0) {
                    float maxImgW = std::max(80.0f, std::min(menuWidth - 4.0f, 260.0f));
                    float scale = maxImgW / (float)_this->motTexW;
                    float drawW = maxImgW;
                    float drawH = (float)_this->motTexH * scale;
                    if (drawH > 220.0f) {
                        float s2 = 220.0f / drawH;
                        drawW *= s2;
                        drawH *= s2;
                    }
                    ImGui::Image((ImTextureID)(uintptr_t)_this->motTexId, ImVec2(drawW, drawH));
                    if (_this->motMetaIsLogo) {
                        ImGui::TextDisabled("SPI Logo (%dx%d)", _this->motTexW, _this->motTexH);
                    } else if (!_this->motMetaTitle.empty() || !_this->motMetaCategory.empty()) {
                        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + menuWidth);
                        ImGui::TextDisabled("MOT #%llu: %s%s%s",
                                            (unsigned long long)motCnt,
                                            _this->motMetaCategory.c_str(),
                                            (!_this->motMetaCategory.empty() && !_this->motMetaTitle.empty()) ? " - " : "",
                                            _this->motMetaTitle.c_str());
                        ImGui::PopTextWrapPos();
                    } else {
                        ImGui::TextDisabled("MOT Slideshow #%llu (%dx%d)",
                                            (unsigned long long)motCnt, _this->motTexW, _this->motTexH);
                    }
                } else {
                    ImGui::TextDisabled("MOT Slideshow: Warte auf Bild...");
                }
            }

            // 4. Service List
            ImGui::Separator();
            ImGui::Checkbox(CONCAT("Ersten Sender automatisch spielen##_dab_auto_", _this->name), &_this->autoPlayFirst);

            if (!listCopy.empty()) {
                int audioCnt = 0;
                for (const auto& s : listCopy) {
                    if (s.hasAudio) { audioCnt++; }
                }
                ImGui::Text("Sender im Multiplex (%d):", audioCnt);
                float listH = std::min(210.0f, std::max(72.0f, audioCnt * 22.0f + 8.0f));
                ImGui::BeginChild(CONCAT("##dab_services_", _this->name), ImVec2(menuWidth, listH), true);
                for (const auto& svc : listCopy) {
                    if (!svc.hasAudio) { continue; }
                    bool isSelected = (svc.sId == curSid);
                    char rowBuf[160];
                    snprintf(rowBuf, sizeof(rowBuf), "%s  (%d kbps %s)##dab_%08X",
                             svc.label.c_str(),
                             svc.bitrate,
                             svc.protection.empty() ? (svc.isDabPlus ? "DAB+" : "DAB") : svc.protection.c_str(),
                             svc.sId);
                    if (ImGui::Selectable(rowBuf, isSelected)) {
                        _this->selectService(svc);
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("SId: 0x%04X | SubCh %d (%d CU)\nPTY: %s | Sprache: %s",
                                          svc.sId, svc.subChId, svc.numCU,
                                          svc.pty.empty() ? "-" : svc.pty.c_str(),
                                          svc.lang.empty() ? "-" : svc.lang.c_str());
                    }
                }
                ImGui::EndChild();
            }

            // 5. Collapsible RF / OFDM Diagnostics & DLS History
            if (ImGui::CollapsingHeader(CONCAT("Technik & Diagnose (DQPSK / CIR / DLS)##_dab_tech_", _this->name))) {
                float diagSize = std::clamp(menuWidth - 8.0f, 110.0f, 170.0f);
                ImGui::TextUnformatted("DQPSK-Konstellation:");
                _this->constDiagram.draw(ImVec2(diagSize, diagSize));

                std::vector<float> cirCopy;
                {
                    std::lock_guard<std::mutex> clk(_this->cirMtx);
                    cirCopy = _this->cirBins;
                }
                if (!cirCopy.empty()) {
                    ImGui::TextUnformatted("Kanal-Impulsantwort (CIR):");
                    ImGui::PlotLines(CONCAT("##_dab_cir_", _this->name),
                                     cirCopy.data(), (int)cirCopy.size(), 0,
                                     nullptr, 0.0f, 1.0f, ImVec2(menuWidth, 64.0f));
                }

                if (!dlsHistCopy.empty()) {
                    ImGui::TextUnformatted("DLS-Historie:");
                    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + menuWidth);
                    for (size_t i = 0; i < dlsHistCopy.size(); i++) {
                        ImGui::BulletText("%s", dlsHistCopy[i].c_str());
                    }
                    ImGui::PopTextWrapPos();
                }
            }
        }

        if (!_this->enabled) { style::endDisabled(); }
    }

    bool inBandCached() {
        return isDabFrequency(getCurrentVfoFreqHz());
    }

    const char* DAB_BTN_IDS[4] = { "6D##_dab_6d_", "8B##_dab_8b_", "12A##_dab_12a_", "7D##_dab_7d_" };

    std::string name;
    bool enabled = true;
    bool autoPlayFirst = true;
    bool radioStoppedByUs = false;
    double lastFreqHz = -1.0;

    VFOManager::VFO* vfo = nullptr;
    dsp::sink::Handler<dsp::complex_t> iqSink;

    dsp::stream<dsp::stereo_t> audioStream;
    SinkManager::Stream stream;
    EventHandler<float> srChangeHandler;
    std::atomic<double> audioOutSR{ 48000.0 };
    AudioJitterBuffer audioFifo;
    std::atomic<bool> feederRunning{ false };
    std::thread feederThread;

    EventHandler<ImGui::WaterFall::FFTRedrawArgs> fftRedrawHandler;
    std::chrono::steady_clock::time_point lastServiceRefresh = std::chrono::steady_clock::now();

    SDRPPDabInput dabInput;
    std::unique_ptr<RadioReceiver> rx;
    std::mutex rxCtrlMtx;
    std::atomic<bool> receiverRunning{ false };
    bool spiStarted = false;

    std::atomic<bool> synced{ false };
    std::atomic<bool> servicesDirty{ false };
    std::atomic<float> snrDb{ 0.0f };
    std::atomic<int> ficQualityPct{ 0 };
    std::atomic<int> freqFineHz{ 0 };
    std::atomic<int> freqCoarseHz{ 0 };
    std::atomic<uint16_t> ensembleId{ 0 };
    std::atomic<uint8_t> ensembleEcc{ 0 };
    std::atomic<int> dataServiceCount{ 0 };

    std::atomic<uint32_t> currentSidAtomic{ 0 };
    std::atomic<uint64_t> audioFrames{ 0 };
    std::atomic<uint64_t> frameErrors{ 0 };
    std::atomic<uint64_t> rsCorrErrors{ 0 };
    std::atomic<uint64_t> rsUncorrErrors{ 0 };
    std::atomic<uint64_t> aacErrors{ 0 };
    std::atomic<uint64_t> motSlideCount{ 0 };

    std::mutex fibMtx;
    std::array<uint8_t, 128> fibWindow{};
    size_t fibPos = 0;
    size_t fibFilled = 0;
    int fibOkCount = 0;

    std::mutex stateMtx;
    std::string ensembleLabel;
    std::string dabTimeStr;
    std::string dlsText;
    std::deque<std::string> dlsHistory;
    std::string audioMode;
    uint32_t selectedSid = 0;
    DabServiceItem selectedItem;
    std::vector<DabServiceItem> services;
    std::map<int, TiiEntry> tiiMap;

    // MOT Slideshow & SPI Logos (OpenGL texture strictly modified on GUI thread)
    std::mutex motMtx;
    DecodedImage pendingImage;
    std::map<uint32_t, DecodedImage> spiLogos;
    bool motDirty = false;
    bool clearMotTexture = false;
    bool hasMotForCurrentSid = false;
    GLuint motTexId = 0;
    bool motTexValid = false;
    int motTexW = 0;
    int motTexH = 0;
    std::string motMetaTitle;
    std::string motMetaCategory;
    std::string motMetaUrl;
    bool motMetaIsLogo = false;

    // Diagnostics widgets
    ImGui::ConstellationDiagram constDiagram;
    std::chrono::steady_clock::time_point lastConstUpdate{};
    std::chrono::steady_clock::time_point lastCirUpdate{};
    std::mutex cirMtx;
    std::vector<float> cirBins;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    config.setPath(core::args["root"].s() + "/dab_decoder_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new DABDecoderModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (DABDecoderModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
