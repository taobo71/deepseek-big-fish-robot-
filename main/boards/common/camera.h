#ifndef CAMERA_H
#define CAMERA_H

#include <expected>
#include <string>
#include <vector>

class Camera {
public:
    virtual ~Camera() = default;

    virtual void SetExplainUrl(const std::string& url, const std::string& token) = 0;
    virtual bool Capture() = 0;

    // 抓一帧并编码成 JPEG（板内使用，例如网页预览）。默认不支持。
    virtual bool CaptureJpeg(std::vector<uint8_t>& out) { return false; }
    // 录像用的小尺寸快取（div>=2 时先降采样再编码，帧率更高）
    virtual bool CaptureJpegSmall(std::vector<uint8_t>& out, int div, int quality) {
        (void)div; (void)quality;
        return CaptureJpeg(out);
    }
    // 录像专用快速取帧
    virtual bool CaptureVideoFrame(std::vector<uint8_t>& out, int div, int quality) {
        (void)div; (void)quality;
        return CaptureJpeg(out);
    }
    virtual bool SetHMirror(bool enabled) = 0;
    virtual bool SetVFlip(bool enabled) = 0;
    virtual bool SetSwapBytes(bool enabled) { return false; }  // Optional, default no-op
    virtual std::expected<std::string, std::string> Explain(const std::string& question) = 0;
};

#endif  // CAMERA_H
