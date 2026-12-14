// POSIX (Linux / macOS) implementation of net.h on libcurl.
//
// This file is only ever compiled on non-Windows targets: net.cpp keeps the
// WinHTTP path for Windows builds, and CMake picks exactly one of the two.
// Keep the behaviour (timeouts, headers, Retry-After, retry policy) in step with
// net.cpp so the rest of the app cannot tell which one it was linked against.

#if defined(_WIN32)
#error "net_posix.cpp is the libcurl backend and must not be built on Windows; build net.cpp there instead."
#endif

#include "net.h"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"

namespace spotcord {

namespace {

constexpr const char* kUserAgent = "spotcord/2.1";

bool isUnreserved(unsigned char value)
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') ||
           value == '-' || value == '_' || value == '.' || value == '~';
}

void ensureCurl()
{
    static std::once_flag once;
    std::call_once(once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

// Pulls one header line out of curl's header callback and keeps the last
// Retry-After it sees (a redirected response is followed, so the final one wins).
size_t headerLine(char* buffer, size_t size, size_t count, void* user)
{
    const size_t length = size * count;
    if (user == nullptr || length == 0) return length;

    std::string* retryAfter = static_cast<std::string*>(user);
    const std::string line(buffer, length);
    const size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) return length;

    if (toLower(trim(line.substr(0, colon))) == "retry-after")
    {
        *retryAfter = trim(line.substr(colon + 1));
    }
    return length;
}

size_t writeBody(char* data, size_t size, size_t count, void* user)
{
    const size_t length = size * count;
    if (user == nullptr || length == 0) return length;
    static_cast<std::string*>(user)->append(data, length);
    return length;
}

bool decodeUtf8(const std::string& text, std::wstring& out)
{
    out.clear();
    out.reserve(text.size());

    size_t index = 0;
    while (index < text.size())
    {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        char32_t codepoint = 0;
        size_t extra = 0;

        if (lead < 0x80)
        {
            codepoint = lead;
        }
        else if ((lead & 0xE0) == 0xC0)
        {
            codepoint = lead & 0x1Fu;
            extra = 1;
        }
        else if ((lead & 0xF0) == 0xE0)
        {
            codepoint = lead & 0x0Fu;
            extra = 2;
        }
        else if ((lead & 0xF8) == 0xF0)
        {
            codepoint = lead & 0x07u;
            extra = 3;
        }
        else
        {
            return false;
        }

        if (index + extra >= text.size()) return false;

        for (size_t step = 1; step <= extra; ++step)
        {
            const unsigned char next = static_cast<unsigned char>(text[index + step]);
            if ((next & 0xC0) != 0x80) return false;
            codepoint = (codepoint << 6) | (next & 0x3Fu);
        }

        // overlong forms, the UTF-16 surrogate range and anything past the last
        // code point are not characters and are refused rather than guessed at
        if ((extra == 1 && codepoint < 0x80) || (extra == 2 && codepoint < 0x800) ||
            (extra == 3 && codepoint < 0x10000) || codepoint > 0x10FFFF ||
            (codepoint >= 0xD800 && codepoint <= 0xDFFF))
        {
            return false;
        }

        out.push_back(static_cast<wchar_t>(codepoint));
        index += extra + 1;
    }

    return true;
}

bool encodeUtf8(const std::wstring& text, std::string& out)
{
    out.clear();
    out.reserve(text.size());

    for (const wchar_t character : text)
    {
        const char32_t codepoint = static_cast<char32_t>(character);
        if (codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) return false;

        if (codepoint < 0x80)
        {
            out.push_back(static_cast<char>(codepoint));
        }
        else if (codepoint < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
        else if (codepoint < 0x10000)
        {
            out.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
            out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
            out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        }
    }

    return true;
}

} // namespace

std::wstring widen(const std::string& text)
{
    if (text.empty()) return std::wstring();

    std::wstring out;
    if (!decodeUtf8(text, out)) return std::wstring();
    return out;
}

std::string narrow(const std::wstring& text)
{
    if (text.empty()) return std::string();

    std::string out;
    if (!encodeUtf8(text, out)) return std::string();
    return out;
}

std::string trim(const std::string& text)
{
    size_t start = 0;
    size_t end = text.size();
    while (start < end && (text[start] == ' ' || text[start] == '\t' || text[start] == '\r' || text[start] == '\n')) ++start;
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' || text[end - 1] == '\n')) --end;
    return text.substr(start, end - start);
}

std::string toLower(std::string text)
{
    for (char& character : text)
    {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    }
    return text;
}

std::string urlEncode(const std::string& text)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for (unsigned char character : text)
    {
        if (isUnreserved(character))
        {
            out.push_back(static_cast<char>(character));
        }
        else
        {
            out.push_back('%');
            out.push_back(hex[character >> 4]);
            out.push_back(hex[character & 0x0F]);
        }
    }
    return out;
}

std::string base64Encode(const unsigned char* data, size_t size)
{
    static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((size + 2) / 3) * 4);
    size_t index = 0;
    while (index + 2 < size)
    {
        const unsigned int value = (data[index] << 16) | (data[index + 1] << 8) | data[index + 2];
        out.push_back(alphabet[(value >> 18) & 0x3F]);
        out.push_back(alphabet[(value >> 12) & 0x3F]);
        out.push_back(alphabet[(value >> 6) & 0x3F]);
        out.push_back(alphabet[value & 0x3F]);
        index += 3;
    }

    if (index + 1 == size)
    {
        const unsigned int value = data[index] << 16;
        out.push_back(alphabet[(value >> 18) & 0x3F]);
        out.push_back(alphabet[(value >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    }
    else if (index + 2 == size)
    {
        const unsigned int value = (data[index] << 16) | (data[index + 1] << 8);
        out.push_back(alphabet[(value >> 18) & 0x3F]);
        out.push_back(alphabet[(value >> 12) & 0x3F]);
        out.push_back(alphabet[(value >> 6) & 0x3F]);
        out.push_back('=');
    }

    return out;
}

double nowSeconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void sleepMs(int milliseconds)
{
    if (milliseconds <= 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

HttpResponse httpSend(const HttpRequest& request)
{
    HttpResponse result;
    ensureCurl();

    CURL* handle = curl_easy_init();
    if (handle == nullptr)
    {
        result.error = "libcurl could not be initialised";
        return result;
    }

    const std::string userAgent = kUserAgent;
    const std::string credentials = request.basicUser + ":" + request.basicPass;
    const std::string method = request.method.empty() ? std::string("GET") : request.method;

    curl_slist* headers = nullptr;
    for (const HttpHeader& header : request.headers)
    {
        headers = curl_slist_append(headers, (header.name + ": " + header.value).c_str());
    }
    if (!request.contentType.empty())
    {
        headers = curl_slist_append(headers, ("Content-Type: " + request.contentType).c_str());
    }
    headers = curl_slist_append(headers, "Accept: application/json");

    const long timeout = static_cast<long>(std::max(1, request.timeoutMs));

    curl_easy_setopt(handle, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(handle, CURLOPT_USERAGENT, userAgent.c_str());
    // a worker thread must never be interrupted by a SIGPIPE from a dead socket
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, timeout);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, timeout);
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, writeBody);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &result.body);
    curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, headerLine);
    curl_easy_setopt(handle, CURLOPT_HEADERDATA, &result.retryAfter);

    if (!request.basicUser.empty() || !request.basicPass.empty())
    {
        curl_easy_setopt(handle, CURLOPT_USERPWD, credentials.c_str());
    }

    if (method != "GET")
    {
        curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method.c_str());
    }

    if (!request.body.empty())
    {
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, request.body.data());
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
    }

    const CURLcode code = curl_easy_perform(handle);

    if (code != CURLE_OK)
    {
        // a transport failure has no status and no body, exactly like the
        // WinHTTP path, so nothing half-read is handed back to the caller
        result.body.clear();
        result.retryAfter.clear();
        result.status = 0;
        result.error = std::string("network error: ") + curl_easy_strerror(code);
    }
    else
    {
        long status = 0;
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
        result.status = static_cast<int>(status);
        if (result.status == 0)
        {
            result.error = "the server closed the connection without a response";
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(handle);
    return result;
}

HttpResponse httpSendWithRetry(const HttpRequest& request, int attempts, bool retryOn429)
{
    std::string lastError;
    double delay = 1.0;

    for (int attempt = 1; attempt <= attempts; ++attempt)
    {
        HttpResponse response = httpSend(request);

        if (!response.error.empty())
        {
            lastError = response.error;
        }
        else if (response.status == 429 && retryOn429)
        {
            lastError = "rate limited";
            if (attempt < attempts)
            {
                const double wait = std::min(responseRetryAfter(response), 10.0);
                sleepMs(static_cast<int>(wait * 1000.0));
                continue;
            }
        }
        else if (response.status >= 500)
        {
            lastError = "server error " + std::to_string(response.status);
        }
        else
        {
            return response;
        }

        if (attempt < attempts)
        {
            sleepMs(static_cast<int>(delay * 1000.0));
            delay *= 2.0;
        }
    }

    HttpResponse failed;
    failed.error = "request failed: " + (lastError.empty() ? std::string("unknown error") : lastError);
    return failed;
}

std::string describeResponse(const HttpResponse& response)
{
    nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
    if (!doc.is_discarded() && doc.is_object())
    {
        for (const char* key : {"error_description", "message", "error"})
        {
            auto value = doc.find(key);
            if (value != doc.end() && value->is_string())
            {
                const std::string text = value->get<std::string>();
                if (!text.empty()) return text;
            }
        }
    }

    if (!doc.is_discarded() && doc.is_object()) return doc.dump();

    std::string flat = trim(response.body);
    flat.erase(std::remove(flat.begin(), flat.end(), '\r'), flat.end());
    std::replace(flat.begin(), flat.end(), '\n', ' ');
    if (flat.empty()) flat = "no details";
    return flat.size() <= 200 ? flat : flat.substr(0, 200);
}

std::string responseErrorCode(const HttpResponse& response)
{
    nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) return std::string();
    auto value = doc.find("error");
    if (value == doc.end() || !value->is_string()) return std::string();
    return value->get<std::string>();
}

double responseRetryAfter(const HttpResponse& response)
{
    nlohmann::json doc = nlohmann::json::parse(response.body, nullptr, false);
    if (!doc.is_discarded() && doc.is_object())
    {
        auto value = doc.find("retry_after");
        if (value != doc.end() && value->is_number()) return value->get<double>();
    }

    const std::string header = trim(response.retryAfter);
    if (!header.empty())
    {
        try
        {
            return std::stod(header);
        }
        catch (...)
        {
        }
    }

    return 5.0;
}

} // namespace spotcord
