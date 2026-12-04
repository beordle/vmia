cmake_minimum_required(VERSION 3.22)
project(vmia_qt_gpu LANGUAGES C CXX)

find_package(Qt6 REQUIRED COMPONENTS Gui Quick)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(protocol ${CMAKE_CURRENT_SOURCE_DIR}/../wayland/protocols/vmia-gpu-lifecycle-v1.xml)
add_custom_command(OUTPUT gpu-lifecycle.h gpu-lifecycle.c
    COMMAND ${WAYLAND_SCANNER} client-header ${protocol} gpu-lifecycle.h
    COMMAND ${WAYLAND_SCANNER} private-code ${protocol} gpu-lifecycle.c
    DEPENDS ${protocol})

add_library(vmia-gpu-recovery MODULE recovery.cpp gpu-lifecycle.c gpu-lifecycle.h)
set_target_properties(vmia-gpu-recovery PROPERTIES AUTOMOC ON)
target_compile_features(vmia-gpu-recovery PRIVATE cxx_std_17)
target_compile_options(vmia-gpu-recovery PRIVATE -Wall -Wextra -Werror)
target_include_directories(vmia-gpu-recovery PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(vmia-gpu-recovery PRIVATE Qt6::GuiPrivate Qt6::Quick PkgConfig::WAYLAND PkgConfig::EGL)
install(TARGETS vmia-gpu-recovery LIBRARY DESTINATION plugins/generic)
