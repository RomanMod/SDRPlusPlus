#include <gui/widgets/waterfall.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imutils.h>
#include <algorithm>
#include <volk/volk.h>
#include <utils/flog.h>
#include <gui/gui.h>
#include <core.h>
#include <gui/screenshot.h>
#ifdef __ANDROID__
#include <android_backend.h>
#endif
#include <gui/style.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>

float DEFAULT_COLOR_MAP[][3] = {
    { 0x00, 0x00, 0x20 },
    { 0x00, 0x00, 0x30 },
    { 0x00, 0x00, 0x50 },
    { 0x00, 0x00, 0x91 },
    { 0x1E, 0x90, 0xFF },
    { 0xFF, 0xFF, 0xFF },
    { 0xFF, 0xFF, 0x00 },
    { 0xFE, 0x6D, 0x16 },
    { 0xFF, 0x00, 0x00 },
    { 0xC6, 0x00, 0x00 },
    { 0x9F, 0x00, 0x00 },
    { 0x75, 0x00, 0x00 },
    { 0x4A, 0x00, 0x00 }
};

// TODO: Fix this hacky BS

double freq_ranges[] = {
    1.0, 2.0, 2.5, 5.0,
    10.0, 20.0, 25.0, 50.0,
    100.0, 200.0, 250.0, 500.0,
    1000.0, 2000.0, 2500.0, 5000.0,
    10000.0, 20000.0, 25000.0, 50000.0,
    100000.0, 200000.0, 250000.0, 500000.0,
    1000000.0, 2000000.0, 2500000.0, 5000000.0,
    10000000.0, 20000000.0, 25000000.0, 50000000.0
};

inline double findBestRange(double bandwidth, int maxSteps) {
    for (int i = 0; i < 32; i++) {
        if (bandwidth / freq_ranges[i] < (double)maxSteps) {
            return freq_ranges[i];
        }
    }
    return 50000000.0;
}

inline void printAndScale(double freq, char* buf) {
    double freqAbs = fabs(freq);
    if (freqAbs < 1000) {
        sprintf(buf, "%.6g", freq);
    }
    else if (freqAbs < 1000000) {
        sprintf(buf, "%.6lgK", freq / 1000.0);
    }
    else if (freqAbs < 1000000000) {
        sprintf(buf, "%.6lgM", freq / 1000000.0);
    }
    else if (freqAbs < 1000000000000) {
        sprintf(buf, "%.6lgG", freq / 1000000000.0);
    }
}

// [HELPERS-BEGIN]
// [FIX] Rewritten in double precision. The old version truncated the start bin / width to int, which shifted the
// trace by up to one FFT bin (many pixels when zoomed in) and made it "jump" relative to the frequency grid.
// Pixel i covers the bin range [start + i*factor, start + (i+1)*factor), bin k is centered on coordinate k.
inline void doZoom(double start, double width, int inSize, int outSize, const float* in, float* out) {
    if (inSize <= 0 || outSize <= 0) { return; }
    const double factor = width / (double)outSize;
    for (int i = 0; i < outSize; i++) {
        const double lo = start + ((double)i * factor);
        const double hi = lo + factor;
        long kA = (long)ceil(lo);
        long kB = (long)ceil(hi) - 1;
        float maxVal;
        if (kB < kA) {
            // Zoomed in beyond bin resolution: take the nearest bin
            long k = lrint(0.5 * (lo + hi));
            k = std::clamp<long>(k, 0, inSize - 1);
            maxVal = in[k];
        }
        else {
            kA = std::clamp<long>(kA, 0, inSize - 1);
            kB = std::clamp<long>(kB, 0, inSize - 1);
            maxVal = in[kA];
            for (long k = kA + 1; k <= kB; k++) {
                if (in[k] > maxVal) { maxVal = in[k]; }
            }
        }
        out[i] = maxVal;
    }
}

// [FIX] Number of decimals needed to show a multiple of `step` exactly when expressed in `unit`
inline int gridDecimals(double step, double unit) {
    const double s = step / unit;
    for (int d = 0; d < 9; d++) {
        const double scaled = s * pow(10.0, d);
        if (fabs(scaled - round(scaled)) < 1e-6 * std::max(1.0, fabs(scaled))) { return d; }
    }
    return 9;
}

// [FIX] Grid label: the number of decimals follows the grid step, so labels stay exact at any zoom level
// (the old "%.6g" dropped digits, e.g. 145.500100M was printed as 145.5M)
inline void printGridLabel(double freq, double step, char* buf, size_t size) {
    const double fa = fabs(freq);
    double unit;
    const char* suffix;
    if (fa < 1e3) { unit = 1.0; suffix = ""; }
    else if (fa < 1e6) { unit = 1e3; suffix = "K"; }
    else if (fa < 1e9) { unit = 1e6; suffix = "M"; }
    else { unit = 1e9; suffix = "G"; }
    snprintf(buf, size, "%.*f%s", gridDecimals(step, unit), freq / unit, suffix);
}

// [FEATURE] Peak label frequency: decimals follow the real frequency resolution (min of bin and pixel width)
inline void formatPeakFreq(double freq, double resolutionHz, char* buf, size_t size) {
    const double fa = fabs(freq);
    double unit;
    const char* suffix;
    int minDec;
    if (fa >= 1e9) { unit = 1e9; suffix = " GHz"; minDec = 3; }
    else if (fa >= 1e6) { unit = 1e6; suffix = " MHz"; minDec = 3; }
    else if (fa >= 1e3) { unit = 1e3; suffix = " kHz"; minDec = 2; }
    else { unit = 1.0; suffix = " Hz"; minDec = 0; }
    int dec = (int)ceil(log10(unit / std::max(resolutionHz, 1e-3)) - 1e-9);
    dec = std::clamp<int>(dec, minDec, 9);
    snprintf(buf, size, "%.*f%s", dec, freq / unit, suffix);
}
// [HELPERS-END]

// [FEATURE] Screen x range of the useful window (the receiver band is centered on centerFreq, wholeBandwidth wide)
static inline void windowXRange(double lowerFreq, double viewBandwidth, double centerFreq, double wholeBandwidth, float x0, float x1,
                                float lo, float hi, float& xa, float& xb) {
    const double bandLow = centerFreq - (wholeBandwidth / 2.0);
    const double fa = bandLow + ((double)lo * wholeBandwidth);
    const double fb = bandLow + ((double)hi * wholeBandwidth);
    const double sc = (double)(x1 - x0) / viewBandwidth;
    xa = (float)((double)x0 + ((fa - lowerFreq) * sc));
    xb = (float)((double)x0 + ((fb - lowerFreq) * sc));
}

namespace ImGui {
    WaterFall::WaterFall() {
        fftMin = -70.0;
        fftMax = 0.0;
        waterfallMin = -70.0;
        waterfallMax = 0.0;
        FFTAreaHeight = 300;
        newFFTAreaHeight = FFTAreaHeight;
        fftHeight = FFTAreaHeight - 50;
        dataWidth = 600;
        lastWidgetPos.x = 0;
        lastWidgetPos.y = 0;
        lastWidgetSize.x = 0;
        lastWidgetSize.y = 0;
        latestFFT = new float[dataWidth];
        latestFFTHold = new float[dataWidth];
        waterfallFb = new uint32_t[1];

        viewBandwidth = 1.0;
        wholeBandwidth = 1.0;

        updatePallette(DEFAULT_COLOR_MAP, 13);
    }

    void WaterFall::init() {
        flog::info("[waterfall] build 2026-12-21: tools panel (level line, markers), snapshot profile, useful window");
        glGenTextures(1, &textureId);
    }

    void WaterFall::drawFFT() {
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        // Calculate scaling factor
        float startLine = floorf(fftMax / vRange) * vRange;
        float vertRange = fftMax - fftMin;
        float scaleFactor = fftHeight / vertRange;
        char buf[100];

        ImU32 trace = ImGui::GetColorU32(ImGuiCol_PlotLines);
        ImU32 traceHold = ImGui::ColorConvertFloat4ToU32(gui::themeManager.fftHoldColor);
        ImU32 shadow = ImGui::GetColorU32(ImGuiCol_PlotLines, 0.2);
        ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
        float textVOffset = 10.0f * style::uiScale;

        // Vertical scale
        for (float line = startLine; line > fftMin; line -= vRange) {
            float yPos = fftAreaMax.y - ((line - fftMin) * scaleFactor);
            window->DrawList->AddLine(ImVec2(fftAreaMin.x, roundf(yPos)),
                                      ImVec2(fftAreaMax.x, roundf(yPos)),
                                      IM_COL32(50, 50, 50, 255), style::uiScale);
            sprintf(buf, "%d", (int)line);
            ImVec2 txtSz = ImGui::CalcTextSize(buf);
            window->DrawList->AddText(ImVec2(fftAreaMin.x - txtSz.x - textVOffset, roundf(yPos - (txtSz.y / 2.0))), text, buf);
        }

        // [FEATURE] Display buffers: optionally a normalized copy of the spectrum (latestFFT itself is never modified,
        // other modules read it through acquireLatestFFT())
        const float* traceBuf = latestFFT;
        const float* holdBuf = latestFFTHold;
        const float* noiseBuf = NULL;
        const bool dataOK = (latestFFT != NULL && fftLines != 0);
        const bool bufOK = ((int)normProfile.size() == dataWidth) && ((int)normFFT.size() == dataWidth) && ((int)normHold.size() == dataWidth);
        const float normRef = normalizeRefFollowsScale ? (fftMin + (0.2f * vertRange)) : normalizeRefDb;
        // [FEATURE] The waterfall shows the spectrum with the interference subtracted too: when that is switched on or off, or the
        // snapshot or its strength changes, the picture is built again from the stored raw lines.
        {
            const bool wfOn = subtractRfi;
            if (wfOn != lastWfRfiOn || (wfOn && rfiVersion != lastWfRfiVer)) {
                lastWfRfiOn = wfOn;
                lastWfRfiVer = rfiVersion;
                if (wfOn) {
                    float g0 = -1.0f;
                    if (core::modComManager.interfaceExists("rtl_sdr_ctl")) { core::modComManager.callInterface("rtl_sdr_ctl", 5, NULL, &g0); }
                    rfiCurGain = g0;
                }
                std::lock_guard<std::recursive_mutex> lck(buf_mtx);
                updateWaterfallFb();
            }
        }
        const std::array<double, 13> cacheKey = { (double)rawFFTSerial, viewOffset, viewBandwidth, (double)dataWidth,
                                                  normalizeSpectrum ? 1.0 : 0.0, fftHold ? 1.0 : 0.0, (double)normRef,
                                                  (double)peakThresholdDb, showPeakLabels ? 1.0 : 0.0, (double)fftMin, (double)fftMax, subtractRfi ? (double)(rfiVersion + 1) : 0.0,
                                                  peakLineOn ? (double)peakLineDb : -1000.0 };
        const bool dataChanged = fftCacheInvalid || (cacheKey != fftCacheKey);
        fftCacheKey = cacheKey;
        fftCacheInvalid = false;

        // [FEATURE] Source of the displayed spectrum: the live data, or the live data minus the recorded interference lines.
        // The normalization, the noise profile and the peak labels below all work on this source.
        const float* srcBuf = latestFFT;
        const float* srcHold = latestFFTHold;
        if (subtractRfi && dataOK && (int)rfiTrace.size() == dataWidth && (int)rfiHold.size() == dataWidth) {
            if (dataChanged) {
                float g = -1.0f; // tuner gain now (the snapshot is corrected for a different gain)
                if (core::modComManager.interfaceExists("rtl_sdr_ctl")) { core::modComManager.callInterface("rtl_sdr_ctl", 5, NULL, &g); }
                rfiCurGain = g;
                applyRfiSubtraction(latestFFT, rfiTrace.data(), dataWidth, g);
                if (fftHold && latestFFTHold != NULL) { applyRfiSubtraction(latestFFTHold, rfiHold.data(), dataWidth, g); }
            }
            srcBuf = rfiTrace.data();
            if (fftHold && latestFFTHold != NULL) { srcHold = rfiHold.data(); }
        }
        traceBuf = srcBuf;
        holdBuf = srcHold;
        if (dataOK && bufOK && (normalizeSpectrum || showPeakLabels)) {
            if (dataChanged) { fftCacheNoiseOK = computeNoiseProfile(srcBuf, normProfile.data(), dataWidth); }
            if (fftCacheNoiseOK) { noiseBuf = normProfile.data(); }
        }
        if (normalizeSpectrum && noiseBuf != NULL) {
            if (dataChanged) {
                for (int i = 0; i < dataWidth; i++) {
                    normFFT[i] = (srcBuf[i] > -300.0f) ? (srcBuf[i] - noiseBuf[i] + normRef) : srcBuf[i];
                }
                if (fftHold && srcHold != NULL) {
                    for (int i = 0; i < dataWidth; i++) {
                        normHold[i] = (srcHold[i] > -300.0f) ? (srcHold[i] - noiseBuf[i] + normRef) : srcHold[i];
                    }
                }
            }
            traceBuf = normFFT.data();
            if (fftHold && latestFFTHold != NULL) { holdBuf = normHold.data(); }
        }

        // Horizontal scale
        // [FIX] Every X position (grid, labels, peak labels, trace) comes from the same double formula:
        //       x = fftAreaMin.x + (freq - lowerFreq) * dataWidth / viewBandwidth
        //       Frequencies are never rounded before that. The grid index is computed in double (was ceilf -> float).
        double horizScale = (double)dataWidth / viewBandwidth;
        float scaleVOfsset = 7 * style::uiScale;

        // [FIX] Pick the grid step from the real width of the (now longer) labels so they cannot overlap when zoomed in
        double gridRange = (range > 0.0) ? range : 1000.0;
        {
            int idx = 0;
            while (idx < 31 && freq_ranges[idx] < gridRange) { idx++; }
            for (; idx < 32; idx++) {
                gridRange = freq_ranges[idx];
                printGridLabel(upperFreq, gridRange, buf, sizeof(buf));
                const float labelW = ImGui::CalcTextSize(buf).x + (10.0f * style::uiScale);
                if ((viewBandwidth / gridRange) * (double)labelW <= (double)dataWidth) { break; }
            }
        }

        const double firstIdx = ceil(lowerFreq / gridRange);
        for (int n = 0; n < 2000; n++) {
            const double freq = (firstIdx + (double)n) * gridRange; // multiple of the step, no accumulated error
            if (freq >= upperFreq) { break; }
            const double xPos = fftAreaMin.x + ((freq - lowerFreq) * horizScale);
            // ImGui renders an integer-coordinate line in the middle of that pixel column, hence floor
            const float xLine = floorf((float)xPos);
            window->DrawList->AddLine(ImVec2(xLine, fftAreaMin.y + 1),
                                      ImVec2(xLine, fftAreaMax.y),
                                      IM_COL32(50, 50, 50, 255), style::uiScale);
            window->DrawList->AddLine(ImVec2(xLine, fftAreaMax.y),
                                      ImVec2(xLine, fftAreaMax.y + scaleVOfsset),
                                      text, style::uiScale);
            printGridLabel(freq, gridRange, buf, sizeof(buf));
            ImVec2 txtSz = ImGui::CalcTextSize(buf);
            window->DrawList->AddText(ImVec2(roundf((float)xPos - (txtSz.x / 2.0f)), fftAreaMax.y + txtSz.y + (6.0f * style::uiScale)), text, buf); // [FEATURE] below the red ruler
        }

        // Data
        if (traceBuf != NULL && dataOK) {
            for (int i = 1; i < dataWidth; i++) {
                double aPos = fftAreaMax.y - ((traceBuf[i - 1] - fftMin) * scaleFactor);
                double bPos = fftAreaMax.y - ((traceBuf[i] - fftMin) * scaleFactor);
                aPos = std::clamp<double>(aPos, fftAreaMin.y + 1, fftAreaMax.y);
                bPos = std::clamp<double>(bPos, fftAreaMin.y + 1, fftAreaMax.y);
                window->DrawList->AddLine(ImVec2(fftAreaMin.x + i - 1, roundf(aPos)),
                                          ImVec2(fftAreaMin.x + i, roundf(bPos)), trace, 1.0);
                window->DrawList->AddLine(ImVec2(fftAreaMin.x + i, roundf(bPos)),
                                          ImVec2(fftAreaMin.x + i, fftAreaMax.y), shadow, 1.0);
            }
        }

        // Hold
        if (fftHold && holdBuf != NULL && dataOK) {
            for (int i = 1; i < dataWidth; i++) {
                double aPos = fftAreaMax.y - ((holdBuf[i - 1] - fftMin) * scaleFactor);
                double bPos = fftAreaMax.y - ((holdBuf[i] - fftMin) * scaleFactor);
                aPos = std::clamp<double>(aPos, fftAreaMin.y + 1, fftAreaMax.y);
                bPos = std::clamp<double>(bPos, fftAreaMin.y + 1, fftAreaMax.y);
                window->DrawList->AddLine(ImVec2(fftAreaMin.x + i - 1, roundf(aPos)),
                                          ImVec2(fftAreaMin.x + i, roundf(bPos)), traceHold, 1.0);
            }
        }

        // [FEATURE] Useful window: cover the rest of the spectrum
        float winXa = fftAreaMin.x, winXb = fftAreaMax.x;
        if (windowMask && viewBandwidth > 0.0) {
            windowXRange(lowerFreq, viewBandwidth, centerFreq, wholeBandwidth, fftAreaMin.x, fftAreaMax.x, windowLo, windowHi, winXa, winXb);
            const ImU32 cover = IM_COL32(8, 8, 8, 255);
            const float top = fftAreaMin.y + 1;
            if (winXa > fftAreaMin.x) { window->DrawList->AddRectFilled(ImVec2(fftAreaMin.x, top), ImVec2(std::min<float>(winXa, fftAreaMax.x), fftAreaMax.y), cover); }
            if (winXb < fftAreaMax.x) { window->DrawList->AddRectFilled(ImVec2(std::max<float>(winXb, fftAreaMin.x), top), ImVec2(fftAreaMax.x, fftAreaMax.y), cover); }
        }

        // [FEATURE] Peak labels
        if (showPeakLabels && noiseBuf != NULL && dataOK) {
            drawPeakLabels(srcBuf, noiseBuf, traceBuf, scaleFactor, dataChanged);
        }

        // [FEATURE] Level line, markers and their panel (on top of everything else in the graph)
        drawMaxHold(dataOK ? traceBuf : NULL, scaleFactor);
        drawOverlay(dataOK ? traceBuf : NULL, scaleFactor, dataOK);

        FFTRedrawArgs args;
        args.min = fftAreaMin;
        args.max = fftAreaMax;
        args.lowFreq = lowerFreq;
        args.highFreq = upperFreq;
        args.freqToPixelRatio = horizScale;
        args.pixelToFreqRatio = viewBandwidth / (double)dataWidth;
        args.window = window;
        onFFTRedraw.emit(args);

        // X Axis
        window->DrawList->AddLine(ImVec2(fftAreaMin.x, fftAreaMax.y),
                                  ImVec2(fftAreaMax.x, fftAreaMax.y),
                                  text, style::uiScale);
        // Y Axis
        window->DrawList->AddLine(ImVec2(fftAreaMin.x, fftAreaMin.y),
                                  ImVec2(fftAreaMin.x, fftAreaMax.y - 1),
                                  text, style::uiScale);
    }

    // [FIX] Raw FFT window currently shown, in fractional bins. Bin b is at centerFreq + (b - N/2) * wholeBandwidth / N.
    void WaterFall::getViewBins(double& start, double& size) {
        const double offsetRatio = viewOffset / (wholeBandwidth / 2.0);
        size = (viewBandwidth / wholeBandwidth) * (double)rawFFTSize;
        start = (((double)rawFFTSize / 2.0) * (offsetRatio + 1.0)) - (size / 2.0);
    }

    // [FIX] The trace used to be refreshed only when a new FFT arrived, so while panning/zooming (or with the stream
    // stopped) the grid moved but the trace stayed on the old position. Now it is recomputed on every view change.
    void WaterFall::refreshLatestFFT() {
        fftCacheInvalid = true;
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        std::lock_guard<std::recursive_mutex> lck2(latestFFTMtx);
        if (rawFFTs == NULL || latestFFT == NULL || rawFFTSize <= 0 || fftLines <= 0) { return; }
        double start, size;
        getViewBins(start, size);
        doZoom(start, size, rawFFTSize, dataWidth, waterfallVisible ? &rawFFTs[currentFFTLine * rawFFTSize] : rawFFTs, latestFFT);
        if (fftSmoothing && smoothingBuf != NULL) {
            std::lock_guard<std::mutex> lck3(smoothingBufMtx);
            memcpy(smoothingBuf, latestFFT, dataWidth * sizeof(float));
        }
        if (fftHold && latestFFTHold != NULL) {
            memcpy(latestFFTHold, latestFFT, dataWidth * sizeof(float));
        }
    }

    // [FEATURE] Noise floor profile. The FFT is split into ~12 blocks; for each block the mean of the samples that are
    // below the block mean is taken (robust against narrow peaks), then the values are linearly interpolated per pixel.
    // O(N), no allocations (noiseEst is preallocated in onResize).
    bool WaterFall::computeNoiseProfile(const float* src, float* out, int n) {
        if (n < 16) { return false; }
        const int block = std::max<int>(8, n / 12);
        const int nb = (n + block - 1) / block;
        if ((int)noiseEst.size() < nb) { return false; }

        for (int b = 0; b < nb; b++) {
            const int s = b * block;
            const int e = std::min<int>(n, s + block);
            double sum = 0.0;
            int cnt = 0;
            for (int i = s; i < e; i++) {
                if (src[i] > -300.0f) { sum += src[i]; cnt++; }
            }
            if (cnt == 0) { noiseEst[b] = -1000.0f; continue; }
            const float mean = (float)(sum / cnt);
            double sum2 = 0.0;
            int cnt2 = 0;
            for (int i = s; i < e; i++) {
                if (src[i] > -300.0f && src[i] <= mean) { sum2 += src[i]; cnt2++; }
            }
            noiseEst[b] = (cnt2 > 0) ? (float)(sum2 / cnt2) : mean;
        }

        for (int i = 0; i < n; i++) {
            const float t = (((float)i + 0.5f) / (float)block) - 0.5f;
            if (t <= 0.0f) { out[i] = noiseEst[0]; }
            else if (t >= (float)(nb - 1)) { out[i] = noiseEst[nb - 1]; }
            else {
                const int b0 = (int)t;
                const float fr = t - (float)b0;
                out[i] = (noiseEst[b0] * (1.0f - fr)) + (noiseEst[b0 + 1] * fr);
            }
        }
        return true;
    }

    // [FEATURE] Finds peaks in `data` (true dB values), refines their frequency with a parabola through the 3 raw FFT bins
    // around the maximum and draws "freq / level" labels. `shown` is the buffer that is actually drawn (it differs from
    // `data` when normalization is on) and is only used for the vertical position.
    // ----------------------------------------------------------------- level line, markers and their panel
    static std::string fmtFreqTool(double f) {
        char b[48];
        const double a = fabs(f);
        if (a >= 1e9) { snprintf(b, sizeof(b), "%.5f GHz", f / 1e9); }
        else if (a >= 1e6) { snprintf(b, sizeof(b), "%.3f MHz", f / 1e6); }
        else if (a >= 1e3) { snprintf(b, sizeof(b), "%.1f kHz", f / 1e3); }
        else { snprintf(b, sizeof(b), "%.0f Hz", f); }
        return std::string(b);
    }

    void WaterFall::saveToolsConfig() {
        core::configManager.acquire();
        core::configManager.conf["peakLineOn"] = peakLineOn;
        core::configManager.conf["peakLineDb"] = peakLineDb;
        core::configManager.release(true);
    }

    // Frequency of the strongest point of the spectrum that is on screen
    bool WaterFall::strongestPeak(double& freq) {
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        if (latestFFT == NULL || dataWidth < 8 || viewBandwidth <= 0.0) { return false; }
        int best = -1;
        float bestV = -1e9f;
        for (int i = 2; i < dataWidth - 2; i++) {
            if (latestFFT[i] > bestV && std::isfinite(latestFFT[i])) { bestV = latestFFT[i]; best = i; }
        }
        if (best < 0) { return false; }
        freq = lowerFreq + (((double)best + 0.5) * viewBandwidth / (double)dataWidth);
        return true;
    }

    bool WaterFall::processOverlayInputs() {
        if (fftHeight <= 0 || viewBandwidth <= 0.0 || fftMax <= fftMin) { return false; }
        const ImVec2 mp = ImGui::GetMousePos();
        const bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        auto in = [&](const ImVec2& a, const ImVec2& b) { return mp.x >= a.x && mp.x <= b.x && mp.y >= a.y && mp.y <= b.y; };
        const float sf = (float)fftHeight / (fftMax - fftMin);
        const float fftW = std::max<float>(1.0f, fftAreaMax.x - fftAreaMin.x);

        auto applyDrag = [&]() {
            if (toolDrag == 1) {
                peakLineDb = std::clamp<float>(fftMin + ((fftAreaMax.y - mp.y) / sf), fftMin, fftMax);
            }
            else if (toolDrag >= 2) {
                markerFreq[toolDrag - 2] = lowerFreq + ((double)std::clamp<float>(mp.x - fftAreaMin.x, 0.0f, fftW) / (double)fftW) * viewBandwidth;
            }
        };

        if (toolDrag != 0) {
            if (!down) {
                toolDrag = 0;
                saveToolsConfig();
                return true; // the release itself is not a click for the waterfall
            }
            applyDrag();
            ImGui::SetMouseCursor(toolDrag == 1 ? ImGuiMouseCursor_ResizeNS : ImGuiMouseCursor_ResizeEW);
            return true;
        }

        // Hints for the mouse cursor
        const float grab = 14.0f * style::uiScale;
        float bestD = grab;
        int target = 0;
        const bool onAxis = mp.x >= fftAreaMin.x - (45.0f * style::uiScale) && mp.x < fftAreaMin.x && mp.y >= fftAreaMin.y && mp.y <= fftAreaMax.y;
        if ((in(fftAreaMin, fftAreaMax) || onAxis) && !(toolsPanelVisible && in(toolsPanelMin, toolsPanelMax))) {
            if (peakLineOn && showPeakLabels) {
                const float y = fftAreaMax.y - ((peakLineDb - fftMin) * sf);
                const float d = fabsf(mp.y - std::clamp<float>(y, fftAreaMin.y, fftAreaMax.y));
                if (d <= bestD) { bestD = d; target = 1; }
            }
            for (int k = 0; k < 2; k++) {
                if (!markerOn[k] || markerFreq[k] < lowerFreq || markerFreq[k] > upperFreq) { continue; }
                const float x = fftAreaMin.x + (float)(((markerFreq[k] - lowerFreq) / viewBandwidth) * (double)fftW);
                const float d = fabsf(mp.x - x);
                if (d <= bestD) { bestD = d; target = 2 + k; }
            }
            if (target != 0) { ImGui::SetMouseCursor(target == 1 ? ImGuiMouseCursor_ResizeNS : ImGuiMouseCursor_ResizeEW); }
        }

        if (!ImGui::IsMouseClicked(ImGuiMouseButton_Left)) { return false; }

        for (const ToolBtn& b : toolBtns) {
            if (!in(b.a, b.b)) { continue; }
            switch (b.id) {
            case 0: toolsOpen = !toolsOpen; break;
            case 1:
                peakLineOn = !peakLineOn;
                if (peakLineOn && (peakLineDb < fftMin || peakLineDb > fftMax)) { peakLineDb = fftMin + (0.4f * (fftMax - fftMin)); }
                saveToolsConfig();
                break;
            case 2:
            case 4: {
                const int k = (b.id == 2) ? 0 : 1;
                markerOn[k] = !markerOn[k];
                if (markerOn[k] && (markerFreq[k] < lowerFreq || markerFreq[k] > upperFreq)) {
                    markerFreq[k] = lowerFreq + ((k == 0 ? 0.4 : 0.6) * viewBandwidth);
                }
                break;
            }
            case 7: screenshot::request(); break;
            case 6:
                setWaterfallMode((wfMode + 1) % 4);
                core::configManager.acquire();
                core::configManager.conf["waterfallMode"] = wfMode;
                core::configManager.release(true);
                break;
            case 3:
            case 5: {
                const int k = (b.id == 3) ? 0 : 1;
                double f;
                if (strongestPeak(f)) {
                    markerFreq[k] = f;
                    markerOn[k] = true;
                }
                break;
            }
            }
            return true;
        }
        if (toolsPanelVisible && in(toolsPanelMin, toolsPanelMax)) { return true; } // a click on the panel itself

        if (target != 0) {
            toolDrag = target;
            applyDrag();
            return true;
        }
        return false;
    }

    void WaterFall::setMaxHold(bool on) {
        maxHold = on;
        maxHoldBuf.clear();
    }

    void WaterFall::drawMaxHold(const float* shown, float scaleFactor) {
        if (!maxHold || shown == NULL || dataWidth < 2 || viewBandwidth <= 0.0) { return; }
        const int key = subtractRfi ? (rfiVersion + 1) : 0; // the subtraction was switched or changed: start over
        const double pxHz = viewBandwidth / (double)dataWidth;
        if ((int)maxHoldBuf.size() != dataWidth || fabs(maxHoldBw - viewBandwidth) > 1.0 || key != maxHoldKey) {
            maxHoldBuf.assign((size_t)dataWidth, -1000.0f);
            maxHoldLow = lowerFreq;
            maxHoldBw = viewBandwidth;
            maxHoldKey = key;
        }
        // The view was moved (not zoomed): the held values move with their frequencies
        const long off = lround((lowerFreq - maxHoldLow) / pxHz);
        if (off != 0) {
            std::vector<float> moved((size_t)dataWidth, -1000.0f);
            for (long i = 0; i < dataWidth; i++) {
                if (i + off >= 0 && i + off < dataWidth) { moved[(size_t)i] = maxHoldBuf[(size_t)(i + off)]; }
            }
            maxHoldBuf.swap(moved);
            maxHoldLow += (double)off * pxHz;
        }
        const ImU32 col = IM_COL32(255, 140, 30, 235);
        float prevY = -1.0f;
        for (int i = 0; i < dataWidth; i++) {
            if (shown[i] > maxHoldBuf[(size_t)i]) { maxHoldBuf[(size_t)i] = shown[i]; }
            if (maxHoldBuf[(size_t)i] <= -999.0f) { prevY = -1.0f; continue; }
            const float y = std::clamp<float>(fftAreaMax.y - ((maxHoldBuf[(size_t)i] - fftMin) * scaleFactor), fftAreaMin.y + 1.0f, fftAreaMax.y - 1.0f);
            if (prevY >= 0.0f) { window->DrawList->AddLine(ImVec2(fftAreaMin.x + (float)(i - 1), prevY), ImVec2(fftAreaMin.x + (float)i, y), col, style::uiScale); }
            prevY = y;
        }
    }

    void WaterFall::drawOverlay(const float* shown, float scaleFactor, bool dataOK) {
        (void)dataOK;
        ImDrawList* dl = window->DrawList;
        const float ui = style::uiScale;
        ImFont* font = ImGui::GetFont();
        const float fs = ImGui::GetFontSize() * 0.8f; // the tools use a smaller type than the rest of the interface
        const float fftW = std::max<float>(1.0f, fftAreaMax.x - fftAreaMin.x);
        auto txtSize = [&](const char* t) { return font->CalcTextSizeA(fs, 10000.0f, 0.0f, t); };
        auto drawTxt = [&](ImVec2 pos, ImU32 col, const char* t) { dl->AddText(font, fs, pos, col, t); };
        toolBtns.clear();
        toolsPanelVisible = false;
        if (viewBandwidth <= 0.0 || dataWidth < 2) { return; }

        auto levelAt = [&](double f, float& out) {
            if (shown == NULL || f < lowerFreq || f > upperFreq) { return false; }
            const int idx = std::clamp<int>((int)(((f - lowerFreq) / viewBandwidth) * (double)dataWidth), 0, dataWidth - 1);
            if (!(shown[idx] > -300.0f) || !std::isfinite(shown[idx])) { return false; }
            out = shown[idx];
            return true;
        };

        // The buttons (a small strip at the top left of the graph) come first: the rest is placed below them
        const ImVec2 mp = ImGui::GetMousePos();
        const float rh = fs + (10.0f * ui);
        const float gap = 4.0f * ui;
        float bx = fftAreaMin.x + (4.0f * ui);
        float by = fftAreaMin.y + (4.0f * ui);
        float stripRight = bx;
        auto drawBtn = [&](int id, const char* label, bool active) {
            const ImVec2 ts = txtSize(label);
            const ImVec2 a(bx, by), b(bx + ts.x + (16.0f * ui), by + rh);
            const bool hov = mp.x >= a.x && mp.x <= b.x && mp.y >= a.y && mp.y <= b.y;
            const ImU32 fill = active ? IM_COL32(30, 115, 55, 215) : (hov ? IM_COL32(80, 80, 80, 215) : IM_COL32(40, 40, 40, 190));
            dl->AddRectFilled(a, b, fill, 4.0f * ui);
            dl->AddRect(a, b, IM_COL32(130, 130, 130, 220), 4.0f * ui);
            drawTxt(ImVec2(a.x + (8.0f * ui), a.y + ((rh - ts.y) / 2.0f)), IM_COL32(240, 240, 240, 255), label);
            toolBtns.push_back({ a, b, id });
            bx = b.x + gap;
            stripRight = std::max<float>(stripRight, b.x);
        };
        drawBtn(0, toolsOpen ? "Tools ^" : "Tools v", toolsOpen);
        if (toolsOpen) {
            drawBtn(1, "Line", peakLineOn);
            drawBtn(2, "M1", markerOn[0]);
            drawBtn(4, "M2", markerOn[1]);
            bx = fftAreaMin.x + (4.0f * ui);
            by += rh + gap;
            drawBtn(3, "M1 > peak", false);
            drawBtn(5, "M2 > peak", false);
            toolsPanelVisible = true;
            toolsPanelMin = ImVec2(fftAreaMin.x + (2.0f * ui), fftAreaMin.y + (2.0f * ui));
            toolsPanelMax = ImVec2(stripRight + gap, by + rh + gap);
        }

        // 0. Where the recorded snapshot has its lines (small marks on the bottom edge): a stick without a mark is not in the snapshot
        if (subtractRfi && useSweepRec) {
            std::vector<RfiLineW> ls;
            {
                std::lock_guard<std::mutex> lck(rfiMtx);
                ls = rfiLinesW;
            }
            for (const RfiLineW& l : ls) {
                if (l.freq < lowerFreq || l.freq > upperFreq) { continue; }
                const float x = fftAreaMin.x + (float)(((l.freq - lowerFreq) / viewBandwidth) * (double)fftW);
                dl->AddTriangleFilled(ImVec2(x - (4.0f * ui), fftAreaMax.y - 1.0f), ImVec2(x + (4.0f * ui), fftAreaMax.y - 1.0f), ImVec2(x, fftAreaMax.y - (8.0f * ui)), IM_COL32(255, 90, 90, 230));
            }
        }

        // Gain in use (more gain can bring up products of the receiver itself): a tag at the bottom right of the graph
        if (core::modComManager.interfaceExists("rtl_sdr_ctl")) {
            float g = 0.0f;
            core::modComManager.callInterface("rtl_sdr_ctl", 5, NULL, &g);
            if (g < 0.0f || g > 0.05f) {
                char t[32];
                if (g < 0.0f) { snprintf(t, sizeof(t), "AGC"); }
                else { snprintf(t, sizeof(t), "GAIN %.1f dB", g); }
                const ImVec2 ts = txtSize(t);
                const ImVec2 a(fftAreaMax.x - ts.x - (10.0f * ui), fftAreaMax.y - ts.y - (8.0f * ui));
                dl->AddRectFilled(a, ImVec2(fftAreaMax.x - (2.0f * ui), fftAreaMax.y - (4.0f * ui)), IM_COL32(150, 60, 20, 220), 3.0f * ui);
                drawTxt(ImVec2(a.x + (4.0f * ui), a.y + (2.0f * ui)), IM_COL32(255, 255, 255, 255), t);
            }
        }

        // 1. The level line for the peak labels
        if (peakLineOn && showPeakLabels) {
            const ImU32 col = IM_COL32(255, 215, 60, 235);
            const float yRaw = fftAreaMax.y - ((peakLineDb - fftMin) * scaleFactor);
            const float y = std::clamp<float>(yRaw, fftAreaMin.y + 2.0f, fftAreaMax.y - 2.0f);
            for (float x = fftAreaMin.x; x < fftAreaMax.x; x += 14.0f * ui) {
                dl->AddLine(ImVec2(x, y), ImVec2(std::min<float>(x + 8.0f * ui, fftAreaMax.x), y), col, 1.5f * ui);
            }
            // The value is a tag on the Y axis, at the height of the line
            char t[32];
            snprintf(t, sizeof(t), "%.0f", peakLineDb);
            const ImVec2 ts = txtSize(t);
            const float ty = std::clamp<float>(y - (ts.y / 2.0f), fftAreaMin.y, fftAreaMax.y - ts.y);
            dl->AddRectFilled(ImVec2(fftAreaMin.x - ts.x - (8.0f * ui), ty - (2.0f * ui)), ImVec2(fftAreaMin.x - (1.0f * ui), ty + ts.y + (2.0f * ui)), col, 3.0f * ui);
            drawTxt(ImVec2(fftAreaMin.x - ts.x - (4.0f * ui), ty), IM_COL32(0, 0, 0, 255), t);
        }

        // 2. The markers
        const ImU32 mcol[2] = { IM_COL32(90, 220, 255, 235), IM_COL32(255, 130, 225, 235) };
        const float lh = fs + (2.0f * ui);
        float usedLeft = 0.0f, usedRight = -1.0f; // the label of marker 1, so that marker 2's stays clear of it
        float stripRightEdge = fftAreaMin.x;
        for (const ToolBtn& tb : toolBtns) { stripRightEdge = std::max<float>(stripRightEdge, tb.b.x); }
        // The level at a marker is rewritten every 5 s (the highest of that time), at once when the marker is moved
        const auto nowMk = std::chrono::steady_clock::now();
        for (int k = 0; k < 2; k++) {
            float v;
            if (!markerOn[k] || !levelAt(markerFreq[k], v)) { markerLevel[k] = markerPending[k] = -1000.0f; continue; }
            const bool moved = fabs(markerFreq[k] - markerLevelFreq[k]) > 2.0 * viewBandwidth / (double)dataWidth;
            markerPending[k] = moved ? v : std::max<float>(markerPending[k], v);
            if (moved || markerLevel[k] <= -999.0f || nowMk - markerLevelAt[k] >= std::chrono::seconds(5)) {
                markerLevel[k] = (markerPending[k] > -999.0f) ? markerPending[k] : v;
                markerPending[k] = -1000.0f;
                markerLevelFreq[k] = markerFreq[k];
                markerLevelAt[k] = nowMk;
            }
        }
        for (int k = 0; k < 2; k++) {
            if (!markerOn[k]) { continue; }
            const bool off = markerFreq[k] < lowerFreq || markerFreq[k] > upperFreq;
            const float x = off ? ((markerFreq[k] < lowerFreq) ? fftAreaMin.x : fftAreaMax.x)
                                : fftAreaMin.x + (float)(((markerFreq[k] - lowerFreq) / viewBandwidth) * (double)fftW);
            if (!off) {
                // thin and see-through: the top of the peak under it stays visible
                const ImU32 faint = (mcol[k] & ~IM_COL32_A_MASK) | ((ImU32)80 << IM_COL32_A_SHIFT);
                for (float y = fftAreaMin.y + lh + (4.0f * ui); y < fftAreaMax.y; y += 10.0f * ui) {
                    dl->AddLine(ImVec2(x, y), ImVec2(x, std::min<float>(y + 5.0f * ui, fftAreaMax.y)), faint, 1.0f * ui);
                }
                dl->AddTriangleFilled(ImVec2(x - 4.0f * ui, fftAreaMax.y - 8.0f * ui), ImVec2(x + 4.0f * ui, fftAreaMax.y - 8.0f * ui), ImVec2(x, fftAreaMax.y), mcol[k]);
            }
            char t1[96];
            float lv;
            if (!off && (lv = markerLevel[k]) > -999.0f) { snprintf(t1, sizeof(t1), "M%d %s  %.0f dB", k + 1, fmtFreqTool(markerFreq[k]).c_str(), lv); }
            else { snprintf(t1, sizeof(t1), "M%d %s%s", k + 1, fmtFreqTool(markerFreq[k]).c_str(), off ? ((markerFreq[k] < lowerFreq) ? " <" : " >") : ""); }
            const float bw = txtSize(t1).x + (8.0f * ui);
            const float minX = stripRightEdge + (4.0f * ui);
            float lx = std::clamp<float>(x - (bw / 2.0f), minX, std::max<float>(minX, fftAreaMax.x - bw));
            if (usedRight > usedLeft && lx < usedRight + (4.0f * ui) && lx + bw > usedLeft - (4.0f * ui)) {
                lx = (usedRight + (4.0f * ui) + bw <= fftAreaMax.x) ? (usedRight + (4.0f * ui)) : std::max<float>(minX, usedLeft - bw - (4.0f * ui));
            }
            usedLeft = lx;
            usedRight = lx + bw;
            dl->AddRectFilled(ImVec2(lx, fftAreaMin.y), ImVec2(lx + bw, fftAreaMin.y + lh + (2.0f * ui)), IM_COL32(0, 0, 0, 200), 3.0f * ui);
            drawTxt(ImVec2(lx + (4.0f * ui), fftAreaMin.y + (1.0f * ui)), mcol[k], t1);
        }

        // 3. The difference between the markers: at the bottom of the graph, away from the buttons
        if (markerOn[0] && markerOn[1]) {
            char t[96];
            const double df = markerFreq[1] - markerFreq[0];
            float l0, l1;
            if ((l0 = markerLevel[0]) > -999.0f && (l1 = markerLevel[1]) > -999.0f) { snprintf(t, sizeof(t), "M2 - M1:  %s   %+.1f dB", fmtFreqTool(df).c_str(), l1 - l0); }
            else { snprintf(t, sizeof(t), "M2 - M1:  %s", fmtFreqTool(df).c_str()); }
            const ImVec2 ts = txtSize(t);
            const float cx = (fftAreaMin.x + fftAreaMax.x) / 2.0f;
            const float ty = fftAreaMax.y - ts.y - (10.0f * ui);
            dl->AddRectFilled(ImVec2(cx - (ts.x / 2.0f) - (6.0f * ui), ty - (3.0f * ui)), ImVec2(cx + (ts.x / 2.0f) + (6.0f * ui), ty + ts.y + (3.0f * ui)), IM_COL32(0, 0, 0, 190), 3.0f * ui);
            drawTxt(ImVec2(cx - (ts.x / 2.0f), ty), IM_COL32(255, 255, 255, 240), t);
        }
    }

    void WaterFall::drawPeakLabels(const float* data, const float* noise, const float* shown, float scaleFactor, bool rebuild) {
        const int n = dataWidth;
        if (n < 16 || data == NULL || noise == NULL || shown == NULL || viewBandwidth <= 0.0) { return; }

        if (rebuild) {
            // 1. Candidates: local maxima (flat tops handled) that stand out of the noise floor
            peakCands.clear();
            int i = 1;
            while (i < n - 1) {
                if (data[i] > data[i - 1]) {
                    int j = i;
                    while (j + 1 < n && data[j + 1] == data[i]) { j++; }
                    if (j + 1 < n && data[j + 1] < data[i]) {
                        const int c = (i + j) / 2;
                        // With the level line on, a peak is labeled when it reaches the line (as it is seen on the graph)
                        const bool reaches = peakLineOn ? (std::max<float>(data[i], shown[c]) >= peakLineDb) : ((data[i] - noise[c]) >= peakThresholdDb);
                        if (reaches && shown[c] >= fftMin) {
                            if ((int)peakCands.size() >= kMaxPeakCands) { break; }
                            PeakCand pc;
                            pc.px = c;
                            pc.level = data[i];
                            peakCands.push_back(pc);
                        }
                    }
                    i = j + 1;
                }
                else {
                    i++;
                }
            }

            // 1b. Hysteresis: a peak that was seen within the last 1.5 s stays labeled even if one FFT line misses it.
            // Weak peaks sit near the detection threshold and used to blink on and off.
            {
                const auto nowT = std::chrono::steady_clock::now();
                const double pxHz0 = viewBandwidth / (double)n;
                const double tolHz = std::max<double>(3.0 * pxHz0, 400.0);
                for (PeakCand& pc : peakCands) {
                    pc.freq = lowerFreq + (((double)pc.px + 0.5) * pxHz0);
                    bool found = false;
                    for (StickyPeak& sp : peakSticky) {
                        if (fabs(sp.freq - pc.freq) <= tolHz) {
                            sp.freq = pc.freq;
                            sp.level = pc.level;
                            sp.last = nowT;
                            found = true;
                            break;
                        }
                    }
                    if (!found && peakSticky.size() < 64) {
                        StickyPeak sp;
                        sp.freq = pc.freq;
                        sp.level = pc.level;
                        sp.last = nowT;
                        peakSticky.push_back(sp);
                    }
                }
                const auto maxAge = std::chrono::milliseconds(1500);
                peakSticky.erase(std::remove_if(peakSticky.begin(), peakSticky.end(), [&](const StickyPeak& sp) { return nowT - sp.last >= maxAge; }), peakSticky.end());
                const int fresh = (int)peakCands.size();
                for (const StickyPeak& sp : peakSticky) {
                    if (sp.last == nowT || (int)peakCands.size() >= kMaxPeakCands) { continue; }
                    const int px = (int)lrint(((sp.freq - lowerFreq) / pxHz0) - 0.5);
                    if (px < 1 || px >= n - 1) { continue; }
                    bool dup = false;
                    for (int q = 0; q < fresh; q++) {
                        if (abs(peakCands[(size_t)q].px - px) <= 2) { dup = true; break; }
                    }
                    if (dup) { continue; }
                    PeakCand pc;
                    pc.px = px;
                    pc.level = sp.level;
                    pc.sticky = true;
                    pc.freq = sp.freq;
                    peakCands.push_back(pc);
                }
            }
            // 1c. Peaks that are not signals. When the center frequency has just been changed, a real signal stays at the same
            // frequency, a mirror image (I/Q imbalance of the receiver) moves TWICE as far as the center, and a center-locked
            // artifact (DC spike, LO leakage) moves exactly with the center. Classified 0.4 s after the last center change.
            {
                const auto nowT = std::chrono::steady_clock::now();
                const double pxHz0 = viewBandwidth / (double)n;
                const double tolSame = std::max<double>(2.0 * pxHz0, 800.0);
                const double tolMove = std::max<double>(3.0 * pxHz0, 1500.0);
                if (fabs(centerFreq - lastCenterSeen) > 50.0) {
                    lastCenterSeen = centerFreq;
                    lastCenterChange = nowT;
                }
                const long stableMs = (long)std::chrono::duration_cast<std::chrono::milliseconds>(nowT - lastCenterChange).count();
                const double dc = centerFreq - refCenter;
                const bool moved = refValid && fabs(dc) >= 3000.0;
                for (PeakCand& pc : peakCands) {
                    bool same = false;
                    int refKind = 0;
                    for (const RefPeak& rp : refPeaks) {
                        if (fabs(rp.freq - pc.freq) <= tolSame) { same = true; refKind = rp.kind; break; }
                    }
                    if (same) {
                        pc.kind = moved ? 0 : refKind; // it did not move although the center did: a real signal
                    }
                    else if (moved && stableMs >= 400) {
                        int kind = 0;
                        for (const RefPeak& rp : refPeaks) {
                            const double d = pc.freq - rp.freq;
                            if (fabs(d - (2.0 * dc)) <= tolMove) { kind = 1; break; }
                            if (fabs(d - dc) <= tolMove) { kind = 2; }
                        }
                        pc.kind = kind;
                    }
                }
                // Learn where the mirror axis of this receiver is (it is not exactly the center): from an image and its source
                if (moved && stableMs >= 400) {
                    for (const PeakCand& im : peakCands) {
                        if (im.kind != 1) { continue; }
                        const PeakCand* src = NULL;
                        for (const PeakCand& a : peakCands) {
                            if (a.kind != 0 || a.level < im.level + 3.0f) { continue; }
                            if (fabs(centerFreq - (0.5 * (a.freq + im.freq))) > 100000.0) { continue; }
                            if (src == NULL || a.level > src->level) { src = &a; }
                        }
                        if (src != NULL) {
                            const double off = centerFreq - (0.5 * (src->freq + im.freq));
                            const double prev = imageAxisOffset;
                            imageAxisOffset = imageAxisKnown ? ((0.7 * imageAxisOffset) + (0.3 * off)) : off;
                            imageAxisKnown = true;
                            if (fabs(imageAxisOffset - prev) > 100.0) { onImageAxisLearned.emit(imageAxisOffset); }
                        }
                    }
                }
                // With a known axis, images are recognised in a still picture too: a weaker peak that sits symmetrically to a
                // stronger one about the mirror axis
                if (imageAxisKnown) {
                    const double axis = centerFreq - imageAxisOffset;
                    const double tolAxis = std::max<double>(2.0 * pxHz0, 2500.0);
                    for (PeakCand& b : peakCands) {
                        if (b.kind != 0) { continue; }
                        for (const PeakCand& a : peakCands) {
                            if (&a == &b || a.kind == 1 || a.level < b.level + 4.0f) { continue; }
                            if (fabs(a.freq - b.freq) > 4.0 * pxHz0 && fabs((0.5 * (a.freq + b.freq)) - axis) <= tolAxis) {
                                b.kind = 1;
                                break;
                            }
                        }
                    }
                }
                if (!refValid || stableMs >= 900) {
                    refPeaks.clear();
                    for (const PeakCand& pc : peakCands) {
                        RefPeak rp;
                        rp.freq = pc.freq;
                        rp.level = pc.level;
                        rp.kind = pc.kind;
                        refPeaks.push_back(rp);
                    }
                    refCenter = centerFreq;
                    refValid = true;
                }
            }
            if (peakCands.empty()) { return; }

            // 2. Strongest first, so a higher peak always wins over a lower neighbor
            std::sort(peakCands.begin(), peakCands.end(), [](const PeakCand& x, const PeakCand& y) { return x.level > y.level; });

        }
        if (peakCands.empty()) { return; }

        // 3. Layout constants that follow the UI scale (DPI / FontGlobalScale are already part of GetFontSize/CalcTextSize)
        const float fontSize = ImGui::GetFontSize();
        const float pad = 0.25f * fontSize;
        const float markerH = 0.5f * fontSize;
        const double horizScale = (double)n / viewBandwidth;
        const double pxHz = viewBandwidth / (double)n;
        const bool haveRaw = (rawFFTs != NULL && rawFFTSize >= 3 && fftLines > 0 && wholeBandwidth > 0.0);
        const double binHz = haveRaw ? (wholeBandwidth / (double)rawFFTSize) : pxHz;
        const double resHz = std::min<double>(pxHz, binHz);
        const float* rawLine = haveRaw ? (waterfallVisible ? &rawFFTs[currentFFTLine * rawFFTSize] : rawFFTs) : NULL;
        double binStart = 0.0, binSize = 0.0;
        if (haveRaw) { getViewBins(binStart, binSize); }
        const double binsPerPx = binSize / (double)n;

        int checked = 0;

        const auto nowLbl = std::chrono::steady_clock::now();
        for (const PeakCand& pc : peakCands) {
            if (checked++ >= 48) { break; }

            // 4. Exact frequency / level of the peak
            double freq = lowerFreq + (((double)pc.px + 0.5) * pxHz);
            float level = pc.level;
            if (pc.sticky) {
                freq = pc.freq;
                level = pc.level;
            }
            else if (rawLine != NULL) {
                const double lo = binStart + ((double)pc.px * binsPerPx);
                const double hi = lo + binsPerPx;
                long kA = (long)ceil(lo);
                long kB = (long)ceil(hi) - 1;
                long k0;
                if (kB < kA) {
                    k0 = lrint(0.5 * (lo + hi));
                }
                else {
                    kA = std::clamp<long>(kA, 0, rawFFTSize - 1);
                    kB = std::clamp<long>(kB, 0, rawFFTSize - 1);
                    k0 = kA;
                    for (long k = kA + 1; k <= kB; k++) {
                        if (rawLine[k] > rawLine[k0]) { k0 = k; }
                    }
                }
                k0 = std::clamp<long>(k0, 1, rawFFTSize - 2);
                const float ya = rawLine[k0 - 1];
                const float yb = rawLine[k0];
                const float yc = rawLine[k0 + 1];
                double delta = 0.0;
                level = yb;
                const float denom = ya - (2.0f * yb) + yc;
                if (yb >= ya && yb >= yc && denom < -1e-6f) {
                    delta = std::clamp<double>(0.5 * (double)(ya - yc) / (double)denom, -0.5, 0.5);
                    level = yb - (0.25f * (ya - yc) * (float)delta);
                }
                freq = centerFreq + ((((double)k0 + delta) - ((double)rawFFTSize / 2.0)) * binHz);
            }

            // 5. Feed the label of this frequency (the labels themselves live at the top of the graph and are drawn below)
            const float xPeak = fftAreaMin.x + (float)((freq - lowerFreq) * horizScale);
            if (xPeak < fftAreaMin.x || xPeak > fftAreaMax.x) { continue; }
            if (windowMask && viewBandwidth > 0.0) {
                float xa, xb;
                windowXRange(lowerFreq, viewBandwidth, centerFreq, wholeBandwidth, fftAreaMin.x, fftAreaMax.x, windowLo, windowHi, xa, xb);
                if (xPeak < xa || xPeak > xb) { continue; }
            }
            LabelSlot* slot = NULL;
            double slotDist = std::max<double>(8.0 * pxHz, 3000.0);
            for (LabelSlot& sl : labelSlots) {
                if (fabs(sl.freq - freq) <= slotDist) {
                    slotDist = fabs(sl.freq - freq);
                    slot = &sl;
                }
            }
            if (slot != NULL) {
                slot->pending = std::max<float>(slot->pending, level);
                slot->freq = freq;
                if (fabs(freq - slot->drawFreq) > 2.0 * pxHz) { slot->drawFreq = freq; }
                slot->seen = nowLbl;
                slot->kind = pc.kind;
            }
            else if (labelSlots.size() < 32) {
                LabelSlot sl;
                sl.freq = freq;
                sl.drawFreq = freq;
                sl.textFreq = freq;
                sl.level = level;
                sl.pending = level;
                sl.kind = pc.kind;
                sl.seen = nowLbl;
                sl.textAt = nowLbl;
                labelSlots.push_back(sl);
            }
        }

        // 6. A label stays for 1 s after its peak was last seen; the level in it changes at most once a second (the highest of that second)
        labelSlots.erase(std::remove_if(labelSlots.begin(), labelSlots.end(),
                                        [&](const LabelSlot& sl) { return nowLbl - sl.seen > std::chrono::milliseconds(1000) || sl.freq < lowerFreq || sl.freq > upperFreq; }),
                         labelSlots.end());
        for (LabelSlot& sl : labelSlots) {
            if (nowLbl - sl.textAt < std::chrono::milliseconds(5000)) { continue; }
            if (sl.pending > -999.0f) { sl.level = sl.pending; }
            sl.pending = -1000.0f;
            sl.textFreq = sl.freq;
            sl.textAt = nowLbl;
        }

        // 7. Fixed place at the top of the graph, at most two rows. The older label keeps its place, so nothing jumps around.
        struct Box {
            float left, right, top, bottom;
        };
        Box boxes[kMaxPeakLabels];
        int count = 0;
        float toolsRight = -1.0f, toolsBottom = -1.0f; // the Tools buttons at the top left must stay free
        for (const ToolBtn& b : toolBtns) {
            if (b.id >= 6) { continue; } // the buttons beside the waterfall
            toolsRight = std::max<float>(toolsRight, b.b.x);
            toolsBottom = std::max<float>(toolsBottom, b.b.y);
        }
        // Labels of peaks that are there now come first, so a left-over one never stands next to the live one
        std::vector<const LabelSlot*> order;
        for (int pass = 0; pass < 2; pass++) {
            for (const LabelSlot& sl : labelSlots) {
                const bool live = (nowLbl - sl.seen) < std::chrono::milliseconds(300);
                if (live == (pass == 0)) { order.push_back(&sl); }
            }
        }
        float centers[kMaxPeakLabels];
        for (const LabelSlot* slp : order) {
            const LabelSlot& sl = *slp;
            if (count >= kMaxPeakLabels) { break; }
            char fbuf[48], dbuf[24];
            formatPeakFreq(sl.textFreq, resHz, fbuf, sizeof(fbuf));
            if (sl.kind == 1) { strncat(fbuf, " image?", sizeof(fbuf) - strlen(fbuf) - 1); }
            else if (sl.kind == 2) { strncat(fbuf, " DC/LO?", sizeof(fbuf) - strlen(fbuf) - 1); }
            snprintf(dbuf, sizeof(dbuf), "%.0f dB", sl.level);
            const ImVec2 s1 = ImGui::CalcTextSize(fbuf);
            const ImVec2 s2 = ImGui::CalcTextSize(dbuf);
            const float w = std::max<float>(s1.x, s2.x) + (2.0f * pad);
            const float h = s1.y + s2.y + pad;
            if (w > (float)n - 4.0f) { continue; }
            const float x = fftAreaMin.x + (float)((sl.drawFreq - lowerFreq) * horizScale);
            bool twin = false; // closer than most of a label to one that is already there
            for (int i = 0; i < count; i++) {
                if (fabsf(x - centers[i]) < 0.75f * w) { twin = true; break; }
            }
            if (twin) { continue; }
            const float left = std::clamp<float>(x - (w * 0.5f), fftAreaMin.x + 2.0f, fftAreaMax.x - w - 2.0f);
            Box bx = { left, left + w, 0.0f, 0.0f };
            bool ok = false;
            for (int row = 0; row < 2 && !ok; row++) {
                bx.top = fftAreaMin.y + 2.0f + ((markerOn[0] || markerOn[1]) ? (fontSize + (4.0f * style::uiScale)) : 0.0f) + ((float)row * (h + markerH + 2.0f));
                if (bx.left < toolsRight && bx.top < toolsBottom) { bx.top = toolsBottom + 2.0f + ((float)row * (h + markerH + 2.0f)); }
                bx.bottom = bx.top + h;
                ok = true;
                for (int i = 0; i < count; i++) {
                    if (bx.left < boxes[i].right + pad && bx.right + pad > boxes[i].left && bx.top < boxes[i].bottom && bx.bottom > boxes[i].top) { ok = false; break; }
                }
            }
            if (!ok) { continue; }
            centers[count] = x;
            boxes[count++] = bx;

            // Orange: not a signal (mirror image or a spur that follows the center)
            const ImU32 markerCol = (sl.kind != 0) ? IM_COL32(255, 150, 60, 255) : IM_COL32(255, 235, 120, 255);
            window->DrawList->AddRectFilled(ImVec2(bx.left, bx.top), ImVec2(bx.right, bx.bottom), IM_COL32(0, 0, 0, 190), 3.0f * style::uiScale);
            window->DrawList->AddText(ImVec2(bx.left + ((w - s1.x) * 0.5f), bx.top), markerCol, fbuf);
            window->DrawList->AddText(ImVec2(bx.left + ((w - s2.x) * 0.5f), bx.top + s1.y), markerCol, dbuf);
            // a small pointer at the exact frequency, under the label
            window->DrawList->AddTriangleFilled(ImVec2(x, bx.bottom + markerH), ImVec2(x - (markerH * 0.5f), bx.bottom), ImVec2(x + (markerH * 0.5f), bx.bottom), markerCol);
        }
    }

    // [FEATURE] Raw FFT access (see waterfall.h)
    const float* WaterFall::acquireLatestRawFFT(int& size, double& centerFrequency, double& bandwidth, uint64_t& serial) {
        buf_mtx.lock();
        if (rawFFTs == NULL || rawFFTSize <= 0 || fftLines <= 0) {
            buf_mtx.unlock();
            return NULL;
        }
        size = rawFFTSize;
        centerFrequency = centerFreq;
        bandwidth = wholeBandwidth;
        serial = rawFFTSerial;
        return waterfallVisible ? &rawFFTs[currentFFTLine * rawFFTSize] : rawFFTs;
    }

    void WaterFall::releaseLatestRawFFT() {
        buf_mtx.unlock();
    }

    // [FEATURE] Snapshot of the interference (lines recorded without the antenna) from the Top Signals module
    void WaterFall::setRfiSnapshot(const std::vector<RfiLineW>& lines, float gainDb, double f0, double f1) {
        (void)f0;
        (void)f1;
        std::lock_guard<std::mutex> lck(rfiMtx);
        rfiLinesW = lines;
        rfiGainW = gainDb;
        rfiVersion++;
    }

    void WaterFall::setRfiProfile(const std::vector<float>& excessPow, double f0, double stepHz) {
        std::lock_guard<std::mutex> lck(rfiMtx);
        if (excessPow.empty() || stepHz <= 0.0) {
            rfiProfPrefix.clear();
            rfiProfStep = 0.0;
        }
        else {
            rfiProfPrefix.assign(excessPow.size() + 1, 0.0);
            for (size_t i = 0; i < excessPow.size(); i++) { rfiProfPrefix[i + 1] = rfiProfPrefix[i] + (double)excessPow[i]; }
            rfiProfF0 = f0;
            rfiProfStep = stepHz;
        }
        rfiVersion++;
    }

    void WaterFall::clearRfiProfile() {
        std::lock_guard<std::mutex> lck(rfiMtx);
        rfiProfPrefix.clear();
        rfiProfStep = 0.0;
        rfiVersion++;
    }

    bool WaterFall::measureLevels(float& floorDb, float& peakDb) {
        int w = 0;
        float* d = acquireLatestFFT(w);
        if (d == NULL) { return false; } // acquireLatestFFT has already released its lock in this case
        std::vector<float> line(d, d + w);
        releaseLatestFFT();
        if (w < 16) { return false; }
        if (subtractRfi) {
            std::vector<float> tmp((size_t)w);
            applyRfiSubtraction(line.data(), tmp.data(), w, rfiCurGain);
            line.swap(tmp);
        }
        int ia = 0, ib = w;
        if (windowMask && viewBandwidth > 0.0 && wholeBandwidth > 0.0) {
            const double bandLow = centerFreq - (wholeBandwidth / 2.0);
            const double sc = (double)w / viewBandwidth;
            ia = std::clamp<int>((int)floor(((bandLow + ((double)windowLo * wholeBandwidth)) - lowerFreq) * sc), 0, w);
            ib = std::clamp<int>((int)ceil(((bandLow + ((double)windowHi * wholeBandwidth)) - lowerFreq) * sc), 0, w);
        }
        std::vector<float> v;
        v.reserve((size_t)std::max<int>(0, ib - ia));
        for (int i = ia; i < ib; i++) {
            if (line[i] > -300.0f && std::isfinite(line[i])) { v.push_back(line[i]); }
        }
        if (v.size() < 16) { return false; }
        const size_t qf = v.size() / 4;
        std::nth_element(v.begin(), v.begin() + (long)qf, v.end());
        floorDb = v[qf];
        const size_t qp = std::min<size_t>(v.size() - 1, (size_t)((double)v.size() * 0.995));
        std::nth_element(v.begin(), v.begin() + (long)qp, v.end());
        peakDb = v[qp];
        return true;
    }

    std::vector<std::pair<double, float>> WaterFall::standingPeaks() {
        std::vector<std::pair<double, float>> out;
        int w = 0;
        float* d = acquireLatestFFT(w);
        if (d == NULL) { return out; }
        std::vector<float> line(d, d + w);
        releaseLatestFFT();
        if (w < 32 || viewBandwidth <= 0.0) { return out; }
        if (subtractRfi) {
            std::vector<float> tmp((size_t)w);
            applyRfiSubtraction(line.data(), tmp.data(), w, rfiCurGain);
            line.swap(tmp);
        }
        std::vector<float> v = line;
        std::nth_element(v.begin(), v.begin() + (long)(v.size() / 4), v.end());
        const float floorDb = v[v.size() / 4];
        std::vector<std::pair<float, int>> cand;
        for (int i = 3; i < w - 3; i++) {
            if (line[(size_t)i] < floorDb + 10.0f) { continue; }
            bool isMax = true;
            for (int k = -3; k <= 3 && isMax; k++) {
                if (line[(size_t)(i + k)] > line[(size_t)i]) { isMax = false; }
            }
            if (isMax) { cand.push_back({ line[(size_t)i], i }); }
        }
        std::sort(cand.begin(), cand.end(), [](const std::pair<float, int>& a, const std::pair<float, int>& b) { return a.first > b.first; });
        for (size_t k = 0; k < cand.size() && out.size() < 8; k++) {
            out.push_back({ lowerFreq + (((double)cand[k].second + 0.5) * viewBandwidth / (double)w), cand[k].first });
        }
        return out;
    }

    bool WaterFall::nextPeak(double from, int dir, double guardHz, double& freq) {
        int w = 0;
        float* d = acquireLatestFFT(w);
        if (d == NULL) { return false; }
        std::vector<float> line(d, d + w);
        releaseLatestFFT();
        if (w < 32 || viewBandwidth <= 0.0 || dir == 0) { return false; }
        if (subtractRfi) {
            std::vector<float> tmp((size_t)w);
            applyRfiSubtraction(line.data(), tmp.data(), w, rfiCurGain);
            line.swap(tmp);
        }
        std::vector<float> v = line;
        std::nth_element(v.begin(), v.begin() + (long)(v.size() / 4), v.end());
        const float thr = peakLineOn ? peakLineDb : (v[v.size() / 4] + 10.0f);
        const double pxHz = viewBandwidth / (double)w;
        const double guard = std::max<double>(guardHz, 6.0 * pxHz);
        double best = 0.0;
        bool found = false;
        for (int i = 3; i < w - 3; i++) {
            if (line[(size_t)i] < thr) { continue; }
            bool isMax = true;
            for (int k = -3; k <= 3 && isMax; k++) {
                if (line[(size_t)(i + k)] > line[(size_t)i]) { isMax = false; }
            }
            if (!isMax) { continue; }
            const double f = lowerFreq + (((double)i + 0.5) * pxHz);
            if (fabs(f - centerFreq) <= std::max<double>(5000.0, 2.0 * pxHz)) { continue; }
            const double ahead = (f - from) * (double)dir;
            if (ahead <= guard) { continue; }
            if (!found || ahead < best) {
                best = ahead;
                freq = f;
                found = true;
            }
        }
        return found;
    }

    std::vector<std::string> WaterFall::subtractionReport() {
        std::vector<std::string> out;
        char b[400];
        int w = 0;
        float* d = acquireLatestFFT(w);
        if (d == NULL) { out.push_back("no spectrum yet"); return out; }
        std::vector<float> before(d, d + w);
        releaseLatestFFT();
        if (w < 32 || viewBandwidth <= 0.0) { out.push_back("no spectrum yet"); return out; }
        std::vector<float> after((size_t)w);
        applyRfiSubtraction(before.data(), after.data(), w, rfiCurGain);

        std::vector<RfiLineW> lines;
        float snapGain;
        double pF0, pStep, pEnd = 0.0;
        float strength;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            lines = rfiLinesW;
            snapGain = rfiGainW;
            pF0 = rfiProfF0;
            pStep = rfiProfStep;
            if (pStep > 0.0 && rfiProfPrefix.size() > 1) { pEnd = pF0 + (pStep * (double)(rfiProfPrefix.size() - 1)); }
            strength = rfiProfStrength;
        }
        const double pxHz = viewBandwidth / (double)w;
        auto freqOf = [&](int i) { return lowerFreq + (((double)i + 0.5) * pxHz); };
        auto pct = [](std::vector<float> v, double q) {
            if (v.empty()) { return -1000.0f; }
            const size_t k = std::min<size_t>(v.size() - 1, (size_t)(q * (double)v.size()));
            std::nth_element(v.begin(), v.begin() + (long)k, v.end());
            return v[k];
        };
        const bool haveProf = pEnd > pF0;
        snprintf(b, sizeof(b), "screen %.4f-%.4f MHz (%d px, %.0f Hz each); subtraction %s, strength %d%%; snapshot: %d lines, profile %s (%.4f-%.4f MHz); gain snapshot %.1f dB, now %.1f dB",
                 lowerFreq / 1e6, upperFreq / 1e6, w, pxHz, subtractRfi ? "ON" : "off", (int)lroundf(strength * 100.0f), (int)lines.size(), haveProf ? "yes" : "none", pF0 / 1e6, pEnd / 1e6, snapGain, rfiCurGain);
        out.push_back(b);
        std::vector<float> bgCopy;
        double bgF0, bgStep;
        bool wipe;
        float wipeMargin;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            bgCopy = rfiBg;
            bgF0 = rfiBgF0;
            bgStep = rfiBgStep;
            wipe = rfiWipe;
            wipeMargin = rfiWipeMargin;
        }
        if (wipe && !bgCopy.empty()) { snprintf(b, sizeof(b), "mode: remove everything recorded, a pixel stays when it is more than %.0f dB above the record", wipeMargin); }
        else { snprintf(b, sizeof(b), "mode: power subtraction (%s)", wipe ? "this snapshot has no full record: record it again for the flat-line mode" : "'Remove everything recorded' is off"); }
        out.push_back(b);
        // The recorded level at a frequency (highest within 5 kHz, corrected for the gain), -1000 = not recorded
        auto recorded = [&](double f) {
            float m = -1000.0f;
            if (bgStep <= 0.0 || bgCopy.empty()) { return m; }
            const long a = std::max<long>(0, (long)floor((f - 5000.0 - bgF0) / bgStep));
            const long e = std::min<long>((long)bgCopy.size(), (long)ceil((f + 5000.0 - bgF0) / bgStep));
            for (long k = a; k < e; k++) {
                if (bgCopy[(size_t)k] > m) { m = bgCopy[(size_t)k]; }
            }
            if (m > -999.0f && snapGain >= 0.0f && rfiCurGain >= 0.0f) { m += rfiCurGain - snapGain; }
            std::lock_guard<std::mutex> lck(rfiMtx);
            if (scrStep > 0.0 && !scrBg.empty()) {
                const long sa = std::max<long>(0, (long)floor((f - 5000.0 - scrF0) / scrStep));
                const long se = std::min<long>((long)scrBg.size(), (long)ceil((f + 5000.0 - scrF0) / scrStep));
                float sm = -1000.0f;
                for (long k = sa; k < se; k++) {
                    if (scrBg[(size_t)k] > sm) { sm = scrBg[(size_t)k]; }
                }
                if (sm > -999.0f && scrGain >= 0.0f && rfiCurGain >= 0.0f) { sm += rfiCurGain - scrGain; }
                m = std::max<float>(m, sm);
            }
            return m;
        };
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            if (!scrBg.empty()) { snprintf(b, sizeof(b), "screen snapshot: %.4f-%.4f MHz, margin %.0f dB", scrF0 / 1e6, (scrF0 + (scrStep * (double)scrBg.size())) / 1e6, scrMargin); }
            else { snprintf(b, sizeof(b), "screen snapshot: none"); }
        }
        out.push_back(b);
        double covered = 0.0;
        if (haveProf) { covered = std::max<double>(0.0, std::min<double>(upperFreq, pEnd) - std::max<double>(lowerFreq, pF0)) / viewBandwidth; }
        snprintf(b, sizeof(b), "the snapshot covers %d%% of the screen", (int)lround(covered * 100.0));
        out.push_back(b);

        // 1. Eight parts of the screen: the level of the noise and of the peaks, before and after
        const int segs = 8;
        std::vector<float> segFloorAfter((size_t)segs, -1000.0f);
        float minF = 1e9f, maxF = -1e9f;
        for (int k = 0; k < segs; k++) {
            const int a = (w * k) / segs, e = (w * (k + 1)) / segs;
            std::vector<float> vb(before.begin() + a, before.begin() + e), va(after.begin() + a, after.begin() + e);
            double dsum = 0.0;
            for (int i = a; i < e; i++) { dsum += (double)before[(size_t)i] - (double)after[(size_t)i]; }
            const float fb = pct(vb, 0.25), fa = pct(va, 0.25);
            segFloorAfter[(size_t)k] = fa;
            minF = std::min<float>(minF, fa);
            maxF = std::max<float>(maxF, fa);
            snprintf(b, sizeof(b), "  part %d  %.4f-%.4f MHz: noise %.1f -> %.1f dB, peaks %.1f -> %.1f dB, taken away %.1f dB on average", k + 1, freqOf(a) / 1e6, freqOf(e - 1) / 1e6, fb, fa, pct(vb, 0.995), pct(va, 0.995), dsum / (double)(e - a));
            out.push_back(b);
        }
        snprintf(b, sizeof(b), "the noise of the parts after the subtraction differs by %.1f dB between the highest and the lowest part (flat: below about 2 dB)", maxF - minF);
        out.push_back(b);

        // 2. What stands out after the subtraction, and why it was not subtracted
        struct Pk { int i; float lvl; };
        std::vector<Pk> pks;
        for (int i = 3; i < w - 3; i++) {
            const float fl = segFloorAfter[(size_t)std::min<int>(segs - 1, (i * segs) / w)];
            if (after[(size_t)i] < fl + 8.0f) { continue; }
            bool isMax = true;
            for (int k = -3; k <= 3 && isMax; k++) { if (after[(size_t)(i + k)] > after[(size_t)i]) { isMax = false; } }
            if (isMax) { pks.push_back({ i, after[(size_t)i] }); }
        }
        std::sort(pks.begin(), pks.end(), [](const Pk& x, const Pk& y) { return x.lvl > y.lvl; });
        std::vector<int> used;
        int shownPk = 0;
        for (const Pk& p : pks) {
            bool near = false;
            for (int u : used) { if (abs(u - p.i) < 6) { near = true; break; } }
            if (near) { continue; }
            used.push_back(p.i);
            if (++shownPk > 12) { break; }
            const double f = freqOf(p.i);
            const float fl = segFloorAfter[(size_t)std::min<int>(segs - 1, (p.i * segs) / w)];
            float bf = before[(size_t)p.i];
            for (int k = -1; k <= 1; k++) { bf = std::max<float>(bf, before[(size_t)std::clamp<int>(p.i + k, 0, w - 1)]); }
            const RfiLineW* ln = NULL;
            double bestD = std::max<double>(3000.0, 1.5 * pxHz);
            for (const RfiLineW& l : lines) {
                if (fabs(l.freq - f) < bestD) { bestD = fabs(l.freq - f); ln = &l; }
            }
            std::string why;
            if (fabs(f - centerFreq) <= std::max<double>(5000.0, 2.0 * pxHz)) {
                why = "this is the receiver's own DC spike at the tuned center frequency: it moves with the tuning, so no snapshot can hold it (try IQ Correction in the Source menu)";
            }
            else if (recorded(f) > -999.0f) {
                why = "it rose more than the margin above the recorded background: your signal, or interference that changed since the recording";
            }
            else if (ln != NULL) {
                const float over = p.lvl - ln->level;
                if (over > rfiMarginDb) { snprintf(b, sizeof(b), "a snapshot line is here (%.1f dB) but this is %.1f dB stronger: a real signal or the interference is stronger than when recorded", ln->level, over); }
                else { snprintf(b, sizeof(b), "a snapshot line is here (%.1f dB) and it is still standing: the subtraction is off or failed at this place", ln->level); }
                why = b;
            }
            else if (!haveProf || f < pF0 || f > pEnd) { why = "outside of the snapshot range: nothing was recorded here"; }
            else { why = "not in the snapshot: there was no such line when it was recorded (a signal, or it only appears with the antenna), or it was weaker than the line sensitivity"; }
            char rec[96];
            const float rl = recorded(f);
            if (rl > -999.0f) { snprintf(rec, sizeof(rec), "recorded %.1f dB, now %+.1f dB against the record", rl, bf - rl); }
            else { snprintf(rec, sizeof(rec), "nothing recorded at this frequency"); }
            snprintf(b, sizeof(b), "  left standing: %.5f MHz  %.1f dB (before %.1f, %.1f dB over the noise; %s): %s", f / 1e6, p.lvl, bf, p.lvl - fl, rec, why.c_str());
            out.push_back(b);
        }
        if (shownPk == 0) { out.push_back("nothing stands out more than 8 dB over the noise after the subtraction"); }

        // 3. The snapshot lines that are on the screen: were they removed?
        int inView = 0, gone = 0;
        for (const RfiLineW& l : lines) {
            if (l.freq < lowerFreq || l.freq > upperFreq) { continue; }
            inView++;
            const int i = std::clamp<int>((int)((l.freq - lowerFreq) / pxHz), 0, w - 1);
            float bm = -1000.0f, am = -1000.0f;
            for (int k = -2; k <= 2; k++) {
                bm = std::max<float>(bm, before[(size_t)std::clamp<int>(i + k, 0, w - 1)]);
                am = std::max<float>(am, after[(size_t)std::clamp<int>(i + k, 0, w - 1)]);
            }
            const float fl = segFloorAfter[(size_t)std::min<int>(segs - 1, (i * segs) / w)];
            const bool visible = bm >= fl + 4.0f;
            const bool removed = visible && am <= fl + 4.0f;
            if (removed) { gone++; }
            snprintf(b, sizeof(b), "  snapshot line %.5f MHz (recorded %.1f dB): live %.1f -> %.1f dB: %s", l.freq / 1e6, l.level, bm, am, removed ? "removed" : (!visible ? "not visible in the live spectrum now (nothing to remove)" : "NOT removed"));
            out.push_back(b);
        }
        snprintf(b, sizeof(b), "snapshot lines on the screen: %d, removed: %d", inView, gone);
        out.push_back(b);
        return out;
    }

    void WaterFall::setRfiBackground(const std::vector<float>& levelDb, double f0, double stepHz) {
        std::lock_guard<std::mutex> lck(rfiMtx);
        rfiBg = levelDb;
        rfiBgF0 = f0;
        rfiBgStep = stepHz;
        rfiVersion++;
    }

    void WaterFall::setRfiWipe(bool on, float marginDb) {
        std::lock_guard<std::mutex> lck(rfiMtx);
        if (on != rfiWipe || marginDb != rfiWipeMargin) {
            rfiWipe = on;
            rfiWipeMargin = marginDb;
            rfiVersion++;
        }
    }

    void WaterFall::setScreenBackground(const std::vector<float>& levelDb, double f0, double stepHz, float gainDb) {
        std::lock_guard<std::mutex> lck(rfiMtx);
        scrBg = levelDb;
        scrF0 = f0;
        scrStep = stepHz;
        scrGain = gainDb;
        rfiVersion++;
    }

    void WaterFall::setSnapshotUse(bool sweep, bool screen) {
        std::lock_guard<std::mutex> lck(rfiMtx);
        if (sweep != useSweepRec || screen != useScreenRec) {
            useSweepRec = sweep;
            useScreenRec = screen;
            rfiVersion++;
        }
    }

    void WaterFall::setWaterfallAveraging(int lines) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        wfAveraging = std::clamp<int>(lines, 1, 32);
        wfAvgLine.clear();
        if (waterfallFb != NULL) { updateWaterfallFb(); }
    }

    void WaterFall::setWaterfallMode(int mode) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        wfMode = std::clamp<int>(mode, 0, 3);
        wfTrackAcc.clear();
        if (waterfallFb != NULL) { updateWaterfallFb(); }
    }

    // One row of the picture. With tracks given, the normal line is dimmed a little and the tracks are laid over it (the brighter wins)
    void WaterFall::paintWaterfallRow(uint32_t* row, const float* line, const float* tracks) {
        const float range = waterfallMax - waterfallMin;
        for (int j = 0; j < dataWidth; j++) {
            float v = line[j];
            if (tracks != NULL) { v = std::max<float>(waterfallMin + (0.65f * (v - waterfallMin)), tracks[j]); }
            const float pixel = (std::clamp<float>(v, waterfallMin, waterfallMax) - waterfallMin) / range;
            row[j] = waterfallPallet[(int)(pixel * (WATERFALL_RESOLUTION - 1))];
        }
    }

    // One waterfall line, older lines first. 1) the local noise (median of the neighbourhood) is taken away, so only what sticks out
    // is left; 2) that is averaged over the last lines, which keeps steady carriers and fades single noise dots; 3) what is left is
    // stretched over the colours from Min to Max, weak values lifted.
    const float* WaterFall::enhanceTracks(const float* line, int n) {
        if (n < 8) { return line; }
        if ((int)wfTrackAcc.size() != n) { wfTrackAcc.assign((size_t)n, 0.0f); }
        wfTrackOut.resize((size_t)n);
        const int stride = 4, half = 32;
        std::vector<float> w;
        w.reserve((size_t)(2 * half + 1));
        float base = 0.0f;
        const float range = waterfallMax - waterfallMin;
        for (int i = 0; i < n; i++) {
            if ((i % stride) == 0) {
                const int c = std::min<int>(i + (stride / 2), n - 1);
                w.assign(line + std::max<int>(0, c - half), line + std::min<int>(n, c + half + 1));
                std::nth_element(w.begin(), w.begin() + (long)(w.size() / 2), w.end());
                base = w[w.size() / 2];
            }
            const float above = std::clamp<float>(line[i] - base, -10.0f, 30.0f);
            wfTrackAcc[(size_t)i] += (above - wfTrackAcc[(size_t)i]) / 6.0f;
            const float v = std::clamp<float>((wfTrackAcc[(size_t)i] - 2.5f) / 12.0f, 0.0f, 1.0f);
            wfTrackOut[(size_t)i] = waterfallMin + (powf(v, 0.6f) * range);
        }
        return wfTrackOut.data();
    }

    // The mode button in the empty strip left of the waterfall (it covers none of the picture): Tracks -> 2 views -> Mix -> normal
    void WaterFall::drawWaterfallButtons() {
        if (!waterfallVisible) { return; }
        ImDrawList* dl = window->DrawList;
        const float ui = style::uiScale;
        ImFont* font = ImGui::GetFont();

        // [FEATURE] A faint red ruler at the top of the frequency scale, right under the graph: kHz from the center of the received band (the local
        // oscillator = 0), a mark every 50 kHz. It shows where in the band the view is, also when zoomed.
        if (viewBandwidth > 0.0 && wholeBandwidth > 0.0 && dataWidth > 1) {
            const double pxPerKHz = (double)dataWidth / (viewBandwidth / 1000.0);
            const int halfK = (int)floor((wholeBandwidth / 2.0) / 1000.0);
            const int tickK = (50.0 * pxPerKHz > 160.0 * ui) ? 10 : 50; // deep zoom: finer marks, or there would be hardly any
            int labelK = tickK;
            for (int cand : { 10, 20, 50, 100, 200, 500, 1000, 2000, 5000 }) {
                labelK = cand;
                if (cand >= tickK && (double)cand * pxPerKHz >= 34.0 * ui) { break; }
            }
            const float fsR = ImGui::GetFontSize() * 0.55f;
            const float yLine = fftAreaMax.y + (2.0f * ui);
            auto xOf = [&](double k) { return fftAreaMin.x + (float)((((centerFreq + (k * 1000.0)) - lowerFreq) / viewBandwidth) * (double)dataWidth); };
            const float xl = std::max<float>(fftAreaMin.x, xOf(-halfK)), xr = std::min<float>(fftAreaMax.x, xOf(halfK));
            if (xr > xl) { dl->AddLine(ImVec2(xl, yLine), ImVec2(xr, yLine), IM_COL32(255, 60, 60, 80), 1.0f); }
            auto mark = [&](int k) {
                const float x = xOf(k);
                if (x < fftAreaMin.x || x > fftAreaMax.x) { return; }
                const bool zero = (k == 0);
                const bool named = zero || (k % labelK) == 0;
                const float h = (zero ? 7.0f : (named ? 6.0f : 3.0f)) * ui;
                dl->AddLine(ImVec2(x, yLine), ImVec2(x, yLine + h), IM_COL32(255, 70, 70, zero ? 220 : 110), zero ? (1.5f * ui) : 1.0f);
                if (!named) { return; }
                char t[16];
                snprintf(t, sizeof(t), (k > 0) ? "+%d" : "%d", k);
                const ImVec2 ts = font->CalcTextSizeA(fsR, 10000.0f, 0.0f, t);
                const float tx = std::clamp<float>(x - (ts.x / 2.0f), fftAreaMin.x, fftAreaMax.x - ts.x);
                dl->AddText(font, fsR, ImVec2(tx, yLine + h), IM_COL32(255, 110, 110, zero ? 235 : 160), t);
            };
            mark(0);
            for (int k = tickK; k <= halfK; k += tickK) {
                mark(k);
                mark(-k);
            }
        }
        const float fs = ImGui::GetFontSize() * 0.8f;
        const char* label = (wfMode == 2) ? "2 views" : ((wfMode == 3) ? "Mix" : "Tracks"); // "Tracks" grey = normal picture
        const float bwT = font->CalcTextSizeA(fs, 10000.0f, 0.0f, "2 views").x + (8.0f * ui);
        const ImVec2 a(std::max<float>(wfMin.x - bwT - (2.0f * ui), window->Pos.x + (1.0f * ui)), wfMin.y + (6.0f * ui));
        const ImVec2 b(a.x + bwT, a.y + fs + (16.0f * ui));
        const ImVec2 ts = font->CalcTextSizeA(fs, 10000.0f, 0.0f, label);
        dl->AddRectFilled(a, b, (wfMode != 0) ? IM_COL32(30, 115, 55, 255) : IM_COL32(40, 40, 40, 255), 4.0f * ui);
        dl->AddRect(a, b, IM_COL32(150, 150, 150, 230), 4.0f * ui);
        dl->AddText(font, fs, ImVec2(a.x + ((bwT - ts.x) / 2.0f), a.y + (8.0f * ui)), IM_COL32(240, 240, 240, 255), label);
        toolBtns.push_back({ a, b, 6 }); // clicks are handled with the other tool buttons

        // "Shot": a picture of the screen to draw and write on, under the mode button
        {
            const ImVec2 sa(a.x, b.y + (8.0f * ui)), sb(b.x, b.y + (8.0f * ui) + (b.y - a.y));
            const ImVec2 ss = font->CalcTextSizeA(fs, 10000.0f, 0.0f, "Shot");
            dl->AddRectFilled(sa, sb, IM_COL32(40, 40, 40, 255), 4.0f * ui);
            dl->AddRect(sa, sb, IM_COL32(150, 150, 150, 230), 4.0f * ui);
            dl->AddText(font, fs, ImVec2(sa.x + ((bwT - ss.x) / 2.0f), sa.y + (8.0f * ui)), IM_COL32(240, 240, 240, 255), "Shot");
            toolBtns.push_back({ sa, sb, 7 });
        }

        // the border between the two halves
        if (wfMode == 2 && waterfallHeight > 3) {
            const float y = wfMin.y + ((wfMax.y - wfMin.y) * (float)(waterfallHeight / 2) / (float)waterfallHeight);
            dl->AddLine(ImVec2(wfMin.x, y), ImVec2(wfMax.x, y), IM_COL32(255, 255, 255, 200), 2.0f * ui);
        }
    }

    void WaterFall::setScreenMargin(float marginDb) {
        std::lock_guard<std::mutex> lck(rfiMtx);
        if (marginDb != scrMargin) {
            scrMargin = marginDb;
            rfiVersion++;
        }
    }

    void WaterFall::setRfiProfileStrength(float strength) {
        strength = std::clamp<float>(strength, 0.0f, 1.0f);
        std::lock_guard<std::mutex> lck(rfiMtx);
        if (strength != rfiProfStrength) {
            rfiProfStrength = strength;
            rfiVersion++; // the displayed spectrum has to be computed again
        }
    }

    // [RFI-SUB-BEGIN]
    // dst = src minus the recorded interference lines. A line is a narrow peak at a known frequency:
    //  - if the live peak there is not stronger than the recorded level + margin, it is replaced by a straight line between
    //    the spectrum on both sides of it (the interference disappears, noise stays);
    //  - if a real signal is clearly stronger, the power of the recorded line is subtracted from it.
    // Lines of the snapshot that are outside of the displayed range are skipped. Nothing is ever raised.
    void WaterFall::applyRfiSubtraction(const float* src, float* dst, int n, float curGain) {
        memcpy(dst, src, (size_t)n * sizeof(float));
        std::vector<RfiLineW> rfiLocal; // a local copy: this function runs on the GUI thread and on the DSP thread
        float snapGain;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            rfiLocal = rfiLinesW;
            snapGain = rfiGainW;

            // [RFI-WIPE-BEGIN]
            // Remove everything that was recorded: what does not rise clearly above the record becomes the noise floor. There are two
            // independent records, the screen snapshot and the sweep's; a pixel goes when either of them explains it.
            const bool useSweep = useSweepRec && rfiWipe && !rfiBg.empty() && rfiBgStep > 0.0;
            const bool useScreen = useScreenRec && !scrBg.empty() && scrStep > 0.0;
            if ((useSweep || useScreen) && n >= 16 && viewBandwidth > 0.0) {
                std::vector<float> v;
                v.reserve((size_t)n);
                for (int i = 0; i < n; i++) {
                    if (dst[i] > -300.0f) { v.push_back(dst[i]); }
                }
                if (v.size() < 16) { return; }
                std::nth_element(v.begin(), v.begin() + (long)(v.size() / 4), v.end());
                const float floorDb = v[v.size() / 4]; // the noise floor of the live line
                const double pHz = viewBandwidth / (double)n;
                // Is the pixel starting at fa explained by this record?
                auto explained = [&](const std::vector<float>& rec, double f0, double step, float recGain, float margin, double fa, float live) {
                    const double guard = 5000.0; // Hz on both sides: small frequency drift and the skirts of strong peaks
                    const long a = std::max<long>(0, (long)floor((fa - guard - f0) / step));
                    const long b = std::min<long>((long)rec.size(), (long)ceil((fa + pHz + guard - f0) / step));
                    float bg = -1000.0f;
                    for (long k = a; k < b; k++) {
                        if (rec[(size_t)k] > bg) { bg = rec[(size_t)k]; } // NaN never compares greater
                    }
                    if (bg <= -999.0f) { return false; } // not recorded here
                    const float gd = (recGain >= 0.0f && curGain >= 0.0f) ? (curGain - recGain) : 0.0f;
                    return live <= std::max<float>(bg + gd, floorDb) + margin;
                };
                for (int i = 0; i < n; i++) {
                    const double fa = lowerFreq + ((double)i * pHz);
                    if ((useScreen && explained(scrBg, scrF0, scrStep, scrGain, scrMargin, fa, dst[i])) ||
                        (useSweep && explained(rfiBg, rfiBgF0, rfiBgStep, snapGain, rfiWipeMargin, fa, dst[i]))) {
                        dst[i] = floorDb;
                    }
                }
                if (useSweep) { return; } // otherwise the sweep's record, if any, is still subtracted the other way below
            }
            // [RFI-WIPE-END]
            if (!useSweepRec) { return; } // the sweep's snapshot is switched off

            // [RFI-PROFILE-SUB-BEGIN]
            // Broad interference first: in every pixel the recorded excess power (humps, raised noise) is taken away from the live
            // power. Never below 10% of the live power, so a wrong estimate cannot dig holes. The narrow lines follow below.
            if (n >= 16 && viewBandwidth > 0.0 && rfiProfStep > 0.0 && rfiProfStrength > 0.0f && rfiProfPrefix.size() > 1) {
                const double pHz = viewBandwidth / (double)n;
                const long N = (long)rfiProfPrefix.size() - 1;
                const double gd = (snapGain >= 0.0f && curGain >= 0.0f) ? (double)(curGain - snapGain) : 0.0;
                const double kSub = (double)rfiProfStrength * pow(10.0, gd / 10.0);

                // The local baseline of the live line (the 30th percentile in a wide window, every 4th pixel): nothing is subtracted
                // below it. The snapshot is a maximum of several passes and can be a little higher than the live level; without this
                // limit that would dig dark stripes under the noise.
                const int stride = 4;
                const int win = std::clamp<int>(n / 10, 31, 301);
                std::vector<float> baseDb((size_t)(n / stride) + 2, -1000.0f);
                {
                    std::vector<float> w;
                    w.reserve((size_t)win + 2);
                    for (int c = 0, k = 0; c < n + stride; c += stride, k++) {
                        const int cc = std::min<int>(c, n - 1);
                        const int a0 = std::max<int>(0, cc - (win / 2));
                        const int b0 = std::min<int>(n, cc + (win / 2) + 1);
                        w.assign(dst + a0, dst + b0);
                        const size_t q = (size_t)((double)w.size() * 0.3);
                        std::nth_element(w.begin(), w.begin() + (long)q, w.end());
                        if ((size_t)k < baseDb.size()) { baseDb[(size_t)k] = w[q]; }
                    }
                }
                for (int i = 0; i < n; i++) {
                    if (dst[i] < -300.0f) { continue; }
                    const double fa = lowerFreq + ((double)i * pHz);
                    const double ia = (fa - rfiProfF0) / rfiProfStep;
                    const double ib = (fa + pHz - rfiProfF0) / rfiProfStep;
                    if (ib <= 0.0 || ia >= (double)N) { continue; }
                    long a = (long)floor(ia);
                    long b = (long)ceil(ib);
                    a = std::clamp<long>(a, 0, N - 1);
                    b = std::clamp<long>(b, a + 1, N);
                    const double ex = (rfiProfPrefix[(size_t)b] - rfiProfPrefix[(size_t)a]) / (double)(b - a);
                    if (ex <= 0.0) { continue; }
                    const double pl = pow(10.0, (double)dst[i] / 10.0);
                    const double pb = pow(10.0, (double)baseDb[(size_t)(i / stride)] / 10.0);
                    const double sub = std::min<double>(kSub * ex, std::max<double>(0.0, pl - pb));
                    dst[i] = (float)(10.0 * log10(std::max<double>(pl - sub, pl * 0.1)));
                }
            }
            // [RFI-PROFILE-SUB-END]
        }
        if (rfiLocal.empty() || n < 16 || viewBandwidth <= 0.0) { return; }
        const double pxHz = viewBandwidth / (double)n;
        const float gdelta = (snapGain >= 0.0f && curGain >= 0.0f) ? (curGain - snapGain) : 0.0f;
        const double tolHz = std::max<double>(1500.0, 2.0 * pxHz);
        const int tolPx = std::max<int>(1, (int)ceil(tolHz / pxHz));
        for (const RfiLineW& l : rfiLocal) {
            if (l.freq < lowerFreq - tolHz || l.freq > upperFreq + tolHz) { continue; }
            const int c = (int)floor((l.freq - lowerFreq) / pxHz);
            const int pa = std::max<int>(0, c - tolPx);
            const int pb = std::min<int>(n - 1, c + tolPx);
            if (pb - pa < 2) { continue; }
            int pm = pa;
            for (int i = pa; i <= pb; i++) {
                if (dst[i] > dst[pm]) { pm = i; }
            }
            if (dst[pm] < -300.0f) { continue; } // hidden / no data
            // The spectrum just outside of the window on both sides
            const int la = std::max<int>(0, pa - 3);
            const int lb = std::min<int>(n - 1, pb + 3);
            double sumL = 0.0, sumR = 0.0;
            int nL = 0, nR = 0;
            for (int i = la; i < pa; i++) { sumL += dst[i]; nL++; }
            for (int i = pb + 1; i <= lb; i++) { sumR += dst[i]; nR++; }
            if (nL == 0 && nR == 0) { continue; }
            const float leftV = (nL > 0) ? (float)(sumL / nL) : (float)(sumR / nR);
            const float rightV = (nR > 0) ? (float)(sumR / nR) : leftV;
            const float lineLevel = l.level + gdelta;
            if (dst[pm] <= lineLevel + rfiMarginDb) {
                for (int i = pa; i <= pb; i++) {
                    const float t = (float)(i - pa) / (float)(pb - pa);
                    const float fill = (leftV * (1.0f - t)) + (rightV * t);
                    if (fill < dst[i]) { dst[i] = fill; }
                }
            }
            else {
                const double pPk = pow(10.0, (double)dst[pm] / 10.0);
                const double pLn = pow(10.0, (double)lineLevel / 10.0);
                const double pFl = pow(10.0, (double)(0.5f * (leftV + rightV)) / 10.0);
                dst[pm] = (float)(10.0 * log10(std::max<double>(pPk - pLn, pFl)));
            }
        }
    }
    // [RFI-SUB-END]

    void WaterFall::drawWaterfall() {
        if (waterfallUpdate) {
            waterfallUpdate = false;
            updateWaterfallTexture();
        }
        {
            std::lock_guard<std::mutex> lck(texMtx);
            window->DrawList->AddImage((void*)(intptr_t)textureId, wfMin, wfMax);
        }
        if (windowMask && viewBandwidth > 0.0) {
            float xa, xb;
            windowXRange(lowerFreq, viewBandwidth, centerFreq, wholeBandwidth, wfMin.x, wfMax.x, windowLo, windowHi, xa, xb);
            const ImU32 cover = IM_COL32(8, 8, 8, 255);
            if (xa > wfMin.x) { window->DrawList->AddRectFilled(wfMin, ImVec2(std::min<float>(xa, wfMax.x), wfMax.y), cover); }
            if (xb < wfMax.x) { window->DrawList->AddRectFilled(ImVec2(std::max<float>(xb, wfMin.x), wfMin.y), wfMax, cover); }
        }
        
        ImVec2 mPos = ImGui::GetMousePos();

        if (IS_IN_AREA(mPos, wfMin, wfMax) && !gui::mainWindow.lockWaterfallControls && !inputHandled) {
            for (auto const& [name, vfo] : vfos) {
                window->DrawList->AddRectFilled(vfo->wfRectMin, vfo->wfRectMax, vfo->color);
                if (!vfo->lineVisible) { continue; }
                window->DrawList->AddLine(vfo->wfLineMin, vfo->wfLineMax, (name == selectedVFO) ? IM_COL32(255, 0, 0, 255) : IM_COL32(255, 255, 0, 255), style::uiScale);
            }
        }
    }

    void WaterFall::drawVFOs() {
        for (auto const& [name, vfo] : vfos) {
            vfo->draw(window, name == selectedVFO);
        }
    }

    void WaterFall::selectFirstVFO() {
        bool available = false;
        for (auto const& [name, vfo] : vfos) {
            available = true;
            selectedVFO = name;
            selectedVFOChanged = true;
            return;
        }
        if (!available) {
            selectedVFO = "";
            selectedVFOChanged = true;
        }
    }

    void WaterFall::processInputs() {
#ifdef __ANDROID__
        // [FEATURE] Pinch on the waterfall: fingers apart = zoom in, together = zoom out, around the point between them
        {
            float dist, midX, midY;
            const bool two = backend::getPinch(dist, midX, midY);
            if (!two) {
                pinching = false;
                if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) { pinchHold = false; }
            }
            else if (!pinching && dist > 40.0f && midX >= wfMin.x && midX <= wfMax.x && midY >= wfMin.y && midY <= wfMax.y) {
                pinching = true;
                pinchHold = true;
                pinchStartDist = dist;
                pinchStartBw = viewBandwidth;
            }
            if (pinching && dist > 1.0f && dataWidth > 0 && wholeBandwidth > 1000.0) {
                const double frac = std::clamp<double>((double)(midX - fftAreaMin.x) / (double)dataWidth, 0.0, 1.0);
                const double held = lowerFreq + (frac * viewBandwidth); // the frequency between the fingers stays there
                const double newBw = std::clamp<double>(pinchStartBw * (double)(pinchStartDist / dist), 1000.0, wholeBandwidth);
                if (fabs(newBw - viewBandwidth) > viewBandwidth * 0.005) {
                    setViewBandwidth(newBw);
                    setViewOffset((held - (frac * viewBandwidth) + (viewBandwidth / 2.0)) - centerFreq);
                    gui::mainWindow.setViewBandwidthSlider((float)sqrt(std::clamp<double>((viewBandwidth - 1000.0) / (wholeBandwidth - 1000.0), 0.0, 1.0)));
                }
            }
            if (pinchHold) {
                wfSwipe = false; // neither a swipe nor a tap
                return;
            }
        }
#endif
        // Pre calculate useful values
        WaterfallVFO* selVfo = NULL;
        if (selectedVFO != "") {
            selVfo = vfos[selectedVFO];
        }
        ImVec2 mousePos = ImGui::GetMousePos();
        ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left);
        ImVec2 dragOrigin(mousePos.x - drag.x, mousePos.y - drag.y);

        bool mouseHovered, mouseHeld;
        bool mouseClicked = ImGui::ButtonBehavior(ImRect(fftAreaMin, wfMax), GetID("WaterfallID"), &mouseHovered, &mouseHeld,
                                                  ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_PressedOnClick);

        mouseInFFTResize = (dragOrigin.x > widgetPos.x && dragOrigin.x < widgetPos.x + widgetSize.x && dragOrigin.y >= widgetPos.y + newFFTAreaHeight - (2.0f * style::uiScale) && dragOrigin.y <= widgetPos.y + newFFTAreaHeight + (2.0f * style::uiScale));
        mouseInFreq = IS_IN_AREA(dragOrigin, freqAreaMin, freqAreaMax);
        mouseInFFT = IS_IN_AREA(dragOrigin, fftAreaMin, fftAreaMax);
        mouseInWaterfall = IS_IN_AREA(dragOrigin, wfMin, wfMax);

        int mouseWheel = ImGui::GetIO().MouseWheel;

        bool mouseMoved = false;
        if (mousePos.x != lastMousePos.x || mousePos.y != lastMousePos.y) { mouseMoved = true; }
        lastMousePos = mousePos;

        std::string hoveredVFOName = "";
        for (auto const& [name, _vfo] : vfos) {
            if (ImGui::IsMouseHoveringRect(_vfo->rectMin, _vfo->rectMax) || ImGui::IsMouseHoveringRect(_vfo->wfRectMin, _vfo->wfRectMax)) {
                hoveredVFOName = name;
                break;
            }
        }

        // Deselect everything if the mouse is released
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (fftResizeSelect) {
                FFTAreaHeight = newFFTAreaHeight;
                onResize();
            }

            fftResizeSelect = false;
            freqScaleSelect = false;
            vfoSelect = false;
            vfoBorderSelect = false;
            lastDrag = 0;
        }

        bool targetFound = false;

        // If the mouse was clicked anywhere in the waterfall, check if the resize was clicked
        if (mouseInFFTResize) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                fftResizeSelect = true;
                targetFound = true;
            }
        }

        // If mouse was clicked inside the central part, check what was clicked
        if (mouseClicked && !targetFound) {
            mouseDownPos = mousePos;

            // First, check if a VFO border was selected
            for (auto const& [name, _vfo] : vfos) {
                if (_vfo->bandwidthLocked) { continue; }
                if (_vfo->rectMax.x - _vfo->rectMin.x < 10) { continue; }
                bool resizing = false;
                if (_vfo->reference != REF_LOWER) {
                    if (IS_IN_AREA(mousePos, _vfo->lbwSelMin, _vfo->lbwSelMax)) { resizing = true; }
                    else if (IS_IN_AREA(mousePos, _vfo->wfLbwSelMin, _vfo->wfLbwSelMax)) {
                        resizing = true;
                    }
                }
                if (_vfo->reference != REF_UPPER) {
                    if (IS_IN_AREA(mousePos, _vfo->rbwSelMin, _vfo->rbwSelMax)) { resizing = true; }
                    else if (IS_IN_AREA(mousePos, _vfo->wfRbwSelMin, _vfo->wfRbwSelMax)) {
                        resizing = true;
                    }
                }
                if (!resizing) { continue; }
                relatedVfo = _vfo;
                vfoBorderSelect = true;
                targetFound = true;
                break;
            }

            // Next, check if a VFO was selected
            if (!targetFound && hoveredVFOName != "") {
                selectedVFO = hoveredVFOName;
                selectedVFOChanged = true;
                targetFound = true;
                return;
            }

            // Now, check frequency scale
            if (!targetFound && mouseInFreq) {
                freqScaleSelect = true;
            }
        }

        // If the FFT resize bar was selected, resize FFT accordingly
        if (fftResizeSelect) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            newFFTAreaHeight = mousePos.y - widgetPos.y;
            newFFTAreaHeight = std::clamp<float>(newFFTAreaHeight, 150, widgetSize.y - 50);
            ImGui::GetForegroundDrawList()->AddLine(ImVec2(widgetPos.x, newFFTAreaHeight + widgetPos.y), ImVec2(widgetEndPos.x, newFFTAreaHeight + widgetPos.y),
                                                    ImGui::GetColorU32(ImGuiCol_SeparatorActive), style::uiScale);
            return;
        }

        // If a vfo border is selected, resize VFO accordingly
        if (vfoBorderSelect) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            double dist = (relatedVfo->reference == REF_CENTER) ? fabsf(mousePos.x - relatedVfo->lineMin.x) : (mousePos.x - relatedVfo->lineMin.x);
            if (relatedVfo->reference == REF_UPPER) { dist = -dist; }
            double hzDist = dist * (viewBandwidth / (double)dataWidth);
            if (relatedVfo->reference == REF_CENTER) {
                hzDist *= 2.0;
            }
            hzDist = std::clamp<double>(hzDist, relatedVfo->minBandwidth, relatedVfo->maxBandwidth);
            relatedVfo->setBandwidth(hzDist);
            relatedVfo->onUserChangedBandwidth.emit(hzDist);
            return;
        }

        // If the frequency scale is selected, move it
        if (freqScaleSelect) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            double deltax = drag.x - lastDrag;
            lastDrag = drag.x;
            double viewDelta = deltax * (viewBandwidth / (double)dataWidth);

            viewOffset -= viewDelta;

            if (viewOffset + (viewBandwidth / 2.0) > wholeBandwidth / 2.0) {
                double freqOffset = (viewOffset + (viewBandwidth / 2.0)) - (wholeBandwidth / 2.0);
                viewOffset = (wholeBandwidth / 2.0) - (viewBandwidth / 2.0);
                if (!centerFrequencyLocked) {
                    centerFreq += freqOffset;
                    centerFreqMoved = true;
                }
            }
            if (viewOffset - (viewBandwidth / 2.0) < -(wholeBandwidth / 2.0)) {
                double freqOffset = (viewOffset - (viewBandwidth / 2.0)) + (wholeBandwidth / 2.0);
                viewOffset = (viewBandwidth / 2.0) - (wholeBandwidth / 2.0);
                if (!centerFrequencyLocked) {
                    centerFreq += freqOffset;
                    centerFreqMoved = true;
                }
            }

            lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
            upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);

            refreshLatestFFT(); // [FIX] keep the trace in sync with the grid while panning
            if (viewBandwidth != wholeBandwidth) {
                updateAllVFOs();
                if (_fullUpdate) { updateWaterfallFb(); };
            }
            return;
        }

        // If the mouse wheel is moved on the frequency scale
        if (mouseWheel != 0 && mouseInFreq) {
            viewOffset -= (double)mouseWheel * viewBandwidth / 20.0;

            if (viewOffset + (viewBandwidth / 2.0) > wholeBandwidth / 2.0) {
                double freqOffset = (viewOffset + (viewBandwidth / 2.0)) - (wholeBandwidth / 2.0);
                viewOffset = (wholeBandwidth / 2.0) - (viewBandwidth / 2.0);
                centerFreq += freqOffset;
                centerFreqMoved = true;
            }
            if (viewOffset - (viewBandwidth / 2.0) < -(wholeBandwidth / 2.0)) {
                double freqOffset = (viewOffset - (viewBandwidth / 2.0)) + (wholeBandwidth / 2.0);
                viewOffset = (viewBandwidth / 2.0) - (wholeBandwidth / 2.0);
                centerFreq += freqOffset;
                centerFreqMoved = true;
            }

            lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
            upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);

            refreshLatestFFT(); // [FIX] keep the trace in sync with the grid while panning
            if (viewBandwidth != wholeBandwidth) {
                updateAllVFOs();
                if (_fullUpdate) { updateWaterfallFb(); };
            }
            return;
        }

        // If the left and right keys are pressed while hovering the freq scale, move it too
        bool leftKeyPressed = ImGui::IsKeyPressed(ImGuiKey_LeftArrow);
        if ((leftKeyPressed || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) && mouseInFreq) {
            viewOffset += leftKeyPressed ? (viewBandwidth / 20.0) : (-viewBandwidth / 20.0);

            if (viewOffset + (viewBandwidth / 2.0) > wholeBandwidth / 2.0) {
                double freqOffset = (viewOffset + (viewBandwidth / 2.0)) - (wholeBandwidth / 2.0);
                viewOffset = (wholeBandwidth / 2.0) - (viewBandwidth / 2.0);
                centerFreq += freqOffset;
                centerFreqMoved = true;
            }
            if (viewOffset - (viewBandwidth / 2.0) < -(wholeBandwidth / 2.0)) {
                double freqOffset = (viewOffset - (viewBandwidth / 2.0)) + (wholeBandwidth / 2.0);
                viewOffset = (viewBandwidth / 2.0) - (wholeBandwidth / 2.0);
                centerFreq += freqOffset;
                centerFreqMoved = true;
            }

            lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
            upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);

            refreshLatestFFT(); // [FIX] keep the trace in sync with the grid while panning
            if (viewBandwidth != wholeBandwidth) {
                updateAllVFOs();
                if (_fullUpdate) { updateWaterfallFb(); };
            }
            return;
        }

        // [FEATURE] A finger moved over the waterfall slides the zoomed view left and right inside the received band, like dragging a
        // picture. The receiver (local oscillator) and the VFO are not touched. A tap still moves the VFO to the point, when there is one.
        if (wfSwipe && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            wfSwipe = false;
            const int tapX = (int)(mouseDownPos.x - fftAreaMin.x);
            if (!wfSwipeMoved && selVfo != NULL && tapX >= 0 && tapX < dataWidth) {
                double off = ((((double)tapX / ((double)dataWidth / 2.0)) - 1.0) * (viewBandwidth / 2.0)) + viewOffset + centerFreq;
                off = (round(off / selVfo->snapInterval) * selVfo->snapInterval) - centerFreq;
                selVfo->setOffset(off);
            }
        }
        if (!wfSwipe && mouseInWaterfall && (mouseClicked || mouseHeld) && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            wfSwipe = true;
            wfSwipeMoved = false;
            wfSwipeStart = viewOffset;
            mouseDownPos = dragOrigin;
        }
        if (wfSwipe) {
            if (fabsf(drag.x) > 8.0f * style::uiScale) { wfSwipeMoved = true; }
            if (wfSwipeMoved && dataWidth > 0) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                const double edge = std::max<double>(0.0, (wholeBandwidth - viewBandwidth) / 2.0); // the ends of the received band
                const double wanted = std::clamp<double>(wfSwipeStart - ((double)drag.x * (viewBandwidth / (double)dataWidth)), -edge, edge);
                if (wanted != viewOffset) {
                    viewOffset = wanted;
                    lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
                    upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);
                    refreshLatestFFT();
                    updateAllVFOs();
                    if (_fullUpdate) { updateWaterfallFb(); };
                }
            }
            return;
        }

        // Finally, if nothing else was selected, just move the VFO
        if ((VFOMoveSingleClick ? ImGui::IsMouseClicked(ImGuiMouseButton_Left) : ImGui::IsMouseDown(ImGuiMouseButton_Left)) && mouseInFFT && (mouseMoved || hoveredVFOName == "")) {
            if (selVfo != NULL) {
                int refCenter = mousePos.x - fftAreaMin.x;
                if (refCenter >= 0 && refCenter < dataWidth) {
                    double off = ((((double)refCenter / ((double)dataWidth / 2.0)) - 1.0) * (viewBandwidth / 2.0)) + viewOffset;
                    off += centerFreq;
                    off = (round(off / selVfo->snapInterval) * selVfo->snapInterval) - centerFreq;
                    selVfo->setOffset(off);
                }
            }
        }
        else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
#ifndef __ANDROID__ // a finger does not "hover": the name would stay on the graph after every tap
            // Check if a VFO is hovered. If yes, show tooltip
            for (auto const& [name, _vfo] : vfos) {
                if (ImGui::IsMouseHoveringRect(_vfo->rectMin, _vfo->rectMax) || ImGui::IsMouseHoveringRect(_vfo->wfRectMin, _vfo->wfRectMax)) {
                    char buf[128];
                    ImGui::BeginTooltip();

                    ImGui::TextUnformatted(name.c_str());

                    if (ImGui::GetIO().KeyCtrl) {
                        ImGui::Separator();
                        printAndScale(_vfo->generalOffset + centerFreq, buf);
                        ImGui::Text("Frequency: %sHz", buf);
                        printAndScale(_vfo->bandwidth, buf);
                        ImGui::Text("Bandwidth: %sHz", buf);
                        ImGui::Text("Bandwidth Locked: %s", _vfo->bandwidthLocked ? "Yes" : "No");

                        float strength, snr;
                        if (calculateVFOSignalInfo(waterfallVisible ? &rawFFTs[currentFFTLine * rawFFTSize] : rawFFTs, _vfo, strength, snr)) {
                            ImGui::Text("Strength: %0.1fdBFS", strength);
                            ImGui::Text("SNR: %0.1fdB", snr);
                        }
                        else {
                            ImGui::TextUnformatted("Strength: ---.-dBFS");
                            ImGui::TextUnformatted("SNR: ---.-dB");
                        }
                    }

                    ImGui::EndTooltip();
                    break;
                }
            }
#endif
        }

        // Handle Page Up to cycle through VFOs
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp) && selVfo != NULL) {
            std::string next = (--vfos.end())->first;
            std::string lowest = "";
            double lowestOffset = INFINITY;
            double firstVfoOffset = selVfo->generalOffset;
            double smallestDistance = INFINITY;
            bool found = false;
            for (auto& [_name, _vfo] : vfos) {
                if (_vfo->generalOffset > firstVfoOffset && (_vfo->generalOffset - firstVfoOffset) < smallestDistance) {
                    next = _name;
                    smallestDistance = (_vfo->generalOffset - firstVfoOffset);
                    found = true;
                }
                if (_vfo->generalOffset < lowestOffset) {
                    lowestOffset = _vfo->generalOffset;
                    lowest = _name;
                }
            }
            selectedVFO = found ? next : lowest;
            selectedVFOChanged = true;
        }

        // Handle Page Down to cycle through VFOs
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown) && selVfo != NULL) {
            std::string next = (--vfos.end())->first;
            std::string highest = "";
            double highestOffset = -INFINITY;
            double firstVfoOffset = selVfo->generalOffset;
            double smallestDistance = INFINITY;
            bool found = false;
            for (auto& [_name, _vfo] : vfos) {
                if (_vfo->generalOffset < firstVfoOffset && (firstVfoOffset - _vfo->generalOffset) < smallestDistance) {
                    next = _name;
                    smallestDistance = (firstVfoOffset - _vfo->generalOffset);
                    found = true;
                }
                if (_vfo->generalOffset > highestOffset) {
                    highestOffset = _vfo->generalOffset;
                    highest = _name;
                }
            }
            selectedVFO = found ? next : highest;
            selectedVFOChanged = true;
        }
    }

    bool WaterFall::calculateVFOSignalInfo(float* fftLine, WaterfallVFO* _vfo, float& strength, float& snr) {
        if (fftLine == NULL || fftLines <= 0) { return false; }

        // Calculate FFT index data
        double vfoMinSizeFreq = _vfo->centerOffset - _vfo->bandwidth;
        double vfoMinFreq = _vfo->centerOffset - (_vfo->bandwidth / 2.0);
        double vfoMaxFreq = _vfo->centerOffset + (_vfo->bandwidth / 2.0);
        double vfoMaxSizeFreq = _vfo->centerOffset + _vfo->bandwidth;
        int vfoMinSideOffset = std::clamp<int>(((vfoMinSizeFreq / (wholeBandwidth / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize);
        int vfoMinOffset = std::clamp<int>(((vfoMinFreq / (wholeBandwidth / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize);
        int vfoMaxOffset = std::clamp<int>(((vfoMaxFreq / (wholeBandwidth / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize);
        int vfoMaxSideOffset = std::clamp<int>(((vfoMaxSizeFreq / (wholeBandwidth / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize);

        double avg = 0;
        float max = -INFINITY;
        int avgCount = 0;

        // Calculate Left average
        for (int i = vfoMinSideOffset; i < vfoMinOffset; i++) {
            avg += fftLine[i];
            avgCount++;
        }

        // Calculate Right average
        for (int i = vfoMaxOffset + 1; i < vfoMaxSideOffset; i++) {
            avg += fftLine[i];
            avgCount++;
        }

        avg /= (double)(avgCount);

        // Calculate max
        for (int i = vfoMinOffset; i <= vfoMaxOffset; i++) {
            if (fftLine[i] > max) { max = fftLine[i]; }
        }

        strength = max;
        snr = max - avg;

        return true;
    }

    void WaterFall::updateWaterfallFb() {
        if (!waterfallVisible || rawFFTs == NULL) {
            return;
        }
        // [FIX] double precision window (was int)
        double drawDataSize;
        double drawDataStart;
        getViewBins(drawDataStart, drawDataSize);
        // TODO: Maybe put on the stack for faster alloc?
        float* tempData = new float[dataWidth];
        std::vector<float> rfiTmp;
        const bool subRfi = subtractRfi;
        if (subRfi) { rfiTmp.resize((size_t)dataWidth); }
        const int half = waterfallHeight / 2;
        int count = std::min<float>(waterfallHeight, fftLines);
        if (rawFFTs != NULL && fftLines >= 0) {
            wfAvgLine.clear();
            wfTrackAcc.clear();
            std::fill(waterfallFb, waterfallFb + ((size_t)dataWidth * (size_t)waterfallHeight), (uint32_t)255 << 24);
            for (int i = count - 1; i >= 0; i--) { // oldest first, for the running average
                doZoom(drawDataStart, drawDataSize, rawFFTSize, dataWidth, &rawFFTs[((i + currentFFTLine) % waterfallHeight) * rawFFTSize], tempData);
                const float* wfSrc = tempData;
                if (subRfi) {
                    applyRfiSubtraction(tempData, rfiTmp.data(), dataWidth, rfiCurGain);
                    wfSrc = rfiTmp.data();
                }
                if (wfAveraging > 1) {
                    if ((int)wfAvgLine.size() != dataWidth) { wfAvgLine.assign(wfSrc, wfSrc + dataWidth); }
                    else {
                        for (int j = 0; j < dataWidth; j++) { wfAvgLine[(size_t)j] += (wfSrc[j] - wfAvgLine[(size_t)j]) / (float)wfAveraging; }
                    }
                    wfSrc = wfAvgLine.data();
                }
                const float* trk = (wfMode != 0) ? enhanceTracks(wfSrc, dataWidth) : NULL;
                if (wfMode == 2) {
                    // two halves showing the same newest lines: the normal picture above, the tracks below
                    if (i < half) { paintWaterfallRow(&waterfallFb[i * dataWidth], wfSrc, NULL); }
                    if (i < waterfallHeight - half) { paintWaterfallRow(&waterfallFb[(half + i) * dataWidth], trk, NULL); }
                }
                else {
                    paintWaterfallRow(&waterfallFb[i * dataWidth], (wfMode == 1) ? trk : wfSrc, (wfMode == 3) ? trk : NULL);
                }
            }
        }
        delete[] tempData;
        waterfallUpdate = true;
    }

    void WaterFall::drawBandPlan() {
        int count = bandplan->bands.size();
        double horizScale = (double)dataWidth / viewBandwidth;
        double start, end, center, aPos, bPos, cPos, width;
        ImVec2 txtSz;
        bool startVis, endVis;
        uint32_t color, colorTrans;

        float height = ImGui::CalcTextSize("0").y * 2.5f;
        float bpBottom;

        if (bandPlanPos == BANDPLAN_POS_BOTTOM) {
            bpBottom = fftAreaMax.y;
        }
        else {
            bpBottom = fftAreaMin.y + height + 1;
        }


        for (int i = 0; i < count; i++) {
            start = bandplan->bands[i].start;
            end = bandplan->bands[i].end;
            if (start < lowerFreq && end < lowerFreq) {
                continue;
            }
            if (start > upperFreq && end > upperFreq) {
                continue;
            }
            startVis = (start > lowerFreq);
            endVis = (end < upperFreq);
            start = std::clamp<double>(start, lowerFreq, upperFreq);
            end = std::clamp<double>(end, lowerFreq, upperFreq);
            center = (start + end) / 2.0;
            aPos = fftAreaMin.x + ((start - lowerFreq) * horizScale);
            bPos = fftAreaMin.x + ((end - lowerFreq) * horizScale);
            cPos = fftAreaMin.x + ((center - lowerFreq) * horizScale);
            width = bPos - aPos;
            txtSz = ImGui::CalcTextSize(bandplan->bands[i].name.c_str());
            if (bandplan::colorTable.find(bandplan->bands[i].type.c_str()) != bandplan::colorTable.end()) {
                color = bandplan::colorTable[bandplan->bands[i].type].colorValue;
                colorTrans = bandplan::colorTable[bandplan->bands[i].type].transColorValue;
            }
            else {
                color = IM_COL32(255, 255, 255, 255);
                colorTrans = IM_COL32(255, 255, 255, 100);
            }
            if (aPos <= fftAreaMin.x) {
                aPos = fftAreaMin.x + 1;
            }
            if (bPos <= fftAreaMin.x) {
                bPos = fftAreaMin.x + 1;
            }
            if (width >= 1.0) {
                window->DrawList->AddRectFilled(ImVec2(roundf(aPos), bpBottom - height),
                                                ImVec2(roundf(bPos), bpBottom), colorTrans);
                if (startVis) {
                    window->DrawList->AddLine(ImVec2(roundf(aPos), bpBottom - height - 1),
                                              ImVec2(roundf(aPos), bpBottom - 1), color, style::uiScale);
                }
                if (endVis) {
                    window->DrawList->AddLine(ImVec2(roundf(bPos), bpBottom - height - 1),
                                              ImVec2(roundf(bPos), bpBottom - 1), color, style::uiScale);
                }
            }
            if (txtSz.x <= width) {
                window->DrawList->AddText(ImVec2(cPos - (txtSz.x / 2.0), bpBottom - (height / 2.0f) - (txtSz.y / 2.0f)),
                                          IM_COL32(255, 255, 255, 255), bandplan->bands[i].name.c_str());
            }
        }
    }

    void WaterFall::updateWaterfallTexture() {
        std::lock_guard<std::mutex> lck(texMtx);
        glBindTexture(GL_TEXTURE_2D, textureId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, dataWidth, waterfallHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, (uint8_t*)waterfallFb);
    }

    void WaterFall::onPositionChange() {
        // Nothing to see here...
    }

    void WaterFall::onResize() {
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        std::lock_guard<std::mutex> lck2(smoothingBufMtx);
        // return if widget is too small
        if (widgetSize.x < 100 || widgetSize.y < 100) {
            return;
        }

        int lastWaterfallHeight = waterfallHeight;

        if (waterfallVisible) {
            FFTAreaHeight = std::min<int>(FFTAreaHeight, widgetSize.y - (50.0f * style::uiScale));
            newFFTAreaHeight = FFTAreaHeight;
            fftHeight = FFTAreaHeight - (50.0f * style::uiScale);
            waterfallHeight = widgetSize.y - fftHeight - (50.0f * style::uiScale) - 2;
        }
        else {
            fftHeight = widgetSize.y - (50.0f * style::uiScale);
        }
        dataWidth = widgetSize.x - (60.0f * style::uiScale);

        if (waterfallVisible) {
            // Raw FFT resize
            fftLines = std::min<int>(fftLines, waterfallHeight) - 1;
            if (rawFFTs != NULL) {
                if (currentFFTLine != 0) {
                    float* tempWF = new float[currentFFTLine * rawFFTSize];
                    int moveCount = lastWaterfallHeight - currentFFTLine;
                    memcpy(tempWF, rawFFTs, currentFFTLine * rawFFTSize * sizeof(float));
                    memmove(rawFFTs, &rawFFTs[currentFFTLine * rawFFTSize], moveCount * rawFFTSize * sizeof(float));
                    memcpy(&rawFFTs[moveCount * rawFFTSize], tempWF, currentFFTLine * rawFFTSize * sizeof(float));
                    delete[] tempWF;
                }
                currentFFTLine = 0;
                rawFFTs = (float*)realloc(rawFFTs, waterfallHeight * rawFFTSize * sizeof(float));
            }
            else {
                rawFFTs = (float*)malloc(waterfallHeight * rawFFTSize * sizeof(float));
            }
            // ==============
        }

        // Reallocate display FFT
        if (latestFFT != NULL) {
            delete[] latestFFT;
        }
        latestFFT = new float[dataWidth];

        // Reallocate hold FFT
        if (latestFFTHold != NULL) {
            delete[] latestFFTHold;
        }
        latestFFTHold = new float[dataWidth];

        // [FEATURE] Preallocate normalization / peak buffers (only here, never inside the draw loop)
        fftCacheInvalid = true;
        normProfile.assign(dataWidth, 0.0f);
        normFFT.assign(dataWidth, 0.0f);
        normHold.assign(dataWidth, 0.0f);
        rfiTrace.assign(dataWidth, 0.0f);
        rfiHold.assign(dataWidth, 0.0f);
        noiseEst.assign((dataWidth / 8) + 2, 0.0f);
        peakCands.clear();
        peakCands.reserve(kMaxPeakCands);

        // Reallocate smoothing buffer
        if (fftSmoothing) {
            if (smoothingBuf) { delete[] smoothingBuf; }
            smoothingBuf = new float[dataWidth];
            for (int i = 0; i < dataWidth; i++) {
                smoothingBuf[i] = -1000.0f; 
            }
        }

        if (waterfallVisible) {
            delete[] waterfallFb;
            waterfallFb = new uint32_t[dataWidth * waterfallHeight];
            memset(waterfallFb, 0, dataWidth * waterfallHeight * sizeof(uint32_t));
        }
        for (int i = 0; i < dataWidth; i++) {
            latestFFT[i] = -1000.0f; // Hide everything
            latestFFTHold[i] = -1000.0f;
        }

        fftAreaMin = ImVec2(widgetPos.x + (50.0f * style::uiScale), widgetPos.y + (9.0f * style::uiScale));
        fftAreaMax = ImVec2(fftAreaMin.x + dataWidth, fftAreaMin.y + fftHeight + 1);

        freqAreaMin = ImVec2(fftAreaMin.x, fftAreaMax.y + 1);
        freqAreaMax = ImVec2(fftAreaMax.x, fftAreaMax.y + (40.0f * style::uiScale));

        wfMin = ImVec2(fftAreaMin.x, freqAreaMax.y + 1);
        wfMax = ImVec2(fftAreaMin.x + dataWidth, wfMin.y + waterfallHeight);

        maxHSteps = dataWidth / (ImGui::CalcTextSize("000.000").x + 10);
        maxVSteps = fftHeight / (ImGui::CalcTextSize("000.000").y);

        range = findBestRange(viewBandwidth, maxHSteps);
        vRange = findBestRange(fftMax - fftMin, maxVSteps);

        updateWaterfallFb();
        updateAllVFOs();
    }

    void WaterFall::draw() {
        buf_mtx.lock();
        window = GetCurrentWindow();

        widgetPos = ImGui::GetWindowContentRegionMin();
        widgetEndPos = ImGui::GetWindowContentRegionMax();
        widgetPos.x += window->Pos.x;
        widgetPos.y += window->Pos.y;
        widgetEndPos.x += window->Pos.x - 4; // Padding
        widgetEndPos.y += window->Pos.y;
        widgetSize = ImVec2(widgetEndPos.x - widgetPos.x, widgetEndPos.y - widgetPos.y);

        if (selectedVFO == "" && vfos.size() > 0) {
            selectFirstVFO();
        }

        if (widgetPos.x != lastWidgetPos.x || widgetPos.y != lastWidgetPos.y) {
            lastWidgetPos = widgetPos;
            onPositionChange();
        }
        if (widgetSize.x != lastWidgetSize.x || widgetSize.y != lastWidgetSize.y) {
            lastWidgetSize = widgetSize;
            onResize();
        }

        //window->DrawList->AddRectFilled(widgetPos, widgetEndPos, IM_COL32( 0, 0, 0, 255 ));
        ImU32 bg = ImGui::ColorConvertFloat4ToU32(gui::themeManager.waterfallBg);
        window->DrawList->AddRectFilled(widgetPos, widgetEndPos, bg);
        window->DrawList->AddRect(widgetPos, widgetEndPos, IM_COL32(50, 50, 50, 255), 0.0, 0, style::uiScale);
        window->DrawList->AddLine(ImVec2(widgetPos.x, freqAreaMax.y), ImVec2(widgetPos.x + widgetSize.x, freqAreaMax.y), IM_COL32(50, 50, 50, 255), style::uiScale);

        const bool toolsBusy = processOverlayInputs();
        if (!gui::mainWindow.lockWaterfallControls && !toolsBusy) {
            inputHandled = false;
            InputHandlerArgs args;
            args.fftRectMin = fftAreaMin;
            args.fftRectMax = fftAreaMax;
            args.freqScaleRectMin = freqAreaMin;
            args.freqScaleRectMax = freqAreaMax;
            args.waterfallRectMin = wfMin;
            args.waterfallRectMax = wfMax;
            args.lowFreq = lowerFreq;
            args.highFreq = upperFreq;
            args.freqToPixelRatio = (double)dataWidth / viewBandwidth;
            args.pixelToFreqRatio = viewBandwidth / (double)dataWidth;
            onInputProcess.emit(args);
            if (!inputHandled) { processInputs(); }
        }

        updateAllVFOs(true);

        drawFFT();
        if (waterfallVisible) {
            drawWaterfall();
        }
        drawVFOs();
        if (bandplan != NULL && bandplanVisible) {
            drawBandPlan();
        }
        drawWaterfallButtons(); // last, so that the picture does not cover them

        if (!waterfallVisible) {
            buf_mtx.unlock();
            return;
        }

        buf_mtx.unlock();
    }

    float* WaterFall::getFFTBuffer() {
        if (rawFFTs == NULL) { return NULL; }
        buf_mtx.lock();
        if (waterfallVisible && !wfPaused) {
            currentFFTLine--;
            fftLines++;
            currentFFTLine = ((currentFFTLine + waterfallHeight) % waterfallHeight);
            fftLines = std::min<float>(fftLines, waterfallHeight);
            return &rawFFTs[currentFFTLine * rawFFTSize];
        }
        if (waterfallVisible) { return &rawFFTs[currentFFTLine * rawFFTSize]; } // paused: the newest line is overwritten
        return rawFFTs;
    }

    void WaterFall::pushFFT() {
        if (rawFFTs == NULL) { return; }
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        rawFFTSerial++; // [FEATURE] new raw line available (buf_mtx is held since getFFTBuffer())
        // [FIX] double precision window (was int, which shifted the trace by up to one bin relative to the grid)
        double drawDataSize;
        double drawDataStart;
        getViewBins(drawDataStart, drawDataSize);

        if (waterfallVisible) {
            doZoom(drawDataStart, drawDataSize, rawFFTSize, dataWidth, &rawFFTs[currentFFTLine * rawFFTSize], latestFFT);
            if (!wfPaused) {
                const float* wfLine = latestFFT;
                if (subtractRfi) {
                    rfiWfTmp.resize((size_t)dataWidth);
                    applyRfiSubtraction(latestFFT, rfiWfTmp.data(), dataWidth, rfiCurGain);
                    wfLine = rfiWfTmp.data();
                }
                if (wfAveraging > 1) {
                    if ((int)wfAvgLine.size() != dataWidth) { wfAvgLine.assign(wfLine, wfLine + dataWidth); }
                    else {
                        for (int j = 0; j < dataWidth; j++) { wfAvgLine[(size_t)j] += (wfLine[j] - wfAvgLine[(size_t)j]) / (float)wfAveraging; }
                    }
                    wfLine = wfAvgLine.data();
                }
                const float* trk = (wfMode != 0) ? enhanceTracks(wfLine, dataWidth) : NULL;
                const int half = waterfallHeight / 2;
                if (wfMode == 2 && half > 1) {
                    // each half scrolls by itself
                    memmove(&waterfallFb[dataWidth], waterfallFb, (size_t)dataWidth * (size_t)(half - 1) * sizeof(uint32_t));
                    memmove(&waterfallFb[(half + 1) * dataWidth], &waterfallFb[half * dataWidth], (size_t)dataWidth * (size_t)(waterfallHeight - half - 1) * sizeof(uint32_t));
                    paintWaterfallRow(waterfallFb, wfLine, NULL);
                    paintWaterfallRow(&waterfallFb[half * dataWidth], trk, NULL);
                }
                else {
                    memmove(&waterfallFb[dataWidth], waterfallFb, (size_t)dataWidth * (size_t)(waterfallHeight - 1) * sizeof(uint32_t));
                    paintWaterfallRow(waterfallFb, (wfMode == 1) ? trk : wfLine, (wfMode == 3) ? trk : NULL);
                }
                waterfallUpdate = true;
            }
        }
        else {
            doZoom(drawDataStart, drawDataSize, rawFFTSize, dataWidth, rawFFTs, latestFFT);
            fftLines = 1;
        }

        // Apply smoothing if enabled
        if (fftSmoothing && latestFFT != NULL && smoothingBuf != NULL && fftLines != 0) {
            std::lock_guard<std::mutex> lck2(smoothingBufMtx);
            volk_32f_s32f_multiply_32f(latestFFT, latestFFT, fftSmoothingAlpha, dataWidth);
            volk_32f_s32f_multiply_32f(smoothingBuf, smoothingBuf, fftSmoothingBeta, dataWidth);
            volk_32f_x2_add_32f(smoothingBuf, latestFFT, smoothingBuf, dataWidth);
            memcpy(latestFFT, smoothingBuf, dataWidth * sizeof(float));
        }

        if (selectedVFO != "" && vfos.size() > 0) {
            float dummy;
            if (snrSmoothing) {
                float newSNR = 0.0f;
                calculateVFOSignalInfo(waterfallVisible ? &rawFFTs[currentFFTLine * rawFFTSize] : rawFFTs, vfos[selectedVFO], dummy, newSNR);
                selectedVFOSNR = (snrSmoothingBeta*selectedVFOSNR) + (snrSmoothingAlpha*newSNR);
            }
            else {
                calculateVFOSignalInfo(waterfallVisible ? &rawFFTs[currentFFTLine * rawFFTSize] : rawFFTs, vfos[selectedVFO], dummy, selectedVFOSNR);
            }
        }

        // If FFT hold is enabled, update it
        if (fftHold && latestFFT != NULL && latestFFTHold != NULL && fftLines != 0) {
            for (int i = 1; i < dataWidth; i++) {
                latestFFTHold[i] = std::max<float>(latestFFT[i], latestFFTHold[i] - fftHoldSpeed);
            }
        }

        buf_mtx.unlock();
    }

    void WaterFall::updatePallette(float colors[][3], int colorCount) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        for (int i = 0; i < WATERFALL_RESOLUTION; i++) {
            int lowerId = floorf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            int upperId = ceilf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            lowerId = std::clamp<int>(lowerId, 0, colorCount - 1);
            upperId = std::clamp<int>(upperId, 0, colorCount - 1);
            float ratio = (((float)i / (float)WATERFALL_RESOLUTION) * colorCount) - lowerId;
            float r = (colors[lowerId][0] * (1.0 - ratio)) + (colors[upperId][0] * (ratio));
            float g = (colors[lowerId][1] * (1.0 - ratio)) + (colors[upperId][1] * (ratio));
            float b = (colors[lowerId][2] * (1.0 - ratio)) + (colors[upperId][2] * (ratio));
            waterfallPallet[i] = ((uint32_t)255 << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
        }
        updateWaterfallFb();
    }

    void WaterFall::updatePalletteFromArray(float* colors, int colorCount) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        for (int i = 0; i < WATERFALL_RESOLUTION; i++) {
            int lowerId = floorf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            int upperId = ceilf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            lowerId = std::clamp<int>(lowerId, 0, colorCount - 1);
            upperId = std::clamp<int>(upperId, 0, colorCount - 1);
            float ratio = (((float)i / (float)WATERFALL_RESOLUTION) * colorCount) - lowerId;
            float r = (colors[(lowerId * 3) + 0] * (1.0 - ratio)) + (colors[(upperId * 3) + 0] * (ratio));
            float g = (colors[(lowerId * 3) + 1] * (1.0 - ratio)) + (colors[(upperId * 3) + 1] * (ratio));
            float b = (colors[(lowerId * 3) + 2] * (1.0 - ratio)) + (colors[(upperId * 3) + 2] * (ratio));
            waterfallPallet[i] = ((uint32_t)255 << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
        }
        updateWaterfallFb();
    }

    void WaterFall::autoRange() {
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        float min = INFINITY;
        float max = -INFINITY;
        for (int i = 0; i < dataWidth; i++) {
            if (latestFFT[i] < min) {
                min = latestFFT[i];
            }
            if (latestFFT[i] > max) {
                max = latestFFT[i];
            }
        }
        fftMin = min - 5;
        fftMax = max + 5;
    }

    void WaterFall::setCenterFrequency(double freq) {
        centerFreq = freq;
        lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
        upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);
        updateAllVFOs();
    }

    double WaterFall::getCenterFrequency() {
        return centerFreq;
    }

    void WaterFall::setBandwidth(double bandWidth) {
        double currentRatio = viewBandwidth / wholeBandwidth;
        wholeBandwidth = bandWidth;
        setViewBandwidth(bandWidth * currentRatio);
        for (auto const& [name, vfo] : vfos) {
            if (vfo->lowerOffset < -(bandWidth / 2)) {
                vfo->setCenterOffset(-(bandWidth / 2));
            }
            if (vfo->upperOffset > (bandWidth / 2)) {
                vfo->setCenterOffset(bandWidth / 2);
            }
        }
        updateAllVFOs();
    }

    double WaterFall::getBandwidth() {
        return wholeBandwidth;
    }

    void WaterFall::setViewBandwidth(double bandWidth) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (bandWidth == viewBandwidth) {
            return;
        }
        if (abs(viewOffset) + (bandWidth / 2.0) > wholeBandwidth / 2.0) {
            if (viewOffset < 0) {
                viewOffset = (bandWidth / 2.0) - (wholeBandwidth / 2.0);
            }
            else {
                viewOffset = (wholeBandwidth / 2.0) - (bandWidth / 2.0);
            }
        }
        viewBandwidth = bandWidth;
        lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
        upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);
        range = findBestRange(bandWidth, maxHSteps);
        refreshLatestFFT(); // [FIX] re-zoom the trace on every zoom change
        if (_fullUpdate) { updateWaterfallFb(); };
        updateAllVFOs();
    }

    double WaterFall::getViewBandwidth() {
        return viewBandwidth;
    }

    void WaterFall::setViewOffset(double offset) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (offset == viewOffset) {
            return;
        }
        if (offset - (viewBandwidth / 2.0) < -(wholeBandwidth / 2.0)) {
            offset = (viewBandwidth / 2.0) - (wholeBandwidth / 2.0);
        }
        if (offset + (viewBandwidth / 2.0) > (wholeBandwidth / 2.0)) {
            offset = (wholeBandwidth / 2.0) - (viewBandwidth / 2.0);
        }
        viewOffset = offset;
        lowerFreq = (centerFreq + viewOffset) - (viewBandwidth / 2.0);
        upperFreq = (centerFreq + viewOffset) + (viewBandwidth / 2.0);
        refreshLatestFFT(); // [FIX] re-zoom the trace on every offset change
        if (_fullUpdate) { updateWaterfallFb(); };
        updateAllVFOs();
    }

    double WaterFall::getViewOffset() {
        return viewOffset;
    }

    void WaterFall::setFFTMin(float min) {
        fftMin = min;
        vRange = findBestRange(fftMax - fftMin, maxVSteps);
    }

    float WaterFall::getFFTMin() {
        return fftMin;
    }

    void WaterFall::setFFTMax(float max) {
        fftMax = max;
        vRange = findBestRange(fftMax - fftMin, maxVSteps);
    }

    float WaterFall::getFFTMax() {
        return fftMax;
    }

    void WaterFall::setFullWaterfallUpdate(bool fullUpdate) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        _fullUpdate = fullUpdate;
    }

    void WaterFall::setWaterfallMin(float min) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (min == waterfallMin) {
            return;
        }
        waterfallMin = min;
        if (_fullUpdate) { updateWaterfallFb(); };
    }

    float WaterFall::getWaterfallMin() {
        return waterfallMin;
    }

    void WaterFall::setWaterfallMax(float max) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (max == waterfallMax) {
            return;
        }
        waterfallMax = max;
        if (_fullUpdate) { updateWaterfallFb(); };
    }

    float WaterFall::getWaterfallMax() {
        return waterfallMax;
    }

    void WaterFall::updateAllVFOs(bool checkRedrawRequired) {
        for (auto const& [name, vfo] : vfos) {
            if (checkRedrawRequired && !vfo->redrawRequired) { continue; }
            vfo->updateDrawingVars(viewBandwidth, dataWidth, viewOffset, widgetPos, fftHeight);
            vfo->wfRectMin = ImVec2(vfo->rectMin.x, wfMin.y);
            vfo->wfRectMax = ImVec2(vfo->rectMax.x, wfMax.y);
            vfo->wfLineMin = ImVec2(vfo->lineMin.x, wfMin.y - 1);
            vfo->wfLineMax = ImVec2(vfo->lineMax.x, wfMax.y - 1);
            vfo->wfLbwSelMin = ImVec2(vfo->wfRectMin.x - 2, vfo->wfRectMin.y);
            vfo->wfLbwSelMax = ImVec2(vfo->wfRectMin.x + 2, vfo->wfRectMax.y);
            vfo->wfRbwSelMin = ImVec2(vfo->wfRectMax.x - 2, vfo->wfRectMin.y);
            vfo->wfRbwSelMax = ImVec2(vfo->wfRectMax.x + 2, vfo->wfRectMax.y);
            vfo->redrawRequired = false;
        }
    }

    void WaterFall::setRawFFTSize(int size) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        rawFFTSize = size;
        int wfSize = std::max<int>(1, waterfallHeight);
        if (rawFFTs != NULL) {
            rawFFTs = (float*)realloc(rawFFTs, rawFFTSize * wfSize * sizeof(float));
        }
        else {
            rawFFTs = (float*)malloc(rawFFTSize * wfSize * sizeof(float));
        }
        fftLines = 0;
        memset(rawFFTs, 0, rawFFTSize * waterfallHeight * sizeof(float));
        updateWaterfallFb();
    }

    void WaterFall::setBandPlanPos(int pos) {
        bandPlanPos = pos;
    }

    void WaterFall::setFFTHold(bool hold) {
        fftHold = hold;
        if (fftHold && latestFFTHold) {
            for (int i = 0; i < dataWidth; i++) {
                latestFFTHold[i] = -1000.0;
            }
        }
    }

    void WaterFall::setFFTHoldSpeed(float speed) {
        fftHoldSpeed = speed;
    }

    void WaterFall::setFFTSmoothing(bool enabled) {
        std::lock_guard<std::mutex> lck(smoothingBufMtx);
        fftSmoothing = enabled;

        // Free buffer if not null
        if (smoothingBuf) {delete[] smoothingBuf; }

        // If disabled, stop here
        if (!enabled) {
            smoothingBuf = NULL;
            return;
        }

        // Allocate and copy existing FFT into it
        smoothingBuf = new float[dataWidth];
        if (latestFFT) {
            std::lock_guard<std::recursive_mutex> lck2(latestFFTMtx);
            memcpy(smoothingBuf, latestFFT, dataWidth * sizeof(float));
        }
        else {
            memset(smoothingBuf, 0, dataWidth * sizeof(float));
        }
    }

    void WaterFall::setFFTSmoothingSpeed(float speed) {
        std::lock_guard<std::mutex> lck(smoothingBufMtx);
        fftSmoothingAlpha = speed;
        fftSmoothingBeta = 1.0f - speed;
    }

    void WaterFall::setSNRSmoothing(bool enabled) {
        snrSmoothing = enabled;
    }

    void WaterFall::setSNRSmoothingSpeed(float speed) {
        snrSmoothingAlpha = speed;
        snrSmoothingBeta = 1.0f - speed;
    }

    float* WaterFall::acquireLatestFFT(int& width) {
        latestFFTMtx.lock();
        if (!latestFFT) {
            latestFFTMtx.unlock();
            return NULL;
        }
        width = dataWidth;
        return latestFFT;
    }

    void WaterFall::releaseLatestFFT() {
        latestFFTMtx.unlock();
    }

    void WaterfallVFO::setOffset(double offset) {
        generalOffset = offset;
        if (reference == REF_CENTER) {
            centerOffset = offset;
            lowerOffset = offset - (bandwidth / 2.0);
            upperOffset = offset + (bandwidth / 2.0);
        }
        else if (reference == REF_LOWER) {
            lowerOffset = offset;
            centerOffset = offset + (bandwidth / 2.0);
            upperOffset = offset + bandwidth;
        }
        else if (reference == REF_UPPER) {
            upperOffset = offset;
            centerOffset = offset - (bandwidth / 2.0);
            lowerOffset = offset - bandwidth;
        }
        centerOffsetChanged = true;
        upperOffsetChanged = true;
        lowerOffsetChanged = true;
        redrawRequired = true;
    }

    void WaterfallVFO::setCenterOffset(double offset) {
        if (reference == REF_CENTER) {
            generalOffset = offset;
        }
        else if (reference == REF_LOWER) {
            generalOffset = offset - (bandwidth / 2.0);
        }
        else if (reference == REF_UPPER) {
            generalOffset = offset + (bandwidth / 2.0);
        }
        centerOffset = offset;
        lowerOffset = offset - (bandwidth / 2.0);
        upperOffset = offset + (bandwidth / 2.0);
        centerOffsetChanged = true;
        upperOffsetChanged = true;
        lowerOffsetChanged = true;
        redrawRequired = true;
    }

    void WaterfallVFO::setBandwidth(double bw) {
        if (bandwidth == bw || bw < 0) {
            return;
        }
        bandwidth = bw;
        if (reference == REF_CENTER) {
            lowerOffset = centerOffset - (bandwidth / 2.0);
            upperOffset = centerOffset + (bandwidth / 2.0);
        }
        else if (reference == REF_LOWER) {
            centerOffset = lowerOffset + (bandwidth / 2.0);
            upperOffset = lowerOffset + bandwidth;
            centerOffsetChanged = true;
        }
        else if (reference == REF_UPPER) {
            centerOffset = upperOffset - (bandwidth / 2.0);
            lowerOffset = upperOffset - bandwidth;
            centerOffsetChanged = true;
        }
        bandwidthChanged = true;
        redrawRequired = true;
    }

    void WaterfallVFO::setReference(int ref) {
        if (reference == ref || ref < 0 || ref >= _REF_COUNT) {
            return;
        }
        reference = ref;
        setOffset(generalOffset);
    }

    void WaterfallVFO::setNotchOffset(double offset) {
        notchOffset = offset;
        redrawRequired = true;
    }

    void WaterfallVFO::setNotchVisible(bool visible) {
        notchVisible = visible;
        redrawRequired = true;
    }

    void WaterfallVFO::updateDrawingVars(double viewBandwidth, float dataWidth, double viewOffset, ImVec2 widgetPos, int fftHeight) {
        int center = roundf((((centerOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));
        int left = roundf((((lowerOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));
        int right = roundf((((upperOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));
        int notch = roundf((((notchOffset + centerOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));

        // Check weather the line is visible
        if (left >= 0 && left < dataWidth && reference == REF_LOWER) {
            lineVisible = true;
        }
        else if (center >= 0 && center < dataWidth && reference == REF_CENTER) {
            lineVisible = true;
        }
        else if (right >= 0 && right < dataWidth && reference == REF_UPPER) {
            lineVisible = true;
        }
        else {
            lineVisible = false;
        }

        // Calculate the position of the line
        if (reference == REF_LOWER) {
            lineMin = ImVec2(gui::waterfall.fftAreaMin.x + left, gui::waterfall.fftAreaMin.y);
            lineMax = ImVec2(gui::waterfall.fftAreaMin.x + left, gui::waterfall.fftAreaMax.y - 1);
        }
        else if (reference == REF_CENTER) {
            lineMin = ImVec2(gui::waterfall.fftAreaMin.x + center, gui::waterfall.fftAreaMin.y);
            lineMax = ImVec2(gui::waterfall.fftAreaMin.x + center, gui::waterfall.fftAreaMax.y - 1);
        }
        else if (reference == REF_UPPER) {
            lineMin = ImVec2(gui::waterfall.fftAreaMin.x + right, gui::waterfall.fftAreaMin.y);
            lineMax = ImVec2(gui::waterfall.fftAreaMin.x + right, gui::waterfall.fftAreaMax.y - 1);
        }

        int _left = left;
        int _right = right;
        left = std::clamp<int>(left, 0, dataWidth - 1);
        right = std::clamp<int>(right, 0, dataWidth - 1);
        leftClamped = (left != _left);
        rightClamped = (right != _right);

        rectMin = ImVec2(gui::waterfall.fftAreaMin.x + left, gui::waterfall.fftAreaMin.y + 1);
        rectMax = ImVec2(gui::waterfall.fftAreaMin.x + right + 1, gui::waterfall.fftAreaMax.y);

        float gripSize = 2.0f * style::uiScale;
        lbwSelMin = ImVec2(rectMin.x - gripSize, rectMin.y);
        lbwSelMax = ImVec2(rectMin.x + gripSize, rectMax.y);
        rbwSelMin = ImVec2(rectMax.x - gripSize, rectMin.y);
        rbwSelMax = ImVec2(rectMax.x + gripSize, rectMax.y);

        notchMin = ImVec2(gui::waterfall.fftAreaMin.x + notch - gripSize, gui::waterfall.fftAreaMin.y);
        notchMax = ImVec2(gui::waterfall.fftAreaMin.x + notch + gripSize, gui::waterfall.fftAreaMax.y - 1);
    }

    void WaterfallVFO::draw(ImGuiWindow* window, bool selected) {
        window->DrawList->AddRectFilled(rectMin, rectMax, color);
        if (lineVisible) {
            window->DrawList->AddLine(lineMin, lineMax, selected ? IM_COL32(255, 0, 0, 255) : IM_COL32(255, 255, 0, 255), style::uiScale);
        }

        if (notchVisible) {
            window->DrawList->AddRectFilled(notchMin, notchMax, IM_COL32(255, 0, 0, 127));
        }

        if (!gui::mainWindow.lockWaterfallControls && !gui::waterfall.inputHandled) {
            ImVec2 mousePos = ImGui::GetMousePos();
            if (rectMax.x - rectMin.x < 10) { return; }
            if (reference != REF_LOWER && !bandwidthLocked && !leftClamped) {
                if (IS_IN_AREA(mousePos, lbwSelMin, lbwSelMax)) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW); }
                else if (IS_IN_AREA(mousePos, wfLbwSelMin, wfLbwSelMax)) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                }
            }
            if (reference != REF_UPPER && !bandwidthLocked && !rightClamped) {
                if (IS_IN_AREA(mousePos, rbwSelMin, rbwSelMax)) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW); }
                else if (IS_IN_AREA(mousePos, wfRbwSelMin, wfRbwSelMax)) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                }
            }
        }
    };

    void WaterFall::showWaterfall() {
        buf_mtx.lock();
        if (rawFFTs == NULL) {
            flog::error("Null rawFFT");
        }
        waterfallVisible = true;
        onResize();
        memset(rawFFTs, 0, waterfallHeight * rawFFTSize * sizeof(float));
        updateWaterfallFb();
        buf_mtx.unlock();
    }

    void WaterFall::hideWaterfall() {
        buf_mtx.lock();
        waterfallVisible = false;
        onResize();
        buf_mtx.unlock();
    }

    void WaterFall::setFFTHeight(int height) {
        FFTAreaHeight = height;
        newFFTAreaHeight = height;
        buf_mtx.lock();
        onResize();
        buf_mtx.unlock();
    }

    int WaterFall::getFFTHeight() {
        return FFTAreaHeight;
    }

    void WaterFall::showBandplan() {
        bandplanVisible = true;
    }

    void WaterFall::hideBandplan() {
        bandplanVisible = false;
    }

    void WaterfallVFO::setSnapInterval(double interval) {
        snapInterval = interval;
    }
};
