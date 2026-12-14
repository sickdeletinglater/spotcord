#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "app.h"
#include "callback_fonts.h"
#include "discord.h"
#include "json.hpp"
#include "net.h"
#include "spotify.h"
#include "workers.h"

namespace spotcord {

namespace {

// Winsock and Berkeley sockets agree on everything here except the handle type
// and the two calls that open and close it.
#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

void closeSocket(SocketHandle socket)
{
    if (socket == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

} // namespace

namespace workers {

namespace {

std::mutex g_mutex;
std::vector<std::thread> g_threads;
std::atomic<bool> g_cancelled{false};

} // namespace

void spawn(std::thread thread)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_cancelled = false;
    g_threads.push_back(std::move(thread));
}

void joinAll()
{
    g_cancelled = true;

    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        threads.swap(g_threads);
    }

    for (std::thread& thread : threads)
    {
        if (thread.joinable()) thread.join();
    }
}

bool cancelled()
{
    return g_cancelled.load();
}

} // namespace workers

namespace {

constexpr const char* kAuthUrl = "https://accounts.spotify.com/authorize";
constexpr const char* kTokenUrl = "https://accounts.spotify.com/api/token";
constexpr const char* kScope = "user-read-currently-playing user-read-playback-state user-read-email";
constexpr int kSignInTimeoutMs = 180000;

void ensureWinsock()
{
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA data = {};
        WSAStartup(MAKEWORD(2, 2), &data);
    });
#endif
}

std::vector<unsigned char> randomBytes(size_t count)
{
    std::vector<unsigned char> bytes(count, 0);
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
    {
        for (size_t index = 0; index < count; ++index) bytes[index] = static_cast<unsigned char>(rand() & 0xFF);
    }
#else
    // /dev/urandom exists on every Linux and macOS system the app runs on; a
    // random_device covers the sandbox that hides it from the process
    size_t filled = 0;
    const int source = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (source >= 0)
    {
        while (filled < count)
        {
            const ssize_t got = read(source, bytes.data() + filled, count - filled);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            filled += static_cast<size_t>(got);
        }
        close(source);
    }

    if (filled < count)
    {
        std::random_device device;
        for (size_t index = filled; index < count; ++index)
        {
            bytes[index] = static_cast<unsigned char>(device() & 0xFF);
        }
    }
#endif
    return bytes;
}

#ifndef _WIN32
namespace {

// Self-contained SHA-256: PKCE needs one digest, and pulling in a TLS library
// just for it would add a dependency the rest of the app does not carry.
constexpr uint32_t kSha256Round[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

uint32_t rotateRight(uint32_t value, int bits)
{
    return (value >> bits) | (value << (32 - bits));
}

void sha256Block(uint32_t state[8], const unsigned char* block)
{
    uint32_t words[64] = {};
    for (int index = 0; index < 16; ++index)
    {
        words[index] = (static_cast<uint32_t>(block[index * 4]) << 24) |
                       (static_cast<uint32_t>(block[index * 4 + 1]) << 16) |
                       (static_cast<uint32_t>(block[index * 4 + 2]) << 8) |
                       static_cast<uint32_t>(block[index * 4 + 3]);
    }

    for (int index = 16; index < 64; ++index)
    {
        const uint32_t first = rotateRight(words[index - 15], 7) ^ rotateRight(words[index - 15], 18) ^
                               (words[index - 15] >> 3);
        const uint32_t second = rotateRight(words[index - 2], 17) ^ rotateRight(words[index - 2], 19) ^
                                (words[index - 2] >> 10);
        words[index] = words[index - 16] + first + words[index - 7] + second;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int index = 0; index < 64; ++index)
    {
        const uint32_t sigma1 = rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25);
        const uint32_t choice = (e & f) ^ (~e & g);
        const uint32_t first = h + sigma1 + choice + kSha256Round[index] + words[index];
        const uint32_t sigma0 = rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22);
        const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t second = sigma0 + majority;

        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

std::vector<unsigned char> sha256Digest(const std::string& text)
{
    uint32_t state[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                         0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};

    std::vector<unsigned char> message(text.begin(), text.end());
    const uint64_t bits = static_cast<uint64_t>(message.size()) * 8u;

    message.push_back(0x80);
    while (message.size() % 64 != 56) message.push_back(0x00);
    for (int shift = 56; shift >= 0; shift -= 8)
    {
        message.push_back(static_cast<unsigned char>((bits >> shift) & 0xFFu));
    }

    for (size_t offset = 0; offset < message.size(); offset += 64)
    {
        sha256Block(state, message.data() + offset);
    }

    std::vector<unsigned char> digest(32, 0);
    for (int index = 0; index < 8; ++index)
    {
        digest[index * 4] = static_cast<unsigned char>((state[index] >> 24) & 0xFFu);
        digest[index * 4 + 1] = static_cast<unsigned char>((state[index] >> 16) & 0xFFu);
        digest[index * 4 + 2] = static_cast<unsigned char>((state[index] >> 8) & 0xFFu);
        digest[index * 4 + 3] = static_cast<unsigned char>(state[index] & 0xFFu);
    }
    return digest;
}

} // namespace
#endif

std::vector<unsigned char> sha256(const std::string& text)
{
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};

    std::vector<unsigned char> digest(32, 0);
    const NTSTATUS status = BCryptHash(algorithm, nullptr, 0,
                                       reinterpret_cast<PUCHAR>(const_cast<char*>(text.data())),
                                       static_cast<ULONG>(text.size()), digest.data(),
                                       static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);

    if (status < 0) return {};
    return digest;
#else
    return sha256Digest(text);
#endif
}

std::string base64Url(const std::vector<unsigned char>& bytes)
{
    std::string text = base64Encode(bytes.data(), bytes.size());
    while (!text.empty() && text.back() == '=') text.pop_back();
    std::replace(text.begin(), text.end(), '+', '-');
    std::replace(text.begin(), text.end(), '/', '_');
    return text;
}

std::string base64Url(const std::string& bytes)
{
    return base64Url(std::vector<unsigned char>(bytes.begin(), bytes.end()));
}

bool parseRedirect(const std::string& redirect, std::string& host, int& port, std::string& path)
{
    const size_t schemeEnd = redirect.find("://");
    if (schemeEnd == std::string::npos) return false;

    const std::string scheme = toLower(redirect.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") return false;

    const size_t authorityStart = schemeEnd + 3;
    const size_t pathStart = redirect.find('/', authorityStart);
    const std::string authority = redirect.substr(authorityStart,
                                                  pathStart == std::string::npos ? std::string::npos
                                                                                 : pathStart - authorityStart);
    if (authority.empty()) return false;

    port = scheme == "https" ? 443 : 80;

    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos)
    {
        host = authority.substr(0, colon);
        const std::string portText = authority.substr(colon + 1);
        if (portText.empty()) return false;
        for (char character : portText)
        {
            if (character < '0' || character > '9') return false;
        }
        port = std::stoi(portText);
        if (port <= 0 || port > 65535) return false;
    }
    else
    {
        host = authority;
    }

    path = pathStart == std::string::npos ? "/callback" : redirect.substr(pathStart);
    if (path.empty()) path = "/callback";
    return !host.empty();
}

std::map<std::string, std::string> parseQuery(const std::string& query)
{
    std::map<std::string, std::string> values;
    size_t index = 0;
    while (index <= query.size())
    {
        const size_t end = query.find('&', index);
        const std::string pair = query.substr(index, end == std::string::npos ? std::string::npos : end - index);
        if (!pair.empty())
        {
            const size_t equals = pair.find('=');
            const std::string rawKey = equals == std::string::npos ? pair : pair.substr(0, equals);
            const std::string rawValue = equals == std::string::npos ? std::string() : pair.substr(equals + 1);

            auto decode = [](const std::string& text) {
                std::string out;
                out.reserve(text.size());
                for (size_t position = 0; position < text.size(); ++position)
                {
                    const char character = text[position];
                    if (character == '+')
                    {
                        out.push_back(' ');
                    }
                    else if (character == '%' && position + 2 < text.size())
                    {
                        const std::string hex = text.substr(position + 1, 2);
                        out.push_back(static_cast<char>(std::strtol(hex.c_str(), nullptr, 16)));
                        position += 2;
                    }
                    else
                    {
                        out.push_back(character);
                    }
                }
                return out;
            };

            values[decode(rawKey)] = decode(rawValue);
        }

        if (end == std::string::npos) break;
        index = end + 1;
    }
    return values;
}

void sendAll(SocketHandle client, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size())
    {
#ifdef _WIN32
        const int written = send(client, data.data() + sent, static_cast<int>(data.size() - sent), 0);
#else
        // without MSG_NOSIGNAL a browser closing early would raise SIGPIPE and
        // take the whole app down
        const ssize_t written = send(client, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR) continue;
#endif
        if (written <= 0) return;
        sent += static_cast<size_t>(written);
    }
}

std::string callbackPage(bool ok)
{
    const std::string tone = ok ? "ok" : "bad";
    const std::string title = ok ? "You're signed in" : "Sign-in cancelled";
    const std::string body = ok
        ? "spotcord can read the track you're playing and put its current line on your Discord status."
        : "Spotify didn't finish the authorisation, so nothing was saved.";
    const std::string hint = ok ? "Close this tab. The status follows the music on its own."
                                : "Press Sign in again in the spotcord window.";
    const std::string status = ok ? "Connected to Spotify" : "Not connected";

    std::string page = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="dark">
<title>spotcord</title>
<style>
  @font-face{font-family:"Outfit";font-style:normal;font-weight:700;font-display:block;
    src:url(data:font/woff;base64,@@DISPLAY_FONT@@) format("woff")}
  @font-face{font-family:"Plus Jakarta Sans";font-style:normal;font-weight:400;font-display:block;
    src:url(data:font/woff;base64,@@TEXT_FONT@@) format("woff")}

  :root{
    --pad:clamp(24px,5vw,30px);
    --glass:rgba(17,15,24,.78);
    --line:rgba(255,255,255,.12);
    --text:#f8f7fc;
    --text-soft:#d4d2de;
    --text-muted:#a3a0ad;
    --text-faint:#8b8798;
  }
  *{box-sizing:border-box}
  html{background:#09080c;-webkit-text-size-adjust:100%}
  body{margin:0;min-height:100vh;display:grid;place-items:center;padding:32px;
    background-color:#09080c;color:var(--text);
    font-family:"Plus Jakarta Sans","Segoe UI Variable Text","Segoe UI",Inter,system-ui,-apple-system,sans-serif;
    font-size:15px;line-height:1.7}

  /* one calm aura centred behind the card: wide, soft, and gone before any edge */
  body::before{content:"";position:fixed;inset:0;pointer-events:none;
    background:
      radial-gradient(60% 56% at 50% 10%, rgba(120,96,180,.22), rgba(120,96,180,0) 70%),
      radial-gradient(50% 46% at 80% 32%, rgba(78,96,170,.14), rgba(78,96,170,0) 72%),
      radial-gradient(58% 52% at 46% 98%, rgba(150,84,150,.15), rgba(150,84,150,0) 74%),
      radial-gradient(36% 30% at 50% 46%, rgba(139,108,239,.09), rgba(139,108,239,0) 72%)}

  .card{position:relative;z-index:1;width:min(496px,100%);
    padding:30px var(--pad) 0;
    border:1px solid var(--line);
    border-radius:16px;
    box-shadow:0 30px 70px -32px rgba(0,0,0,.85), 0 2px 10px rgba(0,0,0,.35)}

  /* the frosted surface sits behind the text, so glyphs never land in a
     filtered layer: the blur is purely the backdrop, not the copy */
  .card::before{content:"";position:absolute;inset:0;z-index:-1;border-radius:inherit;
    background:var(--glass);
    -webkit-backdrop-filter:blur(18px) saturate(120%);
    backdrop-filter:blur(18px) saturate(120%);
    box-shadow:inset 0 1px 0 rgba(255,255,255,.10)}

  h1{margin:0 0 14px;font-family:"Outfit","Segoe UI Variable Display","Segoe UI",Inter,sans-serif;
    font-weight:700;font-size:32px;line-height:1.15;letter-spacing:-.018em;color:#faf9fd}
  .body{margin:0;font-size:15px;line-height:1.7;color:var(--text-soft)}
  .hint{margin:12px 0 0;font-size:13px;line-height:1.6;color:var(--text-muted)}

  footer{display:flex;align-items:center;justify-content:space-between;gap:16px;
    margin:30px calc(var(--pad) * -1) 0;padding:14px var(--pad) 15px;
    border-top:1px solid rgba(255,255,255,.08);
    background:rgba(9,8,12,.35);
    font-family:ui-monospace,"Cascadia Mono","SF Mono","JetBrains Mono",Consolas,monospace;
    font-size:11.5px;letter-spacing:.08em;text-transform:uppercase;font-variant-numeric:tabular-nums;
    color:var(--text-muted)}

  .state{display:inline-flex;align-items:center;gap:9px;color:#b2afbc;white-space:nowrap}
  .state i{width:7px;height:7px;border-radius:50%;background:var(--dot);
    box-shadow:0 0 0 1px rgba(255,255,255,.12), 0 0 10px 1px var(--dot-glow)}
  .brand{text-transform:lowercase;letter-spacing:.04em;color:var(--text-faint)}
  .ok{--dot:#3ec46d;--dot-glow:rgba(62,196,109,.5)}
  .bad{--dot:#ef5b5b;--dot-glow:rgba(239,91,91,.45)}
</style></head>
<body><main class="card @@TONE@@" role="status">
  <h1>@@TITLE@@</h1>
  <p class="body">@@BODY@@</p>
  <p class="hint">@@HINT@@</p>
  <footer><span class="state"><i aria-hidden="true"></i>@@STATUS@@</span><span class="brand">spotcord</span></footer>
</main></body></html>
)HTML";

    const std::pair<const char*, std::string> replacements[] = {
        {"@@TONE@@", tone}, {"@@TITLE@@", title}, {"@@BODY@@", body},
        {"@@HINT@@", hint}, {"@@STATUS@@", status},
        {"@@DISPLAY_FONT@@", fonts::kDisplayWoff}, {"@@TEXT_FONT@@", fonts::kBodyWoff},
    };

    for (const auto& replacement : replacements)
    {
        const size_t position = page.find(replacement.first);
        if (position != std::string::npos) page.replace(position, std::strlen(replacement.first), replacement.second);
    }
    return page;
}

class CallbackServer {
public:
    ~CallbackServer()
    {
        closeSocket(socket_);
    }

    bool listen(int port, const std::string& path)
    {
        ensureWinsock();
        path_ = path.empty() ? "/callback" : path;

        socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket_ == kInvalidSocket) return false;

        sockaddr_in address = {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<unsigned short>(port));

#ifndef _WIN32
        // the sign-in port may still sit in TIME_WAIT from the previous attempt
        const int reuse = 1;
        setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif

        if (bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        {
            closeSocket(socket_);
            socket_ = kInvalidSocket;
            return false;
        }

        if (::listen(socket_, 4) != 0)
        {
            closeSocket(socket_);
            socket_ = kInvalidSocket;
            return false;
        }

        sockaddr_in bound = {};
#ifdef _WIN32
        int length = sizeof(bound);
#else
        socklen_t length = sizeof(bound);
#endif
        if (getsockname(socket_, reinterpret_cast<sockaddr*>(&bound), &length) != 0) return false;
        port_ = ntohs(bound.sin_port);
        return true;
    }

    int port() const { return port_; }

    bool wait(std::string& query, int timeoutMs)
    {
        const double deadline = nowSeconds() + static_cast<double>(timeoutMs) / 1000.0;

        while (nowSeconds() < deadline)
        {
            if (workers::cancelled()) return false;

            SocketHandle client = kInvalidSocket;
#ifdef _WIN32
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(socket_, &readable);
            timeval timeout = {0, 100000};

            const int ready = select(0, &readable, nullptr, nullptr, &timeout);
            if (ready <= 0) continue;

            client = accept(socket_, nullptr, nullptr);
#else
            // poll() is the portable form of the select() above: the 100 ms
            // slice is what keeps the loop responsive to workers::cancelled()
            pollfd descriptor = {};
            descriptor.fd = socket_;
            descriptor.events = POLLIN;

            const int ready = poll(&descriptor, 1, 100);
            if (ready <= 0) continue;

            client = accept(socket_, nullptr, nullptr);
#endif
            if (client == kInvalidSocket) continue;

            std::string request;
            char buffer[2048];
            while (request.size() < 8192)
            {
                const auto received = recv(client, buffer, sizeof(buffer), 0);
                if (received <= 0) break;
                request.append(buffer, static_cast<size_t>(received));
                if (request.find("\r\n\r\n") != std::string::npos) break;
            }

            std::string target;
            const size_t space = request.find(' ');
            if (space != std::string::npos)
            {
                const size_t end = request.find(' ', space + 1);
                target = request.substr(space + 1, end == std::string::npos ? std::string::npos : end - space - 1);
            }

            std::string requestPath = target;
            std::string requestQuery;
            const size_t question = target.find('?');
            if (question != std::string::npos)
            {
                requestPath = target.substr(0, question);
                requestQuery = target.substr(question + 1);
            }

            const bool matches = requestPath == path_;
            const std::string page = callbackPage(matches && requestQuery.find("error=") == std::string::npos);
            const std::string header = "HTTP/1.1 " + std::string(matches ? "200 OK" : "404 Not Found") +
                                       "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                                       std::to_string(page.size()) + "\r\nConnection: close\r\n\r\n";

            sendAll(client, header);
            sendAll(client, page);
            closeSocket(client);

            if (matches)
            {
                query = requestQuery;
                return true;
            }
        }

        return false;
    }

private:
    SocketHandle socket_ = kInvalidSocket;
    int port_ = 0;
    std::string path_;
};

bool signInSpotify(Config& cfg, std::string& error, App* app)
{
    if (trim(cfg.clientId).empty())
    {
        error = "add your Spotify client id first";
        return false;
    }

    const std::string redirect =
        trim(cfg.redirectUri).empty() ? std::string("http://127.0.0.1:8888/callback") : trim(cfg.redirectUri);

    std::string host;
    std::string path;
    int port = 80;
    if (!parseRedirect(redirect, host, port, path))
    {
        error = "the redirect URI is not a valid URL: " + redirect;
        return false;
    }

    if (host != "127.0.0.1" && host != "localhost" && host != "::1")
    {
        error = "the redirect URI must be a loopback address such as http://127.0.0.1:8888/callback";
        return false;
    }

    const std::string verifier = base64Url(randomBytes(64));
    const std::string challenge = base64Url(sha256(verifier));
    const std::string state = base64Url(randomBytes(16));

    // the redirect URI names the port, so the listener answers on that one port
    // and nothing else; an ephemeral fallback would break Spotify's redirect
    CallbackServer server;
    if (!server.listen(port, path))
    {
        error = "port " + std::to_string(port) + " is busy - free it and sign in again";
        return false;
    }

    const std::string redirectUri = "http://127.0.0.1:" + std::to_string(server.port()) + path;

    const std::string url = std::string(kAuthUrl) +
                            "?client_id=" + urlEncode(trim(cfg.clientId)) +
                            "&response_type=code" +
                            "&redirect_uri=" + urlEncode(redirectUri) +
                            "&scope=" + urlEncode(kScope) +
                            "&state=" + state +
                            "&code_challenge_method=S256" +
                            "&code_challenge=" + challenge;

    if (app != nullptr)
    {
        // the window shows this link so it can be copied if the browser did not open
        std::lock_guard<std::mutex> lock(app->statusMutex);
        app->signInUrl = url;
    }

    openInBrowser(url);

    std::string query;
    if (!server.wait(query, kSignInTimeoutMs))
    {
        error = "no answer from the browser - check that " + redirectUri +
                " is listed under Redirect URIs in your Spotify app";
        return false;
    }

    const std::map<std::string, std::string> parameters = parseQuery(query);

    auto failed = parameters.find("error");
    if (failed != parameters.end() && !failed->second.empty())
    {
        error = "Spotify refused the sign-in (" + failed->second + ")";
        return false;
    }

    auto returnedState = parameters.find("state");
    if (returnedState == parameters.end() || returnedState->second != state)
    {
        error = "the sign-in answer did not match this request, try again";
        return false;
    }

    auto code = parameters.find("code");
    if (code == parameters.end() || code->second.empty())
    {
        error = "Spotify sent no authorization code";
        return false;
    }

    std::string body = "grant_type=authorization_code&code=" + urlEncode(code->second) +
                       "&redirect_uri=" + urlEncode(redirectUri) +
                       "&client_id=" + urlEncode(trim(cfg.clientId)) +
                       "&code_verifier=" + urlEncode(verifier);
    if (!trim(cfg.clientSecret).empty()) body += "&client_secret=" + urlEncode(trim(cfg.clientSecret));

    HttpRequest request;
    request.method = "POST";
    request.url = kTokenUrl;
    request.contentType = "application/x-www-form-urlencoded";
    request.body = body;

    const HttpResponse response = httpSendWithRetry(request);
    if (!response.error.empty())
    {
        error = "Spotify is unreachable (" + response.error + ")";
        return false;
    }

    if (response.status != 200)
    {
        std::string why = describeResponse(response);
        std::string hint;
        if (toLower(why).find("redirect") != std::string::npos)
        {
            hint = " - add " + redirectUri + " to the app's Redirect URIs";
        }
        error = "Spotify refused the token exchange (" + why + ")" + hint;
        return false;
    }

    nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object())
    {
        error = "Spotify sent a token response this app could not read";
        return false;
    }

    auto refresh = doc.find("refresh_token");
    if (refresh == doc.end() || !refresh->is_string() || refresh->get<std::string>().empty())
    {
        error = "Spotify sent no refresh token";
        return false;
    }

    cfg.refreshToken = refresh->get<std::string>();
    saveConfig(cfg);
    logLine("signed in to Spotify, refresh token saved");
    return true;
}

} // namespace

void appSignInSpotify(App& app)
{
    {
        std::lock_guard<std::mutex> lock(app.statusMutex);
        if (app.signInBusy) return;
        app.signInBusy = true;
        app.signInStatus = "waiting for the browser…";
    }

    if (!saveConfig(app.cfg))
    {
        std::lock_guard<std::mutex> lock(app.statusMutex);
        app.signInBusy = false;
        app.signInStatus = "could not save the config";
        return;
    }

    workers::spawn(std::thread([&app]() {
        std::string error;
        const bool ok = signInSpotify(app.cfg, error, &app);

        if (ok) appResetSpotify(app);

        std::lock_guard<std::mutex> lock(app.statusMutex);
        app.signInBusy = false;
        app.signInStatus = ok ? "signed in" : error;
    }));
}

void appVerifyAccounts(App& app)
{
    workers::spawn(std::thread([&app]() {
        std::string discordText = "No token yet";
        if (!trim(app.cfg.discordToken).empty())
        {
            DiscordClient client([&app]() { return app.cfg.discordToken; });
            std::string name;
            std::string problem;
            bool authProblem = false;
            discordText = client.username(name, authProblem, problem) ? "Connected as " + name : problem;
        }

        std::lock_guard<std::mutex> lock(app.statusMutex);
        app.discordAccount = discordText;
    }));
}

} // namespace spotcord
