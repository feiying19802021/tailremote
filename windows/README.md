# Windows host

Install via the single-file `TailRemote-windows-x64-setup.exe` installer (or extract the portable `.zip` and run `TailRemote.exe` in the signed-in desktop session). The EasyTier overlay binaries are bundled: open the **EasyTier** tab, choose a config server (`udp://|tcp://|ws://|wss://host:port/<token>`) or type a manual network (nodes, network name and secret), and this PC joins that network with a stable virtual address (default range `10.126.126.0/24`). Open the same network on the other device - another TailRemote install or the official EasyTier client - and use the `http://<virtual-IPv4>:7443/t/<passcode>` address the panel shows. LAN / VPN (Direct Network, port 7444 with the same passcode) is still available for local and third-party VPN access.

The native Win32 panel uses the Windows system libraries. The tray menu opens the panel or quits the host. EasyTier is started and supervised by the `TailRemote` service (LocalSystem), so the overlay, its TUN adapter and the 7443 listener are already up on the lock screen before anyone signs in - remote access and lock-screen streaming do not need a logged-in session.

## Command-line build

Use PowerShell, CMake 3.24+, Visual Studio 2022 C++ Build Tools with the target architecture and a recent Windows 10/11 SDK. The IDE is optional. The build script verifies downloaded SDKs and headers and writes intermediate files under LocalAppData/TailRemoteBuild.

```powershell
.\windows\build.ps1 -Architecture x64
```

No MSYS2, MinGW, or FFmpeg toolchain is required - hardware encoding uses native Windows Media Foundation directly with zero third-party DLLs, and media transport uses the in-tree C TailRTC core.

## EasyTier transport

`easytier-core.exe` / `easytier-cli.exe` (plus the Windows TUN driver files) ship in the TailRemote install directory. The host resolves them next to `TailRemote.exe` (or in the `easytier\` subdirectory), refuses to run them from a user-writable location (`fs::isTrustedServiceExecutable`), and caches a `--version` probe. The child is started with `CREATE_NEW_PROCESS_GROUP` inside a job object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so no orphaned `easytier-core.exe` survives a stop, a crash or an uninstall; restarts use exponential backoff capped at 30 s, and a configuration change restarts it immediately. Command lines (`-w`, `--network-name`, `--network-secret`, `-p`, `-i`, `--hostname`, `-r 15888`, `--mtu`) are the v2.6.4 flags; nothing is passed to a daemon, since the TailRemote service supervises the process.

Status is read back through `easytier-cli.exe -p 127.0.0.1:15888 -o json node|peer` (5 s timeout, cached, defensively parsed). The network secret and the config-server token are stored in a DPAPI-protected sidecar (`%ProgramData%\TailRemote\easytier.secret`), never in `settings.json`, and never echoed into `/api/status` or logs. The installer owns firewall authorization for `easytier-core.exe` by binary path.

Because the browser reaches the host over plain HTTP on the overlay address, the overlay listener binds the virtual IPv4 on 7443 and accepts only requests whose source is a current EasyTier peer of this node, whose `Host` is that address, and (for the viewer itself) whose passcode matches. Wake-on-LAN stays on the local LAN; cross-host WoL relay is not available in EasyTier mode.

The host advertises hardware H.265 (HEVC Main Level 5.2) alongside H.264 when a low-latency hardware HEVC encoder is verified at startup, and selects the requested or preferred codec at session startup. It samples encoders available on the capture adapter, tests other adapters when the local choices miss the frame deadline, and falls back to H.264 (with software Media Foundation as last resort) when hardware HEVC is unavailable. The browser can receive WASAPI loopback audio via TailOpus (in-tree RFC 6716 CELT encoder). Encoder availability depends on the GPU driver and installed media components. Windows N editions require the appropriate media components. Desktop Duplication provides the main capture path. The optional monitor/window capture fallback uses Windows Graphics Capture interop available from Windows 10 version 1903. In Display, choose a supported physical resolution or match the viewer's pixel dimensions. Windows keeps the current DPI scaling. Restore returns to the original mode, and closing the last viewer restores temporary changes after a three-second grace period. Virtual displays are supported via 1-click guided installation of the open-source Windows Virtual Display Driver (with Cloudflare R2 mirror and SHA-256 verification).

## Tests

Pass `-UnitTests` (or `-Tests`) when building to compile the Windows CTest unit test suite, then run `ctest` from the build directory:

```powershell
.\windows\build.ps1 -Architecture x64 -UnitTests
ctest --test-dir "$env:LOCALAPPDATA\TailRemoteBuild\build-x64" -C Release --output-on-failure
```

`test_easytier` covers config-server URL validation, node-address normalization, the
stable virtual-IPv4 derivation (including collision skipping), `cost -> networkPath`
mapping and the canned `easytier-cli -o json` payloads.

Pass `-HttpTests` to build `tailremote-http-test.exe` for the raw TCP HTTP contract suite in `tests/windows/test_http_contract.py`.

To run the native Win32 panel UI smoke test in an interactive Windows session, run `tests/gui/windows_ui_smoke.ps1`.
