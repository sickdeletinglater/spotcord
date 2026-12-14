#include "discord.h"

#include <algorithm>
#include <cmath>

#include "app.h"
#include "json.hpp"
#include "net.h"

namespace spotcord {

namespace {

constexpr const char* kApi = "https://discord.com/api/v10";
constexpr double kGapFloor = 2.0;

HttpRequest makeRequest(const std::string& token, const std::string& method, const std::string& url,
                        const std::string& body)
{
    HttpRequest request;
    request.method = method;
    request.url = url;
    request.headers.push_back({"Authorization", token});
    if (!body.empty())
    {
        request.body = body;
        request.contentType = "application/json";
    }
    return request;
}

// Discord caps a custom status at 128 characters, and an emoji appended after
// the text still counts toward that cap, so the pair is cut as one string
std::string cutStatus(const std::string& text, size_t limit)
{
    size_t count = 0;
    size_t at = 0;
    while (at < text.size() && count < limit)
    {
        const unsigned char c = static_cast<unsigned char>(text[at]);
        size_t step = 1;
        if ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        at += std::min(step, text.size() - at);
        ++count;
    }
    return text.substr(0, at);
}

} // namespace

DiscordClient::DiscordClient(std::function<std::string()> token, std::function<std::string()> emoji,
                             std::function<bool()> emojiAfter)
    : token_(std::move(token)), emoji_(std::move(emoji)), emojiAfter_(std::move(emojiAfter))
{
}

bool DiscordClient::configured() const
{
    return !trim(token_()).empty();
}

bool DiscordClient::profile(DiscordProfile& out, bool& authProblem, std::string& problem)
{
    authProblem = false;
    out = DiscordProfile{};

    const std::string token = trim(token_());
    if (token.empty())
    {
        problem = "no Discord token yet";
        return false;
    }

    const HttpResponse response = httpSendWithRetry(makeRequest(token, "GET", std::string(kApi) + "/users/@me", ""));
    if (!response.error.empty())
    {
        problem = "Discord is unreachable (" + response.error + ")";
        return false;
    }

    if (response.status == 401 || response.status == 403)
    {
        authProblem = true;
        problem = "Discord rejected the token - paste a fresh one in Settings";
        return false;
    }

    if (response.status != 200)
    {
        problem = "Discord profile request failed (" + describeResponse(response) + ")";
        return false;
    }

    nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
    {
        problem = "Discord profile could not be read";
        return false;
    }

    auto field = [&doc](const char* key) -> std::string {
        auto value = doc.find(key);
        if (value == doc.end() || !value->is_string()) return std::string();
        return value->get<std::string>();
    };

    out.id = field("id");
    out.username = field("username");
    out.display = field("global_name");
    out.avatarHash = field("avatar");

    if (out.username.empty()) out.username = "unknown";
    if (out.display.empty()) out.display = out.username;
    return true;
}

bool DiscordClient::username(std::string& name, bool& authProblem, std::string& problem)
{
    DiscordProfile details;
    if (!profile(details, authProblem, problem)) return false;
    name = details.display;
    return true;
}

int DiscordClient::rateLimitSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const double remaining = coolUntil_ - nowSeconds();
    if (remaining <= 0.0) return 0;
    return static_cast<int>(std::ceil(remaining));
}

bool DiscordClient::setStatus(const std::string& text, bool force, std::string& problem)
{
    problem.clear();

    std::lock_guard<std::mutex> lock(mutex_);

    const double now = nowSeconds();
    if (!force)
    {
        if (now < coolUntil_) return false;
        if (now - lastPush_ < gap_) return false;
    }
    lastPush_ = now;

    const std::string token = trim(token_());
    if (token.empty()) return false;

    // a custom status carries one emoji, pinned before the text unless the
    // setting asks for it after, which only works as part of the text itself
    nlohmann::json custom = {{"text", text}};
    const std::string emoji = trim(emoji_ ? emoji_() : std::string());
    if (!emoji.empty() && !text.empty())
    {
        if (emojiAfter_ && emojiAfter_())
        {
            custom["text"] = cutStatus(text + " " + emoji, 128);
        }
        else
        {
            custom["emoji_name"] = emoji;
        }
    }

    nlohmann::json body = {{"custom_status", custom}};
    const HttpResponse response =
        httpSendWithRetry(makeRequest(token, "PATCH", std::string(kApi) + "/users/@me/settings", body.dump()), 1, false);

    if (!response.error.empty())
    {
        problem = response.error;
        return false;
    }

    if (response.status == 429)
    {
        const double wait = std::min(responseRetryAfter(response), 120.0);
        coolUntil_ = nowSeconds() + wait;
        gap_ = std::min(60.0, std::max(gap_ * 2.0, wait));
        problem = "rate limited";
        logLine("discord: rate limited, pausing " + std::to_string(static_cast<int>(wait)) + "s");
        return false;
    }

    if (response.status == 200 || response.status == 204)
    {
        gap_ = std::max(kGapFloor, gap_ * 0.85);
        return true;
    }

    problem = "Discord returned " + std::to_string(response.status) + " (" + describeResponse(response) + ")";
    logLine("discord: status update failed (" + problem + ")");
    return false;
}

} // namespace spotcord
