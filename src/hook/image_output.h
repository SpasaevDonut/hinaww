#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace hinaww {

enum class ImageFormat {
    Unknown = 0,
    BGR,      // 24-bit BGR (3 bytes/px)
    BGRA,     // 32-bit BGRA (4 bytes/px)
    RGBA,     // 32-bit RGBA (4 bytes/px)
    A,        // 8-bit Alpha (1 byte/px)
    ZFloat,   // 32-bit float depth (4 bytes/px)
};

enum class ImageOrigin {
    TopLeft = 0,
    BottomLeft = 1,
};

struct ImageDesc {
    ImageFormat format = ImageFormat::BGRA;
    int width = 0;
    int height = 0;
    size_t pitch = 0;
    ImageOrigin origin = ImageOrigin::TopLeft;

    size_t pixel_bytes() const {
        switch (format) {
            case ImageFormat::BGR: return 3;
            case ImageFormat::BGRA:
            case ImageFormat::RGBA:
            case ImageFormat::ZFloat: return 4;
            case ImageFormat::A: return 1;
            default: return 0;
        }
    }

    size_t byte_size() const { return pitch * static_cast<size_t>(height); }
};

struct ImageBuffer {
    ImageDesc desc;
    std::vector<uint8_t> data;

    void allocate(ImageFormat fmt, int w, int h, ImageOrigin orig = ImageOrigin::TopLeft) {
        desc.format = fmt;
        desc.width = w;
        desc.height = h;
        desc.origin = orig;
        desc.pitch = static_cast<size_t>(w) * desc.pixel_bytes();
        data.resize(desc.byte_size());
    }
};

// Direct image file writers (pure C++ + zlib)
bool write_tga(const std::string& path, const ImageBuffer& img);
bool write_bmp(const std::string& path, const ImageBuffer& img);
// Pure-C++ OpenEXR scanline float Z writer (uncompressed or ZIP-compressed via zlib)
bool write_exr_zfloat(const std::string& path, const ImageBuffer& img, bool zip_compress);

// Minimal worker thread pool for async frame encoding / disk I/O
class WorkerPool {
public:
    explicit WorkerPool(size_t num_threads = 0);
    ~WorkerPool();

    void enqueue(std::function<void()> task);
    void wait_idle();

private:
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
    size_t active_ = 0;
    bool stop_ = false;
};

// Abstract output stream sink (TGA/BMP/EXR/FFmpeg/Sampler/Multi/Interleave)
class OutVideoStream {
public:
    virtual ~OutVideoStream() = default;
    virtual bool supply_frame(const std::shared_ptr<ImageBuffer>& frame) = 0;
    // Optional non-blocking shutdown trigger so multiple streams can flush concurrently before close().
    virtual void begin_close() {}
    virtual void close() {}
};

// Sequence image writer (TGA / BMP / EXR)
class OutImageSeqStream : public OutVideoStream {
public:
    enum class Kind { TGA, BMP, EXR_RAW, EXR_ZIP };

    OutImageSeqStream(Kind kind, std::string path_template, bool if_bgr_use_tga_else_exr,
                      std::shared_ptr<WorkerPool> pool = nullptr);
    ~OutImageSeqStream() override;

    bool supply_frame(const std::shared_ptr<ImageBuffer>& frame) override;
    void close() override;

private:
    Kind kind_;
    std::string path_template_;
    bool auto_ext_;
    std::shared_ptr<WorkerPool> pool_;
    int64_t frame_num_ = 0;
};

// EasySampler — frame-blending / temporal supersampling (1-to-1 with HLAE)
class OutSamplerStream : public OutVideoStream {
public:
    enum class Method { Rectangle = 0, Trapezoid = 1 };

    OutSamplerStream(std::shared_ptr<OutVideoStream> child,
                     double in_fps, double out_fps, Method method,
                     double exposure = 1.0, double frame_strength = 1.0);
    ~OutSamplerStream() override;

    bool supply_frame(const std::shared_ptr<ImageBuffer>& frame) override;
    void close() override;

private:
    void flush_output_frame();

    std::shared_ptr<OutVideoStream> child_;
    double in_fps_;
    double out_fps_;
    Method method_;
    double exposure_;
    double frame_strength_;

    double cur_time_ = 0.0;
    double out_period_ = 0.0;
    double next_out_time_ = 0.0;
    double weight_sum_ = 0.0;
    ImageDesc accum_desc_{};
    std::vector<double> accum_;
};

// Multi & Interleave combinators (1-to-1 with HLAE settings multi / interleave)
class OutMultiStream : public OutVideoStream {
public:
    explicit OutMultiStream(std::vector<std::shared_ptr<OutVideoStream>> children);
    bool supply_frame(const std::shared_ptr<ImageBuffer>& frame) override;
    void begin_close() override;
    void close() override;
private:
    std::vector<std::shared_ptr<OutVideoStream>> children_;
};

class OutInterleaveStream : public OutVideoStream {
public:
    explicit OutInterleaveStream(std::vector<std::shared_ptr<OutVideoStream>> children);
    bool supply_frame(const std::shared_ptr<ImageBuffer>& frame) override;
    void begin_close() override;
    void close() override;
private:
    std::vector<std::shared_ptr<OutVideoStream>> children_;
    size_t index_ = 0;
};

} // namespace hinaww
