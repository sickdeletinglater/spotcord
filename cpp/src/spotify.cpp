#include "spotify.h"

#include <algorithm>
#include <cmath>

#include "json.hpp"

namespace spotcord {

namespace {

constexpr const char* kApi = "https://api.spotify.com/v1";
constexpr const char* kTokenUrl = "https://accounts.spotify.com/api/token";

int readInt(const nlohmann::json& object, const char* key, int fallback)
{
    if (!object.is_object()) return fallback;
    auto value = object.find(key);
    if (value == object.end() || !value->is_number()) return fallback;
    return static_cast<int>(value->get<double>());
}

} // namespace

SpotifyClient::SpotifyClient(Config* cfg) : cfg_(cfg) {}

void SpotifyClient::reset()
{
    std::lock_guard<std::mutex> lock(mutex_);
    token_.clear();
    expiresAt_ = 0.0;
}

bool SpotifyClient::accessToken(bool force, std::string& token, std::string& problem, SpotifyProblem& kind)
{
    kind = SpotifyProblem::none;

    if (!cfg_->spotifyComplete())
    {
        problem = "Spotify is not connected yet";
        kind = SpotifyProblem::other;
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (!force && !token_.empty() && nowSeconds() < expiresAt_)
    {
        token = token_;
        return true;
    }

    HttpRequest request;
    request.method = "POST";
    request.url = kTokenUrl;
    request.contentType = "application/x-www-form-urlencoded";
    request.body = "grant_type=refresh_token&refresh_token=" + urlEncode(trim(cfg_->refreshToken));
    request.basicUser = trim(cfg_->clientId);
    request.basicPass = trim(cfg_->clientSecret);

    HttpResponse response = httpSendWithRetry(request);

    if (!response.error.empty())
    {
        problem = "Spotify is unreachable (" + response.error + ")";
        kind = SpotifyProblem::network;
        return false;
    }

    if (response.status != 200)
    {
        const std::string code = responseErrorCode(response);
        const std::string why = describeResponse(response);

        if (code == "invalid_grant")
        {
            problem = "the Spotify sign-in expired - sign in again";
            kind = SpotifyProblem::auth;
        }
        else if (code == "invalid_client")
        {
            problem = "Spotify rejected the client id or secret - check them in Settings";
            kind = SpotifyProblem::credentials;
        }
        else
        {
            problem = "Spotify token refresh failed (" + why + ")";
            kind = SpotifyProblem::other;
        }
        return false;
    }

    nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
    {
        problem = "Spotify sent a token response this app could not read";
        kind = SpotifyProblem::other;
        return false;
    }

    auto tokenValue = doc.find("access_token");
    if (tokenValue == doc.end() || !tokenValue->is_string() || tokenValue->get<std::string>().empty())
    {
        problem = "Spotify sent no access token";
        kind = SpotifyProblem::other;
        return false;
    }

    const int expiresIn = readInt(doc, "expires_in", 3600);
    token_ = tokenValue->get<std::string>();
    expiresAt_ = nowSeconds() + std::max(60, expiresIn - 300);

    auto renewed = doc.find("refresh_token");
    if (renewed != doc.end() && renewed->is_string())
    {
        const std::string next = renewed->get<std::string>();
        if (!next.empty() && next != cfg_->refreshToken)
        {
            cfg_->refreshToken = next;
            saveConfig(*cfg_);
        }
    }

    token = token_;
    return true;
}

bool SpotifyClient::sendAuthorised(const std::string& url, bool force, HttpResponse& response, std::string& problem,
                                   SpotifyProblem& kind)
{
    std::string token;
    if (!accessToken(force, token, problem, kind)) return false;

    HttpRequest request;
    request.url = url;
    request.headers.push_back({"Authorization", "Bearer " + token});

    response = httpSendWithRetry(request);
    if (!response.error.empty())
    {
        problem = "Spotify is unreachable (" + response.error + ")";
        kind = SpotifyProblem::network;
        return false;
    }
    return true;
}

bool SpotifyClient::getJson(const std::string& path, std::string& body, std::string& problem, SpotifyProblem& kind)
{
    const std::string url = std::string(kApi) + path;

    HttpResponse response;
    if (!sendAuthorised(url, false, response, problem, kind)) return false;

    if (response.status == 401)
    {
        if (!sendAuthorised(url, true, response, problem, kind)) return false;
    }

    if (response.status == 204)
    {
        body.clear();
        return true;
    }

    if (response.status != 200)
    {
        problem = "Spotify returned " + std::to_string(response.status) + " (" + describeResponse(response) + ")";
        kind = SpotifyProblem::other;
        return false;
    }

    body = response.body;
    return true;
}

bool SpotifyClient::currentTrack(Track& track, bool& nothingPlaying, std::string& problem, SpotifyProblem& kind)
{
    nothingPlaying = false;

    std::string body;
    if (!getJson("/me/player/currently-playing", body, problem, kind)) return false;

    if (body.empty())
    {
        nothingPlaying = true;
        return true;
    }

    nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
    {
        problem = "Spotify sent a player response this app could not read";
        kind = SpotifyProblem::other;
        return false;
    }

    auto playing = doc.find("is_playing");
    if (playing == doc.end() || !playing->is_boolean() || !playing->get<bool>())
    {
        nothingPlaying = true;
        return true;
    }

    auto item = doc.find("item");
    if (item == doc.end() || !item->is_object())
    {
        nothingPlaying = true;
        return true;
    }

    Track parsed;
    auto name = item->find("name");
    parsed.title = name != item->end() && name->is_string() ? name->get<std::string>() : "unknown";
    parsed.artist = "unknown";

    // every credited artist, in the order Spotify lists them, so a feature never
    // disappears behind the main act
    auto artists = item->find("artists");
    if (artists != item->end() && artists->is_array())
    {
        std::string joined;
        for (const nlohmann::json& entry : *artists)
        {
            if (!entry.is_object()) continue;
            auto artistName = entry.find("name");
            if (artistName == entry.end() || !artistName->is_string()) continue;
            const std::string name = artistName->get<std::string>();
            if (name.empty()) continue;
            if (!joined.empty()) joined += ", ";
            joined += name;
        }
        if (!joined.empty()) parsed.artist = joined;
    }

    parsed.durationMs = readInt(*item, "duration_ms", 0);
    parsed.progressMs = readInt(doc, "progress_ms", 0);

    auto album = item->find("album");
    if (album != item->end() && album->is_object())
    {
        auto albumName = album->find("name");
        if (albumName != album->end() && albumName->is_string()) parsed.album = albumName->get<std::string>();

        auto images = album->find("images");
        if (images != album->end() && images->is_array())
        {
            int widest = -1;
            for (const nlohmann::json& image : *images)
            {
                if (!image.is_object()) continue;
                const int width = readInt(image, "width", 0);
                if (width <= widest) continue;
                auto url = image.find("url");
                if (url == image.end() || !url->is_string()) continue;
                widest = width;
                parsed.artUrl = url->get<std::string>();
            }
        }
    }

    track = parsed;
    return true;
}

bool SpotifyClient::user(std::string& name, std::string& problem, SpotifyProblem& kind)
{
    std::string body;
    if (!getJson("/me", body, problem, kind)) return false;

    nlohmann::json doc = nlohmann::json::parse(body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
    {
        problem = "could not read your Spotify profile";
        kind = SpotifyProblem::other;
        return false;
    }

    auto display = doc.find("display_name");
    name = display != doc.end() && display->is_string() && !display->get<std::string>().empty()
               ? display->get<std::string>()
               : "unknown";
    return true;
}

} // namespace spotcord
