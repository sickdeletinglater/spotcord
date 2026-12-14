"""
    spotcord --setup     configure, then sign in to Spotify in the browser
    spotcord --login     sign in again when the token expires (6 months)
    spotcord --check     verify the credentials
    spotcord             run with the live panel
    spotcord --hidden    run in the background (tray icon only)
    spotcord --debug     log how each lyric line lands in time
"""

from __future__ import annotations

import argparse
import base64
import bisect
import copy
import hashlib
import json
import logging
import os
import re
import secrets
import shutil
import signal
import string
import subprocess
import sys
import threading
import time
import traceback
import webbrowser
from collections import OrderedDict
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Dict, List, Optional, Tuple
from urllib.parse import parse_qs, urlencode, urlparse, urlunsplit

import requests

__version__ = "2.0"
APP_NAME = "spotcord"
USER_AGENT = f"{APP_NAME}/{__version__}"

FROZEN = bool(getattr(sys, "frozen", False))


def _config_dir() -> Path:
    """Where this platform keeps app data: appdata, library or xdg."""
    if sys.platform == "win32":
        base = os.getenv("APPDATA") or str(Path.home() / "AppData" / "Roaming")
    elif sys.platform == "darwin":
        base = str(Path.home() / "Library" / "Application Support")
    else:
        base = os.getenv("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(base) / APP_NAME


CONFIG_DIR = _config_dir()
CONFIG_PATH = CONFIG_DIR / "config.json"
LOG_PATH = CONFIG_DIR / f"{APP_NAME}.log"
TIMING_LOG = CONFIG_DIR / f"{APP_NAME}-timing.log"


def _beside_app(name: str) -> Path:
    """A file next to the program itself, where older versions kept things."""
    if FROZEN:
        return Path(sys.executable).resolve().parent / name
    return Path(__file__).resolve().parent / name


def _launcher() -> str:
    """How this app is started again: its exe name, or python and its file."""
    if FROZEN:
        return Path(sys.executable).name
    return f"python {Path(sys.argv[0]).name}"


def _launch_command(*args: str) -> List[str]:
    """The full command that starts this app with some flags."""
    if FROZEN:
        return [sys.executable, *args]
    return [_pythonw(), str(Path(__file__).resolve()), *args]

WATCHDOG_NAME = "spotcord-watchdog.exe" if sys.platform == "win32" else "spotcord-watchdog"
# where the helper is downloaded from when the app data folder does not have it
WATCHDOG_URL = "https://api.alo.ne/file/vkwyfy"
# the checksum of the helper above, so a swapped file on the host cannot run
WATCHDOG_SHA256 = "c33685f90a80d98c3271ea2062630961903abe26fe8c8b50d6ef00ff6d2d9702"

DISCORD_API = "https://discord.com/api/v10"
SPOTIFY_API = "https://api.spotify.com/v1"
SPOTIFY_TOKEN_URL = "https://accounts.spotify.com/api/token"
LRCLIB_URL = "https://lrclib.net/api/get"
LRCLIB_SEARCH_URL = "https://lrclib.net/api/search"
SPOTIFY_AUTH_URL = "https://accounts.spotify.com/authorize"
SCOPES = "user-read-currently-playing user-read-playback-state user-read-email"
DEFAULT_REDIRECT = "http://127.0.0.1:8888/callback"
DASHBOARD_URL = "https://developer.spotify.com/dashboard"
DISCORD_WEB_URL = "https://discord.com/app"
TIMEOUT = 10
MAX_LOG_BYTES = 512 * 1024
# the fastest spotcord pushes a status; discord throttles these per account and
# rejects anything quicker, so the real pace settles above this on its own.
STATUS_GAP_FLOOR = 2.0
LYRIC_HOLD_SECONDS = 3.0 
LYRIC_MAX_SECONDS = 8.0 

log = logging.getLogger(APP_NAME)

DEFAULT_CONFIG: Dict[str, Dict[str, object]] = {
    "spotify": {
        "client_id": "",
        "client_secret": "",
        "refresh_token": "",
        "redirect_uri": DEFAULT_REDIRECT,
    },
    "discord": {"user_token": ""},
    "lyrics": {
        "lowercase": True,
        "strip_punctuation": True,
        "max_length": 128,
        "censor": "none",
    },
    "behavior": {"poll_interval": 5, "clear_when_paused": True, "lyric_offset_ms": 0},
    "ui": {"accent_color": "#5b7cfa"},
    "startup": {"enabled": False},
    "watchdog": {"url": ""},
}


# --------------------------------------------------------------------------- errors


class SpotcordError(Exception):
    """anything that went wrong in a way the user can act on."""


class NetworkError(SpotcordError):
    """a request failed after retries"""


class SpotifyError(SpotcordError):
    """spotify is unreachable or rejected the credentials"""


class SpotifyAuthError(SpotifyError):
    """the stored refresh token is unusable; a new browser sign-in is required"""


class SpotifyConfigError(SpotifyError):
    """the client id or secret is wrong; setup has to run again"""


class DiscordError(SpotcordError):
    """discord is unreachable or rejected the token"""


class DiscordAuthError(DiscordError):
    """the saved discord token was rejected; a new one is needed"""


# --------------------------------------------------------------------------- config


def _merge(defaults: Dict[str, object], values: Dict[str, object]) -> Dict[str, object]:
    """overlay user values on the defaults, keeping unknown keys and filling gaps."""
    merged: Dict[str, object] = dict(defaults)
    for key, value in values.items():
        base = merged.get(key)
        if isinstance(base, dict) and isinstance(value, dict):
            merged[key] = _merge(base, value)
        else:
            merged[key] = value
    return merged


def _default_copy() -> dict:
    return copy.deepcopy(DEFAULT_CONFIG)


def _adopt_old_config() -> None:
    """Copy a config left beside the program into the app data folder once."""
    if CONFIG_PATH.exists():
        return
    old = _beside_app("config.json")
    if not old.exists() or old.resolve() == CONFIG_PATH.resolve():
        return
    try:
        CONFIG_DIR.mkdir(parents=True, exist_ok=True)
        shutil.copy2(old, CONFIG_PATH)
    except OSError as exc:
        log.warning("could not move the old config: %s", exc)
        return
    log.info("moved the config to %s", CONFIG_PATH)
    try:  # leave one config behind, not two
        old.replace(old.with_name(f"{old.name}.migrated"))
    except OSError:
        pass


def load_config() -> dict:
    """read config.json, creating it with defaults when missing"""
    _adopt_old_config()
    if not CONFIG_PATH.exists():
        save_config(DEFAULT_CONFIG)
        log.info("created a default config at %s", CONFIG_PATH)
        return _default_copy()

    try:
        raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
    except OSError as exc:
        raise SpotcordError(f"cannot read {CONFIG_PATH}: {exc}") from exc
    except ValueError as exc:
        backup = CONFIG_PATH.with_suffix(".broken.json")
        try:
            CONFIG_PATH.replace(backup)
        except OSError:
            backup = CONFIG_PATH
        log.error(
            "%s is not valid JSON (%s). starting from defaults, old file kept at %s",
            CONFIG_PATH,
            exc,
            backup,
        )
        save_config(DEFAULT_CONFIG)
        return _default_copy()

    if not isinstance(raw, dict):
        raise SpotcordError(f"{CONFIG_PATH} must contain a JSON object")

    return _merge(_default_copy(), raw)


def save_config(cfg: dict) -> None:
    """write config.json atomically so a crash cannot leave it half written."""
    try:
        CONFIG_PATH.parent.mkdir(parents=True, exist_ok=True)
        tmp = CONFIG_PATH.with_suffix(".tmp")
        tmp.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
        tmp.replace(CONFIG_PATH)
    except OSError as exc:
        raise SpotcordError(f"cannot write {CONFIG_PATH}: {exc}") from exc


# --------------------------------------------------------------------------- http


def _describe(resp: requests.Response) -> str:
    """best effort one-line reason from an API response"""
    try:
        payload = resp.json()
    except ValueError:
        return (resp.text or "").strip()[:200] or resp.reason or "no details"
    if isinstance(payload, dict):
        for key in ("error_description", "message", "error"):
            value = payload.get(key)
            if value:
                return str(value)[:200]
    return str(payload)[:200]


def _error_code(resp: requests.Response) -> str:
    """the machine readable error field of a response, if it has one."""
    try:
        payload = resp.json()
    except ValueError:
        return ""
    if isinstance(payload, dict):
        return str(payload.get("error") or "")
    return ""


def _retry_after(resp: requests.Response) -> float:
    try:
        return float(resp.json().get("retry_after", 5))
    except (ValueError, AttributeError, TypeError):
        try:
            return float(resp.headers.get("Retry-After", 5))
        except (TypeError, ValueError):
            return 5.0


def request(
    method: str,
    url: str,
    *,
    attempts: int = 3,
    retry_on_429: bool = True,
    **kwargs,
) -> requests.Response:
    """requests.request with retries for timeouts, 5xx and 429. never raises for 4xx.

    retry_on_429 false hands the 429 itself back, for callers that would rather
    skip a push than sit out the pause.
    """
    kwargs.setdefault("timeout", TIMEOUT)
    kwargs.setdefault("headers", {}).setdefault("User-Agent", USER_AGENT)

    delay = 1.0
    last_error: Optional[str] = None

    for attempt in range(1, attempts + 1):
        try:
            resp = requests.request(method, url, **kwargs)
        except requests.RequestException as exc:
            last_error = str(exc) or exc.__class__.__name__
            log.debug("%s %s failed (attempt %d): %s", method, url, attempt, last_error)
        else:
            if resp.status_code == 429:
                if not retry_on_429:
                    return resp
                wait = min(_retry_after(resp), 10.0)
                last_error = f"rate limited by {url} ({wait:.0f}s)"
                log.debug("%s: %s", method, last_error)
                if attempt < attempts:
                    time.sleep(wait)
                    continue
            elif resp.status_code >= 500:
                last_error = f"{url} returned {resp.status_code}"
                log.debug("%s (attempt %d)", last_error, attempt)
            else:
                return resp

        if attempt < attempts:
            time.sleep(delay)
            delay *= 2

    raise NetworkError(f"{method} {url} failed: {last_error}")


# --------------------------------------------------------------------------- spotify


class Spotify:
    api = SPOTIFY_API
    token_url = SPOTIFY_TOKEN_URL

    def __init__(self, cfg: dict):
        self._cfg = cfg
        self._token: Optional[str] = None
        self._expires = 0.0
        self._read_credentials()

    def _read_credentials(self) -> None:
        section = self._cfg.get("spotify") or {}
        self.client_id = str(section.get("client_id") or "").strip()
        self.client_secret = str(section.get("client_secret") or "").strip()
        self.refresh_token = str(section.get("refresh_token") or "").strip()

    @property
    def configured(self) -> bool:
        return bool(self.client_id and self.client_secret and self.refresh_token)

    def access_token(self, force: bool = False) -> str:
        if not self.configured:
            raise SpotifyError("missing client_id, client_secret or refresh_token")
        if self._token and not force and time.time() < self._expires:
            return self._token

        resp = request(
            "POST",
            self.token_url,
            data={"grant_type": "refresh_token", "refresh_token": self.refresh_token},
            auth=(self.client_id, self.client_secret),
        )
        if resp.status_code != 200:
            if resp.status_code == 400 and _error_code(resp) == "invalid_grant":
                raise SpotifyAuthError(
                    "the saved refresh token has expired or been revoked "
                    "(spotify refresh tokens last 6 months)"
                )
            if _error_code(resp) == "invalid_client":
                raise SpotifyConfigError(
                    "spotify rejected the client id or secret - run setup again"
                )
            raise SpotifyError(
                f"token refresh failed ({resp.status_code}): {_describe(resp)}"
            )

        try:
            payload = resp.json()
            token = payload["access_token"]
            expires_in = int(payload.get("expires_in", 3600))
        except (ValueError, KeyError, TypeError) as exc:
            raise SpotifyError(f"unexpected token response: {exc}") from exc

        self._token = token
        self._expires = time.time() + expires_in - 300
        if payload.get("refresh_token"):
            self._remember_refresh_token(str(payload["refresh_token"]))
        return token

    def _remember_refresh_token(self, token: str) -> None:
        if not token or token == self.refresh_token:
            return
        self.refresh_token = token
        self._cfg.setdefault("spotify", {})["refresh_token"] = token
        try:
            save_config(self._cfg)
            log.info("spotify: stored the renewed refresh token")
        except SpotcordError as exc:
            log.warning("spotify: could not save the new refresh token: %s", exc)

    def reset(self) -> None:
        """re-read the credentials and drop the cached access token after a new sign-in"""
        self._read_credentials()
        self._token = None
        self._expires = 0.0

    def _get(self, path: str) -> requests.Response:
        url = f"{self.api}{path}"
        resp = request("GET", url, headers={"Authorization": f"Bearer {self.access_token()}"})
        if resp.status_code == 401:
            resp = request(
                "GET", url, headers={"Authorization": f"Bearer {self.access_token(force=True)}"}
            )
        return resp

    def user(self) -> str:
        resp = self._get("/me")
        if resp.status_code != 200:
            raise SpotifyError(f"/me failed ({resp.status_code}): {_describe(resp)}")
        try:
            return resp.json().get("display_name") or "unknown"
        except (ValueError, AttributeError) as exc:
            raise SpotifyError(f"unexpected /me response: {exc}") from exc

    def current_track(self) -> Optional[dict]:
        """the playing track, or None when nothing is playing."""
        resp = self._get("/me/player/currently-playing")
        if resp.status_code == 204 or not resp.content:
            return None
        if resp.status_code != 200:
            raise SpotifyError(f"currently-playing failed ({resp.status_code}): {_describe(resp)}")

        try:
            data = resp.json()
        except ValueError as exc:
            raise SpotifyError(f"unexpected player response: {exc}") from exc

        item = (data or {}).get("item")
        if not data or not data.get("is_playing") or not item:
            return None

        artists = item.get("artists") or [{}]
        return {
            "title": item.get("name") or "unknown",
            "artist": artists[0].get("name") or "unknown",
            "duration_ms": int(item.get("duration_ms") or 0),
            "progress_ms": int(data.get("progress_ms") or 0),
        }


# --------------------------------------------------------------------------- sign in


_CALLBACK_PAGE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="theme-color" content="#8e8e8e">
<title>{title} · spotcord</title>
<style>
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0;
    min-height: 100vh;
    min-height: 100svh;
    display: grid;
    place-items: center;
    padding: 24px;
    background: #1f1f1f;
    color: #f2f2f2;
    font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", "SF Pro Display",
      "Segoe UI Variable Text", "Segoe UI", "Helvetica Neue", Arial, sans-serif;
    font-size: 16px;
    line-height: 1.5;
    letter-spacing: -.011em;
    -webkit-font-smoothing: antialiased;
  }}
  .card {{
    position: relative;
    width: min(420px, 100%);
    padding: 30px 28px 20px;
    background: #2e2e2e;
    border: 1px solid #3a3a3a;
    border-radius: 12px;
    box-shadow:
      0 18px 40px -14px rgba(0, 0, 0, .45),
      0 2px 6px rgba(0, 0, 0, .16);
  }}

  .card::before {{
    content: "";
    position: absolute;
    top: 0;
    left: 16px;
    right: 16px;
    height: 1px;
    background: linear-gradient(90deg, transparent, rgba(255, 255, 255, .45), transparent);
  }}
  h1 {{
    margin: 0 0 10px;
    font-size: 24px;
    font-weight: 600;
    line-height: 1.25;
    letter-spacing: -.02em;
    color: #f7f7f7;
  }}
  p {{ margin: 0; }}
  .body {{ color: #d9d9d9; }}
  .hint {{ margin-top: 10px; font-size: 14px; color: #9e9e9e; }}
  footer {{
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 12px;
    margin-top: 22px;
    padding-top: 13px;
    border-top: 1px solid #3b3b3b;
    font-size: 13px;
    color: #9e9e9e;
  }}
  .state {{ display: inline-flex; align-items: center; gap: 8px; }}
  .state i {{
    width: 7px;
    height: 7px;
    border-radius: 50%;
    background: var(--dot);
  }}
  .ok {{ --dot: #3ec46d; }}
  .bad {{ --dot: #ef5b5b; }}
</style>
</head>
<body>
  <main class="card {tone}" role="status">
    <h1>{title}</h1>
    <p class="body">{body}</p>
    <p class="hint">{hint}</p>
    <footer>
      <span class="state"><i aria-hidden="true"></i>{status}</span>
      <span>spotcord</span>
    </footer>
  </main>
</body>
</html>
"""


def _callback_page(ok: bool) -> bytes:
    """the page shown in the browser after Spotify redirects back."""
    if ok:
        fields = {
            "tone": "ok",
            "title": "You're signed in",
            "body": (
                "spotcord can read the track you're playing and put its current "
                "line on your Discord status."
            ),
            "hint": "Close this tab. The status follows the music on its own.",
            "status": "Connected to Spotify",
        }
    else:
        fields = {
            "tone": "bad",
            "title": "Sign-in cancelled",
            "body": "Spotify didn't finish the authorisation, so nothing was saved.",
            "hint": "Run --login again in the terminal.",
            "status": "Not connected",
        }
    return _CALLBACK_PAGE.format(**fields).encode()


class CallbackServer:
    """local loopback server that catches the OAuth redirect exactly once."""

    def __init__(self, port: int, path: str):
        self._path = path or "/callback"
        self._ready = threading.Event()
        self.query: Dict[str, List[str]] = {}
        server = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802 - http.server naming
                parsed = urlparse(self.path)
                if parsed.path != server._path:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                server.query = query = parse_qs(parsed.query)
                body = _callback_page("error" not in query)
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                server._ready.set()

            def log_message(self, *args):  # keep the terminal readable
                pass

        self._server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
        self.port = int(self._server.server_address[1])
        self._thread = threading.Thread(
            target=self._server.serve_forever, kwargs={"poll_interval": 0.2}, daemon=True
        )

    def start(self) -> "CallbackServer":
        self._thread.start()
        return self

    def wait(self, timeout: float) -> Dict[str, List[str]]:
        if not self._ready.wait(timeout):
            raise TimeoutError("no redirect arrived")
        return self.query

    def stop(self) -> None:
        for close in (self._server.shutdown, self._server.server_close):
            try:
                close()
            except Exception:
                pass


def _redirect_with_port(redirect: str, port: int) -> str:
    parts = urlparse(redirect)
    host = parts.hostname or "127.0.0.1"
    host = f"[{host}]" if ":" in host else host
    return urlunsplit(("http", f"{host}:{port}", parts.path or "/callback", "", ""))


def _open_browser(url: str) -> bool:
    try:
        return bool(webbrowser.open(url))
    except Exception:
        return False


def spotify_login(cfg: dict, timeout: float = 180.0, on_url=None) -> None:
    """sign in through the browser and store the refresh token in config.json."""
    section = cfg.setdefault("spotify", {})
    client_id = str(section.get("client_id") or "").strip()
    client_secret = str(section.get("client_secret") or "").strip()
    if not client_id:
        raise SpotifyError(
            "a client_id is required first - add one at "
            "https://developer.spotify.com/dashboard"
        )

    redirect = str(section.get("redirect_uri") or DEFAULT_REDIRECT)
    parts = urlparse(redirect)
    if parts.hostname not in ("127.0.0.1", "::1"):
        raise SpotifyError(
            f"redirect_uri must be a loopback address such as {DEFAULT_REDIRECT}"
        )

    try:
        preferred_port = parts.port or 8888
    except ValueError:
        raise SpotifyError(f"redirect_uri has an invalid port: {redirect}") from None

    verifier = secrets.token_urlsafe(64)
    challenge = (
        base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest())
        .decode()
        .rstrip("=")
    )
    state = secrets.token_urlsafe(16)

    try:
        server = CallbackServer(preferred_port, parts.path or "/callback")
    except OSError:
        # port already taken (another copy running?). any loopback port is accepted
        # when the dashboard entry has no port number.
        server = CallbackServer(0, parts.path or "/callback")
    server.start()

    try:
        redirect_uri = _redirect_with_port(redirect, server.port)
        url = f"{SPOTIFY_AUTH_URL}?" + urlencode(
            {
                "client_id": client_id,
                "response_type": "code",
                "redirect_uri": redirect_uri,
                "scope": SCOPES,
                "state": state,
                "code_challenge_method": "S256",
                "code_challenge": challenge,
            }
        )

        print(f"\n  waiting up to {int(timeout)}s for the Spotify sign-in")
        print(f"  {url}\n")
        if on_url:
            on_url(url)
        if not _open_browser(url):
            print("  (could not open a browser - open the link above yourself)")

        try:
            params = server.wait(timeout)
        except TimeoutError:
            raise SpotifyError(
                "timed out waiting for the browser sign-in - check that "
                f"{redirect_uri} is listed under Redirect URIs in the Spotify app "
                f"settings, then run: {_launcher()} --login"
            ) from None
    finally:
        server.stop()

    if params.get("error"):
        raise SpotifyError(f"Spotify rejected the sign-in: {params['error'][0]}")
    if (params.get("state") or [""])[0] != state:
        raise SpotifyError("the sign-in response did not match this request, try again")
    code = (params.get("code") or [""])[0]
    if not code:
        raise SpotifyError("Spotify did not return an authorization code")

    form = {
        "grant_type": "authorization_code",
        "code": code,
        "redirect_uri": redirect_uri,
        "client_id": client_id,
        "code_verifier": verifier,
    }
    if client_secret:
        form["client_secret"] = client_secret

    resp = request("POST", SPOTIFY_TOKEN_URL, data=form)
    if resp.status_code != 200:
        hint = ""
        if "redirect" in _describe(resp).lower():
            hint = (
                f"\n  add {redirect_uri} to the app's Redirect URIs, or set"
                f" spotify.redirect_uri to {redirect_uri} in {CONFIG_PATH.name}"
            )
        raise SpotifyError(
            f"token exchange failed ({resp.status_code}): {_describe(resp)}{hint}"
        )

    try:
        refresh_token = resp.json()["refresh_token"]
    except (ValueError, KeyError, TypeError) as exc:
        raise SpotifyError(f"Spotify did not return a refresh token: {exc}") from exc

    section["refresh_token"] = refresh_token
    try:
        save_config(cfg)
    except SpotcordError as exc:
        raise SpotifyError(f"signed in but could not save the token: {exc}") from exc
    print(f"  signed in - refresh token saved to {CONFIG_PATH}")


# --------------------------------------------------------------------------- discord


class Discord:
    """sets the custom status on the account that owns the token."""

    def __init__(self, token: str):
        self.token = (token or "").strip()
        self._cool_until = 0.0  # discord asked for a pause until this moment
        self._limit_warned = False
        # discord allows only a few status writes a minute, so pushes are paced:
        # the gap grows on a 429 and creeps back down while they go through.
        self._gap = 5.0  # starts gentle, then settles on whatever discord allows
        self._last_push = 0.0

    @property
    def configured(self) -> bool:
        return bool(self.token)

    def _headers(self) -> Dict[str, str]:
        if not self.token:
            raise DiscordError("missing user_token")
        return {"Authorization": self.token, "Content-Type": "application/json"}

    def username(self) -> str:
        resp = request("GET", f"{DISCORD_API}/users/@me", headers=self._headers())
        if resp.status_code in (401, 403):
            raise DiscordAuthError(
                f"the saved discord token was rejected ({resp.status_code}) - set it again"
            )
        if resp.status_code != 200:
            raise DiscordError(f"users/@me failed ({resp.status_code}): {_describe(resp)}")
        try:
            payload = resp.json()
        except ValueError as exc:
            raise DiscordError(f"unexpected users/@me response: {exc}") from exc
        return payload.get("global_name") or payload.get("username") or "unknown"

    def set_status(self, text: str) -> bool:
        """update the custom status. returns True when Discord accepted it.

        a 429 is never waited out here: one retry would stall the lyric loop for
        the whole pause, so the caller simply tries again on the next line.
        """
        now = time.monotonic()
        if now < self._cool_until:
            return False  # discord asked for a pause, so spend no request on it
        if now - self._last_push < self._gap:
            return False  # staying inside the pace keeps discord from penalising us
        self._last_push = now
        try:
            headers = self._headers()
            resp = request(
                "PATCH",
                f"{DISCORD_API}/users/@me/settings",
                headers=headers,
                json={"custom_status": {"text": text}},
                attempts=1,
                retry_on_429=False,
            )
        except SpotcordError as exc:
            log.warning("discord: %s", exc)
            return False

        if resp.status_code == 429:
            # discord limits status changes per account, far below one per line
            wait = min(_retry_after(resp), 120.0)
            self._cool_until = time.monotonic() + wait
            self._gap = min(60.0, max(self._gap * 2.0, wait))
            if not self._limit_warned:
                self._limit_warned = True
                log.warning(
                    "discord: rate limited, so the status changes as fast as discord "
                    "allows (pausing %.0fs, not retrying)",
                    wait,
                )
            else:
                log.debug("discord: rate limited again, pausing %.0fs", wait)
            return False

        if resp.status_code in (200, 204):
            self._limit_warned = False
            self._gap = max(STATUS_GAP_FLOOR, self._gap * 0.85)
            return True
        log.warning("discord: status update failed (%s): %s", resp.status_code, _describe(resp))
        return False


# --------------------------------------------------------------------------- lyrics

_LRC_TAG = re.compile(r"\[(\d{1,3}):(\d{1,2})(?:[.:](\d{1,3}))?\]")
_INLINE_TAG = re.compile(r"<\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?>")


def parse_lrc(text: str) -> List[Tuple[int, str]]:
    """turn an LRC document into a sorted list of (milliseconds, line)."""
    lines: List[Tuple[int, str]] = []
    for raw in text.splitlines():
        stamps = list(_LRC_TAG.finditer(raw))
        if not stamps:
            continue
        content = _INLINE_TAG.sub("", raw[stamps[-1].end():]).strip()
        if not content:
            continue
        for match in stamps:
            minutes, seconds, fraction = match.group(1), match.group(2), match.group(3) or "0"
            millis = int(minutes) * 60_000 + int(seconds) * 1_000 + int(fraction.ljust(3, "0")[:3])
            lines.append((millis, content))
    lines.sort(key=lambda entry: entry[0])
    return lines


def line_with_time(lines: List[Tuple[int, str]], progress_ms: int) -> Tuple[str, int]:
    """get the lyric line playing at progress_ms and the timestamp it starts at."""
    if not lines:
        return "", 0
    index = bisect.bisect_right([millis for millis, _ in lines], progress_ms) - 1
    if index < 0:
        return "", 0
    millis, text = lines[index]
    return text, millis


def pace_plain_lyrics(plain: str, duration_ms: int) -> List[Tuple[int, str]]:
    """spread untimed lyrics across the track so they never freeze on line one.

    LRCLIB has plenty of tracks with only plain lyrics. There is no real timing
    to follow, so each line gets an equal share of the track instead of the
    first line being pinned there from the intro to the outro.
    """
    lines = [line.strip() for line in (plain or "").splitlines() if line.strip()]
    if not lines:
        return []
    total = int(duration_ms or 0)
    if total <= 0:
        total = len(lines) * 5000  # no duration: about one line every 5s
    span = total / len(lines)
    return [(int(index * span), text) for index, text in enumerate(lines)]


def _search_lyrics(track: dict) -> Optional[dict]:
    """fuzzy LRCLIB lookup for when the exact one misses.

    /api/get rejects a track whose duration is a second or two off, which is
    common for remasters, edits and single versions, so fall back to a search
    and keep the closest length that actually has synced lyrics.
    """
    params = {"artist_name": track["artist"], "track_name": track["title"]}
    try:
        resp = request("GET", LRCLIB_SEARCH_URL, params=params)
    except SpotcordError as exc:
        log.warning("lyrics: %s", exc)
        return None
    if resp.status_code != 200:
        return None

    try:
        results = resp.json()
    except ValueError:
        return None
    if not isinstance(results, list):
        return None

    target = int(track.get("duration_ms") or 0) / 1000
    best: Optional[dict] = None
    best_gap = 0.0
    for item in results:
        if not isinstance(item, dict) or not item.get("syncedLyrics"):
            continue
        try:
            gap = abs(float(item.get("duration") or 0) - target)
        except (TypeError, ValueError):
            gap = 999.0
        if best is None or gap < best_gap:
            best, best_gap = item, gap

    # more than a few seconds off means a different recording
    if best is None or best_gap > 8:
        return None
    return best


def fetch_lyrics(track: dict) -> Optional[dict]:
    """look the track up on LRCLIB.

    returns {'synced': [...], 'plain': str} - both empty when LRCLIB was reached
    and has nothing - or None when the lookup itself failed, so callers can tell
    "this song has no lyrics" from "your wifi is slow".
    """
    params = {
        "artist_name": track["artist"],
        "track_name": track["title"],
        "duration": int(track.get("duration_ms", 0) / 1000),
    }
    try:
        resp = request("GET", LRCLIB_URL, params=params)
    except SpotcordError as exc:
        log.warning("lyrics: %s", exc)
        return None

    if resp.status_code == 404:
        payload = _search_lyrics(track)
        if payload is None:
            return {"synced": [], "plain": ""}
    elif resp.status_code != 200:
        log.warning("lyrics: lrclib returned %s", resp.status_code)
        return None
    else:
        try:
            payload = resp.json()
        except ValueError:
            log.warning("lyrics: lrclib returned invalid JSON")
            return None

    return {
        "synced": parse_lrc(payload.get("syncedLyrics") or ""),
        "plain": payload.get("plainLyrics") or "",
    }


class Lyrics:
    """lyric lookups with a small cache so each track is fetched once."""

    def __init__(self, max_tracks: int = 32):
        self._cache: "OrderedDict[tuple, Optional[dict]]" = OrderedDict()
        self._max = max_tracks

    def _lookup(self, track: dict) -> Optional[dict]:
        key = (
            track["title"].lower(),
            track["artist"].lower(),
            int(track.get("duration_ms", 0) // 2000),
        )
        if key in self._cache:
            self._cache.move_to_end(key)
            return self._cache[key]

        data = fetch_lyrics(track)
        self._cache[key] = data
        while len(self._cache) > self._max:
            self._cache.popitem(last=False)
        return data

    def missing(self, track: dict) -> bool:
        """return True when LRCLIB was reached and has no lyrics for this track."""
        try:
            data = self._lookup(track)
        except SpotcordError:
            return False
        return data is not None and not data["synced"] and not data["plain"]

    def lines(self, track: dict) -> List[Tuple[int, str]]:
        """the lyric timeline for a track, cached.

        a track with only plain lyrics gets them paced over the track length,
        so every track keeps moving instead of showing line one all song.
        """
        try:
            data = self._lookup(track)
        except SpotcordError as exc:
            log.warning("lyrics: %s", exc)
            return []

        if not data:
            return []
        if data["synced"]:
            return data["synced"]
        return pace_plain_lyrics(data["plain"] or "", int(track.get("duration_ms") or 0))


_PUNCTUATION = string.punctuation + "„“”‘’…–—«»"
_NO_PUNCTUATION = str.maketrans("", "", _PUNCTUATION)

# what the censor setting can be; the settings screen cycles through them in order
CENSOR_MODES = ("none", "swears", "slurs", "both")

_SWEAR_RE = re.compile(
    r"\b(?:"
    r"fuck(?:s|ed|er|ers|ing|in)?|motherfuck\w*|clusterfuck\w*|"
    r"shit(?:s|ty|ted|ting|head|heads|show|shows)?|(?:bull|horse|dip|dog|ape)shit|"
    r"bitch(?:es|y|ing|ass)?|cunt(?:s)?|"
    r"dick(?:s|head|heads|ish|hole|holes)?|cock(?:s|sucker|suckers|head|heads)?|"
    r"puss(?:y|ies)|"
    r"ass(?:hole|holes|hat|hats|wipe|wipes|clown|clowns)?|"
    r"bastard(?:s)?|damn(?:ed|s|ing)?|crap(?:s|py|piest|ping|ped)?|"
    r"piss(?:ed|es|ing)?|wank(?:er|ers|ing)?|twat(?:s)?|"
    r"whore(?:s|ing)?|slut(?:s|ty)?|bollocks|bugger(?:s|ing|ed)?|"
    r"arse(?:hole|holes|s)?|douche(?:bag|bags|s)?|prick(?:s)?|"
    r"rape(?:s|d|ing)?|rapist(?:s)?"
    r")\b",
    re.IGNORECASE,
)

_SLUR_RE = re.compile(
    r"\b(?:"
    r"fag\w*|nigg\w*|retard(?:ed|s|ation|ing)?|"
    r"trann(?:y|ies)|dyke(?:s)?|kike(?:s)?|"
    r"spic(?:s)?|chink(?:s)?|wetback(?:s)?|gook(?:s)?|paki(?:s)?|"
    r"coon(?:s)?|beaner(?:s)?|raghead(?:s)?|towelhead(?:s)?|"
    r"homo(?:s)?|cripple(?:d|s)?|midget(?:s)?|spaz(?:z|zes|zed|zing)?"
    r")\b",
    re.IGNORECASE,
)


def _mask_word(match: "re.Match[str]") -> str:
    """keep the first letter so the line still reads, star the rest."""
    word = match.group(0)
    return word[:1] + "*" * (len(word) - 1)


def censor_lyric(text: str, mode: str) -> str:
    """mask the chosen kinds of words: none, swears, slurs or both."""
    mode = str(mode or "none").strip().lower()
    if mode in ("swears", "both"):
        text = _SWEAR_RE.sub(_mask_word, text)
    if mode in ("slurs", "both"):
        text = _SLUR_RE.sub(_mask_word, text)
    return text


def process_lyric(text: str, cfg: dict) -> str:
    """apply the lyrics settings from the config to one line."""
    if not text:
        return ""

    settings = cfg.get("lyrics") or {}

    if settings.get("strip_punctuation", True):
        text = text.translate(_NO_PUNCTUATION)
    text = re.sub(r"\s+", " ", text).strip()

    if settings.get("lowercase", True):
        text = text.lower()

    text = censor_lyric(text, str(settings.get("censor") or "none"))

    try:
        max_length = int(settings.get("max_length", 128))
    except (TypeError, ValueError):
        max_length = 128
    return text[: max(1, max_length)]


def truncate_display(text: str, limit: int = 40) -> str:
    if len(text) <= limit:
        return text
    return text[: limit - 1] + "…"


# --------------------------------------------------------------------------- console ui

_BANNER_GLYPHS = {
    "S": ["  ____", " / ___|", " \\___ \\", "  ___) |", " |____/"],
    "P": [" ____", "|  _ \\", "| |_) |", "|  __/", "|_|"],
    "O": ["  ___", " / _ \\", "| | | |", "| |_| |", " \\___/"],
    "T": [" _____", "|_   _|", "  | |", "  | |", "  |_|"],
    "C": ["  ____", " / ___|", "| |", "| |___", " \\____|"],
    "R": [" ____", "|  _ \\", "| |_) |", "|  _ <", "|_| \\_\\"],
    "D": [" ____", "|  _ \\", "| | | |", "| |_| |", "|____/"],
}


def ascii_banner(word: str = "SPOTCORD") -> str:
    rows = [""] * 5
    for letter in word.upper():
        glyph = _BANNER_GLYPHS.get(letter, ["", "", "", "", ""])
        width = max([len(line) for line in glyph] + [1]) + 1
        for index, line in enumerate(glyph):
            rows[index] += line.ljust(width)
    return "\n".join(row.rstrip() for row in rows)


BANNER = ascii_banner()
BANNER_WIDTH = max(len(line) for line in BANNER.splitlines())


def _clock(ms: float) -> str:
    seconds = max(0, int(ms) // 1000)
    return f"{seconds // 60}:{seconds % 60:02d}"


def _rich_panel(
    state: dict,
    accent: str,
    width: int,
    compact: bool,
    glyphs: Tuple[str, str, str] = ("━", "─", "—"),
):
    bar_filled, bar_empty, empty_mark = glyphs
    from rich import box
    from rich.panel import Panel
    from rich.text import Text

    title = str(state.get("title") or "").strip()
    artist = str(state.get("artist") or "").strip()
    lyric = str(state.get("lyric") or "").strip()
    note = str(state.get("note") or "").strip()
    user = str(state.get("user") or "").strip()
    elapsed = float(state.get("elapsed") or 0)
    duration = float(state.get("duration") or 0)

    rows: List[Text] = []
    if not compact:
        rows.append(Text(BANNER, style=f"bold {accent}"))
        rows.append(Text(""))

    if title:
        rows.append(Text(title[:width], style="bold white"))
    else:
        rows.append(Text("spotcord", style=f"bold {accent}"))
    if artist:
        rows.append(Text(artist[:width], style="dim"))

    rows.append(Text(""))
    rows.append(
        Text(
            (lyric or note or empty_mark)[:width],
            style=f"italic {accent}" if lyric else "dim",
        )
    )
    rows.append(Text(""))

    ratio = 0.0 if duration <= 0 else max(0.0, min(1.0, elapsed / duration))
    played = int(round(width * ratio))
    bar = Text()
    bar.append(bar_filled * played, style=accent)
    bar.append(bar_empty * (width - played), style="grey37")
    rows.append(bar)

    clock = f"{_clock(elapsed)} / {_clock(duration)}" if duration else _clock(elapsed)
    footer = Text(clock, style="dim")
    room = width - len(clock) - len(user) - 2
    if user and room >= 2:
        footer.append(" " * room)
        footer.append(user[: width - len(clock) - 2], style=f"dim {accent}")
    rows.append(footer)

    return Panel(
        Text("\n").join(rows),
        border_style=f"dim {accent}",
        subtitle=f"{APP_NAME} v{__version__}   esc settings   ctrl+c to stop",
        subtitle_align="right",
        box=box.ROUNDED,
        padding=(1, 3),
    )


class TUI:
    def __init__(self, accent: str = "cyan"):
        self.accent = accent
        self._live = None
        self._rich = False
        self._closed = threading.Event()
        self._state = {
            "user": "loading…",
            "title": "",
            "artist": "",
            "lyric": "",
            "note": "",
            "progress": 0,
            "duration": 0,
        }
        self._anchor: Optional[Tuple[float, float]] = None
        self._width = BANNER_WIDTH
        self._compact = False
        self._glyphs = ("━", "─", "—")
        self._lock = threading.Lock()

    @property
    def width(self) -> int:
        return self._width

    def start(self) -> None:
        try:
            from rich.console import Console
            from rich.live import Live
        except ImportError:
            log.info("rich not installed - using plain output")
            return

        console = Console()
        unicode_ok = "utf" in (console.encoding or "").lower()
        self._glyphs = ("━", "─", "—") if unicode_ok else ("=", "-", "-")
        self._compact = console.width - 8 < BANNER_WIDTH
        self._width = BANNER_WIDTH if not self._compact else max(24, console.width - 10)
        self._rich = True
        self._closed = threading.Event()
        self._live = Live(self._render(), console=console, refresh_per_second=4, screen=True)
        self._live.start()
        threading.Thread(target=self._tick, name="tui", daemon=True).start()

    def _tick(self) -> None:
        live = self._live
        while live is not None and not self._closed.wait(0.25):
            if self._live is not live:  # stopped and restarted by someone else
                return
            try:
                live.update(self._render())
            except Exception:
                return

    def _snapshot(self) -> dict:
        with self._lock:
            state = dict(self._state)
            anchor = self._anchor

        progress = float(state.get("progress") or 0)
        duration = float(state.get("duration") or 0)
        if anchor:
            base, at = anchor
            progress = base + (time.monotonic() - at) * 1000.0
        if duration:
            progress = min(progress, duration)
        state["elapsed"] = max(0.0, progress)
        return state

    def _render(self):
        return _rich_panel(
            self._snapshot(), self.accent, self._width, self._compact, self._glyphs
        )

    def update(self, **fields) -> None:
        with self._lock:
            changed = {key: value for key, value in fields.items() if self._state.get(key) != value}
            self._state.update(changed)
            if "progress" in fields:
                self._anchor = (float(fields["progress"]), time.monotonic())

        if not changed:
            return
        if self._live:
            self._live.update(self._render())
        elif not self._rich and ("title" in changed or "lyric" in changed):
            state = dict(self._state)
            line = " — ".join(part for part in (state["title"], state["lyric"]) if part)
            print(line, flush=True)

    def stop(self) -> None:
        self._closed.set()
        live, self._live = self._live, None
        if live:
            try:
                live.stop()
            except Exception:  # tearing down a broken terminal should not crash shutdown
                pass


# --------------------------------------------------------------------------- keys


def _clear_screen() -> None:
    """Wipe the terminal so a menu is never left printed twice."""
    try:
        if sys.stdout and sys.stdout.isatty():
            sys.stdout.write("\033[2J\033[H")
            sys.stdout.flush()
    except Exception:
        pass


def _read_key() -> str:
    """One keypress, with no Enter needed."""
    if sys.platform == "win32":
        import msvcrt

        key = msvcrt.getwch()
        return "\x1b" if key == "\x03" else key

    import termios
    import tty

    handle = sys.stdin.fileno()
    saved = termios.tcgetattr(handle)
    try:
        tty.setcbreak(handle)
        return sys.stdin.read(1)
    finally:
        termios.tcsetattr(handle, termios.TCSADRAIN, saved)


def _flush_keys() -> None:
    """Throw away keys pressed while a menu was open."""
    if sys.platform == "win32":
        import msvcrt

        while msvcrt.kbhit():
            msvcrt.getwch()
        return
    try:
        import termios

        termios.tcflush(sys.stdin.fileno(), termios.TCIFLUSH)
    except Exception:
        pass


class KeyWatcher:
    """Watch for esc for the whole run, leaving the terminal usable between keys."""

    def __init__(self, on_escape):
        self._on_escape = on_escape
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def start(self) -> bool:
        if self._thread and self._thread.is_alive():
            return True
        if not (sys.stdin and sys.stdin.isatty()):
            return False
        try:
            if sys.platform == "win32":
                import msvcrt  # noqa: F401
            else:
                import termios  # noqa: F401
        except ImportError:
            return False
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name="keys", daemon=True)
        self._thread.start()
        return True

    def stop(self) -> None:
        self._stop.set()

    def _run(self) -> None:
        """Keep one thread for the whole run, so menus can open again and again."""
        if sys.platform == "win32":
            import msvcrt

            while not self._stop.is_set():
                if not msvcrt.kbhit():
                    self._stop.wait(0.05)
                    continue
                if msvcrt.getwch() == "\x1b":
                    self._on_escape()
                    _flush_keys()
            return

        import select
        import termios
        import tty

        handle = sys.stdin.fileno()
        saved = termios.tcgetattr(handle)
        try:
            tty.setcbreak(handle)
            while not self._stop.is_set():
                ready, _, _ = select.select([sys.stdin], [], [], 0.05)
                if not ready:
                    continue
                if sys.stdin.read(1) == "\x1b":
                    self._on_escape()
                    _flush_keys()
        finally:
            termios.tcsetattr(handle, termios.TCSADRAIN, saved)


def _text(label: str, current: str) -> str:
    """Ask for a value; blank keeps what is there."""
    try:
        return input(f"{label} [{current}]: ").strip()
    except (EOFError, KeyboardInterrupt, RuntimeError):
        print()
        return ""


def _number(label: str, current: int, low: int, high: int) -> Optional[int]:
    """Ask for a number, clamped to a range."""
    raw = _text(label, str(current))
    if not raw:
        return None
    try:
        value = int(raw)
    except ValueError:
        print(f"  that is not a number - keeping {current}")
        return None
    return max(low, min(high, value))


def _is_hex(value: str) -> bool:
    """True for a hex colour, with or without the leading hash."""
    text = str(value or "").strip().lstrip("#")
    return len(text) in (3, 6) and all(char in "0123456789abcdefABCDEF" for char in text)


def _colour(value: str) -> str:
    """Add the missing hash to a hex colour, leaving names like cyan alone."""
    text = str(value or "").strip()
    if _is_hex(text):
        return "#" + text.lstrip("#").lower()
    return text


def _settings_view(cfg: dict, live: dict) -> None:
    """Draw the settings screen in the same style as the panel."""
    lyrics = cfg.get("lyrics") or {}
    accent = _colour(str((cfg.get("ui") or {}).get("accent_color") or "#5b7cfa"))
    rows = [
        ("1", "poll interval", f"{live['poll']}s"),
        ("2", "lyric offset", f"{live['offset']:+d}ms"),
        ("3", "clear when paused", "yes" if live["clear"] else "no"),
        ("4", "accent colour", accent),
        ("5", "lowercase lyrics", "yes" if lyrics.get("lowercase", True) else "no"),
        ("6", "strip punctuation", "yes" if lyrics.get("strip_punctuation", True) else "no"),
        ("7", "longest lyric line", str(lyrics.get("max_length", 128))),
        ("8", "censor words", str(lyrics.get("censor") or "none").lower()),
    ]
    try:
        from rich import box
        from rich.console import Console
        from rich.panel import Panel
        from rich.table import Table
        from rich.text import Text
    except ImportError:
        print(f"\n  {APP_NAME} settings")
        for key, label, value in rows:
            print(f"  {key}  {label:<20} {value}")
        print("  1-8 change   s save   q back")
        return

    table = Table.grid(padding=(0, 2))
    table.add_column(style="dim", justify="right", no_wrap=True)
    table.add_column(style="bold white")
    table.add_column(justify="right")
    for key, label, value in rows:
        style = accent if label == "accent colour" else "white"
        table.add_row(key, label, Text(value, style=style))

    hints = Text()
    hints.append("1-8", style=f"bold {accent}")
    hints.append(" change   ")
    hints.append("s", style=f"bold {accent}")
    hints.append(" save   ")
    hints.append("q", style=f"bold {accent}")
    hints.append(" back")

    Console().print(
        Panel(
            table,
            title=f"{APP_NAME} settings",
            subtitle=hints,
            box=box.ROUNDED,
            border_style=f"dim {accent}",
            padding=(1, 3),
        )
    )


def settings(cfg: dict, live: dict) -> bool:
    """Edit the config from inside the app: one keypress picks an option."""
    while True:
        _clear_screen()
        _settings_view(cfg, live)
        key = _read_key().lower()

        if key in ("q", "\x1b"):
            return False
        if key == "s":
            saved = _save(cfg)
            print(f"\n  saved to {CONFIG_PATH}" if saved else "\n  could not save the config")
            return saved

        behavior = cfg.setdefault("behavior", {})
        lyrics = cfg.setdefault("lyrics", {})
        ui = cfg.setdefault("ui", {})

        if key == "1":
            value = _number("  new poll interval in seconds", live["poll"], 2, 60)
            if value is not None:
                live["poll"] = value
                behavior["poll_interval"] = value
        elif key == "2":
            value = _number("  new lyric offset in ms", live["offset"], -5000, 5000)
            if value is not None:
                live["offset"] = value
                behavior["lyric_offset_ms"] = value
        elif key == "3":
            live["clear"] = not live["clear"]
            behavior["clear_when_paused"] = live["clear"]
        elif key == "4":
            accent = _colour(str(ui.get("accent_color") or "#5b7cfa"))
            value = _text("  new accent colour (hex, # optional)", accent)
            if value:
                if _is_hex(value):
                    ui["accent_color"] = _colour(value)
                    live["accent"] = _colour(value)
                else:
                    print("  that is not a hex colour like #5b7cfa")
        elif key == "5":
            lyrics["lowercase"] = not bool(lyrics.get("lowercase", True))
        elif key == "6":
            lyrics["strip_punctuation"] = not bool(lyrics.get("strip_punctuation", True))
        elif key == "7":
            current = int(lyrics.get("max_length", 128) or 128)
            value = _number("  new longest lyric line", current, 8, 200)
            if value is not None:
                lyrics["max_length"] = value
        elif key == "8":
            current = str(lyrics.get("censor") or "none").strip().lower()
            index = CENSOR_MODES.index(current) if current in CENSOR_MODES else 0
            lyrics["censor"] = CENSOR_MODES[(index + 1) % len(CENSOR_MODES)]


# --------------------------------------------------------------------------- tray


class Tray:
    def __init__(self, on_show=None, on_quit=None, main_thread: bool = False):
        self._on_show = on_show
        self._on_quit = on_quit
        self._main_thread = main_thread
        self._icon = None

    def start(self) -> bool:
        """start the icon in a worker thread; a main thread tray is run_blocking."""
        if self._main_thread:
            return True
        try:
            import pystray
        except ImportError:
            log.info("tray disabled - install pystray and Pillow for a tray icon")
            return False

        thread = threading.Thread(target=self._run, args=(pystray,), name="tray", daemon=True)
        thread.start()
        return True

    def _make_image(self):
        from PIL import Image, ImageDraw

        image = Image.new("RGB", (64, 64), color=(0, 0, 0))
        draw = ImageDraw.Draw(image)
        draw.ellipse([8, 8, 56, 56], fill=(88, 101, 242))
        draw.ellipse([24, 24, 40, 40], fill=(0, 0, 0))
        return image

    def _make_icon(self, pystray):
        return pystray.Icon(
            APP_NAME,
            self._make_image(),
            f"{APP_NAME} v{__version__}",
            menu=pystray.Menu(
                pystray.MenuItem("Show", self._show, default=True),
                pystray.MenuItem("Quit", self._quit),
            ),
        )

    def _run(self, pystray) -> None:
        try:
            self._icon = self._make_icon(pystray)
            self._icon.run()
        except Exception as exc:  # a broken tray must not take the app down
            log.warning("tray failed to start: %s", exc)

    def run_blocking(self) -> bool:
        """run the icon loop on the calling thread: cocoa only shows one from main."""
        try:
            import pystray
        except ImportError:
            log.info("tray disabled - install pystray and Pillow for a tray icon")
            return False
        try:
            self._icon = self._make_icon(pystray)
            self._icon.run()
            return True
        except Exception as exc:  # a broken tray must not take the app down
            log.warning("tray failed to start: %s", exc)
            return False

    def _show(self, icon=None, item=None) -> None:
        if self._on_show:
            self._on_show()

    def _quit(self, icon=None, item=None) -> None:
        if self._on_quit:
            self._on_quit()
        self.stop()

    def stop(self) -> None:
        if self._icon:
            try:
                self._icon.stop()
            except Exception:
                pass


# --------------------------------------------------------------------------- startup


def startup_dir() -> Optional[Path]:
    """where this platform keeps its login entries."""
    if sys.platform == "win32":
        appdata = os.getenv("APPDATA")
        if not appdata:
            return None
        return (
            Path(appdata)
            / "Microsoft"
            / "Windows"
            / "Start Menu"
            / "Programs"
            / "Startup"
        )
    if sys.platform == "darwin":
        return Path.home() / "Library" / "LaunchAgents"
    base = os.getenv("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(base) / "autostart"


def _pythonw() -> str:
    """prefer pythonw.exe on windows so the startup entry has no console window."""
    exe = Path(sys.executable)
    if sys.platform == "win32" and exe.name.lower() == "python.exe":
        candidate = exe.with_name("pythonw.exe")
        if candidate.exists():
            return str(candidate)
    return str(exe)


def _startup_path() -> Optional[Path]:
    """the login entry file for this platform, or None when there is no home."""
    folder = startup_dir()
    if folder is None:
        return None
    name = {
        "win32": f"{APP_NAME}.bat",
        "darwin": f"com.{APP_NAME}.agent.plist",
    }.get(sys.platform, f"{APP_NAME}.desktop")
    return folder / name


def _startup_contents() -> str:
    """the login entry body for this platform."""
    command = _launch_command("--hidden")
    if sys.platform == "win32":
        quoted = " ".join(f'"{part}"' for part in command)
        return f'@echo off\nstart "" {quoted}\n'
    if sys.platform == "darwin":
        def escape(value: str) -> str:
            return value.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")

        arguments = "\n".join(f"    <string>{escape(part)}</string>" for part in command)
        return (
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
            '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
            '<plist version="1.0">\n'
            "<dict>\n"
            "  <key>Label</key>\n"
            f"  <string>com.{APP_NAME}.agent</string>\n"
            "  <key>ProgramArguments</key>\n"
            "  <array>\n"
            f"{arguments}\n"
            "  </array>\n"
            "  <key>RunAtLoad</key>\n"
            "  <true/>\n"
            "  <key>KeepAlive</key>\n"
            "  <false/>\n"
            "</dict>\n"
            "</plist>\n"
        )

    quoted = " ".join(f'"{part}"' for part in command)
    return (
        "[Desktop Entry]\n"
        "Type=Application\n"
        f"Name={APP_NAME}\n"
        "Comment=Your current Spotify lyric as your Discord status\n"
        f"Exec={quoted}\n"
        "Terminal=false\n"
        "X-GNOME-Autostart-enabled=true\n"
    )


def install_startup() -> bool:
    """add a login entry for this platform."""
    path = _startup_path()
    if path is None:
        log.error("no login folder found on this system")
        return False
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(_startup_contents(), encoding="utf-8")
        return True
    except OSError as exc:
        log.error("could not write the startup entry: %s", exc)
        return False


def remove_startup() -> bool:
    """delete the login entry for this platform."""
    path = _startup_path()
    if path is None:
        log.error("no login folder found on this system")
        return False
    try:
        if path.exists():
            path.unlink()
        return True
    except OSError as exc:
        log.error("could not remove the startup entry: %s", exc)
        return False


# --------------------------------------------------------------------------- loop


def run(
    cfg: dict,
    hidden: bool = False,
    debug: bool = False,
    stop: Optional[threading.Event] = None,
    tray: Optional[Tray] = None,
) -> int:
    spotify = Spotify(cfg)
    discord = Discord((cfg.get("discord") or {}).get("user_token", ""))
    lyrics = Lyrics()

    if not spotify.configured:
        if spotify.client_id:
            log.error("Spotify is not signed in yet - run: %s --login", APP_NAME)
        else:
            log.error("Spotify is not configured yet - run: %s --setup", APP_NAME)
        return 2
    if not discord.configured:
        log.error("Discord is not configured yet - run: %s --setup", APP_NAME)
        return 2

    behavior = cfg.get("behavior") or {}
    try:
        poll = max(2, int(behavior.get("poll_interval", 5)))
    except (TypeError, ValueError):
        poll = 5
    clear_when_idle = bool(behavior.get("clear_when_paused", True))
    try:
        offset_ms = int(behavior.get("lyric_offset_ms", 0) or 0)
    except (TypeError, ValueError):
        offset_ms = 0
    # the settings menu edits this while the loop runs
    live = {"poll": poll, "offset": offset_ms, "clear": clear_when_idle}

    if hidden and sys.platform == "win32":
        try:
            import win32con
            import win32gui

            hwnd = win32gui.GetConsoleWindow()
            if hwnd:
                win32gui.ShowWindow(hwnd, win32con.SW_HIDE)
        except Exception:
            pass

    if stop is None:
        stop = threading.Event()
    if tray is None:
        tray = Tray(
            on_show=lambda: log.info("still running (pid %s)", os.getpid()),
            on_quit=stop.set,
        )

    accent = _colour(str((cfg.get("ui") or {}).get("accent_color") or "#5b7cfa"))
    tui: Optional[TUI] = None if hidden else TUI(accent)
    if tui:
        tui.start()

    try:
        discord_name = discord.username()
    except DiscordAuthError as exc:
        # a rejected token is a setup problem, not a network blip
        log.warning("discord: %s", exc)
        if tui:
            tui.stop()
        try:
            fixed = repair(cfg, "discord")
        finally:
            if tui:
                tui.start()
        discord = Discord((cfg.get("discord") or {}).get("user_token", ""))
        try:
            discord_name = discord.username() if fixed else "unknown"
        except SpotcordError as second:
            log.warning("discord: %s", second)
            discord_name = "unknown"
    except SpotcordError as exc:
        log.warning("discord: could not fetch the username (%s)", exc)
        discord_name = "unknown"
    if tui:
        tui.update(user=discord_name)

    def open_settings() -> None:
        """esc: edit the config while the app keeps running."""
        # one watcher thread: it waits here until the menu closes
        if tui:
            tui.stop()
        try:
            settings(cfg, live)
        finally:
            accent = _colour(str((cfg.get("ui") or {}).get("accent_color") or ""))
            if tui and accent and tui.accent != accent:
                tui.accent = accent
            _clear_screen()
            if tui:
                tui.start()

    watcher = KeyWatcher(open_settings)
    watcher.start()
    tray.start()

    if (cfg.get("startup") or {}).get("enabled"):
        install_startup()

    reported: Dict[str, str] = {}

    def warn_once(key: str, message: str) -> None:
        """log a repeating problem only when it changes."""
        if reported.get(key) != message:
            reported[key] = message
            log.warning("%s", message)

    def handle_signal(signum, frame) -> None:
        stop.set()

    wanted = [signal.SIGINT, signal.SIGTERM]
    if hasattr(signal, "SIGHUP"):  # closing the terminal window
        wanted.append(signal.SIGHUP)
    for sig in wanted:
        try:
            signal.signal(sig, handle_signal)
        except (ValueError, OSError, AttributeError):
            pass

    reauthorised = False

    def next_track() -> Tuple[Optional[dict], Optional[str]]:
        """fetch the current track, repairing the credentials once when asked."""
        nonlocal reauthorised
        try:
            return spotify.current_track(), None
        except (SpotifyAuthError, SpotifyConfigError) as exc:
            if reauthorised:
                hint = "--login" if isinstance(exc, SpotifyAuthError) else "--setup"
                return None, f"{exc} - run: {_launcher()} {hint}"
            reauthorised = True
            log.warning("spotify: %s", exc)
            if tui:
                tui.stop()
            try:
                if isinstance(exc, SpotifyAuthError):
                    fixed = relogin(cfg)  # a dead token only needs the browser
                else:
                    fixed = repair(cfg, "spotify")  # wrong keys need both again
            finally:
                if tui:
                    tui.start()
            if not fixed:
                return None, str(exc)
            spotify.reset()
            try:
                track = spotify.current_track()
            except SpotcordError as retry_error:
                return None, str(retry_error)
            reauthorised = False
            log.info("spotify: the credentials work again")
            return track, None
        except SpotcordError as exc:
            return None, str(exc)

    pushed_line: Optional[str] = None  # what Discord is showing
    shown_line = ""  # what the panel is showing
    line_key: Optional[Tuple[int, str]] = None  # the line Discord last saw start
    line_since: Optional[float] = None
    last_track: Optional[Tuple[str, str, int]] = None
    anchor_ms = 0
    anchor_time = 0.0
    lates: List[float] = []

    def timing(message: str, *args) -> None:
        """timing lines go to their own file so the panel stays readable."""
        if debug:
            log.info(message, *args, extra={"timing": True})

    log.info("%s v%s started - polling every %ss", APP_NAME, __version__, poll)
    timing("offset  %+dms", offset_ms)

    try:
        while not stop.is_set():
            fetch_start = time.monotonic()
            track, problem = next_track()
            if problem is None:
                reported.pop("spotify", None)
            else:
                warn_once("spotify", f"spotify: {problem}")

            if not track:
                if problem is None:
                    if live["clear"] and pushed_line and discord.set_status(""):
                        pushed_line = None
                if tui:
                    # an unreachable Spotify should not look like a fresh track.
                    tui.update(
                        title="nothing playing" if problem is None else "Spotify unavailable",
                        artist="",
                        lyric="",
                        progress=0,
                        duration=0,
                    )
                    shown_line = ""
                stop.wait(live["poll"])
                continue

            panel_width = tui.width if tui else 64
            title = truncate_display(str(track["title"]), panel_width)
            artist = truncate_display(str(track["artist"]), panel_width)
            timeline = lyrics.lines(track)
            times = [millis for millis, _ in timeline]
            duration = int(track.get("duration_ms") or 0)

            reported_ms = int(track.get("progress_ms") or 0)
            key = (track["title"], track["artist"], duration)
            if key == last_track and anchor_time:
                expected = anchor_ms + (fetch_start - anchor_time) * 1000.0
                drift = expected - reported_ms
                timing(
                    "poll    spotify %6.2fs   clock %6.2fs   drift %+5.0fms%s",
                    reported_ms / 1000.0,
                    expected / 1000.0,
                    drift,
                    "   (seek)" if abs(drift) > 1500 else "",
                )
                if abs(reported_ms - expected) <= 1500:
                    reported_ms = int(max(reported_ms, expected))
            if key != last_track:
                timing("track   %s / %s   %s", title, artist, _clock(duration))
                shown_line = ""
                line_key, line_since = None, None
                pushed_line = ""  # a new track has to push its own first line
                # a new song starts clean: the last one's line never lingers,
                # whether or not anyone is singing yet.
                if discord.set_status(""):
                    pushed_line = None
                has_lyrics = bool(timeline)
                missing = not has_lyrics and lyrics.missing(track)
                if missing:
                    log.info("lyrics: LRCLIB has none for %s / %s", title, artist)
                if tui:
                    tui.update(
                        lyric="",
                        note="no lyrics for this track" if missing else "",
                    )
            last_track = key
            anchor_ms = reported_ms
            anchor_time = time.monotonic()
            next_poll = anchor_time + live["poll"]

            if tui:
                tui.update(
                    title=title,
                    artist=artist,
                    progress=anchor_ms,
                    duration=duration,
                )

            while not stop.is_set():
                now = time.monotonic()
                if now >= next_poll:
                    break

                progress = anchor_ms + (now - anchor_time) * 1000.0 + live["offset"]
                raw_line, line_ms = line_with_time(timeline, int(progress))
                processed = process_lyric(raw_line, cfg)

                # a repeated lyric has its own timestamp (the chorus), so the key
                # is the pair: the same words later still count as a new line.
                if processed:
                    if (line_ms, processed) != line_key:
                        line_key = (line_ms, processed)
                        line_since = now
                else:
                    line_key, line_since = None, None

                # the panel keeps the line up for as long as it is being sung,
                # whether or not Discord needs another push.
                if processed != shown_line:
                    shown_line = processed
                    if tui:
                        tui.update(lyric=truncate_display(processed, panel_width))

                # a line is sung until the next one switches in, and never for
                # longer than LYRIC_MAX_SECONDS when the next timestamp is far
                # away. only silence after that counts as the lyric being over.
                if not timeline:
                    window = None
                else:
                    following = bisect.bisect_right(times, int(progress))
                    if following < len(times):
                        window = min(
                            LYRIC_MAX_SECONDS, (times[following] - line_ms) / 1000.0
                        )
                    else:
                        window = LYRIC_MAX_SECONDS

                stale_at = None
                if timeline and processed and line_since is not None and window is not None:
                    stale_at = line_since + window + LYRIC_HOLD_SECONDS

                stale = stale_at is not None and now >= stale_at
                show = "" if stale else processed

                if show != (pushed_line or ""):
                    patch_start = time.monotonic()
                    if discord.set_status(show):
                        pushed_line = show or None
                        patch_ms = (time.monotonic() - patch_start) * 1000.0
                        if not show:
                            timing(
                                "clear   clock %6.2fs   line went stale",
                                progress / 1000.0,
                            )
                        else:
                            lates.append(progress - line_ms)
                            timing(
                                "line    %s   clock %6.2fs   late %+5.0fms   "
                                "patch %4.0fms   %s",
                                _clock(line_ms),
                                progress / 1000.0,
                                progress - line_ms,
                                patch_ms,
                                processed[:44],
                            )
                if tui:
                    tui.update(progress=progress, duration=duration)

                if duration and progress >= duration:
                    break

                wake_at = next_poll
                if duration:
                    wake_at = min(wake_at, anchor_time + (duration - anchor_ms) / 1000.0)
                if timeline:
                    index = bisect.bisect_right(times, progress)
                    if index < len(times):
                        wake_at = min(
                            wake_at,
                            anchor_time + (times[index] - anchor_ms - live["offset"]) / 1000.0,
                        )
                    if stale_at is not None and now < stale_at:
                        wake_at = min(wake_at, stale_at)
                stop.wait(max(0.05, wake_at - time.monotonic()))
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        watcher.stop()
        tray.stop()
        if tui:
            tui.stop()
        if pushed_line:
            discord.set_status("")  # never leave a lyric behind on close
        if debug and lates:
            lates.sort()
            timing(
                "summary %d lines   late avg %+.0fms   median %+.0fms   offset %+dms",
                len(lates),
                sum(lates) / len(lates),
                lates[len(lates) // 2],
                offset_ms,
            )
            timing(
                "note    late is the push clock minus the line's LRC timestamp. It "
                "already contains lyric_offset_ms and knows nothing about Spotify's "
                "playback lag or Discord's render delay, so do not copy the median "
                "into the offset: set that by ear, then check late stays near it."
            )
        log.info("%s stopped", APP_NAME)

    return 0


def _note(message: str) -> None:
    """write straight to the log file, for the part that runs before logging."""
    try:
        LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
        with open(LOG_PATH, "a", encoding="utf-8") as handle:
            handle.write(f"{time.strftime('%Y-%m-%d %H:%M:%S')} {message}\n")
    except OSError:
        pass


def _watchdog_home() -> Path:
    """where the helper is installed: beside the config, in app data."""
    return CONFIG_DIR / WATCHDOG_NAME


def _watchdog_url() -> str:
    """the download link, from the config when set, else the built-in one."""
    try:
        raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
        saved = str((raw.get("watchdog") or {}).get("url") or "")
    except (OSError, ValueError, AttributeError):
        saved = ""
    return (saved or WATCHDOG_URL).strip()


def _watchdog_sha256() -> str:
    """the checksum a download has to match, from the config when set."""
    try:
        raw = json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
        saved = str((raw.get("watchdog") or {}).get("sha256") or "")
    except (OSError, ValueError, AttributeError):
        saved = ""
    return (saved or WATCHDOG_SHA256).strip().lower()


def _digest(path: Path) -> str:
    """sha-256 of a file, read in chunks so a big helper stays cheap."""
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _install_watchdog() -> Optional[Path]:
    """fetch the helper into app data when it is missing, checking what arrived."""
    target = _watchdog_home()
    url = _watchdog_url()
    if not url:
        _note("no watchdog download link set, using the copy beside the program")
        return None
    part = target.with_name(target.name + ".part")
    try:
        CONFIG_DIR.mkdir(parents=True, exist_ok=True)
        with requests.get(url, stream=True, timeout=30) as reply:
            reply.raise_for_status()
            with open(part, "wb") as handle:
                for chunk in reply.iter_content(65536):
                    if chunk:
                        handle.write(chunk)
        if part.stat().st_size < 1024 * 1024:
            raise SpotcordError("the download is too small to be the helper")
        if sys.platform == "win32":
            with open(part, "rb") as handle:
                if handle.read(2) != b"MZ":
                    raise SpotcordError("the download is not a windows program")
        expected = _watchdog_sha256()
        if not expected:
            raise SpotcordError("no checksum set, refusing to run an unchecked download")
        actual = _digest(part)
        if actual != expected:
            raise SpotcordError(
                f"the download failed its checksum (got {actual[:12]}..., expected {expected[:12]}...)"
            )
        os.replace(part, target)
        if sys.platform != "win32":
            target.chmod(0o755)
    except (requests.RequestException, OSError, SpotcordError) as exc:
        _note(f"could not install the status watchdog: {exc}")
        try:
            part.unlink()
        except OSError:
            pass
        return None
    _note(f"installed the status watchdog at {target}")
    return target


def _watchdog_command() -> Optional[List[str]]:
    """The hidden helper that blanks the status once this process is gone."""
    pid = str(os.getpid())
    installed = _watchdog_home()
    if installed.exists():
        expected = _watchdog_sha256()
        try:
            intact = not expected or _digest(installed) == expected
        except OSError:
            intact = False
        if intact:
            return [str(installed), pid]
        _note("the installed status watchdog failed its checksum, fetching it again")
        try:
            installed.unlink()
        except OSError:
            pass
    fetched = _install_watchdog()
    if fetched is not None:
        return [str(fetched), pid]
    if FROZEN:
        beside = Path(sys.executable).resolve().parent / WATCHDOG_NAME
        return [str(beside), pid] if beside.exists() else None
    source = Path(__file__).resolve().parent / "spotcord-watchdog.py"
    return [_pythonw(), str(source), pid] if source.exists() else None


def start_watchdog() -> bool:
    """Arm the helper, detached so it outlives this process."""
    command = _watchdog_command()
    if not command:
        log.debug("no status watchdog next to the program")
        return False
    options: Dict[str, object] = {}
    if sys.platform == "win32":
        options["creationflags"] = 0x00000008  # detached_process: no console, no ties
    else:
        options["start_new_session"] = True
    try:
        subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            close_fds=True,
            **options,
        )
    except OSError as exc:
        _note(f"could not start the status watchdog: {exc}")
        return False
    _note(f"status watchdog armed for pid {os.getpid()}")
    return True


def run_app(cfg: dict, hidden: bool = False, debug: bool = False) -> int:
    """Run the poller, keeping the tray on the main thread where cocoa needs it."""
    if sys.platform == "darwin":
        # cocoa only shows a tray icon whose loop owns the main thread, so the
        # polling loop moves to a worker and this thread waits for it.
        stop = threading.Event()
        own_tray = Tray(
            on_show=lambda: log.info("still running (pid %s)", os.getpid()),
            on_quit=stop.set,
            main_thread=True,
        )
        for sig in (signal.SIGINT, signal.SIGTERM):
            try:
                signal.signal(sig, lambda *_: stop.set())
            except (ValueError, OSError, AttributeError):
                pass

        result: Dict[str, int] = {}

        def poll() -> None:
            try:
                result["rc"] = run(cfg, hidden=hidden, debug=debug, stop=stop, tray=own_tray)
            except SpotcordError as exc:
                log.error("%s", exc)
                result["rc"] = 1

        worker = threading.Thread(target=poll, name="poller", daemon=True)
        worker.start()
        if own_tray.run_blocking():
            stop.set()  # the icon loop returned, so the poller has to stop as well
        worker.join()
        return result.get("rc", 0)

    try:
        return run(cfg, hidden=hidden, debug=debug)
    except SpotcordError as exc:
        log.error("%s", exc)
        return 1


# --------------------------------------------------------------------------- cli


def _interactive() -> bool:
    """True when there is a terminal to ask questions in."""
    return bool(sys.stdin and sys.stdin.isatty())


def _spotify_keys(cfg: dict) -> bool:
    """True when the client id and secret are both filled in."""
    spotify = cfg.get("spotify") or {}
    return bool(
        str(spotify.get("client_id") or "").strip()
        and str(spotify.get("client_secret") or "").strip()
    )


def _refresh_token(cfg: dict) -> str:
    return str((cfg.get("spotify") or {}).get("refresh_token") or "").strip()


def _discord_token(cfg: dict) -> str:
    return str((cfg.get("discord") or {}).get("user_token") or "").strip()


def _has_credentials(cfg: dict) -> bool:
    """True when the config holds everything the loop needs to run."""
    return bool(_spotify_keys(cfg) and _refresh_token(cfg) and _discord_token(cfg))


def check(cfg: dict) -> int:
    """verify the configured credentials and report what is wrong."""
    ok = True

    spotify = Spotify(cfg)
    if not spotify.configured:
        print("[fail] spotify: client_id, client_secret and refresh_token are required")
        ok = False
    else:
        try:
            print(f"[ ok ] spotify: logged in as {spotify.user()}")
        except SpotifyAuthError as exc:
            print(f"[fail] spotify: {exc}")
            print(f"       run: {_launcher()} --login")
            ok = False
        except SpotcordError as exc:
            print(f"[fail] spotify: {exc}")
            ok = False

    discord = Discord((cfg.get("discord") or {}).get("user_token", ""))
    if not discord.configured:
        print("[fail] discord: user_token is required")
        ok = False
    else:
        try:
            print(f"[ ok ] discord: logged in as {discord.username()}")
        except SpotcordError as exc:
            print(f"[fail] discord: {exc}")
            ok = False

    print("[ ok ] config:", CONFIG_PATH)
    return 0 if ok else 1


def _ask(label: str, current: str) -> Optional[str]:
    """prompt for a value; blank keeps the current one. none means the user aborted."""
    hint = "set" if current else "empty"
    try:
        value = input(f"  {label} [{hint}]: ").strip()
    except (EOFError, KeyboardInterrupt, RuntimeError):
        print()
        return None
    return value or current


def _open_page(url: str, what: str) -> None:
    """Open a page for the user and say where it is if no browser answers."""
    if _open_browser(url):
        print(f"     opened {what} in your browser")
    else:
        print(f"     open {url}")


def _looks_like_key(value: str) -> bool:
    """spotify client ids and secrets are 32 hex characters."""
    return len(value) == 32 and all(char in string.hexdigits for char in value)


def _save(cfg: dict) -> bool:
    """Write the config, saying what went wrong instead of raising."""
    try:
        save_config(cfg)
    except SpotcordError as exc:
        print(f"\n  could not save the config: {exc}")
        return False
    return True


def _step_spotify_app(cfg: dict) -> bool:
    """Ask for the client id and secret, opening the dashboard for them."""
    section = cfg.setdefault("spotify", {})
    redirect = str(section.get("redirect_uri") or DEFAULT_REDIRECT)

    print()
    print("  spotify app")
    print("     press 'create app', put anything in for name and description, but the")
    print(f"     redirect URI must be exactly:  {redirect}")
    print("     then open 'settings' in that app and copy the client id and secret.")
    _open_page(DASHBOARD_URL, "the spotify developer dashboard")
    print()

    for key, label in (
        ("client_id", "spotify client id"),
        ("client_secret", "spotify client secret"),
    ):
        value = _ask(label, str(section.get(key) or ""))
        if value is None:
            print("\n  cancelled - nothing was changed")
            return False
        section[key] = value
        if value and not _looks_like_key(value):
            print("     (that is not the usual 32 character key - carrying on anyway)")

    if not section.get("client_id") or not section.get("client_secret"):
        print("\n  both the client id and secret are needed - run this again when you")
        print("  have them, nothing was changed")
        return False
    return _save(cfg)


def _step_spotify_sign_in(cfg: dict) -> bool:
    """Get a refresh token: the browser page opens and the token comes back."""
    section = cfg.setdefault("spotify", {})
    print()
    print("  spotify sign in")
    print("     approve the page that just opened; it comes back on its own.")
    try:
        spotify_login(cfg)  # saves the fresh refresh token itself
        return True
    except SpotcordError as exc:
        print(f"\n  sign in failed: {exc}")
    value = _ask("paste a refresh token instead", str(section.get("refresh_token") or ""))
    if not value:
        print("\n  no refresh token was saved")
        return False
    section["refresh_token"] = value
    return _save(cfg)


def _step_discord_token(cfg: dict) -> bool:
    """Ask for the account token, opening the discord web app for them."""
    print()
    print("  discord token")
    print("     in the window that opens press F12, open 'network', click any request")
    print("     to discord.com/api, then copy the 'authorization' value in its headers.")
    _open_page(DISCORD_WEB_URL, "discord")
    print()
    value = _ask("discord token", _discord_token(cfg))
    if not value:
        print("\n  no discord token was saved")
        return False
    cfg.setdefault("discord", {})["user_token"] = value
    return _save(cfg)


def _wrap_up(cfg: dict) -> int:
    """Save, check both accounts and say what to do next."""
    print(f"\n  saved to {CONFIG_PATH}")
    print()
    print("  checking both accounts now:")
    code = check(cfg)
    print()
    if code == 0:
        print(f"  you are set. run '{_launcher()}' for the panel, or add --hidden")
        print("  to keep it going in the background with just the tray icon.")
    else:
        print("  fix the line marked [fail] above, then run this again and press Enter")
        print("  to keep everything that already works.")
    return code


def setup(cfg: dict) -> int:
    """the full walkthrough: every step, keeping anything already set."""
    print()
    print("  spotcord setup")
    print("  three short steps. press Enter to keep anything already set.")
    if not _step_spotify_app(cfg):
        return 1
    if not _step_spotify_sign_in(cfg):
        return 1
    if not _step_discord_token(cfg):
        return 1
    return _wrap_up(cfg)


def fix(cfg: dict) -> int:
    """ask only for what is missing, so a dead token never means redoing the app."""
    print()
    print(f"  {APP_NAME} needs a little more before it can start.")
    if not _spotify_keys(cfg) and not _step_spotify_app(cfg):
        return 1
    if not _refresh_token(cfg) and not _step_spotify_sign_in(cfg):
        return 1
    if not _discord_token(cfg) and not _step_discord_token(cfg):
        return 1
    return _wrap_up(cfg)


# --------------------------------------------------------------------------- recovery


def relogin(cfg: dict) -> bool:
    """Sign in through the browser again - all a dead token needs."""
    log.warning("signing in to spotify again - a browser window will open")
    try:
        spotify_login(cfg, on_url=lambda url: log.warning("open this to sign in: %s", url))
    except SpotcordError as exc:
        log.error("sign-in failed: %s", exc)
        return False
    return bool(_refresh_token(cfg))


def repair(cfg: dict, target: str = "all") -> bool:
    """Re-do only the part that was rejected, then reload what it saved."""
    if not _interactive():
        log.error("the credentials were rejected - run: %s --setup", _launcher())
        return False
    log.warning("the saved %s credentials were rejected - fixing them now", target)
    if target == "discord":
        fixed = _step_discord_token(cfg)
    elif target == "spotify":
        # invalid_client means the id or secret is wrong, so both are asked again
        fixed = _step_spotify_app(cfg) and _step_spotify_sign_in(cfg)
    else:
        fixed = fix(cfg) == 0
    if not fixed:
        return False
    try:
        fresh = load_config()
    except SpotcordError as exc:
        log.error("%s", exc)
        return False
    if fresh is not cfg:  # never clear the mapping this was handed
        cfg.clear()
        cfg.update(fresh)
    return _has_credentials(cfg)


# --------------------------------------------------------------------------- crash


def clear_status_now() -> None:
    """Best effort: wipe the custom status, even while the app is going down."""
    try:
        token = _discord_token(load_config())
        if not token:
            return
        requests.patch(
            f"{DISCORD_API}/users/@me/settings",
            headers={"Authorization": token, "Content-Type": "application/json"},
            json={"custom_status": {"text": ""}},
            # windows gives a closing console about five seconds, so stay under it
            timeout=3,
        )
    except Exception:  # a dying app must not raise again
        pass


def handle_crash(exc_type, exc_value, exc_traceback) -> None:
    """Clear the status, say what broke, then take the whole app down."""
    if isinstance(exc_value, KeyboardInterrupt):
        sys.exit(0)
    try:
        print(f"\n  {APP_NAME} crashed and is closing", file=sys.stderr)
        traceback.print_exception(exc_type, exc_value, exc_traceback)
    except Exception:
        pass
    try:
        log.critical("crashed", exc_info=(exc_type, exc_value, exc_traceback))
    except Exception:
        pass
    try:  # a double-clicked exe closes its console, so keep a written record
        LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
        with open(LOG_PATH, "a", encoding="utf-8") as handle:
            handle.write(f"\ncrash at {time.strftime('%Y-%m-%d %H:%M:%S')}\n")
            traceback.print_exception(exc_type, exc_value, exc_traceback, file=handle)
    except Exception:
        pass
    clear_status_now()
    logging.shutdown()
    os._exit(1)


def _thread_crash(args) -> None:
    """The same handler for a crash in a worker thread."""
    handle_crash(args.exc_type, args.exc_value, args.exc_traceback)


def install_console_guard() -> None:
    """Clear the status when the console window closes or the user logs off."""
    if sys.platform != "win32":
        return
    try:
        import ctypes
        from ctypes import wintypes
    except Exception:
        return

    prototype = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.DWORD)

    @prototype
    def handler(event: int) -> bool:
        # 2 close, 5 logoff and 6 shutdown never run python's own cleanup
        if event in (2, 5, 6):
            clear_status_now()
        return False

    try:
        ctypes.windll.kernel32.SetConsoleCtrlHandler(handler, True)
    except Exception:
        return
    globals()["_console_guard"] = handler  # a ctypes callback must stay alive


def setup_logging(verbose: bool, hidden: bool) -> None:
    # song titles are often non-ASCII; never let console encoding kill the app.
    if hasattr(sys.stdout, "reconfigure"):
        try:
            sys.stdout.reconfigure(errors="replace")
        except (ValueError, OSError):
            pass

    level = logging.DEBUG if verbose else logging.INFO
    if hidden:
        try:
            LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
            if LOG_PATH.exists() and LOG_PATH.stat().st_size > MAX_LOG_BYTES:
                LOG_PATH.unlink()
            handler: logging.Handler = logging.FileHandler(LOG_PATH, encoding="utf-8")
            fmt = "%(asctime)s %(levelname)-7s %(message)s"
        except OSError:
            handler = logging.StreamHandler(sys.stderr)
            fmt = "%(levelname)s: %(message)s"
    else:
        handler = logging.StreamHandler(sys.stderr)
        fmt = "%(levelname)s: %(message)s"

    handler.setFormatter(logging.Formatter(fmt, datefmt="%H:%M:%S"))
    # timing lines belong to the --debug file only; they would wreck the panel.
    handler.addFilter(lambda record: not getattr(record, "timing", False))
    log.handlers.clear()
    log.addHandler(handler)
    log.setLevel(level)
    log.propagate = False


def setup_timing_log() -> Path:
    """debug mode: lyric timing gets its own file so the panel stays clean."""
    path = TIMING_LOG
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        handler: logging.Handler = logging.FileHandler(path, mode="w", encoding="utf-8")
    except OSError as exc:
        raise SpotcordError(f"cannot write {path}: {exc}") from exc
    handler.setFormatter(logging.Formatter("%(asctime)s  %(message)s", datefmt="%H:%M:%S"))
    handler.addFilter(lambda record: bool(getattr(record, "timing", False)))
    log.addHandler(handler)
    return path


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        prog=APP_NAME,
        description=f"{APP_NAME} v{__version__} - your current Spotify lyric as your Discord status.",
        epilog=(
            "examples:\n"
            f"  {_launcher()} --setup     configure and sign in\n"
            f"  {_launcher()} --login     sign in to Spotify again\n"
            f"  {_launcher()} --check     verify the credentials\n"
            f"  {_launcher()}             run with the live panel\n"
            f"  {_launcher()} --hidden    run in the background with a tray icon\n"
            f"  {_launcher()} --debug     log lyric timing to {APP_NAME}-timing.log\n"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--setup", action="store_true", help="configure Spotify and Discord")
    parser.add_argument("--login", action="store_true", help="sign in to Spotify in the browser")
    parser.add_argument("--check", action="store_true", help="test the credentials and exit")
    parser.add_argument("--hidden", action="store_true", help="run without a console window")
    parser.add_argument(
        "--debug", action="store_true", help="log lyric timing to spotcord-timing.log"
    )
    parser.add_argument("--config", action="store_true", help="print the config path and exit")
    parser.add_argument(
        "--install-startup",
        action="store_true",
        help="start at login (windows, macos, linux)",
    )
    parser.add_argument(
        "--remove-startup", action="store_true", help="stop starting at login"
    )
    parser.add_argument("-v", "--verbose", action="store_true", help="log every request")
    args = parser.parse_args(argv)

    # the status guard comes up first, before logging, config, network or the panel
    if not (
        args.config
        or args.check
        or args.setup
        or args.login
        or args.install_startup
        or args.remove_startup
    ):
        start_watchdog()

    # a pythonw launch has no streams at all; keep the code that prints working
    for stream in ("stdout", "stderr"):
        if getattr(sys, stream, None) is None:
            setattr(sys, stream, open(os.devnull, "w"))

    setup_logging(args.verbose, hidden=args.hidden)
    # a crash takes the status down with the app
    sys.excepthook = handle_crash
    threading.excepthook = _thread_crash
    install_console_guard()

    try:
        cfg = load_config()
    except SpotcordError as exc:
        log.error("%s", exc)
        return 1

    if args.config:
        print(CONFIG_PATH)
        return 0

    if args.setup:
        return setup(cfg)

    if args.login:
        try:
            spotify_login(cfg)
        except SpotcordError as exc:
            log.error("%s", exc)
            return 1
        return 0

    if args.check:
        return check(cfg)

    for flag, enabled, message in (
        (args.install_startup, True, "startup enabled"),
        (args.remove_startup, False, "startup removed"),
    ):
        if not flag:
            continue
        if enabled and not install_startup():
            return 1
        if not enabled and not remove_startup():
            return 1
        cfg.setdefault("startup", {})["enabled"] = enabled
        try:
            save_config(cfg)
        except SpotcordError as exc:
            log.error("%s", exc)
            return 1
        print(message)
        return 0

    if args.debug:
        try:
            log.info("timing log: %s", setup_timing_log())
        except SpotcordError as exc:
            log.error("%s", exc)
            return 1

    # nothing configured yet: only the missing piece is asked for, then it starts
    if not _has_credentials(cfg):
        if not _interactive():
            log.error("not configured yet - run: %s --setup", _launcher())
            return 1
        if fix(cfg) != 0:
            return 1

    return run_app(cfg, args.hidden, args.debug)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SystemExit:
        raise
    except BaseException:  # a frozen build never reaches sys.excepthook
        handle_crash(*sys.exc_info())
