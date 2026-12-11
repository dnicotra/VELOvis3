#include "App.hpp"

#include "rlImGui.h"
#include "imgui.h"
#include "raymath.h"
#include <cstdio>
#include <cfloat>
#include <cmath>
#include <algorithm>
#include <ctime>
#include <filesystem>
#include <stdexcept>

// Directory (relative to the working directory) that holds the event JSON.
// The same relative path resolves on native disk and in the Emscripten
// virtual filesystem (assets/ is preloaded there via --preload-file).
static const char* kEventsDir = "assets/events";

// ─── Web (Emscripten) interop ──────────────────────────────────────────────────
// The HTML shell owns a #canvas-container that flexes to fill the page; the
// <canvas> framebuffer is sized in physical pixels for crisp HiDPI rendering,
// while its CSS display size stays in logical pixels.
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
EM_JS(int,    canvas_width,       (), { return document.getElementById('canvas-container').clientWidth;  });
EM_JS(int,    canvas_height,      (), { return document.getElementById('canvas-container').clientHeight; });
EM_JS(int,    canvas_buf_width,   (), { return document.getElementById('canvas').width;  });
EM_JS(int,    canvas_buf_height,  (), { return document.getElementById('canvas').height; });
EM_JS(double, device_pixel_ratio, (), { return window.devicePixelRatio || 1.0; });
EM_JS(void,   set_canvas_css_size, (int w, int h), {
    Module.canvas.style.width  = w + 'px';
    Module.canvas.style.height = h + 'px';
});
EM_JS(void, download_file, (const char* namePtr, const unsigned char* dataPtr, int dataSize, const char* mimePtr), {
    const name = UTF8ToString(namePtr);
    const mime = UTF8ToString(mimePtr);
    const bytes = HEAPU8.slice(dataPtr, dataPtr + dataSize);
    const blob = new Blob([bytes], { type: mime });
    const url = URL.createObjectURL(blob);
    const link = document.createElement('a');
    link.href = url;
    link.download = name;
    document.body.appendChild(link);
    link.click();
    link.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
});
// Offers a file from the in-memory filesystem as a download, reading it from
// there directly so a large video is never copied onto the wasm heap.
// Returns 0 on failure.
EM_JS(int, download_fs_file, (const char* pathPtr, const char* mimePtr), {
    try {
        const path = UTF8ToString(pathPtr);
        const blob = new Blob([FS.readFile(path)], { type: UTF8ToString(mimePtr) });
        const url = URL.createObjectURL(blob);
        const link = document.createElement('a');
        link.href = url;
        link.download = path.split('/').pop();
        document.body.appendChild(link);
        link.click();
        link.remove();
        // Generous delay: revoking early can cancel a large download in some browsers.
        setTimeout(() => URL.revokeObjectURL(url), 60000);
        return 1;
    } catch (e) {
        console.error(e);
        return 0;
    }
});
#endif

// Image formats supported by this raylib build's ExportImage() (see config.h:
// SUPPORT_FILEFORMAT_*). Keep in sync if that configuration changes.
// `alpha` marks formats whose files viewers reliably read with transparency.
// (raylib can write a 32-bit BMP, but most viewers ignore its alpha channel.)
struct ScreenshotFormat { const char* ext; const char* label; const char* mime; bool alpha; };
static const ScreenshotFormat kScreenshotFormats[] = {
    { ".png", "PNG", "image/png", true  },
    { ".bmp", "BMP", "image/bmp", false },
    { ".qoi", "QOI", "image/qoi", true  },
};
static constexpr int kScreenshotFormatCount = (int)(sizeof(kScreenshotFormats) / sizeof(kScreenshotFormats[0]));

// ─── Video export options ──────────────────────────────────────────────────────
// Indexed by VideoFormat. GIF frame delays are whole hundredths of a second and
// browsers stretch anything under 2/100 s, so GIF tops out at 50 fps.
struct VideoFormatInfo { const char* label; const char* ext; const char* mime; int maxFps; };
static const VideoFormatInfo kVideoFormats[] = {
    { "MP4 (H.264)", ".mp4", "video/mp4", 60 },
    { "GIF",         ".gif", "image/gif", 50 },
};
static const int kVideoFpsOptions[] = {15, 20, 24, 25, 30, 50, 60};

// Output size relative to the canvas. Scaling down also smooths edges, as the
// capture is filtered rather than subsampled.
struct VideoScale { const char* label; float factor; };
static const VideoScale kVideoScales[] = {
    {"100%", 1.0f}, {"75%", 0.75f}, {"50%", 0.5f}, {"33%", 1.0f / 3.0f}, {"25%", 0.25f},
};

// MP4 quality presets as H.264 quantisers (lower = better and larger).
struct VideoQuality { const char* label; int qp; };
static const VideoQuality kVideoQualities[] = {
    {"Standard", 26}, {"High", 20}, {"Very high", 15},
};

enum VideoLength { VIDEO_LENGTH_ORBIT = 0, VIDEO_LENGTH_FIXED, VIDEO_LENGTH_MANUAL, VIDEO_LENGTH_COUNT };
static const char* const kVideoLengths[] = {"One orbit (loops)", "Fixed length", "Until stopped"};

static const char* const kOrbitAxes[]     = {"Vertical (y)", "Beam (z)", "Horizontal (x)"};
static const char* const kOrbitPivots[]   = {"Event centre", "Origin (0,0,0)"};
static const char* const kOrbitPatterns[] = {"Continuous", "Swing"};
static_assert(sizeof(kOrbitAxes)     / sizeof(*kOrbitAxes)     == ORBIT_AXIS_COUNT,    "orbit axis names out of sync");
static_assert(sizeof(kOrbitPivots)   / sizeof(*kOrbitPivots)   == ORBIT_PIVOT_COUNT,   "orbit pivot names out of sync");
static_assert(sizeof(kOrbitPatterns) / sizeof(*kOrbitPatterns) == ORBIT_PATTERN_COUNT, "orbit pattern names out of sync");
static_assert(sizeof(kVideoLengths)  / sizeof(*kVideoLengths)  == VIDEO_LENGTH_COUNT,  "video length names out of sync");

template <typename T, int N> static constexpr int CountOf(const T (&)[N]) { return N; }

static int VideoFps(const AppState& s)
{
    const int f = s.videoFormat;
    return std::min(s.videoFps[f], kVideoFormats[f].maxFps);
}

// Output frame size for a framebuffer: scaled, even (H.264 4:2:0 needs it),
// and for MP4 small enough for the encoder's largest level.
static void VideoFrameSize(const AppState& s, int fbW, int fbH, int& w, int& h)
{
    const bool mp4 = s.videoFormat == (int)VideoFormat::MP4;
    float factor = kVideoScales[s.videoScale[s.videoFormat]].factor;
    for (;;) {
        w = std::max(16, (int)(fbW * factor) & ~1);
        h = std::max(16, (int)(fbH * factor) & ~1);
        if (!mp4 || ((w + 15) / 16) * ((h + 15) / 16) <= VideoEncoder::kMaxMp4Macroblocks) return;
        factor *= 0.98f;
    }
}

static std::string CaptureFileName(int serial, const char* ext)
{
    std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif

    char name[96];
    std::snprintf(name, sizeof(name), "VELOvis3_%04d%02d%02d_%02d%02d%02d_%03d%s",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec, serial, ext);
    return name;
}

// Screen-size helpers: on the web, GetRenderWidth/Height track the physical
// framebuffer and are updated by SetWindowSize; GetScreenWidth is stale after a
// resize. On native, the two are equivalent.
#ifdef __EMSCRIPTEN__
static inline int SW() { return GetRenderWidth();  }
static inline int SH() { return GetRenderHeight(); }
#else
static inline int SW() { return GetScreenWidth();  }
static inline int SH() { return GetScreenHeight(); }
#endif

// ─── Lifecycle ─────────────────────────────────────────────────────────────────

App::App()
{
    SetConfigFlags(FLAG_MSAA_4X_HINT);

#ifdef __EMSCRIPTEN__
    double dpr = device_pixel_ratio();
    dpiScale   = (float)dpr;
    int cssW   = canvas_width();
    int cssH   = canvas_height();
    int w      = (int)(cssW * dpr + 0.5);
    int h      = (int)(cssH * dpr + 0.5);
#else
    SetConfigFlags(FLAG_WINDOW_HIGHDPI | FLAG_WINDOW_RESIZABLE);
    int w = 1280;
    int h = 720;
#endif
    SetTraceLogLevel(LOG_WARNING); // quiet raylib's INFO spam
    InitWindow(w, h, "VELOvis");
    SetExitKey(KEY_NULL);          // don't let ESC close the window
    SetTargetFPS(60);

#ifdef __EMSCRIPTEN__
    // Pin the CSS display size to logical pixels; the framebuffer is already physical.
    set_canvas_css_size(cssW, cssH);
#endif

    rlImGuiSetup(true);            // true = apply the Dear ImGui dark theme

#ifdef __EMSCRIPTEN__
    if (dpr > 1.0) {
        ImGui::GetStyle().ScaleAllSizes((float)dpr);
        ImGui::GetIO().FontGlobalScale = (float)dpr;
    }
#endif

    lastW = SW();
    lastH = SH();

    // Phone-sized screens (any orientation) get a compact layout: the control
    // panel starts collapsed and shows touch instead of keyboard hints.
    mobileLayout = fminf((float)SW(), (float)SH()) / dpiScale < 500.0f;

    // Default camera; overwritten by FrameEvent() once an event is loaded.
    state.camera.position   = {0.0f, 0.0f, 400.0f};
    state.camera.target     = {0.0f, 0.0f, 0.0f};
    state.camera.up         = {0.0f, 1.0f, 0.0f};
    state.camera.fovy       = 45.0f;
    state.camera.projection = CAMERA_PERSPECTIVE;

    // Populate the dropdown and open the first event so there's something to see.
    RefreshEventList();
    if (!state.eventFiles.empty())
        LoadEvent(0);

    // Anything printed to stdout/stderr shows up in the web console pane.
    printf("VELOvis started: %d x %d (dpi scale %.2f), %zu event files\n",
           SW(), SH(), dpiScale, state.eventFiles.size());
    fflush(stdout);
}

App::~App()
{
    if (recording)
        StopRecording();   // keep what was captured when the window closes mid-recording
    rlImGuiShutdown();
    // Free the scene's GPU meshes while the GL context still exists. Members
    // are destroyed only after this body returns, i.e. after CloseWindow(), and
    // a GpuBatch destroyed then would UnloadMesh() on a dead context (segfault).
    scene.Clear();
    CloseWindow();
}

bool App::ShouldClose() const
{
    return WindowShouldClose();
}

// ─── Event loading ─────────────────────────────────────────────────────────────

void App::RefreshEventList()
{
    state.eventFiles.clear();
    try {
        for (const auto& entry : std::filesystem::directory_iterator(kEventsDir)) {
            if (entry.is_regular_file() && entry.path().extension() == ".json")
                state.eventFiles.push_back(entry.path().filename().string());
        }
    } catch (const std::exception& e) {
        printf("could not list %s: %s\n", kEventsDir, e.what());
    }
    std::sort(state.eventFiles.begin(), state.eventFiles.end());
}

void App::LoadEvent(int index)
{
    if (index < 0 || index >= (int)state.eventFiles.size())
        return;

    const std::string path = std::string(kEventsDir) + "/" + state.eventFiles[index];
    try {
        state.event        = velo::EventReader::LoadFromFile(path);
        state.selectedEvent = index;
        state.hasEvent      = true;
        scene.SetEvent(state.event);
        // Frame the first event; keep the user's camera on later switches, but
        // still refresh the movement-speed scale for the new event's extent.
        if (!framedOnce) { FrameEvent(); framedOnce = true; }
        else             { UpdateViewScale(); }
        printf("loaded %s: %zu hits, %zu particles\n",
               path.c_str(), state.event.x.size(), state.event.montecarlo.particles.size());
    } catch (const std::exception& e) {
        printf("failed to load %s: %s\n", path.c_str(), e.what());
        state.hasEvent = false;
    }
    fflush(stdout);
}

// Look direction from yaw/pitch. Shared by FrameEvent and UpdateFlyCamera.
static Vector3 ForwardDir(float yaw, float pitch)
{
    const float cp = cosf(pitch);
    return Vector3{cp * sinf(yaw), sinf(pitch), cp * cosf(yaw)};
}

static Vector3 BoxCenter(const BoundingBox& bb)
{
    return Vector3{
        (bb.min.x + bb.max.x) * 0.5f,
        (bb.min.y + bb.max.y) * 0.5f,
        (bb.min.z + bb.max.z) * 0.5f,
    };
}

void App::UpdateViewScale()
{
    if (scene.Empty()) return;
    const BoundingBox bb = scene.Bounds();
    const float ext = fmaxf(bb.max.x - bb.min.x, fmaxf(bb.max.y - bb.min.y, bb.max.z - bb.min.z));
    state.viewScale = fmaxf(ext, 1.0f);
}

void App::FrameEvent()
{
    if (scene.Empty()) return;
    UpdateViewScale();

    const Vector3 center = BoxCenter(scene.Bounds());

    // Keep the current look direction; back the eye off so the whole event fits.
    // The framing is in the fly camera's own frame, so also unwind any orbit
    // rotation (smoothly, alongside the eased camera move).
    const float dist = state.viewScale * 1.2f + 1.0f;
    state.camPos = Vector3Subtract(center, Vector3Scale(ForwardDir(state.camYaw, state.camPitch), dist));
    camOrbit.ResetView(true);
}

// ─── Automatic orbit ─────────────────────────────────────────────────────────

Vector3 App::OrbitPivot() const
{
    if (state.orbit.pivot == ORBIT_PIVOT_ORIGIN || scene.Empty())
        return Vector3{0.0f, 0.0f, 0.0f};
    return BoxCenter(scene.Bounds());
}

void App::SetOrbitEnabled(bool on)
{
    if (on == state.orbit.enabled) return;
    state.orbit.enabled = on;
    // A fresh start (rather than resuming while it is still easing to a stop)
    // begins a new cycle, so a swing is centred on the current view.
    if (on && !camOrbit.Moving()) {
        camOrbit.Restart();
        if (state.orbit.aimAtPivot)
            AimAtOrbitPivot();
    }
}

// Turns the fly camera (its goal pose, so the eased view swings round) to look
// straight at the pivot, keeping the eye where it is.
void App::AimAtOrbitPivot()
{
    const Vector3 eye = camOrbit.Point(state.camPos);
    Vector3 dir = Vector3Subtract(OrbitPivot(), eye);
    const float len = Vector3Length(dir);
    if (len < 1e-3f) return;
    dir = camOrbit.InverseDirection(Vector3Scale(dir, 1.0f / len));   // into the fly camera's frame

    const float yaw = atan2f(dir.x, dir.z);
    // Take the short way round from the current heading.
    state.camYaw  += remainderf(yaw - state.camYaw, 2.0f * PI);
    state.camPitch = fmaxf(-1.55f, fminf(1.55f, asinf(fmaxf(-1.0f, fminf(1.0f, dir.y)))));
}

// ─── Input ───────────────────────────────────────────────────────────────────

void App::HandleEvents()
{
    if (IsKeyDown(KEY_LEFT_CONTROL) && IsKeyPressed(KEY_Q))
        CloseWindow();
    if (IsKeyPressed(KEY_F12))
        RequestScreenshot();
    if (IsKeyPressed(KEY_F9)) {
        if (recording) StopRecording();
        else           StartRecording();
    }
    // O toggles the orbit, unless a text field has the keyboard or a loop
    // recording depends on the orbit running.
    if (IsKeyPressed(KEY_O) && !ImGui::GetIO().WantCaptureKeyboard &&
        !IsKeyDown(KEY_LEFT_CONTROL) && !(recording && recLoop))
        SetOrbitEnabled(!state.orbit.enabled);

#ifdef __EMSCRIPTEN__
    // The shell resizes the canvas framebuffer (physical pixels) whenever the
    // page layout or orientation changes; mirror any change into raylib.
    // Without GLFW_SCALE_TO_MONITOR, emscripten's glfwSetWindowSize takes raw
    // framebuffer pixels and clears the canvas CSS size — re-pin the CSS size
    // to logical pixels afterwards to keep HiDPI rendering crisp.
    int cw = canvas_buf_width(), ch = canvas_buf_height();
    if (cw != lastW || ch != lastH)
    {
        lastW = cw; lastH = ch;
        double dpr = device_pixel_ratio();
        SetWindowSize(cw, ch);
        set_canvas_css_size((int)(cw / dpr + 0.5), (int)(ch / dpr + 0.5));
    }
#endif
}

// ─── Update ────────────────────────────────────────────────────────────────────

void App::Update()
{
    // A loop recording steps the orbit by exactly 1/N of a cycle per frame
    // (none on the first), so frame N would be frame 0 again.
    if (recording && recLoop)
        camOrbit.Step(state.orbit, OrbitPivot(), recFrames == 0 ? 0.0f : recLoopStep);
    else
        camOrbit.Update(state.orbit, OrbitPivot(), frameDt);
    UpdateFlyCamera();
    scene.Update();   // rebuild any layer batches marked dirty by the UI
}

// ─── Screenshot ───────────────────────────────────────────────────────────────

void App::RequestScreenshot()
{
    screenshotPending = true;
}

bool App::TransparentScreenshot() const
{
    return state.screenshotTransparent && kScreenshotFormats[state.screenshotFormat].alpha;
}

// Renders the scene twice, over black and over white, and recovers the alpha
// from the difference. With standard alpha blending every composited pixel is
// P + (1 - A) * background, where P is the premultiplied colour and A the
// coverage; so (white - black) = 1 - A and black = P, giving straight colour
// P / A. This is exact for nested translucency (detector overlay, faded layers)
// and keeps the framebuffer's MSAA anti-aliasing, unlike an offscreen target.
// Must run inside BeginDrawing(); the caller redraws the normal frame afterwards.
Image App::RenderTransparentImage()
{
    ClearBackground(BLACK);
    DrawScene();
    Image onBlack = LoadImageFromScreen();

    ClearBackground(WHITE);
    DrawScene();
    Image onWhite = LoadImageFromScreen();

    unsigned char*       px = (unsigned char*)onBlack.data;
    const unsigned char* pw = (const unsigned char*)onWhite.data;
    const int count = onBlack.width * onBlack.height;
    for (int i = 0; i < count; ++i, px += 4, pw += 4) {
        // Average the three channels' estimates of (1 - A) to cut rounding noise.
        int diff = (pw[0] - px[0]) + (pw[1] - px[1]) + (pw[2] - px[2]);
        int a = 255 - (diff + 1) / 3;
        a = a < 0 ? 0 : (a > 255 ? 255 : a);
        for (int c = 0; c < 3; ++c) {
            int v = a ? (px[c] * 255 + a / 2) / a : 0;
            px[c] = (unsigned char)(v > 255 ? 255 : v);
        }
        px[3] = (unsigned char)a;
    }

    UnloadImage(onWhite);
    return onBlack;
}

void App::SaveScreenshot(Image image)
{
    screenshotPending = false;

    const ScreenshotFormat& fmt = kScreenshotFormats[state.screenshotFormat];
    const std::string fileName = CaptureFileName(++screenshotSerial, fmt.ext);

#ifdef __EMSCRIPTEN__
    // No in-memory export exists for non-PNG formats in this raylib build, so
    // write through the (in-memory) virtual filesystem and read the bytes back.
    if (ExportImage(image, fileName.c_str())) {
        int dataSize = 0;
        unsigned char* data = LoadFileData(fileName.c_str(), &dataSize);
        if (data && dataSize > 0) {
            download_file(fileName.c_str(), data, dataSize, fmt.mime);
            printf("Screenshot downloaded: %s\n", fileName.c_str());
        } else {
            printf("Screenshot failed\n");
        }
        UnloadFileData(data);
        remove(fileName.c_str());
    } else {
        printf("Screenshot failed: %s\n", fileName.c_str());
    }
    fflush(stdout);
#else
    if (ExportImage(image, fileName.c_str()))
        printf("Screenshot saved: %s\n", fileName.c_str());
    else
        printf("Screenshot failed: %s\n", fileName.c_str());
    fflush(stdout);
#endif

    UnloadImage(image);
}

// ─── Video recording ───────────────────────────────────────────────────────────

void App::StartRecording()
{
    if (recording || !state.hasEvent) return;

    const int fmt = state.videoFormat;
    const int fps = VideoFps(state);
    int w = 0, h = 0;
    VideoFrameSize(state, GetRenderWidth(), GetRenderHeight(), w, h);

    int   target   = 0;       // frames to capture; 0 = until stopped
    bool  loop     = false;
    float loopStep = 0.0f;
    if (state.videoLength == VIDEO_LENGTH_ORBIT) {
        const float cycle = CameraOrbit::CycleSeconds(state.orbit);
        if (cycle <= 0.0f) {
            recStatus = "Set an orbit speed to record an orbit";
            recStatusError = true;
            return;
        }
        // Exactly 1/target of a cycle per frame: the frame after the last
        // would repeat the first, so the video loops seamlessly.
        target   = std::max(2, (int)lroundf(cycle * fps));
        loop     = true;
        loopStep = 2.0f * PI / (float)target;
    } else if (state.videoLength == VIDEO_LENGTH_FIXED) {
        target = std::max(1, (int)lroundf(state.videoSeconds * fps));
    }

    VideoOptions opt;
    opt.format    = (VideoFormat)fmt;
    opt.width     = w;
    opt.height    = h;
    opt.fps       = fps;
    opt.mp4Qp     = kVideoQualities[state.videoQuality].qp;
    opt.gifDither = state.videoGifDither;

    const std::string name = CaptureFileName(++videoSerial, kVideoFormats[fmt].ext);
    std::string error;
    if (!video.Open(name, opt, error)) {
        recStatus = "Could not start recording: " + error;
        recStatusError = true;
        printf("%s\n", recStatus.c_str());
        fflush(stdout);
        return;
    }

    recording   = true;
    recFrames   = 0;
    recTarget   = target;
    recWidth    = w;
    recHeight   = h;
    recFps      = fps;
    recLoop     = loop;
    recLoopStep = loopStep;
    recStatus.clear();
    recSavedPath.clear();
    recStatusError = false;

    if (loop) {
        // Run the orbit for the loop (it is put back afterwards), and start
        // from a settled camera so nothing but the orbit moves between frames.
        recOrbitWasOn = state.orbit.enabled;
        if (!state.orbit.enabled) {
            state.orbit.enabled = true;
            camOrbit.Restart();
            if (state.orbit.aimAtPivot)
                AimAtOrbitPivot();
        }
        state.camSmoothInit = false;   // snap the eased camera onto its goal
        if (camOrbit.Resetting())
            camOrbit.ResetView(false); // and finish any reset-view blend now
    }

    // Show the recording at its real speed while the encoder keeps up.
    SetFramePacing(fps);
    printf("Recording %s: %d x %d at %d fps\n", name.c_str(), w, h, fps);
    fflush(stdout);
}

// Leaves recording mode: normal frame rate, and the orbit as it was before a
// loop recording turned it on.
void App::EndRecording()
{
    recording = false;
    SetFramePacing(0);
    if (recLoop && !recOrbitWasOn) {
        state.orbit.enabled = false;
        camOrbit.Halt();   // the loop ended where it began: stop there, no ease-out
    }
    recLoop = false;
}

void App::StopRecording()
{
    if (!recording) return;
    EndRecording();

    const std::string path   = video.Path();
    const int         frames = video.FrameCount();
    std::string error;
    if (!video.Close(error)) {
        recStatus = "Recording failed: " + error;
        recStatusError = true;
        printf("%s\n", recStatus.c_str());
        fflush(stdout);
        return;
    }

    std::error_code ec;
    const double mb = (double)std::filesystem::file_size(path, ec) / (1024.0 * 1024.0);
    char summary[96];
    std::snprintf(summary, sizeof(summary), "%d frames, %.1f s, %.1f MB",
                  frames, frames / (float)recFps, ec ? 0.0 : mb);

#ifdef __EMSCRIPTEN__
    const char* mime = kVideoFormats[(int)video.Options().format].mime;
    const bool downloaded = download_fs_file(path.c_str(), mime) != 0;
    remove(path.c_str());
    recStatus = (downloaded ? "Downloaded " : "Download failed: ") + path + " (" + summary + ")";
    recStatusError = !downloaded;
#else
    recStatus = "Saved " + path + " (" + summary + ")";
    recStatusError = false;
    recSavedPath = std::filesystem::absolute(path, ec).string();
#endif
    printf("%s\n", recStatus.c_str());
    fflush(stdout);
}

// Appends the scene just drawn (no GUI yet) to the video.
void App::CaptureVideoFrame()
{
    Image frame = LoadImageFromScreen();
    if (frame.width != recWidth || frame.height != recHeight)
        ImageResize(&frame, recWidth, recHeight);   // scaled output, or the window was resized

    std::string error;
    const bool ok = frame.data && video.AddFrame((const unsigned char*)frame.data, error);
    UnloadImage(frame);
    if (!ok) {
        EndRecording();   // the encoder has already discarded the file
        recStatus = "Recording failed: " + error;
        recStatusError = true;
        printf("%s\n", recStatus.c_str());
        fflush(stdout);
        return;
    }
    if (++recFrames == recTarget) {
        // Take the loop's last step too, so the view ends exactly where it
        // began (and an orbit that keeps running carries on seamlessly).
        if (recLoop)
            camOrbit.Step(state.orbit, OrbitPivot(), recLoopStep);
        StopRecording();
    }
}

void App::SetFramePacing(int fps)
{
#ifdef __EMSCRIPTEN__
    // The browser drives the loop: a timer at the video rate while recording,
    // otherwise the display's animation frames.
    if (fps > 0) emscripten_set_main_loop_timing(EM_TIMING_SETTIMEOUT, (int)lroundf(1000.0f / fps));
    else         emscripten_set_main_loop_timing(EM_TIMING_RAF, 1);
#else
    SetTargetFPS(fps > 0 ? fps : 60);
#endif
}

void App::UpdateFlyCamera()
{
    ImGuiIO& io = ImGui::GetIO();

    // Hold Shift for precision: slower look/pan/fly and finer dolly.
    const bool  slowMod = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    const float slow    = slowMod ? 0.2f : 1.0f;

    Vector3 forward = ForwardDir(state.camYaw, state.camPitch);
    Vector3 right   = Vector3Normalize(Vector3CrossProduct(forward, Vector3{0, 1, 0}));

    // ─── Touch gestures (web/mobile): 1 finger looks, 2 fingers pan + pinch ────
    // Deltas are normalized by screen height so the feel is device-independent.
    // Native desktop never reports touch points, so this block is inert there.
    const int touches = (GetTouchPointCount() < 2) ? GetTouchPointCount() : 2;
    if (touches > 0) {
        const Vector2 t0 = GetTouchPosition(0);
        const Vector2 t1 = (touches > 1) ? GetTouchPosition(1) : t0;

        // Frame 1 of a gesture only records positions: io.WantCaptureMouse still
        // reflects the pre-touch pointer position (there is no hover on touch),
        // so whether the gesture belongs to the UI is decided one frame later.
        if (touchFrames == 1) touchOnUi = io.WantCaptureMouse;

        // Move only while the finger count is stable; a count change re-baselines.
        if (touchFrames > 0 && !touchOnUi && touches == touchPrevCount) {
            if (touches == 1) {
                // One finger: mouse-look. A screen-height swipe turns ~3 rad.
                const float lookScale = 3.0f / (float)SH();
                state.camYaw   -= (t0.x - touchPrev[0].x) * lookScale;
                state.camPitch -= (t0.y - touchPrev[0].y) * lookScale;
                const float lim = 1.55f;
                state.camPitch = fmaxf(-lim, fminf(lim, state.camPitch));
                forward = ForwardDir(state.camYaw, state.camPitch);
                right   = Vector3Normalize(Vector3CrossProduct(forward, Vector3{0, 1, 0}));
            } else {
                // Two fingers: the midpoint drags the view plane (pan), the
                // pinch distance dollies along the look direction.
                const Vector2 mid  = {(t0.x + t1.x) * 0.5f, (t0.y + t1.y) * 0.5f};
                const Vector2 pmid = {(touchPrev[0].x + touchPrev[1].x) * 0.5f,
                                      (touchPrev[0].y + touchPrev[1].y) * 0.5f};
                const Vector3 up = Vector3CrossProduct(right, forward);
                const float pan = state.viewScale * 1.8f / (float)SH();
                state.camPos = Vector3Add(state.camPos,
                    Vector3Add(Vector3Scale(right, -(mid.x - pmid.x) * pan),
                               Vector3Scale(up,     (mid.y - pmid.y) * pan)));

                const float spread = Vector2Distance(t0, t1) - Vector2Distance(touchPrev[0], touchPrev[1]);
                state.camPos = Vector3Add(state.camPos,
                    Vector3Scale(forward, spread * state.viewScale * 2.5f / (float)SH()));
            }
        }
        touchPrev[0]   = t0;
        touchPrev[1]   = t1;
        touchPrevCount = touches;
        ++touchFrames;
    } else {
        touchPrevCount = 0;
        touchFrames    = 0;
        touchOnUi      = false;
    }

    // Don't steal the mouse while the pointer is over an ImGui window, and skip
    // the mouse path during touch: the browser synthesizes mouse events from
    // touches, which would double-apply the gesture.
    if (!io.WantCaptureMouse && touches == 0) {
        const Vector2 d = GetMouseDelta();

        // Left drag: mouse-look (FPS style) about the eye. No roll — up stays up.
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
            state.camYaw   -= d.x * 0.005f;
            state.camPitch -= d.y * 0.005f;
            const float lim = 1.55f; // just under pi/2 to avoid flipping over
            state.camPitch = fmaxf(-lim, fminf(lim, state.camPitch));
            forward = ForwardDir(state.camYaw, state.camPitch);
            right   = Vector3Normalize(Vector3CrossProduct(forward, Vector3{0, 1, 0}));
        }

        // Right/middle drag: strafe the eye across the view plane.
        if (IsMouseButtonDown(MOUSE_BUTTON_RIGHT) || IsMouseButtonDown(MOUSE_BUTTON_MIDDLE)) {
            const Vector3 up = Vector3CrossProduct(right, forward);
            const float s = state.viewScale * 0.002f * slow;
            state.camPos = Vector3Add(state.camPos,
                Vector3Add(Vector3Scale(right, -d.x * s), Vector3Scale(up, d.y * s)));
        }

        // Wheel: dolly the eye along the look direction.
        const float wheel = GetMouseWheelMove();
        if (wheel != 0.0f)
            state.camPos = Vector3Add(state.camPos,
                Vector3Scale(forward, wheel * state.viewScale * 0.08f * slow));
    }

    // WASD/QE: fly the eye. Speed scales with the scene extent so it stays usable
    // across the very elongated detector. Ctrl is reserved for shortcuts.
    if (!io.WantCaptureKeyboard && !IsKeyDown(KEY_LEFT_CONTROL)) {
        const float spd = state.viewScale * state.moveSpeed * slow * frameDt;
        Vector3 move = {0, 0, 0};
        if (IsKeyDown(KEY_W)) move = Vector3Add(move, Vector3Scale(forward, spd));
        if (IsKeyDown(KEY_S)) move = Vector3Subtract(move, Vector3Scale(forward, spd));
        if (IsKeyDown(KEY_D)) move = Vector3Add(move, Vector3Scale(right, spd));
        if (IsKeyDown(KEY_A)) move = Vector3Subtract(move, Vector3Scale(right, spd));
        if (IsKeyDown(KEY_E)) move.y += spd;
        if (IsKeyDown(KEY_Q)) move.y -= spd;
        state.camPos = Vector3Add(state.camPos, move);
    }

    // Ease the rendered pose toward the input-driven goal. The factor
    // 1 - e^(-k*dt) is framerate-independent and never overshoots; rotation eases
    // a touch faster than translation so aiming stays responsive while movement
    // and re-framing glide. Snap on the first frame to avoid a startup swoop.
    const float dt = frameDt;
    if (!state.camSmoothInit) {
        state.camPosR = state.camPos;
        state.camYawR = state.camYaw;
        state.camPitchR = state.camPitch;
        state.camSmoothInit = true;
    } else {
        const float aPos = 1.0f - expf(-12.0f * dt);
        const float aRot = 1.0f - expf(-18.0f * dt);
        state.camPosR    = Vector3Lerp(state.camPosR, state.camPos, aPos);
        state.camYawR   += (state.camYaw   - state.camYawR)   * aRot;
        state.camPitchR += (state.camPitch - state.camPitchR) * aRot;
    }

    // Carry the fly camera's pose round the orbit (identity when not orbiting).
    const Vector3 rForward = ForwardDir(state.camYawR, state.camPitchR);
    state.camera.position = camOrbit.Point(state.camPosR);
    state.camera.target   = Vector3Add(state.camera.position, camOrbit.Direction(rForward));
    state.camera.up       = camOrbit.Direction(Vector3{0, 1, 0});
}

// ─── Drawing ─────────────────────────────────────────────────────────────────

void App::DrawScene()
{
    if (!state.hasEvent) return;

    BeginMode3D(state.camera);

    scene.Draw(state.camera.position);

    if (state.showBoundingBox) {
        const BoundingBox bb = scene.Bounds();
        const Vector3 center = {
            (bb.min.x + bb.max.x) * 0.5f,
            (bb.min.y + bb.max.y) * 0.5f,
            (bb.min.z + bb.max.z) * 0.5f,
        };
        const Vector3 boxSize = {
            bb.max.x - bb.min.x, bb.max.y - bb.min.y, bb.max.z - bb.min.z,
        };
        DrawCubeWiresV(center, boxSize, Fade(GRAY, 0.35f));
    }

    EndMode3D();
}

void App::DrawOrbitGui()
{
    if (!ImGui::CollapsingHeader("Orbit"))
        return;

    OrbitSettings& o = state.orbit;
    // A loop recording needs the same orbit from its first frame to its last.
    const bool locked = recording && recLoop;
    ImGui::BeginDisabled(locked);

    bool on = o.enabled;
    if (ImGui::Checkbox("Auto orbit", &on))
        SetOrbitEnabled(on);
    if (!mobileLayout) {
        ImGui::SameLine();
        ImGui::TextDisabled("(O)");
    }

    ImGui::Combo("Axis", &o.axis, kOrbitAxes, ORBIT_AXIS_COUNT);
    ImGui::SetItemTooltip("Vertical: turntable round the event\n"
                          "Beam: round the beam line, rolling the view\n"
                          "Horizontal: tumble end over end");
    ImGui::Combo("Pivot", &o.pivot, kOrbitPivots, ORBIT_PIVOT_COUNT);
    ImGui::SetItemTooltip("Point the axis passes through: the centre of the hits, "
                          "or the nominal interaction point");
    ImGui::Combo("Motion", &o.pattern, kOrbitPatterns, ORBIT_PATTERN_COUNT);
    ImGui::SetItemTooltip("Continuous: keep turning\nSwing: rock back and forth about the starting view");
    ImGui::SliderFloat("Speed", &o.speed, 1.0f, 180.0f, "%.0f deg/s", ImGuiSliderFlags_Logarithmic);
    if (o.pattern == ORBIT_PATTERN_SWING) {
        ImGui::SetItemTooltip("Peak speed of the swing");
        ImGui::SliderFloat("Swing", &o.swingAngle, 5.0f, 180.0f, "+/- %.0f deg");
    }
    ImGui::Checkbox("Reverse", &o.reverse);
    ImGui::SameLine();
    ImGui::Checkbox("Ease in/out", &o.smooth);
    ImGui::SetItemTooltip("Speed up and slow down gently when starting and stopping");
    ImGui::Checkbox("Face pivot on start", &o.aimAtPivot);
    ImGui::SetItemTooltip("Turn to look at the pivot when the orbit starts, so the event stays centred");

    ImGui::EndDisabled();

    ImGui::TextDisabled(o.pattern == ORBIT_PATTERN_SWING ? "One swing: %.1f s" : "One turn: %.1f s",
                        CameraOrbit::CycleSeconds(o));
    ImGui::TextDisabled("Camera controls still work while orbiting");
}

void App::DrawVideoGui()
{
    if (!ImGui::CollapsingHeader("Video export"))
        return;

    ImGui::BeginDisabled(recording);   // settings are fixed once a recording starts

    if (ImGui::BeginCombo("Format", kVideoFormats[state.videoFormat].label)) {
        for (int i = 0; i < CountOf(kVideoFormats); ++i)
            if (ImGui::Selectable(kVideoFormats[i].label, i == state.videoFormat))
                state.videoFormat = i;
        ImGui::EndCombo();
    }
    const int fmt = state.videoFormat;
    const bool mp4 = fmt == (int)VideoFormat::MP4;

    int outW = 0, outH = 0;
    VideoFrameSize(state, GetRenderWidth(), GetRenderHeight(), outW, outH);
    char sizePreview[48];
    std::snprintf(sizePreview, sizeof(sizePreview), "%s  (%d x %d)",
                  kVideoScales[state.videoScale[fmt]].label, outW, outH);
    if (ImGui::BeginCombo("Size", sizePreview)) {
        for (int i = 0; i < CountOf(kVideoScales); ++i)
            if (ImGui::Selectable(kVideoScales[i].label, i == state.videoScale[fmt]))
                state.videoScale[fmt] = i;
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Relative to the window. Video uses the window's shape: resize it to change.");

    char fpsPreview[16];
    std::snprintf(fpsPreview, sizeof(fpsPreview), "%d fps", VideoFps(state));
    if (ImGui::BeginCombo("Frame rate", fpsPreview)) {
        for (int f : kVideoFpsOptions) {
            char label[16];
            std::snprintf(label, sizeof(label), "%d fps", f);
            const bool allowed = f <= kVideoFormats[fmt].maxFps;
            if (ImGui::Selectable(label, f == VideoFps(state),
                                  allowed ? 0 : ImGuiSelectableFlags_Disabled))
                state.videoFps[fmt] = f;
        }
        ImGui::EndCombo();
    }
    if (!mp4)
        ImGui::SetItemTooltip("GIF players slow down anything faster than 50 fps");

    if (mp4) {
        if (ImGui::BeginCombo("Quality", kVideoQualities[state.videoQuality].label)) {
            for (int i = 0; i < CountOf(kVideoQualities); ++i)
                if (ImGui::Selectable(kVideoQualities[i].label, i == state.videoQuality))
                    state.videoQuality = i;
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("Higher quality keeps fine tracks sharper but makes larger files");
    } else {
        ImGui::Checkbox("Dither", &state.videoGifDither);
        ImGui::SetItemTooltip("Smoother colour gradients, but noticeably larger files");
    }

    ImGui::Combo("Length", &state.videoLength, kVideoLengths, VIDEO_LENGTH_COUNT);
    if (state.videoLength == VIDEO_LENGTH_ORBIT)
        ImGui::SetItemTooltip("Exactly one orbit at the orbit settings above; the video loops "
                              "seamlessly. Turns the orbit on for the recording if it is off.");
    if (state.videoLength == VIDEO_LENGTH_FIXED)
        ImGui::SliderFloat("Seconds", &state.videoSeconds, 1.0f, 120.0f, "%.0f s",
                           ImGuiSliderFlags_Logarithmic);

    ImGui::EndDisabled();

    // What the chosen length works out to, as StartRecording() will compute it.
    const int fps = VideoFps(state);
    if (state.videoLength == VIDEO_LENGTH_ORBIT) {
        const float cycle = CameraOrbit::CycleSeconds(state.orbit);
        const int   n     = std::max(2, (int)lroundf(cycle * fps));
        ImGui::TextDisabled("%d frames, %.1f s", n, n / (float)fps);
    } else if (state.videoLength == VIDEO_LENGTH_FIXED) {
        const int n = std::max(1, (int)lroundf(state.videoSeconds * fps));
        ImGui::TextDisabled("%d frames", n);
    }

    if (!recording) {
        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.55f, 0.12f, 0.12f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.18f, 0.18f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.85f, 0.22f, 0.22f, 1.0f));
        if (ImGui::Button("Record"))
            StartRecording();
        ImGui::PopStyleColor(3);
        if (!mobileLayout) {
            ImGui::SameLine();
            ImGui::TextDisabled("(F9)");
        }
    } else {
        if (ImGui::Button("Stop"))
            StopRecording();
        ImGui::SameLine();
        if (recTarget > 0) {
            char progress[32];
            std::snprintf(progress, sizeof(progress), "%d / %d", recFrames, recTarget);
            ImGui::ProgressBar(recFrames / (float)recTarget, ImVec2(-FLT_MIN, 0.0f), progress);
        } else {
            ImGui::Text("%.1f s recorded", recFrames / (float)recFps);
        }
    }

    if (!recStatus.empty()) {
        if (recStatusError)
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.3f, 1.0f));
        ImGui::TextWrapped("%s", recStatus.c_str());
        if (recStatusError)
            ImGui::PopStyleColor();
        else if (!recSavedPath.empty())
            ImGui::SetItemTooltip("%s", recSavedPath.c_str());
    }
}

// A small badge at the top of the view while recording, with its own stop
// button: the control panel may be collapsed (it starts so on phones).
void App::DrawRecordingOverlay()
{
    if (!recording) return;

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + 8.0f * dpiScale),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.7f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##recording", nullptr, flags)) {
        // Blinking dot, drawn to sit on the text line.
        const float lineH = ImGui::GetTextLineHeight();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const bool lit = fmodf((float)GetTime(), 1.0f) < 0.6f;
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + lineH * 0.4f, p.y + lineH * 0.5f), lineH * 0.32f,
                                                    lit ? IM_COL32(235, 45, 45, 255) : IM_COL32(235, 45, 45, 70));
        ImGui::Dummy(ImVec2(lineH * 0.8f, lineH));
        ImGui::SameLine();

        const float t = recFrames / (float)recFps;
        if (recTarget > 0)
            ImGui::Text("REC  %d:%04.1f / %d:%04.1f", (int)t / 60, fmodf(t, 60.0f),
                        (int)(recTarget / (float)recFps) / 60, fmodf(recTarget / (float)recFps, 60.0f));
        else
            ImGui::Text("REC  %d:%04.1f", (int)t / 60, fmodf(t, 60.0f));
        ImGui::SameLine();
        if (ImGui::SmallButton("Stop"))
            StopRecording();
    }
    ImGui::End();
}

void App::DrawGui()
{
    // ─── Single control panel, pinned to the left edge and spanning full height ───
    // One window with collapsible sections replaces the old free-floating
    // "Controls" + "Layers" windows, which started stacked and overlapped once the
    // top window grew — making it hard to tell there were two of them.
    // On phones the fixed-width panel would cover most of the canvas: clamp its
    // width, let it collapse to just the title bar (the arrow is an easy touch
    // target), and start collapsed so the event display is the first thing seen.
    const float panelW = fminf(320.0f * dpiScale, (float)SW() * 0.85f);
    ImGui::SetNextWindowPos({0.0f, 0.0f}, ImGuiCond_Always);
    ImGui::SetNextWindowSize({panelW, (float)SH()}, ImGuiCond_Always);
    if (mobileLayout)
        ImGui::SetNextWindowCollapsed(true, ImGuiCond_Once);
    const bool panelOpen =
        ImGui::Begin("VELOvis controls", nullptr,
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (!panelOpen) {
        ImGui::End();
        if (state.hasEvent)
            scene.DrawPidLegendWindow();
        return;
    }

    const float itemW = ImGui::GetContentRegionAvail().x;

    ImGui::Text("FPS: %d", GetFPS());
    ImGui::SameLine();
#ifdef __EMSCRIPTEN__
    {
        double dpr = device_pixel_ratio();
        ImGui::Text("  %d x %d (logical)", (int)(SW() / dpr + 0.5), (int)(SH() / dpr + 0.5));
    }
#else
    ImGui::Text("  %d x %d", SW(), SH());
#endif

    // ─── Event section ───────────────────────────────────────────────────────────
    if (ImGui::CollapsingHeader("Event", ImGuiTreeNodeFlags_DefaultOpen)) {
        const char* preview = (state.selectedEvent >= 0)
            ? state.eventFiles[state.selectedEvent].c_str()
            : "(select an event)";
        ImGui::SetNextItemWidth(itemW);
        if (ImGui::BeginCombo("##eventfile", preview)) {
            for (int i = 0; i < (int)state.eventFiles.size(); ++i) {
                bool selected = (i == state.selectedEvent);
                if (ImGui::Selectable(state.eventFiles[i].c_str(), selected))
                    LoadEvent(i);
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (ImGui::Button("Refresh"))
            RefreshEventList();

        if (state.eventFiles.empty())
            ImGui::TextColored(ImVec4(1, 0.6f, 0.3f, 1), "No .json files in %s", kEventsDir);

        if (state.hasEvent) {
            ImGui::TextWrapped("\"%s\"", state.event.description.c_str());
            ImGui::Text("%zu hits, %zu MC particles",
                        state.event.x.size(), state.event.montecarlo.particles.size());
        }
    }

    // ─── View section ────────────────────────────────────────────────────────────
    if (state.hasEvent && ImGui::CollapsingHeader("View", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Checkbox("Bounding box", &state.showBoundingBox);
        float bg[3] = {state.background.r / 255.0f, state.background.g / 255.0f, state.background.b / 255.0f};
        if (ImGui::ColorEdit3("Background", bg))
            state.background = {(unsigned char)(bg[0] * 255), (unsigned char)(bg[1] * 255),
                                (unsigned char)(bg[2] * 255), 255};
        if (ImGui::Button("Reset view"))
            FrameEvent();
        ImGui::SameLine();
        if (ImGui::Button("Screenshot"))
            RequestScreenshot();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        if (ImGui::BeginCombo("##screenshotformat", kScreenshotFormats[state.screenshotFormat].label)) {
            for (int i = 0; i < kScreenshotFormatCount; ++i) {
                bool selected = (i == state.screenshotFormat);
                if (ImGui::Selectable(kScreenshotFormats[i].label, selected))
                    state.screenshotFormat = i;
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        {
            const bool alphaOk = kScreenshotFormats[state.screenshotFormat].alpha;
            ImGui::BeginDisabled(!alphaOk);
            bool transparent = state.screenshotTransparent && alphaOk;
            if (ImGui::Checkbox("Transparent background", &transparent))
                state.screenshotTransparent = transparent;
            ImGui::EndDisabled();
            ImGui::SetItemTooltip(alphaOk
                ? "Screenshots get a transparent background instead of the view colour"
                : "Not available for %s: choose PNG or QOI",
                kScreenshotFormats[state.screenshotFormat].label);
        }
        ImGui::SliderFloat("Move speed", &state.moveSpeed, 0.05f, 3.0f, "%.2f",
                           ImGuiSliderFlags_Logarithmic);
        ImGui::SliderFloat("FOV", &state.camera.fovy, 10.0f, 120.0f, "%.0f deg");
        if (mobileLayout) {
            ImGui::TextDisabled("1 finger look  -  2 fingers pan");
            ImGui::TextDisabled("pinch to dolly");
        } else {
            ImGui::TextDisabled("LMB look  RMB/MMB pan  wheel dolly");
            ImGui::TextDisabled("WASD/QE fly  -  hold Shift = slow");
        }
    }

    // ─── Orbit and video export sections ─────────────────────────────────────────
    if (state.hasEvent) {
        DrawOrbitGui();
        DrawVideoGui();
    }

    // ─── Layers section: fully customizable per-layer appearance ──────────────────
    if (state.hasEvent)
        scene.DrawInspectorUI();

    if (!mobileLayout) {
        ImGui::Separator();
        ImGui::TextDisabled("F12 screenshot  -  F9 record video");
        ImGui::TextDisabled("O orbit  -  Ctrl+Q to quit");
    }

    ImGui::End();

    if (state.hasEvent)
        scene.DrawPidLegendWindow();
}

// ─── Frame ───────────────────────────────────────────────────────────────────

void App::Frame()
{
    HandleEvents();
    // The animation clock: real time, except while recording, when each frame
    // is exactly one video frame (the first shows the view as it already is).
    frameDt = !recording ? GetFrameTime() : (recFrames == 0 ? 0.0f : 1.0f / (float)recFps);
    Update();

    BeginDrawing();

    // A transparent screenshot needs its own scene passes over fixed
    // backgrounds; run them first so the normal frame below overwrites them
    // before anything is presented.
    if (screenshotPending && TransparentScreenshot())
        SaveScreenshot(RenderTransparentImage());

    ClearBackground(state.background);
    DrawScene();

    // Capture before the GUI is drawn so the panel never appears in the image.
    if (screenshotPending)
        SaveScreenshot(LoadImageFromScreen());
    if (recording)
        CaptureVideoFrame();

    rlImGuiBegin();
#ifdef __EMSCRIPTEN__
    // rlImGui sets io.DisplaySize from GetScreenWidth(), which is stale after a
    // resize; override it with the always-current render dimensions.
    ImGui::GetIO().DisplaySize = { (float)SW(), (float)SH() };
#endif
    DrawGui();
    DrawRecordingOverlay();
    rlImGuiEnd();

    EndDrawing();
}
