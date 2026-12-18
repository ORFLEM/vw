---
title: Установка и сборка
description: Всё собирается CMake и clang внутри dev shell проекта на Nix; библиотека ставит CMake-пакет, который находят другие программы.
---

## С Nix

Флейк даёт dev shell с clang и всеми зависимостями, а также пакет.

```sh
nix develop                     # clang, cmake, ninja, glslc, все библиотеки
cmake -S . -B build -G Ninja
cmake --build build
```

`nix build` собирает `libvw`, по библиотеке на каждый сервис, их заголовки, шейдеры и команду `vw`; `nix run` запускает `vw`, которая создаёт новые проекты.

## Новый проект

Команда `vw` создаёт новый проект, названный по имени папки, и собирает его:

```sh
vw --init my-widget             # CMakeLists.txt, main.cpp, .gitignore; настройка cmake + сборка
vw --init-nix my-widget         # то же плюс flake.nix: git add, nix flake lock, сборка в его dev shell
./my-widget/build/my-widget
```

`--init` собирает clang и Ninja, если они установлены, и указывает CMake на тот vw, с которым пришла команда. Ни одна из команд не перезаписывает существующие файлы.

## В проекте на Nix flake

Без установленного `vw` начните с шаблона флейка — в нём те же файлы:

```sh
mkdir my-widget && cd my-widget
nix flake init -t github:binarylinuxx/vw
git init && git add -A          # флейки видят только файлы под git
nix run                         # собрать и запустить
nix develop                     # или работать с cmake руками
```

Чтобы упаковать оболочку из уже существующего флейка, передайте её в `vw.lib.mkShell`. Он собирает ваш `CMakeLists.txt` с clang, Ninja и glslc, линкует vw статически, чтобы пакет был только вашей оболочкой, и выбрасывает из исходников локальную `build/`:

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
        shellDeps = [ pkgs.libnotify ];        # библиотеки, в дополнение к библиотекам vw
        nativeShellDeps = [ pkgs.python3 ];    # инструменты сборки, в дополнение к cmake, ninja, glslc
      };
      devShells.${system}.default = self.packages.${system}.default.devShell;
    };
}
```

Все остальные атрибуты (`version`, `cmakeFlags`, `postInstall`, `meta`, …) уходят прямо в `mkDerivation`. `.devShell` — это shell с clang и всем, с чем собирается пакет, для работы с `cmake` вручную.

`facet = true;` собирает с vw, в котором есть [Facet](/ru/facet/introduction/) — декларативный язык описания интерфейса: `facet_compile()` приходит вместе с `find_package(vw)`. Без этой опции Facet никак не участвует.

Для полного контроля возьмите overlay: он добавляет `pkgs.vw` и `pkgs.vw-static` к остальному nixpkgs, а `find_package(vw)` работает, как описано ниже.

```nix
pkgs = import nixpkgs { inherit system; overlays = [ vw.overlays.default ]; };
# затем: buildInputs = [ pkgs.vw-static ]; nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
```

| Выход флейка | Что это |
| --- | --- |
| `overlays.default` | добавляет `pkgs.vw` и `pkgs.vw-static` |
| `packages.<system>.default`, `.vw` | библиотека, заголовки, CMake-пакет, `vw-shaderc`, примеры |
| `packages.<system>.vw-static` | то же с `libvw.a`; в overlay — `pkgs.vw-static` |
| `packages.<system>.vw-facet` | vw с Facet; в overlay — `pkgs.vw-facet`, `pkgs.vw-static-facet` |
| `devShells.<system>.default` | всё, что нужно для работы над самим vw |
| `lib.mkShell` | оболочка на CMake как пакет, vw влинкован; `.devShell` — для работы над ней |
| `templates.default` | проект на CMake, использующий vw |

## Без Nix

Нужен компилятор C++23 (vw разрабатывается на clang), CMake, Ninja, `pkg-config`, `glslc` (shaderc) и `wayland-scanner`, а также:

| Библиотека | Для чего |
| --- | --- |
| загрузчик и заголовки Vulkan | отрисовка |
| freetype, fontconfig, harfbuzz | текст |
| cairo | отрисовка SVG, canvas, значки уведомлений и трея |
| pipewire | звук, только с `VW_WITH_PIPEWIRE` |
| libxkbcommon | клавиатуры |
| pam | экраны блокировки |
| quickjs | canvas на JavaScript, только с `VW_WITH_CANVAS` |
| nlohmann_json | IPC композиторов |

## Параметры сборки

| Параметр | По умолчанию | Что делает |
| --- | --- | --- |
| `VW_ALL` | `OFF` | собирает всё: каждый сервис, canvas, Facet, примеры и команду `vw`, что бы ни говорили остальные параметры |
| `VW_BUILD_EXAMPLES` | `ON` | собирает программы `vw-example-*` из `examples/cpp` |
| `VW_WITH_FACET` | `OFF` | собирает [Facet](/ru/facet/setup/): `vw-facetc`, `<vw/facet.hpp>` и `facet_compile()` |
| `VW_STATIC` | `OFF` | собирает `libvw.a`, которая влинковывается в вашу программу: оболочка поставляется одним бинарником, и ставить vw отдельно не нужно |
| `VW_WITH_<SERVICE>` | `ON` | собирает `vw::<service>`, по одному на [сервис](#сервисы): `VW_WITH_MPRIS=OFF` исключает MPRIS из сборки |
| `VW_WITH_CANVAS` | `ON` | собирает `ui.canvas()`, нужен QuickJS; без него `canvas()` бросает исключение |
| `VW_BUILD_CLI` | `ON` | собирает команду `vw` (`--init`, `--init-nix`) |

## Подключение к своему проекту

Установите vw или укажите проекту на исходники:

```cmake
find_package(vw 0.1 REQUIRED)          # установленная libvw
# или: add_subdirectory(path/to/vw vw EXCLUDE_FROM_ALL)
target_link_libraries(my-shell PRIVATE vw::vw)
```

В вашу сборку протекает только `nlohmann_json`; Wayland, Vulkan и библиотеки тулкита приватны. Собственные шейдеры vw встроены в библиотеку, так что во время работы ничего не нужно ставить или искать. Пакет также приносит `vw-shaderc` и `vw_compile_shader()` для [ваших собственных шейдеров](/ru/guides/shaders/).

## Сервисы

Каждый сервис — отдельная библиотека, поэтому программа несёт только те сервисы, которые использует. `vw::vw` линкует их все с `--as-needed`: сервис, который вы ни разу не вызываете, не попадает в бинарник, как и системная библиотека за ним. Подключите заголовок и пользуйтесь — перечислять ничего не нужно:

```cpp
#include <vw/vw.hpp>        // ядро
#include <vw/mpris.hpp>     // в программу попадёт только этот сервис
```

Чтобы указать их явно, линкуйте `vw::core` и нужные сервисы:

```cmake
find_package(vw REQUIRED COMPONENTS mpris tray)
target_link_libraries(my-bar PRIVATE vw::core vw::mpris vw::tray)
```

Сервисы: `vw::applications`, `vw::bluetooth`, `vw::brightness`, `vw::capture`, `vw::greetd`, `vw::hyprland`, `vw::mpris`, `vw::network`, `vw::notifications`, `vw::pipewire`, `vw::polkit`, `vw::tray`, `vw::upower`, `vw::zwwm`; заголовок каждого — `<vw/имя.hpp>`.

Линковка сервиса определяет `VW_HAS_<SERVICE>` (а ядро определяет `VW_HAS_CANVAS`, если canvas собран), поэтому `<vw/vw.hpp>` подключает заголовки только слинкованных сервисов, а ваш код может их проверять.
