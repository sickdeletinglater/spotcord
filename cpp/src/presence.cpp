#define NOMINMAX

#include "presence.h"

// The gateway socket is the only platform-bound piece here. Windows uses
// WinHTTP WebSockets; Linux and macOS use libcurl, which needs to be 7.86 or
// newer and built with WebSocket support (CMake checks both).
#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#include <poll.h>
#endif

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>

#include "app.h"
#include "json.hpp"
#include "net.h"

namespace spotcord {

namespace {

#ifdef _WIN32
constexpr wchar_t kGatewayHost[] = L"gateway.discord.gg";
constexpr wchar_t kGatewayPath[] = L"/?v=10&encoding=json";
#else
constexpr const char* kGatewayUrl = "wss://gateway.discord.gg/?v=10&encoding=json";
#endif
constexpr int kReceiveTimeoutMs = 2000;
constexpr int kReconnectMs = 4000;
constexpr int kMaxBackoffMs = 30000;

void waitMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// Discord caps activity fields at 128 characters; cutting on a byte boundary
// would split a multi-byte character, so the cut is pulled back to a start byte
std::string cutText(const std::string& text, size_t limit)
{
    if (text.size() <= limit) return text;
    size_t end = limit;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) --end;
    return text.substr(0, end);
}

// The field takes a whole developer link or a bare id: the application id is
// the long run of digits inside it. Anything shorter is a port or a version.
std::string parseAppId(const std::string& input)
{
    std::string best;
    std::string run;
    for (const char c : trim(input))
    {
        if (c >= '0' && c <= '9')
        {
            run.push_back(c);
            continue;
        }
        if (run.size() > best.size()) best = run;
        run.clear();
    }
    if (run.size() > best.size()) best = run;
    return best.size() >= 15 ? best : std::string();
}

} // namespace

#ifdef _WIN32

class WebSocket {
public:
    ~WebSocket() { close(); }

    bool open()
    {
        close();

        session_ = WinHttpOpen(L"spotcord/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
        if (session_ == nullptr) return false;
        WinHttpSetTimeouts(session_, 8000, 8000, 8000, kReceiveTimeoutMs);

        connect_ = WinHttpConnect(session_, kGatewayHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (connect_ == nullptr) return false;

        HINTERNET request = WinHttpOpenRequest(connect_, L"GET", kGatewayPath, nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (request == nullptr) return false;

        WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);

        const bool sent = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) != FALSE &&
                          WinHttpReceiveResponse(request, nullptr) != FALSE;
        if (!sent)
        {
            WinHttpCloseHandle(request);
            return false;
        }

        socket_ = WinHttpWebSocketCompleteUpgrade(request, 0);
        WinHttpCloseHandle(request);
        if (socket_ == nullptr) return false;

        // a short receive timeout is what lets the thread pump heartbeats and
        // presence updates without a second socket or a blocking wait forever
        DWORD timeout = kReceiveTimeoutMs;
        WinHttpSetOption(socket_, WINHTTP_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
        return true;
    }

    bool send(const std::string& text)
    {
        if (socket_ == nullptr) return false;
        return WinHttpWebSocketSend(socket_, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                    const_cast<char*>(text.data()),
                                    static_cast<DWORD>(text.size())) == ERROR_SUCCESS;
    }

    // 1 = one whole message, 0 = nothing within the timeout, -1 = the socket died
    int receive(std::string& out)
    {
        out.clear();
        if (socket_ == nullptr) return -1;

        char buffer[8192];
        for (;;)
        {
            DWORD read = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            const DWORD result = WinHttpWebSocketReceive(socket_, buffer, static_cast<DWORD>(sizeof(buffer)),
                                                         &read, &type);
            if (result == ERROR_WINHTTP_TIMEOUT) return 0;
            if (result != ERROR_SUCCESS) return -1;
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) return -1;

            if (read > 0) out.append(buffer, read);

            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE)
            {
                return 1;
            }
        }
    }

    void close()
    {
        if (socket_ != nullptr)
        {
            WinHttpWebSocketClose(socket_, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(socket_);
            socket_ = nullptr;
        }
        if (connect_ != nullptr)
        {
            WinHttpCloseHandle(connect_);
            connect_ = nullptr;
        }
        if (session_ != nullptr)
        {
            WinHttpCloseHandle(session_);
            session_ = nullptr;
        }
    }

private:
    HINTERNET session_ = nullptr;
    HINTERNET connect_ = nullptr;
    HINTERNET socket_ = nullptr;
};

#else // POSIX: libcurl WebSocket

// libcurl hands back frames and frame chunks rather than messages, so the
// reassembly that WinHTTP does for us is done here. Control frames are skipped:
// libcurl answers a ping with a pong itself.
class WebSocket {
public:
    ~WebSocket() { close(); }

    bool open()
    {
        close();

        static std::once_flag once;
        std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });

        curl_ = curl_easy_init();
        if (curl_ == nullptr) return false;

        curl_easy_setopt(curl_, CURLOPT_URL, kGatewayUrl);
        // 2 = finish the handshake and then hand the raw WebSocket to us
        curl_easy_setopt(curl_, CURLOPT_CONNECT_ONLY, 2L);
        curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl_, CURLOPT_USERAGENT, "spotcord/1.0");
        curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
        curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, 15000L);

        // with CONNECT_ONLY the perform is the upgrade handshake and nothing else
        if (curl_easy_perform(curl_) != CURLE_OK)
        {
            curl_easy_cleanup(curl_);
            curl_ = nullptr;
            return false;
        }

        return true;
    }

    bool send(const std::string& text)
    {
        if (curl_ == nullptr) return false;

        // the payload can be taken in pieces when the buffer is full
        size_t offset = 0;
        for (int attempt = 0; attempt < 100 && offset < text.size(); ++attempt)
        {
            size_t sent = 0;
            const CURLcode result = curl_ws_send(curl_, text.data() + offset, text.size() - offset, &sent, 0,
                                                 CURLWS_TEXT);
            offset += sent;
            if (result == CURLE_OK) continue;
            if (result != CURLE_AGAIN) return false;
            if (waitWritable(kReceiveTimeoutMs) != 1) return false;
        }

        return offset == text.size();
    }

    // 1 = one whole message, 0 = nothing within the timeout, -1 = the socket died
    int receive(std::string& out)
    {
        out.clear();
        if (curl_ == nullptr) return -1;

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kReceiveTimeoutMs);

        char buffer[8192];
        for (;;)
        {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            if (left <= 0) return 0;

            const int ready = waitReadable(static_cast<int>(left));
            if (ready == 0) return 0;
            if (ready < 0) return -1;

            size_t read = 0;
            const curl_ws_frame* meta = nullptr;
            const CURLcode result = curl_ws_recv(curl_, buffer, sizeof(buffer), &read, &meta);
            if (result == CURLE_AGAIN) continue;
            if (result != CURLE_OK) return -1;
            if (meta == nullptr) return -1;

            if ((meta->flags & CURLWS_CLOSE) != 0) return -1;
            if ((meta->flags & (CURLWS_PING | CURLWS_PONG)) != 0) continue;

            if (read > 0) out.append(buffer, read);

            // a frame can arrive in chunks and a message in several frames, so
            // only the last chunk of the last frame is one whole message
            if (meta->bytesleft > 0) continue;
            if ((meta->flags & CURLWS_CONT) != 0) continue;
            return 1;
        }
    }

    void close()
    {
        if (curl_ == nullptr) return;

        // a polite close frame, then the socket goes either way
        size_t sent = 0;
        curl_ws_send(curl_, "", 0, &sent, 0, CURLWS_CLOSE);
        curl_easy_cleanup(curl_);
        curl_ = nullptr;
    }

private:
    // 1 = readable, 0 = the timeout expired, -1 = the connection is gone
    int waitReadable(int timeoutMs)
    {
        curl_socket_t socket = CURL_SOCKET_BAD;
        if (curl_easy_getinfo(curl_, CURLINFO_ACTIVESOCKET, &socket) != CURLE_OK) return -1;
        if (socket == CURL_SOCKET_BAD) return -1;

        pollfd entry = {};
        entry.fd = socket;
        entry.events = POLLIN;

        const int ready = poll(&entry, 1, timeoutMs);
        if (ready == 0) return 0;
        if (ready < 0) return -1;

        if ((entry.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (entry.revents & POLLIN) == 0) return -1;
        return (entry.revents & POLLIN) != 0 ? 1 : 0;
    }

    // the send side waits the same way, so a full socket buffer cannot spin
    int waitWritable(int timeoutMs)
    {
        curl_socket_t socket = CURL_SOCKET_BAD;
        if (curl_easy_getinfo(curl_, CURLINFO_ACTIVESOCKET, &socket) != CURLE_OK) return -1;
        if (socket == CURL_SOCKET_BAD) return -1;

        pollfd entry = {};
        entry.fd = socket;
        entry.events = POLLOUT;

        const int ready = poll(&entry, 1, timeoutMs);
        if (ready == 0) return 0;
        if (ready < 0) return -1;
        if ((entry.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return -1;
        return (entry.revents & POLLOUT) != 0 ? 1 : 0;
    }

    CURL* curl_ = nullptr;
};

#endif

void DiscordRpc::configure(bool enabled, const std::string& token, const std::string& appLink, bool elapsed)
{
    Settings next;
    next.enabled = enabled;
    next.token = trim(token);
    next.appId = parseAppId(appLink);
    next.elapsed = elapsed;

    std::lock_guard<std::mutex> lock(mutex_);
    if (next == settings_) return;
    settings_ = next;
    restart_ = true;
}

void DiscordRpc::start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return;
    stop_ = false;
    running_ = true;
    thread_ = std::thread([this]() { run(); });
}

void DiscordRpc::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) return;
        stop_ = true;
    }

    if (thread_.joinable()) thread_.join();

    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    status_ = "off";
}

void DiscordRpc::setActivity(bool active, const std::string& details, const std::string& state,
                             long long startMs)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (activityActive_ == active && details_ == details && state_ == state &&
        (!active || startMs_ == startMs))
    {
        return;
    }

    activityActive_ = active;
    details_ = details;
    state_ = state;
    startMs_ = startMs;
    activityDirty_ = true;
}

std::string DiscordRpc::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return status_;
}

void DiscordRpc::setStatus(const std::string& text)
{
    std::lock_guard<std::mutex> lock(mutex_);
    status_ = text;
}

bool DiscordRpc::restartWanted() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return restart_ || stop_;
}

void DiscordRpc::publish(WebSocket& socket, const Settings& settings)
{
    bool active = false;
    std::string details;
    std::string state;
    long long startMs = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!activityDirty_) return;
        active = activityActive_;
        details = details_;
        state = state_;
        startMs = startMs_;
        activityDirty_ = false;
    }

    std::string payload;
    if (!active)
    {
        payload = "{\"op\":3,\"d\":{\"since\":0,\"activities\":[],\"status\":\"online\",\"afk\":false}}";
    }
    else
    {
        nlohmann::json activity = {{"name", "spotcord"}, {"type", 2}};
        if (!settings.appId.empty())
        {
            // an application is what gives the card its name, its icon and two
            // text rows; no assets are sent, so Discord draws the app's own icon
            activity["application_id"] = settings.appId;
            if (!details.empty()) activity["details"] = cutText(details, 128);
            if (!state.empty()) activity["state"] = cutText(state, 128);
        }
        else if (!state.empty())
        {
            activity["state"] = cutText(state, 128);
        }

        if (settings.elapsed && startMs > 0) activity["timestamps"] = {{"start", startMs}};

        payload = nlohmann::json({{"op", 3},
                                  {"d",
                                   {{"since", 0},
                                    {"activities", nlohmann::json::array({activity})},
                                    {"status", "online"},
                                    {"afk", false}}}})
                      .dump();
    }

    if (!socket.send(payload)) setStatus("gateway went quiet");
}

void DiscordRpc::run()
{
    int backoffMs = kReconnectMs;

    for (;;)
    {
        Settings settings;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) break;
            settings = settings_;
            restart_ = false;
        }

        if (!settings.enabled || settings.token.empty())
        {
            setStatus("off");
            waitMs(250);
            continue;
        }

        WebSocket socket;
        if (!socket.open())
        {
            setStatus("gateway unreachable");
            waitMs(backoffMs);
            backoffMs = std::min(backoffMs * 2, kMaxBackoffMs);
            continue;
        }

        std::string message;
        int helloStatus = 0;
        for (int attempt = 0; attempt < 5 && helloStatus == 0; ++attempt)
        {
            helloStatus = socket.receive(message);
        }

        nlohmann::json hello;
        if (helloStatus == 1) hello = nlohmann::json::parse(message, nullptr, false);
        if (hello.is_discarded() || !hello.is_object())
        {
            setStatus("gateway handshake failed");
            socket.close();
            waitMs(backoffMs);
            continue;
        }

        int interval = 41250;
        if (hello.contains("d") && hello["d"].is_object())
        {
            interval = hello["d"].value("heartbeat_interval", 41250);
        }

        const nlohmann::json identify = {
            {"op", 2},
            {"d",
             {{"token", settings.token},
              {"capabilities", 125},
              {"compress", false},
              {"properties",
               {{"os", "Windows"}, {"browser", "spotcord"}, {"device", "spotcord"}}}}}};

        if (!socket.send(identify.dump()))
        {
            socket.close();
            waitMs(backoffMs);
            continue;
        }

        setStatus("connecting");

        const double beatSeconds = static_cast<double>(interval) / 1000.0;
        double nextBeat = nowSeconds() + beatSeconds;
        long long sequence = -1;
        bool ready = false;
        bool awaitingAck = false;
        bool lost = false;
        bool rejected = false;

        while (!lost)
        {
            if (restartWanted()) break;

            const int got = socket.receive(message);
            if (got == -1) break;

            if (got == 1)
            {
                const nlohmann::json packet = nlohmann::json::parse(message, nullptr, false);
                if (packet.is_object())
                {
                    const int op = packet.value("op", -1);
                    if (packet.contains("s") && packet["s"].is_number_integer())
                    {
                        sequence = packet["s"].get<long long>();
                    }

                    if (op == 7)
                    {
                        lost = true;
                    }
                    else if (op == 9)
                    {
                        setStatus("Discord rejected the session");
                        rejected = true;
                        lost = true;
                    }
                    else if (op == 11)
                    {
                        awaitingAck = false;
                    }
                    else if (op == 0 && packet.value("t", "") == "READY")
                    {
                        ready = true;
                        backoffMs = kReconnectMs;
                        setStatus("connected");

                        // a fresh session carries nothing, so the card is resent
                        std::lock_guard<std::mutex> lock(mutex_);
                        activityDirty_ = true;
                    }
                }
            }

            const double now = nowSeconds();
            if (now >= nextBeat)
            {
                // a heartbeat that was never acknowledged means a dead socket
                if (awaitingAck)
                {
                    lost = true;
                    continue;
                }

                const nlohmann::json beat = {
                    {"op", 1}, {"d", sequence >= 0 ? nlohmann::json(sequence) : nlohmann::json(nullptr)}};
                socket.send(beat.dump());
                awaitingAck = true;
                nextBeat = now + beatSeconds;
            }

            if (ready) publish(socket, settings);
        }

        if (ready)
        {
            // leave the profile clean instead of showing a frozen card
            socket.send("{\"op\":3,\"d\":{\"since\":0,\"activities\":[],\"status\":\"online\",\"afk\":false}}");
            setStatus("reconnecting");
        }
        socket.close();
        if (stop_) break;

        // a rejected token is not worth hammering: wait before trying again
        waitMs(rejected ? 15000 : 1200);
    }

    setStatus("off");
}

} // namespace spotcord
