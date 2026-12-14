#include "app.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "browsertoken.h"
#include "discord.h"
#include "json.hpp"
#include "lyrics.h"
#include "net.h"
#include "spotify.h"
#include "workers.h"

namespace spotcord {

namespace {

constexpr double kLyricHoldSeconds = 3.0;
constexpr double kLyricMaxSeconds = 8.0;
constexpr size_t kStatusLimit = 128;

std::string cutUtf8(const std::string& text, size_t limit)
{
    if (text.size() <= limit) return text;

    size_t end = limit;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    return text.substr(0, end);
}

// Everything a template can read from one poll of the player.
struct TemplateVars {
    std::string lyric;
    std::string title;
    std::string artist;
    std::string album;
    std::string emoji;
    double progressMs = 0.0;
    double durationMs = 0.0;
};

std::string clockText(double milliseconds)
{
    const int totalSeconds = static_cast<int>(std::max(0.0, milliseconds) / 1000.0);
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%d:%02d", totalSeconds / 60, totalSeconds % 60);
    return std::string(buffer);
}

// A token carries a chain of these: {lyric.upper.strip}. Unknown names are left
// alone so a typo shows up instead of silently eating the text.
std::string filterText(std::string text, const std::string& name)
{
    if (name == "upper")
    {
        for (char& c : text)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x80) c = static_cast<char>(std::toupper(uc));
        }
    }
    else if (name == "lower")
    {
        for (char& c : text)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x80) c = static_cast<char>(std::tolower(uc));
        }
    }
    else if (name == "strip")
    {
        text = stripPunctuation(text);
    }
    else if (name == "trim")
    {
        text = trim(text);
    }
    else if (name == "capital")
    {
        for (char& c : text)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc >= 0x80 || !std::isalpha(uc)) continue;
            c = static_cast<char>(std::toupper(uc));
            break;
        }
    }
    else if (name == "title")
    {
        bool startOfWord = true;
        for (char& c : text)
        {
            const unsigned char uc = static_cast<unsigned char>(c);
            if (uc >= 0x80)
            {
                startOfWord = false;
                continue;
            }
            if (!std::isalnum(uc))
            {
                startOfWord = true;
                continue;
            }
            if (startOfWord) c = static_cast<char>(std::toupper(uc));
            startOfWord = false;
        }
    }
    return text;
}

std::string expandTemplate(const std::string& pattern, const TemplateVars& vars)
{
    std::string out;
    out.reserve(pattern.size());

    size_t at = 0;
    for (;;)
    {
        const size_t open = pattern.find('{', at);
        if (open == std::string::npos)
        {
            out.append(pattern, at, std::string::npos);
            break;
        }
        out.append(pattern, at, open - at);

        const size_t close = pattern.find('}', open + 1);
        if (close == std::string::npos)
        {
            out.append(pattern, open, std::string::npos);
            break;
        }

        const std::string token = pattern.substr(open + 1, close - open - 1);
        const size_t dot = token.find('.');
        const std::string name = dot == std::string::npos ? token : token.substr(0, dot);
        const std::string filters = dot == std::string::npos ? std::string() : token.substr(dot + 1);

        std::string value;
        bool known = true;
        if (name == "lyric") value = vars.lyric;
        else if (name == "title") value = vars.title;
        else if (name == "artist") value = vars.artist;
        else if (name == "album") value = vars.album;
        else if (name == "emoji") value = vars.emoji;
        else if (name == "progress") value = clockText(vars.progressMs);
        else if (name == "remaining")
            value = vars.durationMs > 0.0 ? clockText(vars.durationMs - vars.progressMs) : std::string();
        else if (name == "duration")
            value = vars.durationMs > 0.0 ? clockText(vars.durationMs) : std::string();
        else known = false;

        if (!known)
        {
            out.append(pattern, open, close - open + 1);
            at = close + 1;
            continue;
        }

        size_t start = 0;
        while (start < filters.size())
        {
            const size_t next = filters.find('.', start);
            value = filterText(value, filters.substr(start, next == std::string::npos ? std::string::npos
                                                                                    : next - start));
            if (next == std::string::npos) break;
            start = next + 1;
        }

        out += value;
        at = close + 1;
    }

    return trim(out);
}

// Several templates are written in one field, split by a bar: "{lyric} | {title}"
std::vector<std::string> splitTemplates(const std::string& text)
{
    std::vector<std::string> list;
    std::string current;
    for (const char c : text)
    {
        if (c == '|')
        {
            list.push_back(trim(current));
            current.clear();
            continue;
        }
        current.push_back(c);
    }
    list.push_back(trim(current));
    return list;
}

// The template field is split once and kept: the engine asks for a status ten
// times a second and splitting the same text every time only made garbage.
struct TemplateCache {
    std::string raw;
    std::vector<std::string> templates;
};

const std::vector<std::string>& templateList(const std::string& pattern, TemplateCache& cache)
{
    if (cache.raw != pattern)
    {
        cache.raw = pattern;
        cache.templates = splitTemplates(trim(pattern).empty() ? std::string("{lyric}") : pattern);
        cache.templates.erase(std::remove_if(cache.templates.begin(), cache.templates.end(),
                                             [](const std::string& item) { return item.empty(); }),
                              cache.templates.end());
        if (cache.templates.empty()) cache.templates.push_back("{lyric}");
    }
    return cache.templates;
}

// The settings processLyric reads, kept so a change mid-song clears the cached
// lines instead of leaving them processed under the old settings.
struct LyricPrefs {
    bool lowercase = false;
    bool stripPunctuation = false;
    int maxLength = 0;
    std::string censor;

    void take(const Config& cfg)
    {
        lowercase = cfg.lowercase;
        stripPunctuation = cfg.stripPunctuation;
        maxLength = cfg.maxLength;
        censor = cfg.censor;
    }

    bool matches(const Config& cfg) const
    {
        return lowercase == cfg.lowercase && stripPunctuation == cfg.stripPunctuation &&
               maxLength == cfg.maxLength && censor == cfg.censor;
    }
};

std::string composeStatus(const Config& cfg, const TemplateVars& vars, double now, TemplateCache& cache)
{
    TemplateVars local = vars;
    // a line to show when the song has none, so the status is never blank
    if (trim(local.lyric).empty()) local.lyric = trim(cfg.lyricFallback);

    const std::vector<std::string>& templates = templateList(cfg.statusTemplate, cache);

    size_t index = 0;
    const int rotate = std::clamp(cfg.statusRotateSeconds, 0, 600);
    if (rotate > 0 && templates.size() > 1)
    {
        const long long slot = static_cast<long long>(now / static_cast<double>(rotate));
        index = static_cast<size_t>(slot % static_cast<long long>(templates.size()));
    }

    std::string text = expandTemplate(templates[index], local);
    if (!trim(cfg.statusPrefix).empty()) text = cfg.statusPrefix + text;
    if (!trim(cfg.statusSuffix).empty()) text = text + cfg.statusSuffix;

    text = trim(text);
    const size_t limit =
        std::min(kStatusLimit, static_cast<size_t>(std::clamp(cfg.statusMaxLength, 20, 128)));
    return cutUtf8(text, limit);
}

} // namespace

struct TrackKey {
    std::string title;
    std::string artist;
    int duration = 0;

    bool operator==(const TrackKey& other) const
    {
        return duration == other.duration && title == other.title && artist == other.artist;
    }
};

class Engine {
public:
    explicit Engine(App& app);
    ~Engine();

    void start();
    void stop();
    void resetSpotify();
    void clearStatus();
    void refreshUser();

private:
    void run();
    void sleepFor(double seconds);
    void emit(const std::function<void(Update&)>& change);
    void loadUser();
    void reportSpotifyProblem(const std::string& message, bool needsLogin);
    void updateArtwork(const std::string& url);
    void updateAvatar(const std::string& url);

    App& app_;
    SpotifyClient spotify_;
    DiscordClient discord_;
    LyricsService lyrics_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
};

Engine::Engine(App& app)
    : app_(app),
      spotify_(&app.cfg),
      discord_([&app]() { return app.cfg.discordToken; }, [&app]() { return app.cfg.statusEmoji; },
               [&app]() { return app.cfg.emojiAfter; })
{
}

Engine::~Engine()
{
    stop();
}

void Engine::start()
{
    if (running_.load()) return;
    stop_ = false;
    running_ = true;
    thread_ = std::thread([this]() { run(); });
}

void Engine::stop()
{
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    running_ = false;
}

void Engine::resetSpotify()
{
    spotify_.reset();
}

void Engine::clearStatus()
{
    std::string ignored;
    discord_.setStatus("", true, ignored);
}

void Engine::refreshUser()
{
    loadUser();
}

void Engine::emit(const std::function<void(Update&)>& change)
{
    std::lock_guard<std::mutex> lock(app_.updateMutex);
    change(app_.update);
}

void Engine::sleepFor(double seconds)
{
    const double until = nowSeconds() + seconds;
    while (!stop_.load())
    {
        const double remaining = until - nowSeconds();
        if (remaining <= 0.0) break;
        sleepMs(static_cast<int>(std::min(remaining, 0.05) * 1000.0));
    }
}

void Engine::reportSpotifyProblem(const std::string& message, bool needsLogin)
{
    emit([&](Update& update) {
        update.spotifyProblem = message;
        update.needsSpotifyLogin = needsLogin;
        update.title = needsLogin ? "Spotify needs a sign-in" : "Spotify unavailable";
        update.artist.clear();
        update.lyric.clear();
        update.lyricPrev.clear();
        update.lyricNext.clear();
        update.lyricIndex = -1;
    });
}

void Engine::loadUser()
{
    if (trim(app_.cfg.discordToken).empty())
    {
        emit([](Update& update) {
            update.discordProblem = "paste your Discord token in Settings to start";
            update.needsDiscordToken = true;
            update.discordDisplay.clear();
            update.discordUsername.clear();
            update.discordAvatarUrl.clear();
        });
        updateAvatar(std::string());
        return;
    }

    DiscordProfile details;
    std::string problem;
    bool authProblem = false;

    if (discord_.profile(details, authProblem, problem))
    {
        const std::string avatarUrl = details.avatarHash.empty()
            ? std::string()
            : "https://cdn.discordapp.com/avatars/" + details.id + "/" + details.avatarHash + ".png?size=128";

        const std::string display = details.display;
        const std::string handle = details.username;
        emit([&](Update& update) {
            update.discordDisplay = display;
            update.discordUsername = handle;
            update.discordAvatarUrl = avatarUrl;
            update.discordProblem.clear();
            update.needsDiscordToken = false;
        });
        updateAvatar(avatarUrl);
    }
    else
    {
        emit([&](Update& update) {
            update.discordProblem = problem;
            update.needsDiscordToken = authProblem;
        });
        if (authProblem) updateAvatar(std::string());
    }
}

void Engine::updateArtwork(const std::string& url)
{
    {
        std::lock_guard<std::mutex> lock(app_.artwork.mutex);
        if (app_.artwork.url == url) return;
    }

    if (url.empty())
    {
        std::lock_guard<std::mutex> lock(app_.artwork.mutex);
        app_.artwork.url.clear();
        app_.artwork.bytes.clear();
        app_.artwork.version.fetch_add(1);
        return;
    }

    HttpRequest request;
    request.url = url;
    request.timeoutMs = 10000;

    const HttpResponse response = httpSend(request);
    if (!response.error.empty() || response.status != 200) return;

    std::lock_guard<std::mutex> lock(app_.artwork.mutex);
    app_.artwork.url = url;
    app_.artwork.bytes.assign(response.body.begin(), response.body.end());
    app_.artwork.version.fetch_add(1);
}

void Engine::updateAvatar(const std::string& url)
{
    {
        std::lock_guard<std::mutex> lock(app_.avatar.mutex);
        if (app_.avatar.url == url) return;
    }

    if (url.empty())
    {
        std::lock_guard<std::mutex> lock(app_.avatar.mutex);
        app_.avatar.url.clear();
        app_.avatar.bytes.clear();
        app_.avatar.version.fetch_add(1);
        return;
    }

    HttpRequest request;
    request.url = url;
    request.timeoutMs = 10000;

    const HttpResponse response = httpSend(request);
    if (!response.error.empty() || response.status != 200) return;

    std::lock_guard<std::mutex> lock(app_.avatar.mutex);
    app_.avatar.url = url;
    app_.avatar.bytes.assign(response.body.begin(), response.body.end());
    app_.avatar.version.fetch_add(1);
}

void Engine::run()
{
    bool pushed = false;
    std::string pushedLine;
    std::string shownLine;

    bool haveLineKey = false;
    int lineKeyMs = 0;
    std::string lineKeyText;

    bool haveLineSince = false;
    double lineSince = 0.0;

    bool haveLastTrack = false;
    TrackKey lastTrack;

    TemplateCache statusCache;

    double anchorMs = 0.0;
    double anchorTime = 0.0;
    double lastPush = 0.0;

    loadUser();

    while (!stop_.load())
    {
        const double fetchStart = nowSeconds();

        Track track;
        bool hasTrack = false;
        bool failed = false;
        std::string problem;
        SpotifyProblem kind = SpotifyProblem::none;
        bool nothingPlaying = false;

        if (!spotify_.currentTrack(track, nothingPlaying, problem, kind))
        {
            failed = true;

            if (kind == SpotifyProblem::auth || kind == SpotifyProblem::credentials)
            {
                reportSpotifyProblem(problem, true);
            }
            else if (!app_.cfg.spotifyComplete())
            {
                emit([](Update& update) {
                    update.spotifyProblem = "connect Spotify in Settings to start";
                    update.needsSpotifyLogin = true;
                    update.title = "spotify not connected";
                    update.artist.clear();
                    update.lyric.clear();
                    update.lyricPrev.clear();
                    update.lyricNext.clear();
                    update.lyricIndex = -1;
                });
            }
            else
            {
                reportSpotifyProblem(problem, false);
            }
        }
        else
        {
            hasTrack = !nothingPlaying;
            emit([](Update& update) {
                update.spotifyProblem.clear();
                update.needsSpotifyLogin = false;
            });
        }

        app_.ready = true;

        const int poll = std::max(2, app_.cfg.pollInterval);

        // held from the player: clear what is up and leave Discord alone, so the
        // next lyric change cannot re-push it
        const bool statusPaused = app_.statusPaused.load();
        if (statusPaused && pushed)
        {
            std::string ignored;
            if (discord_.setStatus("", false, ignored)) pushed = false;
        }
        if (statusPaused) app_.rpc.setActivity(false, std::string(), std::string(), 0);

        if (!hasTrack)
        {
            if (((!failed && app_.cfg.clearWhenPaused) || (failed && app_.cfg.clearOnFailure)) && pushed)
            {
                std::string ignored;
                if (discord_.setStatus("", false, ignored)) pushed = false;
            }

            shownLine.clear();
            const int idleRateLimit = discord_.rateLimitSeconds();
            emit([failed, idleRateLimit](Update& update) {
                update.title = failed ? "Spotify unavailable" : "nothing playing";
                update.discordRateLimitSeconds = idleRateLimit;
                update.artist.clear();
                update.lyric.clear();
                update.lyricPrev.clear();
                update.lyricNext.clear();
                update.lyricIndex = -1;
                update.progress = 0.0;
                update.duration = 0.0;
                update.artUrl.clear();
            });

            // the previous cover must not linger once nothing is playing
            updateArtwork("");
            app_.rpc.setActivity(false, std::string(), std::string(), 0);

            sleepFor(static_cast<double>(poll));
            continue;
        }

        const int duration = track.durationMs;
        const std::vector<LyricLine> timeline = lyrics_.lines(track, app_.cfg.preferPlainLyrics);
        const bool lyricsMissing = timeline.empty() && lyrics_.missing(track);
        const std::string statusTitle = track.title;
        const std::string statusArtist = track.artist;
        const std::string statusAlbum = track.album;
        const double debounceSeconds = std::max(0, app_.cfg.statusDebounceMs) / 1000.0;
        int reportedMs = track.progressMs;
        const TrackKey key{track.title, track.artist, duration};
        const bool sameTrack = haveLastTrack && key == lastTrack;

        if (sameTrack && anchorTime > 0.0)
        {
            const double expected = anchorMs + (fetchStart - anchorTime) * 1000.0;
            if (std::abs(static_cast<double>(reportedMs) - expected) <= 1500.0)
            {
                reportedMs = static_cast<int>(std::max(static_cast<double>(reportedMs), expected));
            }
        }

        if (!sameTrack)
        {
            shownLine.clear();
            haveLineKey = false;
            haveLineSince = false;

            pushed = false;
            std::string ignored;
            discord_.setStatus("", false, ignored);

            const std::string title = track.title;
            const std::string artist = track.artist;
            const std::string art = track.artUrl;

            emit([&](Update& update) {
                update.title = title;
                update.artist = artist;
                update.lyric.clear();
                update.lyricPrev.clear();
                update.lyricNext.clear();
                update.lyricIndex = -1;
                update.lyricsMissing = lyricsMissing;
                update.progress = 0.0;
                update.duration = duration;
                update.artUrl = art;
            });

            updateArtwork(art);
        }
        else if (!track.artUrl.empty())
        {
            const std::string art = track.artUrl;
            emit([&](Update& update) { update.artUrl = art; });
            updateArtwork(art);
        }

        lastTrack = key;
        haveLastTrack = true;
        anchorMs = reportedMs;
        anchorTime = nowSeconds();
        const double nextPoll = anchorTime + poll;

        emit([&](Update& update) {
            update.progress = anchorMs;
            update.duration = duration;
        });

        // One line is sampled many times before it changes, and the regexes
        // behind processLyric are slow: the results are kept for a whole poll.
        std::unordered_map<int, std::string> processedLines;
        LyricPrefs lyricPrefs;
        lyricPrefs.take(app_.cfg);
        auto processedAt = [&](int index) -> std::string {
            if (index < 0 || index >= static_cast<int>(timeline.size())) return std::string();
            const auto hit = processedLines.find(index);
            if (hit != processedLines.end()) return hit->second;
            const std::string text = processLyric(timeline[static_cast<size_t>(index)].text, app_.cfg);
            processedLines.emplace(index, text);
            return text;
        };

        while (!stop_.load())
        {
            const double now = nowSeconds();
            if (now >= nextPoll) break;

            if (!lyricPrefs.matches(app_.cfg))
            {
                lyricPrefs.take(app_.cfg);
                processedLines.clear();
            }

            const int offset = app_.cfg.lyricOffsetMs;
            const double progress = anchorMs + (now - anchorTime) * 1000.0 + offset;

            const int lineIndex = lrcIndexAfter(timeline, progress) - 1;
            const LyricLine line = lrcLineAt(timeline, static_cast<int>(progress));
            // hand-written lyrics go through the same preferences as fetched ones
            const std::string processed = processedAt(lineIndex);

            if (!processed.empty())
            {
                if (!haveLineKey || lineKeyMs != line.ms || lineKeyText != processed)
                {
                    haveLineKey = true;
                    lineKeyMs = line.ms;
                    lineKeyText = processed;
                    haveLineSince = true;
                    lineSince = now;
                }
            }
            else
            {
                haveLineKey = false;
                haveLineSince = false;
            }

            if (processed != shownLine)
            {
                shownLine = processed;

                const int index = lineIndex;
                std::string previous;
                std::string following;
                if (index > 0)
                {
                    previous = processedAt(index - 1);
                }
                if (index + 1 < static_cast<int>(timeline.size()))
                {
                    following = processedAt(index + 1);
                }

                const std::string current = processed;
                emit([&](Update& update) {
                    update.lyric = current;
                    update.lyricPrev = previous;
                    update.lyricNext = following;
                    update.lyricIndex = index;
                });
            }

            bool haveWindow = false;
            double window = 0.0;
            if (!timeline.empty())
            {
                const int following = lrcIndexAfter(timeline, progress);
                if (following < static_cast<int>(timeline.size()))
                {
                    window = std::min(kLyricMaxSeconds,
                                      static_cast<double>(timeline[static_cast<size_t>(following)].ms - line.ms) / 1000.0);
                }
                else
                {
                    window = kLyricMaxSeconds;
                }
                haveWindow = true;
            }

            bool haveStaleAt = false;
            double staleAt = 0.0;
            if (!timeline.empty() && !processed.empty() && haveLineSince && haveWindow)
            {
                staleAt = lineSince + window + kLyricHoldSeconds;
                haveStaleAt = true;
            }

            const bool stale = haveStaleAt && now >= staleAt;
            const std::string shown = stale ? std::string() : processed;

            TemplateVars vars;
            vars.lyric = shown;
            vars.title = statusTitle;
            vars.artist = statusArtist;
            vars.album = statusAlbum;
            vars.emoji = app_.cfg.statusEmoji;
            vars.progressMs = progress;
            vars.durationMs = duration;

            const std::string status =
                shown.empty() ? std::string() : composeStatus(app_.cfg, vars, now, statusCache);

            if (!statusPaused && status != (pushed ? pushedLine : std::string()) &&
                now - lastPush >= debounceSeconds)
            {
                std::string ignored;
                if (discord_.setStatus(status, false, ignored))
                {
                    pushedLine = status;
                    pushed = !status.empty();
                    lastPush = now;
                }
            }

            // the rich presence card carries the same line, with the track beside it
            if (app_.cfg.rpcEnabled)
            {
                const std::string detailsTpl =
                    trim(app_.cfg.rpcDetails).empty() ? std::string("{lyric}") : app_.cfg.rpcDetails;
                const std::string stateTpl = trim(app_.cfg.rpcState).empty()
                                                 ? std::string("{title} - {artist}")
                                                 : app_.cfg.rpcState;
                const std::string rpcDetails = expandTemplate(detailsTpl, vars);
                const std::string rpcState = expandTemplate(stateTpl, vars);
                const long long startMs =
                    anchorTime > 0.0 ? static_cast<long long>(anchorTime * 1000.0 - anchorMs) : 0;
                app_.rpc.setActivity(!statusPaused && !shown.empty(), rpcDetails, rpcState,
                                     startMs > 0 ? startMs : 0);
            }

            const double shownProgress = duration > 0 ? std::min(progress, static_cast<double>(duration)) : progress;
            const int rateLimit = discord_.rateLimitSeconds();
            emit([&](Update& update) {
                update.progress = shownProgress;
                update.lyricsMissing = lyricsMissing;
                update.discordRateLimitSeconds = rateLimit;
            });

            if (duration > 0 && progress >= duration) break;

            double wakeAt = nextPoll;
            if (duration > 0) wakeAt = std::min(wakeAt, anchorTime + (duration - anchorMs) / 1000.0);
            if (!timeline.empty())
            {
                const int index = lrcIndexAfter(timeline, progress);
                if (index < static_cast<int>(timeline.size()))
                {
                    wakeAt = std::min(wakeAt,
                                      anchorTime + (timeline[static_cast<size_t>(index)].ms - anchorMs - offset) / 1000.0);
                }
                if (haveStaleAt && now < staleAt) wakeAt = std::min(wakeAt, staleAt);
            }

            // the bar is redrawn from local time, so wake often enough for it to
            // glide every frame instead of stepping once per Spotify poll
            sleepFor(std::max(0.05, std::min(wakeAt - nowSeconds(), 0.1)));
        }
    }

    std::string ignored;
    discord_.setStatus("", true, ignored);
}

Update App::snapshot() const
{
    std::lock_guard<std::mutex> lock(updateMutex);
    return update;
}

void appStartEngine(App& app)
{
    app.rpc.configure(app.cfg.rpcEnabled, app.cfg.discordToken, app.cfg.rpcAppId,
                      app.cfg.rpcShowElapsed);
    app.rpc.start();

    if (app.engine != nullptr) return;
    app.engine = new Engine(app);
    app.engine->start();
}

void appStopEngine(App& app)
{
    app.rpc.stop();

    if (app.engine != nullptr)
    {
        app.engine->stop();

        // workers may still reach the engine (sign-in resets the token, the clear
        // button pushes an empty status), so they are joined before it is freed
        workers::joinAll();

        delete app.engine;
        app.engine = nullptr;
        return;
    }

    workers::joinAll();
}

void appResetSpotify(App& app)
{
    if (app.engine != nullptr) app.engine->resetSpotify();
}

void appClearStatus(App& app)
{
    app.rpc.setActivity(false, std::string(), std::string(), 0);

    // a worker keeps the window responsive while Discord answers
    workers::spawn(std::thread([&app]() {
        if (app.engine != nullptr)
        {
            app.engine->clearStatus();
            return;
        }

        DiscordClient client([&app]() { return app.cfg.discordToken; });
        std::string ignored;
        client.setStatus("", true, ignored);
    }));
}

void appSaveConfig(App& app)
{
    saveConfig(app.cfg);
    app.rpc.configure(app.cfg.rpcEnabled, app.cfg.discordToken, app.cfg.rpcAppId,
                      app.cfg.rpcShowElapsed);
}

namespace {

void applyImportedToken(App& app, const std::string& token)
{
    app.cfg.discordToken = token;
    saveConfig(app.cfg);
    appVerifyAccounts(app);
    if (app.engine != nullptr) app.engine->refreshUser();
}

struct ScanOutcome {
    int stage = 3;
    std::string status;
    std::string detail;
    std::vector<ImportAccount> accounts;
    std::string autoToken;
};

ScanOutcome scanSourceForAccounts(const std::string& id, const std::string& label)
{
    ScanOutcome outcome;

    const TokenScan scan = scanTokenSource(id);
    if (scan.tokens.empty())
    {
        if (scan.encrypted)
        {
            // saying so beats offering a token that was never there: the client
            // wrote an encrypted value and no amount of rescanning will open it
            outcome.status = label + " keeps its token encrypted";
            outcome.detail = "newer discord builds seal the saved token with a key only windows can unlock, "
                             "so spotcord cannot read it from disk";
        }
        else
        {
            outcome.status = "no discord token found inside " + label;
            outcome.detail = "the storage was readable, it just holds no token - open the client and "
                             "sign in once, then look again";
        }
        return outcome;
    }

    for (const std::string& token : scan.tokens)
    {
        HttpRequest request;
        request.url = "https://discord.com/api/v10/users/@me";
        request.timeoutMs = 8000;
        request.headers.push_back({"Authorization", token});
        request.headers.push_back({"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                                   "AppleWebKit/537.36 (KHTML, like Gecko) "
                                                   "Chrome/124.0 Safari/537.36"});

        HttpResponse response = httpSend(request);
        if (response.status == 429)
        {
            // a throttle answers the lookup, not the token: wait it out once
            std::this_thread::sleep_for(std::chrono::milliseconds(1200));
            response = httpSend(request);
        }
        if (response.status != 200) continue;

        ImportAccount account;
        account.token = token;
        account.display = "discord account";

        const nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
        if (!doc.is_discarded() && doc.is_object())
        {
            auto pick = [&doc](const char* key) -> std::string {
                auto value = doc.find(key);
                if (value == doc.end() || !value->is_string()) return std::string();
                return value->get<std::string>();
            };

            account.handle = pick("username");
            account.display = pick("global_name");
            if (account.display.empty()) account.display = account.handle;
            if (account.display.empty()) account.display = "discord account";
        }

        outcome.accounts.push_back(account);
        if (outcome.accounts.size() >= 6) break;
    }

    if (outcome.accounts.empty())
    {
        outcome.status = "discord rejected every token inside " + label + " - try another source";
        return outcome;
    }

    if (outcome.accounts.size() == 1)
    {
        outcome.stage = 4;
        outcome.autoToken = outcome.accounts.front().token;
        outcome.status = "connected as " + outcome.accounts.front().display;
        return outcome;
    }

    outcome.stage = 2;
    outcome.status = std::to_string(outcome.accounts.size()) + " accounts work in " + label + " - pick one";
    return outcome;
}

void publishOutcome(App& app, const ScanOutcome& outcome, const std::string& label)
{
    (void)label;
    {
        std::lock_guard<std::mutex> lock(app.statusMutex);
        app.discordImport.busy = false;
        app.discordImport.stage = outcome.stage;
        app.discordImport.status = outcome.status;
        app.discordImport.detail = outcome.detail;
        app.discordImport.accounts = outcome.accounts;
        // the browsers stay in `fallback` so the panel can offer them as a
        // button: falling back on its own hid the reason the client failed
    }

    if (outcome.autoToken.empty()) return;

    applyImportedToken(app, outcome.autoToken);

    std::lock_guard<std::mutex> lock(app.statusMutex);
    app.discordImport.active = false;
}

} // namespace

void appOpenDiscordImport(App& app)
{
    {
        std::lock_guard<std::mutex> lock(app.statusMutex);
        if (app.discordImport.busy) return;
        app.discordImport = DiscordImport{};
        app.discordImport.active = true;
        app.discordImport.busy = true;
        app.discordImport.stage = 1;
        app.discordImport.status = "looking for discord on this pc";
    }

    workers::spawn(std::thread([&app]() {
        const std::vector<TokenSourceInfo> found = listTokenSources();

        bool clientInstalled = false;
        for (const TokenSourceInfo& source : found)
        {
            if (source.desktopClient) clientInstalled = true;
        }

        // a desktop client always wins: its token is the one already signed in,
        // and the browsers are only looked at when no client exists
        std::vector<ImportChoice> clients;
        std::vector<ImportChoice> browsers;
        for (const TokenSourceInfo& source : found)
        {
            if (source.desktopClient)
            {
                clients.push_back({source.id, source.label});
            }
            else
            {
                browsers.push_back({source.id, source.label});
            }
        }

        const std::vector<ImportChoice> choices = clientInstalled ? clients : browsers;

        if (choices.empty())
        {
            std::lock_guard<std::mutex> lock(app.statusMutex);
            app.discordImport.busy = false;
            app.discordImport.stage = 3;
            app.discordImport.status = "no discord client or browser found - paste the token instead";
            return;
        }

        if (choices.size() > 1)
        {
            std::lock_guard<std::mutex> lock(app.statusMutex);
            app.discordImport.busy = false;
            app.discordImport.stage = 0;
            app.discordImport.sources = choices;
            app.discordImport.fallback = clientInstalled ? browsers : std::vector<ImportChoice>();
            app.discordImport.status = clientInstalled
                ? "more than one discord client is installed - pick the one you use"
                : "more than one browser is available - pick the one you signed in with";
            return;
        }

        const ImportChoice only = choices.front();
        {
            std::lock_guard<std::mutex> lock(app.statusMutex);
            app.discordImport.sourceLabel = only.label;
            app.discordImport.status = "reading " + only.label;
        }

        const ScanOutcome outcome = scanSourceForAccounts(only.id, only.label);

        {
            std::lock_guard<std::mutex> lock(app.statusMutex);
            if (clientInstalled) app.discordImport.fallback = browsers;
        }

        publishOutcome(app, outcome, only.label);
    }));
}

void appImportUseSource(App& app, const std::string& id)
{
    std::string label;
    {
        std::lock_guard<std::mutex> lock(app.statusMutex);
        if (app.discordImport.busy) return;
        for (const ImportChoice& choice : app.discordImport.sources)
        {
            if (choice.id == id) label = choice.label;
        }
        if (label.empty()) return;

        app.discordImport.busy = true;
        app.discordImport.stage = 1;
        app.discordImport.sourceLabel = label;
        app.discordImport.status = "reading " + label;
        app.discordImport.detail.clear();
        app.discordImport.accounts.clear();
        app.discordImport.sources.clear();
    }

    workers::spawn(std::thread([&app, id, label]() {
        publishOutcome(app, scanSourceForAccounts(id, label), label);
    }));
}

void appImportApplyAccount(App& app, size_t index)
{
    std::string token;
    {
        std::lock_guard<std::mutex> lock(app.statusMutex);
        if (index >= app.discordImport.accounts.size()) return;
        token = app.discordImport.accounts[index].token;
        app.discordImport.active = false;
        app.discordImport.busy = false;
        app.discordImport.status.clear();
        app.discordImport.accounts.clear();
        app.discordImport.sources.clear();
    }

    if (!token.empty()) applyImportedToken(app, token);
}

void appImportUseFallback(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    if (app.discordImport.fallback.empty()) return;

    app.discordImport.sources = app.discordImport.fallback;
    app.discordImport.fallback.clear();
    app.discordImport.accounts.clear();
    app.discordImport.detail.clear();
    app.discordImport.stage = 0;
    app.discordImport.status = app.discordImport.sources.size() > 1
        ? "more than one browser is available - pick the one you signed in with"
        : "pick the browser you signed in to discord with";
}

void appImportClose(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    app.discordImport.active = false;
    app.discordImport.busy = false;
}

DiscordImport appImportState(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    return app.discordImport;
}

std::string appSignInStatus(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    return app.signInStatus;
}

std::string appSignInUrl(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    return app.signInUrl;
}

bool appSignInBusy(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    return app.signInBusy;
}



std::string appDiscordAccount(App& app)
{
    std::lock_guard<std::mutex> lock(app.statusMutex);
    return app.discordAccount;
}

} // namespace spotcord
