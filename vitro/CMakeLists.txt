cmake_minimum_required(VERSION 3.27)

project(omarchy-hyprland-vitro
  DESCRIPTION "Live 3D window transforms for Hyprland"
  VERSION 0.1.0
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)

set(SRC src/main.cpp src/state.cpp src/transformer.cpp src/dragfx.cpp src/input.cpp src/overview.cpp src/desktop.cpp src/snap.cpp src/recency.cpp src/gesture.cpp src/ui.cpp src/box.cpp src/switcher.cpp src/swsticky.cpp src/carousel.cpp src/settings.cpp src/sampler.cpp src/warm.cpp src/layers.cpp src/gesturebind.cpp src/highlight.cpp)

# Built as vitro.so (no lib prefix).
add_library(vitro SHARED ${SRC})
set_target_properties(vitro PROPERTIES PREFIX "")
# Hyprland exposes inline globals through its headers, so whole-library hidden
# visibility breaks the host API.
target_compile_options(vitro PRIVATE -fno-gnu-unique -Wall -Wno-unused-parameter)

find_package(PkgConfig REQUIRED)
pkg_check_modules(deps REQUIRED IMPORTED_TARGET
  hyprland
  cairo
  glesv2
  libdrm
  libinput
  libudev
  pixman-1
  wayland-server
  xkbcommon
)
target_link_libraries(vitro PRIVATE rt PkgConfig::deps)

install(TARGETS vitro LIBRARY DESTINATION lib/omarchy-hyprland-vitro)
