#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/tuner.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

SDRPP_MOD_INFO{
    /* Name:            */ "band_ranker",
    /* Description:     */ "Sweeps a frequency range and lists the strongest signals (top list)",
    /* Author:          */ "community",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

// [FEATURE] "Top Signals": sweeps start..stop by retuning the SDR, stitches the full-resolution FFT of every step into
// one big spectrum, then ranks the strongest peaks by level. Click a row to tune to that signal.
class BandRankerModule : public ModuleManager::Instance {
public:
    BandRankerModule(std::string name) {
        this->name = name;
        gui::menu.registerEntry(name, menuHandler, this, NULL);
    }

    ~BandRankerModule() {
        gui::menu.removeEntry(name);
        stopAndJoin();
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    struct Peak {
        double freq;
        float level;
        float snr;
    };

    static int resHz(int id) {
        static const int table[] = { 250, 500, 1000, 2500, 5000 };
        return table[std::clamp<int>(id, 0, 4)];
    }

    // ------------------------------------------------------------------ UI
    static void menuHandler(void* ctx) {
        BandRankerModule* _this = (BandRankerModule*)ctx;
        const float menuWidth = ImGui::GetContentRegionAvail().x;
        const bool running = _this->running;

        if (running) { ImGui::BeginDisabled(); }
        ImGui::LeftLabel("Start (Hz)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##br_start", &_this->startFreq, 100000.0, 1000000.0, "%0.0f")) {
            _this->startFreq = std::max<double>(0.0, round(_this->startFreq));
        }
        ImGui::LeftLabel("Stop (Hz)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##br_stop", &_this->stopFreq, 100000.0, 1000000.0, "%0.0f")) {
            _this->stopFreq = std::max<double>(0.0, round(_this->stopFreq));
        }
        ImGui::LeftLabel("Resolution");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        ImGui::Combo("##br_res", &_this->resId, "250 Hz\0" "500 Hz\0" "1 kHz\0" "2.5 kHz\0" "5 kHz\0");
        ImGui::LeftLabel("List size");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##br_topn", &_this->topN, 1, 5)) {
            _this->topN = std::clamp<int>(_this->topN, 1, 50);
        }
        ImGui::LeftLabel("Min spacing (Hz)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##br_sep", &_this->minSepHz, 1000.0, 5000.0, "%0.0f")) {
            _this->minSepHz = std::clamp<double>(round(_this->minSepHz), 0.0, 1000000.0);
        }
        ImGui::LeftLabel("Min SNR (dB)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        ImGui::SliderFloat("##br_snr", &_this->minSnrDb, 0.0f, 30.0f, "%.0f");
        ImGui::LeftLabel("Settle (ms)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##br_settle", &_this->settleMs, 50, 100)) {
            _this->settleMs = std::clamp<int>(_this->settleMs, 50, 5000);
        }
        ImGui::LeftLabel("Dwell (ms)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##br_dwell", &_this->dwellMs, 100, 500)) {
            _this->dwellMs = std::clamp<int>(_this->dwellMs, 100, 10000);
        }
        ImGui::Checkbox("Skip DC spike (overlapped steps)##br_dc", &_this->skipDC);
        if (running) { ImGui::EndDisabled(); }

        if (!running) {
            if (ImGui::Button("Start sweep##br_go", ImVec2(menuWidth, 0))) { _this->start(); }
        }
        else {
            if (ImGui::Button("Stop##br_go", ImVec2(menuWidth, 0))) { _this->stopReq = true; }
            ImGui::ProgressBar(_this->progress, ImVec2(menuWidth, 0));
        }
        {
            std::lock_guard<std::mutex> lck(_this->resMtx);
            ImGui::TextWrapped("Status: %s", _this->status.c_str());
        }

        ImGui::Checkbox("Detached window##br_detach", &_this->detached);

        if (_this->detached) {
            ImGui::SetNextWindowSize(ImVec2(380.0f * style::uiScale, 420.0f * style::uiScale), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Top signals##band_ranker_window", &_this->detached)) {
                _this->drawResults(ImGui::GetContentRegionAvail().x);
            }
            ImGui::End();
        }
        else {
            _this->drawResults(menuWidth);
        }
    }

    void drawResults(float width) {
        std::vector<Peak> res;
        std::vector<float> plot;
        {
            std::lock_guard<std::mutex> lck(resMtx);
            res = results;
            plot = plotData;
        }

        if (!plot.empty()) {
            ImGui::PlotLines("##br_plot", plot.data(), (int)plot.size(), 0, NULL, FLT_MAX, FLT_MAX, ImVec2(width, 60.0f * style::uiScale));
        }

        if (res.empty()) {
            ImGui::TextUnformatted("No results yet.");
            return;
        }

        if (ImGui::Button("Copy list##br_copy", ImVec2(width, 0))) {
            std::string txt;
            char line[96];
            for (size_t i = 0; i < res.size(); i++) {
                snprintf(line, sizeof(line), "%d\t%.4f MHz\t%.1f dB\t%.1f dB SNR\n", (int)i + 1, res[i].freq / 1e6, res[i].level, res[i].snr);
                txt += line;
            }
            ImGui::SetClipboardText(txt.c_str());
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

    // ------------------------------------------------------------- control
    void start() {
        stopAndJoin();
        if (stopFreq <= startFreq) {
            setStatus("Stop frequency must be above start frequency");
            return;
        }
        stopReq = false;
        running = true;
        progress = 0.0f;
        worker = std::thread(&BandRankerModule::sweep, this);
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

    // ---------------------------------------------------------------- sweep
    void sweep() {
        if (!gui::mainWindow.isPlaying()) {
            setStatus("Start the source first (Play button)");
            running = false;
            return;
        }
        const double BW = gui::waterfall.getBandwidth();
        if (BW <= 0.0) {
            setStatus("Unknown sample rate");
            running = false;
            return;
        }

        const double origCenter = gui::waterfall.getCenterFrequency();
        const double f0 = startFreq;
        const double f1 = stopFreq;
        const double cellHz = (double)resHz(resId);
        const int nCells = (int)ceil((f1 - f0) / cellHz);
        if (nCells < 8 || nCells > 8000000) {
            setStatus("Range too small or too large for this resolution");
            running = false;
            return;
        }
        const double usable = BW * 0.8;
        const double skip = skipDC ? dcSkipHz : 0.0;
        const int settle = settleMs;
        const int dwell = dwellMs;
        const int listSize = topN;
        const double minSep = minSepHz;
        const float minSnr = minSnrDb;

        // Tuning centers
        std::vector<double> centers;
        if ((f1 - f0) <= usable) {
            centers.push_back(0.5 * (f0 + f1));
        }
        else {
            const double first = f0 + (usable / 2.0);
            const double last = f1 - (usable / 2.0);
            const double step = skipDC ? std::max<double>((usable / 2.0) - skip, cellHz) : usable;
            const int n = std::max<int>(2, (int)ceil((last - first) / step) + 1);
            for (int i = 0; i < n; i++) {
                centers.push_back(first + ((last - first) * (double)i / (double)(n - 1)));
            }
        }

        std::vector<float> level((size_t)nCells, -1000.0f);
        std::vector<float> acc;
        int failedSteps = 0;

        for (size_t s = 0; s < centers.size() && !stopReq; s++) {
            const double c = centers[s];
            char msg[96];
            snprintf(msg, sizeof(msg), "Sweeping %.3f MHz (step %d/%d)", c / 1e6, (int)s + 1, (int)centers.size());
            setStatus(msg);

            tuneTo(c);
            if (!sleepMs(settle)) { break; }

            // Cells covered by this step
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
                    // Skip the first lines after retune (they may still hold the old frequency)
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
                if (lines >= 1 && elapsed >= dwell) { break; }
                if (elapsed >= dwell + 3000) { break; }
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
        tuneTo(origCenter);

        // Rank
        std::vector<Peak> peaks = findPeaks(level, f0, cellHz, listSize, minSep, minSnr);
        {
            std::lock_guard<std::mutex> lck(resMtx);
            results = peaks;
        }
        updatePlot(level);

        char msg[128];
        if (stopReq) {
            snprintf(msg, sizeof(msg), "Stopped. %d signals found in the scanned part.", (int)peaks.size());
        }
        else if (failedSteps > 0) {
            snprintf(msg, sizeof(msg), "Done, %d signals. %d step(s) got no data (check that the source is running).", (int)peaks.size(), failedSteps);
        }
        else {
            snprintf(msg, sizeof(msg), "Done: %d signals in %.3f-%.3f MHz.", (int)peaks.size(), f0 / 1e6, f1 / 1e6);
        }
        setStatus(msg);
        progress = 1.0f;
        running = false;
    }

    // Decimated overview of the stitched spectrum (max per bucket)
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
        // Fill blocks without data from the nearest valid neighbor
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

        // Local maxima (flat tops handled) that stand out of the noise floor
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

    // ---------------------------------------------------------------- state
    std::string name;
    bool enabled = true;

    // Settings (defaults: 1-20 MHz, top 10)
    double startFreq = 1000000.0;
    double stopFreq = 20000000.0;
    int resId = 2;
    int topN = 10;
    double minSepHz = 5000.0;
    float minSnrDb = 6.0f;
    int settleMs = 300;
    int dwellMs = 500;
    bool skipDC = true;
    double dcSkipHz = 20000.0;
    bool detached = false;

    std::atomic<bool> running{ false };
    std::atomic<bool> stopReq{ false };
    std::atomic<float> progress{ 0.0f };
    std::mutex resMtx;
    std::string status = "Idle";
    std::vector<Peak> results;
    std::vector<float> plotData;
    std::thread worker;
};

MOD_EXPORT void _INIT_() {
    // Nothing here
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new BandRankerModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (BandRankerModule*)instance;
}

MOD_EXPORT void _END_() {
    // Nothing here
}
