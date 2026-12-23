cmake_minimum_required(VERSION 3.22)
project(anland_container_runtime VERSION 0.1.0 LANGUAGES C CXX)

include(CTest)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(X11 IMPORTED_TARGET x11)
pkg_check_modules(XFIXES IMPORTED_TARGET xfixes)

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(WAYLAND_PROTOCOLS_DIR "/usr/share/wayland-protocols" CACHE PATH "Path to wayland-protocols")
set(EXT_DATA_CONTROL_XML "${WAYLAND_PROTOCOLS_DIR}/staging/ext-data-control/ext-data-control-v1.xml")
if(NOT EXISTS "${EXT_DATA_CONTROL_XML}")
    message(FATAL_ERROR "Missing ext-data-control-v1.xml at ${EXT_DATA_CONTROL_XML}")
endif()

set(ANLAND_C_FLAGS
    -Wall
    -Wextra
    -Werror
)

# --- 1. wayland_bridge + dmabuf preload ---
add_executable(anland-wayland-bridge
    native/wayland_bridge/anland_wayland_bridge.c
    native/wayland_bridge/anland_audio.c
    native/wayland_bridge/anland_camera.c
)
set_target_properties(anland-wayland-bridge PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(anland-wayland-bridge PRIVATE native/wayland_bridge)
target_link_libraries(anland-wayland-bridge PRIVATE PkgConfig::PIPEWIRE Threads::Threads)
target_compile_options(anland-wayland-bridge PRIVATE ${ANLAND_C_FLAGS})

add_library(anland_dmabuf_preload SHARED
    native/wayland_bridge/anland_dmabuf_preload.c
)
set_target_properties(anland_dmabuf_preload PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(anland_dmabuf_preload PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(anland_dmabuf_preload PRIVATE ${ANLAND_C_FLAGS})

# --- 2. wayland_proxy (+ CTest smoke test) ---
add_subdirectory(native/wayland_proxy)

# --- 3. clipboard_bridge (ext-data-control-v1) ---
set(CLIP_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/clipboard_bridge")
file(MAKE_DIRECTORY "${CLIP_GEN_DIR}")
set(EXT_DATA_CONTROL_H "${CLIP_GEN_DIR}/ext-data-control-v1-client-protocol.h")
set(EXT_DATA_CONTROL_C "${CLIP_GEN_DIR}/ext-data-control-v1-protocol.c")
set(WLR_DATA_CONTROL_XML "${CMAKE_CURRENT_SOURCE_DIR}/native/clipboard_bridge/wlr-data-control-unstable-v1.xml")
set(WLR_DATA_CONTROL_H "${CLIP_GEN_DIR}/wlr-data-control-unstable-v1-client-protocol.h")
set(WLR_DATA_CONTROL_C "${CLIP_GEN_DIR}/wlr-data-control-unstable-v1-protocol.c")

add_custom_command(
    OUTPUT "${EXT_DATA_CONTROL_H}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${EXT_DATA_CONTROL_XML}" "${EXT_DATA_CONTROL_H}"
    DEPENDS "${EXT_DATA_CONTROL_XML}"
    COMMENT "Generating ext-data-control-v1-client-protocol.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${EXT_DATA_CONTROL_C}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${EXT_DATA_CONTROL_XML}" "${EXT_DATA_CONTROL_C}"
    DEPENDS "${EXT_DATA_CONTROL_XML}"
    COMMENT "Generating ext-data-control-v1-protocol.c"
    VERBATIM
)
add_custom_command(
    OUTPUT "${WLR_DATA_CONTROL_H}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${WLR_DATA_CONTROL_XML}" "${WLR_DATA_CONTROL_H}"
    DEPENDS "${WLR_DATA_CONTROL_XML}"
    COMMENT "Generating wlr-data-control-unstable-v1-client-protocol.h"
    VERBATIM
)
add_custom_command(
    OUTPUT "${WLR_DATA_CONTROL_C}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${WLR_DATA_CONTROL_XML}" "${WLR_DATA_CONTROL_C}"
    DEPENDS "${WLR_DATA_CONTROL_XML}"
    COMMENT "Generating wlr-data-control-unstable-v1-protocol.c"
    VERBATIM
)

add_executable(anland-clipboard-bridge
    native/clipboard_bridge/anland-clipboard-bridge.c
    "${EXT_DATA_CONTROL_C}"
    "${EXT_DATA_CONTROL_H}"
    "${WLR_DATA_CONTROL_C}"
    "${WLR_DATA_CONTROL_H}"
)
set_target_properties(anland-clipboard-bridge PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(anland-clipboard-bridge PRIVATE "${CLIP_GEN_DIR}")
target_link_libraries(anland-clipboard-bridge PRIVATE PkgConfig::WAYLAND_CLIENT)
if(X11_FOUND AND XFIXES_FOUND)
    target_compile_definitions(anland-clipboard-bridge PRIVATE ANLAND_HAVE_X11_CLIPBOARD=1)
    target_link_libraries(anland-clipboard-bridge PRIVATE PkgConfig::X11 PkgConfig::XFIXES)
endif()
target_compile_options(anland-clipboard-bridge PRIVATE ${ANLAND_C_FLAGS})

# --- 4. input_udev_sync ---
add_executable(anland-input-udev-sync
    native/input_udev_sync/anland-input-udev-sync.c
)
set_target_properties(anland-input-udev-sync PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(anland-input-udev-sync PRIVATE ${ANLAND_C_FLAGS})

# --- 5. LD_PRELOAD shims ---
add_library(anland_niri_env_isolate SHARED
    native/shims/anland_niri_env_isolate.c
)
set_target_properties(anland_niri_env_isolate PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(anland_niri_env_isolate PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(anland_niri_env_isolate PRIVATE ${ANLAND_C_FLAGS})

add_library(anland_steam_env SHARED
    native/shims/anland_steam_env.c
)
set_target_properties(anland_steam_env PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(anland_steam_env PRIVATE ${ANLAND_C_FLAGS})

add_library(anland_xwayland_dmabuf SHARED
    native/shims/anland_xwayland_dmabuf.c
)
set_target_properties(anland_xwayland_dmabuf PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(anland_xwayland_dmabuf PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
target_compile_options(anland_xwayland_dmabuf PRIVATE ${ANLAND_C_FLAGS})

add_library(anland_mdk_touch SHARED
    native/shims/anland_mdk_touch.c
)
set_target_properties(anland_mdk_touch PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(anland_mdk_touch PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(anland_mdk_touch PRIVATE ${ANLAND_C_FLAGS})

add_library(anland_wl_compat SHARED
    native/shims/anland_wl_compat.c
)
set_target_properties(anland_wl_compat PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_link_libraries(anland_wl_compat PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
target_compile_options(anland_wl_compat PRIVATE ${ANLAND_C_FLAGS})

# --- 6. ntsync_check ---
add_executable(anland-ntsync-check
    native/ntsync_check/anland-ntsync-check.c
)
set_target_properties(anland-ntsync-check PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(anland-ntsync-check PRIVATE ${ANLAND_C_FLAGS})

# --- 7. sock_watch (zero-polling inotify + pidfd watcher) ---
add_executable(anland-sock-watch
    native/sock_watch/anland-sock-watch.c
)
set_target_properties(anland-sock-watch PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(anland-sock-watch PRIVATE ${ANLAND_C_FLAGS})

# --- Install targets ---
install(TARGETS
    anland-wayland-bridge
    anland-wayland-proxy
    anland-clipboard-bridge
    anland-input-udev-sync
    anland-ntsync-check
    anland-sock-watch
    RUNTIME DESTINATION usr/local/bin
)

install(TARGETS
    anland_dmabuf_preload
    anland_niri_env_isolate
    anland_steam_env
    anland_xwayland_dmabuf
    anland_mdk_touch
    anland_wl_compat
    LIBRARY DESTINATION usr/local/lib
)

# --- Install overlay ---
install(PROGRAMS
    overlay/usr/local/bin/anland-bgmgr
    overlay/usr/local/bin/anland-launcher
    overlay/usr/local/bin/anland-niri-start.sh
    overlay/usr/local/bin/anland-session-start.sh
    overlay/usr/local/bin/anland-run
    overlay/usr/local/bin/Xwayland
    overlay/usr/local/bin/steam
    DESTINATION usr/local/bin
)

install(FILES
    overlay/etc/anland/compositor.conf
    DESTINATION etc/anland
)

install(DIRECTORY overlay/etc/anland/profiles/
    DESTINATION etc/anland/profiles
)

install(FILES
    overlay/etc/profile.d/anland-env.sh
    DESTINATION etc/profile.d
)

install(FILES
    overlay/etc/firefox/policies/policies.json
    DESTINATION etc/firefox/policies
)

install(FILES
    overlay/etc/systemd/system/anland-niri.service
    DESTINATION etc/systemd/system
)

install(DIRECTORY overlay/root/.config/
    DESTINATION root/.config
)

install(PROGRAMS
    overlay/root/.local/bin/battery.sh
    overlay/root/.local/bin/clipboard.sh
    overlay/root/.local/bin/dunstvol.sh
    overlay/root/.local/bin/launcher.sh
    overlay/root/.local/bin/media.sh
    overlay/root/.local/bin/network.sh
    overlay/root/.local/bin/powermenu.sh
    DESTINATION root/.local/bin
)

install(PROGRAMS
    scripts/anland-runtime-setup.sh
    scripts/setup-container-ntsync.sh
    scripts/setup-container-udev-mask.sh
    DESTINATION usr/local/share/anland/scripts
)
