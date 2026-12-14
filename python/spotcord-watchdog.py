"""spotcord watchdog - a silent helper that blanks the discord status.

spotcord starts this with its own process id. It waits for that process to end,
by any means (quit, crash, end task, kill -9), then wipes the custom status and
exits. no window, no console, nothing on screen.
"""

from __future__ import annotations

import ctypes
import json
import os
import sys
import time
from pathlib import Path
from typing import Optional

import requests

APP_NAME = "spotcord"
DISCORD_API = "https://discord.com/api/v10"
WAIT_TIMEOUT_MS = 0xFFFFFFFF  # infinite, from the win32 api


def _data_dir() -> Path:
    """the folder spotcord keeps its config in, on this platform."""
    if sys.platform == "win32":
        base = os.environ.get("APPDATA")
        root = Path(base) if base else Path.home() / "AppData" / "Roaming"
    elif sys.platform == "darwin":
        root = Path.home() / "Library" / "Application Support"
    else:
        base = os.environ.get("XDG_CONFIG_HOME")
        root = Path(base) if base else Path.home() / ".config"
    return root / APP_NAME


CONFIG_PATH = _data_dir() / "config.json"
LOG_PATH = _data_dir() / f"{APP_NAME}-watchdog.log"


def _start_log() -> None:
    """begin a fresh, tiny log so the last run is easy to read."""
    try:
        LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
        LOG_PATH.write_text("", encoding="utf-8")
    except OSError:
        pass


def _log(message: str) -> None:
    """write one line, and never fail because of it."""
    try:
        with open(LOG_PATH, "a", encoding="utf-8") as handle:
            handle.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')} {message}\n")
    except OSError:
        pass


def _wait_for_exit(pid: int) -> None:
    """block until that process is gone, no matter how it ended."""
    if sys.platform == "win32":
        # a process handle stays valid after the process dies, so this is exact
        handle = ctypes.windll.kernel32.OpenProcess(0x00100000, False, pid)
        if not handle:
            return
        try:
            ctypes.windll.kernel32.WaitForSingleObject(handle, WAIT_TIMEOUT_MS)
        finally:
            ctypes.windll.kernel32.CloseHandle(handle)
        return

    while True:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        except PermissionError:
            pass  # alive, just not ours to signal
        time.sleep(0.5)


def _token() -> str:
    """read the saved discord token, quietly."""
    try:
        raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return ""
    if not isinstance(raw, dict):
        return ""
    return str((raw.get("discord") or {}).get("user_token") or "")


def _clear_status() -> bool:
    """blank the custom status, retrying a couple of times."""
    token = _token()
    if not token:
        _log("no discord token saved, nothing to clear")
        return False
    for attempt in range(3):
        try:
            reply = requests.patch(
                f"{DISCORD_API}/users/@me/settings",
                headers={"Authorization": token, "Content-Type": "application/json"},
                json={"custom_status": {"text": ""}},
                timeout=10,
            )
            if reply.status_code in (200, 204):
                return True
            _log(f"discord said {reply.status_code}")
        except Exception as exc:  # a dying helper must not raise
            _log(f"request failed: {exc}")
        time.sleep(2)
    return False


def main(argv: Optional[list] = None) -> int:
    """watch the given process id, then clear the status and quit."""
    args = sys.argv[1:] if argv is None else argv
    if not args:
        return 0  # started by hand with nothing to watch
    try:
        pid = int(args[0])
    except ValueError:
        return 0

    _start_log()
    _log(f"watching pid {pid}")
    _wait_for_exit(pid)
    _log("spotcord closed")
    cleared = _clear_status()
    _log("status cleared" if cleared else "could not clear the status")
    return 0


if __name__ == "__main__":
    sys.exit(main())
