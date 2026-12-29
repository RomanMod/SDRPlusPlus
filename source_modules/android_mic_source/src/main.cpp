// [FEATURE] The microphones of the phone (built-in, wired, USB, Bluetooth) as a signal source. Android only.
// The sound is real (one channel), so the spectrum is symmetric: 0 Hz is in the middle, the right half is the sound,
// the left half is its mirror.
#include <imgui.h>
#include <module.h>
#include <core.h>
#include <config.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>
#include <android_backend.h>
#include <aaudio/AAudio.h>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "android_mic_source",
    /* Description:     */ "Phone microphone source",
    /* Author:          */ "fork",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

// AudioDeviceInfo.TYPE_BLUETOOTH_SCO
#define TYPE_BT_SCO 7

struct MicDevice {
    int id;
    int type;
    std::string name;
};

class AndroidMicSource : public ModuleManager::Instance {
public:
    AndroidMicSource(std::string name) {
        this->name = name;
        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;
        config.acquire();
        if (config.conf.contains("device")) { wanted = config.conf["device"]; }
        config.release();
        refresh();
        sigpath::sourceManager.registerSource("Phone Mic", &handler);
    }

    ~AndroidMicSource() {
        stop(this);
        sigpath::sourceManager.unregisterSource("Phone Mic");
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    // "id <tab> type <tab> name" per line, from AudioManager. The first entry leaves the choice to the phone.
    void refresh() {
        devices.clear();
        devices.push_back({ 0, 0, "Default microphone" });
        const std::string list = backend::listAudioInputs();
        size_t pos = 0;
        while (pos < list.size()) {
            size_t end = list.find('\n', pos);
            if (end == std::string::npos) { end = list.size(); }
            const std::string line = list.substr(pos, end - pos);
            pos = end + 1;
            const size_t a = line.find('\t');
            const size_t b = (a == std::string::npos) ? std::string::npos : line.find('\t', a + 1);
            if (b == std::string::npos) { continue; }
            devices.push_back({ atoi(line.substr(0, a).c_str()), atoi(line.substr(a + 1, b - a - 1).c_str()), line.substr(b + 1) });
        }
        txt.clear();
        devId = 0;
        for (size_t i = 0; i < devices.size(); i++) {
            txt += devices[i].name;
            txt += '\0';
            if (devices[i].name == wanted) { devId = (int)i; } // by name: the numbers change when a headset reconnects
        }
    }

    static void menuSelected(void* ctx) {
        AndroidMicSource* _this = (AndroidMicSource*)ctx;
        _this->refresh();
        core::setInputSampleRate(_this->sampleRate);
    }

    static void menuDeselected(void* ctx) {}

    static void tune(double freq, void* ctx) {} // a microphone cannot be tuned

    static void start(void* ctx) {
        AndroidMicSource* _this = (AndroidMicSource*)ctx;
        if (_this->running) { return; }
        if (!backend::ensureMicPermission()) {
            _this->status = "Allow the microphone in the dialog, then press Stop and Play again.";
            return;
        }
        const MicDevice dev = _this->devices[_this->devId];
        _this->bluetooth = (dev.type == TYPE_BT_SCO);
        if (_this->bluetooth) {
            backend::setBluetoothSco(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the headset's voice link needs a moment
        }

        AAudioStreamBuilder* builder = NULL;
        if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) {
            _this->fail("Could not prepare the audio input");
            return;
        }
        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
        AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setChannelCount(builder, 1);
        AAudioStreamBuilder_setSampleRate(builder, 48000);
        AAudioStreamBuilder_setInputPreset(builder, AAUDIO_INPUT_PRESET_UNPROCESSED); // no noise suppression or gain control
        if (dev.id > 0) { AAudioStreamBuilder_setDeviceId(builder, dev.id); }
        const aaudio_result_t res = AAudioStreamBuilder_openStream(builder, &_this->input);
        AAudioStreamBuilder_delete(builder);
        if (res != AAUDIO_OK) {
            _this->input = NULL;
            _this->fail(std::string("Could not open the microphone: ") + AAudio_convertResultToText(res));
            return;
        }
        if (AAudioStream_requestStart(_this->input) != AAUDIO_OK) {
            AAudioStream_close(_this->input);
            _this->input = NULL;
            _this->fail("Could not start the microphone");
            return;
        }
        _this->sampleRate = AAudioStream_getSampleRate(_this->input);
        core::setInputSampleRate(_this->sampleRate);

        // Sound starts at 0 Hz: show that in the middle, and give the radio frequency back on stop
        _this->previousCenter = gui::waterfall.getCenterFrequency();
        gui::waterfall.setCenterFrequency(0.0);
        gui::waterfall.centerFreqMoved = true;

        _this->status = "Recording";
        _this->running = true;
        _this->worker = std::thread(&AndroidMicSource::readLoop, _this);
    }

    void fail(const std::string& why) {
        status = why;
        flog::error("android_mic_source: {0}", why);
        if (bluetooth) { backend::setBluetoothSco(false); }
    }

    void readLoop() {
        const int block = std::max<int>(128, (int)(sampleRate / 100.0));
        std::vector<float> mono((size_t)block);
        while (running) {
            const aaudio_result_t got = AAudioStream_read(input, mono.data(), block, 100000000LL);
            if (got < 0) {
                status = std::string("The microphone stopped: ") + AAudio_convertResultToText(got) + ". Press Stop and Play.";
                break;
            }
            if (got == 0) { continue; }
            for (int i = 0; i < got; i++) {
                stream.writeBuf[i].re = mono[(size_t)i];
                stream.writeBuf[i].im = 0.0f;
            }
            if (!stream.swap(got)) { break; }
        }
    }

    static void stop(void* ctx) {
        AndroidMicSource* _this = (AndroidMicSource*)ctx;
        if (!_this->running) { return; }
        _this->running = false;
        _this->stream.stopWriter();
        if (_this->worker.joinable()) { _this->worker.join(); }
        _this->stream.clearWriteStop();
        if (_this->input != NULL) {
            AAudioStream_requestStop(_this->input);
            AAudioStream_close(_this->input);
            _this->input = NULL;
        }
        if (_this->bluetooth) { backend::setBluetoothSco(false); }
        gui::waterfall.setCenterFrequency(_this->previousCenter);
        gui::waterfall.centerFreqMoved = true;
        _this->status = "Stopped";
    }

    static void menuHandler(void* ctx) {
        AndroidMicSource* _this = (AndroidMicSource*)ctx;
        if (_this->running) { SmGui::BeginDisabled(); }
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_mic_dev_", _this->name), &_this->devId, _this->txt.c_str())) {
            _this->wanted = _this->devices[_this->devId].name;
            config.acquire();
            config.conf["device"] = _this->wanted;
            config.release(true);
        }
        SmGui::FillWidth();
        if (SmGui::Button(CONCAT("Refresh the list##_mic_refr_", _this->name))) { _this->refresh(); }
        if (_this->running) { SmGui::EndDisabled(); }
        SmGui::Text(_this->status.c_str());
    }

    std::string name;
    bool enabled = true;
    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler;
    std::atomic<bool> running{ false };
    std::thread worker;
    AAudioStream* input = NULL;
    std::vector<MicDevice> devices;
    std::string txt, wanted, status = "Stopped";
    int devId = 0;
    bool bluetooth = false;
    double sampleRate = 48000.0;
    double previousCenter = 0.0;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["device"] = "";
    config.setPath(core::args["root"].s() + "/android_mic_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new AndroidMicSource(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (AndroidMicSource*)instance;
}

MOD_EXPORT void _END_() {
    config.disableAutoSave();
    config.save();
}
