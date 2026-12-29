#pragma once

#include <lvgl.h>

// 大肥鱼（Coopaniion whale 形象包，gemini 配色 + 女仆装）全身立绘
// 由 tools/gen_pet_art.py 从 whale 的 tex 部件合成，ARGB8888 透明底
// 帧：0 = 正常  1 = 眨眼  2 = 开心
// 尺寸 152x200（高 200），坐标原点在图片左上角
const lv_image_dsc_t* PetArtFrame(int idx);
const uint8_t* PetArtFrameData(int idx);
int PetArtFrameCount();
