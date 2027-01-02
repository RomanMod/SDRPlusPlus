#include <algorithm>
#include <cmath>
#include <vector>
#include <chrono>
#include <thread>
#include <gui/main_window.h>
#include <gui/gui.h>
#include "imgui.h"
#include <imgui_internal.h>
#include <stdio.h>
#include <thread>
#include <complex>
#include <gui/widgets/waterfall.h>
#include <gui/widgets/frequency_select.h>
#include <signal_path/iq_frontend.h>
#include <gui/icons.h>
#include <gui/widgets/bandplan.h>
#include <gui/style.h>
#include <config.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/menus/source.h>
#include <gui/menus/display.h>
#include <gui/screenshot.h>
#include <gui/menus/bandplan.h>
#include <gui/menus/sink.h>
#include <gui/menus/vfo_color.h>
#include <gui/menus/module_manager.h>
#include <gui/menus/theme.h>
#include <gui/dialogs/credits.h>
#include <filesystem>
#include <signal_path/source.h>
#include <gui/dialogs/loading_screen.h>
#include <gui/colormaps.h>
#include <gui/widgets/snr_meter.h>
#include <gui/tuner.h>

void MainWindow::init() {
    LoadingScreen::show("Initializing UI");
    gui::waterfall.init();
    gui::waterfall.setRawFFTSize(fftSize);

    credits::init();

    core::configManager.acquire();
    json menuElements = core::configManager.conf["menuElements"];
    std::string modulesDir = core::configManager.conf["modulesDirectory"];
    std::string resourcesDir = core::configManager.conf["resourcesDirectory"];
    core::configManager.release();

    // Assert that directories are absolute
    modulesDir = std::filesystem::absolute(modulesDir).string();
    resourcesDir = std::filesystem::absolute(resourcesDir).string();

    // Load menu elements
    gui::menu.order.clear();
    for (auto& elem : menuElements) {
        if (!elem.contains("name")) {
            flog::error("Menu element is missing name key");
            continue;
        }
        if (!elem["name"].is_string()) {
            flog::error("Menu element name isn't a string");
            continue;
        }
        if (!elem.contains("open")) {
            flog::error("Menu element is missing open key");
            continue;
        }
        if (!elem["open"].is_boolean()) {
            flog::error("Menu element name isn't a string");
            continue;
        }
        Menu::MenuOption_t opt;
        opt.name = elem["name"];
        opt.open = elem["open"];
        gui::menu.order.push_back(opt);
    }

    gui::menu.registerEntry("Source", sourcemenu::draw, NULL);
    gui::menu.registerEntry("Sinks", sinkmenu::draw, NULL);
    gui::menu.registerEntry("Band Plan", bandplanmenu::draw, NULL);
    gui::menu.registerEntry("Display", displaymenu::draw, NULL);
    gui::menu.registerEntry("Theme", thememenu::draw, NULL);
    gui::menu.registerEntry("VFO Color", vfo_color_menu::draw, NULL);
    gui::menu.registerEntry("Module Manager", module_manager_menu::draw, NULL);

    gui::freqSelect.init();

    // Set default values for waterfall in case no source init's it
    gui::waterfall.setBandwidth(8000000);
    gui::waterfall.setViewBandwidth(8000000);

    fft_in = (fftwf_complex*)fftwf_malloc(sizeof(fftwf_complex) * fftSize);
    fft_out = (fftwf_complex*)fftwf_malloc(sizeof(fftwf_complex) * fftSize);
    fftwPlan = fftwf_plan_dft_1d(fftSize, fft_in, fft_out, FFTW_FORWARD, FFTW_ESTIMATE);

    sigpath::iqFrontEnd.init(&dummyStream, 8000000, true, 1, false, 1024, 20.0, IQFrontEnd::FFTWindow::NUTTALL, acquireFFTBuffer, releaseFFTBuffer, this);
    sigpath::iqFrontEnd.start();

    vfoCreatedHandler.handler = vfoAddedHandler;
    vfoCreatedHandler.ctx = this;
    sigpath::vfoManager.onVfoCreated.bindHandler(&vfoCreatedHandler);

    flog::info("Loading modules");

    // Load modules from /module directory
    if (std::filesystem::is_directory(modulesDir)) {
        for (const auto& file : std::filesystem::directory_iterator(modulesDir)) {
            std::string path = file.path().generic_string();
            if (file.path().extension().generic_string() != SDRPP_MOD_EXTENTSION) {
                continue;
            }
            if (!file.is_regular_file()) { continue; }
            flog::info("Loading {0}", path);
            LoadingScreen::show("Loading " + file.path().filename().string());
            core::moduleManager.loadModule(path);
        }
    }
    else {
        flog::warn("Module directory {0} does not exist, not loading modules from directory", modulesDir);
    }

    // Read module config
    core::configManager.acquire();
    std::vector<std::string> modules = core::configManager.conf["modules"];
    auto modList = core::configManager.conf["moduleInstances"].items();
    core::configManager.release();

    // Load additional modules specified through config
    for (auto const& path : modules) {
#ifndef __ANDROID__
        std::string apath = std::filesystem::absolute(path).string();
        flog::info("Loading {0}", apath);
        LoadingScreen::show("Loading " + std::filesystem::path(path).filename().string());
        core::moduleManager.loadModule(apath);
#else
        core::moduleManager.loadModule(path);
#endif
    }

    // Create module instances
    for (auto const& [name, _module] : modList) {
        std::string mod = _module["module"];
        bool enabled = _module["enabled"];
        flog::info("Initializing {0} ({1})", name, mod);
        LoadingScreen::show("Initializing " + name + " (" + mod + ")");
        core::moduleManager.createInstance(name, mod);
        if (!enabled) { core::moduleManager.disableInstance(name); }
    }

    // Load color maps
    LoadingScreen::show("Loading color maps");
    flog::info("Loading color maps");
    if (std::filesystem::is_directory(resourcesDir + "/colormaps")) {
        for (const auto& file : std::filesystem::directory_iterator(resourcesDir + "/colormaps")) {
            std::string path = file.path().generic_string();
            LoadingScreen::show("Loading " + file.path().filename().string());
            flog::info("Loading {0}", path);
            if (file.path().extension().generic_string() != ".json") {
                continue;
            }
            if (!file.is_regular_file()) { continue; }
            colormaps::loadMap(path);
        }
    }
    else {
        flog::warn("Color map directory {0} does not exist, not loading modules from directory", modulesDir);
    }

    gui::waterfall.updatePalletteFromArray(colormaps::maps["Turbo"].map, colormaps::maps["Turbo"].entryCount);

    sourcemenu::init();
    sinkmenu::init();
    bandplanmenu::init();
    displaymenu::init();
    vfo_color_menu::init();
    module_manager_menu::init();

    // TODO for 0.2.5
    // Fix gain not updated on startup, soapysdr

    // Update UI settings
    LoadingScreen::show("Loading configuration");
    core::configManager.acquire();
    fftMin = core::configManager.conf["min"];
    fftMax = core::configManager.conf["max"];
    if (core::configManager.conf.contains("sidePanelOpen")) { sidePanelOpen = core::configManager.conf["sidePanelOpen"]; }
    gui::waterfall.setFFTMin(fftMin);
    gui::waterfall.setWaterfallMin(fftMin);
    gui::waterfall.setFFTMax(fftMax);
    gui::waterfall.setWaterfallMax(fftMax);

    double frequency = core::configManager.conf["frequency"];

    showMenu = core::configManager.conf["showMenu"];
    startedWithMenuClosed = !showMenu;

    gui::freqSelect.setFrequency(frequency);
    gui::freqSelect.frequencyChanged = false;
    sigpath::sourceManager.tune(frequency);
    gui::waterfall.setCenterFrequency(frequency);
    bw = 1.0;
    gui::waterfall.vfoFreqChanged = false;
    gui::waterfall.centerFreqMoved = false;
    gui::waterfall.selectFirstVFO();

    menuWidth = core::configManager.conf["menuWidth"];
    newWidth = menuWidth;

    fftHeight = core::configManager.conf["fftHeight"];
    gui::waterfall.setFFTHeight(fftHeight);

    tuningMode = core::configManager.conf["centerTuning"] ? tuner::TUNER_MODE_CENTER : tuner::TUNER_MODE_NORMAL;
    gui::waterfall.VFOMoveSingleClick = (tuningMode == tuner::TUNER_MODE_CENTER);

    core::configManager.release();

    // Correct the offset of all VFOs so that they fit on the screen
    float finalBwHalf = gui::waterfall.getBandwidth() / 2.0;
    for (auto& [_name, _vfo] : gui::waterfall.vfos) {
        if (_vfo->lowerOffset < -finalBwHalf) {
            sigpath::vfoManager.setCenterOffset(_name, (_vfo->bandwidth / 2) - finalBwHalf);
            continue;
        }
        if (_vfo->upperOffset > finalBwHalf) {
            sigpath::vfoManager.setCenterOffset(_name, finalBwHalf - (_vfo->bandwidth / 2));
            continue;
        }
    }

    autostart = core::args["autostart"].b();
    initComplete = true;

    core::moduleManager.doPostInitAll();
}

float* MainWindow::acquireFFTBuffer(void* ctx) {
    return gui::waterfall.getFFTBuffer();
}

void MainWindow::releaseFFTBuffer(void* ctx) {
    gui::waterfall.pushFFT();
}

void MainWindow::vfoAddedHandler(VFOManager::VFO* vfo, void* ctx) {
    MainWindow* _this = (MainWindow*)ctx;
    std::string name = vfo->getName();
    core::configManager.acquire();
    if (!core::configManager.conf["vfoOffsets"].contains(name)) {
        core::configManager.release();
        return;
    }
    double offset = core::configManager.conf["vfoOffsets"][name];
    core::configManager.release();

    double viewBW = gui::waterfall.getViewBandwidth();
    double viewOffset = gui::waterfall.getViewOffset();

    double viewLower = viewOffset - (viewBW / 2.0);
    double viewUpper = viewOffset + (viewBW / 2.0);

    double newOffset = std::clamp<double>(offset, viewLower, viewUpper);

    sigpath::vfoManager.setCenterOffset(name, _this->initComplete ? newOffset : offset);
}

// [FEATURE] Automatic Min/Max. Four times a second the spectrum is measured as the person sees it (interference subtracted, only
// inside the useful window when that is on): the noise floor and the strongest peaks. The sliders (they drive the FFT and the
// waterfall at once) then glide, every frame, to "floor - 4 dB ... floor + span", where span follows the peaks: at least
// autoRangeSpan, at most twice that, so that the tracks of strong and of weak peaks both stay distinguishable. The top rises fast
// when a peak appears and falls slowly. When the person moves a slider by hand, the automatic mode waits for 3 seconds.
void MainWindow::updateAutoRange() {
    using clock = std::chrono::steady_clock;
    static clock::time_point lastTick = clock::now();
    static clock::time_point lastMeasure = clock::now() - std::chrono::seconds(1);
    static clock::time_point pauseUntil = clock::now();
    static bool haveTarget = false, haveSet = false;
    static float targetMin = 0.0f, targetMax = 0.0f, setMin = 0.0f, setMax = 0.0f;

    const auto now = clock::now();
    const float dt = std::min<float>(0.25f, std::chrono::duration<float>(now - lastTick).count());
    lastTick = now;
    if (!autoRange) { haveTarget = false; haveSet = false; return; }

    // A slider that is not where this function left it was moved by hand
    if (haveSet && (fabsf(fftMin - setMin) > 0.01f || fabsf(fftMax - setMax) > 0.01f)) {
        pauseUntil = now + std::chrono::seconds(3);
    }
    if (now < pauseUntil) {
        setMin = fftMin;
        setMax = fftMax;
        haveSet = true;
        return;
    }

    if (now - lastMeasure >= std::chrono::milliseconds(250)) {
        lastMeasure = now;
        float floorDb, peakDb;
        if (gui::waterfall.measureLevels(floorDb, peakDb)) {
            targetMin = std::clamp<float>(floorDb - 4.0f, -160.0f, -30.0f);
            const float span = std::clamp<float>(peakDb - floorDb + 3.0f, autoRangeSpan, 2.0f * autoRangeSpan);
            // with peak labels on, the top quarter of the graph is left to the labels
            targetMax = std::clamp<float>(floorDb + (span * (gui::waterfall.showPeakLabels ? 1.3f : 1.0f)), targetMin + 20.0f, 0.0f);
            haveTarget = true;
        }
    }
    if (!haveTarget) { return; }

    const float tauMin = 1.5f;
    const float tauMax = (targetMax > fftMax) ? 0.4f : 3.0f;
    fftMin += (targetMin - fftMin) * (1.0f - expf(-dt / tauMin));
    fftMax += (targetMax - fftMax) * (1.0f - expf(-dt / tauMax));
    setMin = fftMin;
    setMax = fftMax;
    haveSet = true;
}

// A tapped touch button keeps the "mouse" resting on it, which draws it in the hovered colour; the green of an "on" button is therefore
// also used for the hovered and the pressed state
static void pushOnColors(const ImVec4& c) {
    ImGui::PushStyleColor(ImGuiCol_Button, c);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(c.x + 0.05f, c.y + 0.08f, c.z + 0.06f, c.w));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(c.x + 0.10f, c.y + 0.15f, c.z + 0.10f, c.w));
}

const char* MainWindow::shiftSpeedLabel(int id) {
    static const char* labels[shiftSpeedCount] = { "0.5 kHz/s", "1 kHz/s", "2 kHz/s", "5 kHz/s", "10 kHz/s", "25 kHz/s", "50 kHz/s", "100 kHz/s", "250 kHz/s", "500 kHz/s", "1 MHz/s" };
    return labels[std::clamp<int>(id, 0, shiftSpeedCount - 1)];
}

// [FEATURE] The panel at the right: quick buttons in two columns at the top, the Zoom / Max / Min sliders side by side below them,
// each with + above and - under it. It folds away.
void MainWindow::drawSidePanel() {
    const float ui = style::uiScale;
    const ImVec4 on(0.15f, 0.5f, 0.2f, 1.0f);
    const float full = ImGui::GetContentRegionAvail().x;
    // folded away, the whole strip is the button that brings it back
    float hideW = full;
    if (sidePanelOpen && toolsAvailable) {
        // the 3/4 zoom shares the top row, which saves a row for the sliders
        hideW = (full - ImGui::GetStyle().ItemSpacing.x) / 2.0f;
        const bool fit = fitOn;
        if (fit) { pushOnColors(on); }
        if (ImGui::Button("3/4##sdrpp_q_fit", ImVec2(hideW, 22.0f * ui))) { fitRequest = true; }
        if (fit) { ImGui::PopStyleColor(3); }
        ImGui::SameLine();
    }
    if (ImGui::Button(sidePanelOpen ? ">>##sdrpp_side" : "<<##sdrpp_side", ImVec2(hideW, sidePanelOpen ? (22.0f * ui) : ImGui::GetContentRegionAvail().y))) {
        sidePanelOpen = !sidePanelOpen;
        core::configManager.acquire();
        core::configManager.conf["sidePanelOpen"] = sidePanelOpen;
        core::configManager.release(true);
    }
    if (!sidePanelOpen) { return; }

    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const ImVec2 bs((full - gap) / 2.0f, 22.0f * ui);
    auto toggleBtn = [&](const char* label, bool active) {
        if (active) { pushOnColors(on); }
        const bool hit = ImGui::Button(label, bs);
        if (active) { ImGui::PopStyleColor(3); }
        return hit;
    };

    // A row of two buttons that belong together, with a thin frame around them
    const float pad = 2.0f * ui;
    const ImVec2 gs((full - gap - (2.0f * pad)) / 2.0f, bs.y);
    auto groupBtn = [&](const char* label, bool active) {
        if (active) { pushOnColors(on); }
        const bool hit = ImGui::Button(label, gs);
        if (active) { ImGui::PopStyleColor(3); }
        return hit;
    };
    auto groupBegin = [&]() {
        ImGui::Dummy(ImVec2(0.0f, 0.0f)); // one spacing between two frames
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
        return ImGui::GetCursorScreenPos();
    };
    auto groupEnd = [&](const ImVec2& first) {
        const ImVec2 last = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRect(ImVec2(first.x - pad, first.y - pad), ImVec2(last.x + pad, last.y + pad), IM_COL32(170, 170, 170, 150), 5.0f * ui, 0, ui);
    };

    // ---- the snapshot of the screen: take it, and switch it on / off (needs the band_ranker module)
    if (toolsAvailable) {
        const ImVec2 first = groupBegin();
        char snap[32];
        if (snapSecondsLeft > 0) { snprintf(snap, sizeof(snap), "%d s##sdrpp_q_snap", snapSecondsLeft); }
        else { snprintf(snap, sizeof(snap), "Snap##sdrpp_q_snap"); }
        if (groupBtn(snap, snapSecondsLeft > 0)) { snapRequest = true; }
        ImGui::SameLine();
        if (groupBtn(screenOn ? "On##sdrpp_q_scr" : "Off##sdrpp_q_scr", screenOn)) { subtractRequest = true; }
        groupEnd(first);
    }

    // ---- Hold and max hold
    {
        const ImVec2 first = groupBegin();
        if (groupBtn("Hold##sdrpp_q_hold", displaymenu::getFFTHold())) { displaymenu::setFFTHold(!displaymenu::getFFTHold()); }
        ImGui::SameLine();
        if (groupBtn("Peak##sdrpp_q_max", gui::waterfall.getMaxHold())) { gui::waterfall.setMaxHold(!gui::waterfall.getMaxHold()); }
        groupEnd(first);
    }

    // ---- automatic colours: once, and all the time
    {
        const ImVec2 first = groupBegin();
        static double onceUntil = 0.0; // the one-time button stays green for 3 s after a tap
        if (groupBtn("1x##sdrpp_q_auto", ImGui::GetTime() < onceUntil)) {
            onceUntil = ImGui::GetTime() + 3.0;
            float floorDb, peakDb;
            if (gui::waterfall.measureLevels(floorDb, peakDb)) {
                fftMin = std::clamp<float>(floorDb - 4.0f, -160.0f, -30.0f);
                fftMax = std::clamp<float>(floorDb + (std::clamp<float>(peakDb - floorDb + 3.0f, autoRangeSpan, 2.0f * autoRangeSpan) * (gui::waterfall.showPeakLabels ? 1.3f : 1.0f)), fftMin + 20.0f, 0.0f);
                core::configManager.acquire();
                core::configManager.conf["min"] = fftMin;
                core::configManager.conf["max"] = fftMax;
                core::configManager.release(true);
            }
        }
        ImGui::SameLine();
        if (groupBtn("Auto##sdrpp_q_autoinf", autoRange)) {
            autoRange = !autoRange;
            autoRangeChanged = true;
        }
        groupEnd(first);
    }

    // ---- the automatic shift in one row: back, its speed (a list), forward
    if (shiftAvailable) {
        static const char* shortSpeed[shiftSpeedCount] = { ".5k", "1k", "2k", "5k", "10k", "25k", "50k", ".1M", ".25M", ".5M", "1M" };
        const ImVec2 ts((full - (2.0f * gap) - (2.0f * pad)) / 3.0f, bs.y);
        const ImVec2 first = groupBegin();
        // a tap: move to the next peak and stop there (a tap while moving stops); held for 3 s: keep moving
        static bool held[2] = { false, false };
        auto shiftBtn = [&](int idx, int dir, const char* shortLab, const char* longLab) {
            const bool mine = (shiftDir == dir);
            const bool running = mine && !shiftSeek;
            if (mine) { pushOnColors(on); }
            char lab[32];
            snprintf(lab, sizeof(lab), "%s###sdrpp_q_shift%d", running ? longLab : shortLab, idx);
            const bool tapped = ImGui::Button(lab, ts);
            if (mine) { ImGui::PopStyleColor(3); }
            if (ImGui::IsItemActivated()) { held[idx] = false; }
            if (ImGui::IsItemActive() && !held[idx] && ImGui::GetIO().MouseDownDuration[0] >= 3.0f) {
                held[idx] = true;
                shiftDir = dir;
                shiftSeek = false;
                shiftChanged = true;
            }
            if (tapped && !held[idx]) {
                shiftDir = (shiftDir == dir) ? 0 : dir;
                shiftSeek = true;
                shiftChanged = true;
            }
        };
        shiftBtn(0, -1, "<<", "<<<");
        ImGui::SameLine();
        char lab[32];
        snprintf(lab, sizeof(lab), "%s##sdrpp_q_spd", shortSpeed[std::clamp<int>(shiftSpeedId, 0, shiftSpeedCount - 1)]);
        if (ImGui::Button(lab, ts)) { ImGui::OpenPopup("##sdrpp_side_speed"); }
        if (ImGui::BeginPopup("##sdrpp_side_speed")) {
            for (int i = 0; i < shiftSpeedCount; i++) {
                if (ImGui::Selectable(shiftSpeedLabel(i), shiftSpeedId == i)) { shiftSpeedId = i; shiftChanged = true; }
            }
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        shiftBtn(1, 1, ">>", ">>>");
        groupEnd(first);
    }

    // ---- waterfall speed
    const int rate = displaymenu::getFFTRate();
    const float third = (full - (2.0f * gap)) / 3.0f;
    const float wfW = (full - (2.0f * gap) - (2.0f * pad)) / 3.0f;
    const ImVec2 wfFirst = groupBegin();
    if (ImGui::Button("-##sdrpp_q_wfdn", ImVec2(wfW, bs.y))) { displaymenu::setFFTRate(rate - ((rate <= 5) ? 1 : 5)); }
    ImGui::SameLine();
    // the middle button shows the speed; a tap pauses the waterfall, another one lets it run again
    char rt[32];
    if (gui::waterfall.wfPaused) { snprintf(rt, sizeof(rt), "||##sdrpp_q_wfp"); }
    else { snprintf(rt, sizeof(rt), "%d##sdrpp_q_wfp", rate); }
    const bool paused = gui::waterfall.wfPaused;
    if (paused) { pushOnColors(on); }
    if (ImGui::Button(rt, ImVec2(wfW, bs.y))) { gui::waterfall.wfPaused = !gui::waterfall.wfPaused; }
    if (paused) { ImGui::PopStyleColor(3); }
    ImGui::SameLine();
    if (ImGui::Button("+##sdrpp_q_wfup", ImVec2(wfW, bs.y))) { displaymenu::setFFTRate(rate + ((rate < 5) ? 1 : 5)); }
    groupEnd(wfFirst);
    ImGui::Dummy(ImVec2(0.0f, 0.0f));

    // ---- the three sliders
    const float colW = third;
    const ImVec2 pm(colW, 20.0f * ui);
    const float left = ImGui::GetCursorPosX();
    const float top = ImGui::GetCursorPosY();
    const float sliderW = 20.0f * ui;
    // column n: title, +, (the slider is drawn by the caller), -
    auto column = [&](int n, const char* title, float* value, float vMin, float vMax, const char* id, int& step) {
        step = 0;
        const float x = left + ((float)n * (colW + gap));
        ImGui::SetCursorPos(ImVec2(x + std::max<float>(0.0f, (colW - ImGui::CalcTextSize(title).x) / 2.0f), top));
        ImGui::TextUnformatted(title);
        ImGui::PushID(title);
        ImGui::SetCursorPosX(x);
        if (ImGui::Button("+", pm)) { step = 1; }
        // measured here: everything that is left after keeping room for the "-" button below
        const float sliderH = std::max<float>(20.0f * ui, ImGui::GetContentRegionAvail().y - pm.y - (2.0f * ImGui::GetStyle().ItemSpacing.y) - (2.0f * ui));
        ImGui::SetCursorPosX(x + ((colW - sliderW) / 2.0f));
        const bool changed = ImGui::VSliderFloat(id, ImVec2(sliderW, sliderH), value, vMin, vMax, "");
        ImGui::SetCursorPosX(x);
        if (ImGui::Button("-", pm)) { step = -1; }
        ImGui::PopID();
        return changed;
    };

    int step;
    bool zoomChanged = column(0, "Zm", &bw, 1.0f, 0.0f, "##_7_", step);
    if (step > 0) { bw = bw * 0.85f; zoomChanged = true; }
    if (step < 0) { bw = std::min<float>(1.0f, std::max<float>(bw, 0.03f) / 0.85f); zoomChanged = true; }
    if (zoomChanged) {
        auto vfo = gui::waterfall.selectedVFO.empty() ? NULL : gui::waterfall.vfos[gui::waterfall.selectedVFO];
        double factor = (double)bw * (double)bw;

        // Map 0.0 -> 1.0 to 1000.0 -> bandwidth
        double wfBw = gui::waterfall.getBandwidth();
        double delta = wfBw - 1000.0;
        double finalBw = std::min<double>(1000.0 + (factor * delta), wfBw);

        gui::waterfall.setViewBandwidth(finalBw);
        if (vfo != NULL) {
            gui::waterfall.setViewOffset(vfo->centerOffset); // center vfo on screen
        }
    }

    bool maxChanged = column(1, "Max", &fftMax, 0.0f, -160.0f, "##_8_", step);
    if (step != 0) { fftMax = std::min<float>(0.0f, fftMax + (float)step); maxChanged = true; }
    if (maxChanged) {
        fftMax = std::max<float>(fftMax, fftMin + 10);
        core::configManager.acquire();
        core::configManager.conf["max"] = fftMax;
        core::configManager.release(true);
    }

    bool minChanged = column(2, "Min", &fftMin, 0.0f, -160.0f, "##_9_", step);
    if (step != 0) { fftMin = std::max<float>(-160.0f, fftMin + (float)step); minChanged = true; }
    if (minChanged) {
        fftMin = std::min<float>(fftMax - 10, fftMin);
        core::configManager.acquire();
        core::configManager.conf["min"] = fftMin;
        core::configManager.release(true);
    }
}

// [FEATURE] What is on the screen is remembered, also when Android throws the app out of memory while another one is in front:
// zoom and position of the view, the markers, the Tools panel and "Peak". Written only when something changed.
static void rememberScreenState() {
    static bool restored = false;
    static std::string lastSaved;
    static double lastCheck = 0.0;
    const double wfBw = gui::waterfall.getBandwidth();
    if (!restored) {
        if (wfBw <= 2000.0) { return; }
        restored = true;
        core::configManager.acquire();
        if (core::configManager.conf.contains("screenState")) {
            auto st = core::configManager.conf["screenState"];
            gui::waterfall.toolsOpen = st.value("toolsOpen", false);
            gui::waterfall.markerOn[0] = st.value("m1On", false);
            gui::waterfall.markerOn[1] = st.value("m2On", false);
            gui::waterfall.markerFreq[0] = st.value("m1", 0.0);
            gui::waterfall.markerFreq[1] = st.value("m2", 0.0);
            if (st.value("peak", false)) { gui::waterfall.setMaxHold(true); }
            const double vbw = st.value("viewBw", 0.0);
            if (vbw >= 1000.0 && vbw <= wfBw) {
                gui::waterfall.setViewBandwidth(vbw);
                gui::waterfall.setViewOffset(st.value("viewOffset", 0.0));
                gui::mainWindow.setViewBandwidthSlider((float)sqrt(std::clamp<double>((vbw - 1000.0) / (wfBw - 1000.0), 0.0, 1.0)));
            }
        }
        core::configManager.release();
        return;
    }
    const double now = ImGui::GetTime();
    if (now - lastCheck < 1.0) { return; }
    lastCheck = now;
    char b[400];
    snprintf(b, sizeof(b), "%d %d %d %.1f %.1f %d %.1f %.1f", gui::waterfall.toolsOpen, gui::waterfall.markerOn[0], gui::waterfall.markerOn[1], gui::waterfall.markerFreq[0],
             gui::waterfall.markerFreq[1], gui::waterfall.getMaxHold(), gui::waterfall.getViewBandwidth(), gui::waterfall.getViewOffset());
    if (lastSaved == b) { return; }
    lastSaved = b;
    core::configManager.acquire();
    auto& st = core::configManager.conf["screenState"];
    st["toolsOpen"] = gui::waterfall.toolsOpen;
    st["m1On"] = gui::waterfall.markerOn[0];
    st["m2On"] = gui::waterfall.markerOn[1];
    st["m1"] = gui::waterfall.markerFreq[0];
    st["m2"] = gui::waterfall.markerFreq[1];
    st["peak"] = gui::waterfall.getMaxHold();
    st["viewBw"] = gui::waterfall.getViewBandwidth();
    st["viewOffset"] = gui::waterfall.getViewOffset();
    core::configManager.release(true);
}

// [FEATURE] A wide grab zone for the scroll bar: the bar stays as thin as it was, but a finger that comes down on the strip beside it
// (the right edge of a panel that has a bar) drags it. Nothing under that strip reacts, so a slider cannot be changed by accident.
static void touchScroll() {
    static ImGuiID targetId = 0;
    static float startY = 0.0f, startScroll = 0.0f;
    ImGuiContext& g = *ImGui::GetCurrentContext();
    const ImVec2 mp = ImGui::GetMousePos();

    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        targetId = 0;
        return;
    }
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        targetId = 0;
        ImGuiWindow* w = g.HoveredWindow;
        while (w != NULL && !w->ScrollbarY && (w->Flags & ImGuiWindowFlags_ChildWindow)) { w = w->ParentWindow; }
        if (w == NULL || !w->ScrollbarY || mp.x < w->Pos.x + w->Size.x - (34.0f * style::uiScale)) { return; }
        targetId = w->ID;
        startY = mp.y;
        startScroll = w->Scroll.y;
        g.IO.MouseClicked[ImGuiMouseButton_Left] = false; // the widgets do not see this touch
        g.IO.MouseDoubleClicked[ImGuiMouseButton_Left] = false;
    }
    if (targetId == 0) { return; }
    ImGuiWindow* target = ImGui::FindWindowByID(targetId);
    if (target == NULL || target->Size.y <= 0.0f) { return; }
    // like dragging the bar itself: the finger down = further down the list
    ImGui::SetScrollY(target, startScroll + ((mp.y - startY) * ((target->ScrollMax.y + target->Size.y) / target->Size.y)));
}

void MainWindow::draw() {
    touchScroll();
    rememberScreenState();
    updateAutoRange();
    onFrameStart.emit(true);

    // [FEATURE] Frame limiter: the UI is redrawn at the screen rate (60 FPS) all the time, which is a big part of the CPU
    // load on a phone. Limiting it to 30 FPS or less roughly halves that part.
    if (maxFps > 0) {
        static std::chrono::steady_clock::time_point lastFrame = std::chrono::steady_clock::now();
        const auto target = std::chrono::microseconds(1000000 / maxFps);
        const auto elapsed = std::chrono::steady_clock::now() - lastFrame;
        if (elapsed < target) { std::this_thread::sleep_for(target - elapsed); }
        lastFrame = std::chrono::steady_clock::now();
    }

    // [FEATURE] The screenshot editor has the screen to itself (the receiver goes on behind it)
    if (screenshot::active()) {
        screenshot::draw();
        return;
    }

    ImGui::Begin("Main", NULL, WINDOW_FLAGS);
    ImGui::SetScrollY(0.0f); // [FEATURE] the main window itself never scrolls (the top bar would move off the screen)
    ImVec4 textCol = ImGui::GetStyleColorVec4(ImGuiCol_Text);

    ImGui::WaterfallVFO* vfo = NULL;
    if (gui::waterfall.selectedVFO != "") {
        vfo = gui::waterfall.vfos[gui::waterfall.selectedVFO];
    }

    // Handle VFO movement
    if (vfo != NULL) {
        if (vfo->centerOffsetChanged) {
            if (tuningMode == tuner::TUNER_MODE_CENTER) {
                tuner::tune(tuner::TUNER_MODE_CENTER, gui::waterfall.selectedVFO, gui::waterfall.getCenterFrequency() + vfo->generalOffset);
            }
            gui::freqSelect.setFrequency(gui::waterfall.getCenterFrequency() + vfo->generalOffset);
            gui::freqSelect.frequencyChanged = false;
            core::configManager.acquire();
            core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
            core::configManager.release(true);
        }
    }

    sigpath::vfoManager.updateFromWaterfall(&gui::waterfall);

    // Handle selection of another VFO
    if (gui::waterfall.selectedVFOChanged) {
        gui::freqSelect.setFrequency((vfo != NULL) ? (vfo->generalOffset + gui::waterfall.getCenterFrequency()) : gui::waterfall.getCenterFrequency());
        gui::waterfall.selectedVFOChanged = false;
        gui::freqSelect.frequencyChanged = false;
    }

    // Handle change in selected frequency
    if (gui::freqSelect.frequencyChanged) {
        gui::freqSelect.frequencyChanged = false;
        tuner::tune(tuningMode, gui::waterfall.selectedVFO, gui::freqSelect.frequency);
        if (vfo != NULL) {
            vfo->centerOffsetChanged = false;
            vfo->lowerOffsetChanged = false;
            vfo->upperOffsetChanged = false;
        }
        core::configManager.acquire();
        core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
        if (vfo != NULL) {
            core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
        }
        core::configManager.release(true);
    }

    // Handle dragging the frequency scale
    if (gui::waterfall.centerFreqMoved) {
        gui::waterfall.centerFreqMoved = false;
        sigpath::sourceManager.tune(gui::waterfall.getCenterFrequency());
        if (vfo != NULL) {
            gui::freqSelect.setFrequency(gui::waterfall.getCenterFrequency() + vfo->generalOffset);
        }
        else {
            gui::freqSelect.setFrequency(gui::waterfall.getCenterFrequency());
        }
        core::configManager.acquire();
        core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
        core::configManager.release(true);
    }

    int _fftHeight = gui::waterfall.getFFTHeight();
    if (fftHeight != _fftHeight) {
        fftHeight = _fftHeight;
        core::configManager.acquire();
        core::configManager.conf["fftHeight"] = fftHeight;
        core::configManager.release(true);
    }

    // To Bar
    // ImGui::BeginChild("TopBarChild", ImVec2(0, 49.0f * style::uiScale), false, ImGuiWindowFlags_HorizontalScrollbar);
    ImVec2 btnSize(30 * style::uiScale, 30 * style::uiScale);
    ImGui::PushID(ImGui::GetID("sdrpp_menu_btn"));
    if (ImGui::ImageButton(icons::MENU, btnSize, ImVec2(0, 0), ImVec2(1, 1), 5, ImVec4(0, 0, 0, 0), textCol) || ImGui::IsKeyPressed(ImGuiKey_Menu, false)) {
        showMenu = !showMenu;
        core::configManager.acquire();
        core::configManager.conf["showMenu"] = showMenu;
        core::configManager.release(true);
    }
    ImGui::PopID();

    ImGui::SameLine();

    bool tmpPlaySate = playing;
    if (playButtonLocked && !tmpPlaySate) { style::beginDisabled(); }
    if (playing) {
        ImGui::PushID(ImGui::GetID("sdrpp_stop_btn"));
        if (ImGui::ImageButton(icons::STOP, btnSize, ImVec2(0, 0), ImVec2(1, 1), 5, ImVec4(0, 0, 0, 0), textCol) || ImGui::IsKeyPressed(ImGuiKey_End, false)) {
            setPlayState(false);
        }
        ImGui::PopID();
    }
    else { // TODO: Might need to check if there even is a device
        ImGui::PushID(ImGui::GetID("sdrpp_play_btn"));
        if (ImGui::ImageButton(icons::PLAY, btnSize, ImVec2(0, 0), ImVec2(1, 1), 5, ImVec4(0, 0, 0, 0), textCol) || ImGui::IsKeyPressed(ImGuiKey_End, false)) {
            setPlayState(true);
        }
        ImGui::PopID();
    }
    if (playButtonLocked && !tmpPlaySate) { style::endDisabled(); }

    // Handle auto-start
    if (autostart) {
        autostart = false;
        setPlayState(true);
    }

    ImGui::SameLine();
    float origY = ImGui::GetCursorPosY();

    sigpath::sinkManager.showVolumeSlider(gui::waterfall.selectedVFO, "##_sdrpp_main_volume_", 248 * style::uiScale, btnSize.x, 5, true);

    ImGui::SameLine();

    ImGui::SetCursorPosY(origY);
    gui::freqSelect.draw();

    ImGui::SameLine();

    ImGui::SetCursorPosY(origY);
    if (tuningMode == tuner::TUNER_MODE_CENTER) {
        ImGui::PushID(ImGui::GetID("sdrpp_ena_st_btn"));
        if (ImGui::ImageButton(icons::CENTER_TUNING, btnSize, ImVec2(0, 0), ImVec2(1, 1), 5, ImVec4(0, 0, 0, 0), textCol)) {
            tuningMode = tuner::TUNER_MODE_NORMAL;
            gui::waterfall.VFOMoveSingleClick = false;
            core::configManager.acquire();
            core::configManager.conf["centerTuning"] = false;
            core::configManager.release(true);
        }
        ImGui::PopID();
    }
    else { // TODO: Might need to check if there even is a device
        ImGui::PushID(ImGui::GetID("sdrpp_dis_st_btn"));
        if (ImGui::ImageButton(icons::NORMAL_TUNING, btnSize, ImVec2(0, 0), ImVec2(1, 1), 5, ImVec4(0, 0, 0, 0), textCol)) {
            tuningMode = tuner::TUNER_MODE_CENTER;
            gui::waterfall.VFOMoveSingleClick = true;
            tuner::tune(tuner::TUNER_MODE_CENTER, gui::waterfall.selectedVFO, gui::freqSelect.frequency);
            core::configManager.acquire();
            core::configManager.conf["centerTuning"] = true;
            core::configManager.release(true);
        }
        ImGui::PopID();
    }

    ImGui::SameLine();

    int snrOffset = 10.0f * style::uiScale; // [FEATURE] no logo in the corner any more
    int snrWidth = std::clamp<int>(ImGui::GetWindowSize().x - ImGui::GetCursorPosX() - snrOffset, 100.0f * style::uiScale, 300.0f * style::uiScale);
    int snrPos = std::max<int>(ImGui::GetWindowSize().x - (snrWidth + snrOffset), ImGui::GetCursorPosX());

    ImGui::SetCursorPosX(snrPos);
    ImGui::SetCursorPosY(origY + (5.0f * style::uiScale));
    ImGui::SetNextItemWidth(snrWidth);
    ImGui::SNRMeter((vfo != NULL) ? gui::waterfall.selectedVFOSNR : 0);

    // Note: this is what makes the vertical size correct, needs to be fixed
    ImGui::SameLine();

    // ImGui::EndChild();

    // [FEATURE] The logo button is gone, but its size is what gave the top bar its height: an empty item of the same height takes
    // its place, otherwise the menu, the graph and the side panel move up over the top bar
    ImGui::SetCursorPosX(ImGui::GetWindowSize().x - (2.0f * style::uiScale));
    ImGui::SetCursorPosY(10.0f * style::uiScale);
    ImGui::Dummy(ImVec2(1.0f, 32.0f * style::uiScale));
    // The rows below start right under the buttons (the buttons end at about 41 units)
    ImGui::SetCursorPosY(45.0f * style::uiScale);

    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        showCredits = false;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        showCredits = false;
    }

    // Reset waterfall lock
    lockWaterfallControls = showCredits;

    // Handle menu resize
    ImVec2 winSize = ImGui::GetWindowSize();
    ImVec2 mousePos = ImGui::GetMousePos();
    if (!lockWaterfallControls && showMenu) {
        float curY = ImGui::GetCursorPosY();
        bool click = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        bool down = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (grabbingMenu) {
            newWidth = mousePos.x;
            newWidth = std::clamp<float>(newWidth, 250, winSize.x - 250);
            ImGui::GetForegroundDrawList()->AddLine(ImVec2(newWidth, curY), ImVec2(newWidth, winSize.y - 10), ImGui::GetColorU32(ImGuiCol_SeparatorActive));
        }
        if (mousePos.x >= newWidth - (2.0f * style::uiScale) && mousePos.x <= newWidth + (2.0f * style::uiScale) && mousePos.y > curY) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            if (click) {
                grabbingMenu = true;
            }
        }
        else {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
        }
        if (!down && grabbingMenu) {
            grabbingMenu = false;
            menuWidth = newWidth;
            core::configManager.acquire();
            core::configManager.conf["menuWidth"] = menuWidth;
            core::configManager.release(true);
        }
    }

    // Process menu keybinds
    displaymenu::checkKeybinds();

    // Left Column
    if (showMenu) {
        ImGui::Columns(3, "WindowColumns", false);
        ImGui::SetColumnWidth(0, menuWidth);
        ImGui::SetColumnWidth(1, std::max<int>(winSize.x - menuWidth - ((sidePanelOpen ? 116.0f : 42.0f) * style::uiScale), 100.0f * style::uiScale));
        ImGui::SetColumnWidth(2, (sidePanelOpen ? 116.0f : 42.0f) * style::uiScale);
        ImGui::BeginChild("Left Column");

        if (gui::menu.draw(firstMenuRender)) {
            core::configManager.acquire();
            json arr = json::array();
            for (int i = 0; i < gui::menu.order.size(); i++) {
                arr[i]["name"] = gui::menu.order[i].name;
                arr[i]["open"] = gui::menu.order[i].open;
            }
            core::configManager.conf["menuElements"] = arr;

            // Update enabled and disabled modules
            for (auto [_name, inst] : core::moduleManager.instances) {
                if (!core::configManager.conf["moduleInstances"].contains(_name)) { continue; }
                core::configManager.conf["moduleInstances"][_name]["enabled"] = inst.instance->isEnabled();
            }

            core::configManager.release(true);
        }
        if (startedWithMenuClosed) {
            startedWithMenuClosed = false;
        }
        else {
            firstMenuRender = false;
        }

        // [FEATURE] "About" (was the logo at the top right): authors, libraries, version
        if (ImGui::Button("About SDR++##sdrpp_about", ImVec2(ImGui::GetContentRegionAvail().x, 0))) { showCredits = true; }

        if (ImGui::CollapsingHeader("Debug")) {
            ImGui::Text("Frame time: %.3f ms/frame", ImGui::GetIO().DeltaTime * 1000.0f);
            ImGui::Text("Framerate: %.1f FPS", ImGui::GetIO().Framerate);
            ImGui::Text("Center Frequency: %.0f Hz", gui::waterfall.getCenterFrequency());
            ImGui::Text("Source name: %s", sourceName.c_str());
            ImGui::Checkbox("Show demo window", &demoWindow);
            ImGui::Text("ImGui version: %s", ImGui::GetVersion());

            // ImGui::Checkbox("Bypass buffering", &sigpath::iqFrontEnd.inputBuffer.bypass);

            // ImGui::Text("Buffering: %d", (sigpath::iqFrontEnd.inputBuffer.writeCur - sigpath::iqFrontEnd.inputBuffer.readCur + 32) % 32);

            if (ImGui::Button("Test Bug")) {
                flog::error("Will this make the software crash?");
            }

            if (ImGui::Button("Testing something")) {
                gui::menu.order[0].open = true;
                firstMenuRender = true;
            }

            ImGui::Checkbox("WF Single Click", &gui::waterfall.VFOMoveSingleClick);
            ImGui::Checkbox("Lock Menu Order", &gui::menu.locked);

            ImGui::Spacing();
        }

        ImGui::EndChild();
    }
    else {
        // When hiding the menu bar
        ImGui::Columns(3, "WindowColumns", false);
        ImGui::SetColumnWidth(0, 8 * style::uiScale);
        ImGui::SetColumnWidth(1, winSize.x - ((8.0f + (sidePanelOpen ? 116.0f : 42.0f)) * style::uiScale));
        ImGui::SetColumnWidth(2, (sidePanelOpen ? 116.0f : 42.0f) * style::uiScale);
    }

    // Right Column
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::NextColumn();
    ImGui::PopStyleVar();

    ImGui::BeginChild("Waterfall");

    gui::waterfall.draw();

    ImGui::EndChild();

    if (!lockWaterfallControls) {
        // Handle arrow keys
        if (vfo != NULL && (gui::waterfall.mouseInFFT || gui::waterfall.mouseInWaterfall)) {
            bool freqChanged = false;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) && !gui::freqSelect.digitHovered) {
                double nfreq = gui::waterfall.getCenterFrequency() + vfo->generalOffset - vfo->snapInterval;
                nfreq = roundl(nfreq / vfo->snapInterval) * vfo->snapInterval;
                tuner::tune(tuningMode, gui::waterfall.selectedVFO, nfreq);
                freqChanged = true;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) && !gui::freqSelect.digitHovered) {
                double nfreq = gui::waterfall.getCenterFrequency() + vfo->generalOffset + vfo->snapInterval;
                nfreq = roundl(nfreq / vfo->snapInterval) * vfo->snapInterval;
                tuner::tune(tuningMode, gui::waterfall.selectedVFO, nfreq);
                freqChanged = true;
            }
            if (freqChanged) {
                core::configManager.acquire();
                core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
                if (vfo != NULL) {
                    core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
                }
                core::configManager.release(true);
            }
        }

        // Handle scrollwheel
        int wheel = ImGui::GetIO().MouseWheel;
        if (wheel != 0 && (gui::waterfall.mouseInFFT || gui::waterfall.mouseInWaterfall)) {
            double nfreq;
            if (vfo != NULL) {
                // Select factor depending on modifier keys
                double interval;
                if (ImGui::IsKeyDown(ImGuiKey_LeftShift)) {
                    interval = vfo->snapInterval * 10.0;
                }
                else if (ImGui::IsKeyDown(ImGuiKey_LeftAlt)) {
                    interval = vfo->snapInterval * 0.1;
                }
                else {
                    interval = vfo->snapInterval;
                }

                nfreq = gui::waterfall.getCenterFrequency() + vfo->generalOffset + (interval * wheel);
                nfreq = roundl(nfreq / interval) * interval;
            }
            else {
                nfreq = gui::waterfall.getCenterFrequency() - (gui::waterfall.getViewBandwidth() * wheel / 20.0);
            }
            tuner::tune(tuningMode, gui::waterfall.selectedVFO, nfreq);
            gui::freqSelect.setFrequency(nfreq);
            core::configManager.acquire();
            core::configManager.conf["frequency"] = gui::waterfall.getCenterFrequency();
            if (vfo != NULL) {
                core::configManager.conf["vfoOffsets"][gui::waterfall.selectedVFO] = vfo->generalOffset;
            }
            core::configManager.release(true);
        }
    }

    ImGui::NextColumn();
    ImGui::BeginChild("WaterfallControls", ImVec2(0, 0), false, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    drawSidePanel();
    ImGui::EndChild();

    gui::waterfall.setFFTMin(fftMin);
    gui::waterfall.setFFTMax(fftMax);
    gui::waterfall.setWaterfallMin(fftMin);
    gui::waterfall.setWaterfallMax(fftMax);

    ImGui::End();

    if (showCredits) {
        credits::show();
    }

    if (demoWindow) {
        ImGui::ShowDemoWindow();
    }
}

void MainWindow::setPlayState(bool _playing) {
    if (_playing == playing) { return; }
    if (_playing) {
        sigpath::iqFrontEnd.flushInputBuffer();
        sigpath::sourceManager.start();
        sigpath::sourceManager.tune(gui::waterfall.getCenterFrequency());
        playing = true;
        onPlayStateChange.emit(true);
    }
    else {
        playing = false;
        onPlayStateChange.emit(false);
        sigpath::sourceManager.stop();
        sigpath::iqFrontEnd.flushInputBuffer();
    }
}

void MainWindow::setViewBandwidthSlider(float bandwidth) {
    bw = bandwidth;
}

bool MainWindow::sdrIsRunning() {
    return playing;
}

bool MainWindow::isPlaying() {
    return playing;
}

void MainWindow::setFirstMenuRender() {
    firstMenuRender = true;
}