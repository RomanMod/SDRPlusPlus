#pragma once
#include <imgui/imgui.h>
#include <fftw3.h>
#include <dsp/types.h>
#include <dsp/stream.h>
#include <signal_path/vfo_manager.h>
#include <string>
#include <utils/event.h>
#include <mutex>
#include <gui/tuner.h>

#define WINDOW_FLAGS ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground

class MainWindow {
public:
    void init();
    void draw();
    void drawSidePanel();
    void setViewBandwidthSlider(float bandwidth);
    bool sdrIsRunning();
    void setFirstMenuRender();

    static float* acquireFFTBuffer(void* ctx);
    static void releaseFFTBuffer(void* ctx);

    // TODO: Replace with it's own class
    void setVFO(double freq);

    void setPlayState(bool _playing);
    bool isPlaying();

    bool lockWaterfallControls = false;
    int maxFps = 0; // [FEATURE] 0 = unlimited
    bool autoRange = false;        // [FEATURE] keep the Min/Max sliders (FFT and waterfall) adjusted to the live spectrum
    float autoRangeSpan = 35.0f;   // smallest span in dB shown above the noise floor

    // [FEATURE] Quick auto-shift buttons next to the frequency display. The motion itself is made by a module (band_ranker): it sets
    // shiftAvailable, publishes the state in shiftDir and takes over what the buttons changed (shiftChanged).
    bool shiftAvailable = false;
    bool shiftSeek = false;        // true: the shift stops at the next peak; false: it runs until stopped
    int shiftDir = 0;              // -1 back, 0 stopped, +1 forward
    int shiftSpeedId = 4;          // index into the speed list, chosen in the menu of the middle button (hold it)
    int shiftMode = 0;             // 0 = the whole scale moves, 1 = only the tuned frequency
    // Side panel buttons that act on the band_ranker module: it sets toolsAvailable, takes over the requests and publishes the state
    bool toolsAvailable = false;
    bool snapRequest = false;      // take a snapshot of the screen
    bool subtractRequest = false;  // switch the screen snapshot on / off
    bool screenOn = false;         // the screen snapshot is being subtracted
    bool fitRequest = false;       // switch the zoom to the useful window on / off
    bool fitOn = false;
    int snapSecondsLeft = 0;       // > 0 while the screen is being recorded
    bool sidePanelOpen = true;     // the panel at the right with the sliders and quick buttons can be folded away
    bool autoRangeChanged = false; // "Auto ∞" was tapped in the side panel; the module that stores the setting reads and clears it
    bool shiftChanged = false;     // the buttons changed something; the module reads it and clears the flag
    static constexpr int shiftSpeedCount = 11;
    static const char* shiftSpeedLabel(int id);
    Event<bool> onFrameStart;      // emitted at the start of every frame of the main window, before anything is drawn
    bool playButtonLocked = false;

    Event<bool> onPlayStateChange;

private:
    static void vfoAddedHandler(VFOManager::VFO* vfo, void* ctx);

    // FFT Variables
    int fftSize = 8192 * 8;
    std::mutex fft_mtx;
    fftwf_complex *fft_in, *fft_out;
    fftwf_plan fftwPlan;

    // GUI Variables
    bool firstMenuRender = true;
    bool startedWithMenuClosed = false;
    void updateAutoRange();
    float fftMin = -70.0;
    float fftMax = 0.0;
    float bw = 8000000;
    bool playing = false;
    bool showCredits = false;
    std::string audioStreamName = "";
    std::string sourceName = "";
    int menuWidth = 300;
    bool grabbingMenu = false;
    int newWidth = 300;
    int fftHeight = 300;
    bool showMenu = true;
    int tuningMode = tuner::TUNER_MODE_NORMAL;
    dsp::stream<dsp::complex_t> dummyStream;
    bool demoWindow = false;
    int selectedWindow = 0;

    bool initComplete = false;
    bool autostart = false;

    EventHandler<VFOManager::VFO*> vfoCreatedHandler;
};