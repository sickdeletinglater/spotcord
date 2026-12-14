// Linux and macOS backend: GLFW for the window, OpenGL 3 for the frame, and
// stb_image in place of WIC. The Windows build keeps main.cpp and Direct3D 11;
// everything above this layer is the same code on all three platforms.
//
// What has no equivalent here, and what happens instead:
//   - the shell tray icon (Windows only): closing the window quits the app
//   - "hide on startup" becomes "start minimised"
//   - the DWM rounded corners and backdrop: a plain, undecorated rectangle

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#else
#include <GL/gl.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

// stb_image ships its own implementation in this one translation unit
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"

#include "app.h"
#include "palette.h"
#include "ui.h"

using spotcord::CoverPalette;
using spotcord::coverPalette;

namespace {

constexpr int kWindowWidth = 850;
constexpr int kWindowHeight = 550;

GLFWwindow* g_window = nullptr;
int g_lockFd = -1;
bool g_running = true;
bool g_dragging = false;
double g_dragCursorX = 0.0;
double g_dragCursorY = 0.0;
int g_dragWindowX = 0;
int g_dragWindowY = 0;

std::string exeDirectory()
{
#if defined(__APPLE__)
    char path[4096] = {};
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0) return std::string(".");
    char resolved[4096] = {};
    if (realpath(path, resolved) == nullptr) return std::string(".");
    std::string file(resolved);
#else
    char path[4096] = {};
    const ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0) return std::string(".");
    std::string file(path, static_cast<size_t>(length));
#endif
    const size_t slash = file.find_last_of('/');
    return slash == std::string::npos ? std::string(".") : file.substr(0, slash);
}

bool readable(const std::string& path)
{
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return false;
    std::fclose(file);
    return true;
}

std::string findAsset(const char* name)
{
    const std::string dir = exeDirectory();
    const std::string candidates[] = {
        dir + "/assets/" + name,
        dir + "/../assets/" + name,
        dir + "/../cpp/assets/" + name,
        std::string("assets/") + name,
        std::string("../cpp/assets/") + name,
        std::string("../../cpp/assets/") + name,
    };

    for (const std::string& candidate : candidates)
    {
        if (readable(candidate)) return candidate;
    }
    return std::string();
}

// One copy only. A second launch finds the lock held and exits quietly rather
// than opening a window that would fight the first one for the Discord session.
bool claimSingleInstance()
{
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    std::string directory = runtime != nullptr && *runtime != '\0' ? runtime : "/tmp";

#if !defined(__APPLE__)
    directory += "/spotcord-" + std::to_string(static_cast<long long>(getuid())) + ".lock";
#else
    directory += "/spotcord.lock";
#endif

    g_lockFd = open(directory.c_str(), O_CREAT | O_RDWR, 0600);
    if (g_lockFd < 0) return true; // no lock file is better than no window
    return flock(g_lockFd, LOCK_EX | LOCK_NB) == 0;
}

void releaseSingleInstance()
{
    if (g_lockFd < 0) return;
    flock(g_lockFd, LOCK_UN);
    close(g_lockFd);
    g_lockFd = -1;
}

void loadFonts()
{
    ImGuiIO& io = ImGui::GetIO();

    static const ImWchar ranges[] = {
        0x0020, 0x00FF,
        0x2010, 0x2015,
        0x2018, 0x201E,
        0x2022, 0x2022,
        0x2026, 0x2026,
        0x2192, 0x2192,
        0x266A, 0x266B,
        0};

    const std::string regular = findAsset("Inter-Regular.ttf");
    const std::string medium = findAsset("Inter-Medium.ttf");
    const std::string semibold = findAsset("Inter-SemiBold.ttf");
    const std::string display = findAsset("Outfit-Bold.ttf");
    const std::string lyric = findAsset("PlusJakartaSans-SemiBold.ttf");
    const std::string lyricSoft = findAsset("PlusJakartaSans-Regular.ttf");

    ImFontConfig config;
    config.OversampleH = 2;
    config.OversampleV = 2;
    config.PixelSnapH = false;

    if (!regular.empty()) spotcord::ui::fontBody = io.Fonts->AddFontFromFileTTF(regular.c_str(), 16.0f, &config, ranges);
    if (!medium.empty()) spotcord::ui::fontSmall = io.Fonts->AddFontFromFileTTF(medium.c_str(), 13.0f, &config, ranges);
    if (!semibold.empty())
    {
        spotcord::ui::fontHeader = io.Fonts->AddFontFromFileTTF(semibold.c_str(), 22.0f, &config, ranges);
        spotcord::ui::fontLabel = io.Fonts->AddFontFromFileTTF(semibold.c_str(), 13.0f, &config, ranges);
    }
    if (!display.empty())
        spotcord::ui::fontDisplay = io.Fonts->AddFontFromFileTTF(display.c_str(), 24.0f, &config, ranges);
    if (!lyric.empty())
        spotcord::ui::fontLyric = io.Fonts->AddFontFromFileTTF(lyric.c_str(), 20.0f, &config, ranges);
    if (!lyricSoft.empty())
        spotcord::ui::fontLyricSmall = io.Fonts->AddFontFromFileTTF(lyricSoft.c_str(), 15.0f, &config, ranges);

    if (spotcord::ui::fontBody == nullptr) spotcord::ui::fontBody = io.Fonts->AddFontDefault();
    if (spotcord::ui::fontSmall == nullptr) spotcord::ui::fontSmall = spotcord::ui::fontBody;
    if (spotcord::ui::fontHeader == nullptr) spotcord::ui::fontHeader = spotcord::ui::fontBody;
    if (spotcord::ui::fontLabel == nullptr) spotcord::ui::fontLabel = spotcord::ui::fontSmall;
    if (spotcord::ui::fontDisplay == nullptr) spotcord::ui::fontDisplay = spotcord::ui::fontHeader;
    if (spotcord::ui::fontLyric == nullptr) spotcord::ui::fontLyric = spotcord::ui::fontHeader;
    if (spotcord::ui::fontLyricSmall == nullptr) spotcord::ui::fontLyricSmall = spotcord::ui::fontBody;

    io.FontDefault = spotcord::ui::fontBody;
}

// Decodes to RGBA and hands the pixels back in the BGRA order the shared
// palette code expects, so the accent colour matches the Windows build.
bool decodeImage(const std::vector<unsigned char>& data, std::vector<unsigned char>& pixels, int& width,
                 int& height)
{
    int channels = 0;
    unsigned char* decoded = stbi_load_from_memory(data.data(), static_cast<int>(data.size()), &width, &height,
                                                   &channels, 4);
    if (decoded == nullptr) return false;
    if (width <= 0 || height <= 0)
    {
        stbi_image_free(decoded);
        return false;
    }

    pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    for (size_t index = 0; index < pixels.size(); index += 4)
    {
        const unsigned char r = decoded[index + 0];
        const unsigned char g = decoded[index + 1];
        const unsigned char b = decoded[index + 2];
        const unsigned char a = decoded[index + 3];
        pixels[index + 0] = b;
        pixels[index + 1] = g;
        pixels[index + 2] = r;
        pixels[index + 3] = a;
    }

    stbi_image_free(decoded);
    return true;
}

ImTextureID uploadTexture(const std::vector<unsigned char>& pixels, int width, int height)
{
    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (texture == 0) return 0;

    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glBindTexture(GL_TEXTURE_2D, 0);

    return static_cast<ImTextureID>(static_cast<ImU64>(texture));
}

void deleteTexture(ImTextureID& handle)
{
    if (handle == 0) return;
    GLuint texture = static_cast<GLuint>(handle);
    glDeleteTextures(1, &texture);
    handle = 0;
}

void releaseArtwork(spotcord::App& app)
{
    deleteTexture(app.artTexture);
    app.artWidth = 0;
    app.artHeight = 0;
    app.artAccent = 0;
    app.artAccentAlt = 0;
    app.artAccentWarm = 0;
    // the CPU side copy has been consumed; free it so a bad image is not decoded every frame
    std::lock_guard<std::mutex> lock(app.artwork.mutex);
    app.artwork.bytes.clear();
}

void refreshArtwork(spotcord::App& app)
{
    const uint64_t version = app.artwork.version.load();
    if (version == app.artVersion) return;
    app.artVersion = version;

    std::vector<unsigned char> data;
    {
        std::lock_guard<std::mutex> lock(app.artwork.mutex);
        data = app.artwork.bytes;
    }

    releaseArtwork(app);
    if (data.empty()) return;

    std::vector<unsigned char> pixels;
    int width = 0;
    int height = 0;
    if (!decodeImage(data, pixels, width, height)) return;

    const ImTextureID texture = uploadTexture(pixels, width, height);
    if (texture == 0) return;

    const CoverPalette palette = coverPalette(pixels, static_cast<unsigned int>(width),
                                              static_cast<unsigned int>(height));
    app.artAccent = palette.primary;
    app.artAccentAlt = palette.secondary;
    app.artAccentWarm = palette.tertiary;
    app.artTexture = texture;
    app.artWidth = width;
    app.artHeight = height;
}

void releaseAvatar(spotcord::App& app)
{
    deleteTexture(app.avatarTexture);
    std::lock_guard<std::mutex> lock(app.avatar.mutex);
    app.avatar.bytes.clear();
}

void refreshAvatar(spotcord::App& app)
{
    const uint64_t version = app.avatar.version.load();
    if (version == app.avatarVersion) return;
    app.avatarVersion = version;

    deleteTexture(app.avatarTexture);

    std::vector<unsigned char> data;
    {
        std::lock_guard<std::mutex> lock(app.avatar.mutex);
        data = app.avatar.bytes;
    }
    if (data.empty()) return;

    std::vector<unsigned char> pixels;
    int width = 0;
    int height = 0;
    if (!decodeImage(data, pixels, width, height)) return;

    app.avatarTexture = uploadTexture(pixels, width, height);
}

void cursorInScreen(double& x, double& y)
{
    double localX = 0.0;
    double localY = 0.0;
    glfwGetCursorPos(g_window, &localX, &localY);
    int windowX = 0;
    int windowY = 0;
    glfwGetWindowPos(g_window, &windowX, &windowY);
    x = static_cast<double>(windowX) + localX;
    y = static_cast<double>(windowY) + localY;
}

// The same drag the Windows build does by hand: the window follows the pointer
// itself, so a press anywhere empty moves it without a title bar.
void updateWindowDrag(bool modal)
{
    if (g_dragging)
    {
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            g_dragging = false;
            return;
        }

        double cursorX = 0.0;
        double cursorY = 0.0;
        cursorInScreen(cursorX, cursorY);
        glfwSetWindowPos(g_window,
                         g_dragWindowX + static_cast<int>(cursorX - g_dragCursorX),
                         g_dragWindowY + static_cast<int>(cursorY - g_dragCursorY));
        return;
    }

    if (modal || !ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsAnyItemHovered()) return;

    g_dragging = true;
    cursorInScreen(g_dragCursorX, g_dragCursorY);
    glfwGetWindowPos(g_window, &g_dragWindowX, &g_dragWindowY);
}

void applyTopMost(bool enabled)
{
    if (g_window == nullptr) return;
    glfwSetWindowAttrib(g_window, GLFW_FLOATING, enabled ? GLFW_TRUE : GLFW_FALSE);
}

} // namespace

namespace spotcord {

void appSetAlwaysOnTop(bool enabled)
{
    applyTopMost(enabled);
}

} // namespace spotcord

int main()
{
    if (!glfwInit())
    {
        std::fprintf(stderr, "spotcord: glfw could not start (no display?)\n");
        return 1;
    }

    if (!claimSingleInstance())
    {
        std::fprintf(stderr, "spotcord: already running\n");
        glfwTerminate();
        return 0;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_SAMPLES, 0);

    g_window = glfwCreateWindow(kWindowWidth, kWindowHeight, "spotcord", nullptr, nullptr);
    if (g_window == nullptr)
    {
        std::fprintf(stderr, "spotcord: could not create an OpenGL 3.2 window\n");
        glfwTerminate();
        return 1;
    }

    glfwSetWindowSizeLimits(g_window, kWindowWidth, kWindowHeight, kWindowWidth, kWindowHeight);

    glfwMakeContextCurrent(g_window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ImGui_ImplGlfw_InitForOpenGL(g_window, true);
    ImGui_ImplOpenGL3_Init("#version 150");

    loadFonts();
    spotcord::ui::init();

    spotcord::App app;
    app.freshInstall = !spotcord::configFileExists();
    spotcord::loadConfig(app.cfg);
    if (app.freshInstall)
    {
        // a new install always walks the wizard, and the flag is written now so
        // closing it midway does not skip the rest on the next launch
        app.cfg.onboarded = false;
        spotcord::saveConfig(app.cfg);
    }
    spotcord::appVerifyAccounts(app);
    spotcord::appStartEngine(app);

    applyTopMost(app.cfg.alwaysOnTop);

    glfwShowWindow(g_window);
    if (app.cfg.startup && app.cfg.hideOnStartup) glfwIconifyWindow(g_window);

    while (g_running && !glfwWindowShouldClose(g_window))
    {
        glfwPollEvents();

        if (glfwGetWindowAttrib(g_window, GLFW_ICONIFIED))
        {
            // minimised: the engine keeps the status live, nothing to paint
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        refreshArtwork(app);
        refreshAvatar(app);

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        const spotcord::ui::Frame frame = spotcord::ui::draw(app);

        updateWindowDrag(frame.modal);

        ImGui::Render();

        int displayWidth = 0;
        int displayHeight = 0;
        glfwGetFramebufferSize(g_window, &displayWidth, &displayHeight);
        glViewport(0, 0, displayWidth, displayHeight);
        // opaque, like the Windows swapchain: a transparent clear leaves black
        // fringing wherever the window is not painted
        glClearColor(11.0f / 255.0f, 10.0f / 255.0f, 14.0f / 255.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(g_window);

        if (frame.minimize) glfwIconifyWindow(g_window);
        if (frame.close) g_running = false;
    }

    spotcord::appStopEngine(app);

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    releaseArtwork(app);
    releaseAvatar(app);

    glfwDestroyWindow(g_window);
    glfwTerminate();
    g_window = nullptr;
    releaseSingleInstance();
    return 0;
}
