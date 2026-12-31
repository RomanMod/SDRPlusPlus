#pragma once

// [FEATURE] Screenshot with notes: freeze the screen, draw on it with a finger, put text on it, undo, save as PNG
namespace screenshot {
    void request();                  // take the picture of the screen at the end of this frame
    bool active();                   // the editor is open: the main window draws nothing else
    void draw();                     // the editor (call once per frame while active)
    void afterRender(int w, int h);  // backend: after the frame is rendered, before the buffers are swapped
}
