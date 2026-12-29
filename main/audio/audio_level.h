#pragma once

#include <stddef.h>
#include <stdint.h>

// 播放端（喇叭输出）实时电平，用于屏上的音乐可视化柱。
// 单位 0-100，已做平滑处理。
void UpdateAudioOutputLevel(const int16_t* samples, size_t count);
int GetAudioOutputLevel();

// 麦克风输入端电平（环境声），用于待机时也有反应
void UpdateAudioInputLevel(const int16_t* samples, size_t count);
int GetAudioInputLevel();

// ---- 频谱：32 段（音乐频谱灯用）----
// 音频回调里喂样本，内部做 512 点 FFT，结果归一化到 0..1。
void UpdateAudioSpectrum(const int16_t* samples, size_t count, int sample_rate);

// 取最近的频谱结果，n 最多 32；无数据时填 0。
void GetAudioSpectrum(float* out, int n);

#define AUDIO_SPECTRUM_BANDS 32
