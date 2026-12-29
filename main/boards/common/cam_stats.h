#pragma once
// 摄像头/录像链路的实时统计，供 /diag 和串口日志读取，便于定位慢在哪一段
struct CamStats {
    volatile int fmt;       // 当前像素格式 fourcc
    volatile int div;       // 当前降采样倍数
    volatile int raw_ms;    // 从 DQBUF 到拿到整帧（采集）
    volatile int enc_ms;    // 降采样 + JPEG 编码
    volatile int bytes;     // 上一帧 JPEG 字节数
    volatile int fails;     // 取帧失败累计次数
    volatile int wr_ms;     // 上一帧写 TF 卡耗时
};
extern CamStats g_cam_stats;
