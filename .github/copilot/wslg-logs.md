# Analyzing WSLg logs

WSLg is the component that runs graphical (GUI) and audio Linux applications on WSL. Its
source lives in a separate repository: https://github.com/microsoft/wslg. The canonical list
of diagnostics to request for a WSLg bug is the WSLg repo bug report template
(`.github/ISSUE_TEMPLATE/bug_report.yml` in microsoft/wslg).

`diagnostics/collect-wsl-logs.ps1` collects the logs into a `wslg/` subfolder of the log archive
(via `wsl.exe --system --user root`, with a timeout so a wedged service can't hang collection), so a
standard WSL log collection already contains the log files below. Crash dumps (`dumps/`,
`wsl-crashes/`) are only collected when the script is run with `-Dump`.

## Architecture (just enough to read the logs)

WSLg runs a **system distro** (a small Azure Linux VM, separate from the user distro) that hosts:
- **weston** (Wayland compositor) with the `rdp-backend.so` / `rdprail-shell.so` modules
- **Xwayland** for X11 apps
- **pulseaudio** with an RDP sink/source for audio
- **FreeRDP** to stream the surfaces over an hvsocket to the inbox Windows RDP client (`mstsc.exe`)

`weston.log` and `wlog.log` are written by weston/FreeRDP, `pulseaudio.log` by pulseaudio, and
`stderr.log` is the combined stderr of `WSLGd` and the processes it launches.

## Files (in the `wslg/` folder, sourced from `/mnt/wslg`)

| File | Contents |
|---|---|
| `versions.txt` | WSLg version, architecture, build date, component git hashes (weston, FreeRDP, mesa, pulseaudio) |
| `weston.log` | Weston compositor + RDP backend log |
| `wlog.log` | FreeRDP (WLog) log |
| `pulseaudio.log` | PulseAudio log |
| `stderr.log` | `WSLGd` and child-process stderr |
| `dumps/` | Legacy WSLg crash dumps (older builds only; collected with `-Dump`) |
| `wsl-crashes/` | Host-side WSLg crash dumps copied from `%TEMP%\wsl-crashes` (newer builds, e.g. `core.weston`; collected with `-Dump`) |

## Reading tips and common signatures

- **`weston.log` is truncated on every boot.** Weston is started with `--log=/mnt/wslg/weston.log`
  and opens it truncating, so the file only ever contains the **latest** system-distro boot. To
  tell whether weston restarted, compare the boot timestamp on the first line (`weston 9.0.0 ...`)
  across snapshots, or correlate with `dmesg`.

- **System distro cycling / teardown.** In `dmesg` (collected via the ETL `GuestLog` events or
  the debug console), this pair means the WSLg system distro's `init` exited and the distro was
  torn down (idle timeout or shutdown), which also restarts weston:
  ```
  Exception: Operation canceled @p9io.cpp:258 (AcceptAsync)
  WSL (1 - init()) ERROR: InitEntryUtilityVm:2551: Init has exited. Terminating distribution
  ```
  Repeating every ~25-60s with no GUI client attached is usually normal idle teardown, not a crash.
  A genuine weston crash instead leaves a core dump in `wsl-crashes/` (or `dumps/`).

- **No GPU acceleration (software rendering).** This means the virtual GPU (`/dev/dxg`, d3d12 mesa)
  is not usable, so rendering falls back to CPU:
  ```
  Xwayland glamor: GBM Wayland interfaces not available
  Failed to initialize glamor, falling back to sw
  ```
  Investigate GPU driver presence, `/dev/dxg`, and the `mesa`/`d3d12` stack if the user reports
  black windows, slow rendering, or missing 3D.

- **Audio sink not connected (usually benign at boot).** Expected until an RDP/audio client attaches:
  ```
  [rdp-sink] RDP Sink - Trying to connect to /mnt/wslg/PulseAudioRDPSink
  [rdp-sink] Connected failed
  ```
  If it persists while audio is actively broken, look at the RDP client (`mstsc`) audio channel.

- **Mostly-benign startup noise** (not a root cause on its own):
  - `WSLGd: Exception: No such file or directory @FontMonitor.cpp:280` - font share not mounted.
  - `XDG_RUNTIME_DIR "/mnt/wslg/runtime-dir" ... mode 040777` (should be 0700) - common warning.
  - `dbus: Unknown username "pulse"` / `Option "-listen" is deprecated` - harmless.

## Experimental inbox MSTSC migration

Removing the bundled MSRDC client makes WSLGd select inbox `mstsc.exe`, but does not
provide a complete replacement. Before shipping this migration, resolve:

- **Unattended launch:** inbox MSTSC can block on the RDP-file first-launch consent
  dialog even with `/wslg /silent`. The client stays alive without connecting, and
  Weston can report `CreateWndow(): rdp_peer is not initalized`.
- **Connection permissions:** acknowledging the first-launch dialog does not grant
  publisher/resource-redirection permissions. Resolve this separate prompt without
  changing account-wide consent or machine-wide RDP security policy in the installer.
- **Window integration:** verify or port the MSRDC-only `WslgServerWindowId` and
  taskbar/pinning integration; the fallback alone does not establish compatibility.

The proposed production work is two independent changes: an authenticated WSL-service
launch contract consumed by `mstsc.exe` for connection-scoped consent handling, and
selective inclusion of the existing WSLg window-integration blocks in `mstscax.dll`.
A public `/wslg` switch alone is not sufficient authorization. The launch contract must
constrain the endpoint, configuration, and resources while preserving effective policy.
WSL must negotiate support with the inbox client or require an appropriate Windows
update before removing the bundled-client dependency in a shipping configuration.

An OS-side prototype on `user/benhillis/wslg-inbox-prototype` suppresses both dialogs
when `/wslg` is enabled, hvsocket is enabled, and the destination and service ID are
nonzero GUIDs. It also enables the four existing WSLg window-integration blocks in
`mstscax.dll`. The current WSLGd arguments and profiles already satisfy this predicate,
so no WSL-side launch change is needed to exercise the prototype.

This prototype is suitable for compatibility testing, but the predicate is based on
caller-supplied configuration rather than authenticated WSL authorization. Do not ship
it as the final trust boundary. The changed OS files compile, but no runnable binaries
have been linked or deployed and the focused consent test has not run.

For an explicitly approved local experiment only, the first-launch acknowledgment is:

```powershell
New-ItemProperty -Path 'HKCU:\Software\Microsoft\Terminal Server Client' `
    -Name RdpLaunchConsentAccepted -PropertyType DWord -Value 1 -Force
```

This affects all RDP-file launches for that Windows account, not just WSLg. It requires
a fresh client launch and does not dismiss an already-open dialog. Preserve the prior
value and restore it after the experiment; if the value was originally absent, remove
only `RdpLaunchConsentAccepted`. Do not change `RedirectionWarningDialogVersion` as a
substitute: it selects the later dialog's version, not a WSLg-specific exemption.

### Local validation

With inbox `mstsc.exe`/`mstscax.dll` 10.0.26100.8875 and WSLg 1.0.79, a fresh client
launched manually with WSLGd-equivalent arguments produced these results after consent:

| Area | Result |
|---|---|
| Client/plugin selection | Loaded System32 `mstscax.dll` and the installed `WSLDVCPlugin.dll`; AppList v4 negotiated. |
| X11 | `xeyes` created a visible, uncloaked Windows RemoteApp window. |
| Native Wayland | `wayland-info` connected; `weston-simple-shm`, `weston-simple-egl`, and GTK with `GDK_BACKEND=wayland` created visible Windows windows. |
| Start menu | Installing Mousepad created its Windows shortcut and icon; launching the shortcut opened the app. Uninstall removed the shortcut; reinstall restored it. |
| Window close | Closing the Windows Mousepad window exited the Linux app and its `wslg.exe` launcher. |
| Reconnection | A fresh client still showed **RemoteApp security warning**, even after the first-launch acknowledgment and a previously accepted connection. Accepting Connect allowed reconnection. |
| Window association | Remoted windows lacked `WslgServerWindowId`, preventing the plugin's server-window-to-HWND association. Full WSLg taskbar/pinning integration is not established. |

Mousepad's generic `Microsoft.RemoteApp.*` AppUserModelID is not itself a regression:
the existing client assigns that form in both builds, and the supplied WSLg plugin
sets relaunch/pinning metadata rather than an explicit AppUserModelID. Introducing
matching explicit IDs for windows and shortcuts would be separate integration work.

The connection warning identifies an unknown publisher and says resource choices apply
only to that connection launch. The existing per-VM `LocalDevices` entry did not prevent
it. Do not equate programmatically accepting this dialog during a local experiment with
a supported unattended-launch solution.

Client events reported a software framebuffer, and the EGL probe logged driver/device
fallback warnings. These checks do not establish hardware acceleration or performance
parity. Keyboard forwarding could not be established by the non-interactive harness
(foreground activation was denied); clipboard, microphone, audible playback, multi-monitor,
and DPI behavior remain unvalidated.

See [RDP file security warnings](https://learn.microsoft.com/windows-server/remote/remote-desktop-services/remotepc/understanding-security-warnings).

## When to escalate to the WSLg repo

WSLg code is not in this repository. Fixes to weston, FreeRDP, pulseaudio, or the RDP backend
belong in https://github.com/microsoft/wslg. Use a commit-pinned permalink when referencing files
there so the link does not drift, e.g.
`https://github.com/microsoft/wslg/blob/<commit-sha>/<path>`.
