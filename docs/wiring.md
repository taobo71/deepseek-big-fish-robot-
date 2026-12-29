# 机械臂与板载接线

## 板载引脚（`config.h`）

- 屏幕 QSPI：CS 12 / CLK 5 / D0 1 / D1 2 / D2 3 / D3 4，背光 6
- 触摸 AXS1521B：板载 I2C，`x_max=320, y_max=480, swap_xy=1, mirror_x=1, mirror_y=0`
- 音频 I2S：MCLK 44 / WS 15 / BCLK 13 / DIN 14 / DOUT 16
- 板载 I2C：**SDA 8 / SCL 7**（触摸、音频 codec、IMU、PCA9685 共用）
- TF 卡（SDMMC 1 线）：CLK 11 / CMD 10 / D0 9，挂 `/sdcard`
- 摄像头 DVP：VSYNC 17 / HREF 18 / PCLK 41 / XCLK 38 / D0 45 / D1 47 / D2 48 / D3 46 / D4 42 / D5 40 / D6 39 / D7 21；SIOD/SIOC 走板载 I2C
- 摄像头 XCLK = 20 MHz（12MHz 会让 OV2640 只出 3.5fps）

## 6 轴机械臂（MG996R ×6 + PCA9685，地址 0x40）

| PCA9685 | 接到 |
|---|---|
| VCC | 板子 **3V3**（不是 5V，否则 5V 灌进 I2C） |
| GND | 板子 GND |
| SDA | GPIO8（排针丝印 ESP_SDA） |
| SCL | GPIO7（排针丝印 ESP_SCL） |

舵机电源：独立 5–6V ≥8A → PCA9685 `V+` / `GND` 螺丝端子；`V+` 与 `GND` 之间并 1000–2200µF；
**板子 GND、电源负极、PCA9685 GND 三处共地**。舵机红线→V+、棕/黑→GND、橙线→CHn PWM。

通道分配：

| 通道 | 轴 |
|---|---|
| CH0 | 底座旋转 |
| CH1 | 大臂 |
| CH2 | 小臂 |
| CH3 | 腕俯仰 |
| CH4 | 腕旋转 |
| CH5 | 夹爪 |
| CH6–15 | 预留（云台、Z 轴等） |

## 驱动实现（`pet_ui.cc`）

- `PcaInit()`：I2C 400kHz，设备地址 `0x40`；写 `0x00=0x10`(sleep)、`0xFE=121`(50Hz prescale)、`0x00=0x00`、`0x00=0xA1`(restart+auto-increment)。
- `PcaSetAngle(ch, angle)`：500–2500µs 映射 0–180°，`off = us*4096/20000`，写到 `0x06+4*ch` 的 ON=0 / OFF=off。
- 上电默认不输出，舵机不动；第一条指令才开始有位置。**先手动摆中位再上电**最安全。

## 上电顺序

1. 只接板子 ↔ PCA9685 逻辑线，舵机先不装负载或先摆到中位；
2. 板子上电、连上 WiFi；
3. 再给舵机电源上电；
4. 手机浏览器 `http://<板子IP>/arm?ch=0&a=90` 逐通道验方向和限位，每次只动一个轴、步进 ±10°；
5. 正常后再装到机构上、放负载。

## 故障对照

- 一动就重启 / WiFi 掉线：舵机电源与板子没共地，或电源电流不足（MG996R 堵转单个可达 2.5A）。
- 指令发出舵机不抖不响：VCC 不是 3.3V、SDA/SCL 接反、或 PCA9685 地址被改过（应保持 0x40）。
- 某个轴方向反：优先把该舵机机械安装转 180°，别改软件。
- 板子重启后 I2C 报错：检查 PCA9685 是否被 5V 供电（会拉高整条 I2C）。
