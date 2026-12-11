#pragma once
#include <memory>
#include <string>

// Streams RGBA frames into an MP4 (H.264) file or an animated GIF.
//
// The encoders are small public-domain single-header libraries compiled into
// the app (minih264 + minimp4 for MP4, gif-h for GIF), so recording needs no
// external tools and behaves the same natively and in the browser.
enum class VideoFormat { MP4 = 0, GIF = 1 };

struct VideoOptions {
    VideoFormat format = VideoFormat::MP4;
    int  width   = 0;       // frame size in pixels; both must be even for MP4
    int  height  = 0;
    int  fps     = 30;      // MP4 needs a rate that divides 90000 (all common ones do)
    int  mp4Qp   = 20;      // H.264 quantiser: 10 = best quality ... 51 = smallest file
    bool gifDither = false; // Floyd-Steinberg dithering: smoother gradients, larger file
};

class VideoBackend;

class VideoEncoder {
public:
    VideoEncoder();
    ~VideoEncoder();                         // discards an unfinished file
    VideoEncoder(const VideoEncoder&)            = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;

    // Creates the file and sets up the encoder. On failure nothing is left open
    // and `error` says why.
    bool Open(const std::string& path, const VideoOptions& opt, std::string& error);

    // Encodes one frame: tightly packed, top-down RGBA8 of exactly the size
    // given to Open(). The alpha channel is ignored. On failure the file is
    // discarded and `error` says why.
    bool AddFrame(const unsigned char* rgba, std::string& error);

    // Finalises and closes the file. On failure the file is discarded.
    bool Close(std::string& error);

    // Closes and deletes an unfinished file.
    void Abort();

    bool IsOpen()     const { return backend_ != nullptr; }
    int  FrameCount() const { return frames_; }
    const VideoOptions& Options() const { return opt_; }
    const std::string&  Path()    const { return path_; }

    // Largest frame the MP4 encoder accepts (H.264 level 5.1: 36864 16x16
    // macroblocks, e.g. 4096 x 2304). Callers scale bigger frames down first.
    static constexpr int kMaxMp4Macroblocks = 36864;

private:
    std::unique_ptr<VideoBackend> backend_;
    VideoOptions opt_;
    std::string  path_;
    int          frames_ = 0;
};
