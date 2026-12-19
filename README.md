# xtalia

Control center for oxwm on X11: one window with tabs for audio, music, network, bluetooth,
calendar, notifications, power, monitor, services, ports and system.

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
