cmake_minimum_required(VERSION 3.25)

project(vw VERSION 0.1.0 LANGUAGES C CXX)

option(VW_ENABLE_SOFTWARE_FALLBACK "Present software Vulkan frames with Wayland shared memory" OFF)

# Each service is its own library, vw::<name>; turn off what a shell does not
# use and neither it nor its dependencies get built.
set(VW_SERVICES applications bluetooth brightness capture greetd hyprland mpris
                network notifications pipewire polkit tray upower zwwm)

# VW_ALL builds everything, whatever the other VW_WITH_* say.
option(VW_ALL "Build every service, the canvas, Facet, the examples and the vw command" OFF)
if(VW_ALL)
  foreach(service IN LISTS VW_SERVICES)
    string(TOUPPER "${service}" upper)
    set(VW_WITH_${upper} ON)
  endforeach()
  foreach(feature VW_WITH_CANVAS VW_WITH_FACET VW_BUILD_EXAMPLES VW_BUILD_CLI)
    set(${feature} ON)
  endforeach()
endif()
foreach(service IN LISTS VW_SERVICES)
  string(TOUPPER "${service}" upper)
  option(VW_WITH_${upper} "Build vw::${service}" ON)
endforeach()
# ui.canvas(): scripts run on QuickJS.
option(VW_WITH_CANVAS "Build the JavaScript canvas widget (needs QuickJS)" ON)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
find_package(Vulkan REQUIRED)
find_package(nlohmann_json REQUIRED)
find_path(PAM_INCLUDE_DIR security/pam_appl.h REQUIRED)
find_library(PAM_LIBRARY pam REQUIRED)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
if(VW_WITH_CANVAS)
  find_path(QUICKJS_INCLUDE_DIR quickjs.h PATH_SUFFIXES quickjs REQUIRED)
  find_library(QUICKJS_LIBRARY quickjs PATH_SUFFIXES quickjs REQUIRED)
endif()
if(VW_WITH_PIPEWIRE)
  pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
endif()
find_program(GLSLC glslc REQUIRED)

set(ZWAYLAND_ROOT "$ENV{ZWAYLAND_ROOT}" CACHE PATH
    "Root containing zwayland-scanner, zwayland, and zwwm-protocols")
if(NOT ZWAYLAND_ROOT)
  message(FATAL_ERROR "Set ZWAYLAND_ROOT or run CMake inside nix develop")
endif()
foreach(component zwayland-scanner zwayland zwwm-protocols)
  if(NOT EXISTS "${ZWAYLAND_ROOT}/${component}/CMakeLists.txt")
    message(FATAL_ERROR "ZWAYLAND_ROOT is missing ${component}: ${ZWAYLAND_ROOT}")
  endif()
endforeach()

# libvw is shared, so statically built dependencies must be PIC.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Disable dependency tests without clobbering this project's BUILD_TESTING.
set(VW_BUILD_TESTING ${BUILD_TESTING})
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_TESTING OFF)
add_subdirectory("${ZWAYLAND_ROOT}/zwayland-scanner" "deps/zwayland-scanner")
add_subdirectory("${ZWAYLAND_ROOT}/zwayland" "deps/zwayland")
add_subdirectory("${ZWAYLAND_ROOT}/zwwm-protocols" "deps/zwwm-protocols")
set(BUILD_TESTING ${VW_BUILD_TESTING})

set(VW_WLR_LAYER_HEADER "${CMAKE_CURRENT_BINARY_DIR}/wlr-layer-shell-unstable-v1-zwayland-client.hpp")
add_custom_command(
  OUTPUT "${VW_WLR_LAYER_HEADER}"
  COMMAND "$<TARGET_FILE:zwayland-scanner>" zwayland-client-header
          "${ZWAYLAND_ROOT}/zwwm-protocols/protocols/wlr-layer-shell-unstable-v1.zxml"
          "${VW_WLR_LAYER_HEADER}"
  DEPENDS zwayland-scanner
          "${ZWAYLAND_ROOT}/zwwm-protocols/protocols/wlr-layer-shell-unstable-v1.zxml"
  VERBATIM)
add_custom_target(vw-protocol-headers DEPENDS "${VW_WLR_LAYER_HEADER}")

# vw-shaderc compiles GLSL into .vws, vw's shader format (src/vws.hpp). It is
# a host tool with no dependencies, exported as vw::shaderc.
add_executable(vw-shaderc tools/vw-shaderc.cpp src/vws.cpp)
add_executable(vw::shaderc ALIAS vw-shaderc)
add_executable(vw-unicodegen EXCLUDE_FROM_ALL tools/vw-unicodegen.cpp)
target_compile_features(vw-unicodegen PRIVATE cxx_std_26)
set_target_properties(vw-shaderc PROPERTIES EXPORT_NAME shaderc)
target_compile_features(vw-shaderc PRIVATE cxx_std_26)
target_compile_options(vw-shaderc PRIVATE -Wall -Wextra -Wpedantic)
# Where `#include <vw/shader.glsl>` resolves: the source tree, then the install.
target_compile_definitions(vw-shaderc PRIVATE
  VW_SHADER_INCLUDE_DIRS="${CMAKE_CURRENT_SOURCE_DIR}/include:${CMAKE_INSTALL_FULL_INCLUDEDIR}")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/VwShaders.cmake")

# The built-in shaders, compiled to .vws and embedded into libvw.
set(VW_SHADER_NAMES rounded_rect raster)
set(VW_SHADER_OUTPUTS)
foreach(shader IN LISTS VW_SHADER_NAMES)
  vw_compile_shader(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/shaders/${shader}.vws"
                    SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader}.comp")
  list(APPEND VW_SHADER_OUTPUTS "${CMAKE_CURRENT_BINARY_DIR}/shaders/${shader}.vws")
endforeach()
add_custom_target(vw-shaders DEPENDS ${VW_SHADER_OUTPUTS})

# vw_embed(<header> <file> <symbol>): the file's bytes as a C++ array.
function(vw_embed header input symbol)
  add_custom_command(
    OUTPUT "${header}"
    COMMAND "${CMAKE_COMMAND}" -DINPUT=${input} -DOUTPUT=${header} -DNAME=${symbol}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/VwEmbed.cmake"
    DEPENDS "${input}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/VwEmbed.cmake"
    VERBATIM)
endfunction()
set(VW_SHADER_HEADERS)
foreach(shader IN LISTS VW_SHADER_NAMES)
  vw_embed("${CMAKE_CURRENT_BINARY_DIR}/embed/${shader}_vws.hpp"
           "${CMAKE_CURRENT_BINARY_DIR}/shaders/${shader}.vws" ${shader}_vws)
  list(APPEND VW_SHADER_HEADERS "${CMAKE_CURRENT_BINARY_DIR}/embed/${shader}_vws.hpp")
endforeach()

# libvw: the C++ API (vw/vw.hpp). Wayland, Vulkan and the toolkit libraries
# are private, so consumers only need nlohmann_json.
# A static libvw links into the program itself: a shell ships as one binary
# with no libvw to install. Only system libraries stay shared.
option(VW_STATIC "Build libvw as a static library" OFF)
if(VW_STATIC)
  set(VW_LIBRARY_TYPE STATIC)
else()
  set(VW_LIBRARY_TYPE SHARED)
endif()
add_library(vw_core ${VW_LIBRARY_TYPE}
  src/animation.cpp
  src/app.cpp
  src/auth.cpp
  src/outputs.cpp
  src/host.cpp
  src/icon.cpp
  src/image.cpp
  src/image_decode.cpp
  src/ipc.cpp
  src/process.cpp
  src/renderer.cpp
  src/scene.cpp
  src/svg.cpp
  src/text.cpp
  src/text_engine.cpp
  src/bidi.cpp
  src/linebreak.cpp
  src/ui.cpp
  src/vws.cpp
  src/webp_decode.cpp
  src/roles/layer.cpp
  src/roles/lock.cpp
  src/roles/role.cpp
  src/roles/toplevel.cpp
  src/wayland.cpp
  ${VW_SHADER_HEADERS})
add_library(vw::core ALIAS vw_core)
set_target_properties(vw_core PROPERTIES
  OUTPUT_NAME vw
  EXPORT_NAME core
  VERSION "${PROJECT_VERSION}"
  SOVERSION "${PROJECT_VERSION_MAJOR}")
add_dependencies(vw_core vw-shaders vw-protocol-headers zwwm_protocol_headers)
target_include_directories(vw_core
  PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
         "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
  PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" ${PAM_INCLUDE_DIR})
target_link_libraries(vw_core
  PUBLIC nlohmann_json::nlohmann_json
  PRIVATE
    Vulkan::Vulkan
    PkgConfig::FREETYPE
    PkgConfig::FONTCONFIG
    PkgConfig::HARFBUZZ
    PkgConfig::XKBCOMMON
    PkgConfig::CAIRO
    ${PAM_LIBRARY}
    ${CMAKE_DL_LIBS}
    $<BUILD_INTERFACE:zwayland-client>
    $<BUILD_INTERFACE:zwwm::protocol_metadata>)
if(VW_WITH_CANVAS)
  target_include_directories(vw_core SYSTEM PRIVATE ${QUICKJS_INCLUDE_DIR})
  target_link_libraries(vw_core PRIVATE ${QUICKJS_LIBRARY})
  target_sources(vw_core PRIVATE src/canvas.cpp)
  target_compile_definitions(vw_core PUBLIC VW_HAS_CANVAS=1)
endif()
if(VW_STATIC)
  # zwayland is built here and never installed: compile its client into
  # libvw.a, so programs linking vw::vw find every symbol.
  foreach(dependency zwayland-client zwayland-wire)
    get_target_property(directory ${dependency} SOURCE_DIR)
    get_target_property(sources ${dependency} SOURCES)
    list(TRANSFORM sources PREPEND "${directory}/")
    target_sources(vw_core PRIVATE ${sources})
  endforeach()
endif()
# Built-in shaders are compiled into renderer.cpp; VW_SHADER_DIR can point
# at newer .vws files while working on them.
if(VW_ENABLE_SOFTWARE_FALLBACK)
  target_compile_definitions(vw_core PRIVATE VW_ENABLE_SOFTWARE_FALLBACK=1)
endif()
target_compile_definitions(vw_core PRIVATE VW_VERSION="${PROJECT_VERSION}"
  # Shaders compiled at runtime find <vw/shader.glsl> here.
  VW_SHADER_INCLUDE_DIRS="${CMAKE_CURRENT_SOURCE_DIR}/include:${CMAKE_INSTALL_FULL_INCLUDEDIR}")
target_compile_options(vw_core PRIVATE -Wall -Wextra -Wpedantic)

# Services: one library each, vw::<name>, built with VW_WITH_<NAME>. Linking
# one defines VW_HAS_<NAME>, which <vw/vw.hpp> uses to include its header.
set(VW_INSTALL_TARGETS vw_core)
set(VW_INSTALL_HEADERS
  include/vw/animation.hpp include/vw/app.hpp include/vw/host.hpp include/vw/icon.hpp
  include/vw/image.hpp include/vw/ipc.hpp include/vw/outputs.hpp include/vw/process.hpp
  include/vw/scene.hpp include/vw/text.hpp include/vw/ui.hpp include/vw/vw.hpp
  include/vw/shader.glsl)
set(VW_BUILT_COMPONENTS)

function(vw_component name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "DBUS" "" "LIBRARIES")
  string(TOUPPER "${name}" upper)
  add_library(vw_${name} ${VW_LIBRARY_TYPE} src/${name}.cpp)
  add_library(vw::${name} ALIAS vw_${name})
  set_target_properties(vw_${name} PROPERTIES
    OUTPUT_NAME vw-${name}
    EXPORT_NAME ${name}
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}")
  target_link_libraries(vw_${name} PUBLIC vw_core PRIVATE ${arg_LIBRARIES})
  if(arg_DBUS)
    target_link_libraries(vw_${name} PRIVATE vw_dbus)
  endif()
  target_include_directories(vw_${name} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(vw_${name} PUBLIC VW_HAS_${upper}=1)
  target_compile_options(vw_${name} PRIVATE -Wall -Wextra -Wpedantic)
  set(VW_INSTALL_TARGETS ${VW_INSTALL_TARGETS} vw_${name} PARENT_SCOPE)
  set(VW_INSTALL_HEADERS ${VW_INSTALL_HEADERS} include/vw/${name}.hpp PARENT_SCOPE)
  set(VW_BUILT_COMPONENTS ${VW_BUILT_COMPONENTS} ${name} PARENT_SCOPE)
endfunction()

set(VW_DBUS_COMPONENTS applications bluetooth brightness mpris network notifications polkit tray upower)
set(VW_NEEDS_DBUS OFF)
foreach(component IN LISTS VW_DBUS_COMPONENTS)
  string(TOUPPER "${component}" upper)
  if(VW_WITH_${upper})
    set(VW_NEEDS_DBUS ON)
  endif()
endforeach()
if(VW_NEEDS_DBUS)
  # The D-Bus connection the D-Bus services share; it has no public header.
  add_library(vw_dbus ${VW_LIBRARY_TYPE} src/dbus.cpp)
  add_library(vw::dbus ALIAS vw_dbus)
  set_target_properties(vw_dbus PROPERTIES
    OUTPUT_NAME vw-dbus
    EXPORT_NAME dbus
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}")
  target_link_libraries(vw_dbus PUBLIC vw_core)
  target_compile_options(vw_dbus PRIVATE -Wall -Wextra -Wpedantic)
  list(APPEND VW_INSTALL_TARGETS vw_dbus)
endif()

if(VW_WITH_APPLICATIONS)
  vw_component(applications DBUS)
endif()
if(VW_WITH_BLUETOOTH)
  vw_component(bluetooth DBUS)
endif()
if(VW_WITH_BRIGHTNESS)
  vw_component(brightness DBUS)
endif()
if(VW_WITH_CAPTURE)
  vw_component(capture LIBRARIES $<BUILD_INTERFACE:zwayland-client> $<BUILD_INTERFACE:zwwm::protocol_metadata>)
  add_dependencies(vw_capture zwwm_protocol_headers)
endif()
if(VW_WITH_GREETD)
  vw_component(greetd)
endif()
if(VW_WITH_HYPRLAND)
  vw_component(hyprland)
endif()
if(VW_WITH_MPRIS)
  vw_component(mpris DBUS)
endif()
if(VW_WITH_NETWORK)
  vw_component(network DBUS)
endif()
if(VW_WITH_NOTIFICATIONS)
  vw_component(notifications DBUS LIBRARIES PkgConfig::CAIRO)
endif()
if(VW_WITH_PIPEWIRE)
  vw_component(pipewire LIBRARIES PkgConfig::PIPEWIRE)
endif()
if(VW_WITH_POLKIT)
  vw_component(polkit DBUS)
endif()
if(VW_WITH_TRAY)
  vw_component(tray DBUS LIBRARIES PkgConfig::CAIRO)
endif()
if(VW_WITH_UPOWER)
  vw_component(upower DBUS)
endif()
if(VW_WITH_ZWWM)
  vw_component(zwwm LIBRARIES $<BUILD_INTERFACE:zwayland-client> $<BUILD_INTERFACE:zwwm::protocol_metadata>)
  add_dependencies(vw_zwwm zwwm_protocol_headers)
endif()

if(VW_STATIC)
  # Lets a program linking with --gc-sections drop what it never calls.
  foreach(target IN LISTS VW_INSTALL_TARGETS)
    target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
  endforeach()
endif()

# vw::vw: the core and every service this build has. A service ends up in the
# program only when the program uses it: --as-needed drops the rest.
add_library(vw_all INTERFACE)
add_library(vw::vw ALIAS vw_all)
set_target_properties(vw_all PROPERTIES EXPORT_NAME vw)
target_link_options(vw_all INTERFACE "LINKER:--as-needed")
target_link_libraries(vw_all INTERFACE vw_core)
foreach(component IN LISTS VW_BUILT_COMPONENTS)
  target_link_libraries(vw_all INTERFACE vw_${component})
endforeach()
list(APPEND VW_INSTALL_TARGETS vw_all)
message(STATUS "vw services: ${VW_BUILT_COMPONENTS}")

install(TARGETS ${VW_INSTALL_TARGETS} vw-shaderc EXPORT vwTargets
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
  RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES ${VW_INSTALL_HEADERS} DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/vw")

include(CMakePackageConfigHelpers)
install(EXPORT vwTargets NAMESPACE vw:: DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vw")
configure_package_config_file(cmake/vwConfig.cmake.in "${CMAKE_CURRENT_BINARY_DIR}/vwConfig.cmake"
  INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vw")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/vwConfigVersion.cmake"
  COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/vwConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/vwConfigVersion.cmake"
              "${CMAKE_CURRENT_SOURCE_DIR}/cmake/VwShaders.cmake"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vw")

option(VW_BUILD_EXAMPLES "Build the C++ examples" ON)
if(VW_BUILD_EXAMPLES)
  set(VW_EXAMPLE_bar hyprland)
  set(VW_EXAMPLE_launcher applications)
  set(VW_EXAMPLE_dock applications)
  set(VW_EXAMPLE_status bluetooth brightness network tray upower)
  foreach(example bar launcher tasks status clock dock power calendar calculator cava)
    set(services ${VW_EXAMPLE_${example}})
    set(missing ${services})
    list(REMOVE_ITEM missing ${VW_BUILT_COMPONENTS})
    if(missing)
      continue()
    endif()
    add_executable(vw-example-${example} examples/cpp/${example}.cpp)
    target_link_libraries(vw-example-${example} PRIVATE vw::vw)
    # Props are designated initializers that omit defaulted fields on purpose.
    target_compile_options(vw-example-${example} PRIVATE -Wall -Wextra -Wpedantic
      -Wno-missing-designated-field-initializers)
  endforeach()
endif()

# Facet compiles .facet views to C++ on vw: vw-facetc, <vw/facet.hpp> and
# facet_compile(). Off by default; nothing else in vw needs it.
option(VW_WITH_FACET "Build Facet, the declarative view language" OFF)
if(VW_WITH_FACET)
  add_subdirectory(facet)
  install(FILES include/vw/facet.hpp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/vw")
  install(FILES cmake/VwFacet.cmake DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/vw")
endif()
# The vw command: starts projects with --init and --init-nix.
option(VW_BUILD_CLI "Build the vw command" ON)
if(VW_BUILD_CLI)
  set(VW_TEMPLATE_HEADERS)
  foreach(file CMakeLists.txt main.cpp .gitignore flake.nix)
    string(MAKE_C_IDENTIFIER "template_${file}" symbol)
    vw_embed("${CMAKE_CURRENT_BINARY_DIR}/embed/${symbol}.hpp"
             "${CMAKE_CURRENT_SOURCE_DIR}/templates/default/${file}" ${symbol})
    list(APPEND VW_TEMPLATE_HEADERS "${CMAKE_CURRENT_BINARY_DIR}/embed/${symbol}.hpp")
  endforeach()
  add_executable(vw src/init.cpp src/main.cpp ${VW_TEMPLATE_HEADERS})
  target_include_directories(vw PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(vw PRIVATE VW_VERSION="${PROJECT_VERSION}")
  target_compile_options(vw PRIVATE -Wall -Wextra -Wpedantic)
  install(TARGETS vw RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
install(DIRECTORY examples/cpp/ DESTINATION "${CMAKE_INSTALL_DATADIR}/vw/examples/cpp" FILES_MATCHING PATTERN "*.cpp")
