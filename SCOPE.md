# Scope

xtalia is a control center for X11: one window with tabs, opened by keybind, written against
oxwm but tied to no window manager. It covers what the rest of the setup has no UI for. The bar,
dunst, slock with xss-lock and dmenu stay as they are, and xtalia talks to them instead of
replacing them. `xtalia grab` replaces `shot` and `clip`: one overlay for screenshots,
recording, OCR, QR codes and the color picker. `xtalia launch` replaces `dmenu_run`; dmenu
stays for scripts that pipe a list into it.

## Look

Same as the rest of the desktop: Tessera Mono bitmap strikes (2x for content, 1x for the tab
bar), with Ark Pixel 12px for CJK and Unifont for anything it lacks. Umbra colors, flat
rectangles, 3 px iris frame like dunst and oxwm borders. Selection is iris background with bg0
text, like dmenu.

## Shell

- One override-redirect window, centered on the monitor under the pointer.
- `xtalia [tab]` opens on a tab. Calling it while open switches to that tab, or closes the
  window when the tab is already shown. One process per open window, coordinated over a unix
  socket in `$XDG_RUNTIME_DIR`.
- Vim keys: `H` and `L` (or `Tab` and `Shift+Tab`) switch tabs, `1`-`9` and `0` jump, `hjkl` move
  inside a tab, `gg` and `G` go to the first and last row, `Enter`
  activates, `q` or `Esc` closes. Mouse works too.
- Colors and font come from the nix build. No runtime config file.
- Stack: C99, xlib, cairo, pango, GLib with GDBus, libpulse, libical, libmpdclient, gdk-pixbuf.

## Tabs

| tab | v1 | backend |
|---|---|---|
| audio | sinks and sources: default, volume, mute. Per-app streams: volume, mute | libpulse (pipewire-pulse) |
| music | now playing with album art, queue, library search, playback controls | mpd via libmpdclient |
| network | wifi on/off, scan list with signal and security, connect with PSK prompt, forget, current SSID and IP, VPN up/down | NetworkManager over D-Bus |
| bluetooth | power, scan, paired list, connect and disconnect, battery, pairing agent with PIN confirm | BlueZ over D-Bus |
| calendar | month grid, events for the selected day, upcoming list | `.ics` files under `~/.local/share/calendars` (or `$XTALIA_CALENDARS`), libical |
| notifications | dunst history, clear, do-not-disturb toggle | `dunstctl` |
| power | lock, logout, suspend, reboot, poweroff, with confirm | logind over D-Bus, `loginctl lock-session` |
| monitor | cpu, ram, amdgpu, temperatures, disk, network, short history graphs | `/proc`, `/sys`, hwmon |
| services | watched units with state, other failed units, timers with next and last run, https reachability of own sites; restart, start and stop with confirm | systemd over D-Bus (system and user), `curl` |
| ports | every listening socket with its owner, and whether it is local, firewalled or open to the network | `/proc/net`, `/proc/*/fd`, the NixOS firewall script |
| processes | own processes, or everyone's with `a`, by cpu or memory, filtered with `/`; SIGTERM `x` or SIGKILL `X` with confirm | `/proc` |
| system | distro, kernel, uptime, host, NixOS generation, flake rev | `/etc/os-release`, `/run/current-system` |

## Not now

Moving streams between devices, enterprise wifi, bluetooth file transfer, writing calendar
events and reminders, a notification daemon of its own, a process list, a home tab, and a bar.
A bar needs oxwm to publish tag state (`_NET_CURRENT_DESKTOP`, `_NET_WM_DESKTOP`) and honor
struts, which it does not do yet.
