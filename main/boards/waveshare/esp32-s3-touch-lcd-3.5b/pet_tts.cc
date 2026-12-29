#include "pet_tts.h"

#include <deque>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "application.h"
#include "board.h"
#include <cJSON.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char* kTts = "PetTts";
static const char* kNs = "pettts";

// 豆包语音合成大模型 2.0（HTTP 一次性接口）
static const char* kUrl = "https://openspeech.bytedance.com/api/v3/tts/unidirectional";
// 默认 TTS 配置：API Key 请在火山引擎控制台申请后，通过设备 NVS 或网页设置页填入，
// 源码中不内置任何账号密钥；留空时云端 TTS 不出声，其余功能不受影响。
static const char* kDefaultApiKey = "";
static const char* kDefaultSpeaker = "zh_female_sajiaoxuemei_uranus_bigtts";

static PetTtsCfg s_cfg;
static bool s_loaded = false;
static std::mutex s_lock;
static std::string s_pending;   // 只保留最新一条待朗读文本
static SemaphoreHandle_t s_wake = nullptr;
// 打断机制：每次触摸 +1，正在合成的旧句子发现代号变了就丢弃，正在播放的旧句子直接清空队列
static std::atomic<int> s_gen{0};
static std::atomic<bool> s_playing{false};
// 对话语音本地化总开关：打开会把云端音频全部丢弃，放歌会变成"读歌词"，
// 所以这一版先硬关掉。等以后接自建后端再打开。
static constexpr bool kChatVoiceEnabled = false;
static bool s_chat_voice = false;    // 对话也用本地音色（默认关：保住云端歌声）
static std::deque<std::string> s_chat_queue;  // 对话句子按顺序读，不互相打断

static void SetDefaults(PetTtsCfg* c) {
    memset(c, 0, sizeof(*c));
    snprintf(c->apikey, sizeof(c->apikey), "%s", kDefaultApiKey);
    snprintf(c->speaker, sizeof(c->speaker), "%s", kDefaultSpeaker);
    c->speed = 0;
    c->pitch = 0;
}

static void LoadFromNvs() {
    SetDefaults(&s_cfg);
    nvs_handle_t h = 0;
    if (nvs_open(kNs, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    auto get_str = [&](const char* key, char* dst, size_t n) {
        char tmp[160] = {0};
        size_t len = sizeof(tmp);
        if (nvs_get_str(h, key, tmp, &len) == ESP_OK && len > 1) {
            snprintf(dst, n, "%.*s", static_cast<int>(n - 1), tmp);
        }
    };
    get_str("apikey", s_cfg.apikey, sizeof(s_cfg.apikey));
    get_str("speaker", s_cfg.speaker, sizeof(s_cfg.speaker));
    int32_t v = 0;
    if (nvs_get_i32(h, "speed", &v) == ESP_OK && v >= -50 && v <= 100) {
        s_cfg.speed = v;
    }
    if (nvs_get_i32(h, "pitch", &v) == ESP_OK && v >= -12 && v <= 12) {
        s_cfg.pitch = v;
    }
    int32_t chat = 0;
    if (nvs_get_i32(h, "chatvoice2", &chat) == ESP_OK) {
        s_chat_voice = (chat != 0);
    }
    nvs_close(h);
    ESP_LOGI(kTts, "loaded key=%s speaker=%s speed=%d pitch=%d chat=%d",
             s_cfg.apikey[0] ? "set" : "empty", s_cfg.speaker, s_cfg.speed, s_cfg.pitch,
             s_chat_voice ? 1 : 0);
}

void PetTtsInit() {
    std::lock_guard<std::mutex> lk(s_lock);
    if (s_loaded) {
        return;
    }
    LoadFromNvs();
    s_loaded = true;
    s_wake = xSemaphoreCreateBinary();
}

void PetTtsGet(PetTtsCfg* out) {
    if (out == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lk(s_lock);
    if (!s_loaded) {
        LoadFromNvs();
        s_loaded = true;
    }
    *out = s_cfg;
}

bool PetTtsSet(const PetTtsCfg& in) {
    nvs_handle_t h = 0;
    if (nvs_open(kNs, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_set_str(h, "apikey", in.apikey);
    nvs_set_str(h, "speaker", in.speaker);
    nvs_set_i32(h, "speed", in.speed);
    nvs_set_i32(h, "pitch", in.pitch);
    nvs_commit(h);
    nvs_close(h);
    {
        std::lock_guard<std::mutex> lk(s_lock);
        s_cfg = in;
        s_loaded = true;
    }
    ESP_LOGI(kTts, "saved speaker=%s speed=%d pitch=%d", in.speaker, in.speed, in.pitch);
    return true;
}

bool PetTtsConfigured() {
    std::lock_guard<std::mutex> lk(s_lock);
    if (!s_loaded) {
        LoadFromNvs();
        s_loaded = true;
    }
    return s_cfg.apikey[0] != 0 && s_cfg.speaker[0] != 0;
}

bool PetTtsChatVoiceActive() {
    if (!kChatVoiceEnabled) {
        return false;   // 本版停用：保证云端歌声和正常对话
    }
    std::lock_guard<std::mutex> lk(s_lock);
    if (!s_loaded) {
        LoadFromNvs();
        s_loaded = true;
    }
    return s_chat_voice;
}

void PetTtsSetChatVoice(bool on) {
    nvs_handle_t h = 0;
    if (nvs_open(kNs, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "chatvoice2", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
    std::lock_guard<std::mutex> lk(s_lock);
    s_chat_voice = on;
    s_loaded = true;
    ESP_LOGI(kTts, "chat voice %s", on ? "on" : "off");
}

// 对话结束/被打断：丢掉还没读的排队句子，并立刻停住正在播的那句
void PetTtsChatStop() {
    if (!PetTtsChatVoiceActive()) {
        return;
    }
    s_gen.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(s_lock);
        s_chat_queue.clear();
        s_pending.clear();
    }
    if (s_playing.load()) {
        Application::GetInstance().GetAudioService().ResetDecoder();
    }
    ESP_LOGI(kTts, "chat queue flushed");
}

// ---------- 流式响应解析 ----------
// 返回体是文本流，每行一个 JSON：
//   {"code":0,"data":"<base64 音频片段>"}   ...   {"code":20000000,"message":"OK"}
static void ParseLine(const std::string& line, std::string* ogg, int* chunks, std::string* err) {
    if (line.empty()) {
        return;
    }
    size_t code_pos = line.find("\"code\":");
    if (code_pos != std::string::npos) {
        int code = atoi(line.c_str() + code_pos + 7);
        if (code != 0 && code != 20000000 && err->empty()) {
            *err = line.substr(0, 160);
        }
    }
    size_t p = line.find("\"data\":\"");
    if (p == std::string::npos) {
        return;
    }
    p += 8;
    size_t e = line.find('"', p);
    if (e == std::string::npos || e <= p) {
        return;
    }
    size_t b64_len = e - p;
    std::vector<unsigned char> out(b64_len * 3 / 4 + 16);
    size_t got = 0;
    int rc = mbedtls_base64_decode(out.data(), out.size(), &got,
                                   reinterpret_cast<const unsigned char*>(line.data() + p), b64_len);
    if (rc == 0 && got > 0) {
        ogg->append(reinterpret_cast<const char*>(out.data()), got);
        (*chunks)++;
    }
}

static bool Synthesize(const std::string& text, std::string* ogg_out) {
    PetTtsCfg cfg;
    PetTtsGet(&cfg);
    if (cfg.apikey[0] == 0 || cfg.speaker[0] == 0) {
        return false;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON* user = cJSON_AddObjectToObject(root, "user");
    cJSON_AddStringToObject(user, "uid", "xiaozhi-pet");
    cJSON* rp = cJSON_AddObjectToObject(root, "req_params");
    cJSON_AddStringToObject(rp, "text", text.c_str());
    cJSON_AddStringToObject(rp, "speaker", cfg.speaker);
    cJSON* ap = cJSON_AddObjectToObject(rp, "audio_params");
    cJSON_AddStringToObject(ap, "format", "ogg_opus");
    cJSON_AddNumberToObject(ap, "sample_rate", 48000);   // ogg_opus 只支持 48k
    cJSON_AddNumberToObject(ap, "speech_rate", cfg.speed);
    cJSON_AddNumberToObject(ap, "loudness_rate", 0);
    cJSON_AddNumberToObject(ap, "pitch", cfg.pitch);
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr) {
        return false;
    }
    std::string payload(body);
    cJSON_free(body);

    auto network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGW(kTts, "no network");
        return false;
    }
    auto http = network->CreateHttp(0);
    http->SetTimeout(20000);
    http->SetHeader("X-Api-Key", cfg.apikey);
    http->SetHeader("X-Api-Resource-Id", std::string("seed-tts-2.0"));
    http->SetHeader("Content-Type", std::string("application/json"));
    char reqid[48];
    snprintf(reqid, sizeof(reqid), "pet-%lld", static_cast<long long>(esp_timer_get_time() / 1000));
    http->SetHeader("X-Api-Request-Id", std::string(reqid));
    http->SetContent(std::move(payload));

    if (auto opened = http->Open("POST", kUrl); !opened) {
        ESP_LOGE(kTts, "tts open failed: %s", opened.error().ToString().c_str());
        return false;
    }
    auto code = http->GetStatusCode();
    if (!code || *code != 200) {
        ESP_LOGE(kTts, "tts http %d", code ? *code : -1);
        return false;
    }

    ogg_out->clear();
    ogg_out->reserve(64 * 1024);
    std::string line;
    std::string err;
    int chunks = 0;
    char buf[1024];
    while (true) {
        auto n = http->Read(buf, sizeof(buf));
        if (!n || *n <= 0) {
            break;
        }
        int got = *n;
        for (int i = 0; i < got; ++i) {
            char ch = buf[i];
            if (ch == '\n') {
                ParseLine(line, ogg_out, &chunks, &err);
                line.clear();
            } else if (ch != '\r') {
                line.push_back(ch);
            }
        }
    }
    if (!line.empty()) {
        ParseLine(line, ogg_out, &chunks, &err);
    }

    if (!err.empty()) {
        ESP_LOGE(kTts, "tts error: %s", err.c_str());
    }
    ESP_LOGI(kTts, "tts done text=%.16s chunks=%d bytes=%d", text.c_str(), chunks,
             static_cast<int>(ogg_out->size()));
    return ogg_out->size() > 512;
}

// 逐包投递，投递前检查代号：被新的触摸打断时立刻停止，不再排队
static void PlayOgg(int gen, const std::string& ogg) {
    auto& audio = Application::GetInstance().GetAudioService();
    audio.ResetDecoder();
    OggDemuxer demuxer;
    demuxer.OnPacket([&audio, gen](const uint8_t* data, int sample_rate, int frame_duration_ms,
                                   size_t size) {
        if (s_gen.load() != gen) {
            return;
        }
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = sample_rate;
        packet->frame_duration = frame_duration_ms;
        packet->payload.resize(size);
        memcpy(packet->payload.data(), data, size);
        audio.PushPacketToDecodeQueue(std::move(packet), true);
    });
    demuxer.Reset();
    demuxer.Process(reinterpret_cast<const uint8_t*>(ogg.data()), ogg.size());
}

static void TtsTask(void*) {
    for (;;) {
        xSemaphoreTake(s_wake, portMAX_DELAY);
        std::string text;
        bool force = false;
        {
            std::lock_guard<std::mutex> lk(s_lock);
            if (!s_pending.empty()) {
                text.swap(s_pending);        // 触摸台词优先，直接打断
                force = s_chat_voice;        // 对话接管时不存在"云端正在说话"的冲突
            } else if (!s_chat_queue.empty()) {
                text = s_chat_queue.front(); // 对话句子排队，逐句读
                s_chat_queue.pop_front();
                force = true;
            }
        }
        if (text.empty()) {
            continue;
        }
        int my_gen = s_gen.load();
        // 只在服务端正在播报时让路（未开对话接管时）
        auto state = Application::GetInstance().GetDeviceState();
        if (!force && state == kDeviceStateSpeaking) {
            ESP_LOGI(kTts, "skip (device busy state=%d)", static_cast<int>(state));
            continue;
        }
        std::string ogg;
        if (!Synthesize(text, &ogg)) {
            continue;
        }
        if (s_gen.load() != my_gen) {
            ESP_LOGI(kTts, "drop stale sentence (newer touch arrived)");
            continue;
        }
        s_playing = true;
        PlayOgg(my_gen, ogg);
        s_playing = false;
    }
}

static void SpeakInternal(const char* text, bool force) {
    if (text == nullptr || text[0] == 0) {
        return;
    }
    if (!PetTtsConfigured()) {
        return;
    }
    // 唤醒页（对话页）只显示文字，不出声：非待机状态一律不读
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        ESP_LOGI(kTts, "skip (chat page active)");
        return;
    }
    static bool task_started = false;
    if (!task_started) {
        if (xTaskCreate(TtsTask, "pet_tts", 10240, nullptr, 3, nullptr) != pdPASS) {
            ESP_LOGE(kTts, "tts task create failed");
            return;
        }
        task_started = true;
    }
    if (!force) {
        // 触摸台词：先打断上一句，代号 +1，正在合成/播放的旧句子作废
        s_gen.fetch_add(1);
        if (s_playing.load()) {
            Application::GetInstance().GetAudioService().ResetDecoder();
        }
    }
    {
        std::lock_guard<std::mutex> lk(s_lock);
        if (force) {
            if (s_chat_queue.size() >= 8) {
                s_chat_queue.pop_front();   // 堆太多就丢最旧的
            }
            s_chat_queue.emplace_back(text);
        } else {
            s_chat_queue.clear();
            s_pending = text;
        }
    }
    if (s_wake != nullptr) {
        xSemaphoreGive(s_wake);
    }
}

void PetTtsSpeak(const char* text) { SpeakInternal(text, false); }

void PetTtsTest() { PetTtsSpeak("你好呀，我是大肥鱼，今天也很喜欢你。"); }

// ---------- 给 application.cc 用的板级钩子（对话语音本地化）----------
bool BoardLocalVoiceActive() { return PetTtsChatVoiceActive() && PetTtsConfigured(); }

void BoardLocalVoiceSpeak(const char* text) { SpeakInternal(text, true); }

// 云端 TTS 结束/被打断：把还没读完的排队句子丢掉，避免对话结束后自言自语
void BoardLocalVoiceStop() { PetTtsChatStop(); }

