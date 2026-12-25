#include "hook/image_output.h"
#include "hook/output_path.h"
#include "common/string_tools.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <zlib.h>

namespace hinaww {

// ===========================================================================
// TGA Writer (uncompressed 24-bit BGR, 32-bit BGRA, or 8-bit grayscale)
// ===========================================================================
bool write_tga(const std::string& path, const ImageBuffer& img) {
    if (img.desc.width <= 0 || img.desc.height <= 0) return false;
    std::string dir = parent_directory(path);
    if (!dir.empty()) ensure_directories(dir);

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;

    const int w = img.desc.width;
    const int h = img.desc.height;
    uint8_t bpp = 24;
    uint8_t img_type = 2; // true-color
    uint8_t desc_bits = (img.desc.origin == ImageOrigin::TopLeft) ? 0x20 : 0x00;

    if (img.desc.format == ImageFormat::BGRA || img.desc.format == ImageFormat::RGBA) {
        bpp = 32;
        desc_bits |= 8; // 8 alpha bits
    } else if (img.desc.format == ImageFormat::A) {
        bpp = 8;
        img_type = 3; // grayscale
    } else if (img.desc.format == ImageFormat::BGR) {
        bpp = 24;
    } else {
        return false;
    }

    uint8_t hdr[18] = {};
    hdr[2] = img_type;
    hdr[12] = static_cast<uint8_t>(w & 0xFF);
    hdr[13] = static_cast<uint8_t>((w >> 8) & 0xFF);
    hdr[14] = static_cast<uint8_t>(h & 0xFF);
    hdr[15] = static_cast<uint8_t>((h >> 8) & 0xFF);
    hdr[16] = bpp;
    hdr[17] = desc_bits;
    ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));

    if (img.desc.format == ImageFormat::RGBA) {
        // Swizzle RGBA -> BGRA per row
        std::vector<uint8_t> row(static_cast<size_t>(w) * 4);
        for (int y = 0; y < h; ++y) {
            const uint8_t* src = img.data.data() + static_cast<size_t>(y) * img.desc.pitch;
            for (int x = 0; x < w; ++x) {
                row[x * 4 + 0] = src[x * 4 + 2];
                row[x * 4 + 1] = src[x * 4 + 1];
                row[x * 4 + 2] = src[x * 4 + 0];
                row[x * 4 + 3] = src[x * 4 + 3];
            }
            ofs.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
        }
    } else {
        const size_t row_bytes = static_cast<size_t>(w) * (bpp / 8);
        for (int y = 0; y < h; ++y) {
            const uint8_t* src = img.data.data() + static_cast<size_t>(y) * img.desc.pitch;
            ofs.write(reinterpret_cast<const char*>(src), static_cast<std::streamsize>(row_bytes));
        }
    }
    return ofs.good();
}

// ===========================================================================
// BMP Writer (24-bit BGR)
// ===========================================================================
bool write_bmp(const std::string& path, const ImageBuffer& img) {
    if (img.desc.width <= 0 || img.desc.height <= 0) return false;
    std::string dir = parent_directory(path);
    if (!dir.empty()) ensure_directories(dir);

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;

    const int w = img.desc.width;
    const int h = img.desc.height;
    const uint32_t row_stride = (static_cast<uint32_t>(w) * 3 + 3u) & ~3u;
    const uint32_t img_size = row_stride * static_cast<uint32_t>(h);
    const uint32_t file_size = 54u + img_size;

    uint8_t hdr[54] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    std::memcpy(hdr + 2, &file_size, 4);
    uint32_t pix_off = 54;
    std::memcpy(hdr + 10, &pix_off, 4);
    uint32_t dib_sz = 40;
    std::memcpy(hdr + 14, &dib_sz, 4);
    int32_t bw = w;
    int32_t bh = h; // bottom-up
    std::memcpy(hdr + 18, &bw, 4);
    std::memcpy(hdr + 22, &bh, 4);
    uint16_t planes = 1, bpp = 24;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);
    std::memcpy(hdr + 34, &img_size, 4);
    ofs.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));

    std::vector<uint8_t> row(row_stride, 0);
    for (int y = 0; y < h; ++y) {
        int src_y = (img.desc.origin == ImageOrigin::TopLeft) ? (h - 1 - y) : y;
        const uint8_t* src = img.data.data() + static_cast<size_t>(src_y) * img.desc.pitch;
        if (img.desc.format == ImageFormat::BGR) {
            std::memcpy(row.data(), src, static_cast<size_t>(w) * 3);
        } else if (img.desc.format == ImageFormat::BGRA) {
            for (int x = 0; x < w; ++x) {
                row[x * 3 + 0] = src[x * 4 + 0];
                row[x * 3 + 1] = src[x * 4 + 1];
                row[x * 3 + 2] = src[x * 4 + 2];
            }
        } else if (img.desc.format == ImageFormat::RGBA) {
            for (int x = 0; x < w; ++x) {
                row[x * 3 + 0] = src[x * 4 + 2];
                row[x * 3 + 1] = src[x * 4 + 1];
                row[x * 3 + 2] = src[x * 4 + 0];
            }
        } else if (img.desc.format == ImageFormat::A) {
            for (int x = 0; x < w; ++x) {
                row[x * 3 + 0] = row[x * 3 + 1] = row[x * 3 + 2] = src[x];
            }
        } else {
            return false;
        }
        ofs.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row_stride));
    }
    return ofs.good();
}

// ===========================================================================
// Pure-C++ OpenEXR Single-Channel FLOAT ("Z") Scanline Writer (RAW or ZIP)
// Zero external libOpenEXR dependency; uses system zlib (libz.so.1).
// ===========================================================================
namespace {

void append_bytes(std::vector<uint8_t>& buf, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    buf.insert(buf.end(), b, b + n);
}

void append_cstr(std::vector<uint8_t>& buf, const char* s) {
    append_bytes(buf, s, std::strlen(s) + 1);
}

template <typename T>
void append_val(std::vector<uint8_t>& buf, T v) {
    append_bytes(buf, &v, sizeof(T));
}

void append_attr(std::vector<uint8_t>& buf, const char* name, const char* type,
                 const void* payload, uint32_t size) {
    append_cstr(buf, name);
    append_cstr(buf, type);
    append_val<uint32_t>(buf, size);
    append_bytes(buf, payload, size);
}

// OpenEXR ZIP predictor + reorder encoding (spec section "ZIP Compression")
void exr_zip_preprocess(const uint8_t* src, size_t n, std::vector<uint8_t>& out) {
    out.resize(n);
    // Split into even/odd byte planes
    size_t half = (n + 1) / 2;
    for (size_t i = 0; i < n; ++i) {
        if ((i & 1) == 0) out[i / 2] = src[i];
        else out[half + i / 2] = src[i];
    }
    // Delta predictor (backward loop)
    for (size_t i = n; i-- > 1;) {
        int d = static_cast<int>(out[i]) - static_cast<int>(out[i - 1]) + 128;
        out[i] = static_cast<uint8_t>(d & 0xFF);
    }
}

} // namespace

bool write_exr_zfloat(const std::string& path, const ImageBuffer& img, bool zip_compress) {
    if (img.desc.format != ImageFormat::ZFloat || img.desc.width <= 0 || img.desc.height <= 0) {
        return false;
    }
    std::string dir = parent_directory(path);
    if (!dir.empty()) ensure_directories(dir);

    const int w = img.desc.width;
    const int h = img.desc.height;
    const int lines_per_block = zip_compress ? 16 : 1;
    const int num_blocks = (h + lines_per_block - 1) / lines_per_block;

    std::vector<uint8_t> hdr;
    // Magic + Version 2 (single-part scanline)
    append_val<uint32_t>(hdr, 20000630u);
    append_val<uint32_t>(hdr, 2u);

    // channels attribute: single channel "Z", pixel_type = 2 (FLOAT), pLinear = 0, xSampling = 1, ySampling = 1
    {
        std::vector<uint8_t> ch;
        append_cstr(ch, "Z");
        append_val<int32_t>(ch, 2); // FLOAT
        append_val<uint8_t>(ch, 0);
        uint8_t pad[3] = {0, 0, 0};
        append_bytes(ch, pad, 3);
        append_val<int32_t>(ch, 1);
        append_val<int32_t>(ch, 1);
        append_val<uint8_t>(ch, 0); // list terminator
        append_attr(hdr, "channels", "chlist", ch.data(), static_cast<uint32_t>(ch.size()));
    }

    // compression: 0 = NO_COMPRESSION, 3 = ZIP_COMPRESSION
    uint8_t comp = zip_compress ? 3 : 0;
    append_attr(hdr, "compression", "compression", &comp, 1);

    // dataWindow & displayWindow: box2i (0, 0, w-1, h-1)
    int32_t box[4] = {0, 0, w - 1, h - 1};
    append_attr(hdr, "dataWindow", "box2i", box, sizeof(box));
    append_attr(hdr, "displayWindow", "box2i", box, sizeof(box));

    // lineOrder: 0 = INCREASING_Y
    uint8_t line_order = 0;
    append_attr(hdr, "lineOrder", "lineOrder", &line_order, 1);

    // pixelAspectRatio: 1.0f
    float par = 1.0f;
    append_attr(hdr, "pixelAspectRatio", "float", &par, sizeof(par));

    // screenWindowCenter: v2f (0, 0)
    float swc[2] = {0.0f, 0.0f};
    append_attr(hdr, "screenWindowCenter", "v2f", swc, sizeof(swc));

    // screenWindowWidth: 1.0f
    float sww = 1.0f;
    append_attr(hdr, "screenWindowWidth", "float", &sww, sizeof(sww));

    // End of header
    append_val<uint8_t>(hdr, 0);

    // Build compressed/raw blocks first so we know exact offsets
    std::vector<std::vector<uint8_t>> blocks(static_cast<size_t>(num_blocks));
    std::vector<int32_t> block_y(static_cast<size_t>(num_blocks));

    std::vector<uint8_t> raw_block;
    std::vector<uint8_t> pre_buf;
    for (int b = 0; b < num_blocks; ++b) {
        int y0 = b * lines_per_block;
        int lines = std::min(lines_per_block, h - y0);
        block_y[static_cast<size_t>(b)] = y0;

        const size_t row_bytes = static_cast<size_t>(w) * 4;
        raw_block.resize(static_cast<size_t>(lines) * row_bytes);
        for (int ly = 0; ly < lines; ++ly) {
            int sy = (img.desc.origin == ImageOrigin::TopLeft) ? (y0 + ly) : (h - 1 - (y0 + ly));
            const uint8_t* src = img.data.data() + static_cast<size_t>(sy) * img.desc.pitch;
            std::memcpy(raw_block.data() + static_cast<size_t>(ly) * row_bytes, src, row_bytes);
        }

        if (zip_compress) {
            exr_zip_preprocess(raw_block.data(), raw_block.size(), pre_buf);
            uLongf dst_len = compressBound(static_cast<uLong>(pre_buf.size()));
            blocks[static_cast<size_t>(b)].resize(dst_len);
            if (compress2(blocks[static_cast<size_t>(b)].data(), &dst_len,
                          pre_buf.data(), static_cast<uLong>(pre_buf.size()),
                          Z_DEFAULT_COMPRESSION) == Z_OK &&
                dst_len < raw_block.size()) {
                blocks[static_cast<size_t>(b)].resize(dst_len);
            } else {
                // OpenEXR spec: if compressed >= raw, store raw uncompressed bytes
                blocks[static_cast<size_t>(b)] = raw_block;
            }
        } else {
            blocks[static_cast<size_t>(b)] = raw_block;
        }
    }

    // Offset table
    std::vector<uint64_t> offsets(static_cast<size_t>(num_blocks));
    uint64_t cur_off = hdr.size() + static_cast<uint64_t>(num_blocks) * sizeof(uint64_t);
    for (int b = 0; b < num_blocks; ++b) {
        offsets[static_cast<size_t>(b)] = cur_off;
        cur_off += 8 + blocks[static_cast<size_t>(b)].size();
    }

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    ofs.write(reinterpret_cast<const char*>(offsets.data()),
              static_cast<std::streamsize>(offsets.size() * sizeof(uint64_t)));

    for (int b = 0; b < num_blocks; ++b) {
        int32_t y = block_y[static_cast<size_t>(b)];
        uint32_t sz = static_cast<uint32_t>(blocks[static_cast<size_t>(b)].size());
        ofs.write(reinterpret_cast<const char*>(&y), 4);
        ofs.write(reinterpret_cast<const char*>(&sz), 4);
        ofs.write(reinterpret_cast<const char*>(blocks[static_cast<size_t>(b)].data()),
                  static_cast<std::streamsize>(sz));
    }
    return ofs.good();
}

// ===========================================================================
// WorkerPool
// ===========================================================================
WorkerPool::WorkerPool(size_t num_threads) {
    if (num_threads == 0) {
        num_threads = std::max<size_t>(2, std::min<size_t>(8, std::thread::hardware_concurrency()));
    }
    workers_.reserve(num_threads);
    for (size_t i = 0; i < num_threads; ++i) {
        workers_.emplace_back([this]() {
            while (true) {
                std::function<void()> task;
                {
                    std::unique_lock<std::mutex> lk(mutex_);
                    cv_.wait(lk, [this]() { return stop_ || !queue_.empty(); });
                    if (stop_ && queue_.empty()) return;
                    task = std::move(queue_.front());
                    queue_.pop();
                    ++active_;
                }
                if (task) task();
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    --active_;
                    if (queue_.empty() && active_ == 0) idle_cv_.notify_all();
                }
            }
        });
    }
}

WorkerPool::~WorkerPool() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) t.join();
    }
}

void WorkerPool::enqueue(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        queue_.push(std::move(task));
    }
    cv_.notify_one();
}

void WorkerPool::wait_idle() {
    std::unique_lock<std::mutex> lk(mutex_);
    idle_cv_.wait(lk, [this]() { return queue_.empty() && active_ == 0; });
}

// ===========================================================================
// OutImageSeqStream
// ===========================================================================
OutImageSeqStream::OutImageSeqStream(Kind kind, std::string path_template, bool auto_ext,
                                     std::shared_ptr<WorkerPool> pool)
    : kind_(kind), path_template_(std::move(path_template)), auto_ext_(auto_ext), pool_(std::move(pool)) {}

OutImageSeqStream::~OutImageSeqStream() {
    close();
}

bool OutImageSeqStream::supply_frame(const std::shared_ptr<ImageBuffer>& frame) {
    if (!frame) return false;
    Kind k = kind_;
    const char* ext = "tga";
    if (auto_ext_ && frame->desc.format == ImageFormat::ZFloat) {
        k = (k == Kind::EXR_RAW) ? Kind::EXR_RAW : Kind::EXR_ZIP;
        ext = "exr";
    } else if (k == Kind::BMP) {
        ext = "bmp";
    } else if (k == Kind::EXR_RAW || k == Kind::EXR_ZIP) {
        ext = "exr";
    }

    OutputPathValues vals;
    vals.set_number(OPV_SequenceNr, frame_num_++);
    vals.set_string(OPV_Ext, ext);
    std::string out_path = vals.expand(path_template_);

    auto write_fn = [k, out_path, frame]() {
        switch (k) {
            case Kind::TGA: write_tga(out_path, *frame); break;
            case Kind::BMP: write_bmp(out_path, *frame); break;
            case Kind::EXR_RAW: write_exr_zfloat(out_path, *frame, false); break;
            case Kind::EXR_ZIP: write_exr_zfloat(out_path, *frame, true); break;
        }
    };

    if (pool_) {
        pool_->enqueue(std::move(write_fn));
        return true;
    }
    write_fn();
    return true;
}

void OutImageSeqStream::close() {
    if (pool_) pool_->wait_idle();
}

// ===========================================================================
// OutSamplerStream (EasySampler frame blending)
// ===========================================================================
OutSamplerStream::OutSamplerStream(std::shared_ptr<OutVideoStream> child,
                                   double in_fps, double out_fps, Method method,
                                   double exposure, double frame_strength)
    : child_(std::move(child)),
      in_fps_(in_fps > 0.0 ? in_fps : 60.0),
      out_fps_(out_fps > 0.0 ? out_fps : 30.0),
      method_(method),
      exposure_(std::clamp(exposure, 0.0, 1.0)),
      frame_strength_(std::clamp(frame_strength, 0.0, 1.0)) {
    out_period_ = 1.0 / out_fps_;
    next_out_time_ = out_period_;
}

OutSamplerStream::~OutSamplerStream() {
    close();
}

bool OutSamplerStream::supply_frame(const std::shared_ptr<ImageBuffer>& frame) {
    if (!frame || !child_) return false;

    const double dt = 1.0 / in_fps_;
    const double shutter_start = next_out_time_ - out_period_ * exposure_;
    const double shutter_end = next_out_time_;

    const double f0 = cur_time_;
    const double f1 = cur_time_ + dt;
    cur_time_ = f1;

    // Overlap between [f0, f1] and [shutter_start, shutter_end]
    double ov0 = std::max(f0, shutter_start);
    double ov1 = std::min(f1, shutter_end);
    if (ov1 > ov0) {
        double w = (ov1 - ov0) / dt;
        if (method_ == Method::Trapezoid && exposure_ > 0.0) {
            double mid = 0.5 * (ov0 + ov1);
            double norm = (mid - shutter_start) / (shutter_end - shutter_start);
            double tri = 1.0 - std::abs(2.0 * norm - 1.0);
            w *= (0.25 + 0.75 * tri);
        }
        w *= frame_strength_;

        if (accum_.size() != frame->data.size()) {
            accum_desc_ = frame->desc;
            accum_.assign(frame->data.size(), 0.0);
            weight_sum_ = 0.0;
        }
        if (frame->desc.format == ImageFormat::ZFloat) {
            size_t count = frame->data.size() / 4;
            if (accum_.size() != count) accum_.assign(count, 0.0);
            const auto* fp = reinterpret_cast<const float*>(frame->data.data());
            for (size_t i = 0; i < count; ++i) accum_[i] += static_cast<double>(fp[i]) * w;
        } else {
            for (size_t i = 0; i < frame->data.size(); ++i) {
                accum_[i] += static_cast<double>(frame->data[i]) * w;
            }
        }
        weight_sum_ += w;
    }

    if (cur_time_ + 1e-9 >= next_out_time_) {
        flush_output_frame();
        next_out_time_ += out_period_;
    }
    return true;
}

void OutSamplerStream::flush_output_frame() {
    if (!child_ || weight_sum_ <= 0.0 || accum_.empty()) return;
    auto out = std::make_shared<ImageBuffer>();
    out->allocate(accum_desc_.format, accum_desc_.width, accum_desc_.height, accum_desc_.origin);
    double inv = 1.0 / weight_sum_;
    if (accum_desc_.format == ImageFormat::ZFloat) {
        auto* fp = reinterpret_cast<float*>(out->data.data());
        for (size_t i = 0; i < accum_.size(); ++i) fp[i] = static_cast<float>(accum_[i] * inv);
    } else {
        for (size_t i = 0; i < out->data.size(); ++i) {
            int v = static_cast<int>(std::lround(accum_[i] * inv));
            out->data[i] = static_cast<uint8_t>(std::clamp(v, 0, 255));
        }
    }
    std::fill(accum_.begin(), accum_.end(), 0.0);
    weight_sum_ = 0.0;
    child_->supply_frame(out);
}

void OutSamplerStream::close() {
    if (weight_sum_ > 0.0) flush_output_frame();
    if (child_) child_->close();
}

// ===========================================================================
// OutMultiStream & OutInterleaveStream
// ===========================================================================
OutMultiStream::OutMultiStream(std::vector<std::shared_ptr<OutVideoStream>> children)
    : children_(std::move(children)) {}

bool OutMultiStream::supply_frame(const std::shared_ptr<ImageBuffer>& frame) {
    bool ok = true;
    for (auto& ch : children_) {
        if (ch && !ch->supply_frame(frame)) ok = false;
    }
    return ok;
}

void OutMultiStream::begin_close() {
    for (auto& ch : children_) {
        if (ch) ch->begin_close();
    }
}

void OutMultiStream::close() {
    begin_close();
    for (auto& ch : children_) {
        if (ch) ch->close();
    }
}

OutInterleaveStream::OutInterleaveStream(std::vector<std::shared_ptr<OutVideoStream>> children)
    : children_(std::move(children)) {}

bool OutInterleaveStream::supply_frame(const std::shared_ptr<ImageBuffer>& frame) {
    if (children_.empty()) return false;
    auto& ch = children_[index_ % children_.size()];
    ++index_;
    return ch ? ch->supply_frame(frame) : false;
}

void OutInterleaveStream::begin_close() {
    for (auto& ch : children_) {
        if (ch) ch->begin_close();
    }
}

void OutInterleaveStream::close() {
    begin_close();
    for (auto& ch : children_) {
        if (ch) ch->close();
    }
}

} // namespace hinaww
