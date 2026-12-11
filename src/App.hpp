#pragma once
#include "raylib.h"
#include "CameraOrbit.hpp"
#include "EventReader.hpp"
#include "EventScene.hpp"
#include "VideoEncoder.hpp"
#include <string>
#include <vector>

// All mutable state for the app.
struct AppState {
    // ─── Event selection ──────────────────────────────────────────────────────
    std::vector<std::string> eventFiles;   // *.json names found in assets/events
    int   selectedEvent = -1;              // index into eventFiles, -1 = none
    bool  hasEvent      = false;
    velo::VeloEvent event;

    // ─── 3D view (free-fly camera; world-up locked, no roll) ────────────────────
    Camera3D camera{};
    // Goal pose: what input drives directly.
    Vector3  camPos{0, 0, 400};             // eye position
    float    camYaw   = 0.6f;               // radians; look direction around world Y
    float    camPitch = -0.3f;              // radians; clamped near +/- pi/2
    // Rendered pose: eased toward the goal each frame for smooth motion.
    Vector3  camPosR{0, 0, 400};
    float    camYawR   = 0.6f;
    float    camPitchR = -0.3f;
    bool     camSmoothInit = false;         // snap on the first frame, ease after
    float    viewScale = 100.0f;            // scene extent, drives move/dolly speed

    float moveSpeed = 0.6f;                 // WASD/QE fly speed, as a fraction of view scale / s
    bool  showBoundingBox = true;
    Color background      = {12, 12, 16, 255};
    int   screenshotFormat = 0;             // index into kScreenshotFormats (App.cpp)
    bool  screenshotTransparent = false;    // transparent background where the format allows

    // ─── Automatic orbit ──────────────────────────────────────────────────────
    OrbitSettings orbit;

    // ─── Video export ─────────────────────────────────────────────────────────
    // Frame rate and size are kept per format (indexed by VideoFormat): GIFs
    // usually want a smaller, slower video than MP4s.
    int   videoFormat     = 0;              // VideoFormat: MP4 or GIF
    int   videoFps[2]     = {30, 25};       // frames per second
    int   videoScale[2]   = {0, 2};         // index into kVideoScales (App.cpp)
    int   videoQuality    = 1;              // index into kVideoQualities (App.cpp), MP4 only
    bool  videoGifDither  = false;
    int   videoLength     = 0;              // VideoLength (App.cpp): full orbit, fixed, until stopped
    float videoSeconds    = 10.0f;          // duration for the fixed-length mode
};

class App {
public:
    App();
    ~App();

    void Frame();             // one full frame: input -> update -> draw scene -> draw GUI
    bool ShouldClose() const;

private:
    void HandleEvents();      // platform input + web resize detection
    void Update();            // advance the simulation
    void DrawScene();         // raylib drawing
    void DrawGui();           // Dear ImGui windows
    void RequestScreenshot(); // queue a capture of the completed frame
    bool  TransparentScreenshot() const; // transparency requested and the format supports it
    Image RenderTransparentImage();      // scene-only capture with a recovered alpha channel
    void  SaveScreenshot(Image image);   // write/download image, then unload it

    void RefreshEventList();  // rescan assets/events for *.json files
    void LoadEvent(int index);// load eventFiles[index] into state.event + scene
    void UpdateViewScale();   // refresh the movement-speed scale from event bounds
    void FrameEvent();        // reposition the camera to see the loaded event
    void UpdateFlyCamera();   // mouse-look + WASD fly -> camera pose

    void    SetOrbitEnabled(bool on); // start/stop the automatic orbit
    Vector3 OrbitPivot() const;       // world point the orbit turns about
    void    AimAtOrbitPivot();        // turn the fly camera to face the pivot
    void    DrawOrbitGui();
    void    DrawVideoGui();

    void StartRecording();            // open the video file and start capturing frames
    void StopRecording();             // finish the video and save/download it
    void EndRecording();              // leave recording mode (frame rate, orbit)
    void CaptureVideoFrame();         // append the just-drawn scene to the video
    void SetFramePacing(int fps);     // run the main loop at fps (0 = normal rate)
    void DrawRecordingOverlay();      // "REC" badge with a stop button

    AppState   state;
    EventScene scene;
    bool  framedOnce = false;   // camera auto-framed on first load only
    int   lastW = 0, lastH = 0; // last known canvas size; used to detect resize on web
    float dpiScale = 1.0f;      // device pixel ratio; > 1 on HiDPI web builds
    bool  mobileLayout = false; // phone-sized screen: compact panel, touch hints
    bool  screenshotPending = false;
    int   screenshotSerial = 0;

    // Touch gesture state (web/mobile): one finger looks, two pan + pinch-dolly.
    int     touchPrevCount = 0; // touch points seen last frame
    int     touchFrames    = 0; // frames since the current gesture started
    bool    touchOnUi      = false; // gesture began over the ImGui panel
    Vector2 touchPrev[2]   = {};    // last positions of the tracked points

    CameraOrbit camOrbit;       // rotation the automatic orbit applies to the fly camera
    float frameDt = 0.0f;       // animation time step this frame (fixed while recording)

    // Video recording in progress. While recording, every frame advances the
    // animation by exactly one video frame, so the video plays back smoothly
    // however long rendering and encoding take.
    VideoEncoder video;
    bool  recording     = false;
    int   recFrames     = 0;    // frames captured so far
    int   recTarget     = 0;    // stop after this many frames; 0 = until stopped
    int   recWidth      = 0, recHeight = 0; // output size, fixed when recording starts
    int   recFps        = 30;
    bool  recLoop       = false; // recording exactly one orbit cycle
    float recLoopStep   = 0.0f;  // orbit phase per frame in a loop recording
    bool  recOrbitWasOn = false; // orbit state to restore after a loop recording
    int   videoSerial   = 0;
    std::string recStatus;       // outcome of the last recording, shown in the panel
    std::string recSavedPath;    // full path of the last saved video (desktop)
    bool  recStatusError = false;
};
