#pragma once

namespace displaymenu {
    void init();
    void checkKeybinds();
    void draw(void* ctx);

    // Quick access from the side panel of the main window (the same settings as in this menu)
    bool getFFTHold();
    void setFFTHold(bool on);
    int getFFTRate();
    void setFFTRate(int rate); // FFT frames per second = lines per second of the waterfall
}