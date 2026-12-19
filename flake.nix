{
  description = "xtalia: control center for oxwm on X11";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-utils.url = "github:numtide/flake-utils";
    # colors; bump with `nix flake update umbra`
    umbra = {
      url = "github:zexk/umbra";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      flake-utils,
      umbra,
    }:
    flake-utils.lib.eachDefaultSystem (
      system:
      let
        pkgs = nixpkgs.legacyPackages.${system};
        p = umbra.palette;
        hex = c: "0x" + umbra.lib.stripHash c;

        # Font and colors are baked in at build time, see SCOPE.md.
        mkTheme =
          {
            font ? "Tessera Mono",
            fontPx ? 32, # 2x strike
            tabFontPx ? 16,
          }:
          pkgs.writeText "theme.h" ''
            #define FONT_FAMILY "${font}"
            #define FONT_PX ${toString fontPx}
            #define TAB_FONT_PX ${toString tabFontPx}
            #define COL_BG0 ${hex p.backgrounds.bg0}
            #define COL_BG1 ${hex p.backgrounds.bg1}
            #define COL_BG2 ${hex p.backgrounds.bg2}
            #define COL_BG3 ${hex p.backgrounds.bg3}
            #define COL_BG4 ${hex p.backgrounds.bg4}
            #define COL_FG0 ${hex p.foregrounds.fg0}
            #define COL_FG1 ${hex p.foregrounds.fg1}
            #define COL_FG2 ${hex p.foregrounds.fg2}
            #define COL_FG3 ${hex p.foregrounds.fg3}
            #define COL_LINE ${hex p.borders.line}
            #define COL_IRIS ${hex p.accents.iris}
            #define COL_MAUVE ${hex p.accents.mauve}
            #define COL_SUCCESS ${hex p.semantic.success}
            #define COL_WARN ${hex p.semantic.warn}
            #define COL_ERROR ${hex p.semantic.error}
          '';

        deps = with pkgs; [
          libx11
          libxinerama
          cairo
          pango
          libpulseaudio
          libical
          libmpdclient
          gdk-pixbuf
        ];

        mkXtalia =
          themeArgs:
          pkgs.stdenv.mkDerivation {
            pname = "xtalia";
            version = "0.1.0";
            src = ./.;
            nativeBuildInputs = [ pkgs.pkg-config ];
            buildInputs = deps;
            makeFlags = [
              "THEME=${mkTheme themeArgs}"
              "PREFIX=$(out)"
            ];
          };
      in
      {
        packages.default = mkXtalia { };
        lib.mkXtalia = mkXtalia;

        devShells.default = pkgs.mkShell {
          packages =
            with pkgs;
            [
              gcc
              gnumake
              pkg-config
              clang-tools
            ]
            ++ deps;
          THEME = mkTheme { };
        };

        formatter = pkgs.nixfmt;
      }
    );
}
