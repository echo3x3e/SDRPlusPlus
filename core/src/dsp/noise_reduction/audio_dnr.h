#pragma once
#include "../processor.h"
#include <dsp/types.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace dsp::noise_reduction {
    /**
     * @brief Real-time O(1)-per-sample Audio DNR + Auto-Notch + Voice/CW EQ processor.
     */
    class AudioDNR : public Processor<stereo_t, stereo_t> {
        using base_type = Processor<stereo_t, stereo_t>;
    public:
        AudioDNR() {}

        AudioDNR(stream<stereo_t>* in, double sampleRate) {
            init(in, sampleRate);
        }

        void init(stream<stereo_t>* in, double sampleRate) {
            sr = std::max(8000.0, sampleRate);
            rebuildEq();
            resetState();
            base_type::init(in);
        }

        void setSampleRate(double sampleRate) {
            sr = std::max(8000.0, sampleRate);
            rebuildEq();
        }

        void setDnrLevel(int lvl) {
            dnrLevel.store(std::clamp(lvl, 0, 3));
        }

        void setAutoNotch(bool en) {
            autoNotch.store(en);
        }

        void setEqMode(int mode) {
            int clamped = std::clamp(mode, 0, 2);
            if (eqMode.exchange(clamped) != clamped) {
                rebuildEq();
            }
        }

        int getDnrLevel() const { return dnrLevel.load(); }
        bool getAutoNotch() const { return autoNotch.load(); }
        int getEqMode() const { return eqMode.load(); }

        void resetFilter() {
            resetState();
        }

        inline int process(int count, stereo_t* in, stereo_t* out) {
            const int dnr = dnrLevel.load();
            const bool doNotch = autoNotch.load();
            const int eq = eqMode.load();

            if (dnr == 0 && !doNotch && eq == 0) {
                std::memcpy(out, in, (size_t)count * sizeof(stereo_t));
                return count;
            }

            // DNR aggressiveness curves: threshold multiplier, minimum gain floor, HF LPF blend
            static constexpr float kThresh[4] = { 1.0f, 1.55f, 2.20f, 3.00f };
            static constexpr float kFloorG[4] = { 1.0f, 0.28f, 0.14f, 0.06f };
            static constexpr float kLpfAlpha[4] = { 1.0f, 0.52f, 0.36f, 0.24f };

            const float thr = kThresh[dnr];
            const float floorG = kFloorG[dnr];
            const float lpfA = kLpfAlpha[dnr];

            for (int i = 0; i < count; i++) {
                float x = 0.5f * (in[i].l + in[i].r);

                // 1. Adaptive LMS Line Enhancer / Auto-Notch for tonal heterodynes
                if (doNotch) {
                    notchBuf[notchIdx] = x;
                    float pred = 0.0f;
                    float power = 1e-4f;
                    for (int t = 0; t < NOTCH_TAPS; t++) {
                        int dIdx = (notchIdx - NOTCH_DELAY - t) & NOTCH_MASK;
                        float s = notchBuf[dIdx];
                        pred += notchW[t] * s;
                        power += s * s;
                    }
                    float err = x - pred;
                    float mu = 0.012f / power;
                    for (int t = 0; t < NOTCH_TAPS; t++) {
                        int dIdx = (notchIdx - NOTCH_DELAY - t) & NOTCH_MASK;
                        notchW[t] = std::clamp(notchW[t] + mu * err * notchBuf[dIdx], -1.5f, 1.5f);
                    }
                    notchIdx = (notchIdx + 1) & NOTCH_MASK;
                    x = err;
                }

                // 2. Dynamic Voice/CW Biquad EQ
                if (eq != 0) {
                    float y = eqB0 * x + eqB1 * eqX1 + eqB2 * eqX2 - eqA1 * eqY1 - eqA2 * eqY2;
                    eqX2 = eqX1;
                    eqX1 = x;
                    eqY2 = eqY1;
                    eqY1 = y;
                    x = y;
                }

                // 3. Single-Channel Spectral-Envelope Noise Reduction + Hiss LPF
                if (dnr > 0) {
                    float absX = std::fabs(x);
                    sigEnv = sigEnv * 0.96f + absX * 0.04f;
                    if (absX < noiseFloor) {
                        noiseFloor = noiseFloor * 0.985f + absX * 0.015f;
                    } else {
                        noiseFloor = noiseFloor * 0.9996f + absX * 0.0004f;
                    }
                    float nRef = std::max(noiseFloor * thr, 1e-5f);
                    float targetG = std::clamp((sigEnv - 0.55f * nRef) / (sigEnv + 1e-5f), floorG, 1.0f);
                    gainSmooth = (targetG > gainSmooth)
                        ? (gainSmooth * 0.92f + targetG * 0.08f)
                        : (gainSmooth * 0.992f + targetG * 0.008f);
                    lpfState = lpfState + lpfA * (x * gainSmooth - lpfState);
                    x = lpfState;
                }

                float clamped = std::clamp(x, -0.99f, 0.99f);
                out[i].l = clamped;
                out[i].r = clamped;
            }
            return count;
        }

        DEFAULT_PROC_RUN

    private:
        void resetState() {
            std::memset(notchBuf, 0, sizeof(notchBuf));
            std::memset(notchW, 0, sizeof(notchW));
            notchIdx = 0;
            eqX1 = eqX2 = eqY1 = eqY2 = 0.0f;
            sigEnv = 0.01f;
            noiseFloor = 0.005f;
            gainSmooth = 1.0f;
            lpfState = 0.0f;
        }

        void rebuildEq() {
            int mode = eqMode.load();
            if (mode == 0) {
                eqB0 = 1.0f; eqB1 = eqB2 = eqA1 = eqA2 = 0.0f;
                return;
            }
            const double fs = std::max(8000.0, sr);
            const double f0 = (mode == 2) ? 700.0 : 1400.0;
            const double Q  = (mode == 2) ? 4.5   : 0.95;
            const double w0 = 2.0 * 3.14159265358979323846 * std::min(f0, fs * 0.45) / fs;
            const double alpha = std::sin(w0) / (2.0 * Q);
            const double cosw0 = std::cos(w0);

            if (mode == 2) {
                // CW 700 Hz Resonant Bandpass (Peak gain ~ 1.4x)
                double a0 = 1.0 + alpha;
                eqB0 = (float)((alpha * 1.4) / a0);
                eqB1 = 0.0f;
                eqB2 = (float)((-alpha * 1.4) / a0);
                eqA1 = (float)((-2.0 * cosw0) / a0);
                eqA2 = (float)((1.0 - alpha) / a0);
            } else {
                // Voice Presence Peaking (+4.5 dB @ 1.4 kHz)
                double A = 1.30;
                double a0 = 1.0 + alpha / A;
                eqB0 = (float)((1.0 + alpha * A) / a0);
                eqB1 = (float)((-2.0 * cosw0) / a0);
                eqB2 = (float)((1.0 - alpha * A) / a0);
                eqA1 = (float)((-2.0 * cosw0) / a0);
                eqA2 = (float)((1.0 - alpha / A) / a0);
            }
        }

        double sr = 48000.0;
        std::atomic<int> dnrLevel{0};
        std::atomic<bool> autoNotch{false};
        std::atomic<int> eqMode{0};

        static constexpr int NOTCH_SIZE = 64;
        static constexpr int NOTCH_MASK = 63;
        static constexpr int NOTCH_DELAY = 16;
        static constexpr int NOTCH_TAPS = 16;
        float notchBuf[NOTCH_SIZE]{};
        float notchW[NOTCH_TAPS]{};
        int notchIdx = 0;

        float eqB0 = 1.0f, eqB1 = 0.0f, eqB2 = 0.0f, eqA1 = 0.0f, eqA2 = 0.0f;
        float eqX1 = 0.0f, eqX2 = 0.0f, eqY1 = 0.0f, eqY2 = 0.0f;

        float sigEnv = 0.01f;
        float noiseFloor = 0.005f;
        float gainSmooth = 1.0f;
        float lpfState = 0.0f;
    };
}
