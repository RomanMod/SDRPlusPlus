#pragma once
#include <imgui.h>
#include <imgui_internal.h>
#include <stdint.h>

class FrequencySelect {
public:
    FrequencySelect();
    void init();
    void draw();
    void setFrequency(int64_t freq);

    uint64_t frequency;
    bool frequencyChanged = false;
    bool digitHovered = false;

    bool limitFreq;
    uint64_t minFreq;
    uint64_t maxFreq;

private:
    void onPosChange();
    void onResize();
    void incrementDigit(int i);
    void decrementDigit(int i);
    void moveCursorToDigit(int i);

    // [FEATURE] Auto-repeat: while the upper half (up arrow) or the lower half (down arrow) of a digit is held,
    // the digit keeps ticking. Starts after 0.45 s, then 7 ticks/s, 12/s after 1.5 s and 25/s after 3 s.
    int holdDigit = -1;
    int holdDir = 0; // +1 up, -1 down, 0 = nothing is held
    double holdStartTime = 0.0;
    double holdLastTick = 0.0;

    ImVec2 widgetPos;
    ImVec2 lastWidgetPos;

    int digits[12];
    ImVec2 digitBottomMins[12];
    ImVec2 digitTopMins[12];
    ImVec2 digitBottomMaxs[12];
    ImVec2 digitTopMaxs[12];

    char buf[100];
};