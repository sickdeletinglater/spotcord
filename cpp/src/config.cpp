#include "app.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>

#include "json.hpp"
#include "net.h"

namespace spotcord {

namespace {

constexpr size_t kMaxLogBytes = 512 * 1024;

#if defined(_WIN32)
constexpr const char* kRunKey = "Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const char* kRunValue = "spotcord";
#endif

#if defined(_WIN32)
std::wstring wideEnv(const wchar_t* name)
{
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return std::wstring();
    std::wstring value(size, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), size);
    if (written == 0) return std::wstring();
    value.resize(written);
    return value;
}
#else
std::string envFolder(const char* name)
{
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

std::string homeFolder()
{
    const std::string home = envFolder("HOME");
    return home.empty() ? std::string("/tmp") : home;
}

std::string executablePath()
{
#if defined(__APPLE__)
    char buffer[4096] = {};
    uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) != 0) return std::string();
    char resolved[4096] = {};
    return realpath(buffer, resolved) != nullptr ? std::string(resolved) : std::string(buffer);
#else
    char buffer[4096] = {};
    const ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    return length > 0 ? std::string(buffer, static_cast<size_t>(length)) : std::string();
#endif
}

// The desktop entry / launch agent that makes the app start with the session
std::string autostartFile()
{
#if defined(__APPLE__)
    return homeFolder() + "/Library/LaunchAgents/com.spotcord.app.plist";
#else
    const std::string base = envFolder("XDG_CONFIG_HOME");
    const std::string root = base.empty() ? homeFolder() + "/.config" : base;
    return root + "/autostart/spotcord.desktop";
#endif
}

bool ensureParentFolder(const std::string& file)
{
    const size_t slash = file.find_last_of('/');
    if (slash == std::string::npos) return true;

    const std::string folder = file.substr(0, slash);
    std::string path;
    for (const char character : folder)
    {
        if (character == '/' && !path.empty()) mkdir(path.c_str(), 0700);
        path.push_back(character);
    }
    if (path.empty()) return true;
    return mkdir(path.c_str(), 0700) == 0 || errno == EEXIST;
}
#endif

std::wstring dataFolder()
{
#if defined(_WIN32)
    std::wstring base = wideEnv(L"APPDATA");
    if (base.empty()) base = wideEnv(L"USERPROFILE") + L"/AppData/Roaming";
    return base + L"/spotcord";
#elif defined(__APPLE__)
    return widen(homeFolder() + "/Library/Application Support/spotcord");
#else
    const std::string base = envFolder("XDG_CONFIG_HOME");
    return widen((base.empty() ? homeFolder() + "/.config" : base) + "/spotcord");
#endif
}

void ensureFolder()
{
#if defined(_WIN32)
    const std::wstring folder = dataFolder();
    if (GetFileAttributesW(folder.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    CreateDirectoryW(folder.c_str(), nullptr);
#else
    const std::string folder = narrow(dataFolder());
    std::string path;
    for (const char character : folder)
    {
        if (character == '/' && !path.empty()) mkdir(path.c_str(), 0700);
        path.push_back(character);
    }
    if (!path.empty()) mkdir(path.c_str(), 0700);
#endif
}

std::string readFile(const std::wstring& path)
{
#if defined(_WIN32)
    std::ifstream stream(path, std::ios::binary);
#else
    std::ifstream stream(narrow(path), std::ios::binary);
#endif
    if (!stream) return std::string();
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

bool writeFileAtomic(const std::wstring& path, const std::string& contents)
{
#if defined(_WIN32)
    const std::wstring temporary = path + L".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!stream) return false;
    }
    return MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    const std::string target = narrow(path);
    const std::string temporary = target + ".tmp";
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!stream) return false;
    }
    // rename within one folder is atomic, so a crash never leaves half a config
    return std::rename(temporary.c_str(), target.c_str()) == 0;
#endif
}

std::string stringOr(const nlohmann::json& object, const char* key, const std::string& fallback)
{
    if (!object.is_object()) return fallback;
    auto value = object.find(key);
    if (value == object.end() || !value->is_string()) return fallback;
    return value->get<std::string>();
}

bool boolOr(const nlohmann::json& object, const char* key, bool fallback)
{
    if (!object.is_object()) return fallback;
    auto value = object.find(key);
    if (value == object.end()) return fallback;
    if (value->is_boolean()) return value->get<bool>();
    if (value->is_number()) return value->get<double>() != 0.0;
    return fallback;
}

int intOr(const nlohmann::json& object, const char* key, int fallback)
{
    if (!object.is_object()) return fallback;
    auto value = object.find(key);
    if (value == object.end()) return fallback;
    if (value->is_number_integer()) return value->get<int>();
    if (value->is_number()) return static_cast<int>(value->get<double>());
    return fallback;
}

std::string timestamp()
{
    std::time_t now = std::time(nullptr);
    std::tm local = {};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buffer[32] = {};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &local);
    return buffer;
}

} // namespace

namespace {

std::mutex g_lyricMutex;
std::map<std::string, std::string> g_lyrics;
bool g_lyricsLoaded = false;

std::string lyricKey(const std::string& title, const std::string& artist)
{
    return toLower(trim(title)) + "\n" + toLower(trim(artist));
}

void ensureLyricsLoaded()
{
    if (g_lyricsLoaded) return;
    g_lyricsLoaded = true;

    ensureFolder();
    const std::string text = readFile(dataFolder() + L"/custom_lyrics.json");
    if (text.empty()) return;

    nlohmann::json doc = nlohmann::json::parse(text, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) return;
    for (auto it = doc.begin(); it != doc.end(); ++it)
    {
        if (it.value().is_string()) g_lyrics[it.key()] = it.value().get<std::string>();
    }
}

} // namespace

bool Config::spotifyComplete() const
{
    return !trim(clientId).empty() && !trim(clientSecret).empty() && !trim(refreshToken).empty();
}

std::string configFilePath()
{
    return narrow(dataFolder() + L"/config.json");
}

bool configFileExists()
{
    const std::wstring path = dataFolder() + L"/config.json";
#if defined(_WIN32)
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    return access(narrow(path).c_str(), F_OK) == 0;
#endif
}

void logLine(const std::string& text)
{
    ensureFolder();
    const std::wstring path = dataFolder() + L"/spotcord.log";

#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA attributes = {};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes))
    {
        const ULARGE_INTEGER size = {attributes.nFileSizeLow, attributes.nFileSizeHigh};
        if (size.QuadPart > kMaxLogBytes) DeleteFileW(path.c_str());
    }
    std::ofstream stream(path, std::ios::binary | std::ios::app);
#else
    const std::string logPath = narrow(path);
    struct stat info = {};
    if (stat(logPath.c_str(), &info) == 0 && info.st_size > static_cast<off_t>(kMaxLogBytes))
        std::remove(logPath.c_str());
    std::ofstream stream(logPath, std::ios::binary | std::ios::app);
#endif
    if (!stream) return;
    stream << timestamp() << " " << text << "\n";
}

bool loadConfig(Config& out)
{
    ensureFolder();
    const std::wstring path = dataFolder() + L"/config.json";
    const std::string text = readFile(path);

    Config config;
    if (text.empty())
    {
        out = config;
        saveConfig(out);
        return true;
    }

    nlohmann::json doc = nlohmann::json::parse(text, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
    {
        logLine("could not read the config - starting from defaults");
        const std::wstring broken = dataFolder() + L"/config.broken.json";
#if defined(_WIN32)
        MoveFileExW(path.c_str(), broken.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
        std::rename(narrow(path).c_str(), narrow(broken).c_str());
#endif
        out = config;
        saveConfig(out);
        return false;
    }

    const nlohmann::json spotify = doc.value("spotify", nlohmann::json::object());
    const nlohmann::json discord = doc.value("discord", nlohmann::json::object());
    const nlohmann::json lyrics = doc.value("lyrics", nlohmann::json::object());
    const nlohmann::json behavior = doc.value("behavior", nlohmann::json::object());
    const nlohmann::json ui = doc.value("ui", nlohmann::json::object());
    const nlohmann::json startup = doc.value("startup", nlohmann::json::object());

    config.clientId = stringOr(spotify, "client_id", "");
    config.clientSecret = stringOr(spotify, "client_secret", "");
    config.refreshToken = stringOr(spotify, "refresh_token", "");

    const std::string redirect = stringOr(spotify, "redirect_uri", "");
    config.redirectUri = trim(redirect).empty() ? "http://127.0.0.1:8888/callback" : trim(redirect);

    config.discordToken = stringOr(discord, "user_token", "");

    config.lowercase = boolOr(lyrics, "lowercase", true);
    config.stripPunctuation = boolOr(lyrics, "strip_punctuation", true);
    config.maxLength = intOr(lyrics, "max_length", 128);
    config.censor = toLower(trim(stringOr(lyrics, "censor", "none")));

    config.pollInterval = intOr(behavior, "poll_interval", 5);
    config.lyricOffsetMs = intOr(behavior, "lyric_offset_ms", 0);
    config.clearWhenPaused = boolOr(behavior, "clear_when_paused", true);

    config.accent = stringOr(ui, "accent_color", "#5b7cfa");
    config.albumColorSync = boolOr(ui, "album_color_sync", false);
    config.animSpeed = intOr(ui, "anim_speed", 100);
    config.lyricSize = intOr(ui, "lyric_size", 20);
    config.cardRadius = intOr(ui, "card_radius", 12);
    config.alwaysOnTop = boolOr(ui, "always_on_top", false);
    config.showAdjacentLines = boolOr(ui, "show_adjacent_lines", true);
    config.showProgress = boolOr(ui, "show_progress", true);
    config.showDiscordPanel = boolOr(ui, "show_discord_panel", true);
    config.hideOnStartup = boolOr(ui, "hide_on_startup", false);
    config.onboarded = boolOr(ui, "onboarded", true);

    config.statusTemplate = stringOr(discord, "status_template", "{lyric}");
    config.statusDebounceMs = intOr(discord, "status_debounce_ms", 1500);
    config.statusRotateSeconds = intOr(discord, "status_rotate_seconds", 0);
    config.statusPrefix = stringOr(discord, "status_prefix", "");
    config.statusSuffix = stringOr(discord, "status_suffix", "");
    config.statusEmoji = stringOr(discord, "status_emoji", "");
    config.statusMaxLength = intOr(discord, "status_max_length", 128);
    config.lyricFallback = stringOr(discord, "lyric_fallback", "");

    config.preferPlainLyrics = boolOr(lyrics, "prefer_plain", false);
    config.clearOnFailure = boolOr(behavior, "clear_on_failure", false);

    config.rpcEnabled = boolOr(discord, "rpc_enabled", false);
    config.rpcAppId = stringOr(discord, "rpc_app_id", "");
    config.rpcDetails = stringOr(discord, "rpc_details", "{lyric}");
    config.rpcState = stringOr(discord, "rpc_state", "{title} · {artist}");
    config.rpcShowElapsed = boolOr(discord, "rpc_elapsed", true);

    config.panelOpacity = intOr(ui, "panel_opacity", 100);
    config.smoothPaging = boolOr(ui, "smooth_paging", true);
    config.ambientGlow = intOr(ui, "ambient_glow", 100);
    config.titleSize = intOr(ui, "title_size", 23);
    config.showTimes = boolOr(ui, "show_times", true);
    config.showArtGlow = boolOr(ui, "show_art_glow", true);
    config.showArtistLine = boolOr(ui, "show_artist_line", true);
    config.minimizeWhenIdle = boolOr(ui, "minimise_when_idle", false);
    config.emojiAfter = boolOr(discord, "emoji_after", false);

    config.startup = boolOr(startup, "enabled", false);

    if (config.maxLength <= 0) config.maxLength = 128;
    config.statusRotateSeconds = std::clamp(config.statusRotateSeconds, 0, 600);
    if (config.pollInterval < 2) config.pollInterval = 5;
    if (config.censor.empty()) config.censor = "none";
    if (trim(config.accent).empty()) config.accent = "#5b7cfa";
    if (trim(config.statusTemplate).empty()) config.statusTemplate = "{lyric}";
    config.animSpeed = std::clamp(config.animSpeed, 25, 250);
    config.lyricSize = std::clamp(config.lyricSize, 12, 30);
    config.cardRadius = std::clamp(config.cardRadius, 0, 24);
    config.statusDebounceMs = std::clamp(config.statusDebounceMs, 0, 10000);
    config.statusMaxLength = std::clamp(config.statusMaxLength, 20, 128);
    config.panelOpacity = std::clamp(config.panelOpacity, 40, 100);
    config.ambientGlow = std::clamp(config.ambientGlow, 0, 100);
    config.titleSize = std::clamp(config.titleSize, 16, 32);

    out = config;
    return true;
}

bool saveConfig(const Config& cfg)
{
    ensureFolder();
    const std::wstring path = dataFolder() + L"/config.json";

    nlohmann::json doc = nlohmann::json::object();
    const std::string existing = readFile(path);
    if (!existing.empty())
    {
        nlohmann::json parsed = nlohmann::json::parse(existing, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) doc = parsed;
    }

    if (!doc.contains("spotify") || !doc["spotify"].is_object()) doc["spotify"] = nlohmann::json::object();
    if (!doc.contains("discord") || !doc["discord"].is_object()) doc["discord"] = nlohmann::json::object();
    if (!doc.contains("lyrics") || !doc["lyrics"].is_object()) doc["lyrics"] = nlohmann::json::object();
    if (!doc.contains("behavior") || !doc["behavior"].is_object()) doc["behavior"] = nlohmann::json::object();
    if (!doc.contains("ui") || !doc["ui"].is_object()) doc["ui"] = nlohmann::json::object();
    if (!doc.contains("startup") || !doc["startup"].is_object()) doc["startup"] = nlohmann::json::object();

    // retired settings are scrubbed so an old config cannot keep offering them
    doc["discord"].erase("status_show_title");
    doc["discord"].erase("status_uppercase");
    doc["lyrics"].erase("hide_instrumental");
    doc["lyrics"].erase("capitalise");
    doc["behavior"].erase("tidy_titles");

    doc["spotify"]["client_id"] = cfg.clientId;
    doc["spotify"]["client_secret"] = cfg.clientSecret;
    doc["spotify"]["refresh_token"] = cfg.refreshToken;
    doc["spotify"]["redirect_uri"] = cfg.redirectUri;

    doc["discord"]["user_token"] = cfg.discordToken;
    doc["discord"]["status_template"] = cfg.statusTemplate;
    doc["discord"]["status_debounce_ms"] = cfg.statusDebounceMs;
    doc["discord"]["status_rotate_seconds"] = cfg.statusRotateSeconds;
    doc["discord"]["status_prefix"] = cfg.statusPrefix;
    doc["discord"]["status_suffix"] = cfg.statusSuffix;
    doc["discord"]["status_emoji"] = cfg.statusEmoji;
    doc["discord"]["status_max_length"] = cfg.statusMaxLength;
    doc["discord"]["lyric_fallback"] = cfg.lyricFallback;
    doc["discord"]["emoji_after"] = cfg.emojiAfter;
    doc["discord"]["rpc_enabled"] = cfg.rpcEnabled;
    doc["discord"]["rpc_app_id"] = cfg.rpcAppId;
    doc["discord"]["rpc_details"] = cfg.rpcDetails;
    doc["discord"]["rpc_state"] = cfg.rpcState;
    doc["discord"]["rpc_elapsed"] = cfg.rpcShowElapsed;

    doc["lyrics"]["lowercase"] = cfg.lowercase;
    doc["lyrics"]["strip_punctuation"] = cfg.stripPunctuation;
    doc["lyrics"]["max_length"] = cfg.maxLength;
    doc["lyrics"]["censor"] = cfg.censor;
    doc["lyrics"]["prefer_plain"] = cfg.preferPlainLyrics;

    doc["behavior"]["poll_interval"] = cfg.pollInterval;
    doc["behavior"]["clear_when_paused"] = cfg.clearWhenPaused;
    doc["behavior"]["clear_on_failure"] = cfg.clearOnFailure;
    doc["behavior"]["lyric_offset_ms"] = cfg.lyricOffsetMs;

    doc["ui"]["accent_color"] = cfg.accent;
    doc["ui"]["album_color_sync"] = cfg.albumColorSync;
    doc["ui"]["anim_speed"] = cfg.animSpeed;
    doc["ui"]["lyric_size"] = cfg.lyricSize;
    doc["ui"]["card_radius"] = cfg.cardRadius;
    doc["ui"]["onboarded"] = cfg.onboarded;
    doc["ui"]["always_on_top"] = cfg.alwaysOnTop;
    doc["ui"]["show_adjacent_lines"] = cfg.showAdjacentLines;
    doc["ui"]["show_progress"] = cfg.showProgress;
    doc["ui"]["show_discord_panel"] = cfg.showDiscordPanel;
    doc["ui"]["hide_on_startup"] = cfg.hideOnStartup;
    doc["ui"]["panel_opacity"] = cfg.panelOpacity;
    doc["ui"]["smooth_paging"] = cfg.smoothPaging;
    doc["ui"]["ambient_glow"] = cfg.ambientGlow;
    doc["ui"]["title_size"] = cfg.titleSize;
    doc["ui"]["show_times"] = cfg.showTimes;
    doc["ui"]["show_art_glow"] = cfg.showArtGlow;
    doc["ui"]["show_artist_line"] = cfg.showArtistLine;
    doc["ui"]["minimise_when_idle"] = cfg.minimizeWhenIdle;

    doc["startup"]["enabled"] = cfg.startup;

    return writeFileAtomic(path, doc.dump(2) + "\n");
}

bool startupEnabled()
{
#if defined(_WIN32)
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, widen(kRunKey).c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) return false;

    wchar_t buffer[MAX_PATH * 2] = {};
    DWORD size = sizeof(buffer);
    DWORD type = 0;
    const LSTATUS status = RegQueryValueExW(key, widen(kRunValue).c_str(), nullptr, &type,
                                            reinterpret_cast<LPBYTE>(buffer), &size);
    RegCloseKey(key);
    return status == ERROR_SUCCESS && type == REG_SZ;
#else
    return access(autostartFile().c_str(), F_OK) == 0;
#endif
}

bool setStartup(bool enabled)
{
#if defined(_WIN32)
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, widen(kRunKey).c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS)
        return false;

    bool ok = true;
    if (enabled)
    {
        wchar_t exePath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        const std::wstring command = std::wstring(L"\"") + exePath + L"\"";
        ok = RegSetValueExW(key, widen(kRunValue).c_str(), 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(command.c_str()),
                            static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    }
    else
    {
        const LSTATUS status = RegDeleteValueW(key, widen(kRunValue).c_str());
        ok = status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
    }

    RegCloseKey(key);
    return ok;
#else
    const std::string file = autostartFile();
    if (!enabled) return std::remove(file.c_str()) == 0 || errno == ENOENT;

    if (!ensureParentFolder(file)) return false;

    const std::string exe = executablePath();
    if (exe.empty()) return false;

    std::ofstream stream(file, std::ios::binary | std::ios::trunc);
    if (!stream) return false;

#if defined(__APPLE__)
    stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
              "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
              "<plist version=\"1.0\">\n<dict>\n"
              "  <key>Label</key><string>com.spotcord.app</string>\n"
              "  <key>ProgramArguments</key><array><string>"
           << exe
           << "</string></array>\n"
              "  <key>RunAtLoad</key><true/>\n"
              "</dict>\n</plist>\n";
#else
    stream << "[Desktop Entry]\nType=Application\nName=spotcord\nExec=" << exe
           << "\nX-GNOME-Autostart-enabled=true\n";
#endif
    return static_cast<bool>(stream);
#endif
}

void openInBrowser(const std::string& url)
{
#if defined(_WIN32)
    ShellExecuteW(nullptr, L"open", widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    // the url is built by the sign-in code, never by the user, and the browser
    // is opened detached so the caller is not blocked by it
    const std::string command =
#if defined(__APPLE__)
        "open \"" + url + "\" >/dev/null 2>&1 &";
#else
        "xdg-open \"" + url + "\" >/dev/null 2>&1 &";
#endif
    const int ignored = std::system(command.c_str());
    (void)ignored;
#endif
}

bool hasCustomLyrics(const std::string& title, const std::string& artist)
{
    std::lock_guard<std::mutex> lock(g_lyricMutex);
    ensureLyricsLoaded();
    return g_lyrics.find(lyricKey(title, artist)) != g_lyrics.end();
}

std::string customLyricsFor(const std::string& title, const std::string& artist)
{
    std::lock_guard<std::mutex> lock(g_lyricMutex);
    ensureLyricsLoaded();
    const auto found = g_lyrics.find(lyricKey(title, artist));
    return found == g_lyrics.end() ? std::string() : found->second;
}

void setCustomLyrics(const std::string& title, const std::string& artist, const std::string& text)
{
    std::lock_guard<std::mutex> lock(g_lyricMutex);
    ensureLyricsLoaded();

    const std::string key = lyricKey(title, artist);
    if (trim(text).empty())
    {
        g_lyrics.erase(key);
    }
    else
    {
        g_lyrics[key] = text;
    }

    nlohmann::json doc = nlohmann::json::object();
    for (const auto& entry : g_lyrics) doc[entry.first] = entry.second;

    ensureFolder();
    writeFileAtomic(dataFolder() + L"/custom_lyrics.json", doc.dump(2) + "\n");
}

} // namespace spotcord
