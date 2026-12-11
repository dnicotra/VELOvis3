#include "VideoEncoder.hpp"

#include "minih264e.h"
#include "minimp4.h"

// gif-h defines its functions in the header: include it in this file only.
#include "gif.h"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>

// One container/codec writer. Owns its output file; the destructor releases
// everything without finalising, leaving the caller to delete the file.
class VideoBackend {
public:
    virtual ~VideoBackend() = default;
    virtual bool Open(const std::string& path, const VideoOptions& opt, std::string& error) = 0;
    virtual bool AddFrame(const unsigned char* rgba, int index, std::string& error) = 0;
    virtual bool Close(std::string& error) = 0;    // finalise; releases even on failure

    bool CreatedFile() const { return created_; }  // whether Open() got as far as creating it

protected:
    bool created_ = false;
};

namespace {

std::string FileError(const char* what, const std::string& path)
{
    return std::string(what) + " " + path + ": " + std::strerror(errno);
}

// 64-byte aligned scratch memory: minih264's SIMD paths need aligned planes.
struct AlignedBuffer {
    std::vector<unsigned char> raw;
    unsigned char* data = nullptr;

    void Allocate(size_t size)
    {
        raw.assign(size + 64, 0);
        const uintptr_t p = (uintptr_t)raw.data();
        data = raw.data() + ((64 - (p & 63)) & 63);
    }
};

// ─── MP4: minih264 (H.264 Constrained Baseline) + minimp4 ─────────────────────

// Fixed-point (16.16) RGB -> limited-range Y'CbCr for one luma/chroma matrix.
struct YuvMatrix { int yr, yg, yb, ur, ug, ub, vr, vg, vb; };

YuvMatrix MakeYuvMatrix(double kr, double kb)
{
    const double kg = 1.0 - kr - kb;
    auto q = [](double v) { return (int)std::lround(v * 65536.0 / 255.0); };
    return {
        q(219.0 * kr), q(219.0 * kg), q(219.0 * kb),
        q(-112.0 * kr / (1.0 - kb)), q(-112.0 * kg / (1.0 - kb)), q(112.0),
        q(112.0), q(-112.0 * kg / (1.0 - kr)), q(-112.0 * kb / (1.0 - kr)),
    };
}

inline unsigned char ClampByte(int v) { return (unsigned char)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

// RGBA8 (top-down, tightly packed) -> planar 4:2:0; chroma from the 2x2 mean.
// Width and height are even.
void RgbaToYuv420(const unsigned char* rgba, int w, int h, const YuvMatrix& m,
                  unsigned char* Y, int yStride, unsigned char* U, unsigned char* V, int cStride)
{
    auto luma = [&](const unsigned char* p) {
        return ClampByte(16 + ((m.yr * p[0] + m.yg * p[1] + m.yb * p[2] + 32768) >> 16));
    };
    // Sums of four pixels: scale by 1/4 in the shift. The bias keeps the
    // shifted value non-negative (Cb/Cr coefficients can be negative).
    const int bias = (128 << 18) + (1 << 17);

    for (int y = 0; y < h; y += 2) {
        const unsigned char* row0 = rgba + (size_t)y * w * 4;
        const unsigned char* row1 = row0 + (size_t)w * 4;
        unsigned char* y0 = Y + (size_t)y * yStride;
        unsigned char* y1 = y0 + yStride;
        unsigned char* u  = U + (size_t)(y / 2) * cStride;
        unsigned char* v  = V + (size_t)(y / 2) * cStride;
        for (int x = 0; x < w; x += 2) {
            const unsigned char* a = row0 + x * 4;
            const unsigned char* b = a + 4;
            const unsigned char* c = row1 + x * 4;
            const unsigned char* d = c + 4;
            y0[x] = luma(a); y0[x + 1] = luma(b);
            y1[x] = luma(c); y1[x + 1] = luma(d);
            const int R = a[0] + b[0] + c[0] + d[0];
            const int G = a[1] + b[1] + c[1] + d[1];
            const int B = a[2] + b[2] + c[2] + d[2];
            u[x / 2] = ClampByte((m.ur * R + m.ug * G + m.ub * B + bias) >> 18);
            v[x / 2] = ClampByte((m.vr * R + m.vg * G + m.vb * B + bias) >> 18);
        }
    }
}

int Seek64(FILE* f, int64_t offset)
{
#ifdef _WIN32
    return _fseeki64(f, offset, SEEK_SET);
#else
    return fseeko(f, (off_t)offset, SEEK_SET);
#endif
}

class Mp4Backend final : public VideoBackend {
public:
    ~Mp4Backend() override { Release(); }

    bool Open(const std::string& path, const VideoOptions& opt, std::string& error) override
    {
        w_ = opt.width;
        h_ = opt.height;
        if (w_ < 16 || h_ < 16 || (w_ & 1) || (h_ & 1)) {
            error = "MP4 frame size must be even and at least 16 x 16";
            return false;
        }
        if (((w_ + 15) / 16) * ((h_ + 15) / 16) > VideoEncoder::kMaxMp4Macroblocks) {
            error = "frame too large for MP4";
            return false;
        }
        if (opt.fps <= 0 || 90000 % opt.fps != 0) {
            error = "unsupported MP4 frame rate";
            return false;
        }
        ticksPerFrame_ = 90000 / opt.fps;   // minimp4 timestamps use a 90 kHz clock
        qp_ = opt.mp4Qp < 10 ? 10 : (opt.mp4Qp > 51 ? 51 : opt.mp4Qp);

        // minih264 writes no colour description, so players fall back to the
        // usual convention for untagged video: BT.709 for HD, BT.601 for SD.
        matrix_ = (w_ >= 1280 || h_ > 576) ? MakeYuvMatrix(0.2126, 0.0722)
                                           : MakeYuvMatrix(0.299, 0.114);

        file_ = std::fopen(path.c_str(), "wb");
        if (!file_) {
            error = FileError("cannot create", path);
            return false;
        }
        created_ = true;

        mux_ = MP4E_open(/*sequential_mode_flag=*/0, /*enable_fragmentation=*/0, this, &Mp4Backend::Write);
        if (!mux_ || mp4_h26x_write_init(&writer_, mux_, w_, h_, /*is_hevc=*/0) != MP4E_STATUS_OK) {
            error = "cannot start the MP4 container";
            return false;
        }
        writerInit_ = true;

        H264E_create_param_t cp{};
        cp.width  = w_;
        cp.height = h_;
        cp.gop    = opt.fps * 2;          // a key frame every 2 s keeps seeking quick
        cp.const_input_flag = 1;          // lets the size be any even value, not just x16
        cp.enableNEON = 1;
#if H264E_SVC_API
        cp.num_layers = 1;
#endif
        // vbv_size_bytes = 0 disables rate control: constant quantiser instead.
        int persistSize = 0, scratchSize = 0;
        int err = H264E_sizeof(&cp, &persistSize, &scratchSize);
        if (err == H264E_STATUS_SUCCESS) {
            persist_.Allocate((size_t)persistSize);
            scratch_.Allocate((size_t)scratchSize);
            err = H264E_init((H264E_persist_t*)persist_.data, &cp);
        }
        if (err != H264E_STATUS_SUCCESS) {
            error = "cannot start the H.264 encoder (error " + std::to_string(err) + ")";
            return false;
        }

        // The SIMD paths want 8-byte aligned planes and strides.
        yStride_ = (w_ + 15) & ~15;
        cStride_ = (w_ / 2 + 15) & ~15;
        const size_t ySize = (size_t)yStride_ * h_;
        const size_t cSize = (size_t)cStride_ * (h_ / 2);
        yuv_.Allocate(ySize + 2 * cSize);
        return true;
    }

    bool AddFrame(const unsigned char* rgba, int /*index*/, std::string& error) override
    {
        const size_t ySize = (size_t)yStride_ * h_;
        const size_t cSize = (size_t)cStride_ * (h_ / 2);
        H264E_io_yuv_t io{};
        io.yuv[0] = yuv_.data;                 io.stride[0] = yStride_;
        io.yuv[1] = yuv_.data + ySize;         io.stride[1] = cStride_;
        io.yuv[2] = yuv_.data + ySize + cSize; io.stride[2] = cStride_;
        RgbaToYuv420(rgba, w_, h_, matrix_, io.yuv[0], yStride_, io.yuv[1], io.yuv[2], cStride_);

        H264E_run_param_t rp{};
        rp.frame_type   = H264E_FRAME_TYPE_DEFAULT;
        rp.encode_speed = 2;                   // close to the best quality, well short of the slowest
        rp.qp_min = rp.qp_max = qp_;

        unsigned char* coded = nullptr;
        int codedSize = 0;
        const int err = H264E_encode((H264E_persist_t*)persist_.data, (H264E_scratch_t*)scratch_.data,
                                     &rp, &io, &coded, &codedSize);
        if (err != H264E_STATUS_SUCCESS) {
            error = "H.264 encoding failed (error " + std::to_string(err) + ")";
            return false;
        }
        if (mp4_h26x_write_nal(&writer_, coded, codedSize, (unsigned)ticksPerFrame_) != MP4E_STATUS_OK) {
            error = writeFailed_ ? "cannot write the video file" : "cannot add the frame to the MP4";
            return false;
        }
        return true;
    }

    bool Close(std::string& error) override
    {
        const bool muxOk = MP4E_close(mux_) == MP4E_STATUS_OK && !writeFailed_;
        mux_ = nullptr;
        mp4_h26x_write_close(&writer_);
        writerInit_ = false;
        const bool fileOk = std::fclose(file_) == 0;
        file_ = nullptr;
        if (!muxOk || !fileOk) {
            error = "cannot write the video file";
            return false;
        }
        return true;
    }

private:
    void Release()
    {
        if (mux_)        MP4E_close(mux_);
        if (writerInit_) mp4_h26x_write_close(&writer_);
        if (file_)       std::fclose(file_);
        mux_ = nullptr;
        writerInit_ = false;
        file_ = nullptr;
    }

    // minimp4 output callback: returns non-zero on failure. Seeks only when
    // minimp4 jumps (it patches the header once at the end), since a seek
    // flushes stdio's buffer.
    static int Write(int64_t offset, const void* buffer, size_t size, void* token)
    {
        Mp4Backend* self = static_cast<Mp4Backend*>(token);
        if (offset != self->filePos_ && Seek64(self->file_, offset) != 0) {
            self->writeFailed_ = true;
            return 1;
        }
        if (std::fwrite(buffer, 1, size, self->file_) != size) {
            self->writeFailed_ = true;
            self->filePos_ = -1;
            return 1;
        }
        self->filePos_ = offset + (int64_t)size;
        return 0;
    }

    FILE*              file_ = nullptr;
    int64_t            filePos_ = 0;
    bool               writeFailed_ = false;
    MP4E_mux_t*        mux_ = nullptr;
    mp4_h26x_writer_t  writer_{};
    bool               writerInit_ = false;
    AlignedBuffer      persist_, scratch_, yuv_;
    YuvMatrix          matrix_{};
    int w_ = 0, h_ = 0, yStride_ = 0, cStride_ = 0, ticksPerFrame_ = 0, qp_ = 20;
};

// ─── GIF: gif-h (per-frame palette, only changed pixels stored) ───────────────

class GifBackend final : public VideoBackend {
public:
    ~GifBackend() override
    {
        if (writer_.f) GifEnd(&writer_);
    }

    bool Open(const std::string& path, const VideoOptions& opt, std::string& error) override
    {
        // Browsers stretch GIF frame delays under 2/100 s to 10/100 s.
        if (opt.fps <= 0 || opt.fps > 50) {
            error = "GIF frame rate must be at most 50 fps";
            return false;
        }
        w_ = opt.width;
        h_ = opt.height;
        fps_ = opt.fps;
        dither_ = opt.gifDither;
        // A non-zero delay here makes gif-h write the "loop forever" block.
        if (!GifBegin(&writer_, path.c_str(), (uint32_t)w_, (uint32_t)h_, DelayCs(0), 8, dither_)) {
            error = FileError("cannot create", path);
            return false;
        }
        created_ = true;
        return true;
    }

    bool AddFrame(const unsigned char* rgba, int index, std::string& error) override
    {
        GifWriteFrame(&writer_, rgba, (uint32_t)w_, (uint32_t)h_, DelayCs(index), 8, dither_);
        if (std::ferror(writer_.f)) {
            error = "cannot write the GIF file";
            return false;
        }
        return true;
    }

    bool Close(std::string& error) override
    {
        const bool ok = !std::ferror(writer_.f);
        GifEnd(&writer_);   // writes the trailer, closes the file and frees memory
        if (!ok) error = "cannot write the GIF file";
        return ok;
    }

private:
    // GIF delays are whole hundredths of a second: alternate the rounding so
    // the average frame rate is exact (30 fps -> 3, 3, 4, 3, 3, 4, ...).
    uint32_t DelayCs(int index) const
    {
        const auto at = [&](int i) { return (long)std::lround(i * 100.0 / fps_); };
        return (uint32_t)(at(index + 1) - at(index));
    }

    GifWriter writer_{};
    int  w_ = 0, h_ = 0, fps_ = 25;
    bool dither_ = false;
};

} // namespace

// ─── VideoEncoder ───────────────────────────────────────────────────────────

VideoEncoder::VideoEncoder() = default;

VideoEncoder::~VideoEncoder()
{
    Abort();
}

bool VideoEncoder::Open(const std::string& path, const VideoOptions& opt, std::string& error)
{
    Abort();
    if (opt.width <= 0 || opt.height <= 0) {
        error = "invalid frame size";
        return false;
    }

    std::unique_ptr<VideoBackend> backend;
    if (opt.format == VideoFormat::MP4) backend.reset(new Mp4Backend());
    else                                backend.reset(new GifBackend());

    bool ok = false;
    try {
        ok = backend->Open(path, opt, error);
    } catch (const std::bad_alloc&) {
        error = "out of memory";
    }
    if (!ok) {
        const bool created = backend->CreatedFile();
        backend.reset();                      // closes the file before deleting it
        if (created) std::remove(path.c_str());
        return false;
    }

    backend_ = std::move(backend);
    opt_     = opt;
    path_    = path;
    frames_  = 0;
    return true;
}

bool VideoEncoder::AddFrame(const unsigned char* rgba, std::string& error)
{
    if (!backend_) {
        error = "no video is being recorded";
        return false;
    }
    if (!backend_->AddFrame(rgba, frames_, error)) {
        Abort();
        return false;
    }
    ++frames_;
    return true;
}

bool VideoEncoder::Close(std::string& error)
{
    if (!backend_) {
        error = "no video is being recorded";
        return false;
    }
    if (frames_ == 0) {
        error = "no frames were recorded";
        Abort();
        return false;
    }
    const bool ok = backend_->Close(error);
    backend_.reset();
    if (!ok) std::remove(path_.c_str());
    return ok;
}

void VideoEncoder::Abort()
{
    if (!backend_) return;
    backend_.reset();
    std::remove(path_.c_str());
}
