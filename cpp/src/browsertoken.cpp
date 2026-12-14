#include "browsertoken.h"

// The import reads Chromium's Local Storage and unwraps values with the Windows
// data protection API. Other platforms use browsertoken_posix.cpp instead.
#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>
#include <unordered_set>
#include <vector>

#include "json.hpp"

namespace spotcord {

namespace {

constexpr size_t kMaxFileBytes = 24u * 1024u * 1024u;
constexpr int kMaxDepth = 6;
constexpr size_t kMaxTokenCandidates = 48;
constexpr size_t kMaxSealedBlobs = 16;

// Newer discord builds no longer leave the session token in local storage as
// text. The value is sealed and written as "dQw4w9WgXcQ:<base64>": a v10
// AES-GCM ciphertext (12 byte nonce, payload, 16 byte tag) whose key sits in
// "Local State" under os_crypt.encrypted_key, wrapped by the Windows data
// protection API. Reading the marker is how a sealed store is told apart from
// one that simply has no token in it.
constexpr char kVaultMarker[] = "dQw4w9WgXcQ:";
constexpr size_t kGcmNonceBytes = 12;
constexpr size_t kGcmTagBytes = 16;
constexpr size_t kSealedBase64Limit = 512;

struct Source {
    const char* id;
    const char* label;
    bool client;
    bool roaming;
    const wchar_t* root;
};

// The five desktop builds, then the chromium family and firefox. Order matters:
// the caller only falls back to browsers when no client is installed.
const Source kSources[] = {
    {"discord-stable", "Discord Stable", true, true, L"discord"},
    {"discord-ptb", "Discord PTB", true, true, L"discordptb"},
    {"discord-canary", "Discord Canary", true, true, L"discordcanary"},
    {"discord-developer", "Discord Developer", true, true, L"discorddevelopment"},
    {"discord-phoenix", "Discord Phoenix", true, true, L"discord-phoenix"},
    {"chrome", "Chrome", false, false, L"Google\\Chrome\\User Data"},
    {"edge", "Edge", false, false, L"Microsoft\\Edge\\User Data"},
    {"brave", "Brave", false, false, L"BraveSoftware\\Brave-Browser\\User Data"},
    {"chromium", "Chromium", false, false, L"Chromium\\User Data"},
    {"vivaldi", "Vivaldi", false, false, L"Vivaldi\\User Data"},
    {"yandex", "Yandex", false, false, L"Yandex\\YandexBrowser\\User Data"},
    {"opera", "Opera", false, true, L"Opera Software\\Opera Stable"},
    {"opera-gx", "Opera GX", false, true, L"Opera Software\\Opera GX Stable"},
    {"firefox", "Firefox", false, true, L"Mozilla\\Firefox\\Profiles"},
};

bool tokenChar(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '-' || c == '_';
}

std::wstring envFolder(const wchar_t* name)
{
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return std::wstring();

    std::wstring value(size, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), size);
    if (written == 0) return std::wstring();
    value.resize(written);
    return value;
}

std::wstring joined(const std::wstring& base, const std::wstring& leaf)
{
    if (base.empty()) return leaf;
    return base + L"\\" + leaf;
}

bool directoryExists(const std::wstring& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::vector<std::wstring> listDirectories(const std::wstring& parent)
{
    std::vector<std::wstring> out;
    if (parent.empty()) return out;

    WIN32_FIND_DATAW found = {};
    HANDLE handle = FindFirstFileW((parent + L"\\*").c_str(), &found);
    if (handle == INVALID_HANDLE_VALUE) return out;

    do
    {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;
        out.push_back(joined(parent, found.cFileName));
    } while (FindNextFileW(handle, &found));

    FindClose(handle);
    return out;
}

std::vector<unsigned char> readFile(const std::wstring& path)
{
    std::vector<unsigned char> data;

    // browsers and clients keep their storage open, so the share flags matter
    // as much as the read itself: without them every profile file is locked
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return data;

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart <= 0)
    {
        CloseHandle(handle);
        return data;
    }

    const size_t limit = std::min<size_t>(static_cast<size_t>(size.QuadPart), kMaxFileBytes);
    data.resize(limit);

    DWORD read = 0;
    const bool ok = ReadFile(handle, data.data(), static_cast<DWORD>(limit), &read, nullptr) != 0;
    CloseHandle(handle);

    if (!ok)
    {
        data.clear();
        return data;
    }

    data.resize(read);
    return data;
}

int base64Value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

std::vector<unsigned char> base64Decode(const std::string& text)
{
    std::vector<unsigned char> out;
    out.reserve(text.size() * 3 / 4 + 3);

    std::uint32_t buffer = 0;
    int bits = 0;
    for (unsigned char c : text)
    {
        if (c == '=') break;
        const int value = base64Value(c);
        if (value < 0) continue;

        buffer = (buffer << 6) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((buffer >> bits) & 0xFFu));
        }
    }

    return out;
}

std::string tokenAt(const std::vector<unsigned char>& data, size_t start, size_t& consumed)
{
    size_t first = 0;
    while (start + first < data.size() && tokenChar(data[start + first])) ++first;
    if (first < 20 || first > 32) return std::string();
    if (start + first >= data.size() || data[start + first] != '.') return std::string();

    const size_t secondStart = start + first + 1;
    size_t second = 0;
    while (secondStart + second < data.size() && tokenChar(data[secondStart + second])) ++second;
    if (second < 6 || second > 8) return std::string();
    if (secondStart + second >= data.size() || data[secondStart + second] != '.') return std::string();

    const size_t thirdStart = secondStart + second + 1;
    size_t third = 0;
    while (thirdStart + third < data.size() && tokenChar(data[thirdStart + third])) ++third;
    if (third < 25 || third > 50) return std::string();

    consumed = thirdStart + third - start;
    return std::string(data.begin() + static_cast<std::ptrdiff_t>(start),
                       data.begin() + static_cast<std::ptrdiff_t>(thirdStart + third));
}

void collectTokens(const std::vector<unsigned char>& data, std::vector<std::string>& out,
                   std::unordered_set<std::string>& seen)
{
    size_t index = 0;
    while (index < data.size() && out.size() < kMaxTokenCandidates)
    {
        if (!tokenChar(data[index]))
        {
            ++index;
            continue;
        }
        if (index > 0 && tokenChar(data[index - 1]))
        {
            ++index;
            continue;
        }

        size_t consumed = 0;
        const std::string candidate = tokenAt(data, index, consumed);
        if (candidate.empty())
        {
            ++index;
            continue;
        }

        if (seen.insert(candidate).second) out.push_back(candidate);
        index += consumed;
    }
}

// Every "dQw4w9WgXcQ:<base64>" value in a buffer, decoded to its raw bytes.
std::vector<std::vector<unsigned char>> sealedValues(const std::vector<unsigned char>& data)
{
    std::vector<std::vector<unsigned char>> blobs;

    const auto* marker = reinterpret_cast<const unsigned char*>(kVaultMarker);
    const size_t markerLength = sizeof(kVaultMarker) - 1;

    auto cursor = data.begin();
    while (blobs.size() < kMaxSealedBlobs)
    {
        cursor = std::search(cursor, data.end(), marker, marker + markerLength);
        if (cursor == data.end()) break;

        const size_t start = static_cast<size_t>(cursor - data.begin()) + markerLength;

        // leveldb interleaves NUL bytes with the value, so they come out first
        std::string encoded;
        encoded.reserve(kSealedBase64Limit);
        for (size_t index = start; index < data.size() && encoded.size() < kSealedBase64Limit; ++index)
        {
            const unsigned char byte = data[index];
            if (byte == 0) continue;
            if (base64Value(byte) < 0 && byte != '=') break;
            encoded.push_back(static_cast<char>(byte));
        }

        if (!encoded.empty())
        {
            std::vector<unsigned char> blob = base64Decode(encoded);
            if (!blob.empty()) blobs.push_back(std::move(blob));
        }

        cursor += markerLength;
    }

    return blobs;
}

std::vector<unsigned char> unsealWithDpapi(const std::vector<unsigned char>& wrapped)
{
    std::vector<unsigned char> plain;
    if (wrapped.empty()) return plain;

    DATA_BLOB input = {static_cast<DWORD>(wrapped.size()),
                       const_cast<BYTE*>(wrapped.data())};
    DATA_BLOB output = {};

    if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, 0, &output)) return plain;

    plain.assign(output.pbData, output.pbData + output.cbData);
    LocalFree(output.pbData);
    return plain;
}

// The AES key the storage was sealed with: Local State holds it base64 encoded
// behind a five byte "DPAPI" tag, and the data protection API unwraps the rest
// for the user who owns the profile.
std::vector<unsigned char> storageKey(const std::wstring& root)
{
    const std::vector<unsigned char> state = readFile(joined(root, L"Local State"));
    if (state.empty()) return std::vector<unsigned char>();

    const std::string text(state.begin(), state.end());
    const nlohmann::json doc = nlohmann::json::parse(text, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) return std::vector<unsigned char>();

    const nlohmann::json crypt = doc.value("os_crypt", nlohmann::json::object());
    if (!crypt.is_object()) return std::vector<unsigned char>();

    auto key = crypt.find("encrypted_key");
    if (key == crypt.end() || !key->is_string()) return std::vector<unsigned char>();

    std::vector<unsigned char> wrapped = base64Decode(key->get<std::string>());
    if (wrapped.size() <= 5 || std::string(wrapped.begin(), wrapped.begin() + 5) != "DPAPI")
    {
        return std::vector<unsigned char>();
    }

    wrapped.erase(wrapped.begin(), wrapped.begin() + 5);
    return unsealWithDpapi(wrapped);
}

bool decryptSealed(const std::vector<unsigned char>& key, const std::vector<unsigned char>& blob,
                   std::vector<unsigned char>& plain)
{
    plain.clear();
    if (key.size() != 16 && key.size() != 24 && key.size() != 32) return false;
    if (blob.size() < 3 + kGcmNonceBytes + kGcmTagBytes) return false;

    const std::string prefix(blob.begin(), blob.begin() + 3);
    if (prefix != "v10" && prefix != "v11") return false;

    const unsigned char* nonce = blob.data() + 3;
    const size_t bodyLength = blob.size() - 3 - kGcmNonceBytes;
    const unsigned char* body = blob.data() + 3 + kGcmNonceBytes;
    const size_t cipherLength = bodyLength - kGcmTagBytes;
    const unsigned char* tag = body + cipherLength;

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;

    BCRYPT_KEY_HANDLE handle = nullptr;
    DWORD objectLength = 0;
    DWORD written = 0;
    std::vector<unsigned char> object;

    bool ok = BCryptSetProperty(algorithm, BCRYPT_CHAINING_MODE,
                                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                                sizeof(BCRYPT_CHAIN_MODE_GCM), 0) == 0;
    if (ok)
    {
        ok = BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectLength),
                               sizeof(objectLength), &written, 0) == 0;
    }
    if (ok)
    {
        object.resize(objectLength);
        ok = BCryptGenerateSymmetricKey(algorithm, &handle, object.data(), objectLength,
                                        const_cast<PUCHAR>(key.data()),
                                        static_cast<ULONG>(key.size()), 0) == 0;
    }

    if (ok)
    {
        BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
        BCRYPT_INIT_AUTH_MODE_INFO(info);
        info.pbNonce = const_cast<PUCHAR>(nonce);
        info.cbNonce = static_cast<ULONG>(kGcmNonceBytes);
        info.pbTag = const_cast<PUCHAR>(tag);
        info.cbTag = static_cast<ULONG>(kGcmTagBytes);

        plain.resize(cipherLength);
        ok = BCryptDecrypt(handle, const_cast<PUCHAR>(body), static_cast<ULONG>(cipherLength), &info,
                           nullptr, 0, plain.empty() ? nullptr : plain.data(),
                           static_cast<ULONG>(plain.size()), &written, 0) == 0;

        if (ok)
        {
            plain.resize(written);
        }
        else
        {
            plain.clear();
        }
    }

    if (handle != nullptr) BCryptDestroyKey(handle);
    BCryptCloseAlgorithmProvider(algorithm, 0);

    return ok && !plain.empty();
}

void scanFile(const std::wstring& path, const std::vector<unsigned char>& key,
              std::vector<std::string>& out, std::unordered_set<std::string>& seen, bool& sealed)
{
    if (out.size() >= kMaxTokenCandidates) return;

    const std::vector<unsigned char> data = readFile(path);
    if (data.size() < 64) return;

    collectTokens(data, out, seen);

    const std::vector<std::vector<unsigned char>> blobs = sealedValues(data);
    if (!blobs.empty())
    {
        sealed = true;

        // the saved session is one of those sealed values, not text: open it
        // with the storage key and look for the token in what comes out
        for (const std::vector<unsigned char>& blob : blobs)
        {
            std::vector<unsigned char> plain;
            if (key.empty() || !decryptSealed(key, blob, plain)) continue;
            collectTokens(plain, out, seen);
        }
    }

    // the client and firefox store some values as UTF-16, where every other byte
    // is a zero: compact those before looking again
    size_t zeros = 0;
    for (unsigned char byte : data)
    {
        if (byte == 0) ++zeros;
    }
    if (zeros * 4 < data.size()) return;

    std::vector<unsigned char> compact;
    compact.reserve(data.size());
    for (unsigned char byte : data)
    {
        if (byte != 0) compact.push_back(byte);
    }
    collectTokens(compact, out, seen);
}

bool wantedExtension(const std::wstring& path)
{
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;

    std::wstring extension = path.substr(dot);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return extension == L".log" || extension == L".ldb" || extension == L".sst" ||
           extension == L".sqlite" || extension == L".sqlite-wal";
}

void walk(const std::wstring& directory, int depth, const std::vector<unsigned char>& key,
          std::vector<std::string>& out, std::unordered_set<std::string>& seen, bool& sealed)
{
    if (depth > kMaxDepth || out.size() >= kMaxTokenCandidates) return;

    WIN32_FIND_DATAW found = {};
    HANDLE handle = FindFirstFileW((directory + L"\\*").c_str(), &found);
    if (handle == INVALID_HANDLE_VALUE) return;

    do
    {
        if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;

        const std::wstring path = joined(directory, found.cFileName);
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            walk(path, depth + 1, key, out, seen, sealed);
        }
        else if (wantedExtension(path))
        {
            scanFile(path, key, out, seen, sealed);
        }

        if (out.size() >= kMaxTokenCandidates) break;
    } while (FindNextFileW(handle, &found));

    FindClose(handle);
}

// The folders that actually hold a source's local storage.
std::vector<std::wstring> sourceStorage(const Source& source)
{
    std::vector<std::wstring> folders;

    const std::wstring base = envFolder(source.roaming ? L"APPDATA" : L"LOCALAPPDATA");
    const std::wstring root = joined(base, source.root);
    if (!directoryExists(root)) return folders;

    if (source.client)
    {
        const std::wstring storage = joined(joined(root, L"Local Storage"), L"leveldb");
        if (directoryExists(storage)) folders.push_back(storage);
        return folders;
    }

    if (wcscmp(source.root, L"Mozilla\\Firefox\\Profiles") == 0)
    {
        for (const std::wstring& profile : listDirectories(root))
        {
            if (directoryExists(profile)) folders.push_back(profile);
        }
        return folders;
    }

    if (directoryExists(joined(root, L"Local Storage"))) folders.push_back(joined(root, L"Local Storage"));

    for (const std::wstring& child : listDirectories(root))
    {
        const std::wstring storage = joined(child, L"Local Storage");
        if (directoryExists(storage)) folders.push_back(storage);
    }

    return folders;
}

const Source* findSource(const std::string& id)
{
    for (const Source& source : kSources)
    {
        if (id == source.id) return &source;
    }
    return nullptr;
}

} // namespace

std::vector<TokenSourceInfo> listTokenSources()
{
    std::vector<TokenSourceInfo> found;

    for (const Source& source : kSources)
    {
        if (sourceStorage(source).empty()) continue;

        TokenSourceInfo info;
        info.id = source.id;
        info.label = source.label;
        info.desktopClient = source.client;
        found.push_back(info);
    }

    return found;
}

TokenScan scanTokenSource(const std::string& id)
{
    TokenScan scan;
    const Source* source = findSource(id);
    if (source == nullptr) return scan;

    const std::wstring base = envFolder(source->roaming ? L"APPDATA" : L"LOCALAPPDATA");
    const std::vector<unsigned char> key = storageKey(joined(base, source->root));

    bool sealed = false;
    std::unordered_set<std::string> seen;
    for (const std::wstring& folder : sourceStorage(*source))
    {
        walk(folder, 0, key, scan.tokens, seen, sealed);
        if (scan.tokens.size() >= kMaxTokenCandidates) break;
    }

    // a sealed value that never opened is the honest answer to "no token here"
    scan.encrypted = sealed && scan.tokens.empty();
    return scan;
}

} // namespace spotcord

#endif // _WIN32
