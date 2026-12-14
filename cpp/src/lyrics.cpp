#include "lyrics.h"

#include <algorithm>
#include <cctype>
#include <regex>

#include "json.hpp"
#include "net.h"

namespace spotcord {

namespace {

constexpr const char* kGetUrl = "https://lrclib.net/api/get";
constexpr const char* kSearchUrl = "https://lrclib.net/api/search";
constexpr size_t kMaxTracks = 32;

const std::regex& stampPattern()
{
    static const std::regex pattern(R"(\[(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?\])");
    return pattern;
}

const std::regex& inlinePattern()
{
    static const std::regex pattern(R"(<\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?>)");
    return pattern;
}

const std::regex& whitespacePattern()
{
    static const std::regex pattern(R"(\s+)");
    return pattern;
}

const std::regex& swearPattern()
{
    static const std::regex pattern(
        R"(\b(?:fuck(?:s|ed|er|ers|ing|in)?|motherfuck\w*|clusterfuck\w*|shit(?:s|ty|ted|ting|head|heads|show|shows)?|(?:bull|horse|dip|dog|ape)shit|bitch(?:es|y|ing|ass)?|cunt(?:s)?|dick(?:s|head|heads|ish|hole|holes)?|cock(?:s|sucker|suckers|head|heads)?|puss(?:y|ies)|ass(?:hole|holes|hat|hats|wipe|wipes|clown|clowns)?|bastard(?:s)?|damn(?:ed|s|ing)?|crap(?:s|py|piest|ping|ped)?|piss(?:ed|es|ing)?|wank(?:er|ers|ing)?|twat(?:s)?|whore(?:s|ing)?|slut(?:s|ty)?|bollocks|bugger(?:s|ing|ed)?|arse(?:hole|holes|s)?|douche(?:bag|bags|s)?|prick(?:s)?|rape(?:s|d|ing)?|rapist(?:s)?)\b)",
        std::regex::ECMAScript | std::regex::icase);
    return pattern;
}

const std::regex& slurPattern()
{
    static const std::regex pattern(
        R"(\b(?:fag\w*|nigg\w*|retard(?:ed|s|ation|ing)?|trann(?:y|ies)|dyke(?:s)?|kike(?:s)?|spic(?:s)?|chink(?:s)?|wetback(?:s)?|gook(?:s)?|paki(?:s)?|coon(?:s)?|beaner(?:s)?|raghead(?:s)?|towelhead(?:s)?|homo(?:s)?|cripple(?:d|s)?|midget(?:s)?|spaz(?:z|zes|zed|zing)?)\b)",
        std::regex::ECMAScript | std::regex::icase);
    return pattern;
}

const std::vector<std::string>& widePunctuation()
{
    static const std::vector<std::string> sequences = {
        "\xE2\x80\x9E", // double low quote
        "\xE2\x80\x9C", // left double quote
        "\xE2\x80\x9D", // right double quote
        "\xE2\x80\x98", // left single quote
        "\xE2\x80\x99", // right single quote
        "\xE2\x80\xA6", // ellipsis
        "\xE2\x80\x93", // en dash
        "\xE2\x80\x94", // em dash
        "\xC2\xAB",     // left guillemet
        "\xC2\xBB",     // right guillemet
    };
    return sequences;
}

bool isAsciiPunctuation(unsigned char value)
{
    static const std::string ascii = "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~";
    return ascii.find(static_cast<char>(value)) != std::string::npos;
}

size_t codepointLength(const std::string& text, size_t offset)
{
    const unsigned char lead = static_cast<unsigned char>(text[offset]);
    if ((lead & 0x80) == 0) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

std::string truncateCodepoints(const std::string& text, size_t limit)
{
    if (limit == 0) return std::string();
    size_t index = 0;
    size_t count = 0;
    while (index < text.size() && count < limit)
    {
        index += std::min(codepointLength(text, index), text.size() - index);
        ++count;
    }
    return text.substr(0, index);
}

std::string maskWord(const std::string& word)
{
    if (word.size() <= 1) return word;
    return word.substr(0, 1) + std::string(word.size() - 1, '*');
}

std::string replaceAll(const std::string& text, const std::regex& pattern)
{
    std::string out;
    auto begin = std::sregex_iterator(text.begin(), text.end(), pattern);
    const auto end = std::sregex_iterator();
    size_t cursor = 0;

    for (auto it = begin; it != end; ++it)
    {
        const std::smatch& match = *it;
        out.append(text, cursor, static_cast<size_t>(match.position()) - cursor);
        out += maskWord(match.str());
        cursor = static_cast<size_t>(match.position() + match.length());
    }
    out.append(text, cursor, std::string::npos);
    return out;
}

// A run of spaces becomes one space, the same as the old \s+ replace did, but
// without the std::regex cost on every line of every lyric.
std::string squashSpaces(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    bool pendingSpace = false;

    for (const char character : text)
    {
        const unsigned char value = static_cast<unsigned char>(character);
        if (value == ' ' || value == '\t' || value == '\n' || value == '\r' || value == '\f' || value == '\v')
        {
            pendingSpace = !out.empty();
            continue;
        }

        if (pendingSpace)
        {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(character);
    }

    return out;
}

std::vector<std::string> splitLines(const std::string& text)
{
    std::vector<std::string> lines;
    std::string current;
    for (char character : text)
    {
        if (character == '\r') continue;
        if (character == '\n')
        {
            lines.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(character);
    }
    lines.push_back(current);
    return lines;
}

} // namespace

// Shared with the status template filters, so .strip and the lyrics setting
// take out exactly the same characters.
std::string stripPunctuation(const std::string& text)
{
    const std::vector<std::string>& wide = widePunctuation();
    std::string out;
    out.reserve(text.size());

    size_t index = 0;
    while (index < text.size())
    {
        bool removed = false;
        for (const std::string& sequence : wide)
        {
            if (text.compare(index, sequence.size(), sequence) == 0)
            {
                index += sequence.size();
                removed = true;
                break;
            }
        }
        if (removed) continue;

        const unsigned char character = static_cast<unsigned char>(text[index]);
        if (character < 0x80 && isAsciiPunctuation(character))
        {
            ++index;
            continue;
        }

        out.push_back(text[index]);
        ++index;
    }

    return out;
}

std::vector<LyricLine> lrcParse(const std::string& text)
{
    std::vector<LyricLine> lines;
    if (text.empty()) return lines;

    for (const std::string& raw : splitLines(text))
    {
        std::vector<std::pair<size_t, size_t>> stamps;
        std::vector<int> values;

        for (auto it = std::sregex_iterator(raw.begin(), raw.end(), stampPattern()); it != std::sregex_iterator(); ++it)
        {
            const std::smatch& match = *it;
            const int minutes = std::stoi(match[1].str());
            const int seconds = std::stoi(match[2].str());
            std::string fraction = match[3].matched ? match[3].str() : "0";
            if (fraction.size() >= 3) fraction = fraction.substr(0, 3);
            while (fraction.size() < 3) fraction.push_back('0');

            stamps.emplace_back(static_cast<size_t>(match.position()), static_cast<size_t>(match.length()));
            values.push_back(minutes * 60000 + seconds * 1000 + std::stoi(fraction));
        }

        if (stamps.empty()) continue;

        const size_t contentStart = stamps.back().first + stamps.back().second;
        if (contentStart > raw.size()) continue;

        std::string content = std::regex_replace(raw.substr(contentStart), inlinePattern(), "");
        content = trim(content);
        if (content.empty()) continue;

        for (int value : values) lines.push_back({value, content});
    }

    std::stable_sort(lines.begin(), lines.end(),
                     [](const LyricLine& left, const LyricLine& right) { return left.ms < right.ms; });
    return lines;
}

int lrcIndexAfter(const std::vector<LyricLine>& lines, double value)
{
    int low = 0;
    int high = static_cast<int>(lines.size());
    while (low < high)
    {
        const int mid = (low + high) / 2;
        if (static_cast<double>(lines[static_cast<size_t>(mid)].ms) <= value) low = mid + 1;
        else high = mid;
    }
    return low;
}

LyricLine lrcLineAt(const std::vector<LyricLine>& lines, int progressMs)
{
    if (lines.empty()) return LyricLine{};
    const int index = lrcIndexAfter(lines, static_cast<double>(progressMs)) - 1;
    if (index < 0) return LyricLine{};
    return lines[static_cast<size_t>(index)];
}

std::vector<LyricLine> pacePlain(const std::string& plain, int durationMs)
{
    std::vector<std::string> raw;
    for (const std::string& line : splitLines(plain))
    {
        const std::string text = trim(line);
        if (!text.empty()) raw.push_back(text);
    }

    std::vector<LyricLine> lines;
    if (raw.empty()) return lines;

    const int total = durationMs > 0 ? durationMs : static_cast<int>(raw.size()) * 5000;
    const double span = static_cast<double>(total) / static_cast<double>(raw.size());

    for (size_t index = 0; index < raw.size(); ++index)
    {
        lines.push_back({static_cast<int>(static_cast<double>(index) * span), raw[index]});
    }
    return lines;
}

std::string censorLyric(const std::string& text, const std::string& mode)
{
    const std::string current = toLower(trim(mode));
    std::string out = text;
    if (current == "swears" || current == "both") out = replaceAll(out, swearPattern());
    if (current == "slurs" || current == "both") out = replaceAll(out, slurPattern());
    return out;
}

std::string processLyric(const std::string& text, const Config& cfg)
{
    if (text.empty()) return std::string();

    std::string value = text;
    if (cfg.stripPunctuation) value = stripPunctuation(value);

    value = squashSpaces(value);

    if (cfg.lowercase) value = toLower(value);

    value = censorLyric(value, cfg.censor);

    const int maxLength = cfg.maxLength > 0 ? cfg.maxLength : 128;
    return truncateCodepoints(value, static_cast<size_t>(std::max(1, maxLength)));
}

const std::vector<std::string>& censorModes()
{
    static const std::vector<std::string> modes = {"none", "swears", "slurs", "both"};
    return modes;
}

bool LyricsService::fetch(const Track& track, LyricsDoc& doc)
{
    HttpRequest request;
    request.url = std::string(kGetUrl) + "?artist_name=" + urlEncode(track.artist) + "&track_name=" +
                  urlEncode(track.title) + "&duration=" + std::to_string(track.durationMs / 1000);

    const HttpResponse response = httpSendWithRetry(request);
    if (!response.error.empty()) return false;

    if (response.status == 404)
    {
        LyricsDoc found;
        if (search(track, found)) doc = found;
        return true;
    }

    if (response.status != 200) return false;

    nlohmann::json root = nlohmann::json::parse(response.body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) return false;

    auto synced = root.find("syncedLyrics");
    auto plain = root.find("plainLyrics");

    doc.synced = lrcParse(synced != root.end() && synced->is_string() ? synced->get<std::string>() : std::string());
    doc.plain = plain != root.end() && plain->is_string() ? plain->get<std::string>() : std::string();
    return true;
}

bool LyricsService::search(const Track& track, LyricsDoc& doc)
{
    HttpRequest request;
    request.url = std::string(kSearchUrl) + "?artist_name=" + urlEncode(track.artist) +
                  "&track_name=" + urlEncode(track.title);

    const HttpResponse response = httpSendWithRetry(request);
    if (!response.error.empty()) return false;
    if (response.status != 200) return false;

    nlohmann::json root = nlohmann::json::parse(response.body, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return false;

    const double target = static_cast<double>(track.durationMs) / 1000.0;
    bool found = false;
    double bestGap = 1.0e9;
    LyricsDoc best;

    for (const nlohmann::json& item : root)
    {
        if (!item.is_object()) continue;

        auto synced = item.find("syncedLyrics");
        if (synced == item.end() || !synced->is_string() || synced->get<std::string>().empty()) continue;

        double gap = 999.0;
        auto duration = item.find("duration");
        if (duration != item.end() && duration->is_number())
        {
            gap = std::abs(duration->get<double>() - target);
        }

        if (gap >= bestGap) continue;
        bestGap = gap;

        auto plain = item.find("plainLyrics");
        best.synced = lrcParse(synced->get<std::string>());
        best.plain = plain != item.end() && plain->is_string() ? plain->get<std::string>() : std::string();
        found = true;
    }

    if (!found || bestGap > 8.0) return false;

    doc = best;
    return true;
}

bool LyricsService::lookup(const Track& track, LyricsDoc& doc)
{
    const std::string key =
        toLower(track.title) + "|" + toLower(track.artist) + "|" + std::to_string(track.durationMs / 2000);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto hit = cache_.find(key);
        if (hit != cache_.end())
        {
            doc = hit->second;
            return true;
        }
    }

    LyricsDoc fetched;
    if (!fetch(track, fetched)) return false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cache_.find(key) == cache_.end())
        {
            cache_[key] = fetched;
            order_.push_back(key);
            while (order_.size() > kMaxTracks)
            {
                cache_.erase(order_.front());
                order_.pop_front();
            }
        }
    }

    doc = fetched;
    return true;
}

namespace {

bool isDroppedG(const std::string& lower)
{
    static const char* words[] = {
        "bangin", "goin", "comin", "lovin", "nothin", "somethin", "feelin", "waitin", "talkin",
        "makin", "takin", "gettin", "givin", "livin", "runnin", "movin", "dancin", "thinkin",
        "tryin", "cryin", "dyin", "rollin", "shakin", "breakin", "fallin", "callin", "holdin",
        "lookin", "playin", "singin", "bein", "doin", "sayin", "wantin", "needin", "knowin",
        "chillin", "bumpin", "rockin", "jammin", "poppin", "droppin", "stoppin", "kickin",
    };
    for (const char* word : words)
    {
        if (lower == word) return true;
    }
    return false;
}

} // namespace

// Takes a hand-written block of [mm:ss] lines and tidies it the way the user
// asked: first letter capitalised, dropped g's restored as an apostrophe
// (bangin'), and "cause" written as "'cause".
std::string normaliseCustomLyrics(const std::string& text)
{
    std::string out;
    for (const std::string& raw : splitLines(text))
    {
        std::string line = raw;
        std::string stamp;
        if (!line.empty() && line[0] == '[')
        {
            const size_t close = line.find(']');
            if (close != std::string::npos && close < 16)
            {
                stamp = line.substr(0, close + 1);
                line = line.substr(close + 1);
            }
        }

        line = trim(line);
        if (line.empty()) continue;

        std::string fixed;
        size_t index = 0;
        while (index < line.size())
        {
            if (std::isalpha(static_cast<unsigned char>(line[index])))
            {
                size_t end = index;
                while (end < line.size() &&
                       (std::isalpha(static_cast<unsigned char>(line[end])) || line[end] == '\''))
                {
                    ++end;
                }

                std::string word = line.substr(index, end - index);
                const std::string lower = toLower(word);
                if (lower == "cause" || lower == "cuz" || lower == "coz")
                {
                    word = "'" + word;
                }
                else if (isDroppedG(lower))
                {
                    word += "'";
                }
                fixed += word;
                index = end;
            }
            else
            {
                fixed.push_back(line[index]);
                ++index;
            }
        }

        bool capitalised = false;
        for (char& character : fixed)
        {
            if (!capitalised && std::isalpha(static_cast<unsigned char>(character)))
            {
                character = static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
                capitalised = true;
            }
        }

        if (!stamp.empty()) out += stamp + " ";
        out += fixed;
        out += "\n";
    }

    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

std::vector<LyricLine> LyricsService::lines(const Track& track, bool preferPlain)
{
    // hand-written lyrics win over anything fetched
    const std::string custom = customLyricsFor(track.title, track.artist);
    if (!trim(custom).empty()) return lrcParse(custom);

    LyricsDoc doc;
    if (!lookup(track, doc)) return std::vector<LyricLine>();

    // plain words are paced evenly when the synced timing is not wanted
    if (preferPlain && !trim(doc.plain).empty()) return pacePlain(doc.plain, track.durationMs);
    if (!doc.synced.empty()) return doc.synced;
    return pacePlain(doc.plain, track.durationMs);
}

bool LyricsService::missing(const Track& track)
{
    if (hasCustomLyrics(track.title, track.artist)) return false;

    // no entry at all counts as missing too, so the player can offer the editor
    LyricsDoc doc;
    if (!lookup(track, doc)) return true;
    return doc.synced.empty() && trim(doc.plain).empty();
}

} // namespace spotcord
