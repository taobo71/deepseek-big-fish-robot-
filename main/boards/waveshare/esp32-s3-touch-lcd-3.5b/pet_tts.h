#pragma once

#include <stddef.h>

// 触摸台词朗读：豆包语音合成大模型 2.0（HTTP 一次性接口，返回 ogg_opus）
// 合成好的整段 ogg 交给 AudioService::PlaySound() 解码播放。
struct PetTtsCfg {
    char apikey[64];    // 新版控制台的 API Key
    char speaker[80];   // 音色，如 zh_female_sajiaoxuemei_uranus_bigtts
    int speed;          // 语速 -50..100（0 为正常）
    int pitch;          // 音调 -12..12（0 为正常）
};

void PetTtsInit();
void PetTtsGet(PetTtsCfg* out);
bool PetTtsSet(const PetTtsCfg& in);
bool PetTtsConfigured();
// 异步说话：会打断上一句
void PetTtsSpeak(const char* text);
// 对话朗读开关：打开后小智云端的回复文字也用这里的音色读（固件丢弃云端音频，
// 注意：打开后它会"读"歌词而不是放歌，所以默认关闭）
bool PetTtsChatVoiceActive();
void PetTtsSetChatVoice(bool on);
void PetTtsChatStop();   // 对话结束/打断时清空排队、掐断当前朗读
// 默认文案，用于试听
void PetTtsTest();
