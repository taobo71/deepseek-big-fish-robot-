#include "audio_level.h"

#include <atomic>
#include <cmath>

namespace {
std::atomic<int> s_level{0};
std::atomic<int> s_in_level{0};

// ---- 频谱分析（512 点 FFT + 32 段对数分频）----
constexpr int kFftN = 512;
constexpr float kPi = 3.14159265358979f;

float s_re[kFftN];
float s_im[kFftN];
float s_win[kFftN];
float s_acc[kFftN];
int s_acc_n = 0;
bool s_tables_ready = false;
int s_acc_sr = 16000;
std::atomic_flag s_fft_lock = ATOMIC_FLAG_INIT;
std::atomic<float> s_bands[AUDIO_SPECTRUM_BANDS];

void InitTables() {
    if (s_tables_ready) {
        return;
    }
    for (int i = 0; i < kFftN; i++) {
        s_win[i] = 0.5f - 0.5f * cosf(2.0f * kPi * static_cast<float>(i) /
                                      static_cast<float>(kFftN - 1));
    }
    for (int i = 0; i < AUDIO_SPECTRUM_BANDS; i++) {
        s_bands[i].store(0.0f);
    }
    s_tables_ready = true;
}

// 原地 radix-2 FFT
void Fft512() {
    for (int i = 1, j = 0; i < kFftN; i++) {
        int bit = kFftN >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            float tr = s_re[i];
            s_re[i] = s_re[j];
            s_re[j] = tr;
            float ti = s_im[i];
            s_im[i] = s_im[j];
            s_im[j] = ti;
        }
    }
    for (int len = 2; len <= kFftN; len <<= 1) {
        float ang = -2.0f * kPi / static_cast<float>(len);
        float wr = cosf(ang);
        float wi = sinf(ang);
        for (int i = 0; i < kFftN; i += len) {
            float cur_r = 1.0f;
            float cur_i = 0.0f;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k;
                int b = a + len / 2;
                float tr = s_re[b] * cur_r - s_im[b] * cur_i;
                float ti = s_re[b] * cur_i + s_im[b] * cur_r;
                s_re[b] = s_re[a] - tr;
                s_im[b] = s_im[a] - ti;
                s_re[a] += tr;
                s_im[a] += ti;
                float nr = cur_r * wr - cur_i * wi;
                cur_i = cur_r * wi + cur_i * wr;
                cur_r = nr;
            }
        }
    }
}

void AnalyzeFrame(int sample_rate) {
    InitTables();
    for (int i = 0; i < kFftN; i++) {
        s_re[i] = s_acc[i] * s_win[i];
        s_im[i] = 0.0f;
    }
    Fft512();

    float f_low = 70.0f;
    float f_high = static_cast<float>(sample_rate) * 0.45f;
    if (f_high > 8000.0f) {
        f_high = 8000.0f;
    }
    if (f_high <= f_low * 2.0f) {
        f_high = f_low * 2.0f;
    }
    float ratio = f_high / f_low;
    for (int b = 0; b < AUDIO_SPECTRUM_BANDS; b++) {
        float f0 = f_low * powf(ratio, static_cast<float>(b) / AUDIO_SPECTRUM_BANDS);
        float f1 = f_low * powf(ratio, static_cast<float>(b + 1) / AUDIO_SPECTRUM_BANDS);
        int i0 = static_cast<int>(f0 * kFftN / sample_rate);
        int i1 = static_cast<int>(f1 * kFftN / sample_rate);
        if (i1 <= i0) {
            i1 = i0 + 1;
        }
        if (i0 < 1) {
            i0 = 1;
        }
        if (i1 > kFftN / 2) {
            i1 = kFftN / 2;
        }
        float peak = 0.0f;
        for (int i = i0; i < i1; i++) {
            float mag = sqrtf(s_re[i] * s_re[i] + s_im[i] * s_im[i]);
            if (mag > peak) {
                peak = mag;
            }
        }
        // 归一化成幅度，再按 dB 压缩到 0..1
        float amp = peak / (kFftN * 0.25f);
        float db = 20.0f * log10f(amp + 1e-7f);
        float v = (db + 55.0f) / 55.0f;
        if (v < 0.0f) {
            v = 0.0f;
        }
        if (v > 1.0f) {
            v = 1.0f;
        }
        float prev = s_bands[b].load();
        float next = (v > prev) ? (prev + (v - prev) * 0.7f) : (prev * 0.85f + v * 0.15f);
        s_bands[b].store(next);
    }
}
}  // namespace

void UpdateAudioOutputLevel(const int16_t* samples, size_t count) {
    if (samples == nullptr || count == 0) {
        return;
    }
    // 抽样计算 RMS，避免在音频输出任务里做全量运算
    int64_t acc = 0;
    size_t n = 0;
    for (size_t i = 0; i < count; i += 8) {
        int32_t v = samples[i];
        if (v < 0) {
            v = -v;
        }
        acc += static_cast<int64_t>(v) * v;
        n++;
    }
    if (n == 0) {
        return;
    }
    double rms = std::sqrt(static_cast<double>(acc) / static_cast<double>(n)) / 32768.0;
    int lvl = static_cast<int>(rms * 160.0);
    if (lvl > 100) {
        lvl = 100;
    }
    if (lvl < 0) {
        lvl = 0;
    }
    int prev = s_level.load();
    // 上升快、下降慢，观感更像电平表
    int next = (lvl > prev) ? (prev + (lvl - prev) / 2) : (prev + (lvl - prev) / 6);
    s_level.store(next);
}

int GetAudioOutputLevel() {
    return s_level.load();
}

void UpdateAudioInputLevel(const int16_t* samples, size_t count) {
    if (samples == nullptr || count == 0) {
        return;
    }
    int64_t acc = 0;
    size_t n = 0;
    for (size_t i = 0; i < count; i += 8) {
        int32_t v = samples[i];
        if (v < 0) {
            v = -v;
        }
        acc += static_cast<int64_t>(v) * v;
        n++;
    }
    if (n == 0) {
        return;
    }
    double rms = std::sqrt(static_cast<double>(acc) / static_cast<double>(n)) / 32768.0;
    int lvl = static_cast<int>(rms * 300.0);
    if (lvl > 100) {
        lvl = 100;
    }
    if (lvl < 0) {
        lvl = 0;
    }
    int prev = s_in_level.load();
    // 环境声上升快、回落更快，避免噪声把界面长期压在柱状模式
    int next = (lvl > prev) ? (prev + (lvl - prev) / 2) : (prev + (lvl - prev) / 3);
    s_in_level.store(next);
}

int GetAudioInputLevel() {
    return s_in_level.load();
}

void UpdateAudioSpectrum(const int16_t* samples, size_t count, int sample_rate) {
    if (samples == nullptr || count == 0) {
        return;
    }
    if (sample_rate <= 0) {
        sample_rate = 16000;
    }
    if (s_fft_lock.test_and_set()) {
        return;  // 另一个音频线程正在算，丢掉这一帧
    }
    InitTables();
    s_acc_sr = sample_rate;
    for (size_t i = 0; i < count && s_acc_n < kFftN; i++) {
        s_acc[s_acc_n++] = static_cast<float>(samples[i]) / 32768.0f;
    }
    if (s_acc_n >= kFftN) {
        AnalyzeFrame(s_acc_sr);
        s_acc_n = 0;
    }
    s_fft_lock.clear();
}

void GetAudioSpectrum(float* out, int n) {
    if (out == nullptr || n <= 0) {
        return;
    }
    if (n > AUDIO_SPECTRUM_BANDS) {
        n = AUDIO_SPECTRUM_BANDS;
    }
    for (int i = 0; i < n; i++) {
        out[i] = s_bands[i].load();
    }
}
