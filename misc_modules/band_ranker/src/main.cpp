#include <imgui.h>
#include <module.h>
#include <core.h>
#include <config.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>
#include <version.h>
#include <algorithm>
#ifdef __ANDROID__
#include <android_backend.h>
#endif
#include <array>
#include <atomic>
#include <cfloat>
#include <cstdarg>
#include <deque>
#include <numeric>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

SDRPP_MOD_INFO{
    /* Name:            */ "band_ranker",
    /* Description:     */ "Sweeps a frequency range, lists the strongest signals and finds the ones that are stable over time",
    /* Author:          */ "community",
    /* Version:         */ 0, 2, 0,
    /* Max instances    */ 1
};

ConfigManager config;      // settings + presets
ConfigManager histConfig;  // sweep history

// [FEATURE] "Top Signals": sweeps start..stop by retuning the SDR, stitches the full-resolution FFT of every step into one
// spectrum and ranks the strongest peaks. Every sweep is stored in a history, so the "Stable" tab can show the signals that
// come back again and again with a similar level (instead of one random snapshot).

struct Peak {
    double freq;
    float level;
    float snr;
};

struct Run {
    int64_t t;
    double f0, f1;
    int ds;
    std::vector<Peak> peaks;
    float gain = -1.0f; // tuner gain used for the sweep (-1 = unknown / AGC)
};

struct StableSig {
    double freq;
    int present;
    int covered;
    float medLevel;
    float sdLevel;
    float medSnr;
};

// [STATS-BEGIN]
inline float medianOf(std::vector<float> v) {
    if (v.empty()) { return 0.0f; }
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return (n % 2) ? v[n / 2] : (0.5f * (v[n / 2 - 1] + v[n / 2]));
}

// Signals that keep coming back: peaks of all runs inside the time window are clustered by frequency (single linkage with
// gap <= tolHz/2); a cluster is "stable" when it was seen in at least minPresence of the runs that covered its frequency.
inline std::vector<StableSig> computeStable(const std::vector<Run>& runs, int64_t now, int days, double tolHz, double minPresence,
                                            bool rankBySnr, int topN, double rangeLo, double rangeHi) {
    struct Pt {
        double f;
        float level, snr;
        int run;
    };
    std::vector<int> win;
    const int64_t tmin = now - ((int64_t)days * 86400);
    for (size_t i = 0; i < runs.size(); i++) {
        if (runs[i].t >= tmin) { win.push_back((int)i); }
    }
    std::vector<StableSig> out;
    if (win.size() < 2) { return out; }

    std::vector<Pt> pts;
    for (int wi = 0; wi < (int)win.size(); wi++) {
        for (const Peak& p : runs[(size_t)win[(size_t)wi]].peaks) {
            if (p.freq >= rangeLo && p.freq <= rangeHi) { pts.push_back({ p.freq, p.level, p.snr, wi }); }
        }
    }
    std::sort(pts.begin(), pts.end(), [](const Pt& a, const Pt& b) { return a.f < b.f; });

    const double gap = std::max<double>(tolHz, 1.0) * 0.5;
    size_t i = 0;
    while (i < pts.size()) {
        size_t j = i + 1;
        while (j < pts.size() && (pts[j].f - pts[j - 1].f) <= gap) { j++; }

        // Best sample per run inside the cluster
        std::vector<int> bestIdx(win.size(), -1);
        std::vector<float> freqs;
        for (size_t k = i; k < j; k++) {
            freqs.push_back((float)(pts[k].f - pts[i].f));
            int& b = bestIdx[(size_t)pts[k].run];
            if (b < 0 || pts[k].level > pts[(size_t)b].level) { b = (int)k; }
        }
        std::vector<float> lv, sn;
        for (int b : bestIdx) {
            if (b >= 0) { lv.push_back(pts[(size_t)b].level); sn.push_back(pts[(size_t)b].snr); }
        }
        const double cf = pts[i].f + (double)medianOf(freqs);
        int covered = 0;
        for (int w : win) {
            if (cf >= runs[(size_t)w].f0 && cf <= runs[(size_t)w].f1) { covered++; }
        }
        const int present = (int)lv.size();
        if (covered >= 2 && (double)present / (double)covered >= minPresence) {
            StableSig s;
            s.freq = cf;
            s.present = present;
            s.covered = covered;
            s.medLevel = medianOf(lv);
            s.medSnr = medianOf(sn);
            double mean = 0.0;
            for (float x : lv) { mean += x; }
            mean /= (double)lv.size();
            double var = 0.0;
            for (float x : lv) { var += (x - mean) * (x - mean); }
            s.sdLevel = (lv.size() > 1) ? (float)sqrt(var / (double)(lv.size() - 1)) : 0.0f;
            out.push_back(s);
        }
        i = j;
    }

    std::sort(out.begin(), out.end(), [rankBySnr](const StableSig& a, const StableSig& b) {
        return rankBySnr ? (a.medSnr > b.medSnr) : (a.medLevel > b.medLevel);
    });
    if ((int)out.size() > topN) { out.resize((size_t)topN); }
    return out;
}
// [STATS-END]

struct CmpRow {
    double freq;
    float level;
    float delta;  // level now minus level in the baseline sweep
    int status;   // 0 = matched, 1 = new (not in baseline), 2 = gone (only in baseline), 3 = no baseline coverage
};

// [CMP-BEGIN]
// Compares sweep `a` with the older sweep `b`. Peaks are matched by frequency (+-tolHz/2). Rows: the topN peaks of `a`
// (matched / new / no coverage) followed by peaks of `b` that disappeared. avgDelta is over the matched pairs.
inline void compareRuns(const Run& a, const Run& b, double tolHz, int topN, std::vector<CmpRow>& out, float& avgDelta, int& common) {
    out.clear();
    avgDelta = 0.0f;
    common = 0;
    const double tol = std::max<double>(tolHz, 1.0) * 0.5;
    auto find = [tol](const std::vector<Peak>& v, double f) -> const Peak* {
        const Peak* best = NULL;
        double bd = tol;
        for (const Peak& p : v) {
            const double d = fabs(p.freq - f);
            if (d <= bd) { bd = d; best = &p; }
        }
        return best;
    };
    double sum = 0.0;
    const size_t na = std::min<size_t>(a.peaks.size(), (size_t)topN);
    for (size_t i = 0; i < na; i++) {
        const Peak& p = a.peaks[i];
        CmpRow r;
        r.freq = p.freq;
        r.level = p.level;
        r.delta = 0.0f;
        const Peak* m = find(b.peaks, p.freq);
        if (m != NULL) { r.status = 0; r.delta = p.level - m->level; sum += r.delta; common++; }
        else if (p.freq >= b.f0 && p.freq <= b.f1) { r.status = 1; }
        else { r.status = 3; }
        out.push_back(r);
    }
    const size_t nb = std::min<size_t>(b.peaks.size(), (size_t)topN);
    for (size_t i = 0; i < nb; i++) {
        const Peak& p = b.peaks[i];
        if (p.freq < a.f0 || p.freq > a.f1) { continue; }
        if (find(a.peaks, p.freq) == NULL) {
            CmpRow r;
            r.freq = p.freq;
            r.level = p.level;
            r.delta = 0.0f;
            r.status = 2;
            out.push_back(r);
        }
    }
    if (common > 0) { avgDelta = (float)(sum / common); }
}
// [CMP-END]

struct Settings {
    double startFreq = 200000.0;
    double stopFreq = 20000000.0;
    int resId = 2;
    int topN = 10;
    double minSepHz = 5000.0;
    float minSnrDb = 6.0f;
    int settleMs = 400;
    float winLo = 0.57f;        // useful part of the receiver band, as positions on its axis (0 = left edge = lowest frequency, 1 = right edge)
    float winHi = 0.93f;
    bool winSweep = false;      // the sweep trusts this window too (otherwise it trusts the usual 10..90 of every capture)
    bool winMask = false;       // cover everything outside of the window on the graph
    bool winFit = false;        // zoom the screen to the window: only the window is shown, filling the whole graph
    bool autoRangeOn = false;   // automatic Min/Max of the FFT and waterfall
    float autoRangeSpan = 35.0f;
    int driftSpeedId = 4;     // auto tune: index in driftRates
    bool driftBounce = false; // auto tune: turn around at the ends of the sweep range
    int driftMode = 0;        // auto tune: 0 = the whole scale moves (receiver center), 1 = only the tuned frequency moves
    bool rfiGraph = false;    // subtract the snapshot from the spectrum on the graph (button)
    bool rfiIgnore = true;    // ignore the lines recorded in the interference snapshot
    float rfiMarginDb = 6.0f; // a line is dropped when it is not stronger than the snapshot level + this margin
    float rfiScreenMarginDb = 5.0f; // the same for the screen snapshot (already the highest of 5 s)
    bool rfiScreenOn = true;    // the screen snapshot is subtracted (its own switch, apart from the sweep's)
    bool rfiWipe = true;        // remove everything that was recorded (flat line), instead of subtracting power
    float rfiWipeMarginDb = 10.0f; // what is this much above the record stays visible
    float rfiRecordSnr = 6.0f; // the weakest line (dB over the local noise) that a snapshot recording keeps
    float rfiStrength = 1.0f; // how much of the broad interference (humps, raised noise) of the snapshot is subtracted on the graph, 0..1
    int passes = 1; // sweeps in alternating directions (up, down, up...); the results of the passes are combined
    bool verify = true; // re-measure every candidate at two tuning offsets (drops spurs / mis-placed peaks, refines the frequency)
    int dwellMs = 500;
    bool skipDC = true;
    int dsBranch = 2; // 1 = I branch, 2 = Q branch (RTL-SDR Blog V3 and most HF-capable dongles)
    bool warnLowBand = true;
    bool autoSwitchDS = false;
    float gainDb = 30.0f;
    bool useGain = false;
    bool autoGainEach = false;
    int dongle = 0; // 0 = auto-detect, 1 = generic RTL (needs Direct Sampling below 24 MHz), 2 = RTL-SDR Blog V4 (built-in upconverter)
    int repeatMin = 0; // 0 = single sweep, otherwise repeat every N minutes
    bool recordHistory = true;
    int stableDays = 7;
    int stableMinPresence = 60;
    bool stableRankBySnr = true;

    json toJson() const {
        json j;
        j["startFreq"] = startFreq; j["stopFreq"] = stopFreq; j["resId"] = resId; j["topN"] = topN;
        j["minSepHz"] = minSepHz; j["minSnrDb"] = minSnrDb; j["settleMs"] = settleMs; j["dwellMs"] = dwellMs;
        j["skipDC"] = skipDC; j["dsBranch"] = dsBranch; j["warnLowBand"] = warnLowBand; j["autoSwitchDS"] = autoSwitchDS; j["verify"] = verify; j["passes"] = passes; j["rfiIgnore"] = rfiIgnore; j["rfiGraph"] = rfiGraph; j["driftSpeedId"] = driftSpeedId; j["driftBounce"] = driftBounce; j["driftMode"] = driftMode; j["winLo"] = winLo; j["winHi"] = winHi; j["winMask"] = winMask; j["winFit"] = winFit; j["winSweep"] = winSweep; j["autoRangeOn"] = autoRangeOn; j["autoRangeSpan"] = autoRangeSpan; j["rfiMarginDb"] = rfiMarginDb; j["rfiStrength"] = rfiStrength; j["rfiRecordSnr"] = rfiRecordSnr; j["rfiWipe"] = rfiWipe; j["rfiScreenOn"] = rfiScreenOn; j["rfiScreenMarginDb"] = rfiScreenMarginDb; j["rfiWipeMarginDb"] = rfiWipeMarginDb; j["dongle"] = dongle; j["gainDb"] = gainDb; j["useGain"] = useGain; j["autoGainEach"] = autoGainEach;
        j["repeatMin"] = repeatMin; j["recordHistory"] = recordHistory; j["stableDays"] = stableDays;
        j["stableMinPresence"] = stableMinPresence; j["stableRankBySnr"] = stableRankBySnr;
        return j;
    }

    template <class T>
    static void get(const json& j, const char* key, T& dst) {
        if (j.contains(key) && !j[key].is_null()) {
            try { dst = j[key].get<T>(); } catch (...) {}
        }
    }

    void fromJson(const json& j) {
        get(j, "startFreq", startFreq); get(j, "stopFreq", stopFreq); get(j, "resId", resId); get(j, "topN", topN);
        get(j, "minSepHz", minSepHz); get(j, "minSnrDb", minSnrDb); get(j, "settleMs", settleMs); get(j, "dwellMs", dwellMs);
        get(j, "skipDC", skipDC); get(j, "dsBranch", dsBranch); get(j, "warnLowBand", warnLowBand);
        get(j, "autoSwitchDS", autoSwitchDS); get(j, "verify", verify); get(j, "passes", passes); get(j, "rfiIgnore", rfiIgnore); get(j, "rfiGraph", rfiGraph); get(j, "driftSpeedId", driftSpeedId); get(j, "driftBounce", driftBounce); get(j, "driftMode", driftMode); get(j, "winLo", winLo); get(j, "winHi", winHi); get(j, "winMask", winMask); get(j, "winFit", winFit); get(j, "winSweep", winSweep); get(j, "autoRangeOn", autoRangeOn); get(j, "autoRangeSpan", autoRangeSpan); get(j, "rfiMarginDb", rfiMarginDb); get(j, "rfiStrength", rfiStrength); get(j, "rfiRecordSnr", rfiRecordSnr); get(j, "rfiWipe", rfiWipe); get(j, "rfiScreenOn", rfiScreenOn); get(j, "rfiScreenMarginDb", rfiScreenMarginDb); get(j, "rfiWipeMarginDb", rfiWipeMarginDb); get(j, "dongle", dongle); get(j, "gainDb", gainDb); get(j, "useGain", useGain); get(j, "autoGainEach", autoGainEach); get(j, "repeatMin", repeatMin); get(j, "recordHistory", recordHistory);
        get(j, "stableDays", stableDays); get(j, "stableMinPresence", stableMinPresence); get(j, "stableRankBySnr", stableRankBySnr);
        resId = std::clamp<int>(resId, 0, 4);
        topN = std::clamp<int>(topN, 1, 50);
        dsBranch = std::clamp<int>(dsBranch, 1, 2);
        dongle = 0; // always auto-detect (the manual choice was removed from the menu)
        passes = std::clamp<int>(passes, 1, 5);
        driftSpeedId = std::clamp<int>(driftSpeedId, 0, 10);
        driftMode = std::clamp<int>(driftMode, 0, 1);
        rfiMarginDb = std::clamp<float>(rfiMarginDb, 0.0f, 30.0f);
        rfiStrength = std::clamp<float>(rfiStrength, 0.0f, 1.0f);
        rfiRecordSnr = std::clamp<float>(rfiRecordSnr, 3.0f, 20.0f);
        if (rfiWipeMarginDb == 5.0f) { rfiWipeMarginDb = 10.0f; } // an earlier screen snapshot had lowered the sweep's margin
        rfiWipeMarginDb = std::clamp<float>(rfiWipeMarginDb, 3.0f, 30.0f);
        rfiScreenMarginDb = std::clamp<float>(rfiScreenMarginDb, 2.0f, 30.0f);
        winMask = false; // the covering of the unreliable parts is no longer offered: the window is shown by zooming in on it
        if (fabsf(winLo - 0.60f) < 0.001f && fabsf(winHi - 0.80f) < 0.001f) { winLo = 0.57f; winHi = 0.93f; } // the earlier default
        winLo = std::clamp<float>(winLo, 0.0f, 0.98f);
        winHi = std::clamp<float>(winHi, winLo + 0.02f, 1.0f);
        autoRangeSpan = std::clamp<float>(autoRangeSpan, 15.0f, 60.0f);
        gainDb = std::clamp<float>(gainDb, 0.0f, 60.0f);
        settleMs = std::clamp<int>(settleMs, 50, 5000);
        dwellMs = std::clamp<int>(dwellMs, 100, 10000);
        repeatMin = std::clamp<int>(repeatMin, 0, 1440);
        stableDays = std::clamp<int>(stableDays, 1, 365);
        stableMinPresence = std::clamp<int>(stableMinPresence, 10, 100);
        startFreq = std::max<double>(0.0, startFreq);
        stopFreq = std::max<double>(0.0, stopFreq);
    }
};

class BandRankerModule : public ModuleManager::Instance {
public:
    BandRankerModule(std::string name) {
        this->name = name;

        config.acquire();
        if (config.conf.contains("current")) { st.fromJson(config.conf["current"]); }
        config.release();
        loadHistory();
        loadRfi();
        loadRfiProfile();
        loadScreenSnap();
        pushRfiToWaterfall();
        applyRfiGraph();
        applyViewHelpers();
        refreshPresetNames();
        {
            config.acquire();
            const bool dbgSaved = config.conf.contains("debug") && config.conf["debug"].is_boolean() && (bool)config.conf["debug"];
            config.release();
            if (dbgSaved) { setDebug(true); }
        }

        gui::menu.registerEntry(name, menuHandler, this, NULL);

        // The smooth auto tune runs on every frame of the main window, also while the menu is closed or the waterfall controls are
        // locked; its quick buttons are next to the frequency display
        frameHandler.ctx = this;
        frameHandler.handler = driftFrame;
        gui::mainWindow.onFrameStart.bindHandler(&frameHandler);
        gui::mainWindow.shiftAvailable = true;
        gui::mainWindow.toolsAvailable = true;
        flog::info("[band_ranker] build {0}", kBuildStamp);
    }

    ~BandRankerModule() {
        gui::menu.removeEntry(name);
        gui::mainWindow.onFrameStart.unbindHandler(&frameHandler);
        gui::mainWindow.shiftAvailable = false;
        gui::mainWindow.toolsAvailable = false;
        gui::mainWindow.shiftDir = 0;
        stopAndJoin();
        saveCurrent();
        gui::waterfall.subtractRfi = false; // the module is going away: the graph is back to normal
        gui::waterfall.windowMask = false;
        gui::mainWindow.autoRange = false;
        std::lock_guard<std::mutex> lck(dbgMtx);
        if (dbgFile != NULL) { fclose(dbgFile); dbgFile = NULL; }
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    static constexpr double LOW_BAND_LIMIT = 24000000.0; // RTL-SDR tuner (R820T/R828D) lower limit
    static constexpr double ALIAS_LIMIT = 14400000.0;    // Nyquist of the 28.8 MHz RTL ADC

    static int resHz(int id) {
        static const int table[] = { 250, 500, 1000, 2500, 5000 };
        return table[std::clamp<int>(id, 0, 4)];
    }

    // ---------------------------------------------------- auto tune (drift)
    // The tuned frequency moves smoothly up or down at a chosen speed (kHz per second), like a tuning knob that turns by itself.
    static double driftRate(int id) {
        static const double rates[] = { 500.0, 1000.0, 2000.0, 5000.0, 10000.0, 25000.0, 50000.0, 100000.0, 250000.0, 500000.0, 1000000.0 };
        return rates[std::clamp<int>(id, 0, 10)]; // Hz per second
    }

    static void driftFrame(bool, void* ctx) {
        ((BandRankerModule*)ctx)->driftTick();
        ((BandRankerModule*)ctx)->applyWindowFit();
        ((BandRankerModule*)ctx)->tickReport();
        ((BandRankerModule*)ctx)->tickPeaks();
        ((BandRankerModule*)ctx)->tickScreenRecord();
        ((BandRankerModule*)ctx)->syncSidePanel();
    }

    // The buttons of the side panel: the same actions as in this menu
    void syncSidePanel() {
        auto& mw = gui::mainWindow;
        if (mw.snapRequest) {
            mw.snapRequest = false;
            if (!running && screenRecUntil <= 0.0) { startScreenRecord(); }
        }
        if (mw.subtractRequest) {
            mw.subtractRequest = false;
            st.rfiScreenOn = !st.rfiScreenOn;
            applyRfiGraph();
            saveCurrent();
        }
        if (mw.fitRequest) {
            mw.fitRequest = false;
            st.winFit = !st.winFit;
            saveCurrent();
        }
        mw.fitOn = st.winFit;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            mw.screenOn = st.rfiScreenOn && !scr.level.empty();
        }
        mw.snapSecondsLeft = (screenRecUntil > 0.0) ? std::max<int>(1, (int)ceil(screenRecUntil - ImGui::GetTime())) : 0;
    }

    // The screen snapshot is stored apart from the sweep's snapshot: recording one never replaces the other
    struct ScreenSnap {
        int64_t t = 0;
        float gain = -1.0f;
        double f0 = 0.0, step = 0.0;
        std::vector<float> level;
    };
    ScreenSnap scr; // guarded by rfiMtx

    static std::string screenSnapPath() { return (std::string)core::args["root"] + "/band_ranker_screen.bin"; }

    void saveScreenSnap() {
        ScreenSnap c;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            c = scr;
        }
        if (c.level.empty()) { remove(screenSnapPath().c_str()); return; }
        FILE* f = fopen(screenSnapPath().c_str(), "wb");
        if (f == NULL) { return; }
        const uint32_t cnt = (uint32_t)c.level.size();
        fwrite("SCR1", 1, 4, f);
        fwrite(&c.t, sizeof(c.t), 1, f);
        fwrite(&c.gain, sizeof(c.gain), 1, f);
        fwrite(&c.f0, sizeof(c.f0), 1, f);
        fwrite(&c.step, sizeof(c.step), 1, f);
        fwrite(&cnt, sizeof(cnt), 1, f);
        fwrite(c.level.data(), sizeof(float), cnt, f);
        fclose(f);
    }

    void loadScreenSnap() {
        FILE* f = fopen(screenSnapPath().c_str(), "rb");
        if (f == NULL) { return; }
        ScreenSnap c;
        char magic[4] = { 0, 0, 0, 0 };
        uint32_t cnt = 0;
        bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "SCR1", 4) == 0 && fread(&c.t, sizeof(c.t), 1, f) == 1 && fread(&c.gain, sizeof(c.gain), 1, f) == 1 &&
                  fread(&c.f0, sizeof(c.f0), 1, f) == 1 && fread(&c.step, sizeof(c.step), 1, f) == 1 && fread(&cnt, sizeof(cnt), 1, f) == 1 && cnt > 0 && cnt <= 1000000;
        if (ok) {
            c.level.resize(cnt);
            ok = fread(c.level.data(), sizeof(float), cnt, f) == cnt;
        }
        fclose(f);
        if (!ok) { return; }
        std::lock_guard<std::mutex> lck(rfiMtx);
        scr = c;
    }

    // Snapshot of the screen: the highest level of every point over 5 s, taken at exactly the tuning and through exactly the same
    // processing as the graph it is removed from. (A sweep tunes elsewhere, and the receiver's own spurs change with the tuning.)
    double screenRecUntil = 0.0;
    double screenRecLow = 0.0, screenRecBw = 0.0;
    std::vector<float> screenRec;
    void startScreenRecord() {
        screenRec.clear();
        screenRecBw = gui::waterfall.getViewBandwidth();
        screenRecLow = gui::waterfall.getCenterFrequency() + gui::waterfall.getViewOffset() - (screenRecBw / 2.0);
        screenRecUntil = ImGui::GetTime() + 5.0;
    }
    void tickScreenRecord() {
        if (screenRecUntil <= 0.0) { return; }
        const double bw = gui::waterfall.getViewBandwidth();
        const double low = gui::waterfall.getCenterFrequency() + gui::waterfall.getViewOffset() - (bw / 2.0);
        if (running || fabs(low - screenRecLow) > 1.0 || fabs(bw - screenRecBw) > 1.0) {
            screenRecUntil = 0.0;
            setStatus("Snapshot of the screen cancelled: the view was moved. Start it again.");
            return;
        }
        int width = 0;
        float* d = gui::waterfall.acquireLatestFFT(width);
        if (d != NULL) {
            if (screenRec.empty()) { screenRec.assign(d, d + width); }
            else if ((int)screenRec.size() == width) {
                for (int i = 0; i < width; i++) { screenRec[(size_t)i] = std::max<float>(screenRec[(size_t)i], d[i]); }
            }
            gui::waterfall.releaseLatestFFT();
        }
        if (ImGui::GetTime() < screenRecUntil) { return; }
        screenRecUntil = 0.0;
        if (screenRec.size() < 16) { setStatus("Snapshot of the screen failed: no spectrum (is the receiver running?)"); return; }

        const float gain = rtlGetGain();
        const double step = screenRecBw / (double)screenRec.size();
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            scr.t = (int64_t)time(NULL);
            scr.gain = gain;
            scr.f0 = screenRecLow;
            scr.step = step;
            scr.level = screenRec;
        }
        saveScreenSnap();
        pushRfiToWaterfall();
        st.rfiScreenOn = true;
        applyRfiGraph();
        saveCurrent();
        setStatus("Snapshot of the screen saved and applied.");
        dbg("SCREEN SNAPSHOT: %.4f-%.4f MHz, %d points of %.0f Hz, gain %.1f dB, center %.4f MHz", screenRecLow / 1e6, (screenRecLow + screenRecBw) / 1e6,
            (int)screenRec.size(), step, gain, gui::waterfall.getCenterFrequency() / 1e6);
    }

    // Peaks that appear and disappear are noted as they happen (checked twice a second), so a signal that is switched on shows up in
    // the log by itself
    struct SeenPeak {
        double freq;
        float level;
        int hits;
        double last;
        bool logged;
    };
    std::vector<SeenPeak> seenPeaks;
    double lastPeakCheck = 0.0;
    double peakViewKey = 0.0;
    void tickPeaks() {
        if (!debugOn) { seenPeaks.clear(); return; }
        const double now = ImGui::GetTime();
        if (now - lastPeakCheck < 0.5) { return; }
        lastPeakCheck = now;
        const double view = gui::waterfall.getCenterFrequency() + gui::waterfall.getViewOffset() + (3.0 * gui::waterfall.getViewBandwidth()) +
                            (gui::waterfall.subtractRfi ? 1.0 : 0.0);
        if (fabs(view - peakViewKey) > 0.5) {
            // Retuned, zoomed or the subtraction switched: start over, the peaks of the new picture are listed again
            peakViewKey = view;
            seenPeaks.clear();
            dbg("PEAKS: the view changed (center %.4f MHz, subtraction %s)", gui::waterfall.getCenterFrequency() / 1e6, gui::waterfall.subtractRfi ? "ON" : "off");
        }
        const double tol = std::max<double>(3000.0, gui::waterfall.getViewBandwidth() / 300.0);
        for (const auto& p : gui::waterfall.standingPeaks()) {
            SeenPeak* hit = NULL;
            for (SeenPeak& q : seenPeaks) {
                if (fabs(q.freq - p.first) <= tol) { hit = &q; break; }
            }
            if (hit == NULL) {
                if (seenPeaks.size() < 32) { seenPeaks.push_back({ p.first, p.second, 1, now, false }); }
                continue;
            }
            hit->hits++;
            hit->last = now;
            hit->level = std::max<float>(hit->level, p.second);
            if (!hit->logged && hit->hits >= 3) { // seen for about a second: not a flash of noise
                hit->logged = true;
                dbg("PEAK APPEARED: %.5f MHz  %.1f dB", hit->freq / 1e6, hit->level);
            }
        }
        for (const SeenPeak& q : seenPeaks) {
            if (q.logged && now - q.last > 3.0) { dbg("PEAK GONE: %.5f MHz (highest %.1f dB)", q.freq / 1e6, q.level); }
        }
        seenPeaks.erase(std::remove_if(seenPeaks.begin(), seenPeaks.end(), [&](const SeenPeak& q) { return now - q.last > (q.logged ? 3.0 : 1.2); }), seenPeaks.end());
    }

    // The debug log gets a report on the subtraction: 2 s after it is switched on, then every 30 s while it is on, and on the button
    double reportDue = 0.0;
    double lastReport = 0.0;
    void tickReport() {
        if (!debugOn) { return; }
        const double now = ImGui::GetTime();
        const bool on = gui::waterfall.subtractRfi;
        const bool periodic = on && (now - lastReport) > 30.0;
        if (!(reportDue > 0.0 && now >= reportDue) && !periodic) { return; }
        reportDue = 0.0;
        lastReport = now;
        dbg("SUBTRACTION REPORT");
        {
            bool iq = false;
            int rate = 0;
            core::configManager.acquire();
            if (core::configManager.conf.contains("iqCorrection")) { iq = core::configManager.conf["iqCorrection"]; }
            if (core::configManager.conf.contains("fftRate")) { rate = core::configManager.conf["fftRate"]; }
            core::configManager.release();
            long long age = -1;
            {
                std::lock_guard<std::mutex> lck(rfiMtx);
                if (rfi.t > 0) { age = (long long)time(NULL) - (long long)rfi.t; }
            }
            dbg("conditions: app %s, center %.4f MHz, bandwidth %.0f Hz, gain %.1f dB, IQ correction %s, graph %.0f..%.0f dB, %d lines/s, snapshot recorded %lld s ago",
                VERSION_STR, gui::waterfall.getCenterFrequency() / 1e6, gui::waterfall.getBandwidth(), rtlGetGain(), iq ? "ON" : "off",
                gui::waterfall.getFFTMin(), gui::waterfall.getFFTMax(), rate, age);
        }
        for (const std::string& l : gui::waterfall.subtractionReport()) { dbg("%s", l.c_str()); }
    }

    bool fitWasOn = false;
    float fitLo = -1.0f, fitHi = -1.0f;
    double fitBand = 0.0;
    double fitPrevBw = 0.0, fitPrevOff = 0.0;

    // With "Fit the screen to the window" the view always shows exactly the useful window (the zoom slider follows)
    void applyWindowFit() {
        const double BW = gui::waterfall.getBandwidth();
        if (!st.winFit) {
            if (fitWasOn && BW > 2000.0) {
                // Switched off: the view that was there before comes back
                gui::waterfall.setViewBandwidth(std::clamp<double>(fitPrevBw, 1000.0, BW));
                gui::waterfall.setViewOffset(fitPrevOff);
                gui::mainWindow.setViewBandwidthSlider((float)sqrt(std::clamp<double>((gui::waterfall.getViewBandwidth() - 1000.0) / (BW - 1000.0), 0.0, 1.0)));
            }
            fitWasOn = false;
            return;
        }
        if (BW <= 2000.0) { return; }
        if (!fitWasOn) {
            fitWasOn = true;
            fitPrevBw = gui::waterfall.getViewBandwidth();
            fitPrevOff = gui::waterfall.getViewOffset();
        }
        else if (st.winLo == fitLo && st.winHi == fitHi && BW == fitBand) {
            return; // already zoomed: the finger may move and zoom the scale from here
        }
        fitLo = st.winLo;
        fitHi = st.winHi;
        fitBand = BW;
        const double width = std::clamp<double>((double)(st.winHi - st.winLo) * BW, 1000.0, BW);
        gui::waterfall.setViewBandwidth(width);
        gui::waterfall.setViewOffset((0.5 * (double)(st.winLo + st.winHi) - 0.5) * BW);
        gui::mainWindow.setViewBandwidthSlider((float)sqrt(std::clamp<double>((width - 1000.0) / (BW - 1000.0), 0.0, 1.0)));
    }

    // The quick buttons of the main window and this menu show and change the same state
    void syncShift() {
        auto& mw = gui::mainWindow;
        if (mw.autoRangeChanged) { // "Auto inf" was tapped in the side panel: it is the same switch as in this menu
            mw.autoRangeChanged = false;
            st.autoRangeOn = mw.autoRange;
            saveCurrent();
        }
        if (mw.shiftChanged) {
            mw.shiftChanged = false;
            const bool settingsChanged = (st.driftSpeedId != mw.shiftSpeedId) || (st.driftMode != mw.shiftMode);
            st.driftSpeedId = std::clamp<int>(mw.shiftSpeedId, 0, 10);
            st.driftMode = std::clamp<int>(mw.shiftMode, 0, 1);
            if (mw.shiftDir != driftDir) {
                if (mw.shiftDir == 0) { driftDir = 0; }
                else { startDrift(mw.shiftDir); }
            }
            else if (settingsChanged && driftDir != 0) { startDrift(driftDir); } // continue from the current position with the new mode
            if (settingsChanged) { saveCurrent(); }
            seekMode = mw.shiftSeek && driftDir != 0; // only the side panel buttons ask for "to the next peak"
        }
        else {
            mw.shiftSpeedId = st.driftSpeedId;
            mw.shiftMode = st.driftMode;
        }
        mw.shiftDir = driftDir;
    }

    // Current tuned frequency (VFO), 0 if there is none
    static bool currentTuned(double& freq) {
        auto it = gui::waterfall.vfos.find(gui::waterfall.selectedVFO);
        if (it == gui::waterfall.vfos.end()) { return false; }
        freq = gui::waterfall.getCenterFrequency() + it->second->generalOffset;
        return true;
    }

    // Mode 0 moves the center of the receiver, so the whole frequency scale (and the waterfall with it) glides along and the
    // tuned VFO rides with it at the same offset. Mode 1 moves only the tuned frequency inside the captured band.
    static bool centerFrequency(double& freq) {
        freq = gui::waterfall.getCenterFrequency();
        return true;
    }

    bool driftPosition(double& freq) const {
        return (st.driftMode == 0) ? centerFrequency(freq) : currentTuned(freq);
    }

    void startDrift(int dir) {
        double f;
        if (!driftPosition(f)) { return; }
        driftFreq = f;
        driftApplied = f;
        driftLastTime = ImGui::GetTime();
        driftLastApply = 0.0;
        driftDir = dir;
        seekMode = false;
        seekTarget = seekSeen = NAN;
    }

    void driftTick() {
        syncShift();
        if (driftDir == 0) { return; }
        if (running) { driftDir = 0; return; } // a sweep retunes the receiver by itself
        double actual;
        if (!driftPosition(actual)) { driftDir = 0; return; }
        const double now = ImGui::GetTime();
        double dt = now - driftLastTime;
        driftLastTime = now;
        if (dt <= 0.0) { return; }
        dt = std::min<double>(dt, 0.1);
        const double rate = driftRate(st.driftSpeedId);
        if (st.driftMode == 0) {
            // Nobody else moves the center while we drift: if it is not where we put it, the user tuned (digits, dragging the scale)
            if (fabs(actual - driftApplied) > 1.5) { driftFreq = actual; driftApplied = actual; seekTarget = seekSeen = NAN; }
        }
        else if (fabs(actual - driftFreq) > std::max<double>(300.0, 5.0 * rate * dt)) {
            // The user tuned somewhere else in the meantime (frequency digits, a list, a click): continue from there
            driftFreq = actual;
        }
        driftFreq += (double)driftDir * rate * dt;
        if (st.driftBounce && st.stopFreq > st.startFreq) {
            if (driftFreq >= st.stopFreq) { driftFreq = st.stopFreq; driftDir = -1; }
            else if (driftFreq <= st.startFreq) { driftFreq = st.startFreq; driftDir = 1; }
        }
        if (driftFreq <= 0.0) { driftFreq = 0.0; driftDir = 0; }
        // To the next peak: it shall end up on the tuned frequency (without a VFO: a little right of the middle of the screen)
        bool arrived = false;
        if (seekMode && driftDir != 0) {
            const std::string vfo = gui::waterfall.selectedVFO;
            double refOff = 0.0, guard = 3000.0;
            if (!vfo.empty() && gui::waterfall.vfos.find(vfo) != gui::waterfall.vfos.end()) {
                if (st.driftMode == 0) { refOff = gui::waterfall.vfos[vfo]->centerOffset; }
                guard = std::max<double>(guard, gui::waterfall.vfos[vfo]->bandwidth / 2.0);
            }
            else if (st.driftMode == 0) {
                refOff = gui::waterfall.getViewOffset() + (0.1 * gui::waterfall.getViewBandwidth());
            }
            if (std::isnan(seekTarget) && now - seekLook >= 0.15) {
                seekLook = now;
                double peak;
                if (gui::waterfall.nextPeak(driftFreq + refOff, driftDir, guard, peak)) {
                    if (!std::isnan(seekSeen) && fabs(peak - seekSeen) <= std::max<double>(3000.0, gui::waterfall.getViewBandwidth() / 200.0)) { seekTarget = peak - refOff; }
                    seekSeen = peak;
                }
                else { seekSeen = NAN; }
            }
            if (!std::isnan(seekTarget) && (driftFreq - seekTarget) * (double)driftDir >= 0.0) {
                driftFreq = seekTarget;
                driftLastApply = 0.0; // the last step is made at once
                arrived = true;
            }
        }
        const double target = round(driftFreq);
        if (st.driftMode == 0) {
            // The hardware is retuned at most 25 times per second; between the steps the scale holds still (a step is 1 Hz to a few kHz)
            if (fabs(target - actual) < 1.0 || (now - driftLastApply) < 0.04) { if (arrived) { driftDir = 0; } return; }
            driftLastApply = now;
            driftApplied = target;
            gui::waterfall.setCenterFrequency(target);
            gui::waterfall.centerFreqMoved = true; // the main window retunes the source, updates the frequency display and the config
        }
        else if (fabs(target - actual) >= 1.0) {
            tuner::normalTuning(gui::waterfall.selectedVFO, target);
        }
        if (arrived) { driftDir = 0; }
    }

    bool seekMode = false;       // stop at the next peak
    double seekTarget = NAN;     // where the drift has to be for that peak to sit on the tuned frequency
    double seekSeen = NAN;       // the peak found at the last look (it must be there twice: not a flash of noise)
    double seekLook = 0.0;
    double driftApplied = 0.0;   // the center frequency we set last (mode 0)
    double driftLastApply = 0.0;
    int driftDir = 0; // -1 back, 0 stopped, +1 forward
    double driftFreq = 0.0;
    double driftLastTime = 0.0;
    EventHandler<bool> frameHandler;

    // ----------------------------------------------- interference snapshot
    // The phone itself radiates narrow lines (switching supplies, the screen, USB). A sweep recorded WITHOUT the antenna
    // shows only those lines; later sweeps then ignore candidates that match them and are not clearly stronger.
    struct RfiLine {
        double freq;
        float level;
    };
    struct RfiSnap {
        int64_t t = 0;
        double f0 = 0.0, f1 = 0.0;
        float gain = -1.0f;
        std::vector<RfiLine> lines;
    };
    RfiSnap rfi;
    std::mutex rfiMtx;

    // [RFI-PROFILE-BEGIN]
    // Besides the narrow lines the snapshot keeps a coarse profile of the whole recorded spectrum (humps, raised noise). It is
    // stored in 2 kHz (or 2 cells) bins as dB x 10; the thin lines are removed from it by a median, they have their own list.
    struct RfiProfile {
        double f0 = 0.0;
        double step = 0.0;
        std::vector<int16_t> db10; // INT16_MIN = no data in this bin
        std::vector<int16_t> full10; // the highest recorded level of the bin, lines included (for wiping)
    };
    RfiProfile rfiProf; // guarded by rfiMtx

    // The narrow lines (they have their own list) are cut out of the profile first, otherwise they would be subtracted twice
    static RfiProfile makeProfile(const std::vector<float>& levelIn, double f0, double cellHz, const std::vector<RfiLine>& lines) {
        RfiProfile p;
        std::vector<float> level = levelIn;
        const size_t nc = level.size();
        if (nc < 8 || cellHz <= 0.0) { return p; }
        const long cut = std::max<long>(3, (long)ceil(4000.0 / cellHz));
        for (const RfiLine& l : lines) {
            const long c = lround((l.freq - f0) / cellHz);
            for (long k = c - cut; k <= c + cut; k++) {
                if (k >= 0 && k < (long)nc) { level[(size_t)k] = -1000.0f; }
            }
        }
        p.f0 = f0;
        p.step = std::max<double>(2000.0, 2.0 * cellHz);
        const size_t nb = (size_t)ceil(((double)nc * cellHz) / p.step);
        std::vector<float> coarse(nb, NAN);
        std::vector<float> v;
        for (size_t b = 0; b < nb; b++) {
            const size_t a = (size_t)floor((double)b * p.step / cellHz);
            const size_t e = std::min<size_t>(nc, (size_t)ceil((double)(b + 1) * p.step / cellHz));
            v.clear();
            for (size_t i = a; i < e; i++) {
                if (level[i] > -500.0f) { v.push_back(level[i]); }
            }
            if (v.empty()) { continue; }
            std::nth_element(v.begin(), v.begin() + (long)(v.size() / 2), v.end());
            coarse[b] = v[v.size() / 2];
        }
        // Short gaps (a cut-out line) are filled from the neighbours; longer ones (the skipped DC spike) stay without data
        for (size_t b = 0; b < nb;) {
            if (!std::isnan(coarse[b])) { b++; continue; }
            size_t e = b;
            while (e < nb && std::isnan(coarse[e])) { e++; }
            if (b > 0 && e < nb && (e - b) <= 8) {
                const float l = coarse[b - 1], r = coarse[e];
                for (size_t k = b; k < e; k++) { coarse[k] = l + ((r - l) * (float)(k - b + 1) / (float)(e - b + 1)); }
            }
            b = e;
        }
        p.db10.assign(nb, INT16_MIN);
        for (size_t b = 0; b < nb; b++) {
            if (std::isnan(coarse[b])) { continue; }
            float t[3];
            int c = 0;
            if (b > 0 && !std::isnan(coarse[b - 1])) { t[c++] = coarse[b - 1]; }
            t[c++] = coarse[b];
            if (b + 1 < nb && !std::isnan(coarse[b + 1])) { t[c++] = coarse[b + 1]; }
            std::sort(t, t + c);
            const float m = t[c / 2]; // running median of up to 3 bins: one-bin lines disappear
            p.db10[b] = (int16_t)std::clamp<long>(lrintf(m * 10.0f), -32000, 32000);
        }
        // The full level, peaks included
        p.full10.assign(nb, INT16_MIN);
        for (size_t b = 0; b < nb; b++) {
            const size_t a = (size_t)floor((double)b * p.step / cellHz);
            const size_t e = std::min<size_t>(nc, (size_t)ceil((double)(b + 1) * p.step / cellHz));
            float m = -1000.0f;
            for (size_t i = a; i < e; i++) { m = std::max<float>(m, levelIn[i]); }
            if (m > -500.0f) { p.full10[b] = (int16_t)std::clamp<long>(lrintf(m * 10.0f), -32000, 32000); }
        }
        return p;
    }

    // Union of two profiles with the same step; where both have data the higher value is kept
    static void mergeProfile(RfiProfile& dst, const RfiProfile& add) {
        const double e0 = std::min<double>(dst.f0, add.f0);
        const double e1 = std::max<double>(dst.f0 + (dst.step * (double)dst.db10.size()), add.f0 + (add.step * (double)add.db10.size()));
        const long n = (long)ceil((e1 - e0) / dst.step);
        if (n <= 0) { return; }
        RfiProfile out;
        out.f0 = e0;
        out.step = dst.step;
        out.db10.assign((size_t)n, INT16_MIN);
        auto put = [&](const RfiProfile& src) {
            const long off = lround((src.f0 - e0) / out.step);
            for (size_t i = 0; i < src.db10.size(); i++) {
                const long k = off + (long)i;
                if (k < 0 || k >= n || src.db10[i] == INT16_MIN) { continue; }
                if (out.db10[(size_t)k] == INT16_MIN || src.db10[i] > out.db10[(size_t)k]) { out.db10[(size_t)k] = src.db10[i]; }
            }
        };
        put(dst);
        put(add);
        out.full10.assign((size_t)n, INT16_MIN); // INT16_MIN is the smallest value: max() keeps the data
        for (const RfiProfile* src : { (const RfiProfile*)&dst, &add }) {
            const long off = lround((src->f0 - e0) / out.step);
            for (size_t i = 0; i < src->full10.size(); i++) {
                const long k = off + (long)i;
                if (k >= 0 && k < n) { out.full10[(size_t)k] = std::max<int16_t>(out.full10[(size_t)k], src->full10[i]); }
            }
        }
        dst = out;
    }

    // Linear power by which every bin stands above the noise floor of its surroundings. The floor is the 15th percentile of
    // blocks of about 4 MHz, joined linearly between the block centers, plus 1 dB so that the scatter of the estimate itself is
    // not taken for interference. What is wider than the block is taken for the floor.
    static std::vector<float> excessFromProfile(const RfiProfile& p) {
        const size_t N = p.db10.size();
        std::vector<float> out(N, 0.0f);
        if (N == 0 || p.step <= 0.0) { return out; }
        const size_t blk = std::max<size_t>(8, (size_t)ceil(4.0e6 / p.step));
        const size_t nb = (N + blk - 1) / blk;
        std::vector<float> fl(nb, NAN);
        std::vector<float> v;
        for (size_t b = 0; b < nb; b++) {
            v.clear();
            for (size_t i = b * blk; i < std::min<size_t>(N, (b + 1) * blk); i++) {
                if (p.db10[i] != INT16_MIN) { v.push_back((float)p.db10[i] / 10.0f); }
            }
            if (v.size() < 4) { continue; }
            const size_t q = (size_t)((float)v.size() * 0.15f);
            std::nth_element(v.begin(), v.begin() + (long)q, v.end());
            fl[b] = v[q];
        }
        for (size_t i = 0; i < N; i++) {
            if (p.db10[i] == INT16_MIN) { continue; }
            const double pos = (((double)i + 0.5) / (double)blk) - 0.5;
            long b0 = (long)floor(pos);
            const double t = pos - (double)b0;
            long b1 = b0 + 1;
            b0 = std::clamp<long>(b0, 0, (long)nb - 1);
            b1 = std::clamp<long>(b1, 0, (long)nb - 1);
            const float f0v = fl[(size_t)b0], f1v = fl[(size_t)b1];
            float floorDb;
            if (!std::isnan(f0v) && !std::isnan(f1v)) { floorDb = (float)((f0v * (1.0 - t)) + (f1v * t)); }
            else if (!std::isnan(f0v)) { floorDb = f0v; }
            else if (!std::isnan(f1v)) { floorDb = f1v; }
            else { continue; }
            const double pl = pow(10.0, ((double)p.db10[i] / 10.0) / 10.0);
            const double pf = pow(10.0, ((double)floorDb + 1.0) / 10.0);
            if (pl > pf) { out[i] = (float)(pl - pf); }
        }
        return out;
    }
    // [RFI-PROFILE-END]

    static std::string rfiProfilePath() { return (std::string)core::args["root"] + "/band_ranker_rfi_profile.bin"; }

    void loadRfiProfile() {
        RfiProfile n;
        FILE* f = fopen(rfiProfilePath().c_str(), "rb");
        if (f == NULL) { return; }
        char magic[4] = { 0, 0, 0, 0 };
        uint32_t cnt = 0;
        bool ok = (fread(magic, 1, 4, f) == 4) && (memcmp(magic, "BRP1", 4) == 0 || memcmp(magic, "BRP2", 4) == 0) && (fread(&n.f0, sizeof(double), 1, f) == 1) &&
                  (fread(&n.step, sizeof(double), 1, f) == 1) && (fread(&cnt, sizeof(uint32_t), 1, f) == 1) && (cnt > 0) && (cnt <= 5000000) && (n.step > 0.0);
        if (ok) {
            n.db10.resize(cnt);
            ok = (fread(n.db10.data(), sizeof(int16_t), cnt, f) == cnt);
        }
        if (ok && magic[3] == '2') {
            n.full10.resize(cnt);
            ok = (fread(n.full10.data(), sizeof(int16_t), cnt, f) == cnt);
        }
        fclose(f);
        if (!ok) { return; }
        std::lock_guard<std::mutex> lck(rfiMtx);
        rfiProf = n;
    }

    void saveRfiProfile() {
        RfiProfile c;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            c = rfiProf;
        }
        if (c.db10.empty() || c.step <= 0.0) { remove(rfiProfilePath().c_str()); return; }
        FILE* f = fopen(rfiProfilePath().c_str(), "wb");
        if (f == NULL) { return; }
        const uint32_t cnt = (uint32_t)c.db10.size();
        fwrite(c.full10.size() == c.db10.size() ? "BRP2" : "BRP1", 1, 4, f);
        fwrite(&c.f0, sizeof(double), 1, f);
        fwrite(&c.step, sizeof(double), 1, f);
        fwrite(&cnt, sizeof(uint32_t), 1, f);
        fwrite(c.db10.data(), sizeof(int16_t), cnt, f);
        if (c.full10.size() == c.db10.size()) { fwrite(c.full10.data(), sizeof(int16_t), cnt, f); }
        fclose(f);
    }
    bool rfiRecord = false;  // the next sweep records the snapshot instead of a normal result
    bool rfiMerge = false;
    bool confirmRfi = false;
    int rfiDropped = 0;

    void loadRfi() {
        config.acquire();
        try {
            if (config.conf.contains("rfi") && config.conf["rfi"].is_object()) {
                const json& j = config.conf["rfi"];
                RfiSnap n;
                n.t = j["t"].get<int64_t>();
                n.f0 = j["f0"].get<double>();
                n.f1 = j["f1"].get<double>();
                n.gain = j["g"].get<float>();
                for (const json& l : j["l"]) {
                    RfiLine rl;
                    rl.freq = l[0].get<double>();
                    rl.level = l[1].get<float>();
                    n.lines.push_back(rl);
                }
                std::lock_guard<std::mutex> lck(rfiMtx);
                rfi = n;
            }
        }
        catch (...) {}
        config.release();
    }

    void saveRfi() {
        json j;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            j["t"] = rfi.t;
            j["f0"] = rfi.f0;
            j["f1"] = rfi.f1;
            j["g"] = rfi.gain;
            json arr = json::array();
            for (const RfiLine& l : rfi.lines) { arr.push_back(json::array({ l.freq, l.level })); }
            j["l"] = arr;
        }
        config.acquire();
        config.conf["rfi"] = j;
        config.release(true);
    }

    // Gives the snapshot to the waterfall, which subtracts it from the displayed spectrum while the button is on
    void pushRfiToWaterfall() {
        std::vector<ImGui::WaterFall::RfiLineW> v;
        float g;
        double f0, f1;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            for (const RfiLine& l : rfi.lines) {
                ImGui::WaterFall::RfiLineW w;
                w.freq = l.freq;
                w.level = l.level;
                v.push_back(w);
            }
            g = rfi.gain;
            f0 = rfi.f0;
            f1 = rfi.f1;
        }
        gui::waterfall.setRfiSnapshot(v, g, f0, f1);
        RfiProfile pc;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            pc = rfiProf;
        }
        if (pc.step > 0.0 && !pc.db10.empty()) { gui::waterfall.setRfiProfile(excessFromProfile(pc), pc.f0, pc.step); }
        else { gui::waterfall.clearRfiProfile(); }
        std::vector<float> bg(pc.full10.size(), NAN);
        for (size_t i = 0; i < pc.full10.size(); i++) {
            if (pc.full10[i] != INT16_MIN) { bg[i] = (float)pc.full10[i] / 10.0f; }
        }
        gui::waterfall.setRfiBackground(bg, pc.f0, pc.step);
        ScreenSnap sc;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            sc = scr;
        }
        gui::waterfall.setScreenBackground(sc.level, sc.f0, sc.step, sc.gain);
    }

    // Hands the display helpers (useful window, automatic Min/Max) to the waterfall and the main window. Cheap, called every frame.
    void applyViewHelpers() {
        gui::waterfall.windowLo = st.winLo;
        gui::waterfall.windowHi = st.winHi;
        gui::waterfall.windowMask = st.winMask;
        gui::mainWindow.autoRange = st.autoRangeOn;
        gui::mainWindow.autoRangeSpan = st.autoRangeSpan;
    }

    void applyRfiGraph() {
        bool have;
        bool haveScreen;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            have = !rfi.lines.empty() || !rfiProf.db10.empty();
            haveScreen = !scr.level.empty();
        }
        gui::waterfall.rfiMarginDb = st.rfiMarginDb;
        gui::waterfall.setRfiProfileStrength(st.rfiStrength);
        gui::waterfall.setRfiWipe(st.rfiWipe, st.rfiWipeMarginDb);
        gui::waterfall.setScreenMargin(st.rfiScreenMarginDb);
        gui::waterfall.setSnapshotUse(st.rfiGraph && have, st.rfiScreenOn && haveScreen);
        gui::waterfall.subtractRfi = (st.rfiGraph && have) || (st.rfiScreenOn && haveScreen);

        // What the subtraction works with now (written to the debug log only when it changes)
        size_t nLines, nBins;
        double sLo, sHi, pLo, pHi;
        float sGain;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            nLines = rfi.lines.size();
            nBins = rfiProf.db10.size();
            sLo = rfi.f0;
            sHi = rfi.f1;
            sGain = rfi.gain;
            pLo = rfiProf.f0;
            pHi = rfiProf.f0 + (rfiProf.step * (double)nBins);
        }
        const double vc = gui::waterfall.getCenterFrequency() + gui::waterfall.getViewOffset();
        char m[420];
        snprintf(m, sizeof(m), "SUBTRACT %s (button %s, snapshot %s): strength %d%%, %d lines %.4f-%.4f MHz, gain %.1f dB, profile %d bins %.4f-%.4f MHz, screen %.4f-%.4f MHz",
                 gui::waterfall.subtractRfi ? "ON" : "OFF", st.rfiGraph ? "on" : "off", have ? "present" : "missing", (int)lroundf(st.rfiStrength * 100.0f), (int)nLines,
                 sLo / 1e6, sHi / 1e6, sGain, (int)nBins, pLo / 1e6, pHi / 1e6, (vc - (gui::waterfall.getViewBandwidth() / 2.0)) / 1e6, (vc + (gui::waterfall.getViewBandwidth() / 2.0)) / 1e6);
        if (lastRfiLog != m) {
            lastRfiLog = m;
            dbg("%s", m);
            if (gui::waterfall.subtractRfi) { reportDue = ImGui::GetTime() + 2.0; } // a report once the new picture has settled
        }
    }
    std::string lastRfiLog;

    void startRfiRecording(bool merge) {
        rfiRecord = true;
        rfiMerge = merge;
        beginSweep();
    }

    // Removes the candidates that are explained by the recorded interference (not stronger than snapshot + margin).
    // Levels are compared after correcting for a different tuner gain.
    std::vector<Peak> applyRfi(const std::vector<Peak>& in, const Settings& S, double cellHz, float curGain, int& dropped) {
        dropped = 0;
        if (!S.rfiIgnore) { return in; }
        RfiSnap snap;
        {
            std::lock_guard<std::mutex> lck(rfiMtx);
            snap = rfi;
        }
        if (snap.lines.empty()) { return in; }
        const double tol = std::max<double>(1500.0, 2.0 * cellHz);
        const float gdelta = (snap.gain >= 0.0f && curGain >= 0.0f) ? (curGain - snap.gain) : 0.0f;
        std::vector<Peak> out;
        for (const Peak& p : in) {
            bool hit = false;
            if (p.freq >= snap.f0 - tol && p.freq <= snap.f1 + tol) {
                for (const RfiLine& l : snap.lines) {
                    if (fabs(l.freq - p.freq) <= tol && p.level <= l.level + gdelta + S.rfiMarginDb) { hit = true; break; }
                }
            }
            if (hit) {
                dropped++;
                dbg("  interference: %.4f MHz %.1f dB ignored (matches the snapshot)", p.freq / 1e6, p.level);
            }
            else {
                out.push_back(p);
            }
        }
        return out;
    }

    // [FEATURE] The sweep trusts only the "useful window" of every capture: the part from winLo to winHi (fractions of the bandwidth,
    // 0 = the lowest frequency of the capture). It does not have to be symmetric: its center is offset from the tuned center.
    static double usableWidth(const Settings& S, double BW) {
        const double lo = S.winSweep ? (double)S.winLo : 0.10, hi = S.winSweep ? (double)S.winHi : 0.90;
        return std::max<double>(1000.0, (hi - lo) * BW);
    }
    static double usableOffset(const Settings& S, double BW) {
        const double lo = S.winSweep ? (double)S.winLo : 0.10, hi = S.winSweep ? (double)S.winHi : 0.90;
        return (0.5 * (lo + hi) - 0.5) * BW;
    }

    // Distance between two neighbouring windows. With skipDC the DC spike of one capture has to lie inside the next window, otherwise
    // the windows just touch (or overlap by the skipped width when the spike sits right at an edge).
    static double windowStep(const Settings& S, double U, double off, double skip, double minStep) {
        if (!S.skipDC) { return U; }
        if (fabs(off) >= (U / 2.0) + skip) { return U; } // the spike is outside the window
        const double cover = (U / 2.0) - fabs(off) - skip;
        if (cover > 0.0) { return std::max<double>(cover, minStep); }
        return std::max<double>(U - (2.0 * skip), minStep);
    }

    // Rough duration of one run, from the current sample rate (0 if unknown)
    double estimateSeconds(const Settings& S) {
        const double BW = gui::waterfall.getBandwidth();
        if (BW <= 0.0 || S.stopFreq <= S.startFreq) { return 0.0; }
        const double usable = usableWidth(S, BW);
        int steps = 1;
        if ((S.stopFreq - S.startFreq) > usable) {
            const double step = windowStep(S, usable, usableOffset(S, BW), dcSkipHz, 1000.0);
            steps = std::max<int>(2, (int)ceil(((S.stopFreq - S.startFreq) - usable) / step) + 1);
        }
        double t = (double)S.passes * (double)steps * ((double)(S.settleMs + S.dwellMs) / 1000.0 + 0.15);
        if (S.verify) { t += (double)std::max<int>(2 * S.topN, 20) * 2.0 * (((double)S.settleMs / 1000.0) + 0.9); }
        return t;
    }

    // ------------------------------------------------------ RTL-SDR bridge
    static bool rtlSelected() {
        if (!core::modComManager.interfaceExists("rtl_sdr_ctl")) { return false; }
        bool sel = false;
        core::modComManager.callInterface("rtl_sdr_ctl", 2, NULL, &sel);
        return sel;
    }
    static int rtlGetDS() {
        int m = 0;
        core::modComManager.callInterface("rtl_sdr_ctl", 0, NULL, &m);
        return m;
    }
    static std::atomic<bool>& rtlDirty() {
        static std::atomic<bool> d{ true };
        return d;
    }
    static void rtlSetDS(int m) {
        core::modComManager.callInterface("rtl_sdr_ctl", 1, &m, NULL);
        rtlDirty() = true;
    }
    static float rtlGetGain() {
        float g = -1.0f;
        core::modComManager.callInterface("rtl_sdr_ctl", 5, NULL, &g);
        return g;
    }
    static void rtlSetGain(float g) {
        core::modComManager.callInterface("rtl_sdr_ctl", 6, &g, NULL);
        rtlDirty() = true;
    }
    static int rtlGainCount() {
        int n = 0;
        core::modComManager.callInterface("rtl_sdr_ctl", 7, NULL, &n);
        return n;
    }
    static float rtlGainAt(int i) {
        float g = -1.0f;
        core::modComManager.callInterface("rtl_sdr_ctl", 8, &i, &g);
        return g;
    }
    // 0 = unknown (the dongle was not opened yet, press Play once), 1 = generic, 2 = RTL-SDR Blog V4
    int dongleKind() {
        if (st.dongle != 0) { return st.dongle; }
        if (!core::modComManager.interfaceExists("rtl_sdr_ctl")) { return 0; }
        int t = 0;
        core::modComManager.callInterface("rtl_sdr_ctl", 4, NULL, &t);
        return t;
    }

    // The UI asks the RTL-SDR module about its state a few times per second instead of on every frame
    struct RtlInfo {
        bool rtl = false;
        int kind = 0;
        int ds = 0;
        float gain = -1.0f;
    };
    RtlInfo rtlCache;
    std::chrono::steady_clock::time_point rtlCacheT;

    void refreshRtlCache() {
        const auto now = std::chrono::steady_clock::now();
        const bool dirty = rtlDirty().exchange(false);
        if (!dirty && now - rtlCacheT < std::chrono::milliseconds(500)) { return; }
        rtlCacheT = now;
        rtlCache.rtl = rtlSelected();
        rtlCache.kind = rtlCache.rtl ? dongleKind() : 0;
        rtlCache.ds = rtlCache.rtl ? rtlGetDS() : 0;
        rtlCache.gain = rtlCache.rtl ? rtlGetGain() : -1.0f;
    }

    // ------------------------------------------------------------ debug log
    // Off by default. When on: a ring buffer shown in the Debug section and a log file <app folder>/band_ranker/debug.log.
    std::atomic<bool> debugOn{ false };
    std::mutex dbgMtx;
    std::deque<std::string> dbgLines;
    FILE* dbgFile = NULL;
    std::chrono::steady_clock::time_point dbgT0 = std::chrono::steady_clock::now();
    bool pendingCheck = false;
    // live check after a tap
    int snapState = 0;
    double snapTarget = 0.0;
    float snapListLevel = 0.0f;
    std::chrono::steady_clock::time_point snapStart;
    bool snapHaveBase = false;
    uint64_t snapLastSerial = 0;
    int snapLines = 0;
    long snapKLo = 0, snapKHi = -1;
    double snapCf = 0.0, snapBinHz = 1.0;
    int snapSize = 0;
    std::vector<float> snapAcc;
    std::string snapMsg;
    bool snapOk = true;
    std::string dbgMsg;
    double pendingCheckFreq = 0.0;
    std::chrono::steady_clock::time_point pendingCheckAt;

    void dbg(const char* fmt, ...) {
        if (!debugOn) { return; }
        char buf[600];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - dbgT0).count();
        char line[700];
        snprintf(line, sizeof(line), "[%9.3f] %s", t, buf);
        std::lock_guard<std::mutex> lck(dbgMtx);
        dbgLines.push_back(line);
        while (dbgLines.size() > 400) { dbgLines.pop_front(); }
        if (dbgFile != NULL) {
            fputs(line, dbgFile);
            fputc('\n', dbgFile);
            fflush(dbgFile);
        }
    }

    // Folder for exports and the debug log. On Android the app folder (/data/user/0/...) cannot be opened by the user, so
    // <Documents>/SDRPP is used when it is writable (the storage permission is requested when the app starts).
    static std::string dataDir() {
        static std::string cached;
        static bool done = false;
        if (!done) {
            done = true;
            cached = (std::string)core::args["root"] + "/band_ranker";
#ifdef __ANDROID__
            try {
                const std::string d = "/storage/emulated/0/Documents/SDRPP";
                std::filesystem::create_directories(d);
                const std::string probe = d + "/.probe";
                FILE* f = fopen(probe.c_str(), "w");
                if (f != NULL) {
                    fclose(f);
                    remove(probe.c_str());
                    cached = d;
                }
            }
            catch (...) {}
#endif
        }
        return cached;
    }

    static std::string debugPath() { return dataDir() + "/band_ranker_debug.log"; }

    void setDebug(bool on) {
        {
            std::lock_guard<std::mutex> lck(dbgMtx);
            if (dbgFile != NULL) { fclose(dbgFile); dbgFile = NULL; }
            if (on) {
                try {
                    std::filesystem::create_directories(dataDir());
                    const std::string old = debugPath() + ".old";
                    remove(old.c_str());
                    rename(debugPath().c_str(), old.c_str());
                    dbgFile = fopen(debugPath().c_str(), "w");
                }
                catch (...) {}
            }
        }
        debugOn = on;
        config.acquire();
        config.conf["debug"] = on;
        config.release(true);
        if (on) { dbg("Debug log started. Top Signals v0.3"); }
    }

    // ------------------------------------------------------------------ UI
    // The touch screen leaves the "mouse" resting on the button that was tapped: it would be drawn in the hovered colour (grey) until the
    // pointer moves away. A button that is "on" therefore gets its green for the hovered and the pressed state too.
    static void pushOnColors() {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.5f, 0.2f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 0.58f, 0.26f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.25f, 0.65f, 0.3f, 1.0f));
    }
    static void popOnColors() { ImGui::PopStyleColor(3); }

    static constexpr const char* kBuildStamp = "2026-12-21: tools, snapshot profile, window sweep, quick shift";

    static void menuHandler(void* ctx) {
        BandRankerModule* _this = (BandRankerModule*)ctx;
        Settings& st = _this->st;
        const float w = ImGui::GetContentRegionAvail().x;
        ImGui::TextDisabled("Build: %s", kBuildStamp);
        const bool running = _this->running;
        bool ch = false;
        _this->tickTapCheck();
        _this->tickSnap();

        // ---- Dongle hints (RTL-SDR only)
        _this->refreshRtlCache();
        const bool rtl = _this->rtlCache.rtl;
        const int kind = _this->rtlCache.kind;
        if (rtl && kind == 2) {
            // RTL-SDR Blog V4: built-in upconverter, the driver switches it on by itself below 28.8 MHz
            if (_this->rtlCache.ds != 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "RTL-SDR Blog V4: Direct Sampling is ON. It bypasses the built-in upconverter, keep it OFF.");
                if (!running && ImGui::Button("Disable Direct Sampling##br_v4_off", ImVec2(w, 0))) { rtlSetDS(0); }
            }
            if (st.startFreq < 500000.0) {
                ImGui::TextWrapped("Note: the V4 is specified from 500 kHz, below that reception is weak.");
            }
        }
        else if (rtl && kind == 1 && st.warnLowBand) {
            const int ds = _this->rtlCache.ds;
            if (st.startFreq < LOW_BAND_LIMIT && ds == 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "Range goes below 24 MHz, but Direct Sampling is OFF. The RTL-SDR tuner cannot receive there.");
                if (!running && ImGui::Button("Enable Direct Sampling##br_ds_on", ImVec2(w, 0))) { rtlSetDS(st.dsBranch); }
            }
            else if (st.startFreq >= LOW_BAND_LIMIT && ds != 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "Range is above 24 MHz, but Direct Sampling is ON.");
                if (!running && ImGui::Button("Disable Direct Sampling##br_ds_off", ImVec2(w, 0))) { rtlSetDS(0); }
            }
            else if (ds != 0 && st.stopFreq > ALIAS_LIMIT) {
                ImGui::TextWrapped("Note: above ~14.4 MHz Direct Sampling folds (aliases) signals, peaks there may be mirror images.");
            }
        }

        // ---- Sweep range and parameters
        if (running) { ImGui::BeginDisabled(); }
        if (ImGui::CollapsingHeader("Range and sweep##br_h1", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::LeftLabel("Start (MHz)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            double startMHz = st.startFreq / 1e6;
            if (ImGui::InputDouble("##br_start", &startMHz, 0.1, 1.0, "%.4f")) { st.startFreq = std::max<double>(0.0, round(startMHz * 1e6)); ch = true; }
            ImGui::LeftLabel("Stop (MHz)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            double stopMHz = st.stopFreq / 1e6;
            if (ImGui::InputDouble("##br_stop", &stopMHz, 0.1, 1.0, "%.4f")) { st.stopFreq = std::max<double>(0.0, round(stopMHz * 1e6)); ch = true; }
            ImGui::LeftLabel("Resolution");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::Combo("##br_res", &st.resId, "250 Hz\0" "500 Hz\0" "1 kHz\0" "2.5 kHz\0" "5 kHz\0");
            ImGui::LeftLabel("List size");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::InputInt("##br_topn", &st.topN, 1, 5)) { st.topN = std::clamp<int>(st.topN, 1, 50); ch = true; }
            ImGui::LeftLabel("Min spacing (kHz)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            double sepKHz = st.minSepHz / 1000.0;
            if (ImGui::InputDouble("##br_sep", &sepKHz, 1.0, 5.0, "%.1f")) { st.minSepHz = std::clamp<double>(round(sepKHz * 1000.0), 0.0, 1000000.0); ch = true; }
            ImGui::LeftLabel("Min SNR (dB)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::SliderFloat("##br_snr", &st.minSnrDb, 0.0f, 30.0f, "%.0f");
            ImGui::LeftLabel("Settle (ms)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::InputInt("##br_settle", &st.settleMs, 50, 100)) { st.settleMs = std::clamp<int>(st.settleMs, 50, 5000); ch = true; }
            ImGui::LeftLabel("Dwell (ms)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::InputInt("##br_dwell", &st.dwellMs, 100, 500)) { st.dwellMs = std::clamp<int>(st.dwellMs, 100, 10000); ch = true; }
            ch |= ImGui::Checkbox("Skip DC spike (overlapped steps)##br_dc", &st.skipDC);
            ch |= ImGui::Checkbox("Verify and refine each signal (slower, more accurate)##br_ver", &st.verify);
            ImGui::LeftLabel("Passes (up, down, up...)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::InputInt("##br_passes", &st.passes, 1, 1)) { st.passes = std::clamp<int>(st.passes, 1, 5); ch = true; }
            {
                const double secs = _this->estimateSeconds(st);
                if (secs > 0.0) { ImGui::TextWrapped("Estimated time: about %d min %02d s", (int)(secs / 60.0), (int)fmod(secs, 60.0)); }
            }
        }

        // Only a generic RTL-SDR (no built-in upconverter) has anything to choose here; the dongle type is detected by itself
        if (rtl && kind == 1 && ImGui::CollapsingHeader("Direct Sampling (below 24 MHz)##br_h2")) {
            ch |= ImGui::Checkbox("Remind me below 24 MHz##br_warn", &st.warnLowBand);
            ch |= ImGui::Checkbox("Switch automatically, don't ask##br_auto", &st.autoSwitchDS);
        }

        if (ImGui::CollapsingHeader("Auto tune (smooth drift)##br_hdrift")) {
            ImGui::TextWrapped("The frequency scale moves by itself, smoothly. Pick a speed, then Forward or Back. Tune by hand at any time: the drift continues from there.");
            ImGui::LeftLabel("Moves");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::Combo("##br_dmode", &st.driftMode, "Whole scale (receiver center)\0" "Tuned frequency only\0");
            ImGui::LeftLabel("Speed");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::Combo("##br_dspeed", &st.driftSpeedId, "0.5 kHz/s\0" "1 kHz/s\0" "2 kHz/s\0" "5 kHz/s\0" "10 kHz/s\0" "25 kHz/s\0" "50 kHz/s\0" "100 kHz/s\0" "250 kHz/s\0" "500 kHz/s\0" "1 MHz/s\0");
            ch |= ImGui::Checkbox("Turn around at the ends of the sweep range##br_dbounce", &st.driftBounce);
            const float bw3 = (w - (2.0f * ImGui::GetStyle().ItemSpacing.x)) / 3.0f;
            const int dir = _this->driftDir;
            if (dir < 0) { pushOnColors(); }
            if (ImGui::Button("<< Back##br_dback", ImVec2(bw3, 0))) { _this->startDrift(-1); }
            if (dir < 0) { popOnColors(); }
            ImGui::SameLine();
            if (ImGui::Button("Stop##br_dstop", ImVec2(bw3, 0))) { _this->driftDir = 0; }
            ImGui::SameLine();
            if (dir > 0) { pushOnColors(); }
            if (ImGui::Button("Forward >>##br_dfwd", ImVec2(bw3, 0))) { _this->startDrift(1); }
            if (dir > 0) { popOnColors(); }
            double cur = 0.0;
            if (!_this->driftPosition(cur)) { ImGui::TextWrapped("No tuned frequency (no VFO): \"Tuned frequency only\" needs the Radio module. Choose \"Whole scale\"."); }
            else if (dir == 0) { ImGui::Text("Stopped at %.4f MHz", cur / 1e6); }
            else { ImGui::Text("%s at %.1f kHz/s: %.4f MHz", dir > 0 ? "Forward" : "Back", driftRate(st.driftSpeedId) / 1000.0, cur / 1e6); }
        }

        if (ImGui::CollapsingHeader("Interference of the phone##br_hi")) {
            ImGui::TextWrapped("The phone radiates its own lines. Record them once WITHOUT the antenna (the dongle stays plugged in). Later sweeps ignore signals that match them and are not clearly stronger.");
            RfiSnap snap;
            {
                std::lock_guard<std::mutex> lck(_this->rfiMtx);
                snap = _this->rfi;
            }
            size_t profBins = 0;
            double profF0 = 0.0, profF1 = 0.0;
            {
                std::lock_guard<std::mutex> lck(_this->rfiMtx);
                profBins = _this->rfiProf.db10.size();
                profF0 = _this->rfiProf.f0;
                profF1 = profF0 + (_this->rfiProf.step * (double)profBins);
            }
            if (snap.lines.empty()) { ImGui::TextUnformatted("Sweep snapshot: none"); }
            else {
                ImGui::TextWrapped("Sweep snapshot: %d lines, %.3f-%.3f MHz, gain %.1f dB, %s", (int)snap.lines.size(), snap.f0 / 1e6, snap.f1 / 1e6, snap.gain, fmtTime(snap.t, "%Y-%m-%d %H:%M").c_str());
                if (profBins > 0) { ImGui::TextWrapped("Broad profile (humps, noise): %.3f-%.3f MHz", profF0 / 1e6, profF1 / 1e6); }
                else { ImGui::TextWrapped("No broad profile in this snapshot (recorded with an older version): record it again to remove humps and noise too."); }
            }
            if (profBins > 0) {
                int pct = (int)lroundf(st.rfiStrength * 100.0f);
                ImGui::LeftLabel("Humps and noise (%)");
                ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
                if (ImGui::SliderInt("##br_rfistr", &pct, 0, 100)) {
                    st.rfiStrength = (float)pct / 100.0f;
                    _this->applyRfiGraph();
                    ch = true;
                }
            }
            ch |= ImGui::Checkbox("Ignore the recorded interference in sweeps##br_rfi", &st.rfiIgnore);
            ImGui::LeftLabel("Margin (dB)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::SliderFloat("##br_rfim", &st.rfiMarginDb, 0.0f, 20.0f, "%.0f");
            ImGui::LeftLabel("Line sensitivity (dB)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::SliderFloat("##br_rfisnr", &st.rfiRecordSnr, 3.0f, 20.0f, "%.0f");
            ImGui::TextWrapped("A recording keeps the lines that stand at least this much above the noise. Lower it to catch weaker lines (too low: noise bumps).");
            if (ImGui::Button("Sweep range = what is on the screen##br_rfiscr", ImVec2(w, 0))) {
                const double vc = gui::waterfall.getCenterFrequency() + gui::waterfall.getViewOffset();
                st.startFreq = std::max<double>(0.0, floor((vc - (gui::waterfall.getViewBandwidth() / 2.0)) / 1000.0) * 1000.0);
                st.stopFreq = std::max<double>(0.0, ceil((vc + (gui::waterfall.getViewBandwidth() / 2.0)) / 1000.0) * 1000.0);
                ch = true;
            }
            static bool merge = false;
            ImGui::Checkbox("Add to the existing snapshot (merge)##br_rfimerge", &merge);
            if (!_this->confirmRfi) {
                if (ImGui::Button("Record snapshot (antenna disconnected)##br_rfirec", ImVec2(w, 0))) { _this->confirmRfi = true; }
            }
            else {
                ImGui::TextColored(colNew(), "Is the antenna disconnected? Use the same range, gain and phone state as for the real sweeps (Radio on or off).");
                if (ImGui::Button("Yes, record now##br_rfiyes", ImVec2(w * 0.48f, 0))) {
                    _this->confirmRfi = false;
                    _this->startRfiRecording(merge);
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel##br_rfino", ImVec2(w * 0.48f, 0))) { _this->confirmRfi = false; }
            }
            if ((!snap.lines.empty() || profBins > 0) && ImGui::Button("Delete the sweep snapshot##br_rfidel", ImVec2(w, 0))) {
                {
                    std::lock_guard<std::mutex> lck(_this->rfiMtx);
                    _this->rfi = RfiSnap();
                    _this->rfiProf = RfiProfile();
                }
                _this->saveRfi();
                _this->saveRfiProfile();
                _this->pushRfiToWaterfall();
                _this->applyRfiGraph();
            }
            ImGui::TextWrapped("Tip: set Passes to 2-3 before recording, the lines of the passes are merged (the strongest value is kept).");
        }

        if (ImGui::CollapsingHeader("Gain (RTL-SDR)##br_hg")) {
            if (!rtl) {
                ImGui::TextWrapped("RTL-SDR is not the selected source.");
            }
            else {
                const float g = _this->rtlCache.gain;
                if (g < 0.0f) { ImGui::TextWrapped("Current gain: tuner AGC (automatic)"); }
                else { ImGui::Text("Current gain: %.1f dB", g); }
                if (ImGui::Button("Find best gain now##br_fg", ImVec2(w, 0))) { _this->startGainSearch(); }
                ch |= ImGui::Checkbox("Use saved gain for every sweep##br_ug", &st.useGain);
                ImGui::LeftLabel("Saved gain (dB)");
                ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
                if (ImGui::InputFloat("##br_gdb", &st.gainDb, 1.0f, 5.0f, "%.1f")) { st.gainDb = std::clamp<float>(st.gainDb, 0.0f, 60.0f); ch = true; }
                ch |= ImGui::Checkbox("Find gain before every sweep##br_ag", &st.autoGainEach);
                ImGui::TextWrapped("To compare days, keep one fixed gain. Finding it again before every sweep changes the level scale.");
                std::vector<std::string> lines;
                std::string msg;
                {
                    std::lock_guard<std::mutex> lck(_this->resMtx);
                    msg = _this->gainMsg;
                    lines = _this->gainLog;
                }
                if (!msg.empty()) { ImGui::TextWrapped("%s", msg.c_str()); }
                if (!lines.empty() && ImGui::TreeNode("Measurements##br_gl")) {
                    for (const std::string& l : lines) { ImGui::TextUnformatted(l.c_str()); }
                    ImGui::TreePop();
                }
            }
        }

        if (ImGui::CollapsingHeader("Repeat and history##br_h3")) {
            ch |= ImGui::Checkbox("Save every sweep to history##br_rec", &st.recordHistory);
            ImGui::LeftLabel("Repeat every (min, 0=off)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::InputInt("##br_rep", &st.repeatMin, 1, 10)) { st.repeatMin = std::clamp<int>(st.repeatMin, 0, 1440); ch = true; }
            ImGui::LeftLabel("Stable: look back (days)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::InputInt("##br_days", &st.stableDays, 1, 7)) { st.stableDays = std::clamp<int>(st.stableDays, 1, 365); ch = true; }
            ImGui::LeftLabel("Stable: seen in (%)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            if (ImGui::SliderInt("##br_pres", &st.stableMinPresence, 10, 100)) { ch = true; }
            ImGui::LeftLabel("Stable: rank by");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            int rb = st.stableRankBySnr ? 0 : 1;
            if (ImGui::Combo("##br_rank", &rb, "SNR over noise floor\0" "Absolute level\0")) { st.stableRankBySnr = (rb == 0); ch = true; }
            size_t hn;
            {
                std::lock_guard<std::mutex> lck(_this->histMtx);
                hn = _this->history.size();
            }
            ImGui::Text("History: %d sweeps", (int)hn);
            if (!_this->confirmClear) {
                if (ImGui::Button("Clear history##br_clr", ImVec2(w, 0))) { _this->confirmClear = true; }
            }
            else {
                if (ImGui::Button("Really clear? Tap again##br_clr2", ImVec2(w, 0))) { _this->clearHistory(); _this->confirmClear = false; }
            }
        }

        if (ImGui::CollapsingHeader("Presets##br_h4")) {
            _this->drawPresets(w, ch);
        }
        if (running) { ImGui::EndDisabled(); }

        // ---- Start / stop
        if (!running) {
            if (ImGui::Button("Start sweep##br_go", ImVec2(w, 0))) { _this->requestStart(); }
        }
        else {
            if (ImGui::Button("Stop##br_go", ImVec2(w, 0))) { _this->stopReq = true; }
            ImGui::ProgressBar(_this->progress, ImVec2(w, 0));
        }
        {
            std::lock_guard<std::mutex> lck(_this->resMtx);
            ImGui::TextWrapped("Status: %s", _this->status.c_str());
        }

        // Subtract the recorded interference on the graph (on / off)
        {
            bool have;
            {
                std::lock_guard<std::mutex> lck(_this->rfiMtx);
                have = !_this->rfi.lines.empty() || !_this->rfiProf.db10.empty();
            }
            gui::waterfall.rfiMarginDb = st.rfiMarginDb;
            gui::waterfall.setRfiProfileStrength(st.rfiStrength);
            gui::waterfall.setRfiWipe(st.rfiWipe, st.rfiWipeMarginDb);
            gui::waterfall.setScreenMargin(st.rfiScreenMarginDb);
            {
                // Two independent snapshots and one switch that subtracts whatever is recorded
                size_t swBins, swLines, scN;
                double swLo, swHi, scLo, scHi;
                int64_t swT, scT;
                float swGain, scGain;
                {
                    std::lock_guard<std::mutex> lck(_this->rfiMtx);
                    swBins = _this->rfiProf.db10.size();
                    swLines = _this->rfi.lines.size();
                    swLo = swBins ? _this->rfiProf.f0 : _this->rfi.f0;
                    swHi = swBins ? (_this->rfiProf.f0 + (_this->rfiProf.step * (double)swBins)) : _this->rfi.f1;
                    swT = _this->rfi.t;
                    swGain = _this->rfi.gain;
                    scN = _this->scr.level.size();
                    scLo = _this->scr.f0;
                    scHi = _this->scr.f0 + (_this->scr.step * (double)scN);
                    scT = _this->scr.t;
                    scGain = _this->scr.gain;
                }
                const double vc = gui::waterfall.getCenterFrequency() + gui::waterfall.getViewOffset();
                const double vLo = vc - (gui::waterfall.getViewBandwidth() / 2.0);
                const double vHi = vc + (gui::waterfall.getViewBandwidth() / 2.0);
                const float nowGain = rtlGetGain();
                auto status = [&](double lo, double hi, int64_t t, float gain) {
                    ImGui::TextWrapped("%.3f-%.3f MHz, recorded %s", lo / 1e6, hi / 1e6, fmtTime(t, "%d.%m %H:%M").c_str());
                    const double ov = std::max<double>(0.0, std::min<double>(vHi, hi) - std::max<double>(vLo, lo)) / std::max<double>(1.0, vHi - vLo);
                    if (ov >= 0.98) { ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "Covers the whole screen"); }
                    else if (ov > 0.0) { ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Covers %d%% of the screen", (int)(ov * 100.0)); }
                    else { ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Not on this screen"); }
                    if (gain >= 0.0f && nowGain >= 0.0f && fabsf(nowGain - gain) >= 0.5f) { ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "Gain changed: record again"); }
                };

                ImGui::Separator();
                ImGui::TextUnformatted("1. Screen snapshot (this tuning)");
                if (scN > 0) { status(scLo, scHi, scT, scGain); }
                else { ImGui::TextDisabled("Not recorded"); }
                char lab[96];
                if (_this->screenRecUntil > 0.0) { snprintf(lab, sizeof(lab), "Recording... %d s##br_scrrec", (int)ceil(std::max<double>(0.0, _this->screenRecUntil - ImGui::GetTime()))); }
                else { snprintf(lab, sizeof(lab), "Record the screen (5 s)##br_scrrec"); }
                if (ImGui::Button(lab, ImVec2(w, 0)) && _this->screenRecUntil <= 0.0 && !running) { _this->startScreenRecord(); }
                if (scN > 0) {
                    const bool scrOn = st.rfiScreenOn;
                    if (scrOn) { pushOnColors(); }
                    if (ImGui::Button(scrOn ? "Screen subtraction: ON##br_scron" : "Screen subtraction: OFF##br_scron", ImVec2(w, 0))) {
                        st.rfiScreenOn = !st.rfiScreenOn;
                        _this->applyRfiGraph();
                        ch = true;
                    }
                    if (scrOn) { popOnColors(); }
                    ImGui::LeftLabel("Keep above (dB)");
                    ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
                    ch |= ImGui::SliderFloat("##br_scrm", &st.rfiScreenMarginDb, 2.0f, 30.0f, "%.0f");
                    if (ImGui::Button("Delete the screen snapshot##br_scrdel", ImVec2(w, 0))) {
                        {
                            std::lock_guard<std::mutex> lck(_this->rfiMtx);
                            _this->scr = ScreenSnap();
                        }
                        _this->saveScreenSnap();
                        _this->pushRfiToWaterfall();
                        _this->applyRfiGraph();
                    }
                }

                ImGui::Separator();
                ImGui::TextUnformatted("2. Sweep snapshot (wide range)");
                if (swBins > 0 || swLines > 0) {
                    status(swLo, swHi, swT, swGain);
                    ch |= ImGui::Checkbox("Remove everything recorded##br_rfiwipe", &st.rfiWipe);
                    if (st.rfiWipe) {
                        ImGui::LeftLabel("Keep above (dB)");
                        ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
                        ch |= ImGui::SliderFloat("##br_rfiwm", &st.rfiWipeMarginDb, 3.0f, 30.0f, "%.0f");
                    }
                }
                else { ImGui::TextDisabled("Not recorded (see Interference of the phone)"); }

                ImGui::Separator();
                if (!have) { ImGui::TextDisabled("No sweep snapshot to subtract"); }
                else {
                    const bool on = st.rfiGraph;
                    if (on) { pushOnColors(); }
                    if (ImGui::Button(on ? "Sweep subtraction: ON##br_rfigraph" : "Sweep subtraction: OFF##br_rfigraph", ImVec2(w, 0))) {
                        st.rfiGraph = !st.rfiGraph;
                        _this->applyRfiGraph();
                        ch = true;
                    }
                    if (on) { popOnColors(); }
                    if (ImGui::Button("Write a subtraction report to the debug log##br_rfirep", ImVec2(w, 0))) { _this->reportDue = ImGui::GetTime() + 0.2; }
                }
                ImGui::Separator();
            }
        }

        // Display helpers: automatic Min/Max of the sliders and the useful window of the band
        {
            auto toggle = [&](const char* onText, const char* offText, bool v) -> bool {
                if (v) { pushOnColors(); }
                const bool pressed = ImGui::Button(v ? onText : offText, ImVec2(w, 0));
                if (v) { popOnColors(); }
                return pressed;
            };
            if (toggle("Auto Min/Max: ON (tap to turn off)##br_autorange", "Auto Min/Max of the FFT and waterfall##br_autorange", st.autoRangeOn)) {
                st.autoRangeOn = !st.autoRangeOn;
                ch = true;
            }
            // The "3/4" button: zooms the screen to the part of the receiver band where the readings are real
            if (toggle("Zoomed to the useful window (tap to turn off)##br_winfit", "Show only the useful window (zoom)##br_winfit", st.winFit)) {
                st.winFit = !st.winFit;
                ch = true;
            }
            {
                int lo = (int)lroundf(st.winLo * 100.0f);
                int hi = (int)lroundf(st.winHi * 100.0f);
                // [-] slider [+]
                const float sbw = ImGui::GetFrameHeight() * 1.4f;
                const float slw = w - (2.0f * (sbw + ImGui::GetStyle().ItemSpacing.x));
                auto stepped = [&](const char* id, int* v, int vmin, int vmax) {
                    bool changed = false;
                    ImGui::PushID(id);
                    if (ImGui::Button("-", ImVec2(sbw, 0)) && *v > vmin) { (*v)--; changed = true; }
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(slw);
                    changed |= ImGui::SliderInt("##v", v, vmin, vmax);
                    ImGui::SameLine();
                    if (ImGui::Button("+", ImVec2(sbw, 0)) && *v < vmax) { (*v)++; changed = true; }
                    ImGui::PopID();
                    return changed;
                };
                ImGui::TextUnformatted("Window start (0-100)");
                if (stepped("br_wlo", &lo, 0, 98)) {
                    st.winLo = (float)lo / 100.0f;
                    if (st.winHi < st.winLo + 0.02f) { st.winHi = st.winLo + 0.02f; }
                    ch = true;
                }
                ImGui::TextUnformatted("Window end (0-100)");
                if (stepped("br_whi", &hi, 2, 100)) {
                    st.winHi = (float)hi / 100.0f;
                    if (st.winLo > st.winHi - 0.02f) { st.winLo = st.winHi - 0.02f; }
                    ch = true;
                }
                const float bw3 = (w - (2.0f * ImGui::GetStyle().ItemSpacing.x)) / 3.0f;
                if (ImGui::Button("57-93##br_wp1", ImVec2(bw3, 0))) { st.winLo = 0.57f; st.winHi = 0.93f; ch = true; }
                ImGui::SameLine();
                if (ImGui::Button("70-80##br_wp2", ImVec2(bw3, 0))) { st.winLo = 0.70f; st.winHi = 0.80f; ch = true; }
                ImGui::SameLine();
                if (ImGui::Button("Full (0-100)##br_wp3", ImVec2(bw3, 0))) { st.winLo = 0.0f; st.winHi = 1.0f; ch = true; }
                ch |= ImGui::Checkbox("The sweep trusts this window too##br_winsweep", &st.winSweep);
                ImGui::TextWrapped("The axis of the whole receiver band: 0 is its left edge (the lowest frequency), 100 the right edge. Zooming only changes what is shown: everything else is still received and processed. A sweep normally trusts 10..90 of every capture; with the box ticked it trusts only this window (many more steps).");
            }
            if (ImGui::CollapsingHeader("Display helpers##br_hdh")) {
                ImGui::LeftLabel("Auto span min (dB)");
                ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
                ch |= ImGui::SliderFloat("##br_aspan", &st.autoRangeSpan, 15.0f, 60.0f, "%.0f");
                ImGui::TextWrapped("Auto Min/Max keeps the noise floor at the bottom and the strongest peaks near the top of what is on the screen.");
            }
            _this->applyViewHelpers();
        }

        _this->drawAskPopup();
        _this->drawDebugPanel(w);

        if (ch) { _this->saveCurrent(); }

        ImGui::Checkbox("Detached window##br_detach", &_this->detached);
        if (_this->detached) {
            ImGui::SetNextWindowSize(ImVec2(400.0f * style::uiScale, 440.0f * style::uiScale), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Top signals##band_ranker_window", &_this->detached)) {
                _this->drawResults(ImGui::GetContentRegionAvail().x);
            }
            ImGui::End();
        }
        else {
            _this->drawResults(w);
        }
    }

    void drawAskPopup() {
        if (openAsk) {
            ImGui::OpenPopup("Direct sampling##br_popup");
            openAsk = false;
        }
        if (ImGui::BeginPopupModal("Direct sampling##br_popup", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 22.0f);
            if (ask == ASK_ENABLE) {
                ImGui::TextWrapped("The range starts below 24 MHz. The RTL-SDR tuner cannot receive there, Direct Sampling must be ON. Switch it on now?");
            }
            else if (ask == ASK_V4) {
                ImGui::TextWrapped("Direct Sampling is ON, but your RTL-SDR Blog V4 has a built-in upconverter and Direct Sampling bypasses it. Switch it off now?");
            }
            else if (ask == ASK_DISABLE) {
                ImGui::TextWrapped("The range is above 24 MHz, but Direct Sampling is ON. Switch it off now?");
            }
            else {
                ImGui::TextWrapped("The range crosses 24 MHz. Switch Direct Sampling automatically for every step (on below 24 MHz, off above) and restore it afterwards?");
            }
            ImGui::PopTextWrapPos();
            if (ImGui::Button("Yes##br_yes")) {
                if (ask == ASK_ENABLE) { rtlSetDS(st.dsBranch); }
                else if (ask == ASK_DISABLE || ask == ASK_V4) { rtlSetDS(0); }
                else { perStepDS = true; }
                ask = ASK_NONE;
                ImGui::CloseCurrentPopup();
                beginSweep();
            }
            ImGui::SameLine();
            if (ImGui::Button("No, continue##br_no")) {
                ask = ASK_NONE;
                ImGui::CloseCurrentPopup();
                beginSweep();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel##br_cancel")) {
                ask = ASK_NONE;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    void drawPresets(float w, bool& ch) {
        const char* cur = (presetId >= 0 && presetId < (int)presetNames.size()) ? presetNames[(size_t)presetId].c_str() : "(none)";
        ImGui::SetNextItemWidth(w);
        if (ImGui::BeginCombo("##br_preset", cur)) {
            for (int i = 0; i < (int)presetNames.size(); i++) {
                if (ImGui::Selectable(presetNames[(size_t)i].c_str(), i == presetId)) {
                    presetId = i;
                    loadPreset(presetNames[(size_t)i]);
                    strncpy(presetNameBuf, presetNames[(size_t)i].c_str(), sizeof(presetNameBuf) - 1);
                    ch = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("##br_pname", presetNameBuf, sizeof(presetNameBuf));
        if (ImGui::Button("Save##br_psave", ImVec2(w * 0.48f, 0))) {
            std::string n = presetNameBuf;
            while (!n.empty() && n.back() == ' ') { n.pop_back(); }
            if (n.empty()) { n = "Preset " + std::to_string(presetNames.size() + 1); }
            savePreset(n);
        }
        ImGui::SameLine();
        if (ImGui::Button("Delete##br_pdel", ImVec2(w * 0.48f, 0))) {
            if (presetId >= 0 && presetId < (int)presetNames.size()) { deletePreset(presetNames[(size_t)presetId]); }
        }
    }

    // ------------------------------------------------------------- results
    struct Row {
        int rank = 0;        // 0 = not in the current top list (gone)
        double freq = 0.0;
        float level = 0.0f;
        float snr = 0.0f;
        float delta = 0.0f;  // change against the older sweep
        int status = 3;      // 0 matched, 1 new, 2 gone, 3 no baseline
        int seen = 0;
        int covered = 0;
        float sd = 0.0f;
    };

    static ImVec4 colUp() { return ImVec4(0.35f, 1.0f, 0.35f, 1.0f); }
    static ImVec4 colDown() { return ImVec4(1.0f, 0.45f, 0.40f, 1.0f); }
    static ImVec4 colSame() { return ImVec4(0.45f, 0.85f, 1.0f, 1.0f); }
    static ImVec4 colNew() { return ImVec4(1.0f, 0.85f, 0.2f, 1.0f); }
    static ImVec4 colGone() { return ImVec4(1.0f, 0.6f, 0.2f, 1.0f); }

    static ImVec4 statusColor(const Row& r) {
        if (r.status == 1) { return colNew(); }
        if (r.status == 2) { return colGone(); }
        if (r.status == 0) {
            if (r.delta >= 1.0f) { return colUp(); }
            if (r.delta <= -1.0f) { return colDown(); }
            return colSame();
        }
        return ImGui::GetStyleColorVec4(ImGuiCol_Text);
    }

    static void drawLegend() {
        ImGui::TextUnformatted("Colors = change since the older pass:");
        ImGui::TextColored(colUp(), "stronger");
        ImGui::SameLine();
        ImGui::TextColored(colDown(), "weaker");
        ImGui::SameLine();
        ImGui::TextColored(colSame(), "same (+-1 dB)");
        ImGui::TextColored(colNew(), "new");
        ImGui::SameLine();
        ImGui::TextColored(colGone(), "gone");
    }

    // Order of the rows after the user tapped a column header (no tap / third tap = the original strength order)
    template <class KeyFn>
    static std::vector<int> sortedOrder(int n, KeyFn key) {
        std::vector<int> order((size_t)n);
        std::iota(order.begin(), order.end(), 0);
        int col = -1;
        bool asc = true;
        if (ImGuiTableSortSpecs* sp = ImGui::TableGetSortSpecs()) {
            if (sp->SpecsCount > 0) {
                col = (int)sp->Specs[0].ColumnUserID;
                asc = (sp->Specs[0].SortDirection == ImGuiSortDirection_Ascending);
            }
        }
        if (col >= 0) {
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
                const double ka = key(a, col), kb = key(b, col);
                return asc ? (ka < kb) : (ka > kb);
            });
        }
        return order;
    }

    // kind 0 = last sweep (# freq level snr change), 1 = stable (# freq seen level snr), 2 = compare (# freq level change)
    void drawTable(const char* id, const std::vector<Row>& rows, int kind) {
        const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate;
        if (!ImGui::BeginTable(id, (kind == 2) ? 4 : 5, flags)) { return; }
        // The user id of a column tells the sort which value to use: 0 rank, 1 frequency, 2 level, 3 snr, 4 change, 5 seen
        ImGui::TableSetupColumn("#", 0, 0.0f, 0);
        ImGui::TableSetupColumn("Frequency", 0, 0.0f, 1);
        if (kind == 1) {
            ImGui::TableSetupColumn("Seen", 0, 0.0f, 5);
            ImGui::TableSetupColumn("Level", 0, 0.0f, 2);
            ImGui::TableSetupColumn("SNR", 0, 0.0f, 3);
        }
        else if (kind == 0) {
            ImGui::TableSetupColumn("Level", 0, 0.0f, 2);
            ImGui::TableSetupColumn("SNR", 0, 0.0f, 3);
            ImGui::TableSetupColumn("Change", 0, 0.0f, 4);
        }
        else {
            ImGui::TableSetupColumn("Level", 0, 0.0f, 2);
            ImGui::TableSetupColumn("Change", 0, 0.0f, 4);
        }
        ImGui::TableHeadersRow();

        auto key = [&rows](int i, int col) -> double {
            const Row& r = rows[(size_t)i];
            switch (col) {
            case 0: return (r.rank > 0) ? (double)r.rank : 1e9;
            case 1: return r.freq;
            case 2: return r.level;
            case 3: return r.snr;
            case 4: return (r.status == 1) ? 500.0 : (r.status == 2) ? -500.0 : (r.status == 3) ? -600.0 : (double)r.delta;
            default: return (r.covered > 0) ? ((double)r.seen / (double)r.covered) + ((double)r.covered * 1e-6) : 0.0;
            }
        };
        const std::vector<int> order = sortedOrder((int)rows.size(), key);

        for (int oi : order) {
            const Row& r = rows[(size_t)oi];
            ImGui::TableNextRow();
            int ci = 0;
            ImGui::TableSetColumnIndex(ci++);
            char lbl[48];
            if (r.rank > 0) { snprintf(lbl, sizeof(lbl), "%d##%s%d", r.rank, id, oi); }
            else { snprintf(lbl, sizeof(lbl), "gone##%s%d", id, oi); }
            if (ImGui::Selectable(lbl, false, ImGuiSelectableFlags_SpanAllColumns) && !running) { tuneFromList(r.freq, r.level); }
            ImGui::TableSetColumnIndex(ci++);
            if (kind != 1 && r.status != 3) { ImGui::TextColored(statusColor(r), "%.4f MHz", r.freq / 1e6); }
            else { ImGui::Text("%.4f MHz", r.freq / 1e6); }
            if (kind == 1) {
                ImGui::TableSetColumnIndex(ci++);
                ImGui::Text("%d/%d", r.seen, r.covered);
                ImGui::TableSetColumnIndex(ci++);
                // Spread between passes: small = a steady signal
                const ImVec4 c = (r.sd <= 2.0f) ? colUp() : (r.sd >= 5.0f) ? colDown() : ImGui::GetStyleColorVec4(ImGuiCol_Text);
                ImGui::TextColored(c, "%.1f +-%.1f", r.level, r.sd);
                ImGui::TableSetColumnIndex(ci++);
                ImGui::Text("%.1f", r.snr);
            }
            else {
                ImGui::TableSetColumnIndex(ci++);
                ImGui::Text("%.1f dB", r.level);
                if (kind == 0) {
                    ImGui::TableSetColumnIndex(ci++);
                    ImGui::Text("%.1f", r.snr);
                }
                ImGui::TableSetColumnIndex(ci++);
                if (r.status == 3) { ImGui::TextUnformatted("-"); }
                else if (r.status == 1) { ImGui::TextColored(statusColor(r), "new"); }
                else if (r.status == 2) { ImGui::TextColored(statusColor(r), "gone"); }
                else { ImGui::TextColored(statusColor(r), "%+.1f", r.delta); }
            }
        }
        ImGui::EndTable();
    }

    // Tune to a signal of the list (and, with the debug log on, check one second later what the receiver really sees there)
    void tuneFromList(double freq, float listLevel) {
        if (debugOn) {
            double off = 0.0;
            auto it = gui::waterfall.vfos.find(gui::waterfall.selectedVFO);
            if (it != gui::waterfall.vfos.end()) { off = it->second->generalOffset; }
            dbg("TAP target %.0f Hz | before: center %.0f Hz, VFO offset %.0f Hz", freq, gui::waterfall.getCenterFrequency(), off);
        }
        tuner::normalTuning(gui::waterfall.selectedVFO, freq);
        // Live check: a moment later look at what the receiver really sees there and put the VFO on the real peak
        snapState = 1;
        snapTarget = freq;
        snapListLevel = listLevel;
        snapStart = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
        snapHaveBase = false;
        snapLines = 0;
        snapMsg = "Checking the live spectrum...";
        snapOk = true;
        if (debugOn) {
            double off = 0.0;
            auto it = gui::waterfall.vfos.find(gui::waterfall.selectedVFO);
            if (it != gui::waterfall.vfos.end()) { off = it->second->generalOffset; }
            dbg("TAP after normalTuning: center %.0f Hz, VFO offset %.0f Hz, VFO %.0f Hz", gui::waterfall.getCenterFrequency(), off, gui::waterfall.getCenterFrequency() + off);
            pendingCheck = true;
            pendingCheckFreq = freq;
            pendingCheckAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        }
    }

    // After a tap on a list entry: averages ~8 FFT lines around the target, and if a real peak is there (clearly above what noise
    // alone could produce) moves the VFO exactly onto it. Otherwise says that nothing is there right now.
    void tickSnap() {
        if (snapState == 0) { return; }
        const auto now = std::chrono::steady_clock::now();
        if (now < snapStart) { return; }
        if (running) { snapState = 0; return; }
        if (now > snapStart + std::chrono::milliseconds(4000)) {
            snapState = 0;
            snapOk = false;
            snapMsg = "Live check: no data from the receiver (is it running?)";
            return;
        }
        int size = 0;
        double cf = 0.0, bw = 0.0;
        uint64_t serial = 0;
        const float* raw = gui::waterfall.acquireLatestRawFFT(size, cf, bw, serial);
        if (raw == NULL) { return; }
        bool finished = false;
        if (!snapHaveBase) {
            snapHaveBase = true;
            snapLastSerial = serial;
        }
        else if (serial != snapLastSerial && size >= 64 && bw > 0.0) {
            snapLastSerial = serial;
            const double binHz = bw / (double)size;
            const double mid = (double)size / 2.0;
            if (snapLines == 0) {
                snapCf = cf;
                snapBinHz = binHz;
                snapSize = size;
                snapKLo = std::clamp<long>((long)floor(mid + ((snapTarget - 15000.0 - cf) / binHz)), 1, size - 2);
                snapKHi = std::clamp<long>((long)ceil(mid + ((snapTarget + 15000.0 - cf) / binHz)), 1, size - 2);
                snapAcc.assign((size_t)std::max<long>(0, snapKHi - snapKLo + 1), 0.0f);
            }
            if (size == snapSize && fabs(cf - snapCf) < 1.0 && snapKHi - snapKLo > 16) {
                for (long k = snapKLo; k <= snapKHi; k++) { snapAcc[(size_t)(k - snapKLo)] += raw[k]; }
                snapLines++;
            }
            if (snapLines >= 8) { finished = true; }
        }
        gui::waterfall.releaseLatestRawFFT();
        if (!finished) { return; }
        snapState = 0;

        for (float& v : snapAcc) { v /= (float)snapLines; }
        const double mid = (double)snapSize / 2.0;
        auto freqOf = [&](long k) { return snapCf + (((double)k - mid) * snapBinHz); };
        std::vector<float> tmp;
        for (long k = snapKLo; k <= snapKHi; k++) {
            if (fabs(freqOf(k) - snapTarget) > 3000.0) { tmp.push_back(snapAcc[(size_t)(k - snapKLo)]); }
        }
        if (tmp.size() < 16) { snapMsg = "Live check: not enough data"; snapOk = false; return; }
        std::nth_element(tmp.begin(), tmp.begin() + (long)(tmp.size() / 2), tmp.end());
        const float floorDb = tmp[tmp.size() / 2];
        long k0 = -1;
        float best = -1000.0f;
        for (long k = snapKLo + 1; k < snapKHi; k++) {
            if (fabs(freqOf(k) - snapTarget) <= 6000.0 && snapAcc[(size_t)(k - snapKLo)] > best) { best = snapAcc[(size_t)(k - snapKLo)]; k0 = k; }
        }
        if (k0 < 0) { snapMsg = "Live check: no data around this frequency"; snapOk = false; return; }
        const float ya = snapAcc[(size_t)(k0 - 1 - snapKLo)], yb = snapAcc[(size_t)(k0 - snapKLo)], yc = snapAcc[(size_t)(k0 + 1 - snapKLo)];
        double delta = 0.0;
        float level = yb;
        const float denom = ya - (2.0f * yb) + yc;
        if (yb >= ya && yb >= yc && denom < -1e-6f) {
            delta = std::clamp<double>(0.5 * (double)(ya - yc) / (double)denom, -0.5, 0.5);
            level = yb - (0.25f * (ya - yc) * (float)delta);
        }
        const double fr = freqOf(k0) + (delta * snapBinHz);
        const float snr = level - floorDb;
        const double bins = std::max<double>(2.0, 12000.0 / snapBinHz);
        const float thr = (float)(3.0 + ((5.57 / sqrt((double)snapLines)) * sqrt(2.0 * log(bins))));
        char buf[300];
        if (snr >= thr) {
            if (fabs(fr - snapTarget) > 120.0) { tuner::normalTuning(gui::waterfall.selectedVFO, fr); }
            snprintf(buf, sizeof(buf), "Live check OK: signal at %.5f MHz, %.1f dB (SNR %.1f). The list said %.1f dB.", fr / 1e6, level, snr, snapListLevel);
            snapOk = true;
        }
        else {
            snprintf(buf, sizeof(buf), "Live check: no stable signal at %.4f MHz right now (SNR %.1f, a real signal needs %.1f). The list said %.1f dB: it may be interference or a fading station.",
                     snapTarget / 1e6, snr, thr, snapListLevel);
            snapOk = false;
        }
        snapMsg = buf;
        dbg("%s", buf);
        logDisplayCheck(snr >= thr ? fr : snapTarget);
    }

    // Debug: writes down what the SCREEN shows, so that the grid, the red VFO line and the drawn trace can be compared:
    // the frequency span of the plot, the x position of the VFO line, where `target` should be on screen, and where the
    // strongest point of the drawn trace near `target` really is.
    void logDisplayCheck(double target) {
        if (!debugOn) { return; }
        const double vbw = gui::waterfall.getViewBandwidth();
        const double voff = gui::waterfall.getViewOffset();
        const double ctr = gui::waterfall.getCenterFrequency();
        if (vbw <= 0.0) { return; }
        const double lowerF = ctr + voff - (vbw / 2.0);
        const double upperF = ctr + voff + (vbw / 2.0);
        const float x0 = gui::waterfall.fftAreaMin.x;
        const float x1 = gui::waterfall.fftAreaMax.x;
        const double plotW = (double)(x1 - x0);
        double vfoX = -1.0, vfoOff = 0.0;
        auto it = gui::waterfall.vfos.find(gui::waterfall.selectedVFO);
        if (it != gui::waterfall.vfos.end()) {
            vfoX = it->second->lineMin.x;
            vfoOff = it->second->generalOffset;
        }
        const double expectedX = x0 + (((target - lowerF) / vbw) * plotW);
        dbg("DISPLAY view %.0f .. %.0f Hz (span %.0f, view offset %.0f, center %.0f) | plot x %.1f .. %.1f | VFO %.0f Hz line x %.1f | target %.0f Hz should be at x %.1f",
            lowerF, upperF, vbw, voff, ctr, x0, x1, ctr + vfoOff, vfoX, target, expectedX);
        int w = 0;
        float* tr = gui::waterfall.acquireLatestFFT(w);
        if (tr != NULL && w > 8) {
            const double pxHz = vbw / (double)w;
            const int pa = std::clamp<int>((int)floor((target - 5000.0 - lowerF) / pxHz), 0, w - 1);
            const int pb = std::clamp<int>((int)ceil((target + 5000.0 - lowerF) / pxHz), 0, w - 1);
            int pm = pa;
            for (int i = pa; i <= pb; i++) { if (tr[i] > tr[pm]) { pm = i; } }
            const double fm = lowerF + (((double)pm + 0.5) * pxHz);
            const double xm = x0 + (double)pm + 0.5;
            dbg("DISPLAY trace (%d px, %.1f Hz/px): strongest point within +-5 kHz of the target is pixel %d = %.0f Hz, %.1f dB, drawn at x %.1f (VFO line x %.1f, difference %.1f px)",
                w, pxHz, pm, fm, tr[pm], xm, vfoX, xm - vfoX);
        }
        if (tr != NULL) { gui::waterfall.releaseLatestFFT(); } // acquireLatestFFT keeps the lock only when it returns data
    }

    // Debug only: 1.5 s after a tap, measure what the live spectrum shows at the target frequency
    void tickTapCheck() {
        if (!pendingCheck || !debugOn || std::chrono::steady_clock::now() < pendingCheckAt) { return; }
        pendingCheck = false;
        int size = 0;
        double cf = 0.0, bw = 0.0;
        uint64_t serial = 0;
        const float* raw = gui::waterfall.acquireLatestRawFFT(size, cf, bw, serial);
        if (raw == NULL) { dbg("TAP CHECK: no raw FFT data"); return; }
        std::string out;
        {
            const double binHz = bw / (double)size;
            const double mid = (double)size / 2.0;
            auto idx = [&](double f) { return std::clamp<long>((long)lrint(mid + ((f - cf) / binHz)), 1, size - 2); };
            const double t = pendingCheckFreq;
            const long a = idx(t - 5000.0), b = idx(t + 5000.0);
            long kp = a;
            for (long k = a; k <= b; k++) { if (raw[k] > raw[kp]) { kp = k; } }
            std::vector<float> win;
            for (long k = idx(t - 100000.0); k <= idx(t + 100000.0); k++) {
                if (fabs(cf + (((double)k - mid) * binHz) - t) > 10000.0) { win.push_back(raw[k]); }
            }
            float fl = -1000.0f;
            if (win.size() > 8) {
                std::nth_element(win.begin(), win.begin() + (long)(win.size() / 2), win.end());
                fl = win[win.size() / 2];
            }
            long ks = (long)(size / 10);
            for (long k = size / 10; k < size - (size / 10); k++) {
                if (labs(k - (long)mid) > 600 && raw[k] > raw[ks]) { ks = k; }
            }
            char buf[400];
            snprintf(buf, sizeof(buf),
                     "TAP CHECK target %.0f Hz | raw center %.0f Hz BW %.0f | peak within +-5 kHz: %.0f Hz %.1f dB (floor %.1f, snr %.1f) | strongest in view: %.0f Hz %.1f dB",
                     t, cf, bw, cf + (((double)kp - mid) * binHz), raw[kp], fl, raw[kp] - fl, cf + (((double)ks - mid) * binHz), raw[ks]);
            out = buf;
        }
        gui::waterfall.releaseLatestRawFFT();
        dbg("%s", out.c_str());
        logDisplayCheck(pendingCheckFreq);
    }

    void drawResults(float width) {
        std::vector<Peak> res;
        std::vector<float> plot;
        int64_t lastT;
        {
            std::lock_guard<std::mutex> lck(resMtx);
            res = results;
            plot = plotData;
            lastT = lastRunTime;
        }

        if (!plot.empty()) {
            ImGui::PlotLines("##br_plot", plot.data(), (int)plot.size(), 0, NULL, FLT_MAX, FLT_MAX, ImVec2(width, 60.0f * style::uiScale));
        }

        if (ImGui::BeginTabBar("##br_tabs")) {
            if (ImGui::BeginTabItem("Last sweep##br_t1")) {
                drawLastTab(width, res, lastT);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Stable##br_t2")) {
                drawStableTab(width);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Compare##br_t3")) {
                drawHistoryTab(width);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        if (!snapMsg.empty()) { ImGui::TextColored(snapOk ? colUp() : colGone(), "%s", snapMsg.c_str()); }
        if (!exportMsg.empty()) { ImGui::TextWrapped("%s", exportMsg.c_str()); }
    }

    void drawLastTab(float width, const std::vector<Peak>& res, int64_t lastT) {
        ImGui::TextWrapped("The latest pass, strongest first. Tap a row to tune. Tap a column title to sort (tap # to return to the strength order).");
        if (res.empty()) {
            ImGui::TextUnformatted("No results yet.");
            return;
        }

        // Compare with the previous saved pass
        std::vector<Row> rows;
        for (size_t i = 0; i < res.size(); i++) {
            Row r;
            r.rank = (int)i + 1;
            r.freq = res[i].freq;
            r.level = res[i].level;
            r.snr = res[i].snr;
            rows.push_back(r);
        }
        int gone = 0;
        bool haveB = false;
        {
            Run a, b;
            {
                std::lock_guard<std::mutex> lck(histMtx);
                const size_t n = history.size();
                if (n >= 2 && history[n - 1].t == lastT) {
                    a = history[n - 1];
                    b = history[n - 2];
                    haveB = true;
                }
            }
            if (haveB) {
                std::vector<CmpRow> cmp;
                float avg = 0.0f;
                int common = 0;
                compareRuns(a, b, st.minSepHz, (int)res.size(), cmp, avg, common);
                for (size_t i = 0; i < cmp.size(); i++) {
                    if (cmp[i].status == 2) { gone++; continue; }
                    if (i < rows.size()) {
                        rows[i].status = cmp[i].status;
                        rows[i].delta = cmp[i].delta;
                    }
                }
                if (common > 0) {
                    ImGui::TextColored(avg >= 0.0f ? colUp() : colDown(), "Average change vs the previous pass: %+.1f dB (%d common)", avg, common);
                }
            }
        }
        if (haveB) {
            drawLegend();
            if (gone > 0) { ImGui::TextColored(colGone(), "%d signal(s) of the previous pass are gone, see the Compare tab", gone); }
        }
        else {
            ImGui::TextUnformatted("Change column: needs at least two saved passes.");
        }

        if (ImGui::Button("Copy##br_copy", ImVec2(width * 0.48f, 0))) { ImGui::SetClipboardText(csvLast(res, lastT).c_str()); }
        ImGui::SameLine();
        if (ImGui::Button("Export CSV##br_exp1", ImVec2(width * 0.48f, 0))) {
            exportMsg = writeExport("band_ranker_last_" + fmtTime(lastT, "%Y%m%d_%H%M%S") + ".csv", csvLast(res, lastT));
        }
        drawTable("##br_tl", rows, 0);
    }

    // Pages through the saved sweeps (newest first) and compares the shown one with an older one
    void drawHistoryTab(float width) {
        ImGui::TextWrapped("Browse the saved passes with Newer/Older and compare each with an older pass. Colors show what changed.");
        Run a, b;
        bool haveA = false, haveB = false;
        int n = 0;
        {
            std::lock_guard<std::mutex> lck(histMtx);
            n = (int)history.size();
            histIdx = std::clamp<int>(histIdx, 0, std::max<int>(0, n - 1));
            if (n > 0) {
                a = history[(size_t)(n - 1 - histIdx)];
                haveA = true;
                const int bi = histIdx + cmpBack;
                if (cmpBack > 0 && bi < n) { b = history[(size_t)(n - 1 - bi)]; haveB = true; }
            }
        }
        if (!haveA) {
            ImGui::TextWrapped("No saved passes yet. Every finished pass is saved automatically (see Repeat and history).");
            return;
        }

        if (ImGui::Button("< Newer##br_hn", ImVec2(width * 0.32f, 0))) { histIdx = std::max<int>(0, histIdx - 1); }
        ImGui::SameLine();
        if (ImGui::Button("Older >##br_ho", ImVec2(width * 0.32f, 0))) { histIdx = std::min<int>(n - 1, histIdx + 1); }
        ImGui::SameLine();
        ImGui::Text("%d / %d", histIdx + 1, n);

        static const char* dsName[] = { "off", "I", "Q" };
        ImGui::TextWrapped("%s, %.3f-%.3f MHz, Direct Sampling: %s", fmtTime(a.t, "%Y-%m-%d %H:%M").c_str(), a.f0 / 1e6, a.f1 / 1e6, dsName[std::clamp<int>(a.ds, 0, 2)]);
        if (a.gain >= 0.0f) { ImGui::Text("Gain: %.1f dB", a.gain); }

        ImGui::LeftLabel("Compare with");
        ImGui::SetNextItemWidth(width - ImGui::GetCursorPosX());
        ImGui::Combo("##br_cmp", &cmpBack, "Nothing\0" "1 pass older\0" "2 passes older\0" "3 passes older\0");

        std::vector<CmpRow> cmp;
        std::vector<Row> rows;
        float avg = 0.0f;
        int common = 0;
        if (haveB) {
            compareRuns(a, b, st.minSepHz, st.topN, cmp, avg, common);
            ImGui::TextWrapped("Older pass: %s", fmtTime(b.t, "%Y-%m-%d %H:%M").c_str());
            if (a.ds != b.ds) {
                ImGui::TextColored(colNew(), "Direct Sampling differed, levels are not comparable.");
            }
            if (a.gain >= 0.0f && b.gain >= 0.0f && fabsf(a.gain - b.gain) > 1.0f) {
                ImGui::TextColored(colNew(), "Gain differed (%.1f vs %.1f dB), levels are not comparable.", a.gain, b.gain);
            }
            if (common > 0) {
                ImGui::TextColored(avg >= 0.0f ? colUp() : colDown(), "Average change: %+.1f dB over %d common signals", avg, common);
            }
            else {
                ImGui::TextUnformatted("No common signals with the older pass.");
            }
            drawLegend();
            int rank = 0;
            for (const CmpRow& c : cmp) {
                Row r;
                r.rank = (c.status == 2) ? 0 : ++rank;
                r.freq = c.freq;
                r.level = c.level;
                r.delta = c.delta;
                r.status = c.status;
                rows.push_back(r);
            }
        }
        else {
            for (size_t i = 0; i < a.peaks.size() && (int)i < st.topN; i++) {
                Row r;
                r.rank = (int)i + 1;
                r.freq = a.peaks[i].freq;
                r.level = a.peaks[i].level;
                r.snr = a.peaks[i].snr;
                rows.push_back(r);
            }
        }

        if (ImGui::Button("Export CSV##br_exp3", ImVec2(width, 0))) {
            exportMsg = writeExport("band_ranker_history_" + fmtTime(a.t, "%Y%m%d_%H%M%S") + ".csv", csvCompare(cmp, a.t, haveB ? b.t : 0));
        }
        drawTable("##br_tc", rows, 2);
    }

    static std::string csvCompare(const std::vector<CmpRow>& rows, int64_t t, int64_t baseT) {
        static const char* statusName[] = { "matched", "new", "gone", "no_baseline" };
        std::string s = "frequency_hz,level_db,change_db,status,time,baseline_time\n";
        char line[240];
        const std::string ts = fmtTime(t, "%Y-%m-%d %H:%M:%S");
        const std::string bs = baseT ? fmtTime(baseT, "%Y-%m-%d %H:%M:%S") : std::string("");
        for (const CmpRow& r : rows) {
            snprintf(line, sizeof(line), "%.0f,%.2f,%.2f,%s,%s,%s\n", r.freq, r.level, r.delta, statusName[std::clamp<int>(r.status, 0, 3)], ts.c_str(), bs.c_str());
            s += line;
        }
        return s;
    }

    void drawStableTab(float width) {
        ImGui::TextWrapped("Signals that keep coming back. Seen 3/4 = found in 3 of the 4 saved passes that covered this frequency. Level +-x = how much the level varies between passes (green = steady).");
        // Recompute only when something relevant changed (never every frame)
        const std::array<double, 8> key = { st.startFreq, st.stopFreq, (double)st.stableDays, (double)st.stableMinPresence,
                                            st.stableRankBySnr ? 1.0 : 0.0, (double)st.topN, st.minSepHz, (double)histVersion };
        if (key != stableKey) {
            stableKey = key;
            std::lock_guard<std::mutex> lck(histMtx);
            stable = computeStable(history, (int64_t)time(NULL), st.stableDays, st.minSepHz, (double)st.stableMinPresence / 100.0,
                                   st.stableRankBySnr, st.topN, st.startFreq, st.stopFreq);
        }
        if (stable.empty()) {
            ImGui::TextWrapped("Nothing stable yet. It needs at least 2 saved passes of this range, and a signal must be seen in at least %d%% of them.", st.stableMinPresence);
            return;
        }
        if (ImGui::Button("Copy##br_copy2", ImVec2(width * 0.48f, 0))) { ImGui::SetClipboardText(csvStable(stable).c_str()); }
        ImGui::SameLine();
        if (ImGui::Button("Export CSV##br_exp2", ImVec2(width * 0.48f, 0))) {
            exportMsg = writeExport("band_ranker_stable_" + fmtTime((int64_t)time(NULL), "%Y%m%d_%H%M%S") + ".csv", csvStable(stable));
        }
        std::vector<Row> rows;
        for (size_t i = 0; i < stable.size(); i++) {
            Row r;
            r.rank = (int)i + 1;
            r.freq = stable[i].freq;
            r.level = stable[i].medLevel;
            r.snr = stable[i].medSnr;
            r.seen = stable[i].present;
            r.covered = stable[i].covered;
            r.sd = stable[i].sdLevel;
            rows.push_back(r);
        }
        drawTable("##br_ts", rows, 1);
    }

    // ----------------------------------------------------- verification pass
    // Measures the stretch of spectrum around `target` in a fresh capture tuned so that the target is 0.2-0.3 of the bandwidth
    // away from the center (far from the DC spike). Returns the refined frequency, the level and the SNR over the local floor.
    bool measurePeakAt(double c, double target, double cellHz, double& fOut, float& lvOut, float& snrOut, float& thrOut) {
        const double span = 150000.0;
        std::vector<float> acc;
        int lines = 0;
        bool haveBase = false;
        uint64_t baseSerial = 0, lastSerial = 0;
        long kLo = 0, kHi = -1;
        double cfUsed = 0.0, bhz = 1.0;
        int sizeUsed = 0;
        const auto t0 = std::chrono::steady_clock::now();
        while (!stopReq && lines < 12) {
            int size = 0;
            double cf = 0.0, bw = 0.0;
            uint64_t serial = 0;
            const float* raw = gui::waterfall.acquireLatestRawFFT(size, cf, bw, serial);
            if (raw != NULL) {
                if (!haveBase) { haveBase = true; baseSerial = serial; lastSerial = serial; }
                if (serial != lastSerial && serial >= baseSerial + 2 && size >= 64 && bw > 0.0 && fabs(cf - c) < 1.0) {
                    lastSerial = serial;
                    const double binHz = bw / (double)size;
                    const double mid = (double)size / 2.0;
                    if (lines == 0) {
                        kLo = std::clamp<long>((long)floor(mid + ((target - span - cf) / binHz)), 1, size - 2);
                        kHi = std::clamp<long>((long)ceil(mid + ((target + span - cf) / binHz)), 1, size - 2);
                        acc.assign((size_t)std::max<long>(0, kHi - kLo + 1), 0.0f);
                        cfUsed = cf;
                        bhz = binHz;
                        sizeUsed = size;
                    }
                    if (size == sizeUsed && kHi - kLo > 8) {
                        for (long k = kLo; k <= kHi; k++) { acc[(size_t)(k - kLo)] += raw[k]; }
                        lines++;
                    }
                }
                else if (serial != lastSerial) {
                    lastSerial = serial;
                }
                gui::waterfall.releaseLatestRawFFT();
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (elapsed > 6000) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (lines < 4 || kHi - kLo <= 8) { return false; }
        for (float& v : acc) { v /= (float)lines; }
        const double mid = (double)sizeUsed / 2.0;
        auto freqOf = [&](long k) { return cfUsed + (((double)k - mid) * bhz); };

        std::vector<float> tmp;
        for (long k = kLo; k <= kHi; k++) {
            if (fabs(freqOf(k) - target) > 10000.0) { tmp.push_back(acc[(size_t)(k - kLo)]); }
        }
        if (tmp.size() < 16) { return false; }
        std::nth_element(tmp.begin(), tmp.begin() + (long)(tmp.size() / 2), tmp.end());
        const float floorDb = tmp[tmp.size() / 2];

        const double win = std::max<double>(3000.0, 2.0 * cellHz);
        long k0 = -1;
        float best = -1000.0f;
        for (long k = kLo + 1; k < kHi; k++) {
            if (fabs(freqOf(k) - target) <= win && acc[(size_t)(k - kLo)] > best) { best = acc[(size_t)(k - kLo)]; k0 = k; }
        }
        if (k0 < 0) { return false; }
        const float ya = acc[(size_t)(k0 - 1 - kLo)];
        const float yb = acc[(size_t)(k0 - kLo)];
        const float yc = acc[(size_t)(k0 + 1 - kLo)];
        double delta = 0.0;
        float level = yb;
        const float denom = ya - (2.0f * yb) + yc;
        if (yb >= ya && yb >= yc && denom < -1e-6f) {
            delta = std::clamp<double>(0.5 * (double)(ya - yc) / (double)denom, -0.5, 0.5);
            level = yb - (0.25f * (ya - yc) * (float)delta);
        }
        fOut = freqOf(k0) + (delta * bhz);
        lvOut = level;
        snrOut = level - floorDb;
        // How high can pure noise get? The average of `lines` lines (in dB) has a spread of 5.6/sqrt(lines) dB per bin, and the
        // strongest of the ~2*win/binHz bins in the search window sits about sqrt(2 ln M) spreads above the median.
        // A signal has to stand clearly above that, otherwise it is just the largest noise spike in the window.
        const double bins = std::max<double>(2.0, (2.0 * win) / bhz);
        thrOut = (float)(3.0 + ((5.57 / sqrt((double)lines)) * sqrt(2.0 * log(bins))));
        dbg("  capture center %.0f: peak %.1f Hz, %.1f dB, snr %.1f (needs %.1f), %d lines", c, fOut, lvOut, snrOut, thrOut, lines);
        return true;
    }

    // Every candidate is measured again at two different tuning offsets. A real signal shows up in both at the same
    // frequency; spurs, images and peaks placed wrongly by the stitching do not. The frequency is refined to the real peak.
    std::vector<Peak> verifyPeaks(const std::vector<Peak>& cands, double BW, const Settings& S, bool rtl, int kind) {
        std::vector<Peak> out;
        const double cellHz = (double)resHz(S.resId);
        const float minSnr = S.minSnrDb;
        dbg("VERIFY %d candidates (min snr %.1f)", (int)cands.size(), minSnr);
        for (size_t i = 0; i < cands.size() && (int)out.size() < std::max<int>(2 * S.topN, 20) && !stopReq; i++) {
            const Peak& cd = cands[i];
            char msg[96];
            snprintf(msg, sizeof(msg), "Verifying %d/%d: %.4f MHz", (int)i + 1, (int)cands.size(), cd.freq / 1e6);
            setStatus(msg);
            progress = (float)i / (float)cands.size();

            const double centers[2] = { cd.freq + (0.2 * BW), (cd.freq - (0.2 * BW) >= 100000.0) ? (cd.freq - (0.2 * BW)) : (cd.freq + (0.32 * BW)) };
            double fs[2] = { 0.0, 0.0 };
            float lv[2] = { 0.0f, 0.0f }, sn[2] = { 0.0f, 0.0f }, thr[2] = { 0.0f, 0.0f };
            bool ok = true;
            for (int j = 0; j < 2 && ok; j++) {
                if (perStepDS && rtl && kind == 1) {
                    const int want = (centers[j] < LOW_BAND_LIMIT) ? S.dsBranch : 0;
                    if (rtlGetDS() != want) { rtlSetDS(want); }
                }
                tuneTo(centers[j]);
                if (!sleepMs(S.settleMs)) { ok = false; break; }
                ok = measurePeakAt(centers[j], cd.freq, cellHz, fs[j], lv[j], sn[j], thr[j]);
                if (!ok) { dbg("  %.4f MHz: no data at center %.0f", cd.freq / 1e6, centers[j]); }
                else if (sn[j] < std::max<float>(minSnr, thr[j])) {
                    dbg("  %.4f MHz: REJECTED (snr %.1f at center %.0f, needs %.1f)", cd.freq / 1e6, sn[j], centers[j], std::max<float>(minSnr, thr[j]));
                    ok = false;
                }
            }
            if (!ok) { continue; }
            if (fabs(fs[0] - fs[1]) > std::max<double>(600.0, 0.6 * cellHz) || fabsf(lv[0] - lv[1]) > 8.0f) {
                dbg("  %.4f MHz: REJECTED (%.0f Hz / %.1f dB vs %.0f Hz / %.1f dB in the two captures)", cd.freq / 1e6, fs[0], lv[0], fs[1], lv[1]);
                continue;
            }
            Peak v;
            v.freq = 0.5 * (fs[0] + fs[1]);
            v.level = std::min<float>(lv[0], lv[1]);
            v.snr = std::min<float>(sn[0], sn[1]);
            dbg("  %.4f MHz: OK -> %.1f Hz refined %.0f, level %.1f dB, snr %.1f", cd.freq / 1e6, v.freq, v.freq - cd.freq, v.level, v.snr);
            out.push_back(v);
        }
        std::sort(out.begin(), out.end(), [](const Peak& x, const Peak& y) { return x.level > y.level; });
        std::vector<Peak> res;
        for (const Peak& p : out) {
            bool near = false;
            for (const Peak& q : res) {
                if (fabs(p.freq - q.freq) < S.minSepHz) { near = true; break; }
            }
            if (!near) { res.push_back(p); }
        }
        dbg("VERIFY done: %d of %d candidates confirmed", (int)res.size(), (int)cands.size());
        return res;
    }

    // ---------------------------------------------------------- debug panel
    void drawDebugPanel(float w) {
        if (!ImGui::CollapsingHeader("Debug (testing only)##br_hd")) { return; }
        bool on = debugOn;
        if (ImGui::Checkbox("Enable debug log##br_dbg", &on)) { setDebug(on); }
        ImGui::TextWrapped("Log file: %s", debugPath().c_str());
        ImGui::TextWrapped("With the log on, tapping a signal in a list also records what the receiver sees there. Switch it off when you are done: it costs CPU.");
        if (!on) { return; }
        std::vector<std::string> lines;
        {
            std::lock_guard<std::mutex> lck(dbgMtx);
            lines.assign(dbgLines.begin(), dbgLines.end());
        }
        const float third = (w - (2.0f * ImGui::GetStyle().ItemSpacing.x)) / 3.0f;
        std::string allText;
        for (const std::string& l : lines) { allText += l; allText += '\n'; }
        if (ImGui::Button("Clear##br_dclr", ImVec2(third, 0))) {
            std::lock_guard<std::mutex> lck(dbgMtx);
            dbgLines.clear();
        }
        ImGui::SameLine();
        if (ImGui::Button("Copy##br_dcpy", ImVec2(third, 0))) {
            ImGui::SetClipboardText(allText.c_str());
            dbgMsg = "Copied " + std::to_string(lines.size()) + " lines to the clipboard";
        }
        ImGui::SameLine();
        if (ImGui::Button("Share##br_dsh", ImVec2(third, 0))) {
#ifdef __ANDROID__
            dbgMsg = backend::shareText("Top Signals debug log", allText) ? "Choose where to send the log" : "Sharing failed";
#else
            ImGui::SetClipboardText(allText.c_str());
            dbgMsg = "Copied to the clipboard";
#endif
        }
        if (ImGui::Button("Log the current view (grid, red line, trace)##br_dview", ImVec2(w, 0))) {
            double off = 0.0;
            auto it = gui::waterfall.vfos.find(gui::waterfall.selectedVFO);
            if (it != gui::waterfall.vfos.end()) { off = it->second->generalOffset; }
            logDisplayCheck(gui::waterfall.getCenterFrequency() + off);
            dbgMsg = "View written to the log";
        }
        if (!dbgMsg.empty()) { ImGui::TextWrapped("%s", dbgMsg.c_str()); }
        if (ImGui::BeginChild("##br_dlog", ImVec2(w, 220.0f * style::uiScale), true)) {
            for (const std::string& l : lines) { ImGui::TextWrapped("%s", l.c_str()); }
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f) { ImGui::SetScrollHereY(1.0f); }
        }
        ImGui::EndChild();
    }

    // -------------------------------------------------------------- export
    static std::string fmtTime(int64_t t, const char* fmt) {
        std::time_t tt = (std::time_t)t;
        std::tm* tmv = std::localtime(&tt);
        char b[64] = "";
        if (tmv != NULL) { strftime(b, sizeof(b), fmt, tmv); }
        return b;
    }

    static std::string csvLast(const std::vector<Peak>& res, int64_t t) {
        std::string s = "rank,frequency_hz,level_db,snr_db,time\n";
        char line[160];
        const std::string ts = fmtTime(t, "%Y-%m-%d %H:%M:%S");
        for (size_t i = 0; i < res.size(); i++) {
            snprintf(line, sizeof(line), "%d,%.0f,%.2f,%.2f,%s\n", (int)i + 1, res[i].freq, res[i].level, res[i].snr, ts.c_str());
            s += line;
        }
        return s;
    }

    static std::string csvStable(const std::vector<StableSig>& v) {
        std::string s = "rank,frequency_hz,seen,sweeps,median_level_db,level_stddev_db,median_snr_db\n";
        char line[200];
        for (size_t i = 0; i < v.size(); i++) {
            snprintf(line, sizeof(line), "%d,%.0f,%d,%d,%.2f,%.2f,%.2f\n", (int)i + 1, v[i].freq, v[i].present, v[i].covered,
                     v[i].medLevel, v[i].sdLevel, v[i].medSnr);
            s += line;
        }
        return s;
    }

    static std::string writeExport(const std::string& fileName, const std::string& content) {
        try {
            const std::string dir = dataDir();
            std::filesystem::create_directories(dir);
            const std::string path = dir + "/" + fileName;
            std::ofstream f(path, std::ios::binary);
            if (!f) { return "Export failed: cannot write " + path; }
            f << content;
            f.close();
            return "Saved: " + path;
        }
        catch (const std::exception& e) {
            return std::string("Export failed: ") + e.what();
        }
    }

    // ------------------------------------------------------ settings/history
    void saveCurrent() {
        config.acquire();
        config.conf["current"] = st.toJson();
        config.release(true);
    }

    void refreshPresetNames() {
        config.acquire();
        if (!config.conf.contains("presets") || !config.conf["presets"].is_object() || config.conf["presets"].empty()) {
            Settings a, b, c;
            a.startFreq = 500000.0; a.stopFreq = 20000000.0; a.resId = 2; a.minSepHz = 5000.0;
            b.startFreq = 530000.0; b.stopFreq = 1700000.0; b.resId = 1; b.minSepHz = 9000.0;
            c.startFreq = 5900000.0; c.stopFreq = 12100000.0; c.resId = 2; c.minSepHz = 5000.0;
            config.conf["presets"]["1 HF 0.5-20 MHz"] = a.toJson();
            config.conf["presets"]["2 Medium wave"] = b.toJson();
            config.conf["presets"]["3 Shortwave 5.9-12.1 MHz"] = c.toJson();
        }
        // Presets added in v0.3 (once, so deleting them stays possible)
        if (!config.conf.contains("presetsV3")) {
            Settings q, a;
            q.startFreq = 500000.0; q.stopFreq = 20000000.0; q.resId = 3; q.settleMs = 250; q.dwellMs = 300; q.passes = 1; q.verify = false;
            a.startFreq = 500000.0; a.stopFreq = 20000000.0; a.resId = 2; a.settleMs = 500; a.dwellMs = 1000; a.passes = 3; a.verify = true;
            config.conf["presets"]["5 Quick look (about 1 min)"] = q.toJson();
            config.conf["presets"]["4 Accurate (3 passes, slow)"] = a.toJson();
            config.conf["presetsV3"] = true;
        }
        presetNames.clear();
        for (auto& [k, v] : config.conf["presets"].items()) { presetNames.push_back(k); }
        config.release(true);
        presetId = std::clamp<int>(presetId, 0, std::max<int>(0, (int)presetNames.size() - 1));
    }

    void loadPreset(const std::string& n) {
        config.acquire();
        if (config.conf["presets"].contains(n)) { st.fromJson(config.conf["presets"][n]); }
        config.release();
        stableKey[0] = -1.0; // force recompute
    }

    void savePreset(const std::string& n) {
        config.acquire();
        config.conf["presets"][n] = st.toJson();
        config.release(true);
        refreshPresetNames();
        for (int i = 0; i < (int)presetNames.size(); i++) {
            if (presetNames[(size_t)i] == n) { presetId = i; }
        }
    }

    void deletePreset(const std::string& n) {
        config.acquire();
        config.conf["presets"].erase(n);
        config.release(true);
        refreshPresetNames();
    }

    void loadHistory() {
        std::lock_guard<std::mutex> lck(histMtx);
        history.clear();
        histConfig.acquire();
        if (histConfig.conf.contains("runs") && histConfig.conf["runs"].is_array()) {
            for (auto& jr : histConfig.conf["runs"]) {
                try {
                    Run r;
                    r.t = jr["t"].get<int64_t>();
                    r.f0 = jr["f0"].get<double>();
                    r.f1 = jr["f1"].get<double>();
                    r.ds = jr.contains("ds") ? jr["ds"].get<int>() : 0;
                    r.gain = jr.contains("g") ? jr["g"].get<float>() : -1.0f;
                    for (auto& jp : jr["p"]) {
                        Peak p;
                        p.freq = jp[0].get<double>();
                        p.level = jp[1].get<float>();
                        p.snr = jp[2].get<float>();
                        r.peaks.push_back(p);
                    }
                    history.push_back(r);
                }
                catch (...) {}
            }
        }
        histConfig.release();
        histVersion++;
    }

    // Caller must hold histMtx
    void saveHistoryLocked() {
        json arr = json::array();
        for (const Run& r : history) {
            json jr;
            jr["t"] = r.t; jr["f0"] = r.f0; jr["f1"] = r.f1; jr["ds"] = r.ds; jr["g"] = r.gain;
            json pa = json::array();
            for (const Peak& p : r.peaks) { pa.push_back(json::array({ p.freq, p.level, p.snr })); }
            jr["p"] = pa;
            arr.push_back(jr);
        }
        histConfig.acquire();
        histConfig.conf["runs"] = arr;
        histConfig.release(true);
    }

    void addRun(const Run& r) {
        std::lock_guard<std::mutex> lck(histMtx);
        history.push_back(r);
        while (history.size() > 300) { history.erase(history.begin()); }
        saveHistoryLocked();
        histVersion++;
    }

    void clearHistory() {
        std::lock_guard<std::mutex> lck(histMtx);
        history.clear();
        saveHistoryLocked();
        histVersion++;
    }

    // ------------------------------------------------------------- control
    enum Ask { ASK_NONE, ASK_ENABLE, ASK_DISABLE, ASK_MIXED, ASK_V4 };

    // Called by the button: checks Direct Sampling first and may open the Yes/No popup
    void requestStart() {
        perStepDS = false;
        if (st.stopFreq <= st.startFreq) {
            setStatus("Stop frequency must be above start frequency");
            return;
        }
        const bool rtl = rtlSelected();
        const int kind = rtl ? dongleKind() : 0;
        if (rtl && kind == 2) {
            if (rtlGetDS() != 0) {
                if (st.autoSwitchDS) { rtlSetDS(0); }
                else { ask = ASK_V4; openAsk = true; return; }
            }
        }
        else if (rtl && kind == 1 && (st.warnLowBand || st.autoSwitchDS)) {
            const int ds = rtlGetDS();
            const bool anyLow = st.startFreq < LOW_BAND_LIMIT;
            const bool allLow = st.stopFreq <= LOW_BAND_LIMIT;
            if (allLow && ds == 0) {
                if (st.autoSwitchDS) { rtlSetDS(st.dsBranch); }
                else { ask = ASK_ENABLE; openAsk = true; return; }
            }
            else if (!anyLow && ds != 0) {
                if (st.autoSwitchDS) { rtlSetDS(0); }
                else { ask = ASK_DISABLE; openAsk = true; return; }
            }
            else if (anyLow && !allLow) {
                if (st.autoSwitchDS) { perStepDS = true; }
                else { ask = ASK_MIXED; openAsk = true; return; }
            }
        }
        beginSweep();
    }

    void beginSweep() {
        driftDir = 0; // the sweep moves the receiver
        stopAndJoin();
        saveCurrent();
        stopReq = false;
        running = true;
        progress = 0.0f;
        worker = std::thread(&BandRankerModule::sweepLoop, this);
    }

    void startGainSearch() {
        stopAndJoin();
        stopReq = false;
        running = true;
        progress = 0.0f;
        worker = std::thread([this]() {
            findBestGain();
            running = false;
        });
    }

    void stopAndJoin() {
        stopReq = true;
        if (worker.joinable()) { worker.join(); }
        running = false;
    }

    void setStatus(const std::string& s) {
        std::lock_guard<std::mutex> lck(resMtx);
        status = s;
    }

    bool sleepMs(int ms) {
        for (int t = 0; t < ms && !stopReq; t += 10) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return !stopReq;
    }

    void tuneTo(double freq) {
        gui::waterfall.setCenterFrequency(freq);
        sigpath::sourceManager.tune(freq);
    }

    // ------------------------------------------------------------ auto gain
    // Measures the noise floor (median) and the strongest peak of the raw FFT at the current tuning. No absolute calibration
    // is needed: only how both react to a gain step.
    bool measureSpectrum(double c, float& floorDb, float& peakDb) {
        std::vector<float> buf, tmp;
        double sumF = 0.0, sumP = 0.0;
        int lines = 0;
        bool haveBase = false;
        uint64_t baseSerial = 0, lastSerial = 0;
        const auto t0 = std::chrono::steady_clock::now();
        while (!stopReq && lines < 3) {
            int size = 0;
            double cf = 0.0, bw = 0.0;
            uint64_t serial = 0;
            const float* raw = gui::waterfall.acquireLatestRawFFT(size, cf, bw, serial);
            bool use = false;
            if (raw != NULL) {
                if (!haveBase) { haveBase = true; baseSerial = serial; lastSerial = serial; }
                if (serial != lastSerial && serial >= baseSerial + 1 && size >= 64 && bw > 0.0 && fabs(cf - c) < 1.0) {
                    lastSerial = serial;
                    buf.assign(raw, raw + size);
                    use = true;
                    binHzCache = bw / (double)size;
                }
                else if (serial != lastSerial) { lastSerial = serial; }
                gui::waterfall.releaseLatestRawFFT();
            }
            if (use) {
                const int n = (int)buf.size();
                const int lo = n / 10, hi = n - (n / 10);
                const int mid = n / 2;
                const int dcBins = (int)ceil(dcSkipHz / binHzCache);
                tmp.clear();
                float mx = -1000.0f;
                for (int i = lo; i < hi; i++) {
                    if (abs(i - mid) <= dcBins) { continue; }
                    tmp.push_back(buf[(size_t)i]);
                    if (buf[(size_t)i] > mx) { mx = buf[(size_t)i]; }
                }
                if (!tmp.empty()) {
                    std::nth_element(tmp.begin(), tmp.begin() + (long)(tmp.size() / 2), tmp.end());
                    sumF += tmp[tmp.size() / 2];
                    sumP += mx;
                    lines++;
                }
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            if (elapsed > 3000) { break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (lines == 0) { return false; }
        floorDb = (float)(sumF / lines);
        peakDb = (float)(sumP / lines);
        return true;
    }

    void setGainMsg(const std::string& m) {
        std::lock_guard<std::mutex> lck(resMtx);
        gainMsg = m;
    }

    // Steps the tuner gain up and watches the noise floor and the strongest peak:
    //  - while the gain is low the floor does not follow it (the ADC noise dominates): more gain still helps;
    //  - once the floor follows the gain 1:1 the tuner noise dominates, so more gain gives nothing: knee + a small margin;
    //  - if the strongest peak stops following (compression) or the floor rises faster than the gain (intermodulation),
    //    the receiver is overloaded: stay below that.
    bool findBestGain() {
        {
            std::lock_guard<std::mutex> lck(resMtx);
            gainLog.clear();
        }
        if (!gui::mainWindow.isPlaying()) { setGainMsg("Start the source first (Play button)"); return false; }
        if (!rtlSelected()) { setGainMsg("RTL-SDR is not the selected source"); return false; }
        if (rtlGetDS() != 0) { setGainMsg("Direct Sampling is ON: the tuner gain has no effect there"); return false; }
        const int n = rtlGainCount();
        if (n < 4) { setGainMsg("The gain list of the dongle is not available"); return false; }
        const double BW = gui::waterfall.getBandwidth();
        if (BW <= 0.0) { setGainMsg("Unknown sample rate"); return false; }

        const float origGain = rtlGetGain();
        const double origCenter = gui::waterfall.getCenterFrequency();
        const Settings S = st;
        const double usable = usableWidth(S, BW);
        const double wOff = usableOffset(S, BW); // the useful window is centered at the tuned center + wOff

        std::vector<double> centers;
        if ((S.stopFreq - S.startFreq) <= usable) { centers.push_back(0.5 * (S.startFreq + S.stopFreq) - wOff); }
        else {
            centers.push_back(S.startFreq + (usable / 2.0) - wOff);
            centers.push_back(0.5 * (S.startFreq + S.stopFreq) - wOff);
            centers.push_back(S.stopFreq - (usable / 2.0) - wOff);
        }

        // Test gains about 5 dB apart
        std::vector<float> gains;
        float last = -100.0f;
        for (int i = 0; i < n; i++) {
            const float g = rtlGainAt(i);
            if (gains.empty() || g >= last + 5.0f || i == n - 1) { gains.push_back(g); last = g; }
        }

        struct Meas { float g, fl, pk; };
        std::vector<float> targets;
        float minOverload = 1000.0f;
        bool ok = true;
        const int total = (int)(centers.size() * gains.size());
        int done = 0;

        for (size_t ci = 0; ci < centers.size() && !stopReq; ci++) {
            const double c = centers[ci];
            char msg[96];
            snprintf(msg, sizeof(msg), "Finding best gain at %.3f MHz...", c / 1e6);
            setStatus(msg);
            tuneTo(c);
            if (!sleepMs(400)) { break; }

            std::vector<Meas> m;
            for (float g : gains) {
                if (stopReq) { break; }
                rtlSetGain(g);
                if (!sleepMs(250)) { break; }
                Meas x;
                x.g = g;
                if (measureSpectrum(c, x.fl, x.pk)) {
                    m.push_back(x);
                    char line[96];
                    snprintf(line, sizeof(line), "%.2f MHz  gain %4.1f  floor %6.1f  peak %6.1f dB", c / 1e6, g, x.fl, x.pk);
                    std::lock_guard<std::mutex> lck(resMtx);
                    gainLog.push_back(line);
                }
                done++;
                progress = (float)done / (float)total;
            }
            if (m.size() < 3) { continue; }

            float knee = -1.0f, overload = -1.0f;
            int kneeIdx = -1;
            for (size_t i = 1; i < m.size(); i++) {
                const float dg = m[i].g - m[i - 1].g;
                if (dg <= 0.0f) { continue; }
                const float sF = (m[i].fl - m[i - 1].fl) / dg;
                const float sP = (m[i].pk - m[i - 1].pk) / dg;
                if (kneeIdx < 0 && sF >= 0.7f) { knee = m[i - 1].g; kneeIdx = (int)i; }
                else if (kneeIdx >= 0 && overload < 0.0f && (sP < 0.5f || sF > 1.6f)) { overload = m[i - 1].g; }
            }
            float target = (knee >= 0.0f) ? (knee + 6.0f) : 25.0f;
            if (overload >= 0.0f) {
                target = std::min<float>(target, overload);
                minOverload = std::min<float>(minOverload, overload);
            }
            target = std::max<float>(target, m.front().g);
            targets.push_back(target);
        }

        tuneTo(origCenter);
        if (stopReq || targets.empty()) {
            if (origGain >= 0.0f) { rtlSetGain(origGain); }
            setGainMsg(stopReq ? "Gain search stopped" : "Gain search failed: no data (is the source running?)");
            return false;
        }

        std::sort(targets.begin(), targets.end());
        float best = targets[targets.size() / 2];
        if (minOverload < 1000.0f) { best = std::min<float>(best, minOverload); }
        rtlSetGain(best);
        const float applied = rtlGetGain();
        st.gainDb = (applied >= 0.0f) ? applied : best;
        st.useGain = true;
        saveCurrent();

        char msg[200];
        if (minOverload < 1000.0f) {
            snprintf(msg, sizeof(msg), "Best gain: %.1f dB (set and saved). Overload starts above about %.0f dB.", st.gainDb, minOverload);
        }
        else {
            snprintf(msg, sizeof(msg), "Best gain: %.1f dB (set and saved). No overload seen up to the maximum gain.", st.gainDb);
        }
        setGainMsg(msg);
        setStatus(msg);
        progress = 1.0f;
        (void)ok;
        return true;
    }

    // One sweep, or sweeps every N minutes until Stop
    void sweepLoop() {
        const bool repeat = (st.repeatMin > 0) && !rfiRecord;
        const int period = st.repeatMin;
        do {
            sweepOnce();
            if (!repeat || stopReq) { break; }
            for (int s = period * 60; s > 0 && !stopReq; s--) {
                char msg[96];
                snprintf(msg, sizeof(msg), "Next sweep in %02d:%02d (press Stop to end the series)", s / 60, s % 60);
                setStatus(msg);
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        } while (!stopReq);
        running = false;
    }

    // ---------------------------------------------------------------- sweep
    void sweepOnce() {
        if (!gui::mainWindow.isPlaying()) {
            setStatus("Start the source first (Play button)");
            stopReq = true;
            return;
        }
        const double BW = gui::waterfall.getBandwidth();
        if (BW <= 0.0) {
            setStatus("Unknown sample rate");
            stopReq = true;
            return;
        }

        const bool recordRfi = rfiRecord;
        const bool mergeRfi = rfiMerge;
        rfiRecord = false;
        Settings S = st; // snapshot
        if (recordRfi) { S.verify = false; }
        const bool rtl = rtlSelected();
        const int kind = rtl ? dongleKind() : 0;
        const int origDS = rtl ? rtlGetDS() : 0;
        const double origCenter = gui::waterfall.getCenterFrequency();
        // Gain: either find it again, or use the saved one (a fixed gain keeps the levels comparable between sweeps)
        if (rtl && rtlGetDS() == 0) {
            if (S.autoGainEach) { findBestGain(); }
            else if (S.useGain) { rtlSetGain(S.gainDb); }
        }
        const double f0 = S.startFreq;
        const double f1 = S.stopFreq;
        const double cellHz = (double)resHz(S.resId);
        const int nCells = (int)ceil((f1 - f0) / cellHz);
        if (nCells < 8 || nCells > 8000000) {
            setStatus("Range too small or too large for this resolution");
            stopReq = true;
            return;
        }
        const double usable = usableWidth(S, BW);
        const double wOff = usableOffset(S, BW); // the useful window is centered at the tuned center + wOff
        const double skip = S.skipDC ? dcSkipHz : 0.0;

        std::vector<double> centers; // tuned centers: the windows are placed over the range, the receiver sits wOff lower
        if ((f1 - f0) <= usable) {
            centers.push_back(0.5 * (f0 + f1) - wOff);
        }
        else {
            const double first = f0 + (usable / 2.0);
            const double last = f1 - (usable / 2.0);
            const double step = windowStep(S, usable, wOff, skip, cellHz);
            const int n = std::max<int>(2, (int)ceil((last - first) / step) + 1);
            for (int i = 0; i < n; i++) {
                centers.push_back(first + ((last - first) * (double)i / (double)(n - 1)) - wOff);
            }
        }

        dbg("%s %.4f-%.4f MHz  BW %.0f Hz  cell %.0f Hz  %d centers  settle %d ms  dwell %d ms  verify %d  DS %d  gain %.1f dB  dongle %d",
            recordRfi ? (mergeRfi ? "SNAPSHOT RECORD (added to the existing snapshot)" : "SNAPSHOT RECORD (new snapshot)") : "SWEEP", f0 / 1e6, f1 / 1e6, BW, cellHz, (int)centers.size(), S.settleMs, S.dwellMs, (int)S.verify, origDS, rtl ? rtlGetGain() : -1.0f, kind);
        std::vector<float> acc;
        int failedSteps = 0;
        const int dsAtStart = rtl ? rtlGetDS() : 0;
        const int nPasses = std::max<int>(1, S.passes);
        std::vector<std::vector<float>> passLevels;

        for (int pass = 0; pass < nPasses && !stopReq; pass++) {
        std::vector<float> level((size_t)nCells, -1000.0f);
        std::vector<double> order = centers;
        if (pass % 2 == 1) { std::reverse(order.begin(), order.end()); } // every second pass goes from the top down
        dbg("PASS %d/%d (%s)", pass + 1, nPasses, (pass % 2) ? "downwards" : "upwards");

        for (size_t s = 0; s < centers.size() && !stopReq; s++) {
            const double c = order[s];
            char msg[112];
            snprintf(msg, sizeof(msg), "Pass %d/%d: sweeping %.3f MHz (step %d/%d)", pass + 1, nPasses, c / 1e6, (int)s + 1, (int)centers.size());
            setStatus(msg);

            if (perStepDS && rtl && kind == 1) {
                const int want = (c < LOW_BAND_LIMIT) ? S.dsBranch : 0;
                if (rtlGetDS() != want) { rtlSetDS(want); }
            }
            tuneTo(c);
            if (!sleepMs(S.settleMs)) { break; }

            const double uLo = std::max<double>(f0, c + wOff - (usable / 2.0));
            const double uHi = std::min<double>(f1, c + wOff + (usable / 2.0));
            const int cA = std::clamp<int>((int)floor((uLo - f0) / cellHz), 0, nCells);
            const int cB = std::clamp<int>((int)ceil((uHi - f0) / cellHz), 0, nCells);
            const int cn = cB - cA;
            if (cn <= 0) { continue; }

            acc.assign((size_t)cn, 0.0f);
            int lines = 0;
            bool haveBase = false;
            uint64_t baseSerial = 0, lastSerial = 0;
            const auto t0 = std::chrono::steady_clock::now();

            while (!stopReq) {
                int size = 0;
                double cf = 0.0, bw = 0.0;
                uint64_t serial = 0;
                const float* raw = gui::waterfall.acquireLatestRawFFT(size, cf, bw, serial);
                if (raw != NULL) {
                    if (!haveBase) {
                        haveBase = true;
                        baseSerial = serial;
                        lastSerial = serial;
                    }
                    // Skip the first lines after the retune (they may still hold the old frequency)
                    if (serial != lastSerial && serial >= baseSerial + 2 && size >= 8 && bw > 0.0 && fabs(cf - c) < 1.0) {
                        lastSerial = serial;
                        const double binHz = bw / (double)size;
                        const double mid = (double)size / 2.0;
                        for (int k = 0; k < cn; k++) {
                            const double fa = f0 + ((double)(cA + k) * cellHz);
                            const double ba = mid + ((fa - cf) / binHz);
                            const double bb = mid + (((fa + cellHz) - cf) / binHz);
                            long kA = (long)ceil(ba);
                            long kB = (long)ceil(bb) - 1;
                            float m;
                            if (kB < kA) {
                                const long kk = std::clamp<long>(lrint(0.5 * (ba + bb)), 0, size - 1);
                                m = raw[kk];
                            }
                            else {
                                kA = std::clamp<long>(kA, 0, size - 1);
                                kB = std::clamp<long>(kB, 0, size - 1);
                                m = raw[kA];
                                for (long q = kA + 1; q <= kB; q++) {
                                    if (raw[q] > m) { m = raw[q]; }
                                }
                            }
                            acc[(size_t)k] += m;
                        }
                        lines++;
                    }
                    else if (serial != lastSerial) {
                        lastSerial = serial;
                    }
                    gui::waterfall.releaseLatestRawFFT();
                }

                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
                if (lines >= 1 && elapsed >= S.dwellMs) { break; }
                if (elapsed >= S.dwellMs + 3000) { break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }

            dbg("  step %d/%d center %.0f Hz  cells %d..%d  lines %d  took %lld ms", (int)s + 1, (int)centers.size(), c, cA, cB, lines,
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
            if (lines == 0) { failedSteps++; continue; }

            for (int k = 0; k < cn; k++) {
                const double fc = f0 + (((double)(cA + k) + 0.5) * cellHz);
                if (skip > 0.0 && fabs(fc - c) < skip) { continue; }
                const float avg = acc[(size_t)k] / (float)lines;
                float& dst = level[(size_t)(cA + k)];
                // Overlapping captures: keep the LOWER value. A real signal is seen at the same level in every capture, while
                // spurs tied to one tuning (LO leakage, images, stale data of the previous tuning) are not.
                dst = (dst < -500.0f) ? avg : std::min<float>(dst, avg);
            }

            progress = (((float)pass + ((float)(s + 1) / (float)centers.size())) / (float)nPasses) * (S.verify ? 0.7f : 1.0f);
            updatePlot(level);
        }
        passLevels.push_back(level);
        }

        // Several passes: 2 passes keep the lower value, 3 or more the median. A signal has to be there in most passes.
        const std::vector<float> level = combinePasses(passLevels, nCells, recordRfi);
        updatePlot(level);

        // Recording the interference snapshot: store the lines, give the receiver back and stop here
        if (recordRfi) {
            const double tolRfi = std::max<double>(1500.0, 2.0 * cellHz);
            std::vector<Peak> lines = findPeaks(level, f0, cellHz, 400, std::max<double>(2000.0, 2.0 * cellHz), S.rfiRecordSnr);
            const float gNow = rtl ? rtlGetGain() : -1.0f;
            {
                std::lock_guard<std::mutex> lck(rfiMtx);
                RfiSnap n;
                if (mergeRfi && !rfi.lines.empty()) {
                    n = rfi;
                    n.f0 = std::min<double>(n.f0, f0);
                    n.f1 = std::max<double>(n.f1, f1);
                }
                else {
                    n.f0 = f0;
                    n.f1 = f1;
                    n.gain = gNow;
                }
                n.t = (int64_t)time(NULL);
                for (const Peak& p : lines) {
                    bool found = false;
                    for (RfiLine& l : n.lines) {
                        if (fabs(l.freq - p.freq) <= tolRfi) { l.level = std::max<float>(l.level, p.level); found = true; break; }
                    }
                    if (!found && n.lines.size() < 600) {
                        RfiLine rl;
                        rl.freq = p.freq;
                        rl.level = p.level;
                        n.lines.push_back(rl);
                    }
                }
                rfi = n;
                // The coarse profile of the same recording (humps, raised noise)
                RfiProfile np = makeProfile(level, f0, cellHz, n.lines);
                if (!np.db10.empty()) {
                    if (mergeRfi && !rfiProf.db10.empty() && fabs(rfiProf.step - np.step) < 1e-6) { mergeProfile(rfiProf, np); }
                    else { rfiProf = np; }
                }
            }
            saveRfi();
            saveRfiProfile();
            pushRfiToWaterfall();
            applyRfiGraph();
            if (perStepDS && rtl && rtlGetDS() != origDS) { rtlSetDS(origDS); }
            tuneTo(origCenter);
            char m[160];
            snprintf(m, sizeof(m), "%s: %d interference lines recorded in %.3f-%.3f MHz. Connect the antenna and sweep as usual.", stopReq ? "Snapshot stopped" : "Snapshot saved", (int)lines.size(), f0 / 1e6, f1 / 1e6);
            setStatus(m);
            dbg("%s", m);
            {
                std::lock_guard<std::mutex> lck(rfiMtx);
                for (const RfiLine& l : rfi.lines) { dbg("  snapshot line %.4f MHz  %.1f dB", l.freq / 1e6, l.level); }
                {
                    // The recorded level in 8 parts of the range: where the receiver itself makes noise
                    const size_t N = rfiProf.db10.size();
                    for (int k = 0; k < 8 && N >= 16; k++) {
                        std::vector<float> v;
                        const size_t a = (N * (size_t)k) / 8, e = (N * (size_t)(k + 1)) / 8;
                        for (size_t i = a; i < e; i++) { if (rfiProf.db10[i] != INT16_MIN) { v.push_back((float)rfiProf.db10[i] / 10.0f); } }
                        if (v.empty()) { dbg("  part %d: no data (the skipped DC spike?)", k + 1); continue; }
                        std::sort(v.begin(), v.end());
                        dbg("  part %d  %.4f-%.4f MHz: recorded noise %.1f dB, highest %.1f dB", k + 1, (rfiProf.f0 + (rfiProf.step * (double)a)) / 1e6, (rfiProf.f0 + (rfiProf.step * (double)e)) / 1e6, v[v.size() / 2], v.back());
                    }
                }
                dbg("SNAPSHOT RESULT: %d lines, broad profile %d bins of %.0f Hz (%.4f-%.4f MHz), recorded at gain %.1f dB; the graph subtraction is %s",
                    (int)rfi.lines.size(), (int)rfiProf.db10.size(), rfiProf.step, rfiProf.f0 / 1e6, (rfiProf.f0 + (rfiProf.step * (double)rfiProf.db10.size())) / 1e6, rfi.gain,
                    st.rfiGraph ? "ON (button)" : "off (press the Graph button to see it)");
            }
            progress = 1.0f;
            return;
        }

        // Rank (keep up to 50 for the history, show topN)
        // Many candidates first. The strongest lines are often interference of the phone or tablet; cutting the list to the
        // 20 strongest BEFORE the interference filter and the verification could leave nothing real in it.
        // With verification on, candidates below ~5 dB cannot pass it anyway (it needs about 8 dB): do not waste a second on each
        const float candSnr = S.verify ? std::max<float>(S.minSnrDb, 5.0f) : S.minSnrDb;
        std::vector<Peak> all = findPeaks(level, f0, cellHz, 400, S.minSepHz, candSnr);
        dbg("CANDIDATES from the stitched spectrum: %d", (int)all.size());
        for (size_t i = 0; i < all.size() && i < 20; i++) { dbg("  cand %2d  %.4f MHz  %.1f dB  snr %.1f", (int)i + 1, all[i].freq / 1e6, all[i].level, all[i].snr); }
        // Lines of the phone itself (snapshot recorded without the antenna) are not signals
        rfiDropped = 0;
        all = applyRfi(all, S, cellHz, rtl ? rtlGetGain() : -1.0f, rfiDropped);
        if (rfiDropped > 0) { dbg("RFI: %d candidates ignored, %d left", rfiDropped, (int)all.size()); }
        // Verification takes about a second per candidate: check the strongest 60 at most, and stop as soon as enough are confirmed
        if (all.size() > (S.verify ? 60u : 50u)) { all.resize(S.verify ? 60u : 50u); }
        if (S.verify && !stopReq && !all.empty()) {
            all = verifyPeaks(all, BW, S, rtl, kind);
        }

        // Back to where the user was
        if (perStepDS && rtl && rtlGetDS() != origDS) { rtlSetDS(origDS); }
        tuneTo(origCenter);

        std::vector<Peak> shown(all.begin(), all.begin() + std::min<size_t>(all.size(), (size_t)S.topN));
        const int64_t now = (int64_t)time(NULL);
        {
            std::lock_guard<std::mutex> lck(resMtx);
            results = shown;
            lastRunTime = now;
        }
        updatePlot(level);

        const bool complete = !stopReq && failedSteps == 0;
        if (S.recordHistory && !stopReq && failedSteps < (int)centers.size() && !all.empty()) {
            Run r;
            r.t = now;
            r.f0 = f0;
            r.f1 = f1;
            r.ds = dsAtStart;
            r.gain = rtl ? rtlGetGain() : -1.0f;
            r.peaks = all;
            addRun(r);
        }

        char msg[320];
        if (stopReq) {
            snprintf(msg, sizeof(msg), "Stopped. %d signals found in the scanned part (not saved to history).", (int)shown.size());
        }
        else if (!complete) {
            snprintf(msg, sizeof(msg), "Done, %d signals. %d step(s) got no data (check that the source is running).", (int)shown.size(), failedSteps);
        }
        else {
            snprintf(msg, sizeof(msg), "Done: %d signals in %.3f-%.3f MHz.", (int)shown.size(), f0 / 1e6, f1 / 1e6);
        }
        if (rfiDropped > 0) {
            char extra[160];
            snprintf(extra, sizeof(extra), " %d local interference line(s) ignored.", rfiDropped);
            strncat(msg, extra, sizeof(msg) - strlen(msg) - 1);
        }
        setStatus(msg);
        dbg("%s", msg);
        for (size_t i = 0; i < shown.size(); i++) { dbg("  result %2d  %.4f MHz  %.1f dB  snr %.1f", (int)i + 1, shown[i].freq / 1e6, shown[i].level, shown[i].snr); }
        progress = 1.0f;
    }

    static std::vector<float> combinePasses(const std::vector<std::vector<float>>& pl, int n, bool useMax = false) {
        if (pl.empty()) { return std::vector<float>((size_t)n, -1000.0f); }
        if (pl.size() == 1) { return pl[0]; }
        std::vector<float> out((size_t)n, -1000.0f);
        std::vector<float> v;
        for (int i = 0; i < n; i++) {
            v.clear();
            for (const std::vector<float>& p : pl) {
                if (p[(size_t)i] > -500.0f) { v.push_back(p[(size_t)i]); }
            }
            if (v.empty()) { continue; }
            std::sort(v.begin(), v.end());
            // Interference snapshot: keep the strongest value. Normal sweeps: 2 passes keep the lower one, 3 or more the median.
            out[(size_t)i] = useMax ? v.back() : ((v.size() <= 2) ? v[0] : v[v.size() / 2]);
        }
        return out;
    }

    void updatePlot(const std::vector<float>& level) {
        const int buckets = 256;
        std::vector<float> p((size_t)buckets, -150.0f);
        const size_t n = level.size();
        for (int b = 0; b < buckets; b++) {
            const size_t s = (n * (size_t)b) / (size_t)buckets;
            const size_t e = std::max<size_t>(s + 1, (n * (size_t)(b + 1)) / (size_t)buckets);
            float m = -150.0f;
            for (size_t i = s; i < e && i < n; i++) {
                if (level[i] > -500.0f && level[i] > m) { m = level[i]; }
            }
            p[(size_t)b] = m;
        }
        std::lock_guard<std::mutex> lck(resMtx);
        plotData = p;
    }

    // [PEAKS-BEGIN]
    // Noise floor per cell: block-wise mean of the lower half of the valid samples, linearly interpolated
    static void floorProfile(const std::vector<float>& lv, std::vector<float>& out, int block) {
        const int n = (int)lv.size();
        const int nb = (n + block - 1) / block;
        std::vector<float> est((size_t)nb, -1000.0f);
        for (int b = 0; b < nb; b++) {
            const int s = b * block;
            const int e = std::min<int>(n, s + block);
            double sum = 0.0;
            int cnt = 0;
            for (int i = s; i < e; i++) {
                if (lv[(size_t)i] > -500.0f) { sum += lv[(size_t)i]; cnt++; }
            }
            if (cnt == 0) { continue; }
            const float mean = (float)(sum / cnt);
            double sum2 = 0.0;
            int cnt2 = 0;
            for (int i = s; i < e; i++) {
                if (lv[(size_t)i] > -500.0f && lv[(size_t)i] <= mean) { sum2 += lv[(size_t)i]; cnt2++; }
            }
            est[(size_t)b] = (cnt2 > 0) ? (float)(sum2 / cnt2) : mean;
        }
        for (int b = 1; b < nb; b++) {
            if (est[(size_t)b] < -500.0f && est[(size_t)b - 1] > -500.0f) { est[(size_t)b] = est[(size_t)b - 1]; }
        }
        for (int b = nb - 2; b >= 0; b--) {
            if (est[(size_t)b] < -500.0f && est[(size_t)b + 1] > -500.0f) { est[(size_t)b] = est[(size_t)b + 1]; }
        }
        out.assign((size_t)n, -1000.0f);
        for (int i = 0; i < n; i++) {
            const float t = (((float)i + 0.5f) / (float)block) - 0.5f;
            if (t <= 0.0f) { out[(size_t)i] = est[0]; }
            else if (t >= (float)(nb - 1)) { out[(size_t)i] = est[(size_t)nb - 1]; }
            else {
                const int b0 = (int)t;
                const float fr = t - (float)b0;
                out[(size_t)i] = (est[(size_t)b0] * (1.0f - fr)) + (est[(size_t)b0 + 1] * fr);
            }
        }
    }

    static std::vector<Peak> findPeaks(const std::vector<float>& lv, double f0, double cellHz, int topN, double minSep, float minSnr) {
        std::vector<Peak> picked;
        const int n = (int)lv.size();
        if (n < 8) { return picked; }

        std::vector<float> fl;
        floorProfile(lv, fl, std::max<int>(8, (int)(100000.0 / cellHz)));

        std::vector<Peak> cand;
        int i = 1;
        while (i < n - 1) {
            if (lv[(size_t)i] > -500.0f && lv[(size_t)i] > lv[(size_t)i - 1]) {
                int j = i;
                while (j + 1 < n && lv[(size_t)j + 1] == lv[(size_t)i]) { j++; }
                if (j + 1 < n && lv[(size_t)j + 1] < lv[(size_t)i]) {
                    const int c = (i + j) / 2;
                    const float snr = lv[(size_t)i] - fl[(size_t)c];
                    if (snr >= minSnr) {
                        const float a = lv[(size_t)c - 1];
                        const float b = lv[(size_t)c];
                        const float d = lv[(size_t)c + 1];
                        double delta = 0.0;
                        float peakLevel = b;
                        const float denom = a - (2.0f * b) + d;
                        if (a > -500.0f && d > -500.0f && b >= a && b >= d && denom < -1e-6f) {
                            delta = std::clamp<double>(0.5 * (double)(a - d) / (double)denom, -0.5, 0.5);
                            peakLevel = b - (0.25f * (a - d) * (float)delta);
                        }
                        Peak p;
                        p.freq = f0 + (((double)c + 0.5 + delta) * cellHz);
                        p.level = peakLevel;
                        p.snr = snr;
                        cand.push_back(p);
                    }
                }
                i = j + 1;
            }
            else {
                i++;
            }
        }

        std::sort(cand.begin(), cand.end(), [](const Peak& x, const Peak& y) { return x.level > y.level; });
        for (const Peak& p : cand) {
            if ((int)picked.size() >= topN) { break; }
            bool ok = true;
            for (const Peak& q : picked) {
                if (fabs(p.freq - q.freq) < minSep) { ok = false; break; }
            }
            if (ok) { picked.push_back(p); }
        }
        return picked;
    }
    // [PEAKS-END]

    // ---------------------------------------------------------------- state
    std::string name;
    bool enabled = true;
    Settings st;
    const double dcSkipHz = 40000.0; // the RTL DC spike has wide skirts, 20 kHz was not enough
    bool detached = false;

    std::atomic<bool> running{ false };
    std::atomic<bool> stopReq{ false };
    std::atomic<float> progress{ 0.0f };
    bool perStepDS = false;
    Ask ask = ASK_NONE;
    bool openAsk = false;
    bool confirmClear = false;

    std::mutex resMtx;
    std::string status = "Idle";
    std::vector<Peak> results;
    std::vector<float> plotData;
    int64_t lastRunTime = 0;
    std::string exportMsg;
    std::string gainMsg;
    std::vector<std::string> gainLog;

    std::mutex histMtx;
    std::vector<Run> history;
    std::atomic<int> histVersion{ 0 };
    std::vector<StableSig> stable;
    std::array<double, 8> stableKey = { -1, -1, -1, -1, -1, -1, -1, -1 };

    std::vector<std::string> presetNames;
    int presetId = 0;
    char presetNameBuf[64] = "";
    int histIdx = 0;  // 0 = newest saved sweep
    int cmpBack = 1;  // compare with the sweep N positions older (0 = no comparison)

    double binHzCache = 1.0;
    std::thread worker;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    const std::string root = (std::string)core::args["root"];
    config.setPath(root + "/band_ranker_config.json");
    config.load(def);
    config.enableAutoSave();
    histConfig.setPath(root + "/band_ranker_history.json");
    histConfig.load(def);
    histConfig.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new BandRankerModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (BandRankerModule*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
    histConfig.disableAutoSave();
    histConfig.save();
}
