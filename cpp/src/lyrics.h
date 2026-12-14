#pragma once

#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "app.h"

namespace spotcord {

struct LyricLine {
    int ms = 0;
    std::string text;
};

struct LyricsDoc {
    std::vector<LyricLine> synced;
    std::string plain;
};

std::vector<LyricLine> lrcParse(const std::string& text);
LyricLine lrcLineAt(const std::vector<LyricLine>& lines, int progressMs);
int lrcIndexAfter(const std::vector<LyricLine>& lines, double value);
std::vector<LyricLine> pacePlain(const std::string& plain, int durationMs);

std::string processLyric(const std::string& text, const Config& cfg);
std::string normaliseCustomLyrics(const std::string& text);
std::string censorLyric(const std::string& text, const std::string& mode);
std::string stripPunctuation(const std::string& text);
const std::vector<std::string>& censorModes();

class LyricsService {
public:
    std::vector<LyricLine> lines(const Track& track, bool preferPlain = false);
    bool missing(const Track& track);

private:
    bool lookup(const Track& track, LyricsDoc& doc);
    static bool fetch(const Track& track, LyricsDoc& doc);
    static bool search(const Track& track, LyricsDoc& doc);

    std::map<std::string, LyricsDoc> cache_;
    std::deque<std::string> order_;
    std::mutex mutex_;
};

} // namespace spotcord
