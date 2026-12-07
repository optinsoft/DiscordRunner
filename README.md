# DiscordRunner

A tray utility that launches the desktop Discord client with all of its traffic routed
through a SOCKS5 proxy. The official client has no proxy support
and strips proxy settings from the environment, so traffic is redirected at the IP level
through a virtual **Wintun** adapter.

After the tunnel starts, the utility sits in the tray until an explicit "Exit"
(right-click the icon). When launched with its own window (double-click) the console
is hidden and the log goes to `%LOCALAPPDATA%\DiscordRunner\DiscordRunner.log`;
when launched from a console the log goes there instead. When Discord closes, a notification appears but
the tunnel stays up until the utility is closed.

## Usage

```
DiscordRunner.exe socks5://127.0.0.1:9050
DiscordRunner.exe socks5://user:pass@1.2.3.4:1080
DiscordRunner.exe 1.2.3.4:1080          # works without the scheme too
```

Parameters:

| Parameter | Description |
|---|---|
| `[socks5-proxy]` | `socks5://[user:pass@]host[:port]` or `host:port`; can be omitted if set in the config |
| `--no-udp` | do not tunnel UDP (voice calls require UDP ASSOCIATE support on the SOCKS5 server) |
| `--listen N` | local relay port (default 7800) |
| `--save` | save the current effective settings to the config |
| `--no-notify` | disable the "Discord closed" notification (also via the config: `"notify": false`) |
| `--no-launch` | do not start Discord automatically (start it from the tray menu; also via the config: `"launch": false`) |
| `--lang en\|ru` | UI language (default `en`; also via the config: `"lang": "ru"`) |
| `--verbose` | log direct (non-target) traffic as well |
| `--console` | keep the console visible (log to the console instead of `%LOCALAPPDATA%\DiscordRunner\DiscordRunner.log`) |
| `--help`, `-h` | show the help and exit (exit code 0, no tunnel started) |
| `--install-task` | register a scheduled task `DiscordRunner` (runs elevated without a UAC prompt). By default it also auto-starts at logon; add `--task-manual` for a demand-only task |
| `--task-manual` | together with `--install-task`: no logon trigger, manual start only (`schtasks /run /tn DiscordRunner` or a shortcut) |
| `--remove-task` | remove the scheduled task |

After the tunnel starts, it launches `%LOCALAPPDATA%\Discord\Update.exe
--processStart Discord.exe` and keeps working while at least one process of the chain
(`Update.exe`/`Discord.exe` from the install directory) is alive, or until you exit via
the tray. Elevation is requested on demand (see "UAC" below), so `--help`, argument
errors and duplicate launches run without any prompts.

### Tray menu

```
Processes                    ▸   ← name + PID for every process of the chain;
────────────────────────────        a checkmark = it has tunneled connections
Tunnel running                  ← tunnel status indicator (green/red circle)
────────────────────────────
Start Discord                   ← enabled only when the tunnel is up and Discord is not running
────────────────────────────
Exit
```

### Configuration (`DiscordRunner.json`)

The file lives in `%LOCALAPPDATA%\DiscordRunner\` and is created automatically on
first run:

```json
{
  "proxy": "socks5://127.0.0.1:1080",
  "listen": 7800,
  "no_udp": false,
  "notify": true,
  "launch": true,
  "lang": "en"
}
```

- `proxy` — the SOCKS5 proxy (`socks5://[user:pass@]host[:port]`); credentials are stored
  in plain text - restrict access to the file.
- `listen` — the local relay port (TCP and UDP).
- `no_udp` — true to not tunnel UDP.
- `notify` — false to hide the "Discord closed" notification (default true).
- `launch` — false so that DiscordRunner does not start Discord itself; launch it from
  the tray menu instead (default true).
- `lang` — UI language: `"en"` (default) or `"ru"`.

Priority: **command line > DiscordRunner.json > built-in defaults**. A subsequent run
without parameters takes everything from the config.

### The local relay port (`--listen N`)

`--listen N` sets the port of the **local relay** - the core of the whole scheme:

1. The redirector intercepts outbound traffic and **reflects** it back into the tunnel
   as an incoming packet - with the sender rewritten to the original server, but with the
   destination port set to the **local relay port** (7800 by default).
2. DiscordRunner listens on this port (TCP and UDP, dual-stack) and "accepts" those
   reflected connections.
3. For every accepted connection `redir_lookup()` restores the real destination and
   decides: SOCKS5 or direct.

So `--listen N` is the number of the "door" through which all intercepted traffic enters
the relay. It is not the SOCKS5 server port (that is part of `proxy`) and not a Discord
port - a purely internal detail, but a mandatory one: if nothing listens on this port,
the tunnel starts fine and all traffic dies on the reflected packets.

TCP and UDP share the same number: `7800/tcp` carries reflected TCP connections,
`7800/udp` reflected datagrams - separate sockets that do not conflict with each other.

**When to change it** - for exactly two reasons:

1. The port is taken by something else on this machine: `bind` fails and the utility
   starts with the red status "Tunnel: port busy". Pick another one:
   `--listen 7900` or `"listen": 7900` in the config.
2. A second DiscordRunner instance - it will not start on the same port (by design:
   two relays must not run simultaneously).

Check whether a port is free before starting:

```powershell
netstat -ano | findstr :7800
```

(empty = free)

**Choosing a value:** any free port in 1024-65535. Windows has no "privileged" ports
below 1024, but still avoid well-known ones (53, 88, 445, 3389...). Do not pick ports
from the 20000-59999 range: the redirector uses it for the pseudo ports (`xport`) of
reflected packets - there is no direct conflict (pseudo ports are not bound anywhere),
but overlapping with real client source ports makes diagnostics less clean. A sensible
range: **7000-7999, 10000-20000**.

**Security:** the port listens on `::` (dual-stack), so it is reachable "inward" on the
machine. A local process connecting to `127.0.0.1:7800` gets a connection that
`redir_lookup()` does not recognize (there is no matching reflected flow) and it is
closed instantly. Forging the source as `(server_address, xport)` from outside is not
possible - such a packet must arrive through the Wintun adapter with a valid reverse
record in the redirector's flow table. So the port is not a vulnerability, but there is
no reason to make it prominent either.

Where the value shows up: the config key `"listen"`, the startup log line
"Local relay port: 7800", and Windows Firewall rules (if inbound connections to this
port from the Wintun network get blocked, allow `DiscordRunner.exe` - see "Limitations").

### Localization

UI strings (menu, tray icon, notifications, statuses, help, config messages) live in the
`src/i18n.cpp` table (two arrays: EN default and RU), identifiers in `src/i18n.h`.
The language is selected via `"lang"` in the config or `--lang` and applied before the UI
is built. The diagnostic log (connection log, SOCKS5 protocol errors, crash reports) is
deliberately English - this makes troubleshooting and bug reports easier.

### Why and when the UAC prompt appears

Starting the tunnel requires administrator rights, because the utility:

1. creates a **Wintun virtual adapter** (Wintun driver installation and adapter creation
   are privileged operations);
2. adds system-wide **IP routes** (`0.0.0.0/1 + 128.0.0.0/1` for IPv4, `::/1 + 8000::/1`
   for IPv6) and interface addresses.

The manifest is `asInvoker`, so the process starts **without** elevation and the UAC
prompt appears **on demand only** - at the moment the tunnel is actually started:

- no UAC: `--help`, argument errors, `--install-task`/`--remove-task` (they re-launch
  themselves elevated only when needed), a second instance, config editing;
- UAC once per launch: right before the Wintun adapter is created.

If the prompt is declined, the utility keeps running in the tray with the red tunnel
status, and "Start Discord" stays disabled. Utilities that never show such a prompt
usually install a service or a driver once during installation (WireGuard, Tailscale).

### `--install-task` / `--remove-task`: launching without the prompt

The standard compromise without writing a full Windows service is a **scheduled task**.
The task is registered once (this single action requires one UAC confirmation) and then
launches the utility already elevated - no more prompts:

Two modes:

```
DiscordRunner.exe --install-task                # auto-start at logon (default)
DiscordRunner.exe --install-task --task-manual  # manual start only
DiscordRunner.exe --remove-task                 # unregister
```

What the created `DiscordRunner` task does in both modes:

- runs the utility **elevated** (RunLevel HIGHEST) - no UAC prompt on subsequent launches;
- if the utility is closed via the tray (or killed), the task does not restart it
  automatically - run it again via the task or a shortcut.

Mode differences:

- **default (logon trigger)** - nothing to do at all: at every sign-in the tunnel starts
  itself right after you sign in;
- **`--task-manual` (no trigger)** - the task never starts on its own; launch it on demand
  with `schtasks /run /tn DiscordRunner` - a desktop shortcut with this command works as
  a "launch without prompts" button.

Either way:

- `--install-task` is safe to run again - it recreates the task, picking up the new exe
  path if the program was moved; switching modes also just means re-running
  `--install-task` (with or without `--task-manual`);
- the "Exit" tray item still stops the tunnel completely (until the next logon or the
  next manual run of the task).

A full Windows service (starting before logon, automatic restart on crash) would be the
next step if such requirements appear; for a single user the task covers everything.

## Build

Requires: Visual Studio (MSVC), CMake and [wintun-0.14.1.zip](https://www.wintun.net)
(only `wintun.dll` is needed; no sources or `wintun.h` - the DLL is loaded dynamically).

```
cmake -B build -A x64 -DWINTUN_DIR=C:/Projects/wintun
cmake --build build --config Release
```

`wintun.dll` is copied next to `DiscordRunner.exe` automatically.

### Installer (NSIS)

The installer script lives in `installer/setup.nsi` (NSIS 3, Unicode). Compile it after
the build; 64-bit Windows is required (checked at startup) - the app itself is built
x64-only:

```
makensis installer\setup.nsi
```

The result is `installer/Output/DiscordRunner-1.0.0-x64-setup.exe` - a **per-user
installer**: it installs into `%LOCALAPPDATA%\DiscordRunner` and requires **no UAC**
during installation or uninstallation (like modern Electron apps). It installs
`DiscordRunner.exe` + `wintun.dll` and creates Start Menu shortcuts. Components:

- **Desktop shortcut + scheduled task (manual start)** - checked by default: registers
  the task in **manual mode** (one UAC confirmation, the app self-elevates) and creates
  the matching desktop shortcut; the task runs elevated, no UAC afterwards;
- **Auto-start at logon** - unchecked by default: switches the task to the logon-trigger
  mode (re-registers it). Requires the component above.

Switching modes later is just `DiscordRunner.exe --install-task [--task-manual]`. Uninstalling stops a running instance (best effort), removes the scheduled
task, the shortcuts, the files and the "Apps & features" entry; the per-user data
(`%LOCALAPPDATA%\DiscordRunner` - config and log) is kept on purpose.

## How it works

1. **The redirector (Wintun backend, `src/redirector_wintun.c`)** creates a virtual adapter
   and adds `0.0.0.0/1 + 128.0.0.0/1` routes (the same for IPv6) - all outbound traffic
   enters the tunnel. Intercepted packets are **reflected back into the tunnel as incoming**
   to the local relay port: the sender is rewritten to the original destination with an
   allocated pseudo port (`xport`). TCP is terminated by the OS itself.
2. **The local relay** (`src/proxy.cpp`) listens on TCP and UDP port 7800. For every
   connection/datagram it restores the real port via `redir_lookup()` using
   `(server_address, xport)`:
   - `is_target == 1` (the process image lives in `%LOCALAPPDATA%\Discord\`) - the
     connection goes to the **SOCKS5 proxy** (for UDP - `UDP ASSOCIATE`). Targets are
     identified by the image path, not the name, so the whole launch chain goes through
     the proxy: `Update.exe`, its child processes, `Discord.exe` from `app-<version>\`
     and other exes of that folder;
   - `is_target == 0` (all other system traffic) - connects **directly**.
3. The relay binds its own outbound sockets to the physical interface
   (`IP_UNICAST_IF`/`IPV6_UNICAST_IF`, the index comes from `redir_physical_ifindex()`),
   otherwise they would be routed back into the tunnel (the redirector drops packets of
   its own process as loop protection).
4. Relay replies go through the tunnel from the local port; the redirector recognizes them
   by the source port and unwraps them into a "server reply" for the application.
5. **IPv4 is preferred**: IPv6 `/1` routes are installed only when the machine has a
   usable IPv6 default route on a physical interface. Otherwise all traffic (including
   v6 DNS answers) resolves to IPv4 dial-outs - no blackholed IPv6 dials.
6. Discord is started; when it exits, the adapter, addresses and routes are removed.

## Limitations

- Administrator rights are required; running alongside other VPN/tunnel utilities is
  not supported (routing conflicts).
- **All system traffic** flows through the relay: non-target traffic goes directly, but
  still passes through the utility process (an inherent property of the Wintun backend -
  it knows nothing about processes).
- Discord voice calls use UDP; the SOCKS5 server must support `UDP ASSOCIATE` for them.
  Without it use `--no-udp` (chat/images work, voice does not).
- ICMP (ping) does not work through the tunnel.
- If Windows Firewall blocks inbound connections to port 7800 from the Wintun network,
  see the "Windows Firewall" section below.

## Windows Firewall

The local relay **accepts inbound connections** on the `listen` port (7800 by default):
all intercepted traffic is reflected back into the Wintun network and arrives at the
relay as inbound connections with the original server as the source.

Windows Firewall rules are **per executable path**. A freshly installed copy at a new
path (e.g. after a per-user install, or after moving the exe) has no allow rule, so
inbound connections from the Wintun network get dropped **silently**: the tunnel is up,
`target pid=... -> socks5` lines appear in the log, but no `tcp ... -> socks5` lines ever
show up, and Discord cannot connect.

Note: when the firewall shows its "Allow DiscordRunner to communicate..." prompt on the
first launch, **closing the window (or pressing Cancel) makes Windows create a permanent
Block rule** for that exe path - the classic cause of "the tunnel is up, the log looks
fine, but nothing connects".

**Check** (run elevated):

```powershell
Get-NetFirewallRule -Direction Inbound |
    Where-Object { $_.Program -like "*DiscordRunner*" } | Format-List DisplayName, Program, Action
```

If a **Block** rule shows up, delete it and then create an allow rule:

```powershell
Get-NetFirewallRule -Direction Inbound |
    Where-Object { $_.Program -like "*DiscordRunner*" -and $_.Action -eq "Block" } |
    Remove-NetFirewallRule

then create the allow rule below.

New-NetFirewallRule -DisplayName "DiscordRunner Relay" `
    -Direction Inbound -Program "$env:LOCALAPPDATA\DiscordRunner\DiscordRunner.exe" `
    -Action Allow -Profile Any
```

(or `wf.msc` -> Inbound Rules -> New Rule -> Program -> `DiscordRunner.exe` -> Allow.)

Notes:

- the rule is per-path: repeat it for the build directory copy if you run both;
- outbound connections are not affected (the default outbound policy is Allow);
- the utility does **not** manage firewall rules itself.

## Structure

```
DiscordRunner/
├── CMakeLists.txt
├── README.md               ← this file (English)
├── README-ru.md            ← documentation in Russian
├── installer/setup.nsi     ← NSIS installer script
├── tools/gen_icon.py       ← tray/exe icon generator
└── src/
    ├── main.cpp            ← CLI/config, tray, launching Discord, monitoring
    ├── proxy.cpp/.h        ← local SOCKS5 relay
    ├── i18n.cpp/.h         ← localization (en/ru)
    ├── redirector_wintun.c ← Wintun redirector
    ├── redirector.h        ← redirector API
    ├── app.ico / app.rc    ← icon and version info
    └── app.manifest        ← asInvoker (elevation on demand)
```

## Author

Vitaly Yakovlev, [optinsoft](https://github.com/optinsoft)

## License

See [LICENSE](LICENSE).
