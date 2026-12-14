#include "net.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

#include "json.hpp"

namespace spotcord {

namespace {

constexpr const wchar_t* kUserAgent = L"spotcord/2.1";

bool isUnreserved(unsigned char value)
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') ||
           value == '-' || value == '_' || value == '.' || value == '~';
}

std::wstring httpErrorText(DWORD code)
{
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                            FORMAT_MESSAGE_IGNORE_INSERTS,
                                        nullptr, code, 0, reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::wstring text;
    if (length != 0 && buffer != nullptr)
    {
        text.assign(buffer, length);
        LocalFree(buffer);
        while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) text.pop_back();
    }
    if (text.empty()) text = L"winhttp error " + std::to_wstring(code);
    return text;
}

} // namespace

std::wstring widen(const std::string& text)
{
    if (text.empty()) return std::wstring();
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) return std::wstring();
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::string narrow(const std::wstring& text)
{
    if (text.empty()) return std::string();
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return std::string();
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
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

    const std::wstring wideUrl = widen(request.url);
    URL_COMPONENTS components = {};
    components.dwStructSize = sizeof(components);
    wchar_t hostName[256] = {};
    wchar_t urlPath[4096] = {};
    wchar_t extraInfo[4096] = {};
    components.lpszHostName = hostName;
    components.dwHostNameLength = static_cast<DWORD>(std::size(hostName));
    components.lpszUrlPath = urlPath;
    components.dwUrlPathLength = static_cast<DWORD>(std::size(urlPath));
    components.lpszExtraInfo = extraInfo;
    components.dwExtraInfoLength = static_cast<DWORD>(std::size(extraInfo));

    if (!WinHttpCrackUrl(wideUrl.c_str(), static_cast<DWORD>(wideUrl.size()), 0, &components))
    {
        result.error = "the url could not be parsed";
        return result;
    }

    HINTERNET session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr)
    {
        session = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (session == nullptr)
    {
        result.error = narrow(httpErrorText(GetLastError()));
        return result;
    }

    WinHttpSetTimeouts(session, request.timeoutMs, request.timeoutMs, request.timeoutMs, request.timeoutMs);

    const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    std::wstring object = std::wstring(urlPath) + std::wstring(extraInfo);

    HINTERNET connection = WinHttpConnect(session, hostName, components.nPort, 0);
    if (connection == nullptr)
    {
        result.error = narrow(httpErrorText(GetLastError()));
        WinHttpCloseHandle(session);
        return result;
    }

    const std::wstring method = widen(request.method);
    HINTERNET handle = WinHttpOpenRequest(connection, method.c_str(), object.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (handle == nullptr)
    {
        result.error = narrow(httpErrorText(GetLastError()));
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return result;
    }

    std::wstring headerBlock;
    for (const HttpHeader& header : request.headers)
    {
        headerBlock += widen(header.name) + L": " + widen(header.value) + L"\r\n";
    }
    if (!request.contentType.empty())
    {
        headerBlock += L"Content-Type: " + widen(request.contentType) + L"\r\n";
    }
    if (!request.basicUser.empty() || !request.basicPass.empty())
    {
        const std::string credentials = request.basicUser + ":" + request.basicPass;
        const std::string encoded = base64Encode(reinterpret_cast<const unsigned char*>(credentials.data()), credentials.size());
        headerBlock += L"Authorization: Basic " + widen(encoded) + L"\r\n";
    }
    headerBlock += L"Accept: application/json\r\n";

    WinHttpAddRequestHeaders(handle, headerBlock.c_str(), static_cast<DWORD>(headerBlock.size()),
                             WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

    void* body = request.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(request.body.data());
    const DWORD bodySize = static_cast<DWORD>(request.body.size());

    if (!WinHttpSendRequest(handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, body, bodySize, bodySize, 0))
    {
        result.error = narrow(httpErrorText(GetLastError()));
        WinHttpCloseHandle(handle);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return result;
    }

    if (!WinHttpReceiveResponse(handle, nullptr))
    {
        result.error = narrow(httpErrorText(GetLastError()));
        WinHttpCloseHandle(handle);
        WinHttpCloseHandle(connection);
        WinHttpCloseHandle(session);
        return result;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    WinHttpQueryHeaders(handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    result.status = static_cast<int>(status);

    DWORD retrySize = 0;
    if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_CUSTOM, L"Retry-After", WINHTTP_NO_OUTPUT_BUFFER, &retrySize,
                            WINHTTP_NO_HEADER_INDEX) &&
        retrySize > sizeof(wchar_t))
    {
        std::wstring value(retrySize / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(handle, WINHTTP_QUERY_CUSTOM, L"Retry-After", value.data(), &retrySize,
                                WINHTTP_NO_HEADER_INDEX))
        {
            result.retryAfter = trim(narrow(value));
        }
    }

    std::string bodyText;
    for (;;)
    {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(handle, &available) || available == 0) break;
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(handle, chunk.data(), available, &read) || read == 0) break;
        chunk.resize(read);
        bodyText += chunk;
    }
    result.body = std::move(bodyText);

    WinHttpCloseHandle(handle);
    WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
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
