#pragma once

#include <mutex>
#include <string>

#include "app.h"
#include "net.h"

namespace spotcord {

enum class SpotifyProblem {
    none,
    auth,
    credentials,
    network,
    other,
};

class SpotifyClient {
public:
    explicit SpotifyClient(Config* cfg);

    void reset();

    bool accessToken(bool force, std::string& token, std::string& problem, SpotifyProblem& kind);
    bool currentTrack(Track& track, bool& nothingPlaying, std::string& problem, SpotifyProblem& kind);
    bool user(std::string& name, std::string& problem, SpotifyProblem& kind);

private:
    bool getJson(const std::string& path, std::string& body, std::string& problem, SpotifyProblem& kind);
    bool sendAuthorised(const std::string& url, bool force, HttpResponse& response, std::string& problem,
                        SpotifyProblem& kind);

    Config* cfg_;
    std::mutex mutex_;
    std::string token_;
    double expiresAt_ = 0.0;
};

} // namespace spotcord
