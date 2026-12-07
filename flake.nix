{
  description = "Development environment for OpenRBX";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      # The client and web service currently build on Linux (x86_64 and aarch64).
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f (import nixpkgs { inherit system; }));
    in
    {
      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          name = "openrbx";

          packages = with pkgs; [
            # Build toolchain: CMake >= 3.25, GCC >= 14, Ninja, Make, Perl.
            cmake
            ninja
            gnumake
            perl
            pkg-config
            git
            gdb

            # clang-format >= 17 (formatting) and clang-tidy (optional linting).
            clang-tools

            # OpenGL / EGL (libGL also provides the EGL headers and library).
            libGL
            mesa

            # X11 development headers used by Qt, GLG3D and Ogre.
            libX11
            libXext
            libXrandr
            libXcursor
            libXi
            libXfixes
            libXScrnSaver
            libXtst
            libXt
            libXmu
            libXaw
            libXpm
            libXxf86vm
            libxcb
            xcbutil
            xcbutilcursor
            xcbutilwm
            xcbutilimage
            xcbutilkeysyms
            xcbutilrenderutil
            libxkbcommon

            # GUI, font and multimedia development headers.
            fontconfig
            freetype
            zlib
            glib
            gtk3
            webkitgtk_4_1
            cups
            pipewire
            libpulseaudio
            alsa-lib
          ];

          shellHook = ''
            echo "OpenRBX dev shell ready (GCC $(gcc -dumpversion), CMake $(cmake --version | head -n1))."
            echo "  Configure: cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo"
            echo "  Build:     cmake --build build"
          '';
        };
      });
    };
}
