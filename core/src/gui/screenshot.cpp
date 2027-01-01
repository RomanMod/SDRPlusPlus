#include <gui/screenshot.h>
#include <gui/style.h>
#include <core.h>
#include <utils/flog.h>
#include <utils/opengl_include_code.h>
#include <imgui.h>
#ifdef __ANDROID__
#include <android_backend.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

namespace screenshot {
    enum State { IDLE, CAPTURE, EDIT, SAVE_ASKED, SAVING };

    struct Item {
        bool isText;
        ImU32 color;
        int size;
        std::vector<ImVec2> points; // a stroke, or the one place of a text
        std::string text;
    };

    static const ImU32 COLORS[] = { IM_COL32(255, 40, 40, 255), IM_COL32(255, 225, 30, 255), IM_COL32(40, 230, 70, 255),
                                    IM_COL32(40, 140, 255, 255), IM_COL32(255, 255, 255, 255), IM_COL32(0, 0, 0, 255) };

    static State state = IDLE;
    static GLuint texture = 0;
    static int picW = 0, picH = 0;
    static std::vector<Item> items;
    static int color = 0, size = 5;
    static char text[256] = "";
    static bool textMode = false, barBottom = false, drawing = false;
    static std::string message;
    static bool cropMode = false, cropping = false, hasCrop = false;
    static ImVec2 cropA, cropB; // opposite corners of the chosen area

    void request() {
        if (state == IDLE) { state = CAPTURE; }
    }

    bool active() { return state == EDIT || state == SAVE_ASKED || state == SAVING; }

    // ------------------------------------------------------------------------------------------ PNG without any library
    static uint32_t crc(const uint8_t* d, size_t n, uint32_t c) {
        static uint32_t table[256];
        static bool made = false;
        if (!made) {
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t v = i;
                for (int k = 0; k < 8; k++) { v = (v & 1) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1); }
                table[i] = v;
            }
            made = true;
        }
        for (size_t i = 0; i < n; i++) { c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8); }
        return c;
    }

    static void put32(std::vector<uint8_t>& v, uint32_t x) {
        v.push_back((uint8_t)(x >> 24));
        v.push_back((uint8_t)(x >> 16));
        v.push_back((uint8_t)(x >> 8));
        v.push_back((uint8_t)x);
    }

    static void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
        put32(png, (uint32_t)data.size());
        const size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        put32(png, crc(png.data() + start, png.size() - start, 0xFFFFFFFFu) ^ 0xFFFFFFFFu);
    }

    // rgba is bottom-up, as OpenGL gives it. The data is stored uncompressed (a few MB per picture)
    static bool writePng(const std::string& path, const uint8_t* rgba, int w, int h) {
        std::vector<uint8_t> raw;
        raw.reserve((size_t)h * (1 + ((size_t)w * 3)));
        for (int y = h - 1; y >= 0; y--) {
            raw.push_back(0); // no filter
            const uint8_t* row = rgba + ((size_t)y * (size_t)w * 4);
            for (int x = 0; x < w; x++) { raw.insert(raw.end(), row + (x * 4), row + (x * 4) + 3); }
        }
        std::vector<uint8_t> z;
        z.push_back(0x78);
        z.push_back(0x01);
        for (size_t pos = 0; pos < raw.size();) {
            const size_t len = std::min<size_t>(65535, raw.size() - pos);
            z.push_back((pos + len == raw.size()) ? 1 : 0);
            z.push_back((uint8_t)(len & 0xFF));
            z.push_back((uint8_t)(len >> 8));
            z.push_back((uint8_t)(~len & 0xFF));
            z.push_back((uint8_t)((~len >> 8) & 0xFF));
            z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + len);
            pos += len;
        }
        uint32_t a = 1, b = 0;
        for (uint8_t c : raw) {
            a = (a + c) % 65521;
            b = (b + a) % 65521;
        }
        put32(z, (b << 16) | a);

        std::vector<uint8_t> png = { 137, 80, 78, 71, 13, 10, 26, 10 };
        std::vector<uint8_t> head;
        put32(head, (uint32_t)w);
        put32(head, (uint32_t)h);
        const uint8_t tail[5] = { 8, 2, 0, 0, 0 }; // 8 bit RGB
        head.insert(head.end(), tail, tail + 5);
        chunk(png, "IHDR", head);
        chunk(png, "IDAT", z);
        chunk(png, "IEND", std::vector<uint8_t>());

        FILE* f = fopen(path.c_str(), "wb");
        if (f == NULL) { return false; }
        const bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
        fclose(f);
        return ok;
    }

    static std::vector<uint8_t> readScreen(int w, int h) {
        std::vector<uint8_t> px((size_t)w * (size_t)h * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        return px;
    }

    static void save(int w, int h) {
        std::vector<uint8_t> px = readScreen(w, h);
        if (hasCrop) { // only the chosen area (the rows of px run bottom-up)
            const int x0 = std::clamp<int>((int)std::min(cropA.x, cropB.x), 0, w - 1), x1 = std::clamp<int>((int)std::max(cropA.x, cropB.x), x0 + 1, w);
            const int y0 = std::clamp<int>((int)std::min(cropA.y, cropB.y), 0, h - 1), y1 = std::clamp<int>((int)std::max(cropA.y, cropB.y), y0 + 1, h);
            std::vector<uint8_t> part((size_t)(x1 - x0) * (size_t)(y1 - y0) * 4);
            for (int row = 0; row < y1 - y0; row++) {
                memcpy(&part[(size_t)row * (x1 - x0) * 4], &px[((size_t)(h - y1 + row) * w + x0) * 4], (size_t)(x1 - x0) * 4);
            }
            px.swap(part);
            w = x1 - x0;
            h = y1 - y0;
        }
        const std::string dir = (std::string)core::args["root"] + "/screenshots";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        char name[64];
        const time_t now = time(NULL);
        strftime(name, sizeof(name), "/sdrpp_%Y%m%d_%H%M%S.png", localtime(&now));
        const std::string path = dir + name;
        if (writePng(path, px.data(), w, h)) {
            message = "Saved: " + path;
#ifdef __ANDROID__
            const std::string shown = backend::savePicture(path); // into the phone's Pictures, where the gallery looks
            if (!shown.empty()) {
                message = "Saved to " + shown;
                remove(path.c_str());
            }
#endif
        }
        else { message = "Could not save to " + path; }
        flog::info("screenshot: {0}", message);
    }

    void afterRender(int w, int h) {
        if (state == CAPTURE) {
            std::vector<uint8_t> px = readScreen(w, h);
            // the texture is kept upright: turn the rows over
            std::vector<uint8_t> up(px.size());
            for (int y = 0; y < h; y++) { memcpy(&up[(size_t)y * w * 4], &px[(size_t)(h - 1 - y) * w * 4], (size_t)w * 4); }
            for (size_t i = 3; i < up.size(); i += 4) { up[i] = 255; }
            if (texture == 0) { glGenTextures(1, &texture); }
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, up.data());
            picW = w;
            picH = h;
            items.clear();
            textMode = drawing = false;
            cropMode = cropping = hasCrop = false;
            message.clear();
            state = EDIT;
        }
        else if (state == SAVING) {
            save(w, h);
            state = EDIT;
        }
    }

    // ------------------------------------------------------------------------------------------ the editor
    static void paintItems(ImDrawList* dl) {
        const float ui = style::uiScale;
        for (const Item& it : items) {
            if (it.points.empty()) { continue; }
            if (it.isText) {
                const float fs = (12.0f + (3.0f * (float)it.size)) * ui;
                const ImVec2 p = it.points[0];
                const ImU32 shadow = (it.color == IM_COL32(0, 0, 0, 255)) ? IM_COL32(255, 255, 255, 220) : IM_COL32(0, 0, 0, 220);
                dl->AddText(ImGui::GetFont(), fs, ImVec2(p.x + (1.5f * ui), p.y + (1.5f * ui)), shadow, it.text.c_str());
                dl->AddText(ImGui::GetFont(), fs, p, it.color, it.text.c_str());
                continue;
            }
            const float th = (float)it.size * ui;
            for (size_t i = 0; i < it.points.size(); i++) {
                if (i > 0) { dl->AddLine(it.points[i - 1], it.points[i], it.color, th); }
                dl->AddCircleFilled(it.points[i], th * 0.5f, it.color); // round joints and ends
            }
        }
    }

    void draw() {
        // "Save" was tapped in the frame before: this one is drawn without the buttons and is the one that gets saved. (The frame of the
        // tap already has the buttons on it.)
        if (state == SAVE_ASKED) { state = SAVING; }

        const float ui = style::uiScale;
        const ImVec2 screen = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(screen);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::Begin("##sdrpp_shot", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollWithMouse);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddImage((ImTextureID)(uintptr_t)texture, ImVec2(0, 0), ImVec2((float)picW, (float)picH));
        paintItems(dl);
        if (state == SAVING) { // this frame is the one that gets saved: no buttons on it
            ImGui::End();
            ImGui::PopStyleVar(2);
            return;
        }

        const float gap = 6.0f * ui;
        const float bh = 30.0f * ui;
        const float barH = (2.0f * bh) + (3.0f * gap) + (message.empty() ? 0.0f : ImGui::GetTextLineHeight() + gap);
        const float top = barBottom ? (screen.y - barH) : 0.0f;
        // the chosen area: what is outside of it is dimmed
        if (hasCrop || cropping) {
            const ImVec2 lo(std::min(cropA.x, cropB.x), std::min(cropA.y, cropB.y)), hi(std::max(cropA.x, cropB.x), std::max(cropA.y, cropB.y));
            const ImU32 dim = IM_COL32(0, 0, 0, 140);
            dl->AddRectFilled(ImVec2(0, 0), ImVec2(screen.x, lo.y), dim);
            dl->AddRectFilled(ImVec2(0, hi.y), ImVec2(screen.x, screen.y), dim);
            dl->AddRectFilled(ImVec2(0, lo.y), ImVec2(lo.x, hi.y), dim);
            dl->AddRectFilled(ImVec2(hi.x, lo.y), ImVec2(screen.x, hi.y), dim);
            dl->AddRect(lo, hi, IM_COL32(255, 255, 255, 255), 0.0f, 0, 1.5f * ui);
        }
        dl->AddRectFilled(ImVec2(0, top), ImVec2(screen.x, top + barH), IM_COL32(25, 25, 25, 235));

        // row 1: colours, size, undo, save, close
        float x = gap;
        const float y1 = top + gap;
        {
            ImGui::SetCursorPos(ImVec2(x, y1));
            if (ImGui::Button("Full##shot", ImVec2(44.0f * ui, bh))) { hasCrop = cropMode = cropping = false; }
            x += (44.0f * ui) + gap;
            ImGui::SetCursorPos(ImVec2(x, y1));
            const bool lit = cropMode || hasCrop;
            if (lit) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.5f, 0.2f, 1.0f)); }
            if (ImGui::Button("Crop##shot", ImVec2(48.0f * ui, bh))) {
                cropMode = true;
                textMode = false;
            }
            if (lit) { ImGui::PopStyleColor(); }
            x += (48.0f * ui) + gap;
        }
        for (int i = 0; i < 6; i++) {
            ImGui::SetCursorPos(ImVec2(x, y1));
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##c", ImVec2(bh, bh))) { color = i; }
            ImGui::PopID();
            dl->AddRectFilled(ImVec2(x, y1), ImVec2(x + bh, y1 + bh), COLORS[i], 4.0f * ui);
            dl->AddRect(ImVec2(x, y1), ImVec2(x + bh, y1 + bh), (i == color) ? IM_COL32(255, 255, 255, 255) : IM_COL32(110, 110, 110, 255), 4.0f * ui, 0, (i == color) ? (3.0f * ui) : ui);
            x += bh + gap;
        }
        auto button = [&](const char* label, float width, float y) {
            ImGui::SetCursorPos(ImVec2(x, y));
            const bool hit = ImGui::Button(label, ImVec2(width, bh));
            x += width + gap;
            return hit;
        };
        if (button("-##shot_thin", bh, y1)) { size = std::max<int>(1, size - 1); }
        {
            char t[16];
            snprintf(t, sizeof(t), "%d", size);
            dl->AddText(ImVec2(x + (4.0f * ui), y1 + ((bh - ImGui::GetTextLineHeight()) / 2.0f)), IM_COL32(255, 255, 255, 255), t);
            x += (24.0f * ui);
        }
        if (button("+##shot_thick", bh, y1)) { size = std::min<int>(20, size + 1); }
        if (button("Undo##shot", 52.0f * ui, y1) && !items.empty()) { items.pop_back(); }
        if (button("Save##shot", 52.0f * ui, y1)) { state = SAVE_ASKED; }
        if (button("Close##shot", 52.0f * ui, y1)) { state = IDLE; }

        // row 2: text, and moving the bar out of the way
        x = gap;
        const float y2 = y1 + bh + gap;
        ImGui::SetCursorPos(ImVec2(x, y2));
        ImGui::SetNextItemWidth(screen.x * 0.45f);
        ImGui::InputText("##shot_text", text, sizeof(text));
        x += (screen.x * 0.45f) + gap;
        const bool wasText = textMode;
        if (wasText) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.15f, 0.5f, 0.2f, 1.0f)); }
        if (button("Put text##shot", 70.0f * ui, y2)) { textMode = !textMode; }
        if (wasText) { ImGui::PopStyleColor(); }
        if (button("Move bar##shot", 74.0f * ui, y2)) { barBottom = !barBottom; }
        if (textMode) { dl->AddText(ImVec2(x, y2 + ((bh - ImGui::GetTextLineHeight()) / 2.0f)), IM_COL32(255, 220, 80, 255), text[0] ? "tap the picture" : "type first"); }
        if (!message.empty()) { dl->AddText(ImVec2(gap, y2 + bh + gap), IM_COL32(120, 230, 120, 255), message.c_str()); }

        // drawing with the finger, anywhere outside the bar
        const ImVec2 mp = ImGui::GetMousePos();
        const bool inBar = mp.y >= top && mp.y <= top + barH;
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !inBar) {
            if (cropMode) {
                cropA = cropB = mp;
                cropping = true;
                hasCrop = false;
            }
            else if (!textMode) {
                items.push_back({ false, COLORS[color], size, { mp }, "" });
                drawing = true;
            }
            else if (text[0]) {
                items.push_back({ true, COLORS[color], size, { mp }, text });
                drawing = true;
            }
        }
        if (drawing && ImGui::IsMouseDown(ImGuiMouseButton_Left) && !items.empty()) {
            Item& it = items.back();
            if (it.isText) { it.points[0] = mp; } // the text follows the finger until it is lifted
            else {
                const ImVec2 last = it.points.back();
                if (std::abs(mp.x - last.x) + std::abs(mp.y - last.y) > 2.0f && it.points.size() < 4000) { it.points.push_back(mp); }
            }
        }
        if (cropping) {
            cropB = mp;
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                cropping = cropMode = false;
                hasCrop = std::abs(cropB.x - cropA.x) > 20.0f && std::abs(cropB.y - cropA.y) > 20.0f; // a tap chooses nothing
            }
        }
        if (drawing && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            drawing = false;
            textMode = false;
        }

        ImGui::End();
        ImGui::PopStyleVar(2);
    }
}
