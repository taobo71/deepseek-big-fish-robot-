#ifndef PET_UI_H
#define PET_UI_H

#include "lvgl.h"
#include <driver/i2c_master.h>

class Display;

/**
 * 桌面宠物 UI：
 *  - 三个角色：小智(0) / 大肥鱼(1) / 豆包姐姐(2)，双击 BOOT 切换
 *  - 待机分屏：上半屏 日期/时间/IP/天气 + 小宠物；下半屏 点阵流沙（随 IMU 姿态流动）
 *  - 触摸宠物有互动反馈
 */
class PetUi {
public:
    static PetUi& Get();

    // display 用于取主题字体；i2c_bus 用于 QMI8658(0x6B) 与 PCA9685(0x40)
    void Init(Display* display, i2c_master_bus_handle_t i2c_bus);

    void OnPetTouched();        // 触摸宠物
    void OnBootClick();         // 单击 BOOT：切到对话页
    void SetChatText(const char* role, const char* content);  // 由 Display 回调，只登记文本
    const char* CharacterName(); // 当前角色名

    // 原生表情对象（由 LcdDisplay 创建），宠物界面接管后隐藏它避免出现两个形象
    void AttachNativeEmoji(lv_obj_t* emoji_box);

    // 供板级在进入配网/关机等场景时隐藏
    void SetVisible(bool visible);

    // 内部使用：真正的界面构建，由 LVGL 定时器回调在 LVGL 任务里调用
    void BuildUi();

private:
    PetUi() = default;
};

// 板级初始化 I2C 后登记总线，供 QMI8658 / PCA9685 使用
void PetUiSetI2cBus(i2c_master_bus_handle_t bus);

#endif  // PET_UI_H
