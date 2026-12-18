---
title: Install and build
description: Everything builds with CMake and clang inside the project's Nix dev shell; the library installs a CMake package other programs can find.
---

## With Nix

The flake provides a clang dev shell with every dependency, and a package.

```sh
nix develop                     # clang, cmake, ninja, glslc, every library
cmake -S . -B build -G Ninja
cmake --build build
```

`nix build` produces `libvw`, one library per service, their headers, shaders and the `vw` command; `nix run` starts `vw`, which starts new projects.

## Start a project

The `vw` command writes a new project, named after its directory, and builds it:

```sh
vw --init my-widget             # CMakeLists.txt, main.cpp, .gitignore; cmake configure + build
vw --init-nix my-widget         # the same with flake.nix: git add, nix flake lock, build in its dev shell
./my-widget/build/my-widget
```

`--init` builds with clang and Ninja when they are installed and points CMake at the vw it came with. Neither overwrites an existing file.

## In a Nix flake project

Without `vw` installed, start from the flake template instead; it has the same files:

```sh
mkdir my-widget && cd my-widget
nix flake init -t github:binarylinuxx/vw
git init && git add -A          # flakes only see tracked files
nix run                         # builds and starts it
nix develop                     # or work on it with cmake by hand
```

To package a shell from a flake you already have, hand it to `vw.lib.mkShell`. It builds your `CMakeLists.txt` with clang, Ninja and glslc, links vw in statically so the package is your shell alone, and drops a local `build/` from the source:

```nix
{
  inputs.vw.url = "github:binarylinuxx/vw";

  outputs = { self, vw }:
    let
      system = "x86_64-linux";
      pkgs = vw.inputs.nixpkgs.legacyPackages.${system};
    in {
      packages.${system}.default = vw.lib.mkShell {
        inherit system;
        pname = "my-shell";
        src = ./.;
        shellDeps = [ pkgs.libnotify ];        # libraries, on top of vw's
        nativeShellDeps = [ pkgs.python3 ];    # build tools, on top of cmake, ninja, glslc
      };
      devShells.${system}.default = self.packages.${system}.default.devShell;
    };
}
```

Every other attribute (`version`, `cmakeFlags`, `postInstall`, `meta`, …) goes straight to `mkDerivation`. `.devShell` is a clang shell with everything the package builds with, for `cmake` by hand.

`facet = true;` builds against vw with [Facet](/facet/introduction/), the declarative view language: `facet_compile()` comes with `find_package(vw)`. Without it nothing of Facet is involved.

For full control, take the overlay instead: it adds `pkgs.vw` and `pkgs.vw-static` next to the rest of nixpkgs, and `find_package(vw)` works as below.

```nix
pkgs = import nixpkgs { inherit system; overlays = [ vw.overlays.default ]; };
# then: buildInputs = [ pkgs.vw-static ]; nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
```

| Flake output | What it is |
| --- | --- |
| `overlays.default` | adds `pkgs.vw` and `pkgs.vw-static` |
| `packages.<system>.default`, `.vw` | the library, headers, CMake package, `vw-shaderc`, examples |
| `packages.<system>.vw-static` | the same with `libvw.a`; overlay name `pkgs.vw-static` |
| `packages.<system>.vw-facet` | vw with Facet; overlay names `pkgs.vw-facet`, `pkgs.vw-static-facet` |
| `devShells.<system>.default` | everything needed to work on vw itself |
| `lib.mkShell` | a CMake shell as a package, vw linked in; `.devShell` to work on it |
| `templates.default` | a CMake project using vw |

## Without Nix

You need a C++23 compiler (clang is what vw is developed with), CMake, Ninja, `pkg-config`, `glslc` (shaderc) and `wayland-scanner`, plus:

| Library | Used for |
| --- | --- |
| Vulkan loader and headers | rendering |
| freetype, fontconfig, harfbuzz | text |
| cairo | SVG drawing, canvases, notification and tray icons |
| pipewire | audio, only with `VW_WITH_PIPEWIRE` |
| libxkbcommon | keyboards |
| pam | lock screens |
| quickjs | JavaScript canvases, only with `VW_WITH_CANVAS` |
| nlohmann_json | compositor IPC |

## Build options

| Option | Default | Effect |
| --- | --- | --- |
| `VW_ALL` | `OFF` | builds everything: every service, the canvas, Facet, the examples and the `vw` command, whatever the other options say |
| `VW_BUILD_EXAMPLES` | `ON` | builds the `vw-example-*` programs from `examples/cpp` |
| `VW_WITH_FACET` | `OFF` | builds [Facet](/facet/setup/): `vw-facetc`, `<vw/facet.hpp>` and `facet_compile()` |
| `VW_STATIC` | `OFF` | builds `libvw.a`, which links into your program: a shell ships as one binary with nothing of vw to install |
| `VW_WITH_<SERVICE>` | `ON` | builds `vw::<service>`, one per [service](#services): `VW_WITH_MPRIS=OFF` leaves MPRIS out of the build |
| `VW_WITH_CANVAS` | `ON` | builds `ui.canvas()` and needs QuickJS; without it `canvas()` throws |
| `VW_BUILD_CLI` | `ON` | builds the `vw` command (`--init`, `--init-nix`) |

## Use it from your project

Install it, or point your project at a checkout:

```cmake
find_package(vw 0.1 REQUIRED)          # an installed libvw
# or: add_subdirectory(path/to/vw vw EXCLUDE_FROM_ALL)
target_link_libraries(my-shell PRIVATE vw::vw)
```

Only `nlohmann_json` leaks into your build; Wayland, Vulkan and the toolkit libraries are private. vw's own shaders are embedded in the library, so there is nothing to install or find at runtime. The package also brings `vw-shaderc` and `vw_compile_shader()` for [your own shaders](/guides/shaders/).

## Services

Each service is its own library, so a program carries only the services it uses. `vw::vw` links all of them with `--as-needed`: one you never call is left out of your binary, and so is the system library behind it. Include the header and use it; there is nothing to list:

```cpp
#include <vw/vw.hpp>        // the core
#include <vw/mpris.hpp>     // only this service ends up in the program
```

To name them yourself, link `vw::core` and the services:

```cmake
find_package(vw REQUIRED COMPONENTS mpris tray)
target_link_libraries(my-bar PRIVATE vw::core vw::mpris vw::tray)
```

| Target | Header | Needs |
| --- | --- | --- |
| `vw::applications` | `<vw/applications.hpp>` | D-Bus |
| `vw::bluetooth` | `<vw/bluetooth.hpp>` | D-Bus (BlueZ) |
| `vw::brightness` | `<vw/brightness.hpp>` | D-Bus (logind) |
| `vw::capture` | `<vw/capture.hpp>` | zwwm or wlr screencopy |
| `vw::greetd` | `<vw/greetd.hpp>` | greetd |
| `vw::hyprland` | `<vw/hyprland.hpp>` | Hyprland |
| `vw::mpris` | `<vw/mpris.hpp>` | D-Bus |
| `vw::network` | `<vw/network.hpp>` | D-Bus (NetworkManager) |
| `vw::notifications` | `<vw/notifications.hpp>` | D-Bus, cairo |
| `vw::pipewire` | `<vw/pipewire.hpp>` | PipeWire |
| `vw::polkit` | `<vw/polkit.hpp>` | D-Bus (polkit) |
| `vw::tray` | `<vw/tray.hpp>` | D-Bus, cairo |
| `vw::upower` | `<vw/upower.hpp>` | D-Bus (UPower) |
| `vw::zwwm` | `<vw/zwwm.hpp>` | zwwm |

Linking a service defines `VW_HAS_<SERVICE>` (and the core defines `VW_HAS_CANVAS` when canvases are built), so `<vw/vw.hpp>` includes only the headers of services you link, and your code can test for them.
