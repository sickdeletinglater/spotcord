# spotcord

Spotify lyrics in your Discord status.

A small desktop player that reads what Spotify is playing and writes the current lyric line to your Discord status and, if you want, a rich presence card. It runs in the system tray and keeps the window out of the way.

## Features

- Live lyric line in your Discord custom status, with an optional rich presence card
- Status templates, for example `{lyric} | {title}` with `.upper`, `.strip` and other filters
- Synced lyrics from LRCLIB, plus a hand-written lyrics editor for a track
- Censoring, lowercase, punctuation removal and a length limit
- Cover-coloured window: the palette follows the album art
- Discord token import from the Discord client or a browser on the same computer
- Starts with your session, hides in the tray, single instance

## Download

Get the latest Windows build from the [releases page](https://github.com/sickdeletinglater/spotcord/releases). Unzip it and run `spotcord.exe`; keep the `assets` folder next to the exe.

## Build

The desktop app is C++20 with Dear ImGui. One source tree builds for Windows, Linux and macOS; only the window, network, autostart and token import parts differ per platform.

### Windows

Visual Studio 2022 (or newer) with the C++ workload, then:

```bat
cd cpp
build.bat
```

The exe lands in `cpp\build\spotcord.exe`. No CMake needed; `build.bat` calls the compiler directly. If `cmake` is on your PATH it uses the CMake build in `CMakeLists.txt` instead.

### Linux

```sh
sudo apt install build-essential cmake libglfw3-dev libgl1-mesa-dev libcurl4-openssl-dev
cd cpp
./build.sh
```

libcurl must be 7.86 or newer with WebSocket support, because the Discord gateway needs it.

### macOS

```sh
brew install cmake glfw curl pkg-config
cd cpp
./build.sh
```

## Configuration

Settings are saved as `config.json` in the app's data folder:

- Windows: `%APPDATA%\spotcord\config.json`
- Linux: `~/.config/spotcord/config.json`
- macOS: `~/Library/Application Support/spotcord/config.json`

Everything in it can be set from the app. You need a Spotify client id and secret for your own Spotify app, and a Discord token.

## Python version

The `python` folder holds an older Python build of the same idea. It is not needed for the desktop app.

## Notes

- spotcord is not made by or endorsed by Spotify or Discord.
- Automating a user account can break the Discord terms of service. Use your own account at your own risk.
- Your Spotify client secret, refresh token and Discord token are stored in plain text in `config.json` on your computer. Do not share that file.

## License

MIT. See [LICENSE](LICENSE).

Third-party code and assets keep their own licenses:

- Dear ImGui: MIT, see `cpp/third_party/imgui/LICENSE.txt`
- nlohmann/json and stb_image: MIT
- Inter, Outfit and Plus Jakarta Sans fonts: SIL Open Font License

## Contributors

- [sickdeletinglater](https://github.com/sickdeletinglater)
