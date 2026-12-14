#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"
#include "presence.h"

namespace spotcord {

struct Config {
    std::string clientId;
    std::string clientSecret;
    std::string refreshToken;
    std::string redirectUri = "http://127.0.0.1:8888/callback";

    std::string discordToken;

    bool lowercase = true;
    bool stripPunctuation = true;
    int maxLength = 128;
    std::string censor = "none";

    int pollInterval = 5;
    int lyricOffsetMs = 0;
    bool clearWhenPaused = true;

    std::string accent = "#5b7cfa";
    bool albumColorSync = false;
    int animSpeed = 100;
    int lyricSize = 20;
    int cardRadius = 12;
    bool alwaysOnTop = false;
    bool showAdjacentLines = true;
    bool showProgress = true;
    bool showDiscordPanel = true;
    bool hideOnStartup = false;
    bool onboarded = false;

    // templates separated by | rotate on a timer; each token takes .filters
    std::string statusTemplate = "{lyric}";
    int statusDebounceMs = 1500;
    int statusRotateSeconds = 0;
    std::string statusPrefix;
    std::string statusSuffix;
    std::string statusEmoji;
    int statusMaxLength = 128;
    std::string lyricFallback;

    bool preferPlainLyrics = false;
    bool clearOnFailure = false;

    bool rpcEnabled = false;
    // what was pasted into the app field: a developer link or a bare id. Only
    // the id is used, and with no image assets the card shows the app's icon.
    std::string rpcAppId;
    std::string rpcDetails = "{lyric}";
    std::string rpcState = "{title} · {artist}";
    bool rpcShowElapsed = true;

    int panelOpacity = 100;
    bool smoothPaging = true;
    int ambientGlow = 100;
    int titleSize = 23;
    bool showTimes = true;
    bool showArtGlow = true;
    bool showArtistLine = true;
    bool minimizeWhenIdle = false;
    bool emojiAfter = false;

    bool startup = false;

    bool spotifyComplete() const;
};

struct Track {
    std::string title;
    std::string artist;
    std::string album;
    std::string artUrl;
    int durationMs = 0;
    int progressMs = 0;
};

struct Update {
    std::string title = "nothing playing";
    std::string artist;
    std::string lyric;
    std::string lyricPrev;
    std::string lyricNext;
    int lyricIndex = -1;
    bool lyricsMissing = false;
    std::string discordUsername;
    std::string discordDisplay;
    std::string discordAvatarUrl;
    int discordRateLimitSeconds = 0;
    double progress = 0.0;
    double duration = 0.0;
    std::string artUrl;
    std::string spotifyProblem;
    std::string discordProblem;
    bool needsSpotifyLogin = false;
    bool needsDiscordToken = false;
};

struct Artwork {
    std::atomic<uint64_t> version{0};
    std::mutex mutex;
    std::string url;
    std::vector<unsigned char> bytes;
};

struct Avatar {
    std::atomic<uint64_t> version{0};
    std::mutex mutex;
    std::string url;
    std::vector<unsigned char> bytes;
};

struct ImportChoice {
    std::string id;
    std::string label;
};

struct ImportAccount {
    std::string token;
    std::string display;
    std::string handle;
};

struct DiscordImport {
    bool active = false;
    bool busy = false;
    int stage = 0; // 0 pick a source, 1 working, 2 pick an account, 3 message
    std::string status;
    std::string detail;
    std::string sourceLabel;
    std::vector<ImportChoice> sources;
    std::vector<ImportChoice> fallback;
    std::vector<ImportAccount> accounts;
};

class Engine;

struct App {
    Config cfg;
    Update update;
    mutable std::mutex updateMutex;

    Artwork artwork;
    uint64_t artVersion = 0;
    ImTextureID artTexture = 0;
    int artWidth = 0;
    int artHeight = 0;
    ImU32 artAccent = 0;
    ImU32 artAccentAlt = 0;
    ImU32 artAccentWarm = 0;

    Avatar avatar;
    uint64_t avatarVersion = 0;
    ImTextureID avatarTexture = 0;

    bool ready = false;
    bool freshInstall = false;

    // held by the player's pause button: the engine clears the status once and
    // then stops touching Discord until it is released
    std::atomic<bool> statusPaused{false};
    int wizardStep = 0;
    bool wizardImportTried = false;
    DiscordImport discordImport;

    Engine* engine = nullptr;
    DiscordRpc rpc;

    mutable std::mutex statusMutex;
    std::string signInStatus;
    std::string signInUrl;
    bool signInBusy = false;
    std::string discordAccount = "no token yet";

    bool darkTitleBar = false;

    Update snapshot() const;
};

std::string configFilePath();
bool configFileExists();
bool loadConfig(Config& out);
bool saveConfig(const Config& cfg);
void logLine(const std::string& text);
bool startupEnabled();
bool setStartup(bool enabled);
void appSetAlwaysOnTop(bool enabled);
void openInBrowser(const std::string& url);


void appStartEngine(App& app);
void appStopEngine(App& app);
void appResetSpotify(App& app);
void appClearStatus(App& app);
void appSignInSpotify(App& app);
void appVerifyAccounts(App& app);
void appSaveConfig(App& app);

void appOpenDiscordImport(App& app);
void appImportUseSource(App& app, const std::string& id);
void appImportApplyAccount(App& app, size_t index);
void appImportUseFallback(App& app);
void appImportClose(App& app);
DiscordImport appImportState(App& app);
std::string appSignInStatus(App& app);
std::string appSignInUrl(App& app);
bool appSignInBusy(App& app);
std::string appDiscordAccount(App& app);

// Per-track lyrics written by hand, kept in custom_lyrics.json next to the config.
std::string customLyricsFor(const std::string& title, const std::string& artist);
bool hasCustomLyrics(const std::string& title, const std::string& artist);
void setCustomLyrics(const std::string& title, const std::string& artist, const std::string& text);

} // namespace spotcord
