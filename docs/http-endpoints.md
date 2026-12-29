# HTTP 端点与 MCP 工具

## 精确端点

| 路径 | 方法 | 作用 |
|---|---|---|
| `/` | GET | 整站 HTML（内嵌配置头尾） |
| `/cfg` | GET | 当前配置 JSON（音量/亮度/唤醒词/角色/网络…） |
| `/set` | POST | 改配置（音量、亮度、角色、唤醒词、TTS 音色等） |
| `/reset` | POST | 恢复默认 |
| `/tts` | GET | 立即朗读指定文本 |
| `/tts_test` | GET | TTS 连通性测试 |
| `/mind` | GET | 读写“内心独白/记忆”文本 |

## 业务端点（`/*` 通配）

| 路径 | 参数 | 作用 |
|---|---|---|
| `/photo` | `no-store` | 现场抓一帧 JPEG（不落盘） |
| `/photo/save` | — | 抓帧并存 TF 卡，返回文件名 |
| `/thumb` | `f=` | 返回缩略图缓存（不存在则生成） |
| `/files` | — | TF 卡列表 + 已用/总量 |
| `/file` | `f=` | 原图/视频字节流 |
| `/del` | `f=` | 删除 |
| `/ren` | `f=&n=` | 改名 |
| `/rec/start` | `sec=` | 开始录像（默认 6s，上限 60s） |
| `/rec/stop` | — | 提前停止 |
| `/avinfo` | `f=` | 视频帧数/时长/大小/fps |
| `/avframe` | `f=&i=` | 第 i 帧 JPEG |
| `/diag` | — | 诊断 JSON |
| `/arm` | `ch=&a=` | 机械臂单轴：ch 0–15、a 0–180 |

## `/diag` 字段

`wake_count wake_last_s mic_peak mic_now rec_active rec_frames rec_div cam_fmt cam_raw_ms cam_enc_ms cam_bytes cam_wr_ms cam_fails uptime_s reset_reason rssi psram_free int_free`

`cam_fmt` 为 fourcc 十进制：`1498831189` = `0x59565955` = "UYVY"，`1196444237` = "MJPG"，`1346522402` = "RGB565"。

## MCP 工具

| 工具 | 参数 | 说明 |
|---|---|---|
| `camera.snapshot` | — | 拍照 |
| `camera.storage` | — | 存储列表 |
| `camera.record_start` | `seconds` 1–30 | 开始录像 |
| `camera.record_stop` | — | 停止录像 |
| `arm.set_angle` | `channel` 0–15, `angle` 0–180 | 单轴角度 |
| `arm.center` | — | 回中 |

## 实现备注

- httpd：8 个 handler、`stack_size=6144`、`lru_purge_enable=true`、`uri_match_fn=httpd_uri_match_wildcard`；传 `NULL` 会让 `/*` 失效。
- 通配 handler 先截掉 `?` 再逐段路由，否则带参数的路径匹配不上。
