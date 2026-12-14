#pragma once

#include <mutex>
#include <string>
#include <thread>

namespace spotcord {

// Discord Rich Presence over the gateway socket: a listening activity card with
// the lyric as its details and the track as its state. Runs on its own thread so
// a stalled socket can never hold up the player.
class DiscordRpc {
public:
    // appLink takes whatever was pasted: a developer link or a bare id
    void configure(bool enabled, const std::string& token, const std::string& appLink, bool elapsed);
    void start();
    void stop();

    // publishes what the profile should show; the socket thread sends it when
    // the gateway is ready, and only when the values actually changed
    void setActivity(bool active, const std::string& details, const std::string& state,
                     long long startMs);

    std::string status() const;

private:
    struct Settings {
        bool enabled = false;
        std::string token;
        std::string appId;
        bool elapsed = true;

        bool operator==(const Settings& other) const
        {
            return enabled == other.enabled && token == other.token && appId == other.appId &&
                   elapsed == other.elapsed;
        }
    };

    void run();
    void publish(class WebSocket& socket, const Settings& settings);
    void setStatus(const std::string& text);
    bool restartWanted() const;

    mutable std::mutex mutex_;
    Settings settings_;
    bool restart_ = false;

    bool activityActive_ = false;
    std::string details_;
    std::string state_;
    long long startMs_ = 0;
    bool activityDirty_ = false;

    std::string status_ = "off";
    std::thread thread_;
    bool running_ = false;
    bool stop_ = false;
};

} // namespace spotcord
