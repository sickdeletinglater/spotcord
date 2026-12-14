#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "imgui.h"

namespace spotcord {

// Three tints pulled out of a cover: the parts every backend needs after the
// pixels are decoded, whether that decode went through WIC or stb_image.
struct CoverPalette
{
    ImU32 primary = 0;
    ImU32 secondary = 0;
    ImU32 tertiary = 0;
};

inline ImU32 liftColour(double r, double g, double b)
{
    // lift muddy sleeves so the tint still reads on the obsidian base
    const double peak = std::max(std::max(r, g), b);
    if (peak > 0.0 && peak < 132.0)
    {
        const double lift = 132.0 / peak;
        r *= lift;
        g *= lift;
        b *= lift;
    }
    return IM_COL32(static_cast<int>(std::min(255.0, r)), static_cast<int>(std::min(255.0, g)),
                    static_cast<int>(std::min(255.0, b)), 255);
}

inline int colourGap(ImU32 a, ImU32 b)
{
    const int dr = static_cast<int>(a & 0xFFu) - static_cast<int>(b & 0xFFu);
    const int dg = static_cast<int>((a >> 8) & 0xFFu) - static_cast<int>((b >> 8) & 0xFFu);
    const int db = static_cast<int>((a >> 16) & 0xFFu) - static_cast<int>((b >> 16) & 0xFFu);
    return dr * dr + dg * dg + db * db;
}

inline ImU32 companionTint(ImU32 base, ImU32 other)
{
    const int r = (static_cast<int>(base & 0xFFu) * 2 + static_cast<int>(other & 0xFFu)) / 3;
    const int g = (static_cast<int>((base >> 8) & 0xFFu) * 2 + static_cast<int>((other >> 8) & 0xFFu)) / 3;
    const int b = (static_cast<int>((base >> 16) & 0xFFu) * 2 + static_cast<int>((other >> 16) & 0xFFu)) / 3;
    return IM_COL32(r, g, b, 255);
}

// Three dominant tints of a cover: a coarse colour histogram over the saturated
// pixels, so a large flat area of colour beats a handful of bright specks.
// Pixels arrive as BGRA, four bytes per pixel, the layout both decoders emit.
inline CoverPalette coverPalette(const std::vector<unsigned char>& pixels, unsigned int width,
                                unsigned int height)
{
    CoverPalette palette;
    if (pixels.empty() || width == 0 || height == 0) return palette;

    struct Bin
    {
        double r = 0.0;
        double g = 0.0;
        double b = 0.0;
        double weight = 0.0;
    };

    Bin bins[64];
    double plainR = 0.0, plainG = 0.0, plainB = 0.0, samples = 0.0;

    const size_t count = static_cast<size_t>(width) * height;
    const size_t stride = std::max<size_t>(1, count / 16384);

    for (size_t index = 0; index < count; index += stride)
    {
        const unsigned char b = pixels[index * 4 + 0];
        const unsigned char g = pixels[index * 4 + 1];
        const unsigned char r = pixels[index * 4 + 2];
        const unsigned char a = pixels[index * 4 + 3];
        if (a < 128) continue;

        plainR += r;
        plainG += g;
        plainB += b;
        samples += 1.0;

        const double rf = static_cast<double>(r) / 255.0;
        const double gf = static_cast<double>(g) / 255.0;
        const double bf = static_cast<double>(b) / 255.0;
        const double high = std::max(std::max(rf, gf), bf);
        const double low = std::min(std::min(rf, gf), bf);
        const double saturation = high <= 0.0 ? 0.0 : (high - low) / high;
        const double luminance = 0.2126 * rf + 0.7152 * gf + 0.0722 * bf;
        if (saturation < 0.18 || luminance < 0.10 || luminance > 0.96) continue;

        const int key = (r >> 6) * 16 + (g >> 6) * 4 + (b >> 6);
        const double sample = 0.35 + saturation * (0.4 + luminance);
        bins[key].r += r * sample;
        bins[key].g += g * sample;
        bins[key].b += b * sample;
        bins[key].weight += sample;
    }

    ImU32 colours[64] = {};
    for (int i = 0; i < 64; ++i)
    {
        if (bins[i].weight > 0.0)
        {
            colours[i] = liftColour(bins[i].r / bins[i].weight, bins[i].g / bins[i].weight,
                                    bins[i].b / bins[i].weight);
        }
    }

    ImU32 picked[3] = {0, 0, 0};
    for (int slot = 0; slot < 3; ++slot)
    {
        int best = -1;
        for (int i = 0; i < 64; ++i)
        {
            if (colours[i] == 0) continue;

            bool tooClose = false;
            for (int j = 0; j < slot; ++j)
            {
                if (colourGap(colours[i], picked[j]) < 2400)
                {
                    tooClose = true;
                    break;
                }
            }
            if (tooClose) continue;
            if (best < 0 || bins[i].weight > bins[best].weight) best = i;
        }
        if (best >= 0) picked[slot] = colours[best];
    }

    if (picked[0] == 0 && samples > 0.0)
    {
        picked[0] = liftColour(plainR / samples, plainG / samples, plainB / samples);
    }
    if (picked[0] == 0) return palette;

    // a cover can be nearly monochrome: derive companions instead of fading out
    if (picked[1] == 0) picked[1] = companionTint(picked[0], IM_COL32(0x8B, 0x6C, 0xEF, 255));
    if (picked[2] == 0) picked[2] = companionTint(picked[0], IM_COL32(0x2F, 0xD3, 0xC6, 255));

    palette.primary = picked[0];
    palette.secondary = picked[1];
    palette.tertiary = picked[2];
    return palette;
}

} // namespace spotcord
