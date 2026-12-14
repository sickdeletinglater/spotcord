#pragma once

#include "imgui.h"

namespace spotcord {

struct App;

namespace ui {

extern ImFont* fontBody;
extern ImFont* fontSmall;
extern ImFont* fontHeader;
extern ImFont* fontLabel;
extern ImFont* fontDisplay;
extern ImFont* fontLyric;
extern ImFont* fontLyricSmall;

void init();

struct Frame {
    bool minimize = false;
    bool close = false;
    // a panel is up: the frame underneath must not start a window drag
    bool modal = false;
};

Frame draw(App& app);

} // namespace ui
} // namespace spotcord
