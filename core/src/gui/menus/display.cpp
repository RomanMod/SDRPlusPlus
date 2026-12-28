#include <gui/menus/display.h>
#include <imgui.h>
#include <gui/gui.h>
#include <core.h>
#include <gui/colormaps.h>
#include <gui/gui.h>
#include <gui/main_window.h>
#include <signal_path/signal_path.h>
#include <gui/style.h>
#include <utils/optionlist.h>
#include <algorithm>
#include <utils/flog.h>
#include <fstream>
#include <sstream>
#ifdef __ANDROID__
#include <android_backend.h>
#endif

namespace displaymenu {
    bool showWaterfall;
    bool fullWaterfallUpdate = true;
    int colorMapId = 0;
    std::vector<std::string> colorMapNames;
    std::string colorMapNamesTxt = "";
    std::string colorMapAuthor = "";
    int selectedWindow = 0;
    int fftRate = 20;
    int fftSizeId = 0;
    int uiScaleId = 0;
    bool restartRequired = false;
    bool fftHold = false;
    int fftHoldSpeed = 60;
    bool fftSmoothing = false;
    int wfAveraging = 1;
    int fftSmoothingSpeed = 100;
    bool snrSmoothing = false;
    int snrSmoothingSpeed = 20;
    bool showPeakLabels = true;      // [FEATURE]
    int peakThresholdDb = 12;        // [FEATURE]
    bool normalizeSpectrum = false;  // [FEATURE]
    bool debugLog = false;           // [FEATURE]
    int maxFpsId = 0;                // [FEATURE]
    const int maxFpsValues[] = { 0, 60, 30, 20, 15 };

    OptionList<int, int> fftSizes;
    OptionList<float, float> uiScales;

    const IQFrontEnd::FFTWindow fftWindowList[] = {
        IQFrontEnd::FFTWindow::RECTANGULAR,
        IQFrontEnd::FFTWindow::BLACKMAN,
        IQFrontEnd::FFTWindow::NUTTALL
    };

    void updateFFTSpeeds() {
        gui::waterfall.setFFTHoldSpeed((float)fftHoldSpeed / ((float)fftRate * 10.0f));
        gui::waterfall.setFFTSmoothingSpeed(std::min<float>((float)fftSmoothingSpeed / (float)(fftRate * 10.0f), 1.0f));
        gui::waterfall.setSNRSmoothingSpeed(std::min<float>((float)snrSmoothingSpeed / (float)(fftRate * 10.0f), 1.0f));
    }

    bool getFFTHold() { return fftHold; }

    void setFFTHold(bool on) {
        fftHold = on;
        gui::waterfall.setFFTHold(fftHold);
        core::configManager.acquire();
        core::configManager.conf["fftHold"] = fftHold;
        core::configManager.release(true);
    }

    int getFFTRate() { return fftRate; }

    void setFFTRate(int rate) {
        fftRate = std::clamp<int>(rate, 1, 100);
        sigpath::iqFrontEnd.setFFTRate(fftRate);
        updateFFTSpeeds();
        core::configManager.acquire();
        core::configManager.conf["fftRate"] = fftRate;
        core::configManager.release(true);
    }

    void init() {
        // Define FFT sizes
        fftSizes.define(524288, "524288", 524288);
        fftSizes.define(262144, "262144", 262144);
        fftSizes.define(131072, "131072", 131072);
        fftSizes.define(65536, "65536", 65536);
        fftSizes.define(32768, "32768", 32768);
        fftSizes.define(16384, "16384", 16384);
        fftSizes.define(8192, "8192", 8192);
        fftSizes.define(4096, "4096", 4096);
        fftSizes.define(2048, "2048", 2048);
        fftSizes.define(1024, "1024", 1024);

        showWaterfall = core::configManager.conf["showWaterfall"];
        showWaterfall ? gui::waterfall.showWaterfall() : gui::waterfall.hideWaterfall();
        std::string colormapName = core::configManager.conf["colorMap"];
        if (colormaps::maps.find(colormapName) != colormaps::maps.end()) {
            colormaps::Map map = colormaps::maps[colormapName];
            gui::waterfall.updatePalletteFromArray(map.map, map.entryCount);
        }

        for (auto const& [name, map] : colormaps::maps) {
            colorMapNames.push_back(name);
            colorMapNamesTxt += name;
            colorMapNamesTxt += '\0';
            if (name == colormapName) {
                colorMapId = (colorMapNames.size() - 1);
                colorMapAuthor = map.author;
            }
        }

        fullWaterfallUpdate = core::configManager.conf["fullWaterfallUpdate"];
        gui::waterfall.setFullWaterfallUpdate(fullWaterfallUpdate);

        fftSizeId = fftSizes.valueId(65536);
        int size = core::configManager.conf["fftSize"];
        if (fftSizes.keyExists(size)) {
            fftSizeId = fftSizes.keyId(size);
        }
        sigpath::iqFrontEnd.setFFTSize(fftSizes.value(fftSizeId));

        fftRate = core::configManager.conf["fftRate"];
        sigpath::iqFrontEnd.setFFTRate(fftRate);

        selectedWindow = std::clamp<int>((int)core::configManager.conf["fftWindow"], 0, (sizeof(fftWindowList) / sizeof(IQFrontEnd::FFTWindow)) - 1);
        sigpath::iqFrontEnd.setFFTWindow(fftWindowList[selectedWindow]);

        gui::menu.locked = core::configManager.conf["lockMenuOrder"];

        fftHold = core::configManager.conf["fftHold"];
        fftHoldSpeed = core::configManager.conf["fftHoldSpeed"];
        gui::waterfall.setFFTHold(fftHold);
        fftSmoothing = core::configManager.conf["fftSmoothing"];
        fftSmoothingSpeed = core::configManager.conf["fftSmoothingSpeed"];
        gui::waterfall.setFFTSmoothing(fftSmoothing);
        if (core::configManager.conf.contains("waterfallAveraging")) { wfAveraging = std::clamp<int>((int)core::configManager.conf["waterfallAveraging"], 1, 32); }
        gui::waterfall.setWaterfallAveraging(wfAveraging);
        if (core::configManager.conf.contains("waterfallTracks")) { gui::waterfall.setWaterfallTracks(core::configManager.conf["waterfallTracks"]); }
        snrSmoothing = core::configManager.conf["snrSmoothing"];
        snrSmoothingSpeed = core::configManager.conf["snrSmoothingSpeed"];
        gui::waterfall.setSNRSmoothing(snrSmoothing);
        updateFFTSpeeds();

        // [FEATURE] Peak labels / spectrum normalization. contains() is checked so that an old config file without
        // these keys does not throw; the defaults then stay in effect and the keys are written on first change.
        if (core::configManager.conf.contains("showPeakLabels")) { showPeakLabels = core::configManager.conf["showPeakLabels"]; }
        if (core::configManager.conf.contains("peakThresholdDb")) { peakThresholdDb = core::configManager.conf["peakThresholdDb"]; }
        if (core::configManager.conf.contains("normalizeSpectrum")) { normalizeSpectrum = core::configManager.conf["normalizeSpectrum"]; }
        peakThresholdDb = std::clamp<int>(peakThresholdDb, 3, 60);
        gui::waterfall.showPeakLabels = showPeakLabels;
        gui::waterfall.peakThresholdDb = (float)peakThresholdDb;
        if (core::configManager.conf.contains("peakLineOn")) { gui::waterfall.peakLineOn = core::configManager.conf["peakLineOn"]; }
        if (core::configManager.conf.contains("peakLineDb")) { gui::waterfall.peakLineDb = std::clamp<float>((float)core::configManager.conf["peakLineDb"], -200.0f, 50.0f); }
        gui::waterfall.normalizeSpectrum = normalizeSpectrum;

        // [FEATURE] Debug log file and frame limiter
        if (core::configManager.conf.contains("debugLog") && core::configManager.conf["debugLog"].is_boolean()) { debugLog = core::configManager.conf["debugLog"]; }
        if (core::configManager.conf.contains("maxFps") && core::configManager.conf["maxFps"].is_number()) {
            const int mf = core::configManager.conf["maxFps"];
            for (int i = 0; i < 5; i++) { if (maxFpsValues[i] == mf) { maxFpsId = i; } }
        }
        gui::mainWindow.maxFps = maxFpsValues[maxFpsId];

        // Define and load UI scales
        uiScales.define(1.0f, "100%", 1.0f);
        uiScales.define(2.0f, "200%", 2.0f);
        uiScales.define(3.0f, "300%", 3.0f);
        uiScales.define(4.0f, "400%", 4.0f);
        uiScaleId = uiScales.valueId(style::uiScale);
    }

    void setWaterfallShown(bool shown) {
        showWaterfall = shown;
        showWaterfall ? gui::waterfall.showWaterfall() : gui::waterfall.hideWaterfall();
        core::configManager.acquire();
        core::configManager.conf["showWaterfall"] = showWaterfall;
        core::configManager.release(true);
    }

    void checkKeybinds() {
        if (ImGui::IsKeyPressed(ImGuiKey_Home, false)) {
            setWaterfallShown(!showWaterfall);
        }
    }

    void draw(void* ctx) {
        float menuWidth = ImGui::GetContentRegionAvail().x;
        if (ImGui::Checkbox("Show Waterfall##_sdrpp", &showWaterfall)) {
            setWaterfallShown(showWaterfall);
        }

        if (ImGui::Checkbox("Full Waterfall Update##_sdrpp", &fullWaterfallUpdate)) {
            gui::waterfall.setFullWaterfallUpdate(fullWaterfallUpdate);
            core::configManager.acquire();
            core::configManager.conf["fullWaterfallUpdate"] = fullWaterfallUpdate;
            core::configManager.release(true);
        }

        if (ImGui::Checkbox("Lock Menu Order##_sdrpp", &gui::menu.locked)) {
            core::configManager.acquire();
            core::configManager.conf["lockMenuOrder"] = gui::menu.locked;
            core::configManager.release(true);
        }

        if (ImGui::Checkbox("FFT Hold##_sdrpp", &fftHold)) {
            gui::waterfall.setFFTHold(fftHold);
            core::configManager.acquire();
            core::configManager.conf["fftHold"] = fftHold;
            core::configManager.release(true);
        }
        ImGui::SameLine();
        ImGui::FillWidth();
        if (ImGui::InputInt("##sdrpp_fft_hold_speed", &fftHoldSpeed)) {
            updateFFTSpeeds();
            core::configManager.acquire();
            core::configManager.conf["fftHoldSpeed"] = fftHoldSpeed;
            core::configManager.release(true);
        }

        ImGui::LeftLabel("Waterfall averaging");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::SliderInt("##_sdrpp_wf_avg", &wfAveraging, 1, 32)) {
            gui::waterfall.setWaterfallAveraging(wfAveraging);
            core::configManager.acquire();
            core::configManager.conf["waterfallAveraging"] = wfAveraging;
            core::configManager.release(true);
        }

        if (ImGui::Checkbox("FFT Smoothing##_sdrpp", &fftSmoothing)) {
            gui::waterfall.setFFTSmoothing(fftSmoothing);
            core::configManager.acquire();
            core::configManager.conf["fftSmoothing"] = fftSmoothing;
            core::configManager.release(true);
        }
        ImGui::SameLine();
        ImGui::FillWidth();
        if (ImGui::InputInt("##sdrpp_fft_smoothing_speed", &fftSmoothingSpeed)) {
            fftSmoothingSpeed = std::max<int>(fftSmoothingSpeed, 1);
            updateFFTSpeeds();
            core::configManager.acquire();
            core::configManager.conf["fftSmoothingSpeed"] = fftSmoothingSpeed;
            core::configManager.release(true);
        }

        if (ImGui::Checkbox("SNR Smoothing##_sdrpp", &snrSmoothing)) {
            gui::waterfall.setSNRSmoothing(snrSmoothing);
            core::configManager.acquire();
            core::configManager.conf["snrSmoothing"] = snrSmoothing;
            core::configManager.release(true);
        }
        ImGui::SameLine();
        ImGui::FillWidth();
        if (ImGui::InputInt("##sdrpp_snr_smoothing_speed", &snrSmoothingSpeed)) {
            snrSmoothingSpeed = std::max<int>(snrSmoothingSpeed, 1);
            updateFFTSpeeds();
            core::configManager.acquire();
            core::configManager.conf["snrSmoothingSpeed"] = snrSmoothingSpeed;
            core::configManager.release(true);
        }

        // [FEATURE] Peak labels
        if (ImGui::Checkbox("Peak Labels##_sdrpp", &showPeakLabels)) {
            gui::waterfall.showPeakLabels = showPeakLabels;
            core::configManager.acquire();
            core::configManager.conf["showPeakLabels"] = showPeakLabels;
            core::configManager.release(true);
        }
        ImGui::SameLine();
        ImGui::FillWidth();
        if (ImGui::InputInt("##sdrpp_peak_threshold", &peakThresholdDb)) {
            peakThresholdDb = std::clamp<int>(peakThresholdDb, 3, 60);
            gui::waterfall.peakThresholdDb = (float)peakThresholdDb;
            core::configManager.acquire();
            core::configManager.conf["peakThresholdDb"] = peakThresholdDb;
            core::configManager.release(true);
        }

        // [FEATURE] Spectrum normalization
        if (ImGui::Checkbox("Normalize Spectrum##_sdrpp", &normalizeSpectrum)) {
            gui::waterfall.normalizeSpectrum = normalizeSpectrum;
            core::configManager.acquire();
            core::configManager.conf["normalizeSpectrum"] = normalizeSpectrum;
            core::configManager.release(true);
        }

        // [FEATURE] Less CPU: limit the UI frame rate
        ImGui::LeftLabel("Max FPS");
        ImGui::FillWidth();
        if (ImGui::Combo("##sdrpp_max_fps", &maxFpsId, "Unlimited (screen rate)\0" "60\0" "30\0" "20\0" "15\0")) {
            gui::mainWindow.maxFps = maxFpsValues[maxFpsId];
            core::configManager.acquire();
            core::configManager.conf["maxFps"] = maxFpsValues[maxFpsId];
            core::configManager.release(true);
        }

        // [FEATURE] Debug log (testing only, it slows the app down a little)
        if (ImGui::Checkbox("Debug log to file (testing only)##_sdrpp", &debugLog)) {
            flog::setLogFile(debugLog ? (flog::logDirectory((std::string)core::args["root"]) + "/sdrpp_debug.log") : std::string(""));
            if (debugLog) { flog::info("Debug log enabled"); }
            core::configManager.acquire();
            core::configManager.conf["debugLog"] = debugLog;
            core::configManager.release(true);
        }
        if (debugLog) {
            const std::string lp = flog::logFilePath();
            ImGui::TextWrapped("Log file: %s (the previous run is kept as .old)", lp.empty() ? "(could not be created)" : lp.c_str());
#ifdef __ANDROID__
            if (!lp.empty() && ImGui::Button("Share the log##_sdrpp_sharelog", ImVec2(menuWidth, 0))) {
                std::ifstream f(lp, std::ios::binary);
                std::stringstream ss;
                ss << f.rdbuf();
                if (!backend::shareText("SDR++ debug log", ss.str())) { ImGui::SetClipboardText(ss.str().c_str()); }
            }
#endif
        }

        ImGui::LeftLabel("High-DPI Scaling");
        ImGui::FillWidth();
        if (ImGui::Combo("##sdrpp_ui_scale", &uiScaleId, uiScales.txt)) {
            core::configManager.acquire();
            core::configManager.conf["uiScale"] = uiScales[uiScaleId];
            core::configManager.release(true);
            restartRequired = true;
        }

        ImGui::LeftLabel("FFT Framerate");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##sdrpp_fft_rate", &fftRate, 1, 10)) {
            fftRate = std::max<int>(1, fftRate);
            sigpath::iqFrontEnd.setFFTRate(fftRate);
            updateFFTSpeeds();
            core::configManager.acquire();
            core::configManager.conf["fftRate"] = fftRate;
            core::configManager.release(true);
        }

        ImGui::LeftLabel("FFT Size");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo("##sdrpp_fft_size", &fftSizeId, fftSizes.txt)) {
            sigpath::iqFrontEnd.setFFTSize(fftSizes.value(fftSizeId));
            core::configManager.acquire();
            core::configManager.conf["fftSize"] = fftSizes.key(fftSizeId);
            core::configManager.release(true);
        }

        ImGui::LeftLabel("FFT Window");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo("##sdrpp_fft_window", &selectedWindow, "Rectangular\0Blackman\0Nuttall\0")) {
            sigpath::iqFrontEnd.setFFTWindow(fftWindowList[selectedWindow]);
            core::configManager.acquire();
            core::configManager.conf["fftWindow"] = selectedWindow;
            core::configManager.release(true);
        }

        if (colorMapNames.size() > 0) {
            ImGui::LeftLabel("Color Map");
            ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
            if (ImGui::Combo("##_sdrpp_color_map_sel", &colorMapId, colorMapNamesTxt.c_str())) {
                colormaps::Map map = colormaps::maps[colorMapNames[colorMapId]];
                gui::waterfall.updatePalletteFromArray(map.map, map.entryCount);
                core::configManager.acquire();
                core::configManager.conf["colorMap"] = colorMapNames[colorMapId];
                core::configManager.release(true);
                colorMapAuthor = map.author;
            }
            ImGui::Text("Color map Author: %s", colorMapAuthor.c_str());
        }

        if (restartRequired) {
            ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "Restart required.");
        }
    }
}
