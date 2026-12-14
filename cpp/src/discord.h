#pragma once

#include <functional>
#include <mutex>
#include <string>

namespace spotcord {

struct DiscordProfile {
    std::string id;
    std::string username;
    std::string display;
    std::string avatarHash;
};

class DiscordClient {
public:
    explicit DiscordClient(std::function<std::string()> token,
                           std::function<std::string()> emoji = nullptr,
                           std::function<bool()> emojiAfter = nullptr);

    bool configured() const;

    bool profile(DiscordProfile& out, bool& authProblem, std::string& problem);
    bool username(std::string& name, bool& authProblem, std::string& problem);
    bool setStatus(const std::string& text, bool force, std::string& problem);
    int rateLimitSeconds() const;

private:
    std::function<std::string()> token_;
    std::function<std::string()> emoji_;
    std::function<bool()> emojiAfter_;
    mutable std::mutex mutex_;
    double coolUntil_ = 0.0;
    double gap_ = 5.0;
    double lastPush_ = 0.0;
};

} // namespace spotcord
