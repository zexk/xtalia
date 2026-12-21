# xtalia

Control center for X11: one window with tabs for audio, music, network, bluetooth,
calendar, notifications, power, monitor, services, ports, processes and system, plus a screen grabber and an app launcher.
Talks to PipeWire or PulseAudio, mpd, NetworkManager, BlueZ, systemd and dunst.

![monitor tab](docs/screenshot.png)

## Build

```sh
nix build
./result/bin/xtalia
```

Colors (umbra), font (Tessera Mono) and the services tab's lists are baked in at build time.
From another flake:

```nix
inputs.xtalia.lib.${system}.mkXtalia {
  services = [ "sshd.service" "pipewire*.service" ]; # unit globs, system and user
  sites = [ "example.org" "example.org/docs/" ];     # checked over https
  terminal = "alacritty";                            # runs console programs with -e
}
```

Without nix, `make THEME=path/to/theme.h` with the libraries listed in `Makefile`.

## Use

`xtalia [tab]` opens on a tab, switches to it if already open, or closes the window if that tab
is showing. Bind it to a key in the window manager.

| key | action |
|---|---|
| `H` `L`, `Shift+Tab` `Tab` | previous, next tab |
| `1`-`9`, `0` | jump to tab |
| `j` `k`, `gg` `G` | move, first, last row |
| `Enter` | activate |
| `q`, `Esc` | close |

`xtalia grab` freezes the screen. Hover picks a window, drag picks a region, `Space` the
monitor, `h` `j` `k` `l` move the pointer a pixel. Then:

| key | action |
|---|---|
| `Enter` | copy image |
| `s` | save to `~/Pictures/screenshots` |
| `a` | annotate: `p` pen, `a` arrow, `r` rectangle, `m` marker, `t` text, `x` pixelate, `c` color, `[` `]` size, `u` undo, `Esc` done; copy and save keep the marks |
| `r` | record to `~/Videos/clips` (gpu-screen-recorder on PATH); `xtalia grab` again stops |
| `t` | copy text (tesseract, English and Japanese) |
| `q` | copy QR or barcode contents |
| `c` | copy the color under the pointer |
| `Esc`, right click | back, then quit |

`xtalia launch` lists desktop apps and the commands on `PATH`. Type to filter: letters match
in order with gaps allowed, exact and prefix matches first, then the tightest. A command
followed by arguments, or anything with a `/` in the first word, runs as typed.

| key | action |
|---|---|
| `Enter` | run |
| `Shift+Enter` | run in a terminal |
| `Up` `Down`, `Ctrl` or `Alt` with `j` `k` | move |
| `Tab` | copy the selected name to the input |
| `Ctrl+w`, `Ctrl+u` | delete word, clear |
| `Esc` | close |
