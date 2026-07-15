# UDP Computer Use

A low-latency Windows desktop-control harness for Codex CLI. Codex sees MCP tools; a small Python
gateway turns calls into compact UDP messages; a resident C++20 agent applies input to the real
Windows desktop and returns JPEG screenshots.

```text
Codex CLI <-- stdio MCP --> Python gateway <-- UCU1 / UDP --> C++ agent <-- Win32 --> desktop
```

It is application-agnostic: there is no game-engine integration, accessibility-tree dependency,
or app plugin. Mouse and keyboard input goes through `SendInput`, and the virtual desktop is
captured with GDI/WIC. This covers ordinary games and applications in the agent's interactive
Windows session.

## What makes it fast

- `desktop_actions` batches up to 128 operations into one model call and one UDP request.
- A batch can return one post-action screenshot instead of capturing after every primitive.
- JPEG downscaling and region capture reduce transfer size and image-token use.
- The agent stays resident; there is no process startup per action.
- A 36-byte binary header and binary payload avoid a JSON layer on the data path.

UDP is not what injects input and does not by itself make clicking faster. The useful latency win is
fewer model/tool round trips and fewer screenshots.

## Requirements

- Windows 10 or 11
- Visual Studio 2022 Build Tools with **Desktop development with C++**
- CMake 3.20+
- Python 3.11+
- Codex CLI

No third-party C++ or Python runtime packages are used.

## Install on Windows

From PowerShell in this directory:

```powershell
.\scripts\install-codex.ps1
```

Start the resident agent in your logged-in desktop session:

```powershell
.\build\Release\udp-desktop-agent.exe
```

Restart Codex, then ask it:

```text
Use desktop_status and desktop_screenshot. Open Notepad, type a short message, and verify it visually. Batch related actions when possible.
```

## MCP tools

- `desktop_status`
- `desktop_screenshot`
- `desktop_click`
- `desktop_drag`
- `desktop_scroll`
- `desktop_type`
- `desktop_key`
- `desktop_actions` — mouse, keyboard, text, scroll, and wait actions in one round trip

Coordinates use physical pixels in the Windows virtual-desktop coordinate system, including
negative coordinates for monitors left of the primary display.

## Configuration

The installer registers gateway variables with Codex. The agent uses equivalent command-line
options.

| Gateway variable | Default | Agent option | Meaning |
| --- | --- | --- | --- |
| `UDP_CU_HOST` | `127.0.0.1` | `--host` | Agent address/listen address |
| `UDP_CU_PORT` | `47992` | `--port` | UDP port |
| `UDP_CU_TOKEN` | empty | `--token` | Shared token |
| `UDP_CU_TIMEOUT` | `0.35` | — | Initial response timeout in seconds |
| `UDP_CU_RETRIES` | `3` | — | Retries after the first request |

Loopback is the intended deployment. Binding the agent to any other address requires a token, but
the protocol is not encrypted and should not be exposed to an untrusted network.

## Develop and test

```powershell
cmake -S . -B build
cmake --build build --config Release
$env:PYTHONPATH = "$PWD\python"
python -m unittest discover -s tests -v
ctest --test-dir build -C Release --output-on-failure
```

The `UCU1` protocol uses a 36-byte network-order header carrying a version, packet kind, 128-bit
request ID, fragment sequence/count, payload size, and CRC32. Requests and responses use compact
binary fields rather than JSON. Completed responses remain cached for 30 seconds so retrying the
same request ID cannot repeat an input action.

## Capability boundary

“Anything on screen” means ordinary applications in the same interactive desktop and at the
agent's integrity level. Windows intentionally prevents an unelevated process from controlling
elevated windows, UAC's secure desktop, the lock screen, and some anti-cheat/DRM surfaces. Run the
agent elevated only when you deliberately need to test an elevated application. Virtual HID or
external hardware would be a separate backend, not a UDP-header feature.
