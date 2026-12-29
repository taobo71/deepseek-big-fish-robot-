#include "pet_ui.h"
#include "cam_stats.h"

#include "application.h"
#include "audio_level.h"
#include "board.h"
#include "device_state.h"
#include "display.h"
#include "mcp_server.h"
#include "pet_art.h"

#include <driver/i2c_master.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_log.h>
#include <esp_netif.h>
#include "pet_tts.h"
#include <esp_http_server.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <driver/sdmmc_host.h>
#include <sdmmc_cmd.h>
#include <dirent.h>
#include <unistd.h>
#include "jpg/image_to_jpeg.h"
#include "jpg/jpeg_to_image.h"
#include <esp_random.h>
#include <esp_sntp.h>
#include <sys/time.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <lwip/netdb.h>
#include <lwip/sockets.h>

#include <algorithm>
#include <sys/stat.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#define TAG "PetUi"

extern "C" const lv_font_t pet_cjk_15;   // 内置中文字库（15px 4bpp）

namespace {

// ---------- 屏幕与频谱灯参数 ----------
constexpr int kScreenW = 480;
constexpr int kScreenH = 320;
constexpr int kSandTop = 160;                    // 下半屏（频谱灯）起点
constexpr int kSandW = kScreenW;                 // 480
constexpr int kSandH = kScreenH - kSandTop;      // 160
constexpr int kCols = 32;                        // 频谱 32 列
constexpr int kSegs = 10;                        // 每列 10 段（LED 段落感）
constexpr int kBarW = 13;                        // 单列宽度（15 步进，留 2px 间隙）
constexpr int kSegH = 12;                        // 单段高度
constexpr int kBarsBottom = 4;                   // 底部留白

// 角色立绘（全身 152x200，帧见 pet_art.cc）
constexpr int kArtW = 152;
constexpr int kArtH = 200;

Display* g_display = nullptr;
i2c_master_bus_handle_t g_i2c_bus = nullptr;
i2c_master_dev_handle_t g_imu_dev = nullptr;
i2c_master_dev_handle_t g_pca_dev = nullptr;

lv_obj_t* g_root = nullptr;
lv_obj_t* g_standby = nullptr;
lv_obj_t* g_chat = nullptr;         // 对话页
lv_obj_t* g_char_layer = nullptr;   // 角色图层（压在频谱灯之上）
lv_obj_t* g_char_box = nullptr;     // 角色容器（做位移/缩放动画）
lv_obj_t* g_char_img = nullptr;     // 角色图片（换帧）
lv_obj_t* g_chat_text = nullptr;    // 对话页字幕
lv_obj_t* g_chat_status = nullptr;  // 对话页状态
// 唤醒诊断：命中次数 / 最近一次命中时刻 / 麦克风峰值
static volatile uint32_t g_wake_cnt = 0;
static volatile uint32_t g_wake_last_ms = 0;
static volatile int g_mic_peak = 0;
static volatile int g_mic_peak_hold = 0;

static void PetWakeHit(const char* word) {
    g_wake_cnt = (uint32_t)(g_wake_cnt + 1);
    g_wake_last_ms = (uint32_t)(esp_timer_get_time() / 1000);
    ESP_LOGI(TAG, "wake hit #%u word=%s", (unsigned)g_wake_cnt, word ? word : "");
}

lv_obj_t* g_bars_area = nullptr;    // 下半屏频谱灯容器
lv_obj_t* g_seg[kCols][kSegs];      // 每列 10 段小方块
lv_obj_t* g_bubble = nullptr;
lv_obj_t* g_touch = nullptr;        // 全屏三分区触摸层（最上层、透明）
lv_obj_t* g_time_label = nullptr;
lv_obj_t* g_date_label = nullptr;
lv_obj_t* g_ip_label = nullptr;
lv_obj_t* g_wx1_label = nullptr;
lv_obj_t* g_wx2_label = nullptr;
lv_obj_t* g_name_label = nullptr;
lv_obj_t* g_status_label = nullptr;

lv_obj_t* g_native_emoji = nullptr;

bool g_inited = false;
bool g_init_requested = false;
bool g_ui_hidden = false;
int g_mode = 1;               // 0=待机分屏 1=对话页
int g_smooth_level = 0;       // 平滑后的音量（播放 + 环境声）
bool g_boot_chat_request = false;
char g_chat_buf[400] = {0};
bool g_chat_dirty = false;
bool g_sntp_inited = false;
int g_tick = 0;
DeviceState g_last_state = kDeviceStateUnknown;

// IMU 重力分量（已是归一化后的单位向量）
float g_gx = 0.0f;
float g_gy = 0.0f;
float g_gz = 1.0f;

char g_wx1[64] = "东莞 --";
char g_wx2[64] = "苍溪 --";
bool g_weather_dirty = false;

// ---------- 频谱灯状态 ----------
float g_spec[AUDIO_SPECTRUM_BANDS];   // 0..1
int g_lit[kCols];                    // 当前点亮的段数
uint32_t g_last_hash = 0xFFFFFFFF;

// ---------- 颜色 ----------
inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// ---------- LVGL 小工具 ----------
lv_obj_t* MakeObj(lv_obj_t* parent, int x, int y, int w, int h, bool circle,
                  uint32_t color) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, circle ? LV_RADIUS_CIRCLE : 4, 0);
    if (color != 0xFFFFFFFF) {
        lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
        lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    } else {
        lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    }
    // 默认不吃点击，避免子图元把触摸事件吞掉
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

lv_obj_t* MakeLabel(lv_obj_t* parent, int x, int y, const char* text, uint32_t color) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_pos(l, x, y);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

// ---------- UI 布局配置（手机网页可改：位置 / 缩放 / 文字）---------
enum {
    kItemTime = 0,
    kItemDate,
    kItemIp,
    kItemWx1,
    kItemWx2,
    kItemName,
    kItemChatText,
    kItemChatStatus,
    kItemCharStandby,
    kItemCharChat,
    kItemBubble,
    kItemBars,
    kItemCount
};

struct ItemDef {
    const char* key;     // 网页 / NVS 用的 id
    const char* name;    // 网页显示名
    int dx, dy, dz;      // 默认 x / y / 缩放百分比
    bool edit_text;      // 是否允许改文字
};

const ItemDef kItemDefs[kItemCount] = {
    {"time", "时间", 14, 2, 100, false},
    {"date", "日期", 14, 30, 100, false},
    {"ip", "IP", 14, 58, 100, false},
    {"wx1", "城市一天气", 14, 86, 100, true},
    {"wx2", "城市二天气", 14, 112, 100, true},
    {"name", "角色名", 14, 138, 100, true},
    {"chat_text", "对话字幕", 8, 8, 100, false},
    {"chat_status", "对话状态", 352, 6, 100, false},
    {"char_standby", "待机角色", 164, 106, 100, false},
    {"char_chat", "对话角色", 164, 106, 100, false},
    {"bubble", "气泡", 170, 96, 100, false},
    {"bars", "频谱区", 0, 160, 100, false},
};

struct ItemVal {
    int x, y, z;          // z = 缩放百分比，100 = 原始
    char text[40];
};

ItemVal g_cfg[kItemCount];
char g_pet_name[24] = "ESP";   // 云端文案里的"小智"会被替换成这个名字
char g_city1[24] = "东莞";
char g_city2[24] = "苍溪";
int g_weather_ver = 1;      // 城市改了以后自增，天气任务立刻重拉
char g_city1_last[24] = "";
char g_city2_last[24] = "";

portMUX_TYPE g_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
volatile int g_pending_idx = -1;
ItemVal g_pending_val;
volatile bool g_pending_reset = false;

void CfgDefaults() {
    for (int i = 0; i < kItemCount; i++) {
        g_cfg[i].x = kItemDefs[i].dx;
        g_cfg[i].y = kItemDefs[i].dy;
        g_cfg[i].z = kItemDefs[i].dz;
        g_cfg[i].text[0] = 0;
    }
    snprintf(g_cfg[kItemWx1].text, sizeof(g_cfg[kItemWx1].text), "%s", "东莞");
    snprintf(g_cfg[kItemWx2].text, sizeof(g_cfg[kItemWx2].text), "%s", "苍溪");
    snprintf(g_cfg[kItemName].text, sizeof(g_cfg[kItemName].text), "%s", "大肥鱼");
}

void NvsCfgOpen(bool write, nvs_handle_t* h) {
    if (nvs_open("petui", write ? NVS_READWRITE : NVS_READONLY, h) != ESP_OK) {
        *h = 0;
    }
}

constexpr int kCfgVer = 3;

void CfgLoad() {
    CfgDefaults();
    nvs_handle_t h = 0;
    NvsCfgOpen(true, &h);
    if (h == 0) {
        return;
    }
    int32_t ver = 0;
    nvs_get_i32(h, "ver", &ver);
    if (ver != kCfgVer) {
        // 布局大改版：旧坐标不再适用，清掉重来
        nvs_erase_all(h);
        nvs_set_i32(h, "ver", kCfgVer);
        nvs_commit(h);
        nvs_close(h);
        return;
    }
    nvs_close(h);
    NvsCfgOpen(false, &h);
    if (h == 0) {
        return;
    }
    for (int i = 0; i < kItemCount; i++) {
        char v[80] = {0};
        if (nvs_get_str(h, kItemDefs[i].key, v, nullptr) == ESP_OK && v[0] != 0) {
            // 格式：x|y|z|text
            int x = 0, y = 0, z = 100;
            char t[40] = {0};
            char* p1 = strchr(v, '|');
            if (p1 != nullptr) {
                *p1 = 0;
                x = atoi(v);
                char* p2 = strchr(p1 + 1, '|');
                if (p2 != nullptr) {
                    *p2 = 0;
                    y = atoi(p1 + 1);
                    char* p3 = strchr(p2 + 1, '|');
                    if (p3 != nullptr) {
                        *p3 = 0;
                        z = atoi(p2 + 1);
                        snprintf(t, sizeof(t), "%.39s", p3 + 1);
                    }
                }
            }
            g_cfg[i].x = x;
            g_cfg[i].y = y;
            g_cfg[i].z = (z <= 0) ? 100 : z;
            if (t[0] != 0) {
                snprintf(g_cfg[i].text, sizeof(g_cfg[i].text), "%s", t);
            }
        }
    }
    {
        char nm[32] = {0};
        size_t nm_len = sizeof(nm);
        if (nvs_get_str(h, "petname", nm, &nm_len) == ESP_OK && nm[0] != 0) {
            snprintf(g_pet_name, sizeof(g_pet_name), "%.23s", nm);
        }
    }
    nvs_close(h);
    if (g_cfg[kItemWx1].text[0] != 0) {
        snprintf(g_city1, sizeof(g_city1), "%.23s", g_cfg[kItemWx1].text);
    }
    if (g_cfg[kItemWx2].text[0] != 0) {
        snprintf(g_city2, sizeof(g_city2), "%.23s", g_cfg[kItemWx2].text);
    }
}

void CfgSaveAll();

// 启动自检：坐标/缩放越界就回默认，文字项空了就补默认，再把结果落到 NVS
void CfgDumpAndRepair() {
    bool repaired = false;
    for (int i = 0; i < kItemCount; i++) {
        ESP_LOGI(TAG, "cfg %s x=%d y=%d z=%d text=[%s]", kItemDefs[i].key, g_cfg[i].x, g_cfg[i].y,
                 g_cfg[i].z, g_cfg[i].text);
        if (g_cfg[i].x < -40 || g_cfg[i].x > kScreenW - 8) {
            ESP_LOGW(TAG, "cfg %s x=%d out of range -> %d", kItemDefs[i].key, g_cfg[i].x,
                     kItemDefs[i].dx);
            g_cfg[i].x = kItemDefs[i].dx;
            repaired = true;
        }
        if (g_cfg[i].y < -40 || g_cfg[i].y > kScreenH - 8) {
            ESP_LOGW(TAG, "cfg %s y=%d out of range -> %d", kItemDefs[i].key, g_cfg[i].y,
                     kItemDefs[i].dy);
            g_cfg[i].y = kItemDefs[i].dy;
            repaired = true;
        }
        int z = g_cfg[i].z;
        if (z < 60 || z > 300) {
            ESP_LOGW(TAG, "cfg %s z=%d out of range -> %d", kItemDefs[i].key, z, kItemDefs[i].dz);
            g_cfg[i].z = kItemDefs[i].dz;
            repaired = true;
        }
        if (kItemDefs[i].edit_text && g_cfg[i].text[0] == 0) {
            ESP_LOGW(TAG, "cfg %s text empty -> default", kItemDefs[i].key);
            repaired = true;
        }
    }
    if (g_cfg[kItemWx1].text[0] == 0) {
        snprintf(g_cfg[kItemWx1].text, sizeof(g_cfg[kItemWx1].text), "%s", "东莞");
    }
    if (g_cfg[kItemWx2].text[0] == 0) {
        snprintf(g_cfg[kItemWx2].text, sizeof(g_cfg[kItemWx2].text), "%s", "苍溪");
    }
    if (g_cfg[kItemName].text[0] == 0) {
        snprintf(g_cfg[kItemName].text, sizeof(g_cfg[kItemName].text), "%s", "大肥鱼");
    }
    snprintf(g_city1, sizeof(g_city1), "%.23s", g_cfg[kItemWx1].text);
    snprintf(g_city2, sizeof(g_city2), "%.23s", g_cfg[kItemWx2].text);
    if (repaired) {
        CfgSaveAll();
        ESP_LOGW(TAG, "cfg repaired and saved");
    }
}

void CfgSaveOne(int idx) {
    nvs_handle_t h = 0;
    NvsCfgOpen(true, &h);
    if (h == 0) {
        return;
    }
    char v[80];
    snprintf(v, sizeof(v), "%d|%d|%d|%s", g_cfg[idx].x, g_cfg[idx].y, g_cfg[idx].z,
             g_cfg[idx].text);
    nvs_set_str(h, kItemDefs[idx].key, v);
    nvs_commit(h);
    nvs_close(h);
}

void CfgSaveAll() {
    nvs_handle_t h = 0;
    NvsCfgOpen(true, &h);
    if (h == 0) {
        return;
    }
    char v[80];
    for (int i = 0; i < kItemCount; i++) {
        snprintf(v, sizeof(v), "%d|%d|%d|%s", g_cfg[i].x, g_cfg[i].y, g_cfg[i].z,
                 g_cfg[i].text);
        nvs_set_str(h, kItemDefs[i].key, v);
    }
    nvs_commit(h);
    nvs_close(h);
}

void CfgClearNvs() {
    nvs_handle_t h = 0;
    NvsCfgOpen(true, &h);
    if (h == 0) {
        return;
    }
    nvs_erase_all(h);
    nvs_commit(h);
    nvs_close(h);
}

// 由 HTTP 任务登记，LVGL 任务里落地，避免跨任务操作 LVGL
void CfgRequest(int idx, const ItemVal& val) {
    portENTER_CRITICAL(&g_cfg_mux);
    g_pending_val = val;
    g_pending_idx = idx;
    portEXIT_CRITICAL(&g_cfg_mux);
}

void CfgRequestReset() {
    portENTER_CRITICAL(&g_cfg_mux);
    g_pending_reset = true;
    portEXIT_CRITICAL(&g_cfg_mux);
}

int CfgZoom256(int idx) {
    int z = g_cfg[idx].z;
    if (z < 60) {
        z = 60;
    }
    if (z > 300) {
        z = 300;
    }
    return 256 * z / 100;
}

// ---------- 递归把子图元的可点击标志去掉，让点击落到容器上
void MakeChildrenPassThrough(lv_obj_t* obj) {
    if (obj == nullptr) {
        return;
    }
    uint32_t n = lv_obj_get_child_cnt(obj);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* c = lv_obj_get_child(obj, i);
        lv_obj_remove_flag(c, LV_OBJ_FLAG_CLICKABLE);
        MakeChildrenPassThrough(c);
    }
}

// ---------- 角色动画状态 ----------
bool g_walking = false;
int g_walk_dir = 1;
bool g_turning = false;
int g_face_hold = 0;         // 表情帧剩余毫秒
int g_blink_cd = 2600;       // 距下次眨眼
int g_action_cd = 5200;      // 距下次待机小动作
int g_action = 0;            // 0 无 1 跳 2 走 3 转身 4 打招呼
int g_action_t = 0;          // 动作已运行毫秒
int g_base_x = 0;            // 角色静止时左上角
int g_base_y = 0;
int g_cur_x = 0;             // 角色当前左上角
int g_cur_y = 0;
int g_walk_to = 0;           // 走动目标 x
int g_walk_speed = 0;        // 每 tick 步进像素
int g_sit_hold = 0;
// 触摸台词风格（实现见下方台词库）
int g_tap_style = 0;
int g_style_cd = 0;
int g_last_line = -1;
int PickStyle();

// ---------- 角色绘制（单角色多帧）----------
// 帧 0 正常 / 1 眨眼 / 2 开心 / 3 镜像（走动、转身）
constexpr int kFrameNormal = 0;
constexpr int kFrameBlink = 1;
constexpr int kFrameHappy = 2;
constexpr int kFrameMirror = 3;

int g_face_frame = kFrameNormal;   // 表情帧（眨眼/开心），与走路镜像屏蔽

// 角色在屏幕上的实际矩形（含缩放），供触摸命中判定
int g_char_rect_x = 0;
int g_char_rect_y = 0;
int g_char_rect_w = kArtW;
int g_char_rect_h = kArtH;

void RedrawFrame() {
    if (g_char_img == nullptr) {
        return;
    }
    if (g_face_frame != kFrameNormal) {
        lv_image_set_src(g_char_img, PetArtFrame(g_face_frame));
        return;
    }
    if (g_walking && (g_walk_dir < 0)) {
        lv_image_set_src(g_char_img, PetArtFrame(kFrameMirror));
    } else if (g_turning) {
        lv_image_set_src(g_char_img, PetArtFrame(kFrameMirror));
    } else {
        lv_image_set_src(g_char_img, PetArtFrame(kFrameNormal));
    }
}

void ApplyCharacter() {
    if (g_char_img == nullptr) {
        return;
    }
    g_face_frame = kFrameNormal;
    RedrawFrame();
    if (g_name_label != nullptr) {
        lv_label_set_text(g_name_label, "大肥鱼");
    }
}

// 表情帧保持 ms 毫秒后回到正常
void SetFaceFrame(int frame, int hold_ms) {
    g_face_frame = frame;
    g_face_hold = hold_ms;
    RedrawFrame();
}



int CharCfgIdx() { return (g_mode == 0) ? kItemCharStandby : kItemCharChat; }

void ApplyCharRect() {
    int idx = CharCfgIdx();
    int zoom = CfgZoom256(idx);
    g_char_rect_w = kArtW * zoom / 256;
    g_char_rect_h = kArtH * zoom / 256;
    g_char_rect_x = g_cfg[idx].x + (kArtW - g_char_rect_w) / 2;
    g_char_rect_y = g_cfg[idx].y + (kArtH - g_char_rect_h) / 2;
}

void PlaceCharacter() {
    if (g_char_box == nullptr) {
        return;
    }
    int idx = CharCfgIdx();
    lv_obj_set_size(g_char_box, kArtW, kArtH);
    if (g_char_img != nullptr) {
        lv_image_set_scale(g_char_img, CfgZoom256(idx));
        lv_obj_center(g_char_img);
    }
    g_base_x = g_cfg[idx].x;
    g_base_y = g_cfg[idx].y;
    g_cur_x = g_base_x;
    g_cur_y = g_base_y;
    lv_obj_set_pos(g_char_box, g_base_x, g_base_y);
    ApplyCharRect();
}

// 把配置套到各控件上（两个页面共用一套坐标）
void SetItemPos(lv_obj_t* obj, int idx) {
    if (obj == nullptr) {
        return;
    }
    lv_obj_set_pos(obj, g_cfg[idx].x, g_cfg[idx].y);
    int z = CfgZoom256(idx);
    lv_obj_set_style_transform_scale_x(obj, z, 0);
    lv_obj_set_style_transform_scale_y(obj, z, 0);
}

// 板载字库：中文信息 / 气泡 / 状态都用这个字库画，不依赖云端推送字形
void SetCjkFonts() {
    lv_obj_t* objs[] = {g_time_label, g_date_label, g_ip_label,      g_wx1_label,
                        g_wx2_label,  g_name_label, g_status_label, g_bubble};
    for (auto o : objs) {
        if (o != nullptr) {
            lv_obj_set_style_text_font(o, &pet_cjk_15, 0);
        }
    }
}

void ApplyUiCfg() {
    SetItemPos(g_time_label, kItemTime);
    SetItemPos(g_date_label, kItemDate);
    SetItemPos(g_ip_label, kItemIp);
    SetItemPos(g_wx1_label, kItemWx1);
    SetItemPos(g_wx2_label, kItemWx2);
    SetItemPos(g_name_label, kItemName);
    SetItemPos(g_chat_text, kItemChatText);
    SetItemPos(g_chat_status, kItemChatStatus);
    if (g_bubble != nullptr) {
        lv_obj_set_pos(g_bubble, g_cfg[kItemBubble].x, g_cfg[kItemBubble].y);
        lv_obj_set_style_transform_scale_x(g_bubble, CfgZoom256(kItemBubble), 0);
        lv_obj_set_style_transform_scale_y(g_bubble, CfgZoom256(kItemBubble), 0);
    }
    if (g_bars_area != nullptr) {
        lv_obj_set_pos(g_bars_area, g_cfg[kItemBars].x, g_cfg[kItemBars].y);
    }
    if (g_cfg[kItemName].text[0] != 0 && g_name_label != nullptr) {
        char nbuf[64];
        snprintf(nbuf, sizeof(nbuf), "%s  Hi ESP", g_cfg[kItemName].text);
        lv_label_set_text(g_name_label, nbuf);
    }
    if (g_cfg[kItemWx1].text[0] != 0) {
        snprintf(g_city1, sizeof(g_city1), "%.23s", g_cfg[kItemWx1].text);
    }
    if (g_cfg[kItemWx2].text[0] != 0) {
        snprintf(g_city2, sizeof(g_city2), "%.23s", g_cfg[kItemWx2].text);
    }
    if (strcmp(g_city1_last, g_city1) != 0 || strcmp(g_city2_last, g_city2) != 0) {
        snprintf(g_city1_last, sizeof(g_city1_last), "%.23s", g_city1);
        snprintf(g_city2_last, sizeof(g_city2_last), "%.23s", g_city2);
        g_weather_ver = g_weather_ver + 1;
    }
    g_weather_dirty = true;
    PlaceCharacter();
}

// 回到静止姿势
void ResetPose() {
    g_walking = false;
    g_turning = false;
    if (g_char_box != nullptr) {
        lv_obj_set_pos(g_char_box, g_base_x, g_base_y);
    }
    g_char_rect_x = g_base_x + (kArtW - g_char_rect_w) / 2;
    g_char_rect_y = g_base_y + (kArtH - g_char_rect_h) / 2;
    RedrawFrame();
}

// 角色动画：每 40ms 调用一次
int RandRange(int lo, int hi) {
    if (hi <= lo) {
        return lo;
    }
    return lo + static_cast<int>(esp_random() % static_cast<uint32_t>(hi - lo));
}

// 动作权重：走动最多，坐下已删除（会沉到底部把脚切掉）
int PickAction() {
    int roll = RandRange(0, 100);
    if (roll < 46) return 2;   // 走到随机位置
    if (roll < 56) return 5;   // 冲刺
    if (roll < 71) return 1;   // 连跳
    if (roll < 81) return 3;   // 转身
    if (roll < 89) return 4;   // 打招呼
    if (roll < 95) return 6;   // 摇尾巴
    return 7;                  // 眯眼
}

void ApplyCharPos(int x, int y, int jump) {
    g_cur_x = x;
    g_cur_y = y;
    lv_obj_set_pos(g_char_box, x, y);
    g_char_rect_x = x + (kArtW - g_char_rect_w) / 2;
    g_char_rect_y = y + (kArtH - g_char_rect_h) / 2;
}

int CharXMin() { return 4; }
int CharXMax() { return kScreenW - kArtW - 4; }

int PickWalkTarget() {
    for (int i = 0; i < 6; i++) {
        int t = RandRange(CharXMin(), CharXMax());
        if (t - g_cur_x > 70 || g_cur_x - t > 70) {
            return t;
        }
    }
    return (g_cur_x > (CharXMin() + CharXMax()) / 2) ? CharXMin() : CharXMax();
}

// 风格整体切换：可爱为主，傲娇/治愈/搞怪次之，科技风很少
int PickStyle() {
    int roll = RandRange(0, 100);
    if (roll < 45) return 0;
    if (roll < 65) return 1;
    if (roll < 80) return 2;
    if (roll < 93) return 3;
    return 4;
}

void AnimateCharacter() {
    if (g_char_box == nullptr) {
        return;
    }

    // 风格整体轮换：3~6 分钟换一次，避免老是同一套口吻
    if (g_style_cd <= 0) {
        g_tap_style = PickStyle();
        g_style_cd = RandRange(180000, 360000);
    } else {
        g_style_cd -= 20;
    }

    // 表情帧倒计时（眨眼 / 眯眼 / 开心）
    if (g_face_hold > 0) {
        g_face_hold -= 20;
        if (g_face_hold <= 0) {
            g_face_hold = 0;
            g_face_frame = kFrameNormal;
            RedrawFrame();
        }
    } else {
        g_blink_cd -= 20;
        if (g_blink_cd <= 0 && g_action == 0) {
            g_blink_cd = RandRange(2200, 5200);
            g_face_frame = kFrameBlink;
            // 三成概率眯眼眯久一点
            g_face_hold = (RandRange(0, 10) < 3) ? 520 : 150;
            RedrawFrame();
        }
    }

    if (g_action == 0) {
        ApplyCharPos(g_cur_x, g_base_y, 0);

        g_action_cd -= 20;
        if (g_action_cd <= 0 && g_face_hold == 0) {
            g_action_cd = RandRange(700, 1900);   // 动作排得更密，别让它傻站着
            g_action = PickAction();
            g_action_t = 0;
            if (g_action == 2 || g_action == 5) {
                g_walk_to = PickWalkTarget();
                g_walk_speed = (g_action == 2) ? 6 : 12;
                g_walking = true;
                g_walk_dir = (g_walk_to > g_cur_x) ? 1 : -1;
                RedrawFrame();
            } else if (g_action == 3) {
                g_turning = true;
                RedrawFrame();
            } else if (g_action == 4) {
                SetFaceFrame(kFrameHappy, 460);
            } else if (g_action == 6) {
                SetFaceFrame(kFrameHappy, 520);
            } else if (g_action == 7) {
                SetFaceFrame(kFrameBlink, 480);
            }
        }
        return;
    }

    g_action_t += 20;
    int t = g_action_t;
    int off = 0;
    int jump = 0;
    int x = g_cur_x;
    switch (g_action) {
        case 1:  // 连跳两下（300ms 一整轮，很轻快）
            if (t < 80) {
                off = -(t * 26) / 80;
            } else if (t < 160) {
                off = -26 + ((t - 80) * 26) / 80;
            } else if (t < 220) {
                off = -((t - 160) * 14) / 60;
            } else if (t < 300) {
                off = -14 + ((t - 220) * 14) / 80;
            }
            jump = -off;
            if (t >= 300) {
                g_action = 0;
                off = 0;
                jump = 0;
            }
            break;
        case 2:    // 走到随机位置（全屏底部）
        case 5: {  // 冲刺（速度更快）
            int step = g_walk_speed;
            if (g_walk_to > x) {
                x += step;
                if (x > g_walk_to) {
                    x = g_walk_to;
                }
                if (g_walk_dir != 1) {
                    g_walk_dir = 1;
                    RedrawFrame();
                }
            } else {
                x -= step;
                if (x < g_walk_to) {
                    x = g_walk_to;
                }
                if (g_walk_dir != -1) {
                    g_walk_dir = -1;
                    RedrawFrame();
                }
            }
            // 走动时轻微上下颠
            off = ((t / 27) % 2 == 0) ? -2 : 1;
            if (x == g_walk_to) {
                g_action = 0;
                g_walking = false;
                off = 0;
                RedrawFrame();
            }
            break;
        }
        case 3:  // 快速转身
            if (t >= 220) {
                g_action = 0;
                g_turning = false;
                RedrawFrame();
            }
            break;
        case 4:  // 打招呼：开心脸 + 快速小晃
            off = ((t / 60) % 2 == 0) ? -4 : 2;
            if (t >= 420) {
                g_action = 0;
                off = 0;
            }
            break;
        case 6:  // 摇尾巴：左右快速摆动
            off = ((t / 40) % 2 == 0) ? -3 : 3;
            x = g_cur_x + (((t / 40) % 2 == 0) ? -3 : 3);
            if (t >= 520) {
                g_action = 0;
                off = 0;
                x = g_cur_x;
            }
            break;
        default:
            g_action = 0;
            break;
    }
    ApplyCharPos(x, g_base_y + off, jump);
}

// ---------- 触摸互动 ----------
// 气泡放在角色身旁（头部左侧），按页面不同调整
void PlaceBubble() {
    if (g_bubble == nullptr) {
        return;
    }
    lv_obj_set_pos(g_bubble, g_cfg[kItemBubble].x, g_cfg[kItemBubble].y);
    lv_obj_set_style_transform_scale_x(g_bubble, CfgZoom256(kItemBubble), 0);
    lv_obj_set_style_transform_scale_y(g_bubble, CfgZoom256(kItemBubble), 0);
}

void ShowBubble(const char* text) {
    if (g_bubble == nullptr) {
        return;
    }
    // 气泡跟着角色走：优先放头左侧，左边不够就放右侧，纵向贴着头部
    int bw = 170;
    int bx = g_cur_x - bw - 6;
    if (bx < 4) {
        bx = g_cur_x + kArtW + 6;
        if (bx + bw > kScreenW - 4) {
            bx = kScreenW - bw - 4;
        }
    }
    int by = g_cur_y + 4;
    if (by < 4) {
        by = 4;
    }
    lv_obj_set_pos(g_bubble, bx, by);
    lv_obj_set_style_transform_scale_x(g_bubble, 256, 0);
    lv_obj_set_style_transform_scale_y(g_bubble, 256, 0);
    lv_label_set_text(g_bubble, text);
    lv_obj_remove_flag(g_bubble, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_bubble);
    ESP_LOGI(TAG, "bubble x=%d y=%d w=%d h=%d len=%d [%s]", bx, by,
             lv_obj_get_width(g_bubble), lv_obj_get_height(g_bubble),
             static_cast<int>(strlen(text)), text);
}

// 触摸分区：0=头 1=脸 2=身体 3=其他区域
int g_tap_zone = 3;

void ResetBubbleCb(lv_timer_t* t) {
    (void)t;
    if (g_bubble != nullptr) {
        lv_obj_add_flag(g_bubble, LV_OBJ_FLAG_HIDDEN);
    }
}

// ---------- 下半屏：音乐频谱灯 ----------
// 每段固定颜色，从底部绿 -> 黄 -> 橙 -> 红 -> 粉，靠"点亮段数"表现高度
const uint32_t kSegColors[kSegs] = {
    0x22DD44, 0x4CE030, 0x8FE52C, 0xCDE12A, 0xE8D52A,
    0xFFBE28, 0xFF9A2E, 0xFF6B3C, 0xF0455F, 0xD92F7A,
};

void BuildBars() {
    g_bars_area = MakeObj(g_root, 0, kSandTop, kSandW, kSandH, false, 0x05070D);
    lv_obj_set_style_bg_opa(g_bars_area, LV_OPA_COVER, 0);
    lv_obj_remove_flag(g_bars_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g_bars_area, LV_OBJ_FLAG_CLICKABLE);
    // 子图元超出容器时裁掉：靠下对齐 + 裁切做出"只有底下几段亮"的效果
    lv_obj_set_style_clip_corner(g_bars_area, false, 0);
    for (int c = 0; c < kCols; c++) {
        for (int s = 0; s < kSegs; s++) {
            int x = c * (kSandW / kCols) + 1;
            int y = kSandH - kBarsBottom - kSegH - s * (kSegH + 3);
            lv_obj_t* seg = MakeObj(g_bars_area, x, y, kBarW, kSegH, false, kSegColors[s]);
            lv_obj_set_style_radius(seg, 2, 0);
            lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
            lv_obj_add_flag(seg, LV_OBJ_FLAG_HIDDEN);
            g_seg[c][s] = seg;
        }
    }
}

void UpdateBars() {
    if (g_bars_area == nullptr) {
        return;
    }
    GetAudioSpectrum(g_spec, AUDIO_SPECTRUM_BANDS);
    // 环境底噪给一点点亮，屏幕不至于全黑
    for (int c = 0; c < kCols; c++) {
        float v = g_spec[c];
        int lit = static_cast<int>(v * (kSegs - 1) + 0.5f);
        if (g_smooth_level > 3 && lit < 1) {
            lit = 1;
        }
        if (lit < 0) {
            lit = 0;
        }
        if (lit > kSegs) {
            lit = kSegs;
        }
        if (lit == g_lit[c]) {
            continue;
        }
        g_lit[c] = lit;
        for (int s = 0; s < kSegs; s++) {
            lv_obj_t* seg = g_seg[c][s];
            if (seg == nullptr) {
                continue;
            }
            if (s < lit) {
                lv_obj_remove_flag(seg, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(seg, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}

// ---------- IMU(QMI8658) ----------
bool ImuInit() {
    if (g_i2c_bus == nullptr) {
        return false;
    }
    if (g_imu_dev == nullptr) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x6B,
            .scl_speed_hz = 400000,
        };
        if (i2c_master_bus_add_device(g_i2c_bus, &cfg, &g_imu_dev) != ESP_OK) {
            return false;
        }
    }
    auto write_reg = [](uint8_t reg, uint8_t val) {
        uint8_t buf[2] = {reg, val};
        return i2c_master_transmit(g_imu_dev, buf, 2, 50);
    };
    uint8_t who = 0;
    uint8_t reg = 0x00;
    if (i2c_master_transmit_receive(g_imu_dev, &reg, 1, &who, 1, 50) != ESP_OK) {
        return false;
    }
    ESP_LOGI(TAG, "QMI8658 WHO_AM_I=0x%02X", who);
    write_reg(0x02, 0x60);  // CTRL1: 地址自增 + ±4g
    write_reg(0x03, 0x01);  // CTRL2: 使能加速度计
    vTaskDelay(pdMS_TO_TICKS(20));
    return true;
}

void ImuRead() {
    if (g_imu_dev == nullptr) {
        return;
    }
    uint8_t reg = 0x35;  // AX_L
    uint8_t raw[6] = {0};
    if (i2c_master_transmit_receive(g_imu_dev, &reg, 1, raw, 6, 50) != ESP_OK) {
        return;
    }
    int16_t ax = static_cast<int16_t>(raw[0] | (raw[1] << 8));
    int16_t ay = static_cast<int16_t>(raw[2] | (raw[3] << 8));
    int16_t az = static_cast<int16_t>(raw[4] | (raw[5] << 8));
    float norm = std::sqrt(static_cast<float>(ax) * ax + static_cast<float>(ay) * ay +
                           static_cast<float>(az) * az);
    if (norm < 500.0f) {
        return;  // 数据无效时保持上一次方向
    }
    g_gx = static_cast<float>(ax) / norm;
    g_gy = static_cast<float>(ay) / norm;
    g_gz = static_cast<float>(az) / norm;
}

// ---------- 天气（两城 + 中文映射）----------
const char* WeatherCn(const char* en) {
    struct Item {
        const char* key;
        const char* cn;
    };
    static const Item kItems[] = {
        {"Smoky haze", "雾霾"}, {"Patchy rain possible", "零星阵雨"},
        {"Light drizzle", "毛毛雨"}, {"Moderate rain", "中雨"},
        {"Heavy rain", "大雨"}, {"Light rain", "小雨"},
        {"Patchy rain", "零星小雨"}, {"Thundery", "雷雨"},
        {"Light snow", "小雪"}, {"Heavy snow", "大雪"},
        {"Patchy snow", "零星小雪"}, {"Partly cloudy", "多云"},
        {"Cloudy", "阴"}, {"Overcast", "阴"}, {"Mist", "薄雾"},
        {"Fog", "雾"}, {"Haze", "雾霾"}, {"Sunny", "晴"}, {"Clear", "晴"},
    };
    for (const auto& it : kItems) {
        if (strstr(en, it.key) != nullptr) {
            return it.cn;
        }
    }
    return en;
}

// 解析 HTTP 响应头里的 Date（GMT），作为 NTP 不可用时的兜底校时
time_t ParseHttpDate(const char* raw) {
    const char* p = strstr(raw, "\r\nDate: ");
    if (p == nullptr) {
        p = strstr(raw, "\nDate: ");
        if (p == nullptr) {
            return 0;
        }
    }
    p = strchr(p, ':');
    if (p == nullptr) {
        return 0;
    }
    p++;
    static const char* kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0;
    char mon[8] = {0};
    if (sscanf(p, " %d %3s %d %d:%d:%d", &day, mon, &year, &hh, &mm, &ss) != 6) {
        return 0;
    }
    int mon_i = -1;
    for (int i = 0; i < 12; i++) {
        if (strcmp(mon, kMon[i]) == 0) {
            mon_i = i;
        }
    }
    if (mon_i < 0 || day < 1 || day > 31 || year < 2020) {
        return 0;
    }
    struct tm tmv = {};
    tmv.tm_year = year - 1900;
    tmv.tm_mon = mon_i;
    tmv.tm_mday = day;
    tmv.tm_hour = hh;
    tmv.tm_min = mm;
    tmv.tm_sec = ss;
    tmv.tm_isdst = 0;
    return timegm(&tmv);
}

// 抓 wttr.in 的纯文本结果，拼成 "城市 天气 温度"
bool FetchWeather(const char* city, const char* label, char* out, size_t out_len) {
    const char* host = "wttr.in";
    char path[96];
    snprintf(path, sizeof(path), "/%s?format=%%C+%%t&lang=zh", city);

    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    bool ok = false;
    if (getaddrinfo(host, "80", &hints, &res) == 0 && res != nullptr) {
        int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock >= 0) {
            struct timeval tv = {.tv_sec = 8, .tv_usec = 0};
            setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct timeval stv = {.tv_sec = 8, .tv_usec = 0};
            setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
            if (connect(sock, res->ai_addr, res->ai_addrlen) == 0) {
                char req[192];
                int n = snprintf(req, sizeof(req),
                                 "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: curl/8\r\n"
                                 "Connection: close\r\n\r\n",
                                 path, host);
                if (send(sock, req, n, 0) == n) {
                    char buf[512] = {0};
                    int len = recv(sock, buf, sizeof(buf) - 1, 0);
                    if (len > 0) {
                        buf[len] = 0;
                        time_t http_t = ParseHttpDate(buf);
                        if (http_t > 0) {
                            time_t now = time(nullptr);
                            long diff = static_cast<long>(http_t - now);
                            if (diff < -120 || diff > 120) {
                                struct timeval tv = {.tv_sec = http_t, .tv_usec = 0};
                                settimeofday(&tv, nullptr);
                                ESP_LOGI(TAG, "time fixed by http date: %lld (diff %lds)",
                                         static_cast<long long>(http_t), diff);
                            }
                        }
                        char* body = strstr(buf, "\r\n\r\n");
                        if (body != nullptr) {
                            body += 4;
                            // 跳过可能的 chunked 长度行
                            char* nl = strstr(body, "\r\n");
                            if (body[0] >= '0' && body[0] <= '9' && nl != nullptr &&
                                nl - body < 6) {
                                body = nl + 2;
                            }
                            int i = 0;
                            while (body[i] != 0 && body[i] != '\r' && body[i] != '\n' && i < 60) {
                                i++;
                            }
                            body[i] = 0;
                            // body 形如 "Smoky haze +21°C"
                            char* sep = strrchr(body, '+');
                            if (sep == nullptr) {
                                sep = strrchr(body, '-');
                            }
                            if (sep != nullptr && i > 0) {
                                char cond[48] = {0};
                                int cl = static_cast<int>(sep - body);
                                while (cl > 0 && body[cl - 1] == ' ') {
                                    cl--;
                                }
                                if (cl > 30) {
                                    cl = 30;
                                }
                                memcpy(cond, body, cl);
                                cond[cl] = 0;
                                char temp[16] = {0};
                                int tlen = 0;
                                for (int k = 1; sep[k] != 0 && tlen < 8; k++) {
                                    char c = sep[k];
                                    if ((c >= '0' && c <= '9') || c == '.' || c == '-') {
                                        temp[tlen++] = c;
                                    } else if (c == 'C' || c == 'F' || c == 0xC2) {
                                        break;
                                    }
                                }
                                temp[tlen] = 0;
                                snprintf(out, out_len, "%s %.20s %s℃", label, WeatherCn(cond), temp);
                                ok = true;
                            }
                        }
                    }
                }
            }
            close(sock);
        }
        freeaddrinfo(res);
    }
    if (!ok) {
        snprintf(out, out_len, "%s --", label);
    }
    return ok;
}

// 中文城市名 -> wttr.in 查询名
const char* CityQuery(const char* cn) {
    struct Map {
        const char* cn;
        const char* en;
    };
    static const Map kMap[] = {
        {"东莞", "Dongguan"}, {"苍溪", "Cangxi"},   {"成都", "Chengdu"},
        {"北京", "Beijing"},  {"上海", "Shanghai"}, {"重庆", "Chongqing"},
        {"广元", "Guangyuan"},{"南充", "Nanchong"}, {"广州", "Guangzhou"},
        {"深圳", "Shenzhen"},
    };
    for (const auto& m : kMap) {
        if (strcmp(cn, m.cn) == 0) {
            return m.en;
        }
    }
    return cn;
}

void WeatherTask(void*) {
    // 开机时 Wi-Fi 还没拿到 IP，先等 20 秒再拉天气
    vTaskDelay(pdMS_TO_TICKS(20 * 1000));
    char w1[64];
    char w2[64];
    int seen = -1;
    while (true) {
        int ver = g_weather_ver;
        if (ver == seen) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        seen = ver;
        bool a = FetchWeather(CityQuery(g_city1), g_city1, w1, sizeof(w1));
        bool b = FetchWeather(CityQuery(g_city2), g_city2, w2, sizeof(w2));
        if (a) {
            snprintf(g_wx1, sizeof(g_wx1), "%.40s", w1);
        }
        if (b) {
            snprintf(g_wx2, sizeof(g_wx2), "%.40s", w2);
        }
        g_weather_dirty = true;
        ESP_LOGI(TAG, "weather [%s]=%d [%s]=%d [%s][%s]", g_city1, static_cast<int>(a),
                 g_city2, static_cast<int>(b), g_wx1, g_wx2);
        // 成功等 30 分钟；失败 60 秒后重试；期间城市被改就立刻重来
        int wait_s = (a && b) ? 3600 : 60;
        for (int i = 0; i < wait_s; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (g_weather_ver != seen) {
                break;
            }
        }
    }
}

// ---------- 时间 / IP ----------
bool NetReady();

void SntpSyncCb(struct timeval* tv) {
    ESP_LOGI(TAG, "sntp synced: %lld", static_cast<long long>(tv->tv_sec));
}

void InitSntpOnce() {
    if (g_sntp_inited) {
        return;
    }
    setenv("TZ", "CST-8", 1);
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_setservername(2, "ntp.tencent.com");
    esp_sntp_set_time_sync_notification_cb(SntpSyncCb);
    esp_sntp_init();
    g_sntp_inited = true;
    ESP_LOGI(TAG, "sntp started");
}

// 必须在拿到 IP 之后才启用 SNTP，否则第一次轮询必然失败且不再重试。
// 另外每小时主动 restart 一次，长期运行漂移也能拉回来。
void EnsureTimeSync() {
    if (!NetReady()) {
        return;
    }
    if (!g_sntp_inited) {
        InitSntpOnce();
        return;
    }
    static time_t last_restart = 0;
    time_t now = time(nullptr);
    bool bad = (now < 1600000000);   // 明显没校上（2020 年之前）
    if (bad && now == last_restart) {
        return;
    }
    if (bad || (now - last_restart) >= 3600) {
        last_restart = now;
        esp_sntp_restart();
        ESP_LOGI(TAG, "sntp restart (now=%lld)", static_cast<long long>(now));
    }
}

std::string CurrentIp() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {};
    if (netif != nullptr && esp_netif_get_ip_info(netif, &info) == ESP_OK &&
        info.ip.addr != 0) {
        char buf[24];
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
        return std::string(buf);
    }
    return std::string("未联网");
}

// 是否已拿到 IP（SNTP 必须等有网再启动）
bool NetReady() {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {};
    return netif != nullptr && esp_netif_get_ip_info(netif, &info) == ESP_OK &&
           info.ip.addr != 0;
}

const char* StateCn(DeviceState s) {
    switch (s) {
        case kDeviceStateIdle: return "待机";
        case kDeviceStateConnecting: return "连接中";
        case kDeviceStateListening: return "聆听中";
        case kDeviceStateSpeaking: return "说话中";
        case kDeviceStateNotifying: return "提醒中";
        case kDeviceStateActivating: return "激活中";
        case kDeviceStateUpgrading: return "升级中";
        case kDeviceStateWifiConfiguring: return "配网中";
        case kDeviceStateAudioTesting: return "音频测试";
        case kDeviceStateFatalError: return "故障";
        case kDeviceStateStarting: return "启动中";
        default: return "准备中";
    }
}

// ---------- 触摸 / 页面模式 ----------
// 全屏分三段：上 1/3 = 摸头，中间 = 身体，下 1/3 = 摸脚；两页都生效
void PetTapCb(lv_event_t* e) {
    (void)e;
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr) {
        return;
    }
    lv_point_t pt = {0, 0};
    lv_indev_get_point(indev, &pt);
    int y = static_cast<int>(pt.y);
    int zone = 1;
    if (y < kScreenH / 3) {
        zone = 0;
    } else if (y >= kScreenH * 2 / 3) {
        zone = 2;
    }
    ESP_LOGI(TAG, "pet tap x=%d y=%d zone=%d mode=%d", static_cast<int>(pt.x), y, zone, g_mode);
    g_tap_zone = zone;
    PetUi::Get().OnPetTouched();
}
void SetModeInternal(int m) {
    if (g_mode == m) {
        return;
    }
    g_mode = m;
    if (g_standby != nullptr) {
        if (m == 0) {
            lv_obj_remove_flag(g_standby, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_standby, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_chat != nullptr) {
        if (m == 1) {
            lv_obj_remove_flag(g_chat, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(g_chat, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (g_bubble != nullptr) {
        lv_obj_add_flag(g_bubble, LV_OBJ_FLAG_HIDDEN);
    }
    g_last_hash = 0xFFFFFFFF;
    PlaceCharacter();
    g_action = 0;
    g_face_frame = kFrameNormal;
    g_face_hold = 0;
    RedrawFrame();
}

// ---------- 主循环 ----------
static void CamTick();

void TickCb(lv_timer_t*) {
    if (!g_inited) {
        return;
    }
    g_tick++;
    CamTick();
    if (g_tick == 60) {
        const lv_font_t* df = lv_obj_get_style_text_font(g_date_label, LV_PART_MAIN);
        lv_font_glyph_dsc_t gd = {};
        bool ok_yue = df != nullptr && lv_font_get_glyph_dsc(df, &gd, 0x6708, 0);
        int w_yue = ok_yue ? static_cast<int>(gd.box_w) : -1;
        bool ok_a = df != nullptr && lv_font_get_glyph_dsc(df, &gd, 'A', 0);
        ESP_LOGI(TAG, "font h=%d base=%d glyph_A=%d glyph_月=%d(w=%d)",
                 df ? static_cast<int>(df->line_height) : -1,
                 df ? static_cast<int>(df->base_line) : -1, static_cast<int>(ok_a),
                 static_cast<int>(ok_yue), w_yue);
    }
    auto state = Application::GetInstance().GetDeviceState();

    // 1Hz：时间 / 日期 / IP / 天气
    if ((g_tick % 25) == 0) {
        time_t now = time(nullptr);
        struct tm tm_now = {};
        localtime_r(&now, &tm_now);
        if (g_time_label != nullptr) {
            char t[16];
            snprintf(t, sizeof(t), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
            lv_label_set_text(g_time_label, t);
        }
        if (g_date_label != nullptr) {
            static const char* kWeek[] = {"日", "一", "二", "三", "四", "五", "六"};
            int wd = (tm_now.tm_wday >= 0 && tm_now.tm_wday < 7) ? tm_now.tm_wday : 0;
            char d[40];
            snprintf(d, sizeof(d), "%d月%d日 周%s", tm_now.tm_mon + 1, tm_now.tm_mday, kWeek[wd]);
            lv_label_set_text(g_date_label, d);
        }
        if (g_ip_label != nullptr) {
            lv_label_set_text(g_ip_label, CurrentIp().c_str());
        }
        if ((g_tick % 250) == 0) {
            ESP_LOGI(TAG, "info time=[%s] date=[%s] ip=[%s] wx1=[%s] wx2=[%s] name=[%s]",
                     lv_label_get_text(g_time_label ? g_time_label : g_root),
                     lv_label_get_text(g_date_label ? g_date_label : g_root),
                     CurrentIp().c_str(), g_wx1, g_wx2, g_cfg[kItemName].text);
        }
    }
    if ((g_tick % 5) == 0) {
        EnsureTimeSync();
    }
    if (g_weather_dirty) {
        if (g_wx1_label != nullptr) {
            lv_label_set_text(g_wx1_label, g_wx1);
        }
        if (g_wx2_label != nullptr) {
            lv_label_set_text(g_wx2_label, g_wx2);
        }
        g_weather_dirty = false;
    }

    if (state != g_last_state) {
        ESP_LOGI(TAG, "state %d -> %d", static_cast<int>(g_last_state), static_cast<int>(state));
        g_last_state = state;
        if (g_status_label != nullptr) {
            lv_label_set_text(g_status_label, StateCn(state));
        }
    }

    // IMU 约 12Hz
    if ((g_tick % 2) == 0) {
        ImuRead();
        if ((g_tick % 50) == 0) {  // 每约 2 秒打一次，便于校准轴映射
            ESP_LOGI(TAG, "imu gx=%.2f gy=%.2f gz=%.2f", g_gx, g_gy, g_gz);
        }
    }

    // ---- 配网 / 激活 / 升级等阶段让出屏幕，避免挡住激活码 ----
    bool native_only = (state == kDeviceStateUnknown || state == kDeviceStateStarting ||
                        state == kDeviceStateWifiConfiguring || state == kDeviceStateActivating ||
                        state == kDeviceStateUpgrading || state == kDeviceStateAudioTesting ||
                        state == kDeviceStateFatalError);
    if (native_only) {
        if (!g_ui_hidden) {
            g_ui_hidden = true;
            lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (g_ui_hidden) {
        g_ui_hidden = false;
        lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
        g_mode = -1;  // 强制重建一次页面显隐
        SetModeInternal(0);
    }

    // ---- 页面切换：BOOT 点击进对话页；唤醒进对话页；回到待机自动回分屏 ----
    if (g_boot_chat_request) {
        g_boot_chat_request = false;
        SetModeInternal(1);
    }
    if (state == kDeviceStateListening) {
        SetModeInternal(1);
    } else if (state == kDeviceStateIdle) {
        SetModeInternal(0);
    }
    // 说话中不主动切页：放音乐时会一直停在待机分屏，能看信息和频谱灯

    // ---- 强制页面互斥：只有当前页可见（防止两页角色同时出现/重复形象） ----
    if (g_standby != nullptr && g_chat != nullptr) {
        if (g_mode == 0) {
            if (lv_obj_has_flag(g_standby, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_remove_flag(g_standby, LV_OBJ_FLAG_HIDDEN);
            }
            if (!lv_obj_has_flag(g_chat, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(g_chat, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            if (!lv_obj_has_flag(g_standby, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(g_standby, LV_OBJ_FLAG_HIDDEN);
            }
            if (lv_obj_has_flag(g_chat, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_remove_flag(g_chat, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    // ---- 音量：播放电平 + 麦克风环境声，取较大者并平滑 ----
    int out_level = GetAudioOutputLevel();
    int mic_level = GetAudioInputLevel();
    int raw = out_level > mic_level ? out_level : mic_level;
    if (raw > g_smooth_level) {
        g_smooth_level = raw;
    } else {
        g_smooth_level -= g_smooth_level / 12;   // 每 tick 约 -8%，声音停下后半秒内归零
    }
    if (g_smooth_level < 0) {
        g_smooth_level = 0;
    }

    // ---- 网页改配置：在本任务里落地（不能跨任务操作 LVGL）----
    if (g_pending_reset) {
        portENTER_CRITICAL(&g_cfg_mux);
        g_pending_reset = false;
        portEXIT_CRITICAL(&g_cfg_mux);
        CfgClearNvs();
        CfgDefaults();
        ApplyUiCfg();
        ESP_LOGI(TAG, "ui cfg reset to default");
    }
    int pidx;
    ItemVal pval;
    portENTER_CRITICAL(&g_cfg_mux);
    pidx = g_pending_idx;
    if (pidx >= 0) {
        pval = g_pending_val;
        g_pending_idx = -1;
    }
    portEXIT_CRITICAL(&g_cfg_mux);
    if (pidx >= 0 && pidx < kItemCount) {
        g_cfg[pidx].x = pval.x;
        g_cfg[pidx].y = pval.y;
        g_cfg[pidx].z = (pval.z > 0) ? pval.z : 100;
        if (pval.text[0] != 0) {
            snprintf(g_cfg[pidx].text, sizeof(g_cfg[pidx].text), "%.39s", pval.text);
        }
        ApplyUiCfg();
        ESP_LOGI(TAG, "ui cfg apply %s x=%d y=%d z=%d text=%s", kItemDefs[pidx].key,
                 g_cfg[pidx].x, g_cfg[pidx].y, g_cfg[pidx].z, g_cfg[pidx].text);
    }

    // ---- 角色动画：眨眼 + 待机小动作（跳跃 / 走动 / 转身 / 打招呼）----
    AnimateCharacter();

    // ---- 下半屏：常驻音乐频谱灯（说话/放歌/待机环境声都画同一排）----
    // 倾斜不再切流沙：点阵流沙已按用户要求整体去掉
    if (!g_ui_hidden) {
        UpdateBars();
    }

    // ---- 字幕：由 Display 回调登记，这里在 LVGL 线程里落地 ----
    if (g_chat_dirty) {
        g_chat_dirty = false;
        if (g_chat_text != nullptr) {
            lv_label_set_text(g_chat_text, g_chat_buf[0] ? g_chat_buf : "等待唤醒…");
        }
    }
    if (g_chat_status != nullptr) {
        lv_label_set_text(g_chat_status, StateCn(state));
    }

    {
        int mic = GetAudioInputLevel();
        if (mic > g_mic_peak) g_mic_peak = mic;
        if (g_tick % 250 == 0) {  // 每 5 秒把峰值搬到 hold，便于网页看到“过去 5 秒最大”
            g_mic_peak_hold = g_mic_peak;
            g_mic_peak = 0;
        }
    }
    // ---- 每 5 秒打一条电平/频谱诊断 ----
    if ((g_tick % 125) == 0) {
        float sp[4] = {0};
        GetAudioSpectrum(sp, 4);
        ESP_LOGI(TAG, "lvl out=%d mic=%d smooth=%d spec=%.2f/%.2f/%.2f/%.2f mode=%d", out_level,
                 mic_level, g_smooth_level, sp[0], sp[1], sp[2], sp[3], g_mode);
    }
}

// ---------- PCA9685 舵机板 ----------
bool PcaInit() {
    if (g_i2c_bus == nullptr) {
        return false;
    }
    if (g_pca_dev == nullptr) {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x40,
            .scl_speed_hz = 400000,
        };
        if (i2c_master_bus_add_device(g_i2c_bus, &cfg, &g_pca_dev) != ESP_OK) {
            g_pca_dev = nullptr;
            return false;
        }
    }
    auto wr = [](uint8_t reg, uint8_t val) {
        uint8_t buf[2] = {reg, val};
        return i2c_master_transmit(g_pca_dev, buf, 2, 50);
    };
    wr(0x00, 0x10);  // sleep
    wr(0xFE, 121);   // prescale 50Hz
    wr(0x00, 0x00);
    wr(0x00, 0xA1);  // restart + auto-increment
    vTaskDelay(pdMS_TO_TICKS(5));
    return true;
}

void PcaSetAngle(int ch, float angle) {
    if (!PcaInit()) {
        return;
    }
    if (angle < 0) angle = 0;
    if (angle > 180) angle = 180;
    // 500us~2500us 对应 0~180 度，50Hz 下每 count 约 4.88us
    int us = static_cast<int>(500 + angle * 2000.0f / 180.0f);
    int off = us * 4096 / 20000;
    if (off > 4095) off = 4095;
    uint8_t base = static_cast<uint8_t>(0x06 + 4 * ch);
    uint8_t buf[5] = {base, 0, 0, static_cast<uint8_t>(off & 0xFF),
                      static_cast<uint8_t>((off >> 8) & 0x0F)};
    i2c_master_transmit(g_pca_dev, buf, 5, 50);
}

void RegisterArmTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool(
        "self.arm.set_angle",
        "控制机械臂舵机角度。通道 0-5 为六轴（0底座旋转 1大臂 2小臂 3腕俯仰 4腕旋转 5夹爪），"
        "6-15 为预留通道。\n参数：channel(0-15)、angle(0-180 度)。",
        PropertyList({Property("channel", kPropertyTypeInteger, 0, 15),
                      Property("angle", kPropertyTypeInteger, 0, 180)}),
        [](const PropertyList& properties) -> ReturnValue {
            int ch = properties["channel"].value<int>();
            int angle = properties["angle"].value<int>();
            PcaSetAngle(ch, static_cast<float>(angle));
            return std::string("{\"success\":true,\"channel\":") + std::to_string(ch) +
                   ",\"angle\":" + std::to_string(angle) + "}";
        });
    mcp.AddTool("self.arm.center", "机械臂所有通道回到 90 度中位。", PropertyList(),
                [](const PropertyList&) -> ReturnValue {
                    for (int i = 0; i < 9; i++) {
                        PcaSetAngle(i, 90);
                    }
                    return std::string("{\"success\":true}");
                });
}


// ---------- 手机网页设置（位置 / 缩放 / 文字）----------
static const char kCfgHtmlHead[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
    "<title>大肥鱼 UI 设置</title><style>"
    "body{font-family:-apple-system,'Segoe UI',sans-serif;background:#0b1220;color:#e8eef6;"
    "margin:0;padding:14px}h1{font-size:19px;margin:0 0 6px}#ip{color:#80deea;font-size:13px}"
    ".card{background:#111c2b;border:1px solid #223349;border-radius:12px;padding:10px 12px;margin:10px 0}"
    ".row{display:flex;flex-wrap:wrap;gap:8px;align-items:center}"
    ".t{font-size:14px;color:#9fb6cf;width:92px}"
    "label{font-size:13px;color:#9fb6cf}input{background:#16202e;color:#fff;border:1px solid #2b3a4d;"
    "border-radius:8px;padding:6px;font-size:15px;width:62px}input.w{flex:1;min-width:110px;width:auto}"
    "button{background:#2d6cff;color:#fff;border:0;border-radius:9px;padding:8px 14px;font-size:15px}"
    "button.g{background:#1f3346}button.r{background:#c0392b}"
    ".hint{color:#7f93a8;font-size:12px;margin-top:6px}"
    ".sec{font-size:13px;color:#80deea;margin:12px 0 4px}"
    ".g{background:#16202e;border:1px solid #2b3a4d;border-radius:8px;padding:8px 10px;margin:6px 0;font-size:14px;cursor:pointer}"
    ".gl{display:none;margin:0 0 8px 10px}"
    ".grid{display:grid;grid-template-columns:repeat(3,1fr);gap:6px}"
    ".tile{background:#16202e;border-radius:8px;overflow:hidden;position:relative}"
    ".tile img{width:100%;height:82px;object-fit:cover;display:block;background:#0b1220}"
    ".tn{font-size:11px;color:#9fb6cf;padding:2px 4px}"
    ".tv{position:absolute;top:4px;right:4px;background:rgba(0,0,0,.6);color:#fff;font-size:11px;padding:1px 4px;border-radius:4px}"
    "</style></head><body><h1>大肥鱼 UI 设置</h1>"
"<div class=card style=\"display:flex;align-items:center;justify-content:space-between\">"
"<span style=\"font-size:14px;color:#9fb6cf\">手机看板子上的摄像头</span>"
"<button onclick=camOpen()>相机</button></div>"
"<div id=camwrap style=\"display:none;position:fixed;inset:0;background:#0b1220;overflow:auto;padding:12px;z-index:9\">"
"<div class=row style=\"justify-content:space-between\"><h1 style=\"margin:0\">大肥鱼相机</h1>"
"<button class=g onclick=camClose()>返回设置</button></div>"
"<div id=cmsg style=\"color:#ffd166;font-size:13px;margin:6px 0\"></div>"
"<img id=cv style=\"width:100%;border-radius:10px;background:#000;min-height:110px\" src=\"data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7\">"
"<div>"
"<button onclick=camSnap()>拍照并保存</button>"
"<button class=r id=recbtn onclick=camRec()>开始录像</button>"
"<button class=g onclick=camLoad()>刷新列表</button></div>"
"<div id=clist></div></div>"
"<div id=cview style=\"display:none;position:fixed;inset:0;background:#000;z-index:12\">"
"<div style=\"display:flex;gap:6px;align-items:center;padding:8px;background:#0b1220\">"
"<button class=g onclick=vClose()>关闭</button>"
"<span id=vname style=\"flex:1;font-size:12px;color:#9fb6cf;word-break:break-all\"></span>"
"<button class=g onclick=vZoom(1.3)>＋</button><button class=g onclick=vZoom(0.75)>－</button>"
"<button class=g onclick=vZoom(0)>复位</button></div>"
"<div id=vbox style=\"overflow:auto;height:calc(100% - 108px);-webkit-overflow-scrolling:touch\">"
"<img id=vimg style=\"transform-origin:top left;width:100%\" src=\"data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7\">"
"<video id=vvid style=\"display:none;width:100%;background:#000\" controls playsinline></video>"
"</div>"
"<div style=\"position:absolute;bottom:0;left:0;right:0;display:flex;flex-wrap:wrap;gap:6px;padding:8px;background:#0b1220\">"
"<button class=g onclick=camPrev()>‹ 上一张</button>"
"<button class=g onclick=camNext()>下一张 ›</button>"
"<button onclick=camSaveCur()>另存到手机</button>"
"<button class=g onclick=camRenCur()>改名</button>"
"<button class=r onclick=camDelCur()>删除</button></div></div>"
"<div id=ip>设备 IP: ";

static const char kCfgHtmlTail[] =
    "</div>"
    "<div class=card><div class=row>"
    "<button class=g onclick=location.reload()>刷新</button>"
    "<button class=r onclick=resetAll()>恢复默认</button></div>"
    "<div class=hint>改完点每一项的“应用”，立即生效并写入板子；缩放 100 为原始大小。</div>"
    "</div><script>"
    "async function apply(k){"
    "var x=document.getElementById('x_'+k).value,y=document.getElementById('y_'+k).value,"
    "z=document.getElementById('z_'+k).value,t='',el=document.getElementById('t_'+k);"
    "if(el)t=encodeURIComponent(el.value);"
    "document.getElementById('ip').textContent='写入中…';"
    "try{var r=await fetch('/set?k='+encodeURIComponent(k)+'&x='+x+'&y='+y+'&z='+z+'&t='+t"
    ",{cache:'no-store'});"
    "var s=await r.text();showStr('已应用: '+k+' -> '+s);setTimeout(function(){location.reload();},700);}"
    "catch(e){showStr('应用失败: '+e.message);}}"
    "async function resetAll(){try{await fetch('/reset',{cache:'no-store'});"
    "showStr('已恢复默认，正在刷新…');setTimeout(function(){location.reload();},700);}"
    "catch(e){showStr('恢复失败: '+e.message);}}"
    "function showStr(t){document.getElementById('ip').textContent=t;}"
    "var gFiles=[],gCur=-1,vz=1,preImg=null;"
"function camOpen(){document.getElementById('camwrap').style.display='block';"
"document.getElementById('cmsg').textContent='点【拍照并保存】拍当前画面并存到下面 TF 列表；【开始录像】录一段';"
"camLoad();}"
"function camClose(){document.getElementById('camwrap').style.display='none';}"
"function setCv(b){var cv=document.getElementById('cv');"
"var u=URL.createObjectURL(b);if(cv.dataset.u)URL.revokeObjectURL(cv.dataset.u);"
"cv.dataset.u=u;cv.src=u;}"
"var gRec='',vPlay=null,vN=0,vFps=4,vI=0;"
"function camRec(){var b=document.getElementById('recbtn');"
"if(!gRec){fetch('/rec/start',{cache:'no-store'}).then(r=>r.json()).then(j=>{"
"if(!j.ok){document.getElementById('cmsg').textContent='录像失败: '+(j.error||'');return;}"
"gRec=j.file;b.textContent='停止录像';b.className='';"
"document.getElementById('cmsg').textContent='正在录像: '+gRec;"

"}).catch(e=>{document.getElementById('cmsg').textContent='录像失败 '+e.message;});}"
"else{fetch('/rec/stop',{cache:'no-store'}).then(r=>r.json()).then(j=>{"
"document.getElementById('cmsg').textContent='已保存 '+(j.file||'')+' '+(j.frames||0)+' 帧 '"
"+((j.bytes||0)/1048576).toFixed(1)+'MB';gRec='';b.textContent='开始录像';b.className='r';"
"camLoad();}).catch(e=>{document.getElementById('cmsg').textContent='停止失败 '+e.message;});}}"
"function camSnap(){document.getElementById('cmsg').textContent='拍照中…';"
"fetch('/photo/save',{cache:'no-store'}).then(r=>r.text()).then(t=>{"
"document.getElementById('cmsg').textContent=t;"
"try{var o=JSON.parse(t);if(o&&o.ok&&o.file){"
"fetch('/file?f='+encodeURIComponent(o.file),{cache:'no-store'}).then(function(r){return r.blob();})"
".then(function(b){setCv(b);}).catch(function(){});}}catch(e){}"
"camLoad();}).catch(e=>{document.getElementById('cmsg').textContent='拍照失败 '+e.message;});}"
"function camTs(n){var m=/(\\d{4})(\\d{2})(\\d{2})_(\\d{2})(\\d{2})(\\d{2})/.exec(n);if(!m)return 0;"
"return new Date(+m[1],+m[2]-1,+m[3],+m[4],+m[5],+m[6]).getTime();}"
"function tile(i,f){var tm=f.name.substr(13,2)+':'+f.name.substr(15,2),enc=encodeURIComponent(f.name);"
"var mb=(f.size/1048576).toFixed(1);"
"var tag=f.kind==='vid'?((f.dur?f.dur.toFixed(1)+'秒':'')+' · '+mb+'MB'):(mb+'MB');"
"var ps=f.kind==='vid'?'/avframe?f='+enc+'&i=0':'/thumb?f='+enc;"
"return '<div class=tile onclick=\"camView('+i+')\"><img loading=lazy data-k=\"'+f.kind+'\" data-n=\"'+enc+'\" src=\"'+ps+'\">'"
"+(f.kind==='vid'?'<div class=tv>视频</div>':'')+'<div class=tn>'+tm+' · '+tag+'</div></div>';}"
"function camLoad(){fetch('/files',{cache:'no-store'}).then(r=>r.json()).then(j=>{"
"gFiles=(j.files||[]).slice().sort((a,b)=>a.name<b.name?1:-1);"
"var u=0,t=0;if(j.used)u=j.used/1048576;if(j.total)t=j.total/1048576;"
"var h='<div class=f><span style=\"flex:1\">TF：'+(j.sd?'已挂载':'未挂载')+' '+u.toFixed(0)+'/'+t.toFixed(0)+' MB，共 '+gFiles.length+' 个文件</span></div>';"
"var recent=gFiles.slice(0,8),older=gFiles.slice(8);"
"h+='<div class=sec>最新 '+recent.length+' 个</div><div class=grid>';"
"recent.forEach((f,k)=>{h+=tile(k,f);});h+='</div>';"
"var now=Date.now(),gr={};"
"older.forEach((f,k)=>{var ts=camTs(f.name),d=ts?((now-ts)/86400000):99999,dt=ts?new Date(ts):null;"
"var key=!ts?'未分类':(d<=30?dt.toISOString().slice(0,10):(d<=365?dt.toISOString().slice(0,7):(''+dt.getFullYear()+'年')));"
"if(!gr[key])gr[key]=[];gr[key].push({i:k+8,f:f});});"
"var keys=Object.keys(gr).sort();keys.reverse();"
"if(keys.length){h+='<div class=sec>更早的（点日期展开）</div>';"
"keys.forEach(k=>{h+='<div class=g data-tgl>'+k+' · '+gr[k].length+' 个 ▾</div><div class=gl><div class=grid>';"
"gr[k].forEach(o=>{h+=tile(o.i,o.f);});h+='</div></div>';});}"
"document.getElementById('clist').innerHTML=h;"
"var ims=document.querySelectorAll('.tile img');"
"for(var ii=0;ii<ims.length;ii++){ims[ii].addEventListener('error',function(){"
"if(this.getAttribute('data-k')==='vid'){this.style.visibility='hidden';return;}"
"if(this.getAttribute('data-fb'))return;this.setAttribute('data-fb','1');"
"this.src='/file?f='+this.getAttribute('data-n');});}"
"var gs=document.querySelectorAll('.g[data-tgl]');"
"for(var gi=0;gi<gs.length;gi++){gs[gi].addEventListener('click',function(){"
"var nx=this.nextElementSibling;nx.style.display=nx.style.display==='block'?'none':'block';});}})"
".catch(e=>{document.getElementById('cmsg').textContent='读文件失败 '+e.message;});}"
"function camView(i){if(i<0||i>=gFiles.length)return;gCur=i;var f=gFiles[i];"
"var enc=encodeURIComponent(f.name);"
"document.getElementById('cview').style.display='block';"
"document.getElementById('vname').textContent=f.name;"
"var im=document.getElementById('vimg'),vd=document.getElementById('vvid');vz=1;im.style.width='100%';"
"if(preImg){preImg.onload=null;preImg=null;}"
"if(vPlay){clearInterval(vPlay);vPlay=null;}"
"if(f.kind==='vid'){vd.style.display='none';vd.removeAttribute('src');im.style.display='block';"
"im.src='/avframe?f='+enc+'&i=0';"
"var cur2=i;"
"fetch('/avinfo?f='+enc,{cache:'no-store'}).then(r=>r.json()).then(j=>{"
"if(!j.ok||gCur!==cur2)return;vN=j.frames;vFps=j.fps;vI=0;"
"var tick=function(){if(!vN)return;var nx=new Image();"
"nx.onload=function(){if(gCur!==cur2)return;document.getElementById('vimg').src=nx.src;};"
"nx.src='/avframe?f='+enc+'&i='+(vI%vN);vI++;};"
"tick();if(vPlay)clearInterval(vPlay);vPlay=setInterval(tick,Math.max(70,Math.round(1000/vFps)));});}"
"else{vd.style.display='none';vd.removeAttribute('src');im.style.display='block';"
"im.src='/thumb?f='+enc;"
"var cur=i;preImg=new Image();"
"preImg.onload=function(){if(gCur===cur){document.getElementById('vimg').src='/file?f='+enc;}};"
"preImg.src='/file?f='+enc;}}"
"function camPrev(){if(gCur>0)camView(gCur-1);}"
"function camNext(){if(gCur>=0&&gCur<gFiles.length-1)camView(gCur+1);}"
"function vClose(){if(vPlay){clearInterval(vPlay);vPlay=null;}"
"var im=document.getElementById('vimg'),vd=document.getElementById('vvid');"
"if(preImg){preImg.onload=null;preImg=null;}"
"document.getElementById('cview').style.display='none';"
"vd.pause();vd.removeAttribute('src');im.removeAttribute('src');}"
"function vZoom(k){var im=document.getElementById('vimg');"
"if(k===0){vz=1;}else{vz=vz*k;if(vz<0.5)vz=0.5;if(vz>6)vz=6;}im.style.width=(vz*100)+'%';}"
"function camSaveCur(){var f=gFiles[gCur];if(!f)return;var a=document.createElement('a');"
"a.href='/file?f='+encodeURIComponent(f.name)+'&dl=1';a.download=f.name;"
"document.body.appendChild(a);a.click();a.remove();}"
"function camRenCur(){var f=gFiles[gCur];if(!f)return;"
"var nn=prompt('新文件名（扩展名可省略）',f.name);if(!nn||nn===f.name)return;"
"fetch('/ren?f='+encodeURIComponent(f.name)+'&n='+encodeURIComponent(nn),{cache:'no-store'})"
".then(r=>r.text()).then(t=>{document.getElementById('cmsg').textContent=t;vClose();camLoad();});}"
"function camDelCur(){var f=gFiles[gCur];if(!f)return;var keep=gCur;"
"document.getElementById('cmsg').textContent='已删除 '+f.name;"
"fetch('/del?f='+encodeURIComponent(f.name),{cache:'no-store'}).then(r=>r.text())"
".then(t=>{fetch('/files',{cache:'no-store'}).then(r=>r.json()).then(j=>{"
"gFiles=(j.files||[]).slice().sort((a,b)=>a.name<b.name?1:-1);"
"camLoad();if(!gFiles.length){vClose();return;}if(keep>=gFiles.length)keep=gFiles.length-1;"
"camView(keep);});});}"
"async function saveTts(){var k=document.getElementById('apikey').value,"
    "sp=document.getElementById('speaker').value,"
    "sr=document.getElementById('speed').value,pi=document.getElementById('pitch').value;"
    "cv=0;"
    "nm=document.getElementById('petname').value;"
    "try{var r=await fetch('/tts?apikey='+encodeURIComponent(k)+'&speaker='+encodeURIComponent(sp)"
    "+'&speed='+sr+'&pitch='+pi+'&chat='+cv+'&petname='+encodeURIComponent(nm),{cache:'no-store'});showStr(await r.text());"
    "setTimeout(function(){location.reload();},1200);}catch(e){showStr('保存失败: '+e.message);}}"
    "async function testTts(){try{var r=await fetch('/tts_test',{cache:'no-store'});"
    "showStr(await r.text());}catch(e){showStr('试听失败: '+e.message);}}"
    "async function saveMind(){var p=document.getElementById('persona').value,"
    "m=document.getElementById('memory').value;"
    "try{var r=await fetch('/mind',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:'p='+encodeURIComponent(p)+'&m='+encodeURIComponent(m)});"
    "showStr(await r.text());}catch(e){showStr('保存失败: '+e.message);}}"
    "</script></body></html>";

// 文字写入 HTML 属性前做转义，避免引号/尖括号把页面弄坏
void EscapeHtml(const char* in, char* out, size_t out_len) {
    size_t j = 0;
    for (size_t i = 0; in != nullptr && in[i] != 0 && j + 6 < out_len; i++) {
        switch (in[i]) {
            case '&': memcpy(out + j, "&amp;", 5); j += 5; break;
            case '<': memcpy(out + j, "&lt;", 4); j += 4; break;
            case '>': memcpy(out + j, "&gt;", 4); j += 4; break;
            case '"': memcpy(out + j, "&quot;", 6); j += 6; break;
            case '\'': memcpy(out + j, "&#39;", 5); j += 5; break;
            default: out[j++] = in[i]; break;
        }
    }
    out[j] = 0;
}

const char* ConfigIp() {
    static std::string ip;
    ip = CurrentIp();
    return ip.c_str();
}

// 取 URL 查询参数并做百分号解码
bool QueryParam(httpd_req_t* req, const char* key, char* out, size_t out_len) {
    if (out_len == 0) {
        return false;
    }
    out[0] = 0;
    size_t qlen = httpd_req_get_url_query_len(req) + 1;
    if (qlen <= 1 || qlen > 256) {
        return false;
    }
    char q[256];
    if (httpd_req_get_url_query_str(req, q, qlen) != ESP_OK) {
        return false;
    }
    char val[200] = {0};
    if (httpd_query_key_value(q, key, val, sizeof(val)) != ESP_OK) {
        return false;
    }
    size_t j = 0;
    for (size_t i = 0; val[i] != 0 && j + 1 < out_len; i++) {
        if (val[i] == '%' && val[i + 1] != 0 && val[i + 2] != 0) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex(val[i + 1]);
            int lo = hex(val[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char ch = static_cast<unsigned char>((hi << 4) | lo);
                // UTF-8 多字节原样写入
                out[j++] = static_cast<char>(ch);
                i += 2;
                continue;
            }
        }
        out[j++] = (val[i] == '+') ? ' ' : val[i];
    }
    out[j] = 0;
    return true;
}

// ---------- 人设 / 记忆（存在板子的 NVS 里） ----------
const char* kMindNs = "petmind";

void MindLoad(char* persona, size_t pn, char* memory, size_t mn) {
    persona[0] = 0;
    memory[0] = 0;
    nvs_handle_t h = 0;
    if (nvs_open(kMindNs, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = pn;
    nvs_get_str(h, "persona", persona, &len);
    len = mn;
    nvs_get_str(h, "memory", memory, &len);
    nvs_close(h);
}

void MindSave(const char* persona, const char* memory) {
    nvs_handle_t h = 0;
    if (nvs_open(kMindNs, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, "persona", persona);
    nvs_set_str(h, "memory", memory);
    nvs_commit(h);
    nvs_close(h);
}

void UrlDecode(const char* src, char* out, size_t out_len) {
    size_t j = 0;
    for (size_t i = 0; src[i] != 0 && j + 1 < out_len; i++) {
        if (src[i] == '%' && src[i + 1] != 0 && src[i + 2] != 0) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex(src[i + 1]);
            int lo = hex(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[j++] = static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out[j++] = (src[i] == '+') ? ' ' : src[i];
    }
    out[j] = 0;
}

// 从 x-www-form-urlencoded 串里取某个字段（够长，给人设/记忆用）
void FormField(const char* body, const char* key, char* out, size_t out_len) {
    out[0] = 0;
    std::string pat = std::string(key) + "=";
    const char* p = strstr(body, pat.c_str());
    if (p == nullptr) {
        return;
    }
    if (p != body && *(p - 1) != '&') {
        return;
    }
    p += pat.size();
    const char* e = strchr(p, '&');
    std::string raw = e ? std::string(p, e - p) : std::string(p);
    UrlDecode(raw.c_str(), out, out_len);
}

esp_err_t HttpTts(httpd_req_t* req) {
    char v[160];
    PetTtsCfg cfg;
    PetTtsGet(&cfg);
    if (QueryParam(req, "apikey", v, sizeof(v)) && v[0] != 0) {
        snprintf(cfg.apikey, sizeof(cfg.apikey), "%.63s", v);
    }
    if (QueryParam(req, "speaker", v, sizeof(v)) && v[0] != 0) {
        snprintf(cfg.speaker, sizeof(cfg.speaker), "%.79s", v);
    }
    if (QueryParam(req, "speed", v, sizeof(v))) {
        int sr = std::atoi(v);
        cfg.speed = (sr >= -50 && sr <= 100) ? sr : 0;
    }
    if (QueryParam(req, "pitch", v, sizeof(v))) {
        int pi = std::atoi(v);
        cfg.pitch = (pi >= -12 && pi <= 12) ? pi : 0;
    }
    PetTtsSet(cfg);
    if (QueryParam(req, "chat", v, sizeof(v))) {
        PetTtsSetChatVoice(std::atoi(v) != 0);
    }
    if (QueryParam(req, "petname", v, sizeof(v)) && v[0] != 0) {
        snprintf(g_pet_name, sizeof(g_pet_name), "%.23s", v);
        nvs_handle_t nh = 0;
        NvsCfgOpen(true, &nh);
        if (nh != 0) {
            nvs_set_str(nh, "petname", g_pet_name);
            nvs_commit(nh);
            nvs_close(nh);
        }
    }
    ESP_LOGI(TAG, "http /tts speaker=%s speed=%d pitch=%d", cfg.speaker, cfg.speed, cfg.pitch);
    char r[200];
    snprintf(r, sizeof(r), "已保存: %.40s 语速%d 音调%d", cfg.speaker, cfg.speed, cfg.pitch);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, r, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HttpTtsTest(httpd_req_t* req) {
    ESP_LOGI(TAG, "http /tts_test");
    PetTtsTest();
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, "试听已发送，若没声音请检查 AppID/Token/音色ID", HTTPD_RESP_USE_STRLEN);
}

// ======================= 摄像头 / TF 卡 / 拍照保存 =======================
static const char* kSdRoot = "/sdcard";
static const char* kSdDir = "/sdcard/DCIM";
static bool g_sd_ok = false;
static lv_obj_t* g_photo_img = nullptr;
static lv_image_dsc_t g_photo_dsc = {};
static uint8_t* g_photo_rgb = nullptr;
static size_t g_photo_rgb_len = 0;
static uint32_t g_photo_w = 0, g_photo_h = 0;
static int g_photo_hide = 0;
static int64_t g_photo_hide_at = 0;
static std::vector<uint8_t> g_photo_pending;
static volatile bool g_photo_pending_flag = false;

static bool SdMount() {
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = GPIO_NUM_11;
    slot.cmd = GPIO_NUM_10;
    slot.d0 = GPIO_NUM_9;
    slot.width = 1;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_vfs_fat_mount_config_t mcfg = {};
    mcfg.format_if_mount_failed = false;
    mcfg.max_files = 6;
    mcfg.allocation_unit_size = 32 * 1024;
    sdmmc_card_t* card = nullptr;
    esp_err_t err = esp_vfs_fat_sdmmc_mount(kSdRoot, &host, &slot, &mcfg, &card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD mount failed: %s", esp_err_to_name(err));
        g_sd_ok = false;
        return false;
    }
    g_sd_ok = true;
    mkdir(kSdDir, 0777);
    ESP_LOGI(TAG, "SD mounted: %s capacity=%lluMB", card->cid.name,
             (unsigned long long)((uint64_t)card->csd.capacity * card->csd.sector_size / 1048576));
    return true;
}

static bool SdSpace(uint64_t* used, uint64_t* total) {
    if (!g_sd_ok) {
        return false;
    }
    uint64_t tot = 0, fre = 0;
    if (esp_vfs_fat_info(kSdRoot, &tot, &fre) != ESP_OK || tot == 0) {
        return false;
    }
    if (total) *total = tot;
    if (used) *used = tot - fre;
    return true;
}

static std::string PhotoFileName() {
    time_t now = time(nullptr);
    char buf[64];
    if (now > 1600000000) {
        struct tm tmv;
        localtime_r(&now, &tmv);
        snprintf(buf, sizeof(buf), "IMG_%04d%02d%02d_%02d%02d%02d.jpg", tmv.tm_year + 1900,
                 tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    } else {
        static int seq = 0;
        snprintf(buf, sizeof(buf), "IMG_%06d.jpg", ++seq);
    }
    return std::string(buf);
}

static bool SaveJpegToSd(const std::vector<uint8_t>& jpg, std::string* name_out) {
    if (!g_sd_ok || jpg.empty()) {
        return false;
    }
    std::string name = PhotoFileName();
    std::string path = std::string(kSdDir) + "/" + name;
    FILE* f = fopen(path.c_str(), "wb");
    if (f == nullptr) {
        ESP_LOGW(TAG, "open %s failed", path.c_str());
        return false;
    }
    size_t wr = fwrite(jpg.data(), 1, jpg.size(), f);
    fclose(f);
    if (wr != jpg.size()) {
        ESP_LOGW(TAG, "write %s short: %u/%u", path.c_str(), (unsigned)wr, (unsigned)jpg.size());
        return false;
    }
    if (name_out) *name_out = name;
    ESP_LOGI(TAG, "photo saved: %s (%u bytes)", name.c_str(), (unsigned)jpg.size());
    return true;
}

static volatile bool g_photo_keep = false;

static void ShowPhotoOnScreen(const std::vector<uint8_t>& jpg) {
    uint8_t* rgb = nullptr;
    size_t len = 0, w = 0, h = 0, stride = 0;
    if (jpeg_to_image(jpg.data(), jpg.size(), &rgb, &len, &w, &h, &stride) != ESP_OK ||
        rgb == nullptr) {
        ESP_LOGW(TAG, "photo decode failed");
        return;
    }
    if (g_photo_rgb != nullptr) {
        heap_caps_free(g_photo_rgb);
        g_photo_rgb = nullptr;
    }
    g_photo_rgb = rgb;
    g_photo_rgb_len = len;
    g_photo_w = (uint32_t)w;
    g_photo_h = (uint32_t)h;
    if (g_photo_img == nullptr) {
        g_photo_img = lv_image_create(lv_layer_top());
        lv_obj_set_style_bg_color(g_photo_img, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(g_photo_img, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(g_photo_img, 0, 0);
        lv_obj_set_style_pad_all(g_photo_img, 0, 0);
    }
    g_photo_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    g_photo_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    g_photo_dsc.header.w = (uint16_t)w;
    g_photo_dsc.header.h = (uint16_t)h;
    g_photo_dsc.header.stride = (uint16_t)(stride ? stride : (w * 2));
    g_photo_dsc.data = rgb;
    g_photo_dsc.data_size = (uint32_t)len;
    lv_image_set_src(g_photo_img, &g_photo_dsc);
    int scale = (int)(256 * 300 / (h ? h : 480));
    if (scale > 256) scale = 256;
    if (scale < 32) scale = 32;
    lv_image_set_scale(g_photo_img, scale);
    lv_obj_center(g_photo_img);
    lv_obj_remove_flag(g_photo_img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_photo_img);
    g_photo_hide_at = g_photo_keep ? 0 : (esp_timer_get_time() + 6000000);
    ESP_LOGI(TAG, "photo shown %ux%u", (unsigned)w, (unsigned)h);
}

static void RequestShowPhoto(const std::vector<uint8_t>& jpg) {
    g_photo_pending = jpg;
    g_photo_pending_flag = true;
}

static void CamTick() {
    if (g_photo_pending_flag) {
        g_photo_pending_flag = false;
        ShowPhotoOnScreen(g_photo_pending);
        g_photo_pending.clear();
    }
    if (g_photo_hide_at != 0 && esp_timer_get_time() > g_photo_hide_at) {
        g_photo_hide_at = 0;
        if (g_photo_img != nullptr) {
            lv_obj_add_flag(g_photo_img, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

// 存储策略：过半提醒，第 3 次提醒后自动覆盖最旧的
static void DeleteOldestPhotos(int keep_free_percent) {
    DIR* d = opendir(kSdDir);
    if (d == nullptr) return;
    std::vector<std::string> names;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        names.push_back(e->d_name);
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (size_t i = 0; i < names.size(); i++) {
        uint64_t used = 0, total = 0;
        if (!SdSpace(&used, &total)) break;
        if (used * 100 < total * (uint64_t)keep_free_percent) break;
        std::string path = std::string(kSdDir) + "/" + names[i];
        if (remove(path.c_str()) == 0) {
            ESP_LOGW(TAG, "auto delete %s", path.c_str());
        }
    }
}

static void StoragePolicy() {
    uint64_t used = 0, total = 0;
    if (!SdSpace(&used, &total)) return;
    if (used * 2 < total) return;
    nvs_handle_t h;
    if (nvs_open("petcam", NVS_READWRITE, &h) != ESP_OK) return;
    uint8_t cnt = 0;
    uint32_t day = 0;
    nvs_get_u8(h, "rc", &cnt);
    nvs_get_u32(h, "rd", &day);
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    uint32_t today = (uint32_t)(tmv.tm_year + 1900) * 10000u + (uint32_t)(tmv.tm_mon + 1) * 100u +
                     (uint32_t)tmv.tm_mday;
    if (cnt >= 3) {
        DeleteOldestPhotos(40);
        ShowBubble("空间不够啦，我先帮你删掉最老的照片，喵…");
        cnt = 0;
        nvs_set_u8(h, "rc", cnt);
        nvs_set_u32(h, "rd", today);
        nvs_commit(h);
        nvs_close(h);
        return;
    }
    if (day != today) {
        cnt++;
        char msg[80];
        snprintf(msg, sizeof(msg), "TF卡用了一半啦，清理一下？第%d次提醒喵…", (int)cnt);
        ShowBubble(msg);
        nvs_set_u8(h, "rc", cnt);
        nvs_set_u32(h, "rd", today);
        nvs_commit(h);
        ESP_LOGW(TAG, "storage warning %d, used=%llu/%llu", (int)cnt, (unsigned long long)used,
                 (unsigned long long)total);
    }
    nvs_close(h);
}

static SemaphoreHandle_t g_cap_mu = nullptr;

static bool CaptureToVector(std::vector<uint8_t>& jpg) {
    auto cam = Board::GetInstance().GetCamera();
    if (cam == nullptr) return false;
    // 单帧快速路径（div=1 全分辨率、不等 3 帧队），失败再退回老接口，最多两轮
    for (int attempt = 0; attempt < 2; attempt++) {
        bool ok = false;
        if (g_cap_mu && xSemaphoreTake(g_cap_mu, pdMS_TO_TICKS(8000)) == pdTRUE) {
            ok = cam->CaptureVideoFrame(jpg, 1, 80);
            if (!ok || jpg.empty()) ok = cam->CaptureJpeg(jpg);
            xSemaphoreGive(g_cap_mu);
        }
        if (ok && !jpg.empty()) return true;
        ESP_LOGW(TAG, "CaptureToVector attempt %d failed", attempt + 1);
        vTaskDelay(pdMS_TO_TICKS(80));
    }
    return false;
}

static std::string SafeName(const char* in) {
    std::string n = in ? in : "";
    if (n.find('/') != std::string::npos || n.find("\\") != std::string::npos ||
        n.find("..") != std::string::npos) {
        return std::string();
    }
    return n;
}

static void LogMem(const char* tag) {
    ESP_LOGW(TAG, "%s psram_free=%u internal_free=%u", tag,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

// 缩略图小 JPEG（约 5KB），生成后调用方负责落盘缓存
static std::vector<uint8_t> BuildThumb(const std::string& n) {
    std::vector<uint8_t> out;
    std::string path = std::string(kSdDir) + "/" + n;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return out;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 3000000) {
        fclose(f);
        return out;
    }
    std::vector<uint8_t> jp((size_t)sz);
    if (fread(jp.data(), 1, (size_t)sz, f) != (size_t)sz) {
        fclose(f);
        return out;
    }
    fclose(f);

    uint8_t* rgb = nullptr;
    size_t rlen = 0, w = 0, h = 0, stride = 0;
    if (jpeg_to_image(jp.data(), jp.size(), &rgb, &rlen, &w, &h, &stride) != ESP_OK || rgb == nullptr ||
        w == 0 || h == 0) {
        if (rgb) heap_caps_free(rgb);
        ESP_LOGW(TAG, "thumb decode fail %s", n.c_str());
        return out;
    }
    int tw = 200;
    if ((int)w < tw) tw = (int)w;
    int th = (int)((float)h * tw / (float)w);
    if (th < 1) th = 1;
    uint16_t* small = (uint16_t*)heap_caps_malloc((size_t)tw * th * 2, MALLOC_CAP_SPIRAM);
    if (small == nullptr) {
        heap_caps_free(rgb);
        return out;
    }
    for (int y = 0; y < th; y++) {
        size_t sy = (size_t)y * (size_t)h / (size_t)th;
        const uint16_t* row = (const uint16_t*)(rgb + sy * stride);
        for (int x = 0; x < tw; x++) {
            size_t sx = (size_t)x * w / (size_t)tw;
            small[y * tw + x] = row[sx];
        }
    }
    heap_caps_free(rgb);

    uint8_t* oj = nullptr;
    size_t ol = 0;
    bool okj = image_to_jpeg((uint8_t*)small, (size_t)tw * th * 2, (uint16_t)tw, (uint16_t)th,
                             V4L2_PIX_FMT_RGB565, 60, &oj, &ol);
    heap_caps_free(small);
    if (!okj || oj == nullptr || ol == 0) {
        if (oj) heap_caps_free(oj);
        return out;
    }
    out.assign(oj, oj + ol);
    heap_caps_free(oj);
    return out;
}

// ---------------- 视频录制（MJPEG -> AVI） ----------------
struct RecState {
    FILE* f = nullptr;
    FILE* idx = nullptr;
    std::string name;
    int frames = 0;
    int fps = 4;
    uint32_t t_start = 0;
    uint32_t movi_bytes = 0;
    bool show = false;  // 仅语音“拍视频”时在板屏做取景器
};
static RecState g_rec;
static volatile bool g_rec_active = false;
static volatile uint32_t g_rec_frames = 0;

static void Put32(uint8_t*& p, uint32_t v) { memcpy(p, &v, 4); p += 4; }
static void Put16(uint8_t*& p, uint16_t v) { memcpy(p, &v, 2); p += 2; }
static void PutCC(uint8_t*& p, const char* cc) { memcpy(p, cc, 4); p += 4; }

static std::string VideoFileName() {
    time_t now = time(nullptr);
    char nm[40];
    if (now > 1600000000) {
        struct tm tmv;
        localtime_r(&now, &tmv);
        snprintf(nm, sizeof(nm), "VID_%04d%02d%02d_%02d%02d%02d.avi", tmv.tm_year + 1900,
                 tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    } else {
        static int seq = 1;
        snprintf(nm, sizeof(nm), "VID_%06d.avi", seq++);
    }
    return std::string(nm);
}

// 224 字节头部（宽高先用占位，停止时回填）
static void WriteAviHeader(FILE* f, int w, int h, int fps) {
    uint8_t hdr[224];
    memset(hdr, 0, sizeof(hdr));
    uint8_t* p = hdr;
    PutCC(p, "RIFF"); Put32(p, 0); PutCC(p, "AVI ");
    PutCC(p, "LIST"); Put32(p, 192); PutCC(p, "hdrl");
    PutCC(p, "avih"); Put32(p, 56);
    Put32(p, (uint32_t)(1000000 / (fps > 0 ? fps : 4)));  // dwMicroSecPerFrame
    Put32(p, 0); Put32(p, 0); Put32(p, 0x10);             // flags AVIF_HASINDEX
    Put32(p, 0);                                          // dwTotalFrames (回填)
    Put32(p, 0); Put32(p, 1); Put32(p, 0);
    Put32(p, (uint32_t)w); Put32(p, (uint32_t)h);
    Put32(p, 0); Put32(p, 0); Put32(p, 0); Put32(p, 0);
    PutCC(p, "LIST"); Put32(p, 116); PutCC(p, "strl");
    PutCC(p, "strh"); Put32(p, 56);
    PutCC(p, "vids"); PutCC(p, "MJPG");
    Put32(p, 0); Put16(p, 0); Put16(p, 0); Put32(p, 0);
    Put32(p, 1); Put32(p, (uint32_t)fps); Put32(p, 0);
    Put32(p, 0);                                          // dwLength (回填)
    Put32(p, 0); Put32(p, 0xFFFFFFFFu); Put32(p, 0);
    Put16(p, 0); Put16(p, 0); Put16(p, (uint16_t)w); Put16(p, (uint16_t)h);
    PutCC(p, "strf"); Put32(p, 40);
    Put32(p, 40); Put32(p, (uint32_t)w); Put32(p, (uint32_t)h);
    Put16(p, 1); Put16(p, 24);
    PutCC(p, "MJPG"); Put32(p, 0);
    Put32(p, 0); Put32(p, 0); Put32(p, 0); Put32(p, 0);
    PutCC(p, "LIST"); Put32(p, 0); PutCC(p, "movi");
    fwrite(hdr, 1, sizeof(hdr), f);
}

static std::vector<uint32_t> g_rec_idx;  // 录制中的帧索引(rel,size 交错)，收尾时一次性写 idx1
static uint32_t g_rec_limit_ms = 60000;  // 录像最长时长，到点自动收尾，防止忘了停
static volatile bool g_rec_auto_done = false;
static std::string g_rec_final_name;
static int g_rec_final_frames = 0;
static uint32_t g_rec_final_bytes = 0;
static uint32_t g_rec_final_ms = 0;

static bool RecBegin(bool show, int limit_ms = 60000) {
    if (g_rec_active || !g_sd_ok) return false;
    std::string n = VideoFileName();
    std::string path = std::string(kSdDir) + "/" + n;
    FILE* f = fopen(path.c_str(), "wb");
    if (f == nullptr) return false;
    WriteAviHeader(f, 480, 320, 4);
    // 索引只放内存，录制中不再同时写两个文件（少一半 SD 小写，慢卡上差别很大）
    g_rec_idx.clear();
    g_rec.f = f;
    g_rec.idx = nullptr;
    g_rec.name = n;
    g_rec.frames = 0;
    g_rec.fps = 4;
    g_rec.movi_bytes = 0;
    g_rec.t_start = (uint32_t)(esp_timer_get_time() / 1000);
    g_rec.show = show;
    g_rec_limit_ms = (limit_ms > 0) ? (uint32_t)limit_ms : 0;
    g_rec_auto_done = false;
    g_rec_final_frames = 0;
    g_rec_final_bytes = 0;
    g_rec_final_ms = 0;
    g_rec_active = true;
    ESP_LOGI(TAG, "rec start %s limit=%ums", n.c_str(), (unsigned)g_rec_limit_ms);
    return true;
}

static int g_rec_div = 1;  // 录像降采样倍数，按实测耗时自适应（先全分辨率，来不及才降）

static bool CaptureVideoFrame(std::vector<uint8_t>& jpg, int div) {
    auto cam = Board::GetInstance().GetCamera();
    if (cam == nullptr) return false;
    bool ok = false;
    if (g_cap_mu && xSemaphoreTake(g_cap_mu, pdMS_TO_TICKS(4000)) == pdTRUE) {
        ok = cam->CaptureVideoFrame(jpg, div, 55);
        xSemaphoreGive(g_cap_mu);
    }
    return ok;
}

static void RecWriteFrame(const std::vector<uint8_t>& jpg) {
    if (g_rec.f == nullptr) return;
    long cpos = ftell(g_rec.f);
    uint32_t sz = (uint32_t)jpg.size();
    // chunk 头 + 数据 + 奇偶补齐合并成一次 fwrite，尽量少触发 FAT 更新
    static std::vector<uint8_t> buf;
    buf.resize(9 + sz);
    memcpy(buf.data(), "00dc", 4);
    memcpy(buf.data() + 4, &sz, 4);
    if (sz) memcpy(buf.data() + 8, jpg.data(), sz);
    uint32_t n = 8 + sz;
    if (sz & 1) {
        buf[n] = 0;
        n++;
    }
    fwrite(buf.data(), 1, n, g_rec.f);
    // idx 只记内存，收尾时一次性追加 idx1
    g_rec_idx.push_back((uint32_t)(cpos - 220));
    g_rec_idx.push_back(sz);
    g_rec.frames++;
    g_rec.movi_bytes += n;
}

static bool RecEnd(std::string* out_name, int* out_frames, uint32_t* out_bytes);

static void RecTask(void*) {
    const int kPeriodMs = 45;  // 目标 ~20fps（QVGA 25fps 模式下有富余）
    int fails = 0;
    int warm_skip = 2;  // 启动瞬间 AEC/AWB 未收敛，前 2 帧丢掉不写，避免首帧色差
    while (g_rec_active) {
        if (g_rec_limit_ms > 0) {
            uint32_t el = (uint32_t)(esp_timer_get_time() / 1000) - g_rec.t_start;
            if (el >= g_rec_limit_ms) {
                ESP_LOGW(TAG, "rec reach limit %ums, auto stop", (unsigned)g_rec_limit_ms);
                break;
            }
        }
        uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
        std::vector<uint8_t> jpg;
        if (!CaptureVideoFrame(jpg, g_rec_div) || jpg.empty() || jpg.size() > 400000) {
            fails++;
            if (fails >= 12) {  // 连续取帧失败，别再无限空转抢占摄像头
                ESP_LOGE(TAG, "rec capture failed %d times, auto stop", fails);
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(60));
            continue;
        }
        fails = 0;
        if (warm_skip > 0) {
            warm_skip--;
            ESP_LOGI(TAG, "rec warmup frame dropped (%d left)", warm_skip);
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        uint32_t cap_ms = (uint32_t)(esp_timer_get_time() / 1000) - t0;
        uint32_t tw = (uint32_t)(esp_timer_get_time() / 1000);
        RecWriteFrame(jpg);
        uint32_t wr_ms = (uint32_t)(esp_timer_get_time() / 1000) - tw;
        g_cam_stats.wr_ms = (int)wr_ms;
        g_rec_frames = (uint32_t)g_rec.frames;
        // 自适应只看采集+编码耗时（写卡慢不该被算成"帧慢"而降分辨率）
        if (cap_ms > 130 && g_rec_div < 4) {
            g_rec_div++;
        } else if (cap_ms < 55 && g_rec_div > 1) {
            g_rec_div--;
        }
        if (g_rec.frames <= 8 || (g_rec.frames % 5) == 0) {
            ESP_LOGI(TAG,
                     "rec f=%d div=%d cap=%ums(raw=%ums enc=%ums) wr=%ums %uB fmt=0x%08x",
                     g_rec.frames, g_rec_div, (unsigned)cap_ms, (unsigned)g_cam_stats.raw_ms,
                     (unsigned)g_cam_stats.enc_ms, (unsigned)wr_ms, (unsigned)jpg.size(),
                     (unsigned)g_cam_stats.fmt);
        }
        uint32_t spent = (uint32_t)(esp_timer_get_time() / 1000) - t0;
        if (spent < (uint32_t)kPeriodMs) {
            vTaskDelay(pdMS_TO_TICKS(kPeriodMs - spent));
        } else {
            vTaskDelay(1);
        }
    }
    bool self_stop = g_rec_active;  // 还是 active 说明是我们自己到点/失败退出的
    if (self_stop) {
        g_rec_final_frames = g_rec.frames;
        g_rec_final_bytes = (uint32_t)g_rec.movi_bytes;
        g_rec_final_ms =
            (uint32_t)(esp_timer_get_time() / 1000) - g_rec.t_start;
        std::string name;
        int frames = 0;
        uint32_t bytes = 0;
        RecEnd(&name, &frames, &bytes);
        g_rec_final_name = name;
        g_rec_final_frames = frames;
        g_rec_final_bytes = bytes;
        g_rec_auto_done = true;
    }
    vTaskDelete(nullptr);
}

static bool RecEnd(std::string* out_name, int* out_frames, uint32_t* out_bytes) {
    if (!g_rec_active) return false;
    g_rec_active = false;
    vTaskDelay(pdMS_TO_TICKS(700));  // 等录制任务收尾
    g_photo_keep = false;
    g_photo_hide_at = esp_timer_get_time() + 1000;  // 下一 tick 把画面收掉
    g_rec.show = false;
    if (g_rec.f) {
        fclose(g_rec.f);
        g_rec.f = nullptr;
    }
    if (g_rec.idx) {
        fclose(g_rec.idx);
        g_rec.idx = nullptr;
    }
    std::string path = std::string(kSdDir) + "/" + g_rec.name;
    // 计算实际帧率
    uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000) - g_rec.t_start;
    int fps = g_rec.fps;
    if (g_rec.frames > 0 && ms > 200) {
        fps = (int)((g_rec.frames * 1000ull) / ms);
        if (fps < 1) fps = 1;
        if (fps > 30) fps = 30;
    }
    // 追加 idx1
    long total = 0;
    FILE* f = fopen(path.c_str(), "r+b");
    if (f != nullptr) {
        fseek(f, 0, SEEK_END);
        long endpos = ftell(f);
        // idx1 直接从内存索引生成
        uint32_t nent = (uint32_t)(g_rec_idx.size() / 2);
        std::vector<uint8_t> entries;
        entries.reserve((size_t)nent * 16);
        for (uint32_t i = 0; i < nent; i++) {
            uint32_t rel = g_rec_idx[i * 2];
            uint32_t sz = g_rec_idx[i * 2 + 1];
            uint8_t e[16];
            memcpy(e, "00dc", 4);
            uint32_t fl = 0x10;
            memcpy(e + 4, &fl, 4);
            memcpy(e + 8, &rel, 4);
            memcpy(e + 12, &sz, 4);
            entries.insert(entries.end(), e, e + 16);
        }
        g_rec_idx.clear();
        remove((path + ".idx").c_str());
        fseek(f, endpos, SEEK_SET);
        uint8_t ch[8];
        memcpy(ch, "idx1", 4);
        uint32_t isz = nent * 16;
        memcpy(ch + 4, &isz, 4);
        fwrite(ch, 1, 8, f);
        if (nent) fwrite(entries.data(), 1, entries.size(), f);
        total = endpos + 8 + (long)isz;
        // 回填头
        uint32_t riffsz = (uint32_t)(total - 8);
        fseek(f, 4, SEEK_SET);
        fwrite(&riffsz, 4, 1, f);
        uint32_t frames = (uint32_t)nent;
        fseek(f, 48, SEEK_SET);  // avih.dwTotalFrames
        fwrite(&frames, 4, 1, f);
        uint32_t usec = (uint32_t)(1000000 / (fps > 0 ? fps : 4));
        fseek(f, 32, SEEK_SET);  // avih.dwMicroSecPerFrame
        fwrite(&usec, 4, 1, f);
        fseek(f, 140, SEEK_SET);  // strh.dwLength
        fwrite(&frames, 4, 1, f);
        fseek(f, 132, SEEK_SET);  // strh.dwRate
        uint32_t rate = (uint32_t)fps;
        fwrite(&rate, 4, 1, f);
        uint32_t movi = (uint32_t)(endpos - 220);
        fseek(f, 216, SEEK_SET);  // LIST movi size
        fwrite(&movi, 4, 1, f);
        fclose(f);
    }
    if (out_name) *out_name = g_rec.name;
    if (out_frames) *out_frames = g_rec.frames;
    if (out_bytes) *out_bytes = (uint32_t)total;
    ESP_LOGI(TAG, "rec stop %s frames=%d fps=%d bytes=%u", g_rec.name.c_str(), g_rec.frames, fps,
             (unsigned)total);
    return g_rec.frames > 0;
}

static void SaveThumbCache(const std::string& n, const std::vector<uint8_t>& t) {
    if (t.empty()) return;
    mkdir((std::string(kSdDir) + "/.thumbs").c_str(), 0777);
    std::string cache = std::string(kSdDir) + "/.thumbs/" + n + ".t";
    FILE* wf = fopen(cache.c_str(), "wb");
    if (wf != nullptr) {
        fwrite(t.data(), 1, t.size(), wf);
        fclose(wf);
    }
}

// 单张取图：手机点一下才抓一张，平时摄像头完全空闲
// 机械臂单轴调试：/arm?ch=0&a=90
esp_err_t HttpArm(httpd_req_t* req) {
    char chs[8] = {0};
    char as[8] = {0};
    QueryParam(req, "ch", chs, sizeof(chs));
    QueryParam(req, "a", as, sizeof(as));
    int ch = chs[0] ? atoi(chs) : -1;
    int a = as[0] ? atoi(as) : 90;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (ch < 0 || ch > 15) {
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad ch\"}");
    }
    if (a < 0) a = 0;
    if (a > 180) a = 180;
    PcaSetAngle(ch, static_cast<float>(a));
    char out[96];
    snprintf(out, sizeof(out), "{\"ok\":true,\"ch\":%d,\"angle\":%d}", ch, a);
    ESP_LOGI(TAG, "arm ch=%d angle=%d", ch, a);
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpPhoto(httpd_req_t* req) {
    std::vector<uint8_t> jpg;
    if (!CaptureToVector(jpg) || jpg.empty()) {
        LogMem("photo fail");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "capture failed");
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    return httpd_resp_send(req, reinterpret_cast<const char*>(jpg.data()), jpg.size());
}

// 缩略图：命中缓存就直接发文件，没命中才现算并落盘
esp_err_t HttpThumb(httpd_req_t* req) {
    char name[128] = {0};
    QueryParam(req, "f", name, sizeof(name));
    std::string n = SafeName(name);
    if (n.empty()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_OK;
    }
    std::string cache = std::string(kSdDir) + "/.thumbs/" + n + ".t";
    FILE* cf = fopen(cache.c_str(), "rb");
    if (cf != nullptr) {
        fseek(cf, 0, SEEK_END);
        long csz = ftell(cf);
        fseek(cf, 0, SEEK_SET);
        if (csz > 0 && csz < 200000) {
            static std::vector<uint8_t> cbuf;
            cbuf.resize((size_t)csz);
            if (fread(cbuf.data(), 1, (size_t)csz, cf) == (size_t)csz) {
                fclose(cf);
                httpd_resp_set_type(req, "image/jpeg");
                httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
                return httpd_resp_send(req, (const char*)cbuf.data(), cbuf.size());
            }
        }
        fclose(cf);
    }
    std::vector<uint8_t> t = BuildThumb(n);
    if (t.empty()) {
        // 兜底：缩略图生不出来就把原图发过去
        std::string path = std::string(kSdDir) + "/" + n;
        FILE* f = fopen(path.c_str(), "rb");
        if (f == nullptr) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no file");
            return ESP_OK;
        }
        static std::vector<uint8_t> big;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        big.resize((size_t)sz);
        size_t rd = fread(big.data(), 1, (size_t)sz, f);
        fclose(f);
        if (rd != (size_t)sz) {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "read failed");
            return ESP_OK;
        }
        httpd_resp_set_type(req, "image/jpeg");
        return httpd_resp_send(req, (const char*)big.data(), big.size());
    }
    SaveThumbCache(n, t);
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    return httpd_resp_send(req, (const char*)t.data(), t.size());
}

esp_err_t HttpRecStart(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (g_rec_active) return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"already recording\"}");
    if (!g_sd_ok) return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no tf card\"}");
    if (!RecBegin(false)) return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"start failed\"}");
    // 手机录像全程不碰板屏：若之前残留着取景照片，这里顺手收起
    g_photo_keep = false;
    g_photo_hide_at = esp_timer_get_time() + 1000;
    xTaskCreate(RecTask, "rec", 8192, nullptr, 4, nullptr);
    char out[160];
    snprintf(out, sizeof(out), "{\"ok\":true,\"file\":\"%s\"}", g_rec.name.c_str());
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpRecStop(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    std::string name;
    int frames = 0;
    uint32_t bytes = 0;
    bool ok = RecEnd(&name, &frames, &bytes);
    char out[200];
    snprintf(out, sizeof(out), "{\"ok\":%s,\"file\":\"%s\",\"frames\":%d,\"bytes\":%u}",
             ok ? "true" : "false", name.c_str(), frames, (unsigned)bytes);
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpAvInfo(httpd_req_t* req) {
    char name[128] = {0};
    QueryParam(req, "f", name, sizeof(name));
    std::string n = SafeName(name);
    httpd_resp_set_type(req, "application/json");
    if (n.empty() || n.find(".avi") == std::string::npos) {
        return httpd_resp_sendstr(req, "{\"ok\":false}");
    }
    std::string path = std::string(kSdDir) + "/" + n;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return httpd_resp_sendstr(req, "{\"ok\":false}");
    uint32_t frames = 0, usec = 8000, total = 0;
    fseek(f, 32, SEEK_SET);
    fread(&usec, 4, 1, f);
    fseek(f, 48, SEEK_SET);
    fread(&frames, 4, 1, f);
    fseek(f, 0, SEEK_END);
    total = (uint32_t)ftell(f);
    if (frames == 0) {  // 扫 chunk 数帧，兜住头部没回填好的文件
        uint32_t p = 224;
        uint8_t cc[4];
        uint32_t cs = 0;
        while (p + 8 <= total) {
            fseek(f, p, SEEK_SET);
            if (fread(cc, 1, 4, f) != 4) break;
            if (fread(&cs, 4, 1, f) != 1) break;
            if (memcmp(cc, "idx1", 4) == 0) break;
            if (memcmp(cc, "00dc", 4) == 0) frames++;
            p += 8 + cs + (cs & 1);
        }
    }
    fclose(f);
    int fps = usec > 0 ? (int)(1000000 / usec) : 4;
    if (fps < 1) fps = 1;
    if (fps > 30) fps = 30;
    char out[160];
    snprintf(out, sizeof(out), "{\"ok\":true,\"frames\":%u,\"fps\":%d,\"bytes\":%u}",
             (unsigned)frames, fps, (unsigned)total);
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpAvFrame(httpd_req_t* req) {
    char name[128] = {0};
    char ibuf[16] = {0};
    QueryParam(req, "f", name, sizeof(name));
    QueryParam(req, "i", ibuf, sizeof(ibuf));
    std::string n = SafeName(name);
    int want = atoi(ibuf);
    if (n.empty() || want < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad req");
        return ESP_OK;
    }
    std::string path = std::string(kSdDir) + "/" + n;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no file");
        return ESP_OK;
    }
    // 按 chunk 顺序扫描定位第 want 帧（不依赖 idx1，旧文件也能读）
    uint32_t total = 0;
    fseek(f, 0, SEEK_END);
    total = (uint32_t)ftell(f);
    uint32_t pos = 224;
    uint32_t seen = 0;
    uint8_t cc[4];
    uint32_t csz = 0;
    bool got = false;
    while (pos + 8 <= total) {
        fseek(f, pos, SEEK_SET);
        if (fread(cc, 1, 4, f) != 4) break;
        if (fread(&csz, 4, 1, f) != 1) break;
        if (memcmp(cc, "idx1", 4) == 0) break;
        if (memcmp(cc, "00dc", 4) == 0) {
            if (seen == (uint32_t)want) {
                got = true;
                break;
            }
            seen++;
        }
        pos += 8 + csz + (csz & 1);
    }
    if (!got) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no frame");
        return ESP_OK;
    }
    if (csz == 0 || csz > 400000) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "bad frame");
        return ESP_OK;
    }
    static std::vector<uint8_t> fb;
    fb.resize(csz);
    size_t rd = fread(fb.data(), 1, csz, f);
    fclose(f);
    if (rd != csz) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "short frame");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    return httpd_resp_send(req, (const char*)fb.data(), fb.size());
}

esp_err_t HttpPhotoSave(httpd_req_t* req) {
    std::vector<uint8_t> jpg;
    bool okcap = CaptureToVector(jpg) && !jpg.empty();
    if (!okcap) {
        LogMem("photosave fail");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_sendstr(req, "capture failed");
        return ESP_OK;
    }
    std::string name;
    bool saved = SaveJpegToSd(jpg, &name);
    if (saved && !name.empty()) {
        std::vector<uint8_t> t = BuildThumb(name);
        SaveThumbCache(name, t);
    }
    // 手机端拍照只存卡，不动板子屏幕；语音拍照才在屏幕上显示
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    char out[160];
    if (saved) {
        snprintf(out, sizeof(out), "{\"ok\":true,\"file\":\"%s\",\"size\":%u}", name.c_str(),
                 (unsigned)jpg.size());
    } else {
        snprintf(out, sizeof(out), "{\"ok\":false,\"error\":\"%s\"}",
                 g_sd_ok ? "write failed" : "no tf card");
    }
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpStream(httpd_req_t* req) {
    httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=frame");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    std::vector<uint8_t> jpg;
    for (int i = 0; i < 6; i++) {
        jpg.clear();
        if (!CaptureToVector(jpg)) break;
        char hdr[128];
        int hl = snprintf(hdr, sizeof(hdr),
                          "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                          (unsigned)jpg.size());
        if (httpd_resp_send_chunk(req, hdr, hl) != ESP_OK) break;
        if (httpd_resp_send_chunk(req, reinterpret_cast<const char*>(jpg.data()), jpg.size()) !=
            ESP_OK) {
            break;
        }
    }
    httpd_resp_send_chunk(req, nullptr, 0);
    return ESP_OK;
}

esp_err_t HttpFiles(httpd_req_t* req) {
    std::string js = "{\"sd\":";
    js += g_sd_ok ? "true" : "false";
    uint64_t used = 0, total = 0;
    if (SdSpace(&used, &total)) {
        char buf[96];
        snprintf(buf, sizeof(buf), ",\"used\":%llu,\"total\":%llu", (unsigned long long)used,
                 (unsigned long long)total);
        js += buf;
    }
    js += ",\"files\":[";
    DIR* d = opendir(kSdDir);
    bool first = true;
    if (d != nullptr) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_name[0] == '.') continue;
            if (strlen(e->d_name) > 4 && strcmp(e->d_name + strlen(e->d_name) - 4, ".idx") == 0) continue;
            std::string path = std::string(kSdDir) + "/" + e->d_name;
            struct stat st = {};
            if (stat(path.c_str(), &st) != 0) continue;
            char buf[512];
            const char* kind = (strstr(e->d_name, ".avi") || strstr(e->d_name, ".mp4") ||
                                strstr(e->d_name, ".mjpg"))
                                   ? "vid"
                                   : "img";
            if (strcmp(kind, "vid") == 0) {
                uint32_t fr = 0, usec = 0;
                FILE* vf = fopen(path.c_str(), "rb");
                if (vf != nullptr) {
                    fseek(vf, 32, SEEK_SET);
                    fread(&usec, 4, 1, vf);
                    fseek(vf, 48, SEEK_SET);
                    fread(&fr, 4, 1, vf);
                    fclose(vf);
                }
                if (usec == 0) usec = 250000;
                snprintf(buf, sizeof(buf),
                         "%s{\"name\":\"%s\",\"size\":%ld,\"kind\":\"%s\",\"frames\":%u,"
                         "\"dur\":%.1f}",
                         first ? "" : ",", e->d_name, (long)st.st_size, kind, (unsigned)fr,
                         fr * (double)usec / 1000000.0);
            } else {
                snprintf(buf, sizeof(buf), "%s{\"name\":\"%s\",\"size\":%ld,\"kind\":\"%s\"}",
                         first ? "" : ",", e->d_name, (long)st.st_size, kind);
            }
            js += buf;
            first = false;
        }
        closedir(d);
    }
    js += "]}";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, js.c_str());
}

esp_err_t HttpFileGet(httpd_req_t* req) {
    char name[128] = {0};
    QueryParam(req, "f", name, sizeof(name));
    std::string n = SafeName(name);
    if (n.empty()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_OK;
    }
    std::string path = std::string(kSdDir) + "/" + n;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no file");
        return ESP_OK;
    }
    bool is_vid = strstr(n.c_str(), ".avi") || strstr(n.c_str(), ".mp4") ||
                  strstr(n.c_str(), ".mjpg");
    const char* mime = "image/jpeg";
    if (is_vid) mime = strstr(n.c_str(), ".mp4") ? "video/mp4" : "video/x-msvideo";
    httpd_resp_set_type(req, mime);
    char dl[8] = {0};
    if (QueryParam(req, "dl", dl, sizeof(dl)) && dl[0] == '1') {
        std::string cd = "attachment; filename=\"" + n + "\"";
        httpd_resp_set_hdr(req, "Content-Disposition", cd.c_str());
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char buf[1024];
    size_t rd;
    while ((rd = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, rd) != ESP_OK) break;
    }
    fclose(f);
    httpd_resp_send_chunk(req, nullptr, 0);
    return ESP_OK;
}

esp_err_t HttpFileRen(httpd_req_t* req) {
    char name[128] = {0};
    char nn[128] = {0};
    QueryParam(req, "f", name, sizeof(name));
    QueryParam(req, "n", nn, sizeof(nn));
    std::string a = SafeName(name);
    std::string b = SafeName(nn);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    if (a.empty() || b.empty()) {
        return httpd_resp_sendstr(req, "bad name");
    }
    // 没写扩展名就沿用旧的
    if (b.find('.') == std::string::npos) {
        size_t dot = a.rfind('.');
        if (dot != std::string::npos) b += a.substr(dot);
    }
    std::string pa = std::string(kSdDir) + "/" + a;
    std::string pb = std::string(kSdDir) + "/" + b;
    struct stat st = {};
    if (stat(pb.c_str(), &st) == 0) {
        return httpd_resp_sendstr(req, "target exists");
    }
    int r = rename(pa.c_str(), pb.c_str());
    if (r != 0) return httpd_resp_sendstr(req, "rename failed");
    char out[160];
    snprintf(out, sizeof(out), "renamed to %s", b.c_str());
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpFileDel(httpd_req_t* req) {
    char name[128] = {0};
    QueryParam(req, "f", name, sizeof(name));
    std::string n = SafeName(name);
    if (n.empty()) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "bad name");
    }
    std::string path = std::string(kSdDir) + "/" + n;
    int r = remove(path.c_str());
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, r == 0 ? "deleted" : "delete failed");
}

static const char kCamHtml[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
    "<title>大肥鱼相机</title><style>body{background:#0b1220;color:#e8eef6;font-family:sans-serif;"
    "margin:0;padding:12px}h1{font-size:18px}img{width:100%;border-radius:10px;background:#000}"
    "button{background:#2d6cff;color:#fff;border:0;border-radius:9px;padding:9px 14px;font-size:15px;"
    "margin:6px 6px 6px 0}button.g{background:#1f3346}button.r{background:#c0392b}"
    ".f{display:flex;gap:8px;align-items:center;border-top:1px solid #223349;padding:6px 0;font-size:13px}"
    ".f a{color:#80deea}#msg{color:#ffd166;font-size:13px}</style></head><body>"
    "<h1>大肥鱼相机</h1><div id=msg></div>"
    "<img id=v src=\"/stream\">"
    "<div><button onclick=snap()>拍照并保存</button>"
    "<button class=g onclick=location.reload()>重开画面</button>"
    "<button class=g onclick=load()>刷新文件</button></div>"
    "<div id=list></div><script>"
    "function snap(){document.getElementById('msg').textContent='拍照中…';"
    "fetch('/photo/save',{cache:'no-store'}).then(r=>r.text()).then(t=>{"
    "document.getElementById('msg').textContent=t;load();});}"
    "function load(){fetch('/files',{cache:'no-store'}).then(r=>r.json()).then(j=>{"
    "var h='';var u=0,t=0;if(j.used)u=j.used/1048576;if(j.total)t=j.total/1048576;"
    "h+='<div class=f>TF:'+(j.sd?'已挂载':'未挂载')+' '+u.toFixed(0)+'/'+t.toFixed(0)+' MB</div>';"
    "(j.files||[]).slice().reverse().forEach(f=>{h+='<div class=f><a href=\"/file?f='+encodeURIComponent(f.name)+"
    "' target=_blank>'+f.name+'</a><span>'+(f.size/1024).toFixed(0)+'KB</span>"
    "<button class=r onclick=del('\\''+f.name+'\\'')>删</button></div>';});"
    "document.getElementById('list').innerHTML=h;});}"
    "function del(n){if(!confirm('删除 '+n+' ?'))return;"
    "fetch('/del?f='+encodeURIComponent(n),{cache:'no-store'}).then(r=>r.text()).then(()=>load());}"
    "var v=document.getElementById('v');"
    "setInterval(function(){v.src='/stream?t='+Date.now();},9000);"
    "load();</script></body></html>";

esp_err_t HttpCamPage(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kCamHtml, HTTPD_RESP_USE_STRLEN);
}

// 一个通配处理器接管所有扩展接口，避免超出 httpd 的 8 个槽位上限
// 唤醒/麦克风诊断：手机打开 http://板子IP/diag 看数字
esp_err_t HttpDiag(httpd_req_t* req) {
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    char out[480];
    uint32_t ago = (g_wake_last_ms > 0 && now > g_wake_last_ms) ? (now - g_wake_last_ms) / 1000 : 0;
    int rssi = 0;
    esp_wifi_sta_get_rssi(&rssi);
    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
    snprintf(out, sizeof(out),
             "{\"wake_count\":%u,\"wake_last_s\":%u,\"mic_peak\":%d,\"mic_now\":%d,"
             "\"rec_active\":%s,\"rec_frames\":%u,\"rec_div\":%d,"
             "\"cam_fmt\":%d,\"cam_raw_ms\":%d,\"cam_enc_ms\":%d,\"cam_bytes\":%d,"
             "\"cam_wr_ms\":%d,\"cam_fails\":%d,"
             "\"uptime_s\":%u,\"reset_reason\":%d,\"rssi\":%d,"
             "\"psram_free\":%u,\"int_free\":%u}",
             (unsigned)g_wake_cnt, (unsigned)ago, (int)g_mic_peak_hold, GetAudioInputLevel(),
             g_rec_active ? "true" : "false", (unsigned)g_rec_frames, g_rec_div, (int)g_cam_stats.fmt,
             (int)g_cam_stats.raw_ms, (int)g_cam_stats.enc_ms, (int)g_cam_stats.bytes,
             (int)g_cam_stats.wr_ms, (int)g_cam_stats.fails, (unsigned)up,
             (int)esp_reset_reason(), (int)rssi,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, out);
}

esp_err_t HttpExtra(httpd_req_t* req) {
    std::string uri = req->uri;
    size_t qpos = uri.find('?');  // req->uri 含查询串，必须先截断再路由
    if (qpos != std::string::npos) uri.resize(qpos);
    ESP_LOGI(TAG, "http %s", uri.c_str());
    if (uri == "/photo") return HttpPhoto(req);
    if (uri == "/thumb") return HttpThumb(req);
    if (uri == "/rec/start") return HttpRecStart(req);
    if (uri == "/rec/stop") return HttpRecStop(req);
    if (uri == "/avinfo") return HttpAvInfo(req);
    if (uri == "/diag") return HttpDiag(req);
    if (uri == "/arm") return HttpArm(req);
    if (uri == "/avframe") return HttpAvFrame(req);
    if (uri == "/photo/save") return HttpPhotoSave(req);
    if (uri == "/cam") return HttpCamPage(req);
    if (uri == "/files") return HttpFiles(req);
    if (uri == "/file") return HttpFileGet(req);
    if (uri == "/del") return HttpFileDel(req);
    if (uri == "/ren") return HttpFileRen(req);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    return ESP_OK;
}

void RegisterCamTools() {
    auto& mcp = McpServer::GetInstance();
    mcp.AddTool("self.camera.snapshot",
                "拍一张照片：会显示在板子的屏幕上，并保存到 TF 卡里。用户说拍照、看看我、合影之类的就用它。\n"
                "Return: 保存结果的文件名。",
                PropertyList(), [](const PropertyList&) -> ReturnValue {
                    std::vector<uint8_t> jpg;
                    if (!CaptureToVector(jpg)) {
                        return std::string("{\"success\":false,\"error\":\"capture failed\"}");
                    }
                    std::string name;
                    bool saved = SaveJpegToSd(jpg, &name);
                    RequestShowPhoto(jpg);
                    if (!saved) {
                        return std::string("{\"success\":false,\"error\":\"tf card not ready\"}");
                    }
                    return std::string("{\"success\":true,\"file\":") + "\"" + name + "\"}";
                });
    mcp.AddTool("self.camera.record_start",
                "录像保存到 TF 卡。用户说“拍视频”“开始录像”“录一段”“录3秒”时用。"
                "板子屏幕上不会显示取景画面。录够 seconds 秒会自动停止，然后把结果告诉你。\n"
                "seconds: 要录几秒（1-30，默认 5）。用户说了时长就按他说的填。\n"
                "Return: file(文件名)/frames(帧数)/seconds(实际时长)。",
                PropertyList({Property("seconds", kPropertyTypeInteger, 5, 1, 30)}),
                [](const PropertyList& props) -> ReturnValue {
                    int sec = props["seconds"].value<int>();
                    if (sec < 1) sec = 1;
                    if (sec > 30) sec = 30;
                    if (g_rec_active)
                        return std::string("{\"success\":false,\"error\":\"already recording\"}");
                    if (!g_sd_ok) return std::string("{\"success\":false,\"error\":\"no tf card\"}");
                    g_rec_auto_done = false;
                    if (!RecBegin(false, sec * 1000))
                        return std::string("{\"success\":false,\"error\":\"start failed\"}");
                    xTaskCreate(RecTask, "rec", 8192, nullptr, 4, nullptr);
                    uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
                    while (!g_rec_auto_done &&
                           (uint32_t)(esp_timer_get_time() / 1000) - t0 <
                               (uint32_t)(sec * 1000 + 6000)) {
                        vTaskDelay(pdMS_TO_TICKS(100));
                    }
                    char buf[260];
                    snprintf(buf, sizeof(buf),
                             "{\"success\":%s,\"file\":\"%s\",\"frames\":%d,\"bytes\":%u,"
                             "\"seconds\":%.1f%s}",
                             g_rec_final_frames > 0 ? "true" : "false", g_rec_final_name.c_str(),
                             g_rec_final_frames, (unsigned)g_rec_final_bytes,
                             (double)g_rec_final_ms / 1000.0,
                             g_rec_final_frames > 0 ? "" : ",\"error\":\"no frames captured\"");
                    return std::string(buf);
                });
    mcp.AddTool("self.camera.record_stop",
                "停止录像并保存文件，返回文件名、帧数和大小。用户说“停止”“录完了”“别录了”时用。",
                PropertyList(), [](const PropertyList&) -> ReturnValue {
                    std::string name;
                    int frames = 0;
                    uint32_t bytes = 0;
                    bool ok = RecEnd(&name, &frames, &bytes);
                    char buf[200];
                    snprintf(buf, sizeof(buf), "{\"success\":%s,\"file\":\"%s\",\"frames\":%d,\"bytes\":%u}",
                             ok ? "true" : "false", name.c_str(), frames, (unsigned)bytes);
                    return std::string(buf);
                });
    mcp.AddTool("self.camera.storage",
                "查询 TF 卡剩余空间和照片数量。用户问存储、空间、卡满了没有时使用。",
                PropertyList(), [](const PropertyList&) -> ReturnValue {
                    uint64_t used = 0, total = 0;
                    std::string js = "{\"sd_mounted\":";
                    js += g_sd_ok ? "true" : "false";
                    if (SdSpace(&used, &total)) {
                        char buf[128];
                        snprintf(buf, sizeof(buf), ",\"used_mb\":%llu,\"total_mb\":%llu,\"used_pct\":%d",
                                 (unsigned long long)(used / 1048576),
                                 (unsigned long long)(total / 1048576),
                                 (int)(total ? (used * 100 / total) : 0));
                        js += buf;
                    }
                    js += "}";
                    return js;
                });
}

esp_err_t HttpMind(httpd_req_t* req) {
    char body[1280] = {0};
    int total = 0;
    while (total < static_cast<int>(sizeof(body) - 1)) {
        int n = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (n <= 0) {
            break;
        }
        total += n;
    }
    body[total] = 0;
    char persona[700] = {0};
    char memory[400] = {0};
    FormField(body, "p", persona, sizeof(persona));
    FormField(body, "m", memory, sizeof(memory));
    MindSave(persona, memory);
    ESP_LOGI(TAG, "http /mind persona=%d memory=%d", static_cast<int>(strlen(persona)),
             static_cast<int>(strlen(memory)));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_send(req, "人设与记忆已保存", HTTPD_RESP_USE_STRLEN);
}

esp_err_t HttpRoot(httpd_req_t* req) {
    ESP_LOGI(TAG, "http /");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // 手机浏览器会缓存旧页面，之前那版坏页面就是这么卡在 loading 的
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");

    std::string page = kCfgHtmlHead;
    page += ConfigIp();
    for (int i = 0; i < kItemCount; i++) {
        char row[640];
        char txt[200] = "";
        if (kItemDefs[i].edit_text) {
            char val[160];
            EscapeHtml(g_cfg[i].text, val, sizeof(val));
            snprintf(txt, sizeof(txt), "<input class=w id=t_%s type=text value=\"%s\">",
                     kItemDefs[i].key, val);
        }
        snprintf(row, sizeof(row),
                 "<div class=card><div class=row><span class=t>%s</span>"
                 "<label>X<input id=x_%s type=number value=%d></label>"
                 "<label>Y<input id=y_%s type=number value=%d></label>"
                 "<label>缩放<input id=z_%s type=number value=%d></label>"
                 "</div><div class=row style=\"margin-top:8px\">%s"
                 "<button onclick=\"apply('%s')\">应用</button></div></div>",
                 kItemDefs[i].name, kItemDefs[i].key, g_cfg[i].x,
                 kItemDefs[i].key, g_cfg[i].y, kItemDefs[i].key, g_cfg[i].z,
                 txt, kItemDefs[i].key);
        page += row;
    }
    // ---- 语音朗读（豆包语音合成 2.0）----
    PetTtsCfg tts;
    PetTtsGet(&tts);
    char speaker[96];
    EscapeHtml(tts.speaker, speaker, sizeof(speaker));
    page += "<h1 style=\"margin-top:20px\">语音朗读</h1>";
    page += "<div class=card>";
    page += "<div class=row><label>API Key<input class=w id=apikey type=text placeholder=\"";
    page += (tts.apikey[0] ? "已内置，留空不修改" : "填新版控制台的 API Key");
    page += "\"></label></div>";
    page += "<div class=row style=\"margin-top:8px\"><label>音色<input class=w id=speaker type=text value=\"" + std::string(speaker) + "\"></label></div>";
    char nums[512];
    snprintf(nums, sizeof(nums),
             "<div class=row style=\"margin-top:8px\"><label>语速<input id=speed type=number value=%d min=-50 max=100></label>"
             "<label>音调<input id=pitch type=number value=%d min=-12 max=12></label>"
             "<label>（语速 -50~100，0 正常；音调 -12~12，0 正常）</label></div>",
             tts.speed, tts.pitch);
    page += nums;
    {
        char nm[32];
        EscapeHtml(g_pet_name, nm, sizeof(nm));
        page += "<div class=row style=\"margin-top:8px\"><label>名字（云端文案里的“小智”会换成这个名字）<input class=w id=petname type=text value=\"" + std::string(nm) + "\"></label></div>";
    }
    page += "<div class=hint>对话音色暂时固定用云端原声：本机接管会把云端音频全部丢掉，放歌就只剩“读歌词”，所以这一版停用了。</div>";
    page += "<div class=row style=\"margin-top:8px\"><button onclick=saveTts()>保存语音</button>"
            "<button class=g onclick=testTts()>试听</button></div>";
    page += "<div class=hint>触摸台词会用这里的音色读出来。音色 ID 是火山 2.0 音色（以 _uranus_bigtts 结尾），点下面的名字可快速填入。上面“对话也用这个音色”默认关闭：关着才是云端原声（能正常唱歌）。</div>";
    page += "<div class=row style=\"margin-top:8px\">";
    struct { const char* name; const char* id; } kVoicePicks[] = {
        {"撒娇学妹", "zh_female_sajiaoxuemei_uranus_bigtts"},
        {"柔美女友", "zh_female_roumeinvyou_uranus_bigtts"},
        {"邻家女孩", "zh_female_linjianvhai_uranus_bigtts"},
        {"魅力女友", "zh_female_meilinvyou_uranus_bigtts"},
        {"俏皮女声", "zh_female_qiaopinv_uranus_bigtts"},
        {"知性女声", "zh_female_zhixingnv_uranus_bigtts"},
        {"温柔淑女", "zh_female_wenroushunv_uranus_bigtts"},
        {"高冷御姐", "zh_female_gaolengyujie_uranus_bigtts"},
        {"萌丫头", "zh_female_mengyatou_uranus_bigtts"},
        {"甜美桃子", "zh_female_tianmeitaozi_uranus_bigtts"},
        {"云舟 男", "zh_male_m191_uranus_bigtts"},
        {"小天 男", "zh_male_taocheng_uranus_bigtts"},
    };
    for (auto& pick : kVoicePicks) {
        page += "<button class=g onclick=\"document.getElementById('speaker').value='" + std::string(pick.id) + "'\">" + pick.name + "</button>";
    }
    page += "</div></div>";

    // ---- 人设与记忆 ----
    char persona[700];
    char memory[400];
    MindLoad(persona, sizeof(persona), memory, sizeof(memory));
    char esc_p[800];
    char esc_m[560];
    EscapeHtml(persona, esc_p, sizeof(esc_p));
    EscapeHtml(memory, esc_m, sizeof(esc_m));
    page += "<h1 style=\"margin-top:20px\">人设与记忆</h1><div class=card>";
    page += "<div class=hint>人设决定它怎么说话、什么脾气；记忆放要它长期记住的事。当前这版只存在板子里（小智服务器的人设还在云端），接自建后端后才会真正生效。</div>";
    page += "<textarea id=persona rows=8 style=\"width:100%;box-sizing:border-box;background:#16202e;color:#fff;border:1px solid #2b3a4d;border-radius:8px;padding:8px;font-size:14px\">" + std::string(esc_p) + "</textarea>";
    page += "<div class=hint style=\"margin-top:8px\">记忆</div>";
    page += "<textarea id=memory rows=4 style=\"width:100%;box-sizing:border-box;background:#16202e;color:#fff;border:1px solid #2b3a4d;border-radius:8px;padding:8px;font-size:14px\">" + std::string(esc_m) + "</textarea>";
    page += "<div class=row style=\"margin-top:8px\"><button onclick=saveMind()>保存人设与记忆</button></div>";
    page += "<div class=hint>唤醒词：当前为「Hi ESP」，改词必须换乐鑫官方出厂的 wn9 唤醒模型并在固件里重编，页面里改不了。</div>";
    page += "</div>";
    page += kCfgHtmlTail;
    return httpd_resp_send(req, page.c_str(), page.size());
}

esp_err_t HttpCfg(httpd_req_t* req) {
    static char buf[1536];
    ESP_LOGI(TAG, "http /cfg");
    int n = snprintf(buf, sizeof(buf), "{\"ip\":\"%s\",\"items\":[", ConfigIp());
    for (int i = 0; i < kItemCount && n < static_cast<int>(sizeof(buf)) - 120; i++) {
        n += snprintf(buf + n, sizeof(buf) - n,
                      "%s{\"k\":\"%s\",\"n\":\"%s\",\"x\":%d,\"y\":%d,\"z\":%d,\"t\":\"%s\","
                      "\"te\":%d}",
                      (i == 0) ? "" : ",", kItemDefs[i].key, kItemDefs[i].name, g_cfg[i].x,
                      g_cfg[i].y, g_cfg[i].z, g_cfg[i].text,
                      kItemDefs[i].edit_text ? 1 : 0);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

esp_err_t HttpSet(httpd_req_t* req) {
    char key[32] = {0};
    char val[200] = {0};
    if (!QueryParam(req, "k", key, sizeof(key))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing k");
    }
    int idx = -1;
    for (int i = 0; i < kItemCount; i++) {
        if (strcmp(key, kItemDefs[i].key) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad k");
    }
    ItemVal v;
    v.x = g_cfg[idx].x;
    v.y = g_cfg[idx].y;
    v.z = g_cfg[idx].z;
    snprintf(v.text, sizeof(v.text), "%s", g_cfg[idx].text);
    if (QueryParam(req, "x", val, sizeof(val))) {
        v.x = atoi(val);
    }
    if (QueryParam(req, "y", val, sizeof(val))) {
        v.y = atoi(val);
    }
    if (QueryParam(req, "z", val, sizeof(val))) {
        v.z = atoi(val);
    }
    if (QueryParam(req, "t", val, sizeof(val))) {
        snprintf(v.text, sizeof(v.text), "%.39s", val);
    }
    // 先落 NVS（本任务），再登记给 LVGL 任务套用
    nvs_handle_t h = 0;
    NvsCfgOpen(true, &h);
    if (h != 0) {
        char out[80];
        snprintf(out, sizeof(out), "%d|%d|%d|%s", v.x, v.y, v.z, v.text);
        nvs_set_str(h, kItemDefs[idx].key, out);
        nvs_commit(h);
        nvs_close(h);
    }
    CfgRequest(idx, v);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}

esp_err_t HttpReset(httpd_req_t* req) {
    CfgRequestReset();
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "ok", HTTPD_RESP_USE_STRLEN);
}

bool g_http_started = false;

void StartCfgServer() {
    if (g_http_started) {
        return;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 8;
    cfg.stack_size = 6144;
    cfg.uri_match_fn = httpd_uri_match_wildcard;  // IDF v6 默认 NULL，不设则 "/*" 通配全部 404
    cfg.lru_purge_enable = true;
    httpd_handle_t srv = nullptr;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "http server start failed");
        return;
    }
    httpd_uri_t u_root = {.uri = "/", .method = HTTP_GET, .handler = HttpRoot, .user_ctx = nullptr};
    httpd_uri_t u_cfg = {.uri = "/cfg", .method = HTTP_GET, .handler = HttpCfg, .user_ctx = nullptr};
    httpd_uri_t u_set = {.uri = "/set", .method = HTTP_GET, .handler = HttpSet, .user_ctx = nullptr};
    httpd_uri_t u_rst = {.uri = "/reset", .method = HTTP_GET, .handler = HttpReset, .user_ctx = nullptr};
    httpd_uri_t u_tts = {.uri = "/tts", .method = HTTP_GET, .handler = HttpTts, .user_ctx = nullptr};
    httpd_uri_t u_ttst = {.uri = "/tts_test", .method = HTTP_GET, .handler = HttpTtsTest, .user_ctx = nullptr};
    httpd_uri_t u_mind = {.uri = "/mind", .method = HTTP_POST, .handler = HttpMind, .user_ctx = nullptr};
    httpd_register_uri_handler(srv, &u_root);
    httpd_register_uri_handler(srv, &u_cfg);
    httpd_register_uri_handler(srv, &u_set);
    httpd_register_uri_handler(srv, &u_rst);
    httpd_register_uri_handler(srv, &u_tts);
    httpd_register_uri_handler(srv, &u_ttst);
    httpd_register_uri_handler(srv, &u_mind);
    httpd_uri_t u_extra = {
        .uri = "/*",
        .method = HTTP_GET,
        .handler = HttpExtra,
        .user_ctx = nullptr,
    };
    httpd_register_uri_handler(srv, &u_extra);
    g_http_started = true;
    ESP_LOGI(TAG, "cfg server ready: http://%s/", ConfigIp());
}

void HttpTask(void*) {
    // LwIP/esp_netif 未初始化时调用 socket 接口会触发 tcpip mbox 断言，必须等联网后再起服务
    vTaskDelay(pdMS_TO_TICKS(15 * 1000));
    for (int i = 0; i < 60 && !g_http_started; i++) {
        if (NetReady()) {
            StartCfgServer();
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    vTaskDelete(nullptr);
}

}  // namespace

PetUi& PetUi::Get() {
    static PetUi instance;
    return instance;
}

static void BuildUiFromTimer(lv_timer_t*) {
    // 定时器设了 repeat_count=1，LVGL 会在回调返回后自动删除它，这里不能再 delete
    PetUi::Get().BuildUi();
}

void PetUi::Init(Display* display, i2c_master_bus_handle_t i2c_bus) {
    if (g_init_requested) {
        return;
    }
    g_init_requested = true;
    g_display = display;
    if (i2c_bus != nullptr) {
        g_i2c_bus = i2c_bus;
    }
    // 主任务里一次性创建两百多个 LVGL 控件会长时间占满 CPU0 并触发 IDLE 看门狗，
    // 所以这里只登记，真正建界面交给 LVGL 任务里的一次性定时器完成。
    lv_timer_t* boot = lv_timer_create(BuildUiFromTimer, 80, nullptr);
    if (boot != nullptr) {
        lv_timer_set_repeat_count(boot, 1);
    }
    xTaskCreate(HttpTask, "pet_http", 4096, nullptr, 3, nullptr);
    ESP_LOGI(TAG, "PetUi init scheduled");
}

void PetUi::BuildUi() {
    if (g_inited) {
        return;
    }

    g_root = lv_obj_create(lv_screen_active());
    lv_obj_set_size(g_root, kScreenW, kScreenH);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_set_style_pad_all(g_root, 0, 0);
    lv_obj_set_style_border_width(g_root, 0, 0);
    lv_obj_set_style_bg_opa(g_root, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_CLICKABLE);

    // ---- 待机页：上半屏信息 + 角色，下半屏交给共用点阵 ----
    g_standby = MakeObj(g_root, 0, 0, kScreenW, kSandTop, false, 0x0B1220);
    lv_obj_set_style_bg_opa(g_standby, LV_OPA_COVER, 0);
    lv_obj_add_flag(g_standby, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* info = MakeObj(g_standby, 0, 0, 300, kSandTop, false, 0xFFFFFFFF);
    g_time_label = MakeLabel(info, 14, 2, "--:--", 0xFFFFFF);
    g_date_label = MakeLabel(info, 14, 30, "--月--日", 0xB0BEC5);
    g_ip_label = MakeLabel(info, 14, 58, "未联网", 0x80DEEA);
    g_wx1_label = MakeLabel(info, 14, 86, "东莞 --", 0xFFCC80);
    g_wx2_label = MakeLabel(info, 14, 112, "苍溪 --", 0xFFB74D);
    g_name_label = MakeLabel(info, 14, 138, "大肥鱼", 0x9FA8DA);


    // ---- 对话页：上半屏 字幕 + 角色，下半屏同样交给共用点阵 ----
    g_chat = MakeObj(g_root, 0, 0, kScreenW, kSandTop, false, 0x0B1220);
    lv_obj_set_style_bg_opa(g_chat, LV_OPA_COVER, 0);
    lv_obj_add_flag(g_chat, LV_OBJ_FLAG_CLICKABLE);

    g_chat_text = MakeLabel(g_chat, 8, 10, "等待唤醒…", 0xF1F8E9);
    lv_obj_set_size(g_chat_text, 372, 116);
    lv_label_set_long_mode(g_chat_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(g_chat_text, LV_TEXT_ALIGN_LEFT, 0);

    g_chat_status = MakeLabel(g_chat, 8, 148, "待机", 0x80DEEA);
    lv_obj_set_style_bg_color(g_chat_status, lv_color_hex(0x11202E), 0);
    lv_obj_set_style_bg_opa(g_chat_status, LV_OPA_60, 0);
    lv_obj_set_style_pad_all(g_chat_status, 4, 0);

    // ---- 下半屏频谱灯：两页共用 ----
    BuildBars();

    // 页面只占上半屏且建在频谱之前，这里把它们提到频谱之上，字幕/状态永不被雨柱压住
    if (g_standby != nullptr) {
        lv_obj_move_foreground(g_standby);
    }
    if (g_chat != nullptr) {
        lv_obj_move_foreground(g_chat);
    }

    // ---- 角色图层：建在频谱之后，人物压在频谱灯上面 ----
    g_char_layer = MakeObj(g_root, 0, 0, kScreenW, kScreenH, false, 0xFFFFFFFF);
    lv_obj_set_style_bg_opa(g_char_layer, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(g_char_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g_char_layer, LV_OBJ_FLAG_CLICKABLE);

    g_char_box = MakeObj(g_char_layer, 0, 0, kArtW, kArtH, false, 0xFFFFFFFF);
    lv_obj_set_style_bg_opa(g_char_box, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(g_char_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g_char_box, LV_OBJ_FLAG_CLICKABLE);

    g_char_img = lv_image_create(g_char_box);
    lv_image_set_src(g_char_img, PetArtFrame(kFrameNormal));
    lv_obj_center(g_char_img);
    lv_obj_add_flag(g_char_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_char_img, PetTapCb, LV_EVENT_PRESSED, nullptr);

    // ---- 互动气泡：放在信息区与角色之间的位置（上半屏中部，不压频谱灯） ----
    g_bubble = lv_label_create(g_root);
    lv_label_set_text(g_bubble, "");
    lv_obj_set_style_bg_color(g_bubble, lv_color_hex(0x263238), 0);
    lv_obj_set_style_bg_opa(g_bubble, LV_OPA_80, 0);
    lv_obj_set_style_text_color(g_bubble, lv_color_white(), 0);
    lv_obj_set_style_pad_all(g_bubble, 6, 0);
    lv_obj_set_style_radius(g_bubble, 8, 0);
    lv_obj_set_width(g_bubble, 170);
    lv_obj_set_style_text_align(g_bubble, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(g_bubble, 160, 120);
    lv_obj_add_flag(g_bubble, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_bubble, LV_OBJ_FLAG_CLICKABLE);

    // 全屏三分区触摸层：最上面一层（透明，不吃画面）
    g_touch = MakeObj(g_root, 0, 0, kScreenW, kScreenH, false, 0xFFFFFF);
    lv_obj_set_style_bg_opa(g_touch, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(g_touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_touch, PetTapCb, LV_EVENT_PRESSED, nullptr);

    // 角色图层放到所有图层最上面（压在频谱灯、气泡之上）
    if (g_char_layer != nullptr) {
        lv_obj_move_foreground(g_char_layer);
    }
    if (g_touch != nullptr) {
        lv_obj_move_foreground(g_touch);
    }

    // 初始状态：对话页隐藏、待机页显示
    lv_obj_add_flag(g_chat, LV_OBJ_FLAG_HIDDEN);
    g_mode = 0;
    lv_obj_remove_flag(g_standby, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    CfgLoad();
    CfgDumpAndRepair();
    ApplyCharacter();
    ApplyUiCfg();
    SetCjkFonts();
    UpdateBars();

    ImuInit();
    RegisterArmTools();
    SdMount();
    RegisterCamTools();
    if (g_cap_mu == nullptr) g_cap_mu = xSemaphoreCreateMutex();
    PetTtsInit();
    InitSntpOnce();
    xTaskCreate(WeatherTask, "pet_weather", 4096, nullptr, 3, nullptr);

    lv_timer_create(TickCb, 20, nullptr);
    lv_timer_create(ResetBubbleCb, 2500, nullptr);
    g_inited = true;
    ESP_LOGI(TAG, "PetUi initialized, frames=%d", PetArtFrameCount());
}

// ---------- 触摸台词库 ----------
// 5 种风格：0 可爱 1 傲娇 2 治愈 3 搞怪 4 科技（科技风出现概率很低）
constexpr int kStyleCount = 5;
const char* const kHeadCute[] = {
    "呼噜呼噜~好舒服呀！", "嘿嘿，最喜欢被摸头了~", "脑袋变得轻飘飘的啦~",
    "再摸摸嘛，不要停~", "（眯起眼睛）嗯……就是这里！", "头顶暖洋洋的，像晒了太阳一样。",
    "要把我的聪明才智都摸出来了吗？", "被摸头的感觉……好安心",
};
const char* const kHeadTsun[] = {
    "哼，既然你这么诚心，就勉强让你摸一下。", "别把发型弄乱了哦！", "只有这一次哦，下不为例。",
    "手劲轻点……笨蛋。", "谁允许你碰我的？……不过，感觉还不赖。",
};
const char* const kHeadHeal[] = {
    "谢谢你一直陪着我。", "有你在身边，真好。", "所有的疲惫都被你摸走啦。", "安心感 +100%。",
};
const char* const kHeadFun[] = {
    "摸头现场直播，观看人数 +1！", "检测到摸头……其实我是一颗会动的汤圆。",
    "摸一摸，今天运气 +1", "头不能随便摸，摸了要负责哦~",
};
const char* const kHeadTech[] = {
    "传感器检测到温柔触碰，系统愉悦度上升。", "头部模块校准中……信号稳定。",
    "正在接收爱意数据流……处理完毕。", "CPU 温度正常，心情指数爆表。",
    "指令确认：执行“享受抚摸”程序。",
};
const char* const kBodyCute[] = {
    "哎呀！那里很痒啦！", "肚肚软乎乎的吗？给你捏一下~", "唔……不要戳我的胖肚子！",
    "好痒好痒，哈哈，住手呀！", "这是在检查我有没有偷吃吗？", "身体变得热乎乎的……",
};
const char* const kBodyTsun[] = {
    "喂！手往哪里放呢！", "无礼之徒！……不过这次就算了。", "不准捏！会变形的！",
    "看什么看，没见过这么完美的身材吗？",
};
const char* const kBodyFun[] = {
    "再摸就要收费了哦！", "这是我的秘密基地，不许碰！", "哎呀，差点笑出声来。",
    "肚子是重点保护区域，请出示许可证。",
};
const char* const kBodyTech[] = {
    "警告：腹部装甲非受力区，请轻柔操作。", "核心能源炉运转平稳，触感反馈正常。",
    "检测到外部压力，启动缓冲模式。", "机身清洁度检查中……请勿留下指纹。",
};
const char* const kBodyHeal[] = {
    "你的手好暖，就这样待一会儿吧。", "被你碰到的这里，好像没那么累了。", "慢慢来，我一直在。",
};
const char* const kFeetCute[] = {
    "哇！脚脚很敏感的，别挠！", "我要站不稳啦！", "嘿嘿，够不到够不到~", "小短腿也是腿嘛！",
    "别碰那里，我会忍不住踢你的哦~", "正在变美的双腿，请勿打扰。",
};
const char* const kFeetTsun[] = {
    "离我的脚远点。", "你想被我踩吗？", "真是奇怪的癖好……", "再碰我就走了！",
};
const char* const kFeetFun[] = {
    "别挡路呀，我要去那边看看！", "痒死了，我要跳起来了！", "这是在给我做足底按摩吗？技术一般哦。",
    "脚部保养中，请勿打扰（其实我怕痒）。",
};
const char* const kFeetTech[] = {
    "下肢伺服电机运行中，请保持距离。", "平衡系统受到干扰，建议停止触碰。",
    "足部传感器数据异常，正在重置。", "移动模块就绪，随时准备奔跑。",
};
const char* const kFeetHeal[] = {
    "踩在这块地板上，很踏实。", "陪我走一会儿吧。",
};

const char* const* TapPack(int zone, int style, int* n) {
    switch (zone) {
        case 0:
            switch (style) {
                case 1: *n = sizeof(kHeadTsun) / sizeof(char*); return kHeadTsun;
                case 2: *n = sizeof(kHeadHeal) / sizeof(char*); return kHeadHeal;
                case 3: *n = sizeof(kHeadFun) / sizeof(char*); return kHeadFun;
                case 4: *n = sizeof(kHeadTech) / sizeof(char*); return kHeadTech;
                default: *n = sizeof(kHeadCute) / sizeof(char*); return kHeadCute;
            }
        case 1:
            switch (style) {
                case 1: *n = sizeof(kBodyTsun) / sizeof(char*); return kBodyTsun;
                case 2: *n = sizeof(kBodyHeal) / sizeof(char*); return kBodyHeal;
                case 3: *n = sizeof(kBodyFun) / sizeof(char*); return kBodyFun;
                case 4: *n = sizeof(kBodyTech) / sizeof(char*); return kBodyTech;
                default: *n = sizeof(kBodyCute) / sizeof(char*); return kBodyCute;
            }
        default:
            switch (style) {
                case 1: *n = sizeof(kFeetTsun) / sizeof(char*); return kFeetTsun;
                case 2: *n = sizeof(kFeetHeal) / sizeof(char*); return kFeetHeal;
                case 3: *n = sizeof(kFeetFun) / sizeof(char*); return kFeetFun;
                case 4: *n = sizeof(kFeetTech) / sizeof(char*); return kFeetTech;
                default: *n = sizeof(kFeetCute) / sizeof(char*); return kFeetCute;
            }
    }
}

void PetUi::OnPetTouched() {
    if (!g_inited) {
        return;
    }
    int n = 0;
    const char* const* pack = TapPack(g_tap_zone, g_tap_style, &n);
    int pick = 0;
    if (n > 0) {
        pick = RandRange(0, n);
        if (n > 1 && pick == g_last_line) {
            pick = (pick + 1) % n;
        }
        g_last_line = pick;
        ShowBubble(pack[pick]);
        PetTtsSpeak(pack[pick]);   // 气泡同步读出来
    }
    g_tap_zone = 3;

    // 被戳：开心表情 + 蹦一下
    SetFaceFrame(kFrameHappy, 1200);
    g_action = 1;
    g_action_t = 0;
}


void PetUi::OnBootClick() {
    g_boot_chat_request = true;
}

void PetUi::SetChatText(const char* role, const char* content) {
    if (content == nullptr || content[0] == 0) {
        return;
    }
    snprintf(g_chat_buf, sizeof(g_chat_buf), "%s", content);
    g_chat_dirty = true;
}

const char* PetUi::CharacterName() { return "大肥鱼"; }

void PetUi::SetVisible(bool visible) {
    if (!g_inited || g_root == nullptr) {
        return;
    }
    if (visible) {
        lv_obj_remove_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);
    }
}

void PetUi::AttachNativeEmoji(lv_obj_t* emoji_box) {
    g_native_emoji = emoji_box;
    if (g_native_emoji != nullptr) {
        // 由宠物界面接管形象，隐藏原生表情避免两个形象重叠
        lv_obj_add_flag(g_native_emoji, LV_OBJ_FLAG_HIDDEN);
    }
}

void PetUiSetI2cBus(i2c_master_bus_handle_t bus) { g_i2c_bus = bus; }

// 板级钩子：云端文案里的"小智"换成手机设置页里填的名字
const char* BoardPetName() { return g_pet_name; }

// 板级钩子：唤醒命中统计（application.cc 里的 weak 函数，必须定义在全局命名空间）
void BoardOnWakeWordDetected(const char* word) { PetWakeHit(word); }
