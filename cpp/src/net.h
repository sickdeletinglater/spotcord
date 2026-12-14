#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace spotcord {

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::string body;
    std::string contentType;
    std::vector<HttpHeader> headers;
    std::string basicUser;
    std::string basicPass;
    int timeoutMs = 12000;
};

struct HttpResponse {
    int status = 0;
    std::string body;
    std::string error;
    std::string retryAfter;

    bool ok() const { return error.empty(); }
};

std::wstring widen(const std::string& text);
std::string narrow(const std::wstring& text);
std::string trim(const std::string& text);
std::string toLower(std::string text);
std::string urlEncode(const std::string& text);
std::string base64Encode(const unsigned char* data, size_t size);
double nowSeconds();
void sleepMs(int milliseconds);

HttpResponse httpSend(const HttpRequest& request);
HttpResponse httpSendWithRetry(const HttpRequest& request, int attempts = 3, bool retryOn429 = true);
std::string describeResponse(const HttpResponse& response);
std::string responseErrorCode(const HttpResponse& response);
double responseRetryAfter(const HttpResponse& response);

} // namespace spotcord
