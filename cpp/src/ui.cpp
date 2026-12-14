#include "ui.h"

#include "app.h"
#include "lyrics.h"
#include "net.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>

namespace spotcord {
namespace ui {

ImFont* fontBody = nullptr;
ImFont* fontSmall = nullptr;
ImFont* fontHeader = nullptr;
ImFont* fontLabel = nullptr;
ImFont* fontDisplay = nullptr;
ImFont* fontLyric = nullptr;
ImFont* fontLyricSmall = nullptr;

namespace {

constexpr float kTitleBarHeight = 56.0f;
constexpr float kContentTop = kTitleBarHeight + 6.0f;
constexpr float kMargin = 24.0f;
// The window is fully opaque edge to edge: transparent corner pixels show as
// black whenever the DWM backdrop is not composited. Windows rounds the frame.
constexpr float kWindowRounding = 0.0f;
constexpr float kSettingsInset = 16.0f;
constexpr float kCardPadding = 20.0f;
constexpr float kCardRounding = 12.0f;
constexpr float kArtRounding = 12.0f;
constexpr float kControlRounding = 10.0f;
constexpr float kButtonRounding = 10.0f;

const ImU32 kText = IM_COL32(243, 243, 246, 255);
const ImU32 kTextSoft = IM_COL32(203, 203, 214, 255);
const ImU32 kTextMuted = IM_COL32(0x9A, 0x96, 0xA8, 255);
const ImU32 kTextFaint = IM_COL32(92, 92, 107, 255);

// flat surfaces: one card tone, one hairline border, everywhere
const ImU32 kSurface = IM_COL32(0x13, 0x12, 0x17, 255);
const ImU32 kSurfaceHover = IM_COL32(0x1E, 0x1C, 0x24, 255);
const ImU32 kSurfaceBorder = IM_COL32(255, 255, 255, 15); // rgba(255, 255, 255, 0.06)

float g_animScale = 1.0f;
float g_cardRadius = 12.0f;
float g_lyricSize = 25.0f;
float g_panelOpacity = 1.0f;
float g_ambient = 1.0f;

struct Anim {
    float hover = 0.0f;
    float press = 0.0f;
    float value = 0.0f;
};

std::unordered_map<ImGuiID, Anim> g_anims;
std::unordered_map<ImGuiID, float> g_secretHover;

bool g_lyricsEditorOpen = false;
std::string g_lyricsEditorTitle;
std::string g_lyricsEditorArtist;
char g_lyricsEditorText[8192] = {0};
int g_tab = 0;
float g_clock = 0.0f;

struct LyricMotion {
    int index = -2;
    // the strip of lines slides toward the current index instead of snapping:
    // this is the animated line position the whole card is drawn around
    float position = 0.0f;
};

LyricMotion g_lyric;

int g_funIndex = -1;
float g_funAlpha = 0.0f;

const char* kFunLines[] = {
    "no lyrics for this one",
    "you are going to have to guess",
    "no lyrics found - hum along",
    "this one is a mystery",
    "the lyrics are hiding somewhere",
    "your guess is as good as mine",
    "no words, only vibes",
    "silence, but make it music",
};

constexpr int kFunLineCount = 8;

// One placeholder line per song: the same track always gets the same line, and
// it stays put for as long as the track is playing.
int funLineForSong(const Update& update)
{
    unsigned int hash = 2166136261u;
    const std::string seed = update.title + "\n" + update.artist;
    for (unsigned char c : seed)
    {
        hash ^= c;
        hash *= 16777619u;
    }
    return static_cast<int>(hash % static_cast<unsigned int>(kFunLineCount));
}

Anim& anim(ImGuiID id) { return g_anims[id]; }

float lerpTo(float current, float target, float dt, float speed = 14.0f)
{
    return current + (target - current) * (1.0f - std::exp(-speed * g_animScale * dt));
}

// A small critically damped spring, used for the tab chip so it morphs into
// place instead of chasing the click.
struct Spring
{
    float value = 0.0f;
    float velocity = 0.0f;
    bool primed = false;
};

float springStep(Spring& spring, float target, float dt)
{
    if (!spring.primed)
    {
        spring.value = target;
        spring.primed = true;
        return spring.value;
    }

    const float step = std::clamp(dt, 0.0f, 1.0f / 30.0f);
    const float omega = 17.0f * g_animScale;
    const float accel = (target - spring.value) * omega * omega - spring.velocity * 2.0f * omega;
    spring.velocity += accel * step;
    spring.value += spring.velocity * step;
    return spring.value;
}

// How far a rounded corner cuts in at a given distance from a card edge. Edge
// gradients are laid down in thin bands and narrowed by this so they follow the
// corners instead of squaring them off.
float cornerInset(float distance, float rounding)
{
    if (rounding <= 0.0f || distance >= rounding) return 0.0f;
    const float drop = rounding - distance;
    return rounding - std::sqrt(std::max(0.0f, rounding * rounding - drop * drop));
}

ImU32 rgba(int r, int g, int b, float a)
{
    const float clamped = std::clamp(a, 0.0f, 1.0f);
    return IM_COL32(r, g, b, static_cast<int>(clamped * 255.0f + 0.5f));
}

ImU32 withAlpha(ImU32 color, float a)
{
    const float clamped = std::clamp(a, 0.0f, 1.0f);
    const ImU32 alpha = static_cast<ImU32>(clamped * 255.0f + 0.5f);
    return (color & 0x00FFFFFFu) | (alpha << 24);
}

ImU32 mixColor(ImU32 a, ImU32 b, float t)
{
    const float clamped = std::clamp(t, 0.0f, 1.0f);
    const float ar = static_cast<float>(a & 0xFFu);
    const float ag = static_cast<float>((a >> 8) & 0xFFu);
    const float ab = static_cast<float>((a >> 16) & 0xFFu);
    const float aa = static_cast<float>((a >> 24) & 0xFFu);
    const float br = static_cast<float>(b & 0xFFu);
    const float bg = static_cast<float>((b >> 8) & 0xFFu);
    const float bb = static_cast<float>((b >> 16) & 0xFFu);
    const float ba = static_cast<float>((b >> 24) & 0xFFu);
    return IM_COL32(static_cast<int>(ar + (br - ar) * clamped + 0.5f),
                    static_cast<int>(ag + (bg - ag) * clamped + 0.5f),
                    static_cast<int>(ab + (bb - ab) * clamped + 0.5f),
                    static_cast<int>(aa + (ba - aa) * clamped + 0.5f));
}

int hexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parseHexColor(const std::string& text, ImU32& out)
{
    // read straight into the six channels: this runs every frame, so no string
    // is built just to count the digits
    int channels[6];
    int count = 0;
    for (const char c : text)
    {
        if (c == ' ' || c == '#') continue;
        if (count == 6) return false;
        channels[count] = hexDigit(c);
        if (channels[count] < 0) return false;
        ++count;
    }
    if (count != 6) return false;

    const int r = channels[0] * 16 + channels[1];
    const int g = channels[2] * 16 + channels[3];
    const int b = channels[4] * 16 + channels[5];
    out = IM_COL32(r, g, b, 255);
    return true;
}

std::string normaliseHex(const std::string& text)
{
    std::string digits;
    for (char c : text)
    {
        if (c == ' ' || c == '#') continue;
        digits.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return "#" + digits;
}

ImU32 configuredAccent(const App& app)
{
    ImU32 color = IM_COL32(0x5B, 0x7C, 0xFA, 255);
    parseHexColor(app.cfg.accent, color);
    return color;
}

// Every accent read goes through here so a colour change (or a cover that
// arrived with album sync on) glides into place instead of snapping.
ImU32 resolveAccent(const App& app, float dt)
{
    static float r = -1.0f;
    static float g = -1.0f;
    static float b = -1.0f;

    ImU32 target = configuredAccent(app);
    if (app.cfg.albumColorSync && app.artAccent != 0) target = app.artAccent;

    const float tr = static_cast<float>(target & 0xFFu);
    const float tg = static_cast<float>((target >> 8) & 0xFFu);
    const float tb = static_cast<float>((target >> 16) & 0xFFu);

    if (r < 0.0f)
    {
        r = tr;
        g = tg;
        b = tb;
    }

    const float k = 1.0f - std::exp(-6.0f * g_animScale * dt);
    r += (tr - r) * k;
    g += (tg - g) * k;
    b += (tb - b) * k;

    return IM_COL32(static_cast<int>(r + 0.5f), static_cast<int>(g + 0.5f), static_cast<int>(b + 0.5f), 255);
}

// The ambient mesh glides between covers instead of snapping to a new palette.
struct TintTrack
{
    float r = -1.0f;
    float g = -1.0f;
    float b = -1.0f;
};

ImU32 trackTint(ImU32 target, TintTrack& track, float dt)
{
    const float tr = static_cast<float>(target & 0xFFu);
    const float tg = static_cast<float>((target >> 8) & 0xFFu);
    const float tb = static_cast<float>((target >> 16) & 0xFFu);

    if (track.r < 0.0f)
    {
        track.r = tr;
        track.g = tg;
        track.b = tb;
    }

    const float k = 1.0f - std::exp(-1.6f * g_animScale * dt);
    track.r += (tr - track.r) * k;
    track.g += (tg - track.g) * k;
    track.b += (tb - track.b) * k;

    return IM_COL32(static_cast<int>(track.r + 0.5f), static_cast<int>(track.g + 0.5f),
                    static_cast<int>(track.b + 0.5f), 255);
}

float textWidth(ImFont* font, float size, const char* text)
{
    if (font == nullptr || text == nullptr) return 0.0f;
    return font->CalcTextSizeA(size, 8192.0f, 0.0f, text).x;
}

float textHeight(ImFont* font, float size)
{
    if (font == nullptr) return size;
    return font->CalcTextSizeA(size, 8192.0f, 0.0f, "Ag").y;
}

std::string elide(const std::string& text, ImFont* font, float size, float maxWidth)
{
    if (font == nullptr || maxWidth <= 0.0f) return text;
    if (font->CalcTextSizeA(size, 16384.0f, 0.0f, text.c_str()).x <= maxWidth) return text;

    // The longest prefix that still fits with an ellipsis, found by halving
    // instead of dropping one byte at a time: a long title used to cost dozens
    // of text measurements every frame. The cut never lands inside a UTF-8
    // sequence, so the shortened text stays valid.
    static const char* kEllipsis = "\xE2\x80\xA6";
    std::string candidate;
    size_t low = 0;
    size_t high = text.size();

    while (low < high)
    {
        const size_t middle = (low + high + 1) / 2;
        size_t end = middle;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;

        candidate.assign(text, 0, end);
        candidate += kEllipsis;
        if (font->CalcTextSizeA(size, 16384.0f, 0.0f, candidate.c_str()).x <= maxWidth) low = middle;
        else high = middle - 1;
    }

    size_t end = low;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    if (end == 0) return std::string();

    candidate.assign(text, 0, end);
    candidate += kEllipsis;
    return candidate;
}

void drawText(ImDrawList* dl, ImFont* font, float size, const std::string& text,
              float x, float y, ImU32 color, float maxWidth = 0.0f)
{
    if (text.empty() || font == nullptr) return;
    const std::string shown = maxWidth > 0.0f ? elide(text, font, size, maxWidth) : text;
    if (shown.empty()) return;
    dl->AddText(font, size, ImVec2(x, y), color, shown.c_str());
}

void drawTextRight(ImDrawList* dl, ImFont* font, float size, const std::string& text,
                   float rightX, float y, ImU32 color, float maxWidth = 0.0f)
{
    if (text.empty() || font == nullptr) return;
    const std::string shown = maxWidth > 0.0f ? elide(text, font, size, maxWidth) : text;
    if (shown.empty()) return;
    const float width = textWidth(font, size, shown.c_str());
    dl->AddText(font, size, ImVec2(rightX - width, y), color, shown.c_str());
}



void drawGlow(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, ImU32 color, float strength)
{
    if (strength <= 0.01f) return;
    const int layers = 5;
    for (int i = layers; i >= 1; --i)
    {
        const float spread = static_cast<float>(i) * 3.0f;
        dl->AddRectFilled(ImVec2(min.x - spread, min.y - spread), ImVec2(max.x + spread, max.y + spread),
                          withAlpha(color, strength * 0.03f), rounding + spread);
    }
}

// A wide, faint bloom behind the cover: the reach is large and every band is
// weak, so it dissolves into the window instead of leaving a hard rectangle.
void drawArtGlow(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, ImU32 color)
{
    constexpr int layers = 28;
    constexpr float reach = 34.0f;
    constexpr float opacity = 0.15f;
    for (int i = layers; i >= 1; --i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(layers);
        const float spread = reach * t;
        const float falloff = (1.0f - t) * (1.0f - t);
        dl->AddRectFilled(ImVec2(min.x - spread, min.y - spread + 2.0f),
                          ImVec2(max.x + spread, max.y + spread + 2.0f),
                          withAlpha(color, opacity * falloff / 6.0f), rounding + spread);
    }
}

// --- materials ---------------------------------------------------------

// Frosted glass: translucent panel, cover-coloured refraction, one specular
// crown hairline fading into a quiet inner line.
void drawFrostedPanel(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, ImU32 tint)
{
    // tight soft depth in many thin steps, so no ring or hard edge shows up at
    // the corners and nothing pops out past a clip edge
    for (int i = 8; i >= 1; --i)
    {
        const float spread = static_cast<float>(i) * 1.6f;
        dl->AddRectFilled(ImVec2(min.x - spread, min.y - spread + 3.0f),
                          ImVec2(max.x + spread, max.y + spread + 3.0f),
                          rgba(0, 0, 0, 0.028f), rounding + spread);
    }

    dl->AddRectFilled(min, max, rgba(20, 18, 28, 0.58f * g_panelOpacity), rounding);

    // refraction: one even cover wash, so no band ever bites into a corner
    dl->AddRectFilled(min, max, withAlpha(tint, 0.05f), rounding);
    dl->AddRectFilled(min, max, rgba(255, 255, 255, 0.012f), rounding);

    dl->AddRect(ImVec2(min.x + 0.5f, min.y + 0.5f), ImVec2(max.x - 0.5f, max.y - 0.5f),
                rgba(255, 255, 255, 0.03f), rounding, 0, 1.0f);

    const float inset = rounding * 1.2f;
    dl->AddRectFilledMultiColor(ImVec2(min.x + inset, min.y + 0.5f),
                                ImVec2(max.x - inset, min.y + 1.5f),
                                rgba(255, 255, 255, 0.0f), rgba(255, 255, 255, 0.12f),
                                rgba(255, 255, 255, 0.12f), rgba(255, 255, 255, 0.0f));
}

// A track pressed into the surface: dark from the top-left, faint rim below.
void drawRecessedWell(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, ImU32 fill)
{
    dl->AddRectFilled(min, max, fill, rounding);

    const float band = std::min(7.0f, (max.y - min.y) * 0.45f);
    const float inset = std::min(rounding, (max.x - min.x) * 0.25f);
    dl->AddRectFilledMultiColor(ImVec2(min.x + inset, min.y + 0.5f),
                                ImVec2(max.x - inset, min.y + band),
                                rgba(0, 0, 0, 0.40f), rgba(0, 0, 0, 0.40f),
                                rgba(0, 0, 0, 0.0f), rgba(0, 0, 0, 0.0f));
    dl->AddRectFilledMultiColor(ImVec2(min.x + inset, max.y - 2.0f),
                                ImVec2(max.x - inset, max.y - 0.5f),
                                rgba(255, 255, 255, 0.0f), rgba(255, 255, 255, 0.0f),
                                rgba(255, 255, 255, 0.07f), rgba(255, 255, 255, 0.07f));
    dl->AddRect(ImVec2(min.x + 0.5f, min.y + 0.5f), ImVec2(max.x - 0.5f, max.y - 0.5f),
                rgba(0, 0, 0, 0.32f), rounding, 0, 1.0f);
}

// Liquid glass: lit crown, pooled bottom, one crisp specular line.
void drawLiquidPill(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, ImU32 accent, float intensity)
{
    for (int i = 4; i >= 1; --i)
    {
        const float spread = static_cast<float>(i) * 2.0f;
        dl->AddRectFilled(ImVec2(min.x - spread, min.y - spread + 2.0f),
                          ImVec2(max.x + spread, max.y + spread + 3.0f),
                          rgba(0, 0, 0, 0.05f), rounding + spread);
    }

    dl->AddRectFilled(min, max, IM_COL32(0x1B, 0x18, 0x25, 255), rounding);
    dl->AddRectFilled(min, ImVec2(max.x, min.y + (max.y - min.y) * 0.55f),
                      IM_COL32(0x2A, 0x25, 0x37, 255), rounding, ImDrawFlags_RoundCornersTop);
    dl->AddRectFilled(min, max, withAlpha(accent, 0.10f * intensity), rounding);
    dl->AddRectFilled(min, ImVec2(max.x, min.y + (max.y - min.y) * 0.5f),
                      rgba(255, 255, 255, 0.035f), rounding, ImDrawFlags_RoundCornersTop);

    const float inset = rounding * 1.4f;
    dl->AddRectFilledMultiColor(ImVec2(min.x + inset, min.y + 1.0f),
                                ImVec2(max.x - inset, min.y + 2.0f),
                                rgba(255, 255, 255, 0.0f), rgba(255, 255, 255, 0.38f),
                                rgba(255, 255, 255, 0.38f), rgba(255, 255, 255, 0.0f));
    dl->AddRect(ImVec2(min.x + 0.5f, min.y + 0.5f), ImVec2(max.x - 0.5f, max.y - 0.5f),
                rgba(255, 255, 255, 0.10f), rounding, 0, 1.0f);
}

// Buttons: one flat surface, one hairline, one soft top sheen. No inflated
// shadow, so they sit quietly on the glass instead of floating off it.
void drawFlatButton(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, float hover,
                    ImU32 fill, ImU32 border, ImU32 hoverFill, ImU32 hoverBorder)
{
    dl->AddRectFilled(min, max, mixColor(fill, hoverFill, hover), rounding);
    dl->AddRect(ImVec2(min.x + 0.5f, min.y + 0.5f), ImVec2(max.x - 0.5f, max.y - 0.5f),
                mixColor(border, hoverBorder, hover), rounding, 0, 1.0f);

    const float inset = std::min(rounding * 1.5f, (max.x - min.x) * 0.22f);
    const float sheen = 0.055f + 0.05f * hover;
    dl->AddRectFilledMultiColor(ImVec2(min.x + inset, min.y + 1.0f),
                                ImVec2(max.x - inset, min.y + 2.0f),
                                rgba(255, 255, 255, 0.0f), rgba(255, 255, 255, sheen),
                                rgba(255, 255, 255, sheen), rgba(255, 255, 255, 0.0f));
}

// The ambient field: a few huge, soft radial blobs tinted from the cover. It is
// sampled per scanline and laid down as corner-narrowed bands, so it has no
// rectangular edges anywhere and never paints over the rounded window corners.
struct AmbientBlob
{
    float cx;
    float cy;
    float radius;
    ImU32 color;
    float weight;
};

ImU32 ambientSample(float x, float y, ImVec2 size, const AmbientBlob* blobs, int count)
{
    const float reach = std::max(1.0f, std::max(size.x, size.y));
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float alpha = 0.0f;

    for (int i = 0; i < count; ++i)
    {
        const AmbientBlob& blob = blobs[i];
        const float dx = (x - blob.cx * size.x) / reach;
        const float dy = (y - blob.cy * size.y) / reach;
        const float t = std::sqrt(dx * dx + dy * dy) / std::max(0.0001f, blob.radius);
        if (t >= 1.0f) continue;

        const float fall = 1.0f - t;
        const float w = fall * fall * fall * blob.weight;
        const float a = w * (static_cast<float>((blob.color >> 24) & 0xFFu) / 255.0f);
        r += static_cast<float>(blob.color & 0xFFu) * a;
        g += static_cast<float>((blob.color >> 8) & 0xFFu) * a;
        b += static_cast<float>((blob.color >> 16) & 0xFFu) * a;
        alpha += a;
    }

    if (alpha <= 0.0001f) return rgba(0, 0, 0, 0.0f);
    const float inv = 1.0f / alpha;
    const float strength = std::clamp(alpha, 0.0f, 1.0f) * 0.34f;
    return rgba(static_cast<int>(r * inv + 0.5f), static_cast<int>(g * inv + 0.5f),
                static_cast<int>(b * inv + 0.5f), strength);
}

// the ambient field is drawn in bands, so its strength is one alpha multiply
ImU32 fadeColor(ImU32 color, float amount)
{
    const int alpha = static_cast<int>(static_cast<float>((color >> 24) & 0xFFu) * amount + 0.5f);
    return (color & 0x00FFFFFFu) | (static_cast<ImU32>(std::clamp(alpha, 0, 255)) << 24);
}

void drawAmbientBackdrop(ImDrawList* dl, ImVec2 size, ImU32 a, ImU32 b, ImU32 c)
{
    const float drift = std::sin(g_clock * 0.11f) * 0.012f;
    const float driftY = std::cos(g_clock * 0.09f) * 0.010f;
    const AmbientBlob blobs[4] = {
        {0.18f + drift, 0.10f + driftY, 0.72f, a, 1.0f},
        {0.96f - drift, 0.34f, 0.58f, b, 0.9f},
        {0.60f, 1.02f + driftY, 0.78f, c, 1.0f},
        {0.02f, 0.78f - driftY, 0.46f, b, 0.5f},
    };

    const int steps = 96;
    for (int i = 0; i < steps; ++i)
    {
        const float y0 = size.y * static_cast<float>(i) / static_cast<float>(steps);
        const float y1 = size.y * static_cast<float>(i + 1) / static_cast<float>(steps);
        const float inset = std::max(cornerInset(y0, kWindowRounding),
                                     cornerInset(size.y - y1, kWindowRounding));
        const ImU32 left = fadeColor(ambientSample(inset + 2.0f, y0, size, blobs, 4), g_ambient);
        const ImU32 right = fadeColor(ambientSample(size.x - inset - 2.0f, y0, size, blobs, 4), g_ambient);
        dl->AddRectFilledMultiColor(ImVec2(inset, y0), ImVec2(size.x - inset, y1), left, right, right, left);
    }
}

// A vertical fade that follows the panel's rounded corners strip by strip.
void drawEdgeFade(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding, float height, ImU32 color)
{
    const int steps = 30;
    const float edge = 2.0f; // start inside the panel's own hairline
    for (int i = 0; i < steps; ++i)
    {
        const float t0 = static_cast<float>(i) / static_cast<float>(steps);
        const float t1 = static_cast<float>(i + 1) / static_cast<float>(steps);
        const float alpha = 0.92f * (1.0f - t0) * (1.0f - t0);
        if (alpha <= 0.004f) continue;

        const float top0 = min.y + edge + height * t0;
        const float top1 = min.y + edge + height * t1;
        const float topInset = std::max(cornerInset(top0 - min.y, rounding), cornerInset(max.y - top1, rounding));
        dl->AddRectFilled(ImVec2(min.x + topInset, top0), ImVec2(max.x - topInset, top1),
                          withAlpha(color, alpha));

        const float bottom0 = max.y - edge - height * t1;
        const float bottom1 = max.y - edge - height * t0;
        const float bottomInset = std::max(cornerInset(bottom0 - min.y, rounding),
                                           cornerInset(max.y - bottom1, rounding));
        dl->AddRectFilled(ImVec2(min.x + bottomInset, bottom0), ImVec2(max.x - bottomInset, bottom1),
                          withAlpha(color, alpha));
    }
}

// Minimal UTF-8 step: drawing tracked text glyph by glyph must know where each
// character starts, and imgui's decoder lives in its internal header.
int utf8Next(const char* p, const char* end, unsigned int& codepoint)
{
    if (p >= end) return 0;
    const unsigned char lead = static_cast<unsigned char>(*p);
    if (lead < 0x80)
    {
        codepoint = lead;
        return 1;
    }

    int length = 1;
    if ((lead & 0xE0) == 0xC0) { codepoint = lead & 0x1Fu; length = 2; }
    else if ((lead & 0xF0) == 0xE0) { codepoint = lead & 0x0Fu; length = 3; }
    else if ((lead & 0xF8) == 0xF0) { codepoint = lead & 0x07u; length = 4; }
    else { codepoint = lead; return 1; }

    if (p + length > end) { codepoint = lead; return 1; }
    for (int i = 1; i < length; ++i)
    {
        const unsigned char follow = static_cast<unsigned char>(p[i]);
        if ((follow & 0xC0) != 0x80) { codepoint = lead; return 1; }
        codepoint = (codepoint << 6) | (follow & 0x3Fu);
    }
    return length;
}

// Display text with optical tracking (-0.02em or so) and a shrink-to-fit floor
// instead of an ellipsis.
float trackedTextWidth(ImFont* font, float size, const std::string& text, float tracking)
{
    if (font == nullptr) return 0.0f;
    const float scale = size / font->FontSize;
    const char* p = text.c_str();
    const char* end = p + text.size();
    float width = 0.0f;
    while (p < end)
    {
        unsigned int codepoint = 0;
        const int consumed = utf8Next(p, end, codepoint);
        if (consumed <= 0) break;
        const ImFontGlyph* glyph = font->FindGlyph(static_cast<ImWchar>(codepoint));
        if (glyph != nullptr) width += glyph->AdvanceX * scale;
        width += tracking;
        p += consumed;
    }
    return width;
}

void drawTrackedText(ImDrawList* dl, ImFont* font, float size, const std::string& text,
                     float x, float y, ImU32 color, float tracking, float maxWidth)
{
    if (font == nullptr || text.empty()) return;

    float width = trackedTextWidth(font, size, text, tracking);
    if (maxWidth > 0.0f && width > maxWidth && width > 0.0f)
    {
        size *= std::max(0.62f, maxWidth / width);
        tracking = -0.02f * size;
    }

    const float scale = size / font->FontSize;
    const char* p = text.c_str();
    const char* end = p + text.size();
    float pen = x;
    while (p < end)
    {
        unsigned int codepoint = 0;
        const int consumed = utf8Next(p, end, codepoint);
        if (consumed <= 0) break;

        dl->AddText(font, size, ImVec2(pen, y), color, p, p + consumed);

        const ImFontGlyph* glyph = font->FindGlyph(static_cast<ImWchar>(codepoint));
        if (glyph != nullptr) pen += glyph->AdvanceX * scale;
        pen += tracking;
        p += consumed;
    }
}

// Section headings share the display face, so the settings hierarchy has a
// distinct voice from its labels and descriptions.
void drawSectionTitle(ImDrawList* dl, const char* text, float x, float y, ImU32 color)
{
    drawTrackedText(dl, fontDisplay, 17.0f, text, x, y - 1.0f, color, -0.34f, 0.0f);
}

// A small rounded tag: "Connected as name", state hints, and so on.
void drawChip(ImDrawList* dl, ImVec2 pos, const std::string& text, ImU32 dot, float maxWidth)
{
    const float textW = textWidth(fontSmall, 12.0f, text.c_str());
    const float width = std::min(maxWidth, textW + 30.0f);
    if (width < 40.0f || text.empty()) return;

    const ImVec2 max(pos.x + width, pos.y + 24.0f);
    dl->AddRectFilled(pos, max, rgba(255, 255, 255, 0.045f), 7.0f);
    dl->AddRect(ImVec2(pos.x + 0.5f, pos.y + 0.5f), ImVec2(max.x - 0.5f, max.y - 0.5f),
                rgba(255, 255, 255, 0.09f), 7.0f);
    dl->AddCircleFilled(ImVec2(pos.x + 11.0f, pos.y + 12.0f), 3.0f, dot, 16);
    drawText(dl, fontSmall, 12.0f, text, pos.x + 19.0f, pos.y + 5.0f, kTextSoft, width - 24.0f);
}

bool miniButton(const char* id, ImVec2 pos, const char* glyph, ImU32 accent)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const ImVec2 size(26.0f, 26.0f);

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 16.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    drawFlatButton(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), 8.0f, state.hover,
                   rgba(255, 255, 255, 0.045f), rgba(255, 255, 255, 0.10f),
                   rgba(255, 255, 255, 0.10f), withAlpha(accent, 0.45f));

    const float glyphWidth = textWidth(fontLabel, 13.0f, glyph);
    const float glyphHeight = textHeight(fontLabel, 13.0f);
    dl->AddText(fontLabel, 13.0f,
                ImVec2(pos.x + (size.x - glyphWidth) * 0.5f, pos.y + (size.y - glyphHeight) * 0.5f),
                mixColor(kTextMuted, kText, state.hover), glyph);

    return clicked;
}

bool ghostButton(const char* id, const char* label, ImVec2 pos, ImVec2 size, ImU32 accent)
{
    const float dt = ImGui::GetIO().DeltaTime;

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 14.0f);
    state.press = lerpTo(state.press, held ? 1.0f : 0.0f, dt, 22.0f);

    const ImVec2 center(pos.x + size.x * 0.5f, pos.y + size.y * 0.5f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    drawFlatButton(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), kButtonRounding, state.hover,
                   rgba(255, 255, 255, 0.022f), rgba(255, 255, 255, 0.095f),
                   rgba(255, 255, 255, 0.060f), withAlpha(accent, 0.50f));

    const float labelWidth = textWidth(fontLabel, 13.0f, label);
    const float labelHeight = textHeight(fontLabel, 13.0f);
    dl->AddText(fontLabel, 13.0f,
                ImVec2(center.x - labelWidth * 0.5f, center.y - labelHeight * 0.5f),
                mixColor(kText, IM_COL32_WHITE, state.hover), label);

    return clicked;
}

bool primaryButton(const char* id, const char* label, ImVec2 pos, ImVec2 size, bool enabled, ImU32 accent)
{
    const float dt = ImGui::GetIO().DeltaTime;

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, (hovered && enabled) ? 1.0f : 0.0f, dt, 14.0f);
    state.press = lerpTo(state.press, (held && enabled) ? 1.0f : 0.0f, dt, 22.0f);

    const ImVec2 center(pos.x + size.x * 0.5f, pos.y + size.y * 0.5f);
    const ImVec2 max(pos.x + size.x, pos.y + size.y);

    ImDrawList* dl = ImGui::GetWindowDrawList();

    const float hover = enabled ? state.hover : 0.0f;
    drawFlatButton(dl, pos, max, kButtonRounding, hover,
                   mixColor(IM_COL32(26, 24, 33, 255), accent, 0.30f), withAlpha(accent, 0.50f),
                   mixColor(IM_COL32(32, 30, 40, 255), accent, 0.44f), withAlpha(accent, 0.85f));
    if (!enabled)
    {
        dl->AddRectFilled(pos, max, rgba(11, 10, 14, 0.45f), kButtonRounding);
    }

    const float labelWidth = textWidth(fontLabel, 13.0f, label);
    const float labelHeight = textHeight(fontLabel, 13.0f);
    dl->AddText(fontLabel, 13.0f,
                ImVec2(center.x - labelWidth * 0.5f, center.y - labelHeight * 0.5f),
                enabled ? mixColor(kText, IM_COL32_WHITE, state.hover) : rgba(255, 255, 255, 0.35f), label);

    return clicked && enabled;
}

bool iconButton(const char* id, ImVec2 pos, bool closeStyle, ImU32 accent)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const ImVec2 size(28.0f, 28.0f);

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 16.0f);
    state.press = lerpTo(state.press, held ? 1.0f : 0.0f, dt, 22.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    drawFlatButton(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), 9.0f, state.hover,
                   rgba(255, 255, 255, 0.035f), rgba(255, 255, 255, 0.09f),
                   rgba(255, 255, 255, 0.075f), withAlpha(accent, 0.45f));
    if (closeStyle && state.hover > 0.01f)
    {
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                          rgba(229, 72, 77, 0.80f * state.hover), kButtonRounding);
    }

    const float scale = 1.0f - 0.06f * state.press;
    const ImVec2 center(pos.x + size.x * 0.5f, pos.y + size.y * 0.5f);
    const ImU32 iconColor = mixColor(rgba(190, 190, 205, 0.9f), IM_COL32_WHITE, state.hover);

    if (closeStyle)
    {
        const float arm = 5.0f * scale;
        dl->AddLine(ImVec2(center.x - arm, center.y - arm), ImVec2(center.x + arm, center.y + arm), iconColor, 1.6f);
        dl->AddLine(ImVec2(center.x - arm, center.y + arm), ImVec2(center.x + arm, center.y - arm), iconColor, 1.6f);
    }
    else
    {
        const float arm = 6.0f * scale;
        dl->AddLine(ImVec2(center.x - arm, center.y), ImVec2(center.x + arm, center.y), iconColor, 1.6f);
    }

    return clicked;
}

bool tabPill(const char* id, const char* label, ImVec2 pos, bool active)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const float width = textWidth(fontLabel, 13.0f, label) + 36.0f;
    const ImVec2 size(width, 32.0f);

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 14.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (!active && state.hover > 0.01f)
    {
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                          withAlpha(rgba(255, 255, 255, 0.04f), state.hover), kControlRounding);
    }

    const ImU32 labelColor = active
        ? mixColor(rgba(243, 243, 246, 0.95f), IM_COL32_WHITE, state.hover)
        : mixColor(kTextMuted, rgba(243, 243, 246, 0.95f), state.hover);
    const float labelWidth = textWidth(fontLabel, 13.0f, label);
    const float labelHeight = textHeight(fontLabel, 13.0f);
    dl->AddText(fontLabel, 13.0f,
                ImVec2(pos.x + (size.x - labelWidth) * 0.5f, pos.y + (size.y - labelHeight) * 0.5f),
                labelColor, label);

    return clicked;
}

bool textField(const char* id, const char* hint, std::string& value, bool secret,
               ImVec2 pos, float width, ImU32 accent)
{
    const float dt = ImGui::GetIO().DeltaTime;

    char buffer[1024];
    std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());

    const ImGuiID fieldId = ImGui::GetID(id);
    Anim& state = anim(fieldId);
    float& hoveredFor = g_secretHover[fieldId];
    const bool revealed = !secret || hoveredFor >= 0.7f;

    ImGui::SetCursorScreenPos(pos);
    ImGui::PushFont(fontBody);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, kControlRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);

    // the field is a well pressed into the card, so it needs no frame of its own
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float fieldHeight = ImGui::GetFrameHeight();
    drawRecessedWell(dl, pos, ImVec2(pos.x + width, pos.y + fieldHeight), kControlRounding,
                     rgba(12, 11, 16, 0.86f));

    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgba(0, 0, 0, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, rgba(255, 255, 255, 0.02f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, rgba(255, 255, 255, 0.03f));
    ImGui::PushStyleColor(ImGuiCol_Border, rgba(0, 0, 0, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, rgba(255, 255, 255, 0.30f));
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, withAlpha(accent, 0.35f));

    ImGui::SetNextItemWidth(width);
    const ImGuiInputTextFlags flags = (secret && !revealed) ? ImGuiInputTextFlags_Password : 0;
    const bool changed = ImGui::InputTextWithHint(id, hint, buffer, sizeof(buffer), flags);

    const bool focused = ImGui::IsItemActive();
    const bool hovered = ImGui::IsItemHovered();
    state.hover = lerpTo(state.hover, focused ? 1.0f : 0.0f, dt, 16.0f);

    // secrets stay covered until the pointer rests on the field for 0.7s
    hoveredFor = (secret && hovered) ? hoveredFor + dt : 0.0f;
    if (secret && !revealed)
    {
        const ImVec2 coverMin(pos.x + 6.0f, pos.y + 7.0f);
        const ImVec2 coverMax(pos.x + width - 96.0f, pos.y + fieldHeight - 7.0f);
        if (coverMax.x > coverMin.x)
        {
            // imgui cannot blur pixels, so the cover is frosted and smudged instead
            dl->AddRectFilled(coverMin, coverMax, rgba(20, 18, 28, 0.94f), 7.0f);
            const float smudge = std::min(9.0f, (coverMax.y - coverMin.y) * 0.4f);
            dl->AddRectFilled(ImVec2(coverMin.x + 4.0f, coverMin.y + 4.0f),
                              ImVec2(coverMax.x - 12.0f, coverMin.y + 4.0f + smudge),
                              rgba(255, 255, 255, 0.05f), 4.0f);
            dl->AddRectFilled(ImVec2(coverMin.x + 18.0f, coverMin.y + 7.0f + smudge),
                              ImVec2(coverMax.x - 40.0f, coverMin.y + 11.0f + smudge),
                              rgba(255, 255, 255, 0.03f), 4.0f);
        }
        drawTextRight(dl, fontSmall, 11.0f, "hold to reveal", pos.x + width - 12.0f, pos.y + 10.0f,
                      rgba(255, 255, 255, 0.34f));
    }

    if (state.hover > 0.01f)
    {
        dl->AddRect(ImVec2(pos.x + 0.5f, pos.y + 0.5f),
                    ImVec2(pos.x + width - 0.5f, pos.y + fieldHeight - 0.5f),
                    withAlpha(accent, 0.45f * state.hover), kControlRounding, 0, 1.0f);
    }

    ImGui::PopStyleColor(7);
    ImGui::PopStyleVar(3);
    ImGui::PopFont();

    if (changed && value != buffer)
    {
        value = buffer;
        return true;
    }
    return false;
}

bool toggleRow(const char* id, const char* label, bool& value, ImVec2 pos, float width, ImU32 accent,
               bool enabled = true)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const ImVec2 switchPos(pos.x + width - 36.0f, pos.y - 2.0f);
    const ImVec2 switchSize(36.0f, 20.0f);

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(width, 24.0f)) && enabled;
    const bool hovered = enabled && ImGui::IsItemHovered();

    Anim& state = anim(ImGui::GetID(id));
    state.value = lerpTo(state.value, value ? 1.0f : 0.0f, dt, 18.0f);
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 14.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();

    const ImU32 labelColor = enabled ? mixColor(kText, IM_COL32_WHITE, state.hover * 0.6f)
                                     : rgba(122, 122, 136, 0.75f);
    dl->AddText(fontBody, 16.0f, ImVec2(pos.x, pos.y + 3.0f), labelColor, label);

    const float dim = enabled ? 1.0f : 0.4f;
    const ImVec2 switchMax(switchPos.x + switchSize.x, switchPos.y + switchSize.y);
    drawRecessedWell(dl, switchPos, switchMax, 10.0f, withAlpha(rgba(12, 11, 16, 0.85f), dim));
    if (state.value > 0.01f)
    {
        dl->AddRectFilled(switchPos, switchMax, withAlpha(accent, 0.85f * state.value * dim), 10.0f);
        // the filled toggle is a lit liquid surface, not a flat swatch
        dl->AddRectFilledMultiColor(ImVec2(switchPos.x + 9.0f, switchPos.y + 1.0f),
                                    ImVec2(switchMax.x - 9.0f, switchPos.y + 2.0f),
                                    rgba(255, 255, 255, 0.0f), rgba(255, 255, 255, 0.28f * state.value * dim),
                                    rgba(255, 255, 255, 0.28f * state.value * dim), rgba(255, 255, 255, 0.0f));
    }

    const float knobX = switchPos.x + 2.0f + state.value * (switchSize.x - 20.0f);
    dl->AddCircleFilled(ImVec2(knobX + 8.0f, switchPos.y + 10.0f), 8.0f,
                        withAlpha(mixColor(rgba(230, 230, 238, 0.9f), IM_COL32_WHITE, state.value), dim), 24);

    if (clicked)
    {
        value = !value;
        return true;
    }
    return false;
}

bool sliderRow(const char* id, const char* label, int& value, int minValue, int maxValue,
               ImVec2 pos, float width, ImU32 accent, const char* suffix)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const float rowHeight = 44.0f;

    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton(id, ImVec2(width, rowHeight));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, (hovered || held) ? 1.0f : 0.0f, dt, 14.0f);

    bool changed = false;
    if (held)
    {
        const float ratio = std::clamp((ImGui::GetIO().MousePos.x - pos.x) / std::max(1.0f, width), 0.0f, 1.0f);
        const int next = static_cast<int>(std::lround(static_cast<float>(minValue) +
                                                      ratio * static_cast<float>(maxValue - minValue)));
        if (next != value)
        {
            value = next;
            changed = true;
        }
    }

    const float span = static_cast<float>(std::max(1, maxValue - minValue));
    const float ratio = std::clamp(static_cast<float>(value - minValue) / span, 0.0f, 1.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddText(fontSmall, 13.0f, ImVec2(pos.x, pos.y + 1.0f), kTextMuted, label);

    char readout[64];
    std::snprintf(readout, sizeof(readout), "%d%s", value, suffix == nullptr ? "" : suffix);
    drawTextRight(dl, fontSmall, 12.0f, readout, pos.x + width, pos.y + 2.0f, kTextSoft);

    const float trackY = pos.y + 26.0f;
    const ImVec2 trackMin(pos.x, trackY);
    const ImVec2 trackMax(pos.x + width, trackY + 4.0f);
    drawRecessedWell(dl, trackMin, trackMax, 2.0f, rgba(16, 15, 20, 0.90f));

    const float knobX = trackMin.x + (trackMax.x - trackMin.x) * ratio;
    if (knobX > trackMin.x + 1.0f)
    {
        dl->AddRectFilled(trackMin, ImVec2(knobX, trackMax.y), withAlpha(accent, 0.85f), 2.0f);
        drawGlow(dl, ImVec2(knobX - 6.0f, trackY - 4.0f), ImVec2(knobX + 6.0f, trackMax.y + 4.0f), 6.0f,
                 accent, 0.8f + 0.8f * state.hover);
    }

    const float knobRadius = 6.0f + 1.5f * state.hover;
    const ImVec2 knob(knobX, trackY + 2.0f);
    dl->AddCircleFilled(knob, knobRadius, IM_COL32(246, 246, 250, 255), 24);
    dl->AddCircle(knob, knobRadius, withAlpha(accent, 0.9f), 24, 1.0f);

    return changed;
}

bool comboRow(const char* id, const char* label, std::string& value, const char* const* items, int count,
              ImVec2 pos, float width, ImU32 accent)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const ImVec2 buttonPos(pos.x + width - 168.0f, pos.y - 3.0f);
    const ImVec2 buttonSize(168.0f, 32.0f);

    ImGui::SetCursorScreenPos(buttonPos);
    const bool clicked = ImGui::InvisibleButton(id, buttonSize);
    const bool hovered = ImGui::IsItemHovered();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 14.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 buttonMax(buttonPos.x + buttonSize.x, buttonPos.y + buttonSize.y);
    drawFlatButton(dl, buttonPos, buttonMax, kButtonRounding, state.hover,
                   rgba(255, 255, 255, 0.022f), rgba(255, 255, 255, 0.095f),
                   rgba(255, 255, 255, 0.060f), withAlpha(accent, 0.50f));

    dl->AddText(fontSmall, 13.0f, ImVec2(pos.x, pos.y + 6.0f), kTextMuted, label);
    drawText(dl, fontSmall, 13.0f, value, buttonPos.x + 12.0f, buttonPos.y + 9.0f, kTextSoft, buttonSize.x - 40.0f);

    const ImVec2 caret(buttonPos.x + buttonSize.x - 16.0f, buttonPos.y + 17.0f);
    dl->AddTriangleFilled(ImVec2(caret.x - 4.0f, caret.y - 2.0f), ImVec2(caret.x + 4.0f, caret.y - 2.0f),
                          ImVec2(caret.x, caret.y + 3.0f), withAlpha(accent, 0.9f));

    if (clicked) ImGui::OpenPopup(id);

    bool changed = false;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, kControlRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 7.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, kSurface);
    ImGui::PushStyleColor(ImGuiCol_Border, kSurfaceBorder);
    ImGui::PushStyleColor(ImGuiCol_Header, withAlpha(accent, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, withAlpha(accent, 0.30f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, withAlpha(accent, 0.34f));
    ImGui::PushStyleColor(ImGuiCol_Text, kText);

    if (ImGui::BeginPopup(id))
    {
        ImGui::PushFont(fontSmall);
        for (int i = 0; i < count; ++i)
        {
            if (ImGui::Selectable(items[i], value == items[i]))
            {
                value = items[i];
                changed = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::PopFont();
        ImGui::EndPopup();
    }

    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(4);

    return changed;
}

int stepper(const char* id, int value, int minValue, int maxValue, int step,
            ImVec2 pos, const char* suffix, bool showSign, ImU32 accent)
{
    char minusId[96];
    char plusId[96];
    std::snprintf(minusId, sizeof(minusId), "%s/minus", id);
    std::snprintf(plusId, sizeof(plusId), "%s/plus", id);

    int next = value;

    if (miniButton(minusId, ImVec2(pos.x, pos.y), "-", accent))
    {
        next = std::clamp(next - step, minValue, maxValue);
    }
    if (miniButton(plusId, ImVec2(pos.x + 112.0f, pos.y), "+", accent))
    {
        next = std::clamp(next + step, minValue, maxValue);
    }

    char text[64];
    if (showSign)
    {
        std::snprintf(text, sizeof(text), "%+d%s", next, suffix);
    }
    else
    {
        std::snprintf(text, sizeof(text), "%d%s", next, suffix);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float textW = textWidth(fontSmall, 12.0f, text);
    const float lineHeight = textHeight(fontSmall, 12.0f);
    dl->AddText(fontSmall, 12.0f,
                ImVec2(pos.x + 34.0f + (70.0f - textW) * 0.5f, pos.y + (26.0f - lineHeight) * 0.5f),
                kText, text);

    return next;
}

bool swatch(const char* id, ImU32 color, bool selected, ImVec2 pos)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const ImVec2 size(28.0f, 28.0f);

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 16.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 center(pos.x + 14.0f, pos.y + 14.0f);
    const float radius = 11.0f + state.hover * 1.5f;

    drawGlow(dl, ImVec2(center.x - radius, center.y - radius), ImVec2(center.x + radius, center.y + radius),
             radius, color, 0.6f * (selected ? 1.0f : state.hover));
    dl->AddCircleFilled(center, radius, color, 32);
    dl->AddCircle(center, radius, rgba(255, 255, 255, selected ? 0.65f : 0.18f), 32, 1.5f);
    if (selected)
    {
        dl->AddCircle(center, radius + 3.5f, withAlpha(color, 0.75f), 32, 1.5f);
    }

    return clicked;
}

struct FittedLine
{
    std::string text;
    float size = 0.0f;
    float height = 0.0f;
    bool valid = false;
};

// A line's fitted layout only depends on its text, the container width and its
// size, so it is measured once and reused by later frames.
std::unordered_map<std::string, FittedLine> g_fitCache;

// Lyrics are never ellipsised: the size steps down and the text wraps onto as
// many lines as the container can hold, so the whole line always survives.
FittedLine fitLine(ImFont* font, const std::string& text, float size, float maxWidth, int maxLines)
{
    FittedLine line;
    line.text = text;
    line.size = size;
    if (font == nullptr || text.empty() || maxWidth <= 4.0f) return line;

    const std::string key = text + "|" + std::to_string(static_cast<int>(maxWidth)) + "|" +
                            std::to_string(static_cast<int>(size * 10.0f)) + "|" +
                            std::to_string(maxLines) + "|" + (font == fontLyric ? "1" : "0");
    const auto cached = g_fitCache.find(key);
    if (cached != g_fitCache.end()) return cached->second;

    float candidate = size;
    ImVec2 bounds = font->CalcTextSizeA(candidate, 16384.0f, maxWidth, text.c_str());
    const float floorSize = size * 0.50f;
    const float lineLimit = static_cast<float>(std::max(1, maxLines)) * 1.08f;

    for (int attempt = 0; attempt < 10; ++attempt)
    {
        const float lineHeight = font->CalcTextSizeA(candidate, 16384.0f, 0.0f, "Ag").y;
        if (bounds.y <= lineHeight * lineLimit || candidate <= floorSize) break;
        candidate = std::max(floorSize, candidate * 0.93f);
        bounds = font->CalcTextSizeA(candidate, 16384.0f, maxWidth, text.c_str());
    }

    line.size = candidate;
    line.height = bounds.y;
    line.valid = bounds.x > 0.0f && bounds.y > 0.0f;

    if (g_fitCache.size() > 256) g_fitCache.clear();
    g_fitCache.emplace(key, line);
    return line;
}

void drawLyricsCard(ImDrawList* dl, const Update& update, ImVec2 min, ImVec2 max,
                    ImU32 accent, bool showAdjacent)
{
    const float dt = ImGui::GetIO().DeltaTime;

    // a new song starts from a clean strip instead of sliding in from the last one
    static std::string lastTitle;
    static std::string lastArtist;
    if (update.title != lastTitle || update.artist != lastArtist)
    {
        lastTitle = update.title;
        lastArtist = update.artist;
        g_lyric.index = -2;
        g_lyric.position = 0.0f;
    }

    const int index = std::clamp(update.lyricIndex, -1, 1 << 20);
    const float target = static_cast<float>(index);
    // a new song waits a little below the middle, so its first line rises into
    // place and fades in from the card's edge instead of appearing out of nowhere
    if (g_lyric.index == -2)
    {
        g_lyric.position = target - 1.6f;
    }
    g_lyric.index = index;

    // a lyric jump of a few lines is a seek, not a scroll: put the strip just
    // outside the last visible line so it still travels in from off screen
    if (std::abs(target - g_lyric.position) > 2.5f)
    {
        g_lyric.position = target > g_lyric.position ? target - 2.5f : target + 2.5f;
    }
    g_lyric.position = lerpTo(g_lyric.position, target, dt, 5.5f);
    if (!std::isfinite(g_lyric.position)) g_lyric.position = target;

    const float padding = 20.0f;
    const float innerWidth = (max.x - min.x) - padding * 2.0f;
    const float boxHeight = max.y - min.y;
    if (innerWidth <= 8.0f || boxHeight <= 24.0f) return;

    const float centerY = (min.y + max.y) * 0.5f;

    if (update.lyric.empty() && update.lyricsMissing)
    {
        const int funIndex = funLineForSong(update);
        if (funIndex != g_funIndex)
        {
            g_funIndex = funIndex;
            g_funAlpha = 0.0f;
        }
        g_funAlpha = std::clamp(lerpTo(g_funAlpha, 1.0f, dt, 4.5f), 0.0f, 1.0f);

        const FittedLine line = fitLine(fontLyric, kFunLines[funIndex], g_lyricSize * 0.9f, innerWidth, 2);
        if (!line.valid) return;

        dl->AddText(fontLyric, line.size, ImVec2(min.x + padding, centerY - line.height * 0.5f),
                    withAlpha(mixColor(accent, IM_COL32_WHITE, 0.35f), 0.62f * g_funAlpha),
                    line.text.c_str(), nullptr, innerWidth);
        return;
    }

    if (update.lyric.empty()) return;

    const float activeSize = g_lyricSize;
    const float inactiveSize = std::max(14.0f, activeSize * 0.72f);
    const int maxLines = std::clamp(static_cast<int>((boxHeight - 18.0f) / (activeSize * 1.25f)), 1, 4);

    const FittedLine active = fitLine(fontLyric, update.lyric, activeSize, innerWidth, maxLines);
    if (!active.valid) return;

    // spacing follows the active line so a wrapped lyric never lands on its neighbour
    const float gap = std::max(46.0f, std::min(active.height * 0.72f + inactiveSize * 1.6f, boxHeight * 0.42f));

    dl->PushClipRect(ImVec2(min.x + 2.0f, min.y + 2.0f), ImVec2(max.x - 2.0f, max.y - 2.0f), true);

    const ImU32 bright = mixColor(accent, IM_COL32_WHITE, 0.16f);
    const ImU32 soft = withAlpha(accent, 0.92f);

    auto placeLine = [&](const std::string& text, int lineIndex, ImFont* font, float size, bool isActive) {
        if (text.empty() || font == nullptr) return;
        if (!showAdjacent && !isActive) return;

        const float distance = static_cast<float>(lineIndex) - g_lyric.position;
        const float away = std::abs(distance);
        if (away > 1.55f) return;

        const float t = std::clamp(away, 0.0f, 1.0f);
        const float fade = away <= 1.0f ? 1.0f : std::clamp((1.55f - away) / 0.55f, 0.0f, 1.0f);
        const float alpha = std::clamp((1.0f - 0.55f * t) * fade, 0.0f, 1.0f);
        if (alpha <= 0.01f) return;

        const FittedLine line = isActive ? active : fitLine(font, text, size, innerWidth, 2);
        if (!line.valid) return;

        const float x = min.x + padding;
        const float y = centerY + distance * gap - line.height * 0.5f;

        if (isActive && away < 0.8f)
        {
            const float halo = 0.055f * (1.0f - away / 0.8f);
            const ImVec2 offsets[4] = {{-2.0f, 0.0f}, {2.0f, 0.0f}, {0.0f, -2.0f}, {0.0f, 2.0f}};
            for (const ImVec2& offset : offsets)
            {
                dl->AddText(font, line.size, ImVec2(x + offset.x, y + offset.y),
                            withAlpha(accent, halo), line.text.c_str(), nullptr, innerWidth);
            }
        }

        dl->AddText(font, line.size, ImVec2(x, y), withAlpha(mixColor(bright, soft, t), alpha),
                    line.text.c_str(), nullptr, innerWidth);
    };

    placeLine(update.lyricPrev, index - 1, fontLyricSmall, inactiveSize, false);
    placeLine(update.lyric, index, fontLyric, activeSize, true);
    placeLine(update.lyricNext, index + 1, fontLyricSmall, inactiveSize, false);

    dl->PopClipRect();

    // soft viewport edges, laid down in strips that follow the rounded corners
    const float fadeHeight = std::min(64.0f, std::max(28.0f, boxHeight * 0.26f));
    drawEdgeFade(dl, min, max, g_cardRadius, std::min(fadeHeight, boxHeight * 0.45f),
                 rgba(22, 20, 30, 1.0f));
}

void drawLoading(ImDrawList* dl, ImVec2 size, ImU32 accent, float alpha)
{
    if (alpha <= 0.01f) return;

    const ImVec2 min(0.0f, kContentTop);
    dl->AddRectFilled(min, size, rgba(8, 8, 11, 0.94f * alpha), kWindowRounding, ImDrawFlags_RoundCornersBottom);

    const ImVec2 center(size.x * 0.5f, (kContentTop + size.y) * 0.5f - 12.0f);
    const float radius = 20.0f;
    const float start = g_clock * 2.3f;

    dl->PathArcTo(center, radius, start, start + 3.9f, 32);
    dl->PathStroke(withAlpha(accent, 0.95f * alpha), 0, 3.2f);
    dl->PathArcTo(center, radius, start + 3.9f, start + 6.28318f, 32);
    dl->PathStroke(rgba(255, 255, 255, 0.08f * alpha), 0, 3.2f);

    const char* caption = "waking spotify up";
    const float width = textWidth(fontSmall, 13.0f, caption);
    dl->AddText(fontSmall, 13.0f, ImVec2(center.x - width * 0.5f, center.y + 38.0f),
                rgba(150, 150, 164, alpha), caption);
}

// The user card: frosted surface, avatar, name and handle, with the single
// live indicator tucked inside it instead of floating on the background.
void drawDiscordPanel(ImDrawList* dl, const Update& update, ImVec2 min, float width, ImU32 accent,
                      ImTextureID avatar)
{
    constexpr float height = 92.0f;
    constexpr float padding = 16.0f;
    const ImVec2 max(min.x + width, min.y + height);
    drawFrostedPanel(dl, min, max, g_cardRadius, accent);

    const float size = 48.0f;
    const ImVec2 avatarMin(min.x + padding, min.y + (height - size) * 0.5f);
    const ImVec2 avatarMax(avatarMin.x + size, avatarMin.y + size);
    const ImVec2 center(avatarMin.x + size * 0.5f, avatarMin.y + size * 0.5f);

    if (avatar != 0)
    {
        dl->AddImageRounded(avatar, avatarMin, avatarMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                            IM_COL32_WHITE, size * 0.5f);
    }
    else
    {
        dl->AddCircleFilled(center, size * 0.5f, kSurfaceHover, 32);
        const std::string initial = update.discordDisplay.empty() ? "?" : update.discordDisplay.substr(0, 1);
        const float initialWidth = textWidth(fontLabel, 15.0f, initial.c_str());
        const float initialHeight = textHeight(fontLabel, 15.0f);
        dl->AddText(fontLabel, 15.0f, ImVec2(center.x - initialWidth * 0.5f, center.y - initialHeight * 0.5f),
                    kTextMuted, initial.c_str());
    }
    dl->AddCircle(center, size * 0.5f, kSurfaceBorder, 32, 1.2f);

    const float textX = avatarMax.x + 14.0f;
    const float textRoom = max.x - padding - textX;
    drawText(dl, fontBody, 14.0f, update.discordDisplay.empty() ? "Not connected" : update.discordDisplay,
             textX, min.y + 16.0f, kText, textRoom);
    drawText(dl, fontSmall, 12.0f, update.discordUsername.empty() ? std::string() : "@" + update.discordUsername,
             textX, min.y + 37.0f, kTextMuted, textRoom);

    std::string status;
    ImU32 color = rgba(140, 140, 156, 1.0f);
    if (update.needsDiscordToken)
    {
        status = "No token yet";
        color = rgba(229, 72, 77, 0.95f);
    }
    else if (update.discordRateLimitSeconds > 0)
    {
        status = "Rate limited - retrying in " + std::to_string(update.discordRateLimitSeconds) + "s";
        color = rgba(245, 196, 81, 0.95f);
    }
    else if (!update.discordProblem.empty())
    {
        status = update.discordProblem;
        color = rgba(245, 196, 81, 0.90f);
    }
    else
    {
        status = "Status is live";
        color = withAlpha(accent, 0.85f);
    }

    dl->AddCircleFilled(ImVec2(textX + 3.0f, min.y + 65.0f), 3.0f, color, 16);
    drawText(dl, fontSmall, 12.0f, status, textX + 12.0f, min.y + 58.0f, color, textRoom - 12.0f);
}

bool dynamicSwatch(const char* id, bool selected, ImVec2 pos)
{
    const float dt = ImGui::GetIO().DeltaTime;
    const ImVec2 size(28.0f, 28.0f);

    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();

    Anim& state = anim(ImGui::GetID(id));
    state.hover = lerpTo(state.hover, hovered ? 1.0f : 0.0f, dt, 16.0f);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 center(pos.x + 14.0f, pos.y + 14.0f);
    const float radius = 10.0f + state.hover * 1.5f;

    const ImU32 ring[6] = {
        IM_COL32(255, 94, 98, 255), IM_COL32(255, 190, 84, 255), IM_COL32(120, 220, 140, 255),
        IM_COL32(86, 176, 250, 255), IM_COL32(158, 122, 250, 255), IM_COL32(240, 120, 200, 255),
    };

    for (int i = 0; i < 6; ++i)
    {
        const float a0 = (static_cast<float>(i) / 6.0f) * 6.28318f;
        const float a1 = (static_cast<float>(i + 1) / 6.0f) * 6.28318f;
        dl->PathArcTo(center, radius, a0, a1, 10);
        dl->PathStroke(ring[i], 0, radius * 0.95f);
    }

    dl->AddCircleFilled(center, radius * 0.42f, rgba(12, 12, 15, 0.85f), 24);
    dl->AddCircle(center, radius + 0.5f, rgba(255, 255, 255, selected ? 0.75f : 0.25f), 32, 1.2f);
    if (selected)
    {
        dl->AddCircle(center, radius + 3.5f, rgba(255, 255, 255, 0.40f), 32, 1.5f);
    }

    return clicked;
}

void drawOnboarding(App& app, ImDrawList* dl, ImVec2 size, ImU32 accent)
{
    static float appear = 0.0f;
    appear = lerpTo(appear, 1.0f, ImGui::GetIO().DeltaTime, 6.0f);

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), size, rgba(6, 6, 9, 0.80f * appear), kWindowRounding);

    const float cardWidth = 620.0f;
    const float cardHeight = 452.0f;
    const ImVec2 min((size.x - cardWidth) * 0.5f, (size.y - cardHeight) * 0.5f + 4.0f);
    const ImVec2 max(min.x + cardWidth, min.y + cardHeight);
    drawFrostedPanel(dl, min, max, g_cardRadius, accent);

    const int step = std::clamp(app.wizardStep, 0, 4);

    static const char* titles[5] = {"welcome to spotcord", "connect spotify", "connect discord",
                                    "make it yours", "you are all set"};
    static const char* bodies[5] = {
        "Your Spotify lyrics, live in your Discord status - about two minutes to set up.",
        "Create a Spotify app and paste its two keys below.",
        "Paste your Discord token, or let spotcord look for the one your browser saved.",
        "Choose the accent and the glass - everything here can be changed later.",
        "Spotify and Discord are wired up - press start, then play something.",
    };

    const float railX = min.x + 42.0f;
    const float railTop = min.y + 66.0f;
    const float railGap = 52.0f;
    for (int i = 0; i < 5; ++i)
    {
        const float y = railTop + static_cast<float>(i) * railGap;
        if (i < 4)
        {
            dl->AddLine(ImVec2(railX, y + 8.0f), ImVec2(railX, y + railGap - 8.0f),
                        rgba(255, 255, 255, 0.10f), 1.5f);
        }

        const bool done = i < step;
        const bool current = i == step;
        if (current)
        {
            drawGlow(dl, ImVec2(railX - 9.0f, y - 9.0f), ImVec2(railX + 9.0f, y + 9.0f), 9.0f, accent, 1.1f);
        }
        const ImU32 dot = done ? withAlpha(accent, 0.90f) : current ? accent : rgba(255, 255, 255, 0.16f);
        dl->AddCircleFilled(ImVec2(railX, y), current ? 6.0f : 4.0f, dot, 24);
    }

    const float contentX = min.x + 98.0f;
    const float contentWidth = cardWidth - 98.0f - 34.0f;

    char stepLabel[32];
    if (step == 4)
    {
        std::snprintf(stepLabel, sizeof(stepLabel), "READY");
    }
    else
    {
        std::snprintf(stepLabel, sizeof(stepLabel), "STEP %d OF 4", step + 1);
    }

    drawText(dl, fontLabel, 12.0f, stepLabel, contentX, min.y + 34.0f, kTextFaint);
    drawText(dl, fontHeader, 26.0f, titles[step], contentX, min.y + 52.0f, kText, contentWidth);
    drawText(dl, fontSmall, 13.0f, bodies[step], contentX, min.y + 92.0f, kTextMuted, contentWidth);

    const float y0 = min.y + 140.0f;

    if (step == 1)
    {
        drawText(dl, fontSmall, 13.0f, "Client ID", contentX, y0, kTextMuted);
        if (textField("##wiz-client-id", "paste your client id", app.cfg.clientId, false,
                      ImVec2(contentX, y0 + 18.0f), contentWidth, accent))
        {
            appSaveConfig(app);
        }

        drawText(dl, fontSmall, 13.0f, "Client secret", contentX, y0 + 66.0f, kTextMuted);
        if (textField("##wiz-client-secret", "paste your client secret", app.cfg.clientSecret, true,
                      ImVec2(contentX, y0 + 84.0f), contentWidth, accent))
        {
            appSaveConfig(app);
        }

        drawText(dl, fontSmall, 12.0f,
                 "You will be asked to approve Spotify access once the setup finishes.",
                 contentX, y0 + 140.0f, kTextFaint, contentWidth);
    }
    else if (step == 2)
    {
        if (!app.wizardImportTried && app.cfg.discordToken.empty())
        {
            app.wizardImportTried = true;
            appOpenDiscordImport(app);
        }

        drawText(dl, fontSmall, 13.0f, "Account token", contentX, y0, kTextMuted);
        if (textField("##wiz-token", "paste your discord token", app.cfg.discordToken, true,
                      ImVec2(contentX, y0 + 18.0f), contentWidth, accent))
        {
            appSaveConfig(app);
            appVerifyAccounts(app);
        }

        if (ghostButton("##wiz-scan", "find my account", ImVec2(contentX, y0 + 68.0f),
                        ImVec2(158.0f, 30.0f), accent))
        {
            app.wizardImportTried = true;
            appOpenDiscordImport(app);
        }

        drawText(dl, fontSmall, 12.0f, "Checks the Discord clients first, then your browsers",
                 contentX + 172.0f, y0 + 77.0f, kTextMuted, contentWidth - 172.0f);

        drawText(dl, fontSmall, 12.0f,
                 "devtools on discord.com, any request to discord.com/api, copy the Authorization header",
                 contentX, y0 + 112.0f, kTextFaint, contentWidth);
    }
    else if (step == 3)
    {
        static const char* presets[6] = {"#5b7cfa", "#1db954", "#ff4655", "#f5c451", "#b789ff", "#2fd3c6"};
        static const char* presetIds[6] = {"##wiz-swatch-0", "##wiz-swatch-1", "##wiz-swatch-2",
                                           "##wiz-swatch-3", "##wiz-swatch-4", "##wiz-swatch-5"};
        for (int i = 0; i < 6; ++i)
        {
            ImU32 color = IM_COL32(255, 255, 255, 255);
            parseHexColor(presets[i], color);
            if (swatch(presetIds[i], color, app.cfg.accent == presets[i],
                       ImVec2(contentX + static_cast<float>(i) * 38.0f, y0)))
            {
                app.cfg.accent = presets[i];
                app.cfg.albumColorSync = false;
                appSaveConfig(app);
            }
        }
        if (dynamicSwatch("##wiz-swatch-dynamic", app.cfg.albumColorSync,
                          ImVec2(contentX + 6.0f * 38.0f, y0)))
        {
            app.cfg.albumColorSync = !app.cfg.albumColorSync;
            appSaveConfig(app);
        }
        drawText(dl, fontSmall, 12.0f, "The rainbow one follows the album cover", contentX, y0 + 34.0f,
                 kTextFaint, contentWidth);

        static bool wizardDirty = false;
        if (sliderRow("##wiz-speed", "Animation speed", app.cfg.animSpeed, 25, 250,
                      ImVec2(contentX, y0 + 62.0f), contentWidth, accent, "%"))
        {
            wizardDirty = true;
        }
        if (sliderRow("##wiz-lyric-size", "Lyric size", app.cfg.lyricSize, 14, 24,
                      ImVec2(contentX, y0 + 108.0f), contentWidth, accent, "px"))
        {
            wizardDirty = true;
        }
        if (wizardDirty && !ImGui::IsAnyItemActive())
        {
            appSaveConfig(app);
            wizardDirty = false;
        }
    }
    else if (step == 4)
    {
        const bool spotifyReady = app.cfg.spotifyComplete();
        const bool discordReady = !app.cfg.discordToken.empty();

        drawText(dl, fontBody, 16.0f, spotifyReady ? "Spotify is connected" : "Spotify is not connected yet",
                 contentX, y0, spotifyReady ? kText : rgba(245, 196, 81, 0.95f));
        drawText(dl, fontBody, 16.0f, discordReady ? "Discord is connected" : "Discord has no token yet",
                 contentX, y0 + 34.0f, discordReady ? kText : rgba(245, 196, 81, 0.95f));
        drawText(dl, fontSmall, 13.0f,
                 spotifyReady && discordReady
                     ? "That is everything - the status updates as soon as a song starts."
                     : "Any missing piece can be finished later from the settings tab.",
                 contentX, y0 + 72.0f, kTextMuted, contentWidth);
    }

    const float footerY = max.y - 62.0f;
    if (step > 0)
    {
        if (ghostButton("##wiz-back", "back", ImVec2(contentX, footerY), ImVec2(84.0f, 34.0f), accent))
        {
            app.wizardStep = step - 1;
        }
    }

    if ((step == 1 || step == 2) &&
        ghostButton("##wiz-skip", "skip for now", ImVec2(max.x - 34.0f - 258.0f, footerY),
                    ImVec2(104.0f, 34.0f), accent))
    {
        app.wizardStep = step + 1;
    }

    const char* forward = step == 4 ? "start listening" : (step == 0 ? "get started" : "continue");
    if (primaryButton("##wiz-next", forward, ImVec2(max.x - 34.0f - 150.0f, footerY),
                      ImVec2(150.0f, 34.0f), true, accent))
    {
        if (step == 4)
        {
            app.cfg.onboarded = true;
            appSaveConfig(app);
        }
        else
        {
            app.wizardStep = step + 1;
        }
    }
}

// Hand-written lyrics for the playing track: the timestamp format the engine
// already parses, tidied up on save.
void drawLyricsEditor(App& app, ImVec2 size, ImU32 accent)
{
    if (!g_lyricsEditorOpen) return;

    ImGui::SetNextWindowPos(ImVec2((size.x - 560.0f) * 0.5f, (size.y - 452.0f) * 0.5f));
    ImGui::SetNextWindowSize(ImVec2(560.0f, 452.0f));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 18.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 8.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, rgba(18, 16, 24, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, rgba(255, 255, 255, 0.12f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, rgba(12, 11, 16, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, rgba(16, 15, 21, 0.96f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, rgba(20, 18, 26, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, kText);
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, withAlpha(accent, 0.35f));
    ImGui::PushStyleColor(ImGuiCol_Button, withAlpha(accent, 0.26f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, withAlpha(accent, 0.40f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, withAlpha(accent, 0.52f));

    ImGui::Begin("##lyrics-editor", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);

    ImGui::PushFont(fontDisplay);
    ImGui::TextUnformatted("Custom lyrics");
    ImGui::PopFont();

    ImGui::PushFont(fontSmall);
    ImGui::TextWrapped("%s", (g_lyricsEditorTitle + "  -  " + g_lyricsEditorArtist).c_str());
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.604f, 0.588f, 0.659f, 1.0f));
    ImGui::TextUnformatted("[00:05] First lyric    [00:15] Second line");
    ImGui::PopStyleColor();

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 10.0f));
    ImGui::InputTextMultiline("##custom-lyrics", g_lyricsEditorText, sizeof(g_lyricsEditorText),
                              ImVec2(-1.0f, 262.0f));
    ImGui::PopStyleVar();
    ImGui::PopFont();

    ImGui::Spacing();
    if (ImGui::Button("Save", ImVec2(110.0f, 34.0f)))
    {
        setCustomLyrics(g_lyricsEditorTitle, g_lyricsEditorArtist, normaliseCustomLyrics(g_lyricsEditorText));
        g_lyricsEditorOpen = false;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(110.0f, 34.0f)))
    {
        g_lyricsEditorOpen = false;
    }

    ImGui::End();
    ImGui::PopStyleColor(10);
    ImGui::PopStyleVar(5);
}

bool drawDiscordImport(App& app, ImVec2 size, ImU32 accent)
{
    const DiscordImport state = appImportState(app);
    if (!state.active) return false;

    const float dt = ImGui::GetIO().DeltaTime;

    // its own window, opened after the frame is laid out: the panel is the
    // hovered window while it is up, so no widget underneath can be pressed
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##discord-import", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                 ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav |
                 ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PopStyleVar(2);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), size, rgba(6, 6, 9, 0.74f), kWindowRounding);

    const float cardWidth = 528.0f;
    const float cardHeight = 442.0f;
    const ImVec2 min((size.x - cardWidth) * 0.5f, (size.y - cardHeight) * 0.5f);
    const ImVec2 max(min.x + cardWidth, min.y + cardHeight);
    drawFrostedPanel(dl, min, max, g_cardRadius, accent);

    drawText(dl, fontHeader, 22.0f, "connect discord", min.x + 28.0f, min.y + 22.0f, kText, cardWidth - 90.0f);
    drawText(dl, fontSmall, 13.0f, state.status, min.x + 28.0f, min.y + 56.0f, kTextMuted, cardWidth - 56.0f);

    if (iconButton("##import-close", ImVec2(max.x - 44.0f, min.y + 12.0f), true, accent))
    {
        appImportClose(app);
    }

    const float rowX = min.x + 28.0f;
    const float rowWidth = cardWidth - 56.0f;
    float rowY = min.y + 92.0f;

    if (state.stage == 0)
    {
        for (size_t i = 0; i < state.sources.size(); ++i)
        {
            char id[64];
            std::snprintf(id, sizeof(id), "##import-source-%zu", i);

            ImGui::SetCursorScreenPos(ImVec2(rowX, rowY));
            const bool clicked = ImGui::InvisibleButton(id, ImVec2(rowWidth, 44.0f));
            const bool hovered = ImGui::IsItemHovered();

            Anim& row = anim(ImGui::GetID(id));
            row.hover = lerpTo(row.hover, hovered ? 1.0f : 0.0f, dt, 14.0f);

            const ImVec2 rowMin(rowX, rowY);
            const ImVec2 rowMax(rowX + rowWidth, rowY + 44.0f);
            dl->AddRectFilled(rowMin, rowMax,
                              mixColor(rgba(255, 255, 255, 0.03f), rgba(255, 255, 255, 0.08f), row.hover),
                              kControlRounding);
            dl->AddRect(rowMin, rowMax,
                        mixColor(rgba(255, 255, 255, 0.10f), withAlpha(accent, 0.70f), row.hover),
                        kControlRounding, 0, 1.0f);

            drawText(dl, fontBody, 15.0f, state.sources[i].label, rowX + 14.0f, rowY + 13.0f,
                     kText, rowWidth - 120.0f);
            if (row.hover > 0.40f)
            {
                drawTextRight(dl, fontSmall, 12.0f, "use this", rowMax.x - 14.0f, rowY + 15.0f,
                              withAlpha(accent, 0.95f));
            }

            if (clicked) appImportUseSource(app, state.sources[i].id);
            rowY += 52.0f;
        }

        drawText(dl, fontSmall, 12.0f, "Discord clients are checked before any browser", rowX, max.y - 52.0f,
                 kTextFaint, rowWidth);
    }
    else if (state.stage == 1)
    {
        const ImVec2 center(min.x + cardWidth * 0.5f, rowY + 108.0f);
        const float start = g_clock * 2.4f;

        dl->PathArcTo(center, 20.0f, start, start + 3.9f, 32);
        dl->PathStroke(withAlpha(accent, 0.95f), 0, 3.2f);
        dl->PathArcTo(center, 20.0f, start + 3.9f, start + 6.28318f, 32);
        dl->PathStroke(rgba(255, 255, 255, 0.08f), 0, 3.2f);

        drawText(dl, fontSmall, 12.0f, "Reading local storage", center.x - 52.0f, center.y + 36.0f,
                 kTextFaint, 120.0f);
    }
    else if (state.stage == 2)
    {
        for (size_t i = 0; i < state.accounts.size(); ++i)
        {
            char id[64];
            std::snprintf(id, sizeof(id), "##import-account-%zu", i);

            ImGui::SetCursorScreenPos(ImVec2(rowX, rowY));
            const bool clicked = ImGui::InvisibleButton(id, ImVec2(rowWidth, 52.0f));
            const bool hovered = ImGui::IsItemHovered();

            Anim& row = anim(ImGui::GetID(id));
            row.hover = lerpTo(row.hover, hovered ? 1.0f : 0.0f, dt, 14.0f);

            const ImVec2 rowMin(rowX, rowY);
            const ImVec2 rowMax(rowX + rowWidth, rowY + 52.0f);
            dl->AddRectFilled(rowMin, rowMax,
                              mixColor(rgba(255, 255, 255, 0.03f), rgba(255, 255, 255, 0.08f), row.hover),
                              kControlRounding);
            dl->AddRect(rowMin, rowMax,
                        mixColor(rgba(255, 255, 255, 0.10f), withAlpha(accent, 0.70f), row.hover),
                        kControlRounding, 0, 1.0f);

            dl->AddCircleFilled(ImVec2(rowX + 20.0f, rowY + 26.0f), 4.0f, withAlpha(accent, 0.90f), 20);
            drawText(dl, fontBody, 15.0f, state.accounts[i].display, rowX + 36.0f, rowY + 10.0f,
                     kText, rowWidth - 60.0f);
            drawText(dl, fontSmall, 12.0f, "@" + state.accounts[i].handle, rowX + 36.0f, rowY + 30.0f,
                     kTextMuted, rowWidth - 60.0f);

            if (clicked) appImportApplyAccount(app, i);
            rowY += 60.0f;
        }
    }
    else
    {
        if (!state.detail.empty())
        {
            drawText(dl, fontSmall, 12.0f, state.detail, rowX, rowY + 2.0f, kTextMuted, rowWidth);
        }
        drawText(dl, fontSmall, 12.0f, "You can also paste the token yourself in settings", rowX,
                 rowY + 26.0f, kTextFaint, rowWidth);

        const float buttonY = max.y - 52.0f;
        if (ghostButton("##import-retry", "look again", ImVec2(rowX, buttonY),
                        ImVec2(104.0f, 32.0f), accent))
        {
            appOpenDiscordImport(app);
        }
        if (!state.fallback.empty() &&
            ghostButton("##import-browser", "use a browser instead", ImVec2(rowX + 112.0f, buttonY),
                        ImVec2(176.0f, 32.0f), accent))
        {
            appImportUseFallback(app);
        }
        if (ghostButton("##import-close-2", "close", ImVec2(max.x - 28.0f - 96.0f, buttonY),
                        ImVec2(96.0f, 32.0f), accent))
        {
            appImportClose(app);
        }
    }

    ImGui::End();
    return true;
}

struct Card {
    ImVec2 min;
    ImVec2 max;
    ImVec2 inner;
    float width = 0.0f;
};

// Every page's card is tall enough to fill the settings viewport.
Card beginCard(ImDrawList* dl, float height, ImU32 accent)
{
    Card card;
    // pulled in from the scroll viewport's edges so the panel's soft depth has
    // room and never clips into a straight line at the child window's bounds
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    card.min = ImVec2(cursor.x + kSettingsInset, cursor.y);
    card.width = ImGui::GetContentRegionAvail().x - kSettingsInset * 2.0f;
    card.max = ImVec2(card.min.x + card.width, card.min.y + height);
    card.inner = ImVec2(card.min.x + kCardPadding, card.min.y + kCardPadding);
    drawFrostedPanel(dl, card.min, card.max, g_cardRadius, accent);
    ImGui::Dummy(ImVec2(card.width, height + 32.0f));
    return card;
}

void endCard(const Card& card)
{
    // back to the list's own left edge, so the next card applies its inset once
    ImGui::SetCursorScreenPos(ImVec2(card.min.x - kSettingsInset, card.max.y + 32.0f));
}

std::string clockText(double milliseconds)
{
    const int totalSeconds = static_cast<int>(std::max(0.0, milliseconds) / 1000.0);
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%d:%02d", totalSeconds / 60, totalSeconds % 60);
    return std::string(buffer);
}


} // namespace

void init()
{
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();

    style.WindowRounding = 0.0f;
    style.ChildRounding = kCardRounding;
    style.PopupRounding = kCardRounding;
    style.FrameRounding = kControlRounding;
    style.GrabRounding = kControlRounding;
    style.ScrollbarRounding = kControlRounding;
    style.WindowPadding = ImVec2(0.0f, 0.0f);
    style.FramePadding = ImVec2(10.0f, 8.0f);
    style.ItemSpacing = ImVec2(8.0f, 8.0f);
    style.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    style.ScrollbarSize = 8.0f;
    style.GrabMinSize = 10.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 0.0f;
    style.FrameBorderSize = 0.0f;
    style.AntiAliasedLines = true;
    style.AntiAliasedLinesUseTex = true;
    style.AntiAliasedFill = true;
    style.CircleTessellationMaxError = 0.15f;

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = ImVec4(0.953f, 0.953f, 0.965f, 1.00f);
    colors[ImGuiCol_TextDisabled] = ImVec4(0.42f, 0.42f, 0.47f, 1.00f);
    colors[ImGuiCol_WindowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_PopupBg] = ImVec4(0.055f, 0.055f, 0.07f, 0.98f);
    colors[ImGuiCol_Border] = ImVec4(1.0f, 1.0f, 1.0f, 0.12f);
    colors[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_FrameBg] = ImVec4(1.0f, 1.0f, 1.0f, 0.05f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.07f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    colors[ImGuiCol_ScrollbarGrab] = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
    colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.22f);
    colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.30f);
    colors[ImGuiCol_TextSelectedBg] = ImVec4(0.36f, 0.49f, 0.98f, 0.35f);
    colors[ImGuiCol_Header] = ImVec4(1.0f, 1.0f, 1.0f, 0.08f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(1.0f, 1.0f, 1.0f, 0.12f);
    colors[ImGuiCol_HeaderActive] = ImVec4(1.0f, 1.0f, 1.0f, 0.16f);

    ImGui::GetIO().IniFilename = nullptr;
}

// Blocking gate for a missing or rejected account. The app behind is frosted
// over and disabled; only these controls work until both are connected.
void drawAuthGate(App& app, ImVec2 size, ImU32 accent, bool needSpotify, bool needDiscord)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddRectFilled(ImVec2(0.0f, 0.0f), size, rgba(7, 7, 10, 0.72f));
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), size, rgba(12, 11, 17, 0.45f));

    const float cardWidth = 520.0f;
    const float cardHeight = (needSpotify && needDiscord) ? 420.0f : 320.0f;
    const ImVec2 min((size.x - cardWidth) * 0.5f, (size.y - cardHeight) * 0.5f);
    const ImVec2 max(min.x + cardWidth, min.y + cardHeight);
    drawFrostedPanel(dl, min, max, 14.0f, accent);

    const float x = min.x + 26.0f;
    const float w = cardWidth - 52.0f;
    float y = min.y + 22.0f;

    drawTrackedText(dl, fontDisplay, 22.0f, "One more step", x, y, kText, -0.44f, w);
    y += 34.0f;
    drawText(dl, fontSmall, 13.0f,
             "spotcord needs both accounts before it can put lyrics on your Discord status.",
             x, y, kTextMuted, w);
    y += 30.0f;

    static float copiedUntil = 0.0f;

    if (needSpotify)
    {
        drawText(dl, fontLabel, 13.0f, "Spotify", x, y, kTextSoft);
        y += 22.0f;

        const bool busy = appSignInBusy(app);
        const std::string status = appSignInStatus(app);
        drawText(dl, fontSmall, 13.0f,
                 busy ? "Waiting for you to approve in the browser..."
                      : (status.empty() ? "Authorise spotcord in your browser to continue." : status),
                 x, y, busy ? kTextMuted : rgba(245, 196, 81, 0.92f), w);
        y += 24.0f;

        const std::string url = appSignInUrl(app);
        const bool copied = g_clock < copiedUntil;
        if (ghostButton("##gate-copy", copied ? "Copied" : "Copy link", ImVec2(x, y),
                        ImVec2(116.0f, 32.0f), accent) && !url.empty())
        {
            ImGui::SetClipboardText(url.c_str());
            copiedUntil = g_clock + 1.6f;
        }
        if (ghostButton("##gate-open", "Open browser", ImVec2(x + 128.0f, y),
                        ImVec2(150.0f, 32.0f), accent) && !busy)
        {
            appSignInSpotify(app);
        }
        y += 48.0f;
    }

    if (needDiscord)
    {
        drawText(dl, fontLabel, 13.0f, "Discord", x, y, kTextSoft);
        y += 22.0f;
        if (textField("##gate-token", "paste your discord account token", app.cfg.discordToken, true,
                      ImVec2(x, y), w, accent))
        {
            appSaveConfig(app);
            appVerifyAccounts(app);
        }
        y += 44.0f;
        if (ghostButton("##gate-find", "Find my account", ImVec2(x, y), ImVec2(166.0f, 32.0f), accent))
        {
            appOpenDiscordImport(app);
        }
        y += 44.0f;
    }

    drawText(dl, fontSmall, 12.0f, "Everything unlocks once both are connected.", x, max.y - 30.0f,
             kTextFaint, w);
}

Frame draw(App& app)
{
    Frame frame;

    const ImGuiIO& io = ImGui::GetIO();
    const float dt = io.DeltaTime;
    g_clock += dt;

    g_animScale = std::clamp(static_cast<float>(app.cfg.animSpeed) / 100.0f, 0.25f, 2.5f);
    g_cardRadius = std::clamp(static_cast<float>(app.cfg.cardRadius), 0.0f, 24.0f);
    g_lyricSize = std::clamp(static_cast<float>(app.cfg.lyricSize), 12.0f, 30.0f);
    g_panelOpacity = std::clamp(static_cast<float>(app.cfg.panelOpacity) / 100.0f, 0.4f, 1.0f);
    g_ambient = std::clamp(static_cast<float>(app.cfg.ambientGlow) / 100.0f, 0.0f, 1.0f);

    const Update update = app.snapshot();
    const ImU32 accent = resolveAccent(app, dt);
    const ImVec2 windowSize = io.DisplaySize;

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(windowSize);
    const ImGuiWindowFlags windowFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavFocus;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("##spotcord", nullptr, windowFlags);
    ImGui::PopStyleVar();

    ImDrawList* dl = ImGui::GetWindowDrawList();

    // borderless shell with rounded corners, then the cover-tinted ambient field
    dl->AddRectFilled(ImVec2(0.0f, 0.0f), windowSize, IM_COL32(0x0B, 0x0A, 0x0E, 255),
                      kWindowRounding);

    const ImU32 seed = app.artAccent != 0 ? app.artAccent : configuredAccent(app);
    const ImU32 seedAlt = app.artAccentAlt != 0 ? app.artAccentAlt
                                                : mixColor(seed, IM_COL32(0x8B, 0x6C, 0xEF, 255), 0.55f);
    const ImU32 seedWarm = app.artAccentWarm != 0 ? app.artAccentWarm
                                                  : mixColor(seed, IM_COL32(0x2F, 0xD3, 0xC6, 255), 0.50f);
    static TintTrack trackA;
    static TintTrack trackB;
    static TintTrack trackC;
    const ImU32 ambientA = trackTint(seed, trackA, dt);
    const ImU32 ambientB = trackTint(seedAlt, trackB, dt);
    const ImU32 ambientC = trackTint(seedWarm, trackC, dt);
    drawAmbientBackdrop(dl, windowSize, ambientA, ambientB, ambientC);

    const int tabAtStart = g_tab;
    const bool onboarding = !app.cfg.onboarded;

    // Access gate: nothing is usable until Spotify and Discord are connected.
    const bool spotifyReady = !trim(app.cfg.clientId).empty() && !trim(app.cfg.clientSecret).empty();

    // a fresh sign-in leaves the old "needs login" flag set until the engine
    // polls again, so do not re-gate straight after a success
    static double authGraceUntil = 0.0;
    static std::string lastSignInStatus;
    const std::string signInStatus = appSignInStatus(app);
    if (signInStatus == "signed in" && lastSignInStatus != "signed in")
    {
        authGraceUntil = ImGui::GetTime() + 8.0;
    }
    lastSignInStatus = signInStatus;

    const bool authRejected = update.needsSpotifyLogin && ImGui::GetTime() > authGraceUntil;
    const bool needSpotify = !onboarding && spotifyReady && (app.cfg.refreshToken.empty() || authRejected);
    const bool needDiscord = !onboarding && trim(app.cfg.discordToken).empty();
    const bool gated = needSpotify || needDiscord;

    static bool gateSignInStarted = false;
    if (!needSpotify)
    {
        gateSignInStarted = false;
    }
    else if (!gateSignInStarted && !appSignInBusy(app))
    {
        gateSignInStarted = true;
        appSignInSpotify(app);
    }

    ImGui::BeginDisabled(gated);

    if (onboarding)
    {
        drawOnboarding(app, dl, windowSize, accent);
    }
    else if (g_tab == 0)
    {
        const std::string problem = !update.spotifyProblem.empty() ? update.spotifyProblem : update.discordProblem;
        const bool hasAlert = !problem.empty();

        float top = kContentTop + 12.0f;
        if (hasAlert)
        {
            const ImVec2 alertMin(kMargin, kContentTop + 4.0f);
            const ImVec2 alertMax(windowSize.x - kMargin, alertMin.y + 44.0f);
            drawFrostedPanel(dl, alertMin, alertMax, g_cardRadius, accent);
            drawText(dl, fontSmall, 13.0f, problem, alertMin.x + 16.0f, alertMin.y + 14.0f,
                     rgba(240, 240, 246, 0.92f), alertMax.x - alertMin.x - 110.0f);
            if (ghostButton("##fix", "Fix", ImVec2(alertMax.x - 76.0f, alertMin.y + 8.0f),
                            ImVec2(60.0f, 28.0f), accent))
            {
                g_tab = 1;
            }
            top = alertMax.y + 18.0f;
        }

        const float footerHeight = 30.0f;
        const float footerY = windowSize.y - kMargin - footerHeight;
        const float barY = footerY - 34.0f;
        // the footer buttons keep their own strip whether the bar is drawn or not,
        // so hiding the progress bar never lets the lyric card run underneath them
        const float lyricBottom = app.cfg.showProgress ? barY - 10.0f : footerY - 12.0f;

        // the cover and the account block share the left column: the account is
        // pinned into the bottom corner and the cover fills whatever is left
        const float panelHeight = 92.0f;
        const float panelTop = windowSize.y - kMargin - panelHeight;
        const float artSize = std::clamp(panelTop - (top + 4.0f) - 16.0f, 180.0f, 360.0f);
        const ImVec2 artMin(kMargin, top + 4.0f);
        const ImVec2 artMax(artMin.x + artSize, artMin.y + artSize);

        if (app.cfg.showArtGlow) drawArtGlow(dl, artMin, artMax, kArtRounding, accent);

        if (app.artTexture != 0)
        {
            dl->AddImageRounded(app.artTexture, artMin, artMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                IM_COL32_WHITE, kArtRounding);
        }
        else
        {
            dl->AddRectFilled(artMin, artMax, rgba(255, 255, 255, 0.035f), kArtRounding);
            const ImVec2 artCenter(artMin.x + artSize * 0.5f, artMin.y + artSize * 0.5f);
            const float pulse = 0.5f + 0.5f * std::sin(g_clock * 1.7f);
            dl->AddCircle(artCenter, 42.0f + pulse * 8.0f, withAlpha(accent, 0.10f + 0.12f * pulse), 64, 1.5f);
            dl->AddCircle(artCenter, 58.0f, rgba(255, 255, 255, 0.05f), 64, 1.0f);
            if (fontBody != nullptr)
            {
                const char* note = "\xE2\x99\xAA";
                const ImVec2 noteSize = fontBody->CalcTextSizeA(56.0f, 8192.0f, 0.0f, note);
                dl->AddText(fontBody, 56.0f,
                            ImVec2(artCenter.x - noteSize.x * 0.5f, artCenter.y - noteSize.y * 0.5f),
                            withAlpha(accent, 0.45f), note);
            }
        }

        dl->AddRect(ImVec2(artMin.x + 0.5f, artMin.y + 0.5f), ImVec2(artMax.x - 0.5f, artMax.y - 0.5f),
                    kSurfaceBorder, kArtRounding, 0, 1.0f);

        if (app.cfg.showDiscordPanel)
        {
            drawDiscordPanel(dl, update, ImVec2(kMargin, panelTop), artSize, accent, app.avatarTexture);
        }

        const float columnX = artMax.x + 28.0f;
        const float columnWidth = windowSize.x - kMargin - columnX;

        const std::string trackTitle = update.title.empty() ? "nothing playing" : update.title;
        const float titleSize = std::clamp(static_cast<float>(app.cfg.titleSize), 16.0f, 32.0f);
        drawTrackedText(dl, fontDisplay, titleSize, trackTitle, columnX, top - 8.0f, kText, -0.46f,
                        columnWidth);
        if (app.cfg.showArtistLine)
        {
            drawText(dl, fontSmall, 13.0f, update.artist, columnX, top + 24.0f,
                     rgba(190, 188, 204, 0.74f), columnWidth);
        }

        const ImVec2 lyricMin(columnX, top + 54.0f);
        const ImVec2 lyricMax(columnX + columnWidth, lyricBottom);
        if (lyricMax.y - lyricMin.y > 64.0f)
        {
            drawFrostedPanel(dl, lyricMin, lyricMax, g_cardRadius, accent);
            drawLyricsCard(dl, update, lyricMin, lyricMax, accent, app.cfg.showAdjacentLines);

            // nothing to sing: offer a way to write the lines in by hand
            const bool custom = hasCustomLyrics(update.title, update.artist);
            if ((update.lyricsMissing || custom) && !update.title.empty())
            {
                const char* label = custom ? "Edit lyrics" : "Add lyrics";
                if (ghostButton("##edit-lyrics", label, ImVec2(lyricMax.x - 104.0f, lyricMin.y + 14.0f),
                                ImVec2(92.0f, 28.0f), accent))
                {
                    g_lyricsEditorOpen = true;
                    g_lyricsEditorTitle = update.title;
                    g_lyricsEditorArtist = update.artist;
                    const std::string existing = customLyricsFor(update.title, update.artist);
                    std::snprintf(g_lyricsEditorText, sizeof(g_lyricsEditorText), "%s",
                                  existing.empty() ? "[00:00] " : existing.c_str());
                }
            }
        }

        if (app.cfg.showProgress)
        {
            const ImVec2 barMin(columnX, barY);
            const ImVec2 barMax(columnX + columnWidth, barY + 4.0f);
            drawRecessedWell(dl, barMin, barMax, 2.0f, rgba(16, 15, 20, 0.90f));

            static float barRatio = 0.0f;
            const float barTarget = update.duration > 0.0
                ? static_cast<float>(std::clamp(update.progress / update.duration, 0.0, 1.0))
                : 0.0f;
            barRatio = std::abs(barTarget - barRatio) > 0.25f ? barTarget : lerpTo(barRatio, barTarget, dt, 9.0f);
            const float ratio = barRatio;
            const float fillX = barMin.x + (barMax.x - barMin.x) * ratio;
            if (fillX > barMin.x + 0.5f)
            {
                dl->AddRectFilled(barMin, ImVec2(fillX, barMax.y), accent, 2.0f);
                // refraction: the bottom of the liquid sits a shade deeper
                dl->AddRectFilled(ImVec2(barMin.x, barMin.y + 2.0f), ImVec2(fillX, barMax.y),
                                  rgba(0, 0, 0, 0.18f));
                if (fillX > barMin.x + 3.0f)
                {
                    dl->AddRectFilledMultiColor(ImVec2(barMin.x + 1.0f, barMin.y + 0.5f),
                                                ImVec2(fillX - 1.0f, barMin.y + 1.5f),
                                                rgba(255, 255, 255, 0.0f), rgba(255, 255, 255, 0.45f),
                                                rgba(255, 255, 255, 0.45f), rgba(255, 255, 255, 0.0f));
                }
            }

            if (app.cfg.showTimes)
            {
                drawText(dl, fontSmall, 11.0f, clockText(update.progress), columnX, barY + 10.0f,
                         kTextFaint);
                drawTextRight(dl, fontSmall, 11.0f,
                              update.duration > 0.0 ? clockText(update.duration) : "",
                              columnX + columnWidth, barY + 10.0f, kTextFaint);
            }
        }

        if (ghostButton("##clear-status", "Clear status",
                        ImVec2(columnX + columnWidth - 124.0f, footerY),
                        ImVec2(124.0f, footerHeight), accent))
        {
            appClearStatus(app);
        }

        // freeze the status: cleared now, and nothing is pushed until released
        const bool statusPaused = app.statusPaused;
        if (ghostButton("##status-toggle", statusPaused ? "Resume status" : "Pause status",
                        ImVec2(columnX + columnWidth - 268.0f, footerY),
                        ImVec2(136.0f, footerHeight), accent))
        {
            app.statusPaused = !statusPaused;
            if (!statusPaused) appClearStatus(app);
        }
    }
    else
    {
        // Settings are pages, not a free scroll: one card fills the viewport and
        // a scroll step snaps to the next. There is no scrollbar to drag.
        static int page = 0;
        static float wheelCooldown = 0.0f;
        constexpr int pageCount = 9;
        const float viewportTop = kTitleBarHeight - 8.0f;
        const float viewportHeight = windowSize.y - viewportTop;
        const float pageHeight = viewportHeight - 32.0f;

        if (tabAtStart != 1)
        {
            page = 0;
            wheelCooldown = 0.0f;
        }
        wheelCooldown = std::max(0.0f, wheelCooldown - dt);

        ImDrawList* shellDl = dl;
        ImGui::SetCursorScreenPos(ImVec2(kMargin - kSettingsInset, viewportTop));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##settings-pages",
                          ImVec2(windowSize.x - kMargin * 2.0f + kSettingsInset * 2.0f, viewportHeight),
                          ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                              ImGuiWindowFlags_NoScrollWithMouse);

        dl = ImGui::GetWindowDrawList();

        if (ImGui::IsWindowHovered() && wheelCooldown <= 0.0f)
        {
            const float wheel = ImGui::GetIO().MouseWheel;
            if (std::abs(wheel) > 0.05f)
            {
                page = std::clamp(page + (wheel > 0.0f ? -1 : 1), 0, pageCount - 1);
                wheelCooldown = 0.18f;
            }
        }

        const float pagePitch = pageHeight + 32.0f;
        const float scrollTarget = static_cast<float>(page) * pagePitch;
        const float scrollNow = ImGui::GetScrollY();
        if (!app.cfg.smoothPaging || std::abs(scrollNow - scrollTarget) < 0.5f)
        {
            ImGui::SetScrollY(scrollTarget);
        }
        else
        {
            ImGui::SetScrollY(lerpTo(scrollNow, scrollTarget, dt, 13.0f));
        }

        // a card fills the viewport with the same margin above and below, so a
        // settled page sits dead centre instead of hanging toward the bottom
        ImGui::SetCursorPosY(16.0f);
        const float innerWidth = ImGui::GetContentRegionAvail().x - kCardPadding * 2.0f - kSettingsInset * 2.0f;
        // a slider changes its value every frame it is dragged, so the write is
        // held back until the pointer is released
        static bool cfgDirty = false;

        Card spotify = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Spotify", spotify.inner.x, spotify.inner.y, kText);
        drawText(dl, fontSmall, 13.0f, "The app that reads what you are playing.", spotify.inner.x,
                 spotify.inner.y + 24.0f, kTextMuted);
        drawText(dl, fontSmall, 13.0f, "Client ID", spotify.inner.x, spotify.inner.y + 56.0f, kTextMuted);
        if (textField("##client-id", "paste your client id", app.cfg.clientId, false,
                      ImVec2(spotify.inner.x, spotify.inner.y + 74.0f), innerWidth, accent))
        {
            appSaveConfig(app);
            appResetSpotify(app);
        }
        drawText(dl, fontSmall, 13.0f, "Client secret", spotify.inner.x, spotify.inner.y + 124.0f, kTextMuted);
        if (textField("##client-secret", "paste your client secret", app.cfg.clientSecret, true,
                      ImVec2(spotify.inner.x, spotify.inner.y + 142.0f), innerWidth, accent))
        {
            appSaveConfig(app);
            appResetSpotify(app);
        }

        const bool spotifyLinked = !trim(app.cfg.refreshToken).empty();
        drawChip(dl, ImVec2(spotify.inner.x, spotify.inner.y + 198.0f),
                 spotifyLinked ? "Connected to Spotify" : "Waiting for access",
                 spotifyLinked ? accent : rgba(245, 196, 81, 0.90f), innerWidth);

        endCard(spotify);

        Card discord = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Discord", discord.inner.x, discord.inner.y, kText);
        drawText(dl, fontSmall, 13.0f, "The account whose status the lyric is written to.", discord.inner.x,
                 discord.inner.y + 24.0f, kTextMuted);
        drawText(dl, fontSmall, 13.0f, "Account token", discord.inner.x, discord.inner.y + 56.0f, kTextMuted);
        if (textField("##discord-token", "paste your account token", app.cfg.discordToken, true,
                      ImVec2(discord.inner.x, discord.inner.y + 74.0f), innerWidth, accent))
        {
            appSaveConfig(app);
            appVerifyAccounts(app);
        }
        const bool discordLinked = !trim(app.cfg.discordToken).empty();
        drawChip(dl, ImVec2(discord.inner.x, discord.inner.y + 124.0f), appDiscordAccount(app),
                 discordLinked ? accent : rgba(245, 196, 81, 0.90f), innerWidth);

        // the button only means something while there is no account to find
        if (!discordLinked && ghostButton("##discord-find", "Find my account",
                                         ImVec2(discord.inner.x, discord.inner.y + 162.0f),
                                         ImVec2(158.0f, 30.0f), accent))
        {
            appOpenDiscordImport(app);
        }

        drawText(dl, fontSmall, 13.0f, "Status emoji", discord.inner.x, discord.inner.y + 206.0f,
                 kTextMuted);
        if (textField("##status-emoji", "any emoji, e.g. ♪", app.cfg.statusEmoji, false,
                      ImVec2(discord.inner.x, discord.inner.y + 224.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }
        if (toggleRow("##emoji-after", "Emoji after the text", app.cfg.emojiAfter,
                      ImVec2(discord.inner.x, discord.inner.y + 264.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }

        if (ghostButton("##discord-refresh", "Refresh account",
                        ImVec2(discord.inner.x, discord.inner.y + 296.0f), ImVec2(158.0f, 32.0f), accent))
        {
            appVerifyAccounts(app);
        }
        if (discordLinked &&
            ghostButton("##discord-signout", "Sign out",
                        ImVec2(discord.inner.x + 170.0f, discord.inner.y + 296.0f),
                        ImVec2(112.0f, 32.0f), accent))
        {
            app.cfg.discordToken.clear();
            appSaveConfig(app);
            appVerifyAccounts(app);
        }
        endCard(discord);

        Card presence = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Rich presence", presence.inner.x, presence.inner.y, kText);
        drawText(dl, fontSmall, 13.0f, "A listening card on your profile, driven by the lyric.",
                 presence.inner.x, presence.inner.y + 24.0f, kTextMuted);

        if (toggleRow("##rpc-enabled", "Enable rich presence", app.cfg.rpcEnabled,
                      ImVec2(presence.inner.x, presence.inner.y + 56.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }

        drawText(dl, fontSmall, 13.0f, "Application link", presence.inner.x, presence.inner.y + 96.0f,
                 kTextMuted);
        if (textField("##rpc-app", "paste your app's developer link", app.cfg.rpcAppId, false,
                      ImVec2(presence.inner.x, presence.inner.y + 114.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }
        drawText(dl, fontSmall, 12.0f, "Only this link is needed - the card falls back to your app's icon.",
                 presence.inner.x, presence.inner.y + 160.0f, kTextFaint, innerWidth);

        drawText(dl, fontSmall, 13.0f, "Details", presence.inner.x, presence.inner.y + 200.0f,
                 kTextMuted);
        if (textField("##rpc-details", "{lyric}", app.cfg.rpcDetails, false,
                      ImVec2(presence.inner.x, presence.inner.y + 218.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }

        drawText(dl, fontSmall, 13.0f, "State", presence.inner.x, presence.inner.y + 264.0f,
                 kTextMuted);
        if (textField("##rpc-state", "{title} - {artist}", app.cfg.rpcState, false,
                      ImVec2(presence.inner.x, presence.inner.y + 282.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }

        if (toggleRow("##rpc-elapsed", "Show the elapsed timer", app.cfg.rpcShowElapsed,
                      ImVec2(presence.inner.x, presence.inner.y + 328.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }
        endCard(presence);

        Card status = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Status behaviour", status.inner.x, status.inner.y, kText);
        drawText(dl, fontSmall, 13.0f, "What the custom status says, and how often it changes.",
                 status.inner.x, status.inner.y + 24.0f, kTextMuted);

        drawText(dl, fontSmall, 13.0f, "Status template", status.inner.x, status.inner.y + 52.0f, kTextMuted);
        drawTextRight(dl, fontSmall, 12.0f, "{lyric}  {title}  {artist}  {album}", status.inner.x + innerWidth,
                      status.inner.y + 53.0f, kTextFaint);
        if (textField("##status-template", "{lyric} or listening: {lyric}", app.cfg.statusTemplate, false,
                      ImVec2(status.inner.x, status.inner.y + 70.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }
        drawText(dl, fontSmall, 11.0f,
                 "filters: {lyric.upper}  {artist.lower}  {title.strip}  {artist.capital}  {album.title}"
                 "   -   split templates with | to rotate between them",
                 status.inner.x, status.inner.y + 112.0f, kTextFaint, innerWidth);

        if (toggleRow("##clear-paused", "Clear the status when paused", app.cfg.clearWhenPaused,
                      ImVec2(status.inner.x, status.inner.y + 142.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (sliderRow("##debounce", "Update delay", app.cfg.statusDebounceMs, 0, 5000,
                      ImVec2(status.inner.x, status.inner.y + 176.0f), innerWidth, accent, " ms"))
        {
            cfgDirty = true;
        }

        const float halfWidth = (innerWidth - 12.0f) * 0.5f;
        drawText(dl, fontSmall, 13.0f, "Before the line", status.inner.x, status.inner.y + 230.0f,
                 kTextMuted);
        if (textField("##status-prefix", "listening to", app.cfg.statusPrefix, false,
                      ImVec2(status.inner.x, status.inner.y + 248.0f), halfWidth, accent))
        {
            appSaveConfig(app);
        }
        drawText(dl, fontSmall, 13.0f, "After the line",
                 status.inner.x + halfWidth + 12.0f, status.inner.y + 230.0f, kTextMuted);
        if (textField("##status-suffix", " - spotcord", app.cfg.statusSuffix, false,
                      ImVec2(status.inner.x + halfWidth + 12.0f, status.inner.y + 248.0f), halfWidth,
                      accent))
        {
            appSaveConfig(app);
        }

        drawText(dl, fontSmall, 13.0f, "Longest status", status.inner.x, status.inner.y + 296.0f,
                 kTextMuted);
        const int statusLength = stepper("##status-length", app.cfg.statusMaxLength, 20, 128, 4,
                                        ImVec2(status.inner.x + innerWidth - 138.0f,
                                               status.inner.y + 286.0f),
                                        "", false, accent);
        if (statusLength != app.cfg.statusMaxLength)
        {
            app.cfg.statusMaxLength = statusLength;
            cfgDirty = true;
        }

        drawText(dl, fontSmall, 13.0f, "Rotate every - 0s turns it off", status.inner.x,
                 status.inner.y + 330.0f, kTextMuted);
        const int rotate = stepper("##status-rotate", app.cfg.statusRotateSeconds, 0, 300, 10,
                                   ImVec2(status.inner.x + innerWidth - 138.0f,
                                          status.inner.y + 320.0f),
                                   "s", false, accent);
        if (rotate != app.cfg.statusRotateSeconds)
        {
            app.cfg.statusRotateSeconds = rotate;
            cfgDirty = true;
        }

        drawText(dl, fontSmall, 13.0f, "Text when there is no lyric", status.inner.x,
                 status.inner.y + 366.0f, kTextMuted);
        if (textField("##lyric-fallback", "empty - the status is cleared", app.cfg.lyricFallback, false,
                      ImVec2(status.inner.x, status.inner.y + 384.0f), innerWidth, accent))
        {
            appSaveConfig(app);
        }
        endCard(status);

        Card lyrics = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Lyrics", lyrics.inner.x, lyrics.inner.y, kText);

        if (toggleRow("##lowercase", "Lowercase lines", app.cfg.lowercase,
                      ImVec2(lyrics.inner.x, lyrics.inner.y + 36.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (toggleRow("##strip", "Strip punctuation", app.cfg.stripPunctuation,
                      ImVec2(lyrics.inner.x, lyrics.inner.y + 70.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }

        if (toggleRow("##adjacent", "Show neighbouring lines", app.cfg.showAdjacentLines,
                      ImVec2(lyrics.inner.x, lyrics.inner.y + 106.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }

        drawText(dl, fontSmall, 13.0f, "Longest line", lyrics.inner.x, lyrics.inner.y + 148.0f, kTextMuted);
        const int maxLength = stepper("##max-length", app.cfg.maxLength, 8, 200, 8,
                                      ImVec2(lyrics.inner.x + innerWidth - 138.0f, lyrics.inner.y + 138.0f),
                                      "", false, accent);
        if (maxLength != app.cfg.maxLength)
        {
            app.cfg.maxLength = maxLength;
            cfgDirty = true;
        }

        const char* censorItems[4] = {"none", "swears", "slurs", "both"};
        std::string censorValue = app.cfg.censor;
        if (comboRow("##censor-mode", "Censor", censorValue, censorItems, 4,
                     ImVec2(lyrics.inner.x, lyrics.inner.y + 178.0f), innerWidth, accent))
        {
            app.cfg.censor = censorValue;
            appSaveConfig(app);
        }

                if (toggleRow("##prefer-plain", "Use plain lyrics when both exist", app.cfg.preferPlainLyrics,
                      ImVec2(lyrics.inner.x, lyrics.inner.y + 226.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        endCard(lyrics);

        Card appearance = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Appearance and theme", appearance.inner.x, appearance.inner.y, kText);

        drawText(dl, fontSmall, 13.0f, "Accent colour", appearance.inner.x, appearance.inner.y + 30.0f,
                 kTextMuted);

        std::string accentText = app.cfg.accent;
        if (textField("##accent", "#5b7cfa", accentText, false,
                      ImVec2(appearance.inner.x, appearance.inner.y + 48.0f), 120.0f, accent))
        {
            ImU32 parsed = 0;
            if (parseHexColor(accentText, parsed))
            {
                app.cfg.accent = normaliseHex(accentText);
                appSaveConfig(app);
            }
        }

        // a colour can be dialled in by eye instead of typed: the swatch opens
        // a picker and every change goes straight into the config
        const ImU32 liveAccent = configuredAccent(app);
        if (swatch("##accent-picker-open", liveAccent, false,
                   ImVec2(appearance.inner.x + 136.0f, appearance.inner.y + 52.0f)))
        {
            ImGui::OpenPopup("##accent-picker");
        }
        drawText(dl, fontSmall, 12.0f, "pick any colour", appearance.inner.x + 174.0f,
                 appearance.inner.y + 60.0f, kTextFaint, innerWidth - 174.0f);

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f));
        ImGui::PushStyleColor(ImGuiCol_PopupBg, kSurface);
        ImGui::PushStyleColor(ImGuiCol_Border, kSurfaceBorder);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, kSurfaceHover);
        if (ImGui::BeginPopup("##accent-picker"))
        {
            float colour[3] = {static_cast<float>(liveAccent & 0xFFu) / 255.0f,
                               static_cast<float>((liveAccent >> 8) & 0xFFu) / 255.0f,
                               static_cast<float>((liveAccent >> 16) & 0xFFu) / 255.0f};
            if (ImGui::ColorPicker3("##picker", colour,
                                    ImGuiColorEditFlags_NoSidePreview | ImGuiColorEditFlags_NoInputs |
                                        ImGuiColorEditFlags_NoAlpha))
            {
                char hex[16];
                std::snprintf(hex, sizeof(hex), "#%02x%02x%02x",
                              static_cast<unsigned int>(colour[0] * 255.0f + 0.5f),
                              static_cast<unsigned int>(colour[1] * 255.0f + 0.5f),
                              static_cast<unsigned int>(colour[2] * 255.0f + 0.5f));
                app.cfg.accent = hex;
                app.cfg.albumColorSync = false;
                appSaveConfig(app);
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();

        const char* swatchColors[6] = {"#5b7cfa", "#1db954", "#ff4655", "#f5c451", "#b789ff", "#2fd3c6"};
        const char* swatchIds[6] = {"##swatch-0", "##swatch-1", "##swatch-2", "##swatch-3", "##swatch-4", "##swatch-5"};
        for (int i = 0; i < 6; ++i)
        {
            ImU32 color = IM_COL32(255, 255, 255, 255);
            parseHexColor(swatchColors[i], color);
            const bool selected = app.cfg.accent == swatchColors[i];
            if (swatch(swatchIds[i], color, selected,
                       ImVec2(appearance.inner.x + static_cast<float>(i) * 38.0f, appearance.inner.y + 96.0f)))
            {
                app.cfg.accent = swatchColors[i];
                app.cfg.albumColorSync = false;
                appSaveConfig(app);
            }
        }

        if (dynamicSwatch("##swatch-dynamic", app.cfg.albumColorSync,
                          ImVec2(appearance.inner.x + 6.0f * 38.0f, appearance.inner.y + 96.0f)))
        {
            app.cfg.albumColorSync = !app.cfg.albumColorSync;
            appSaveConfig(app);
        }

        if (toggleRow("##album-sync", "Dynamic accent - follow the album art", app.cfg.albumColorSync,
                      ImVec2(appearance.inner.x, appearance.inner.y + 140.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (toggleRow("##show-progress", "Show the progress bar", app.cfg.showProgress,
                      ImVec2(appearance.inner.x, appearance.inner.y + 174.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (toggleRow("##show-panel", "Show the logged in account", app.cfg.showDiscordPanel,
                      ImVec2(appearance.inner.x, appearance.inner.y + 208.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (sliderRow("##anim-speed", "Animation speed", app.cfg.animSpeed, 25, 250,
                      ImVec2(appearance.inner.x, appearance.inner.y + 244.0f), innerWidth, accent, "%"))
        {
            cfgDirty = true;
        }
        if (sliderRow("##panel-opacity", "Panel opacity", app.cfg.panelOpacity, 40, 100,
                      ImVec2(appearance.inner.x, appearance.inner.y + 288.0f), innerWidth, accent, "%"))
        {
            cfgDirty = true;
        }
        endCard(appearance);

        Card effects = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Effects and sizing", effects.inner.x, effects.inner.y, kText);
        drawText(dl, fontSmall, 13.0f, "How loud the light is, and how big everything gets.",
                 effects.inner.x, effects.inner.y + 24.0f, kTextMuted);

        if (sliderRow("##ambient-glow", "Ambient glow", app.cfg.ambientGlow, 0, 100,
                      ImVec2(effects.inner.x, effects.inner.y + 56.0f), innerWidth, accent, "%"))
        {
            cfgDirty = true;
        }
        if (sliderRow("##title-size", "Song title size", app.cfg.titleSize, 16, 32,
                      ImVec2(effects.inner.x, effects.inner.y + 100.0f), innerWidth, accent, "px"))
        {
            cfgDirty = true;
        }
        if (sliderRow("##lyric-size", "Lyric size", app.cfg.lyricSize, 12, 30,
                      ImVec2(effects.inner.x, effects.inner.y + 144.0f), innerWidth, accent, "px"))
        {
            cfgDirty = true;
        }
        if (sliderRow("##card-radius", "Card corners", app.cfg.cardRadius, 0, 24,
                      ImVec2(effects.inner.x, effects.inner.y + 188.0f), innerWidth, accent, "px"))
        {
            cfgDirty = true;
        }
        if (toggleRow("##show-times", "Show timestamps", app.cfg.showTimes,
                      ImVec2(effects.inner.x, effects.inner.y + 240.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (toggleRow("##art-glow", "Glow behind the cover", app.cfg.showArtGlow,
                      ImVec2(effects.inner.x, effects.inner.y + 274.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (toggleRow("##artist-line", "Show the artist under the title", app.cfg.showArtistLine,
                      ImVec2(effects.inner.x, effects.inner.y + 308.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        endCard(effects);

        Card window = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Window", window.inner.x, window.inner.y, kText);
        if (toggleRow("##always-top", "Always on top", app.cfg.alwaysOnTop,
                      ImVec2(window.inner.x, window.inner.y + 36.0f), innerWidth, accent))
        {
            appSetAlwaysOnTop(app.cfg.alwaysOnTop);
            appSaveConfig(app);
        }
        if (toggleRow("##startup", "Launch on startup", app.cfg.startup,
                      ImVec2(window.inner.x, window.inner.y + 70.0f), innerWidth, accent))
        {
            // starting hidden only means anything when the app starts itself
            if (!app.cfg.startup) app.cfg.hideOnStartup = false;
            setStartup(app.cfg.startup);
            appSaveConfig(app);
        }
        if (toggleRow("##hide-startup", "Hide on startup", app.cfg.hideOnStartup,
                      ImVec2(window.inner.x, window.inner.y + 104.0f), innerWidth, accent, app.cfg.startup))
        {
            appSaveConfig(app);
        }
        if (toggleRow("##minimise-idle", "Minimise when nothing is playing", app.cfg.minimizeWhenIdle,
                      ImVec2(window.inner.x, window.inner.y + 152.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        if (toggleRow("##smooth-paging", "Smooth page snapping", app.cfg.smoothPaging,
                      ImVec2(window.inner.x, window.inner.y + 186.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }
        endCard(window);

        Card playback = beginCard(dl, pageHeight, accent);
        drawSectionTitle(dl, "Playback", playback.inner.x, playback.inner.y, kText);

        drawText(dl, fontSmall, 13.0f, "Poll every", playback.inner.x, playback.inner.y + 44.0f, kTextMuted);
        const int poll = stepper("##poll", app.cfg.pollInterval, 2, 60, 1,
                                 ImVec2(playback.inner.x + innerWidth - 138.0f, playback.inner.y + 34.0f),
                                 "s", false, accent);
        if (poll != app.cfg.pollInterval)
        {
            app.cfg.pollInterval = poll;
            cfgDirty = true;
        }

        drawText(dl, fontSmall, 13.0f, "Lyric offset", playback.inner.x, playback.inner.y + 84.0f, kTextMuted);
        const int offset = stepper("##offset", app.cfg.lyricOffsetMs, -5000, 5000, 25,
                                   ImVec2(playback.inner.x + innerWidth - 138.0f, playback.inner.y + 74.0f),
                                   "ms", true, accent);
        if (offset != app.cfg.lyricOffsetMs)
        {
            app.cfg.lyricOffsetMs = offset;
            cfgDirty = true;
        }
        if (toggleRow("##clear-failure", "Clear the status when Spotify drops", app.cfg.clearOnFailure,
                      ImVec2(playback.inner.x, playback.inner.y + 128.0f), innerWidth, accent))
        {
            cfgDirty = true;
        }

        // two clicks, because this throws every preference away
        static double resetArmedUntil = 0.0;
        const bool resetArmed = g_clock < resetArmedUntil;
        if (ghostButton("##reset-settings", resetArmed ? "Click again to reset" : "Reset settings",
                        ImVec2(playback.inner.x, playback.inner.y + 176.0f),
                        ImVec2(resetArmed ? 196.0f : 148.0f, 32.0f), accent))
        {
            if (resetArmed)
            {
                Config fresh;
                fresh.clientId = app.cfg.clientId;
                fresh.clientSecret = app.cfg.clientSecret;
                fresh.refreshToken = app.cfg.refreshToken;
                fresh.discordToken = app.cfg.discordToken;
                fresh.onboarded = app.cfg.onboarded;
                fresh.startup = app.cfg.startup;
                app.cfg = fresh;
                appSaveConfig(app);
                appSetAlwaysOnTop(app.cfg.alwaysOnTop);
                resetArmedUntil = 0.0;
            }
            else
            {
                resetArmedUntil = g_clock + 3.0;
            }
        }
        endCard(playback);

        ImGui::Dummy(ImVec2(1.0f, 24.0f));
        ImGui::EndChild();
        ImGui::PopStyleVar();
        dl = shellDl;

        if (cfgDirty && !ImGui::IsAnyItemActive())
        {
            appSaveConfig(app);
            cfgDirty = false;
        }
    }

    ImGui::EndDisabled();

    // chrome is drawn last so it stays on top of everything and never scrolls
    const float closeX = windowSize.x - 24.0f - 28.0f;
    const float minimiseX = closeX - 8.0f - 28.0f;
    const float controlY = (kTitleBarHeight - 28.0f) * 0.5f;

    if (gated) drawAuthGate(app, windowSize, accent, needSpotify, needDiscord);

    const char* tabLabels[2] = {"Player", "Settings"};
    float tabWidths[2];
    float tabPositions[2];
    const float tabY = 12.0f;
    const float tabHeight = 32.0f;
    const float pillLeft = kMargin - 4.0f;
    const float pillRounding = tabHeight * 0.5f;
    float tabCursor = pillLeft + 4.0f;
    for (int i = 0; i < 2; ++i)
    {
        tabWidths[i] = textWidth(fontLabel, 13.0f, tabLabels[i]) + 34.0f;
        tabPositions[i] = tabCursor;
        tabCursor += tabWidths[i] + 2.0f;
    }

    // a recessed track with one liquid chip riding inside it
    drawRecessedWell(dl, ImVec2(pillLeft, tabY), ImVec2(tabCursor - 2.0f + 4.0f, tabY + tabHeight),
                     pillRounding, rgba(20, 19, 24, 0.92f));

    static Spring tabSpringX;
    static Spring tabSpringWidth;
    const float indicatorX = springStep(tabSpringX, tabPositions[g_tab], dt);
    const float indicatorWidth = springStep(tabSpringWidth, tabWidths[g_tab], dt);

    drawLiquidPill(dl, ImVec2(indicatorX, tabY), ImVec2(indicatorX + indicatorWidth, tabY + tabHeight),
                   pillRounding, accent, 1.0f);

    for (int i = 0; i < 2; ++i)
    {
        char tabId[32];
        std::snprintf(tabId, sizeof(tabId), "##tab-%d", i);
        if (tabPill(tabId, tabLabels[i], ImVec2(tabPositions[i], tabY), g_tab == i))
        {
            g_tab = i;
        }
    }

    if (iconButton("##close", ImVec2(closeX, controlY), true, accent)) frame.close = true;
    if (iconButton("##minimise", ImVec2(minimiseX, controlY), false, accent)) frame.minimize = true;

    frame.modal = drawDiscordImport(app, windowSize, accent);

    if (g_lyricsEditorOpen)
    {
        dl->AddRectFilled(ImVec2(0.0f, 0.0f), windowSize, rgba(5, 5, 8, 0.62f));
    }
    drawLyricsEditor(app, windowSize, accent);

    static float loadingAlpha = 1.0f;
    static float loadingAge = 0.0f;
    loadingAge += dt;
    if (!onboarding)
    {
        loadingAlpha = lerpTo(loadingAlpha, (app.ready && loadingAge > 1.0f) ? 0.0f : 1.0f, dt, 5.0f);
        drawLoading(dl, windowSize, accent, loadingAlpha);
    }

    // nothing has played for a while, so step out of the way once and come
    // back into view when a track starts again
    static double idleSince = 0.0;
    static bool idleMinimised = false;
    if (!onboarding && !gated && update.title.empty())
    {
        if (idleSince == 0.0) idleSince = ImGui::GetTime();
        else if (!idleMinimised && app.cfg.minimizeWhenIdle && ImGui::GetTime() - idleSince >= 20.0)
        {
            frame.minimize = true;
            idleMinimised = true;
        }
    }
    else
    {
        idleSince = 0.0;
        idleMinimised = false;
    }

    ImGui::End();
    return frame;
}

} // namespace ui
} // namespace spotcord
