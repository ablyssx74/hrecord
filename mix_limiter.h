// The mix's lookahead peak limiter, as hrecord has it (taken from hrecord.cpp so that the Vitruvian engine uses the same one).
#ifndef HRECORD_MIX_LIMITER_H
#define HRECORD_MIX_LIMITER_H

#include <math.h>
#include <stdint.h>
#include <algorithm>

// A lookahead peak limiter on interleaved stereo float frames, linked across
// the two channels. The audio is delayed by the lookahead; the gain that keeps
// a peak under the ceiling is worked out from the audio that is still to come
// (a sliding minimum of the wanted gain over the lookahead), smoothed over the
// same length so that it is at full reduction when the peak comes out, and
// released slowly afterwards. Nothing in Process() allocates or blocks.
class MixLimiter {
public:
    static const int kMaxLook = 1024;

    void Init(float rate, float lookaheadMs) {
        fRate = rate;
        fLook = (int)(rate * lookaheadMs / 1000.0f);
        if (fLook < 8) fLook = 8;
        if (fLook > kMaxLook) fLook = kMaxLook;
        for (int i = 0; i < kMaxLook; i++) { fDelay[i][0] = 0; fDelay[i][1] = 0; fSmooth[i] = 1.0f; }
        fDelayPos = 0; fSmoothPos = 0; fEnv = 1.0f;
        fHead = fTail = 0; fPos = 0;
    }

    // Limits `frames` frames in place; `minGain` is the lowest gain used.
    void Process(float* x, int frames, float ceilingLinear, float releaseMs, float& minGain) {
        minGain = 1.0f;
        fCeiling = ceilingLinear;
        fRelease = 1.0f - expf(-1.0f / (fRate * (releaseMs < 1.0f ? 1.0f : releaseMs) / 1000.0f));
        double sum = 0;
        for (int i = 0; i < fLook; i++) sum += fSmooth[i];
        for (int n = 0; n < frames; n++) {
            float l = x[2 * n], r = x[2 * n + 1];
            float peak = std::max(fabsf(l), fabsf(r));
            float target = peak > fCeiling ? fCeiling / peak : 1.0f;

            // the sliding minimum of the target over the last fLook frames
            while (fHead != fTail && fDeque[(fTail + kQ - 1) % kQ].value >= target)
                fTail = (fTail + kQ - 1) % kQ;
            fDeque[fTail].value = target;
            fDeque[fTail].pos = fPos;
            fTail = (fTail + 1) % kQ;
            while (fDeque[fHead].pos + (uint64_t)fLook <= fPos)
                fHead = (fHead + 1) % kQ;
            float windowMin = fDeque[fHead].value;
            fPos++;

            // averaged over the same length: the gain is down by the time the peak is out
            sum += windowMin - fSmooth[fSmoothPos];
            fSmooth[fSmoothPos] = windowMin;
            fSmoothPos = (fSmoothPos + 1) % fLook;
            float wanted = (float)(sum / fLook);

            // down at once (the averaging is the attack), back up slowly
            fEnv = wanted < fEnv ? wanted : fEnv + (wanted - fEnv) * fRelease;
            if (fEnv < minGain) minGain = fEnv;

            float outL = fDelay[fDelayPos][0] * fEnv, outR = fDelay[fDelayPos][1] * fEnv;
            fDelay[fDelayPos][0] = l;
            fDelay[fDelayPos][1] = r;
            fDelayPos = (fDelayPos + 1) % fLook;
            x[2 * n] = std::max(-1.0f, std::min(1.0f, outL));
            x[2 * n + 1] = std::max(-1.0f, std::min(1.0f, outR));
        }
    }

private:
    struct Entry { float value; uint64_t pos; };
    static const int kQ = kMaxLook + 2;
    int fLook = 96;
    float fRate = 48000.0f;
    float fCeiling = 0.89f, fRelease = 0.001f, fEnv = 1.0f;
    float fDelay[kMaxLook][2];
    float fSmooth[kMaxLook];
    Entry fDeque[kQ];
    int fDelayPos = 0, fSmoothPos = 0, fHead = 0, fTail = 0;
    uint64_t fPos = 0;
};


#endif
