#pragma once
#include <vector>
#include <stdint.h>
#include <string>

namespace backend {
    struct DevVIDPID {
        uint16_t vid;
        uint16_t pid;
    };

    extern const std::vector<DevVIDPID> AIRSPY_VIDPIDS;
    extern const std::vector<DevVIDPID> AIRSPYHF_VIDPIDS;
    extern const std::vector<DevVIDPID> HACKRF_VIDPIDS;
    extern const std::vector<DevVIDPID> HYDRASDR_VIDPIDS;
    extern const std::vector<DevVIDPID> RTL_SDR_VIDPIDS;

    int getDeviceFD(int& vid, int& pid, const std::vector<DevVIDPID>& allowedVidPids);

    // [FEATURE] System clipboard and the share sheet, done with JNI only (no Java/Kotlin changes). All return false on failure.
    bool setClipboardText(const char* text);

    std::string savePicture(const std::string& path); // [FEATURE] copy into Pictures/SDRPP; returns where, "" = failed

    // [FEATURE] true while two fingers are on the screen: their distance and the point between them, in pixels
    bool getPinch(float& dist, float& midX, float& midY);

    // [FEATURE] Microphones for the "Phone Mic" source (the Java side is in MainActivity.kt)
    std::string listAudioInputs();   // one "id<tab>type<tab>name" line per input
    bool ensureMicPermission();      // false = not granted yet; the dialog has been asked for
    void setBluetoothSco(bool on);   // the voice link of a Bluetooth headset
    bool getClipboardText(std::string& out);
    bool shareText(const std::string& title, const std::string& text);
}