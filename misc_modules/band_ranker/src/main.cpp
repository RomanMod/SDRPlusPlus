#include <imgui.h>
#include <module.h>
#include <core.h>
#include <config.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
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
    int settleMs = 300;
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
        j["skipDC"] = skipDC; j["dsBranch"] = dsBranch; j["warnLowBand"] = warnLowBand; j["autoSwitchDS"] = autoSwitchDS; j["dongle"] = dongle; j["gainDb"] = gainDb; j["useGain"] = useGain; j["autoGainEach"] = autoGainEach;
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
        get(j, "autoSwitchDS", autoSwitchDS); get(j, "dongle", dongle); get(j, "gainDb", gainDb); get(j, "useGain", useGain); get(j, "autoGainEach", autoGainEach); get(j, "repeatMin", repeatMin); get(j, "recordHistory", recordHistory);
        get(j, "stableDays", stableDays); get(j, "stableMinPresence", stableMinPresence); get(j, "stableRankBySnr", stableRankBySnr);
        resId = std::clamp<int>(resId, 0, 4);
        topN = std::clamp<int>(topN, 1, 50);
        dsBranch = std::clamp<int>(dsBranch, 1, 2);
        dongle = std::clamp<int>(dongle, 0, 2);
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
        refreshPresetNames();

        gui::menu.registerEntry(name, menuHandler, this, NULL);
    }

    ~BandRankerModule() {
        gui::menu.removeEntry(name);
        stopAndJoin();
        saveCurrent();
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
    static void rtlSetDS(int m) {
        core::modComManager.callInterface("rtl_sdr_ctl", 1, &m, NULL);
    }
    static float rtlGetGain() {
        float g = -1.0f;
        core::modComManager.callInterface("rtl_sdr_ctl", 5, NULL, &g);
        return g;
    }
    static void rtlSetGain(float g) {
        core::modComManager.callInterface("rtl_sdr_ctl", 6, &g, NULL);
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

    // ------------------------------------------------------------------ UI
    static void menuHandler(void* ctx) {
        BandRankerModule* _this = (BandRankerModule*)ctx;
        Settings& st = _this->st;
        const float w = ImGui::GetContentRegionAvail().x;
        const bool running = _this->running;
        bool ch = false;

        // ---- Dongle hints (RTL-SDR only)
        const bool rtl = rtlSelected();
        const int kind = rtl ? _this->dongleKind() : 0;
        if (rtl && kind == 2) {
            // RTL-SDR Blog V4: built-in upconverter, the driver switches it on by itself below 28.8 MHz
            if (rtlGetDS() != 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "RTL-SDR Blog V4: Direct Sampling is ON. It bypasses the built-in upconverter, keep it OFF.");
                if (!running && ImGui::Button("Disable Direct Sampling##br_v4_off", ImVec2(w, 0))) { rtlSetDS(0); }
            }
            if (st.startFreq < 500000.0) {
                ImGui::TextWrapped("Note: the V4 is specified from 500 kHz, below that reception is weak.");
            }
        }
        else if (rtl && kind == 1 && st.warnLowBand) {
            const int ds = rtlGetDS();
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
        }

        if (ImGui::CollapsingHeader("Dongle and Direct Sampling (RTL-SDR)##br_h2")) {
            ImGui::LeftLabel("Dongle");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            ch |= ImGui::Combo("##br_dongle", &st.dongle, "Auto-detect\0" "Generic RTL (Direct Sampling below 24 MHz)\0" "RTL-SDR Blog V4 (built-in upconverter)\0");
            if (!rtl) { ImGui::TextWrapped("RTL-SDR is not the selected source: no hints, no switching."); }
            else if (kind == 2) { ImGui::TextWrapped("RTL-SDR Blog V4: Direct Sampling stays OFF. Reminders about I/Q are disabled."); }
            else if (kind == 1) { ImGui::TextWrapped("Generic RTL-SDR: Direct Sampling is needed below 24 MHz."); }
            else { ImGui::TextWrapped("Dongle type is not known yet. Press Play once, or choose the type manually."); }
            ch |= ImGui::Checkbox("Remind me below 24 MHz (generic dongle)##br_warn", &st.warnLowBand);
            ch |= ImGui::Checkbox("Switch automatically, don't ask##br_auto", &st.autoSwitchDS);
            ImGui::LeftLabel("Branch (generic)");
            ImGui::SetNextItemWidth(w - ImGui::GetCursorPosX());
            int b = st.dsBranch - 1;
            if (ImGui::Combo("##br_branch", &b, "I branch\0" "Q branch (RTL-SDR Blog V3)\0")) { st.dsBranch = b + 1; ch = true; }
        }

        if (ImGui::CollapsingHeader("Gain (RTL-SDR)##br_hg")) {
            if (!rtl) {
                ImGui::TextWrapped("RTL-SDR is not the selected source.");
            }
            else {
                const float g = rtlGetGain();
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

        _this->drawAskPopup();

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
            if (ImGui::BeginTabItem("History##br_t3")) {
                drawHistoryTab(width);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        if (!exportMsg.empty()) { ImGui::TextWrapped("%s", exportMsg.c_str()); }
    }

    void drawLastTab(float width, const std::vector<Peak>& res, int64_t lastT) {
        if (res.empty()) {
            ImGui::TextUnformatted("No results yet.");
            return;
        }
        if (ImGui::Button("Copy##br_copy", ImVec2(width * 0.48f, 0))) { ImGui::SetClipboardText(csvLast(res, lastT).c_str()); }
        ImGui::SameLine();
        if (ImGui::Button("Export CSV##br_exp1", ImVec2(width * 0.48f, 0))) {
            exportMsg = writeExport("band_ranker_last_" + fmtTime(lastT, "%Y%m%d_%H%M%S") + ".csv", csvLast(res, lastT));
        }
        if (ImGui::BeginTable("##br_table", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("#");
            ImGui::TableSetupColumn("Frequency");
            ImGui::TableSetupColumn("Level");
            ImGui::TableSetupColumn("SNR");
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < res.size(); i++) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                char lbl[32];
                snprintf(lbl, sizeof(lbl), "%d##br_row%d", (int)i + 1, (int)i);
                if (ImGui::Selectable(lbl, false, ImGuiSelectableFlags_SpanAllColumns) && !running) {
                    tuner::normalTuning(gui::waterfall.selectedVFO, res[i].freq);
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%.4f MHz", res[i].freq / 1e6);
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%.1f dB", res[i].level);
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%.1f", res[i].snr);
            }
            ImGui::EndTable();
        }
    }

    // Pages through the saved sweeps (newest first) and compares the shown one with an older one
    void drawHistoryTab(float width) {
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
            ImGui::TextWrapped("No saved sweeps yet. Every finished sweep is saved automatically (see Repeat and history).");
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
        ImGui::Combo("##br_cmp", &cmpBack, "Nothing\0" "1 sweep older\0" "2 sweeps older\0" "3 sweeps older\0");

        std::vector<CmpRow> rows;
        float avg = 0.0f;
        int common = 0;
        if (haveB) {
            compareRuns(a, b, st.minSepHz, st.topN, rows, avg, common);
            ImGui::TextWrapped("Baseline: %s", fmtTime(b.t, "%Y-%m-%d %H:%M").c_str());
            if (a.ds != b.ds) {
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "Direct Sampling differed, levels are not comparable.");
            }
            if (a.gain >= 0.0f && b.gain >= 0.0f && fabsf(a.gain - b.gain) > 1.0f) {
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "Gain differed (%.1f vs %.1f dB), levels are not comparable.", a.gain, b.gain);
            }
            if (common > 0) {
                ImGui::TextColored(avg >= 0.0f ? ImVec4(0.4f, 1.0f, 0.4f, 1.0f) : ImVec4(1.0f, 0.45f, 0.4f, 1.0f),
                                   "Average change: %+.1f dB over %d common signals", avg, common);
            }
            else {
                ImGui::TextUnformatted("No common signals with the baseline.");
            }
        }
        else {
            for (size_t i = 0; i < a.peaks.size() && (int)i < st.topN; i++) {
                CmpRow r;
                r.freq = a.peaks[i].freq; r.level = a.peaks[i].level; r.delta = 0.0f; r.status = 3;
                rows.push_back(r);
            }
        }

        if (ImGui::Button("Export CSV##br_exp3", ImVec2(width, 0))) {
            exportMsg = writeExport("band_ranker_history_" + fmtTime(a.t, "%Y%m%d_%H%M%S") + ".csv", csvCompare(rows, a.t, haveB ? b.t : 0));
        }

        if (ImGui::BeginTable("##br_table3", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("#");
            ImGui::TableSetupColumn("Frequency");
            ImGui::TableSetupColumn("Level");
            ImGui::TableSetupColumn(haveB ? "Change" : "");
            ImGui::TableHeadersRow();
            int rank = 0;
            for (size_t i = 0; i < rows.size(); i++) {
                const CmpRow& r = rows[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                char lbl[32];
                if (r.status == 2) { snprintf(lbl, sizeof(lbl), "gone##br_hrow%d", (int)i); }
                else { snprintf(lbl, sizeof(lbl), "%d##br_hrow%d", ++rank, (int)i); }
                if (ImGui::Selectable(lbl, false, ImGuiSelectableFlags_SpanAllColumns) && !running) {
                    tuner::normalTuning(gui::waterfall.selectedVFO, r.freq);
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%.4f MHz", r.freq / 1e6);
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%.1f dB", r.level);
                ImGui::TableSetColumnIndex(3);
                if (!haveB || r.status == 3) { ImGui::TextUnformatted("-"); }
                else if (r.status == 1) { ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "new"); }
                else if (r.status == 2) { ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "was here"); }
                else if (r.delta >= 1.0f) { ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%+.1f", r.delta); }
                else if (r.delta <= -1.0f) { ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%+.1f", r.delta); }
                else { ImGui::Text("%+.1f", r.delta); }
            }
            ImGui::EndTable();
        }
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
            ImGui::TextWrapped("Nothing stable yet. Needs at least 2 saved sweeps of this range; signals must be seen in at least %d%% of them.", st.stableMinPresence);
            return;
        }
        if (ImGui::Button("Copy##br_copy2", ImVec2(width * 0.48f, 0))) { ImGui::SetClipboardText(csvStable(stable).c_str()); }
        ImGui::SameLine();
        if (ImGui::Button("Export CSV##br_exp2", ImVec2(width * 0.48f, 0))) {
            exportMsg = writeExport("band_ranker_stable_" + fmtTime((int64_t)time(NULL), "%Y%m%d_%H%M%S") + ".csv", csvStable(stable));
        }
        if (ImGui::BeginTable("##br_table2", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("#");
            ImGui::TableSetupColumn("Frequency");
            ImGui::TableSetupColumn("Seen");
            ImGui::TableSetupColumn("Level");
            ImGui::TableSetupColumn("SNR");
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < stable.size(); i++) {
                const StableSig& s = stable[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                char lbl[32];
                snprintf(lbl, sizeof(lbl), "%d##br_srow%d", (int)i + 1, (int)i);
                if (ImGui::Selectable(lbl, false, ImGuiSelectableFlags_SpanAllColumns) && !running) {
                    tuner::normalTuning(gui::waterfall.selectedVFO, s.freq);
                }
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%.4f MHz", s.freq / 1e6);
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%d/%d", s.present, s.covered);
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%.1f +-%.1f", s.medLevel, s.sdLevel);
                ImGui::TableSetColumnIndex(4);
                ImGui::Text("%.1f", s.medSnr);
            }
            ImGui::EndTable();
        }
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
            const std::string dir = (std::string)core::args["root"] + "/band_ranker";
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
        const double usable = BW * 0.8;
        const Settings S = st;

        std::vector<double> centers;
        if ((S.stopFreq - S.startFreq) <= usable) { centers.push_back(0.5 * (S.startFreq + S.stopFreq)); }
        else {
            centers.push_back(S.startFreq + (usable / 2.0));
            centers.push_back(0.5 * (S.startFreq + S.stopFreq));
            centers.push_back(S.stopFreq - (usable / 2.0));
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
        const bool repeat = (st.repeatMin > 0);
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

        const Settings S = st; // snapshot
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
        const double usable = BW * 0.8;
        const double skip = S.skipDC ? dcSkipHz : 0.0;

        std::vector<double> centers;
        if ((f1 - f0) <= usable) {
            centers.push_back(0.5 * (f0 + f1));
        }
        else {
            const double first = f0 + (usable / 2.0);
            const double last = f1 - (usable / 2.0);
            const double step = S.skipDC ? std::max<double>((usable / 2.0) - skip, cellHz) : usable;
            const int n = std::max<int>(2, (int)ceil((last - first) / step) + 1);
            for (int i = 0; i < n; i++) {
                centers.push_back(first + ((last - first) * (double)i / (double)(n - 1)));
            }
        }

        std::vector<float> level((size_t)nCells, -1000.0f);
        std::vector<float> acc;
        int failedSteps = 0;
        const int dsAtStart = rtl ? rtlGetDS() : 0;

        for (size_t s = 0; s < centers.size() && !stopReq; s++) {
            const double c = centers[s];
            char msg[96];
            snprintf(msg, sizeof(msg), "Sweeping %.3f MHz (step %d/%d)", c / 1e6, (int)s + 1, (int)centers.size());
            setStatus(msg);

            if (perStepDS && rtl && kind == 1) {
                const int want = (c < LOW_BAND_LIMIT) ? S.dsBranch : 0;
                if (rtlGetDS() != want) { rtlSetDS(want); }
            }
            tuneTo(c);
            if (!sleepMs(S.settleMs)) { break; }

            const double uLo = std::max<double>(f0, c - (usable / 2.0));
            const double uHi = std::min<double>(f1, c + (usable / 2.0));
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

            if (lines == 0) { failedSteps++; continue; }

            for (int k = 0; k < cn; k++) {
                const double fc = f0 + (((double)(cA + k) + 0.5) * cellHz);
                if (skip > 0.0 && fabs(fc - c) < skip) { continue; }
                const float avg = acc[(size_t)k] / (float)lines;
                float& dst = level[(size_t)(cA + k)];
                if (avg > dst) { dst = avg; }
            }

            progress = (float)(s + 1) / (float)centers.size();
            updatePlot(level);
        }

        // Back to where the user was
        if (perStepDS && rtl && rtlGetDS() != origDS) { rtlSetDS(origDS); }
        tuneTo(origCenter);

        // Rank (keep up to 50 for the history, show topN)
        std::vector<Peak> all = findPeaks(level, f0, cellHz, 50, S.minSepHz, S.minSnrDb);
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

        char msg[160];
        if (stopReq) {
            snprintf(msg, sizeof(msg), "Stopped. %d signals found in the scanned part (not saved to history).", (int)shown.size());
        }
        else if (!complete) {
            snprintf(msg, sizeof(msg), "Done, %d signals. %d step(s) got no data (check that the source is running).", (int)shown.size(), failedSteps);
        }
        else {
            snprintf(msg, sizeof(msg), "Done: %d signals in %.3f-%.3f MHz.", (int)shown.size(), f0 / 1e6, f1 / 1e6);
        }
        setStatus(msg);
        progress = 1.0f;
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
    const double dcSkipHz = 20000.0;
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
