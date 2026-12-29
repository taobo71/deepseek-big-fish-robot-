# Big Fish Robot · 大肥鱼机械臂（ESP32-S3）

基于 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 二次开发的桌面宠物 + 6 舵机机械臂固件。
跑在微雪 **ESP32-S3-Touch-LCD-3.5B** 触摸屏开发板上，带 OV2640 摄像头、TF 卡录音录像，
外接一块 PCA9685 驱动 6 路 MG996R 舵机组成机械臂。

> 本仓库只放源码；编译产物（`build/`）、第三方组件（`managed_components/`）、固件 `.bin` 均不收录。

## 硬件清单

| 部件 | 说明 |
|---|---|
| 主控板 | 微雪 ESP32-S3-Touch-LCD-3.5B（AXS1521B 480×320 触屏，16MB Flash / 8MB PSRAM，OV2640） |
| 机械臂 | 6 × MG996R 舵机 + PCA9685 16 路舵机驱动板 |
| 存储 | TF 卡（照片/视频） |
| 舵机电源 | 独立 5–6V ≥8A，与板子共地 |

## 已实现功能

- 三角色待机页 / 频谱 / 设置页，触屏与手机网页均可改位置、缩放、文字。
- 语音唤醒、对话（接小智云端服务）、本地 TTS 朗读（火山引擎语音合成，密钥自行填入）。
- 摄像头：拍照存 TF 卡、录像（默认 6s，上限 60s）、缩略图浏览、改名/删除。
- 机械臂：PCA9685 单轴角度控制，预留 10 个通道；网页 `/arm?ch=0&a=90` 调试。
- 手机网页端：相机、文件管理、诊断 `/diag` 等一组 HTTP 接口（见 `docs/http-endpoints.md`）。
- MCP 工具：拍照、存储、开始/停止录像、机械臂角度与回中。

## 代码结构（自定义部分）

板级目录：`main/boards/waveshare/esp32-s3-touch-lcd-3.5b/`

| 文件 | 职责 |
|---|---|
| `pet_ui.cc` | 主业务：角色/待机页/设置页整站 HTML+JS、TF 卡、拍照录像、HTTP 端点、MCP 工具、PCA9685 舵机 |
| `pet_tts.cc/.h` | 本地语音合成（HTTP 一次性接口） |
| `pet_art.cc/.h` | 角色立绘帧（152×200） |
| `pet_cjk_15.c` | 15px 中文字库 |
| `config.h` | 板级引脚定义 |
| `waveshare-s3-touch-lcd-3.5b.cc` | 板级初始化（含摄像头 xclk） |

公共改动：`main/boards/common/esp_video.cc`（相机取帧、JPEG 编码、基准探针）、
`main/boards/common/cam_stats.h`（跨文件统计）、
`managed_components` 内 OV2640 传感器模式表（仓库不收录，编译时按 `idf_component.yml` 拉取）。

## 机械臂接线

详见 [`docs/wiring.md`](docs/wiring.md)。要点：PCA9685 `VCC` 接 **3.3V**（接 5V 会把 5V 灌上 I2C），
逻辑线 SDA=GPIO8、SCL=GPIO7；舵机电源独立供电并三处共地。

## 编译与烧录

- SDK：ESP-IDF v6.1（5.x 不支持）。
- 编译：`idf.py build`；只烧录 app 分区可保留 NVS（WiFi、配置、TTS 密钥都存在 NVS）。
- 烧录示例（只写 app 分区，保留 NVS）：

```bash
python -m esptool --port COM7 --baud 921600 write-flash 0x20000 build/xiaozhi.bin
```

## 密钥与隐私说明

- 源码**不内置**任何账号密钥；TTS API Key 在设备 NVS / 网页设置页填入，留空时云端 TTS 不出声，其余功能不受影响。
- WiFi SSID/密码保存在板子 NVS，不在源码里。
- 对外提交代码时，Git 身份邮箱请使用 GitHub 提供的 `noreply` 地址，不要填私人邮箱。

## 支持作者

如果这个项目帮到了你，欢迎请作者喝杯咖啡 ☕（自愿赞助）：

- 爱发电主页：[https://afdian.com/a/taobo71](https://afdian.com/a/taobo71)
- 或扫码直接打赏（微信 / 支付宝）：

<div align="center">
  <img src="assets/donate/wechat.jpg" width="260" alt="微信支付收款码" />
  <img src="assets/donate/alipay.jpg" width="260" alt="支付宝收款码" />
</div>

## 上游与许可

本项目基于 [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（MIT License）二次开发，
保留其 `LICENSE`。上游原始说明见 `docs/upstream-xiaozhi-readme*.md`。

## 已知限制

- 手机端视频为逐帧 HTTP 播放（O(n) 扫描 + 浏览器 70ms 间隔下限），未做帧偏移表缓存。
- `.avi` 在安卓 Chrome 不能直放，另存后需第三方播放器。
- app 分区余量约 96KB，再加功能需先裁字库。
