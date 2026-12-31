#pragma once
#include <vector>
#include <map>
#include <string>
#include <cstdint>
#include <array>
#include <chrono>
#include <mutex>
#include <gui/widgets/bandplan.h>
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <utils/event.h>

#include <utils/opengl_include_code.h>

#define WATERFALL_RESOLUTION 1000000

namespace ImGui {
    class WaterfallVFO {
    public:
        void setOffset(double offset);
        void setCenterOffset(double offset);
        void setBandwidth(double bw);
        void setReference(int ref);
        void setSnapInterval(double interval);
        void setNotchOffset(double offset);
        void setNotchVisible(bool visible);
        void updateDrawingVars(double viewBandwidth, float dataWidth, double viewOffset, ImVec2 widgetPos, int fftHeight); // NOTE: Datawidth double???
        void draw(ImGuiWindow* window, bool selected);

        enum {
            REF_LOWER,
            REF_CENTER,
            REF_UPPER,
            _REF_COUNT
        };

        double generalOffset;
        double centerOffset;
        double lowerOffset;
        double upperOffset;
        double bandwidth;
        double snapInterval = 5000;
        int reference = REF_CENTER;

        double notchOffset = 0;
        bool notchVisible = false;

        bool leftClamped;
        bool rightClamped;

        ImVec2 rectMin;
        ImVec2 rectMax;
        ImVec2 lineMin;
        ImVec2 lineMax;
        ImVec2 wfRectMin;
        ImVec2 wfRectMax;
        ImVec2 wfLineMin;
        ImVec2 wfLineMax;
        ImVec2 lbwSelMin;
        ImVec2 lbwSelMax;
        ImVec2 rbwSelMin;
        ImVec2 rbwSelMax;
        ImVec2 wfLbwSelMin;
        ImVec2 wfLbwSelMax;
        ImVec2 wfRbwSelMin;
        ImVec2 wfRbwSelMax;
        ImVec2 notchMin;
        ImVec2 notchMax;

        bool centerOffsetChanged = false;
        bool lowerOffsetChanged = false;
        bool upperOffsetChanged = false;
        bool redrawRequired = true;
        bool lineVisible = true;
        bool bandwidthChanged = false;

        double minBandwidth;
        double maxBandwidth;
        bool bandwidthLocked;

        ImU32 color = IM_COL32(255, 255, 255, 50);

        Event<double> onUserChangedBandwidth;
        Event<double> onUserChangedNotch;
    };

    class WaterFall {
    public:
        WaterFall();

        void init();

        void draw();
        float* getFFTBuffer();
        void pushFFT();

        void updatePallette(float colors[][3], int colorCount);
        void updatePalletteFromArray(float* colors, int colorCount);

        void setCenterFrequency(double freq);
        double getCenterFrequency();

        void setBandwidth(double bandWidth);
        double getBandwidth();

        void setViewBandwidth(double bandWidth);
        double getViewBandwidth();

        void setViewOffset(double offset);
        double getViewOffset();

        void setFFTMin(float min);
        float getFFTMin();

        void setFFTMax(float max);
        float getFFTMax();

        void setWaterfallMin(float min);
        float getWaterfallMin();

        void setWaterfallMax(float max);
        float getWaterfallMax();

        void setZoom(double zoomLevel);
        void setOffset(double zoomOffset);

        void autoRange();

        void selectFirstVFO();

        void showWaterfall();
        void hideWaterfall();

        void showBandplan();
        void hideBandplan();

        void setFFTHeight(int height);
        int getFFTHeight();

        void setRawFFTSize(int size);

        void setFullWaterfallUpdate(bool fullUpdate);

        void setBandPlanPos(int pos);

        void setFFTHold(bool hold);
        void setFFTHoldSpeed(float speed);

        void setFFTSmoothing(bool enabled);
        void setFFTSmoothingSpeed(float speed);

        void setSNRSmoothing(bool enabled);
        void setSNRSmoothingSpeed(float speed);

        float* acquireLatestFFT(int& width);

        // [FEATURE] Full-resolution raw FFT line (before zoom/decimation) for modules that need the whole spectrum.
        // Returns NULL (and keeps nothing locked) when there is no data. Otherwise the buffer stays valid and no new
        // line can be written until releaseLatestRawFFT() is called, so keep the time between the two calls short.
        // `serial` increases with every new FFT line.
        const float* acquireLatestRawFFT(int& size, double& centerFrequency, double& bandwidth, uint64_t& serial);
        void releaseLatestRawFFT();
        void releaseLatestFFT();

        bool centerFreqMoved = false;
        bool vfoFreqChanged = false;
        bool bandplanEnabled = false;
        bandplan::BandPlan_t* bandplan = NULL;

        bool mouseInFFTResize = false;
        bool mouseInFreq = false;
        bool mouseInFFT = false;
        bool mouseInWaterfall = false;

        float selectedVFOSNR = 0.0f;

        bool centerFrequencyLocked = false;

        // [FEATURE] Subtraction of a recorded interference snapshot from the displayed spectrum (set by the Top Signals module).
        // Off by default: with subtractRfi == false nothing changes and nothing is computed.
        struct RfiLineW {
            double freq;
            float level;
        };
        bool subtractRfi = false;

        // [FEATURE] "Useful window": the receiver is only trustworthy in a part of its band (roll-off at the edges, the DC notch,
        // mirror images). With windowMask on, everything outside [windowLo, windowHi] (fractions of the receiver band, 0 = lowest
        // frequency) is covered on the FFT and on the waterfall, and no peak labels are drawn there.
        bool windowMask = false;
        float windowLo = 0.10f;
        float windowHi = 0.90f;
        float rfiMarginDb = 6.0f; // a line that is not stronger than the recorded level + margin is removed completely
        void setRfiSnapshot(const std::vector<RfiLineW>& lines, float gainDb, double f0, double f1);

        // [FEATURE] Broad interference (humps, raised noise): besides the narrow lines the snapshot has a coarse profile. excessPow[i]
        // is the LINEAR power by which the recorded spectrum stands above its own noise floor in the bin [f0 + i*stepHz, +stepHz).
        // With subtractRfi on, strength * excess (corrected for a different tuner gain) is subtracted from the live power.
        void setRfiProfile(const std::vector<float>& excessPow, double f0, double stepHz);
        void clearRfiProfile();
        void setRfiProfileStrength(float strength); // 0..1, 0 = the profile is not used

        // [FEATURE] Levels of the spectrum as the person sees it (interference subtracted, only inside the useful window when that
        // is on) for the automatic Min/Max: the noise floor (25th percentile) and the strongest peaks (99.5th percentile).
        bool measureLevels(float& floorDb, float& peakDb);

        // [FEATURE] A text report on what the snapshot subtraction does to the spectrum that is on the screen right now: levels before
        // and after in 8 parts of the screen, what is left standing after it and why it was not subtracted. For the debug log.
        std::vector<std::string> subtractionReport();

        // [FEATURE] The peaks standing 10 dB or more over the noise on the graph as it is shown (after the subtraction when that is on),
        // the strongest first, at most 8: (frequency, level). The debug log notes when one appears or disappears.
        std::vector<std::pair<double, float>> standingPeaks();

        // [FEATURE] The nearest peak beyond "from" + guard in direction dir (+1 up, -1 down) on the graph as shown. A peak is what
        // reaches the level line when that is on, otherwise 10 dB over the noise. The DC spike at the center does not count.
        bool nextPeak(double from, int dir, double guardHz, double& freq);

        // [FEATURE] "Hold ∞": the highest level every point of the graph has had since it was switched on, in its own colour. It does
        // not decay (the ordinary FFT Hold does). It follows the spectrum when the center is shifted and starts over on a zoom.
        void setMaxHold(bool on);
        bool getMaxHold() { return maxHold; }

        // [FEATURE] "Remove everything that was recorded": levelDb[i] is the full recorded level (peaks included, NaN = no data) of the
        // bin [f0 + i*stepHz, +stepHz). With wiping on, a pixel that is not more than marginDb above the record is drawn at the noise
        // floor, so only what is new (or clearly stronger than when recorded) stays on the graph and the waterfall.
        void setRfiBackground(const std::vector<float>& levelDb, double f0, double stepHz);
        void setRfiWipe(bool on, float marginDb);
        // The second, independent record: a snapshot of the screen. It is wiped together with the sweep's record, neither replaces the other.
        void setScreenBackground(const std::vector<float>& levelDb, double f0, double stepHz, float gainDb);
        void setScreenMargin(float marginDb);
        void setSnapshotUse(bool sweep, bool screen); // which of the two records is subtracted

        // [FEATURE] Mirror images are not mirrored about the displayed center but about a point a few kHz below it. The offset
        // is learned the first time an image is recognised (center moved) and then used to flag images in a still picture.
        double imageAxisOffset = 0.0; // Hz, the mirror axis is at (center - imageAxisOffset)
        bool imageAxisKnown = false;
        Event<double> onImageAxisLearned;

        // [FEATURE] Peak labels (frequency + level above FFT peaks)
        bool showPeakLabels = true;
        float peakThresholdDb = 12.0f; // Minimum height of a peak above the local noise floor

        // [FEATURE] Tools over the graph (a collapsible panel at its top left): a level line that can be dragged up and down - with it
        // on only the peaks that reach peakLineDb get a label - and two markers that show a frequency and the difference between them.
        bool peakLineOn = false;
        float peakLineDb = -60.0f;
        bool markerOn[2] = { false, false };
        double markerFreq[2] = { 0.0, 0.0 };
        bool toolsOpen = false;

        // [FEATURE] Pause: the waterfall stops scrolling, the graph stays live
        bool wfPaused = false;


        // [FEATURE] Averaging of the waterfall lines: 1 = off. The noise gets calmer and weak steady signals show as clear tracks.
        int wfAveraging = 1;
        void setWaterfallAveraging(int lines);

        // [FEATURE] "Tracks": the waterfall PICTURE is processed so that steady carriers stand out. Only what is drawn changes, not the
        // reception, the graph or any measurement.
        // 0 = normal, 1 = tracks, 2 = two halves (normal on top, tracks below), 3 = both mixed in one picture
        int wfMode = 0;
        void setWaterfallMode(int mode);

        // [FEATURE] Spectrum normalization (flattens the noise floor of the displayed FFT)
        bool normalizeSpectrum = false;
        bool normalizeRefFollowsScale = true; // true: baseline = fftMin + 20% of the scale, false: use normalizeRefDb
        float normalizeRefDb = -80.0f;        // Baseline level used when normalizeRefFollowsScale == false

        std::map<std::string, WaterfallVFO*> vfos;
        std::string selectedVFO = "";
        bool selectedVFOChanged = false;

        struct FFTRedrawArgs {
            ImVec2 min;
            ImVec2 max;
            double lowFreq;
            double highFreq;
            double freqToPixelRatio;
            double pixelToFreqRatio;
            ImGuiWindow* window;
        };

        Event<FFTRedrawArgs> onFFTRedraw;

        struct InputHandlerArgs {
            ImVec2 fftRectMin;
            ImVec2 fftRectMax;
            ImVec2 freqScaleRectMin;
            ImVec2 freqScaleRectMax;
            ImVec2 waterfallRectMin;
            ImVec2 waterfallRectMax;
            double lowFreq;
            double highFreq;
            double freqToPixelRatio;
            double pixelToFreqRatio;
        };

        bool inputHandled = false;
        bool VFOMoveSingleClick = false;
        Event<InputHandlerArgs> onInputProcess;

        enum {
            REF_LOWER,
            REF_CENTER,
            REF_UPPER,
            _REF_COUNT
        };

        enum {
            BANDPLAN_POS_BOTTOM,
            BANDPLAN_POS_TOP,
            _BANDPLAN_POS_COUNT
        };

        ImVec2 fftAreaMin;
        ImVec2 fftAreaMax;
        ImVec2 freqAreaMin;
        ImVec2 freqAreaMax;
        ImVec2 wfMin;
        ImVec2 wfMax;

    private:
        void drawWaterfall();
        void drawFFT();
        void drawVFOs();
        void drawBandPlan();
        void processInputs();
        void onPositionChange();
        void onResize();
        void updateWaterfallFb();
        void updateWaterfallTexture();
        void updateAllVFOs(bool checkRedrawRequired = false);
        bool calculateVFOSignalInfo(float* fftLine, WaterfallVFO* vfo, float& strength, float& snr);

        // [FIX] Single source of truth for the raw-FFT window that is currently on screen (in fractional bins)
        void getViewBins(double& start, double& size);
        // [FIX] Re-zooms the displayed FFT trace from the latest raw line after a pan/zoom, so it never lags behind the grid
        void refreshLatestFFT();
        // [FEATURE] Block-wise noise floor estimate, linearly interpolated to one value per pixel (no allocations)
        bool computeNoiseProfile(const float* src, float* out, int n);
        // [FEATURE] Peak search + labels
        void drawPeakLabels(const float* data, const float* noise, const float* shown, float scaleFactor, bool rebuild);

        // [FEATURE] Level line and markers
        bool processOverlayInputs(); // true while the tools use the mouse (a click on them, a drag): the waterfall then ignores it
        void drawOverlay(const float* shown, float scaleFactor, bool dataOK);
        void saveToolsConfig();
        bool strongestPeak(double& freq);
        struct ToolBtn {
            ImVec2 a;
            ImVec2 b;
            int id;
        };
        std::vector<ToolBtn> toolBtns; // rebuilt by drawOverlay, used by the mouse handling of the next frame
        ImVec2 toolsPanelMin = ImVec2(0, 0);
        ImVec2 toolsPanelMax = ImVec2(0, 0);
        bool toolsPanelVisible = false;
        int toolDrag = 0; // 0 nothing, 1 level line, 2 marker 1, 3 marker 2

        bool waterfallUpdate = false;

        uint32_t waterfallPallet[WATERFALL_RESOLUTION];

        ImVec2 widgetPos;
        ImVec2 widgetEndPos;
        ImVec2 widgetSize;

        ImVec2 lastWidgetPos;
        ImVec2 lastWidgetSize;

        ImGuiWindow* window;

        GLuint textureId;

        std::recursive_mutex buf_mtx;
        std::recursive_mutex latestFFTMtx;
        std::mutex texMtx;
        std::mutex smoothingBufMtx;

        float vRange;

        int maxVSteps;
        int maxHSteps;

        int dataWidth;           // Width of the FFT and waterfall
        int fftHeight;           // Height of the fft graph
        int waterfallHeight = 0; // Height of the waterfall

        double viewBandwidth;
        double viewOffset;

        double lowerFreq;
        double upperFreq;
        double range;

        float lastDrag;

        int vfoRef = REF_CENTER;

        // Absolute values
        double centerFreq;
        double wholeBandwidth;

        // Ranges
        float fftMin;
        float fftMax;
        float waterfallMin;
        float waterfallMax;

        //std::vector<std::vector<float>> rawFFTs;
        int rawFFTSize;
        float* rawFFTs = NULL;
        float* latestFFT = NULL;
        float* latestFFTHold = NULL;
        float* smoothingBuf = NULL;
        int currentFFTLine = 0;
        uint64_t rawFFTSerial = 0; // [FEATURE] incremented by pushFFT()
        int fftLines = 0;

        uint32_t* waterfallFb;

        bool draggingFW = false;
        int FFTAreaHeight;
        int newFFTAreaHeight;

        bool waterfallVisible = true;
        bool bandplanVisible = false;

        bool _fullUpdate = true;

        int bandPlanPos = BANDPLAN_POS_BOTTOM;

        bool fftHold = false;
        float fftHoldSpeed = 0.3f;

        bool fftSmoothing = false;
        float fftSmoothingAlpha = 0.5;
        float fftSmoothingBeta = 0.5;

        bool snrSmoothing = false;
        float snrSmoothingAlpha = 0.5;
        float snrSmoothingBeta = 0.5;

        // UI Select elements
        bool fftResizeSelect = false;
        bool freqScaleSelect = false;
        bool vfoSelect = false;
        bool vfoBorderSelect = false;
        WaterfallVFO* relatedVfo = NULL;
        ImVec2 mouseDownPos;

        ImVec2 lastMousePos;

        // [FEATURE] Preallocated buffers (resized only in onResize(), never in the draw loop)
        struct PeakCand {
            int px;
            float level;
            bool sticky = false; // not seen in the latest FFT line, kept for a moment so labels do not flicker
            double freq = 0.0;
            int kind = 0;        // 0 = normal, 1 = mirror image of another peak, 2 = moves exactly with the center (DC spike / LO leakage)
        };
        struct RefPeak {
            double freq;
            float level;
            int kind;
        };
        std::vector<RefPeak> refPeaks;       // peaks seen while the center frequency was stable
        double refCenter = 0.0;
        bool refValid = false;
        double lastCenterSeen = 0.0;
        std::chrono::steady_clock::time_point lastCenterChange;
        struct StickyPeak {
            double freq;
            float level;
            std::chrono::steady_clock::time_point last;
        };
        std::vector<StickyPeak> peakSticky;
        // [FEATURE] One label at the top of the graph per peak frequency; kept still so that it can be read
        struct LabelSlot {
            double freq;     // where the peak was measured last: the label follows a moving signal
            double drawFreq; // where the label stands (moves only when the peak moved by more than 2 pixels)
            double textFreq; // the frequency written in it (rewritten once a second)
            float level;     // shown in the label
            float pending; // highest level since the label was last rewritten
            int kind;
            std::chrono::steady_clock::time_point seen;
            std::chrono::steady_clock::time_point textAt;
        };
        std::vector<LabelSlot> labelSlots;
        static constexpr int kMaxPeakCands = 256;
        static constexpr int kMaxPeakLabels = 8;
        std::vector<float> normProfile;
        std::vector<float> normFFT;
        std::vector<float> normHold;
        std::vector<float> noiseEst;
        std::vector<PeakCand> peakCands;

        // [FEATURE] Interference snapshot (copy owned by the waterfall) and the buffers of the subtracted spectrum
        void applyRfiSubtraction(const float* src, float* dst, int n, float curGain);
        std::mutex rfiMtx;
        std::vector<RfiLineW> rfiLinesW;
        std::vector<RfiLineW> rfiLocal;
        float rfiGainW = -1.0f;
        int rfiVersion = 0;
        std::vector<double> rfiProfPrefix; // prefix sums of the excess power, size N + 1
        double rfiProfF0 = 0.0;
        double rfiProfStep = 0.0;
        float rfiProfStrength = 1.0f;
        std::vector<float> rfiBg; // the full recorded level, for wiping
        bool maxHold = false;
        std::vector<float> maxHoldBuf;
        double maxHoldLow = 0.0;
        double maxHoldBw = 0.0;
        int maxHoldKey = -1;
        void drawMaxHold(const float* shown, float scaleFactor);
        double rfiBgF0 = 0.0;
        double rfiBgStep = 0.0;
        bool rfiWipe = true;
        float rfiWipeMargin = 10.0f;
        std::vector<float> scrBg;
        double scrF0 = 0.0;
        double scrStep = 0.0;
        float scrGain = -1.0f;
        float scrMargin = 5.0f;
        bool wfSwipe = false;      // a finger is down on the waterfall
        bool pinching = false;     // two fingers zoom the view
        bool pinchHold = false;    // after a pinch nothing else happens until every finger is up
        float pinchStartDist = 1.0f;
        double pinchStartBw = 0.0;
        bool wfSwipeMoved = false; // ... and has moved far enough to be a swipe, not a tap
        double wfSwipeStart = 0.0; // view offset when it came down
        std::vector<float> wfAvgLine;
        std::vector<float> wfTrackAcc; // what stood above the local noise, averaged over the last lines
        std::vector<float> wfTrackOut;
        const float* enhanceTracks(const float* line, int n);
        void drawWaterfallButtons();
        void paintWaterfallRow(uint32_t* row, const float* line, const float* tracks); // tracks != NULL: lay them over the line
        float markerLevel[2] = { -1000.0f, -1000.0f }; // the level written at a marker (rewritten every 5 s)
        float markerPending[2] = { -1000.0f, -1000.0f };
        double markerLevelFreq[2] = { 0.0, 0.0 };
        std::chrono::steady_clock::time_point markerLevelAt[2];
        bool useSweepRec = true;
        bool useScreenRec = true;
        std::vector<float> rfiTrace;
        std::vector<float> rfiHold;
        std::vector<float> rfiWfTmp;     // a waterfall line with the interference subtracted (used by the DSP thread only)
        float rfiCurGain = -1.0f;        // tuner gain, as last read by drawFFT (for the waterfall lines)
        int lastWfRfiVer = -1;           // state of the subtraction that the waterfall picture was built with
        bool lastWfRfiOn = false;

        // [FEATURE] The noise profile, the normalized copy and the peak list are only recomputed when the data or the view changed
        // (a new FFT line arrived, pan/zoom, settings), not on every UI frame.
        std::array<double, 13> fftCacheKey = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
        bool fftCacheInvalid = true;
        bool fftCacheNoiseOK = false;
    };
};