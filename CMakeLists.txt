cmake_minimum_required(VERSION 3.20)
project(opentruck_client C CXX)

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/shared/otp.h")
  message(FATAL_ERROR "shared/ is empty. Run: git submodule update --init")
endif()

# SCS SDK headers are not redistributed in this repo: run tools\fetch_scs_sdk.ps1 first.
set(SCS_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/scs_sdk" CACHE PATH "SCS SDK root (contains include/)")
if(NOT EXISTS "${SCS_SDK_DIR}/include/scssdk_telemetry.h")
  message(FATAL_ERROR "SCS SDK not found at ${SCS_SDK_DIR}. Run tools/fetch_scs_sdk.ps1.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # static CRT, no redist needed
add_compile_definitions(_CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
include_directories("${CMAKE_CURRENT_SOURCE_DIR}")  # "shared/otp.h"

# Dear ImGui (pinned, not redistributed here): run tools\fetch_imgui.ps1 first. Linked statically into BOTH dlls; the host
# owns the context and the core draws into it (docs/14), so both must be built from this same copy.
set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui" CACHE PATH "Dear ImGui root (contains imgui.h)")
if(NOT EXISTS "${IMGUI_DIR}/imgui.h")
  message(FATAL_ERROR "Dear ImGui not found at ${IMGUI_DIR}. Run tools/fetch_imgui.ps1.")
endif()
add_library(imgui STATIC
  ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp
  ${IMGUI_DIR}/imgui_demo.cpp ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp ${IMGUI_DIR}/backends/imgui_impl_win32.cpp)
target_include_directories(imgui PUBLIC "${IMGUI_DIR}")
# No IME calls (they can block across threads) and no XInput polling; same defines for host and core.
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS
                                        IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)

# Monocypher (pinned, not redistributed here): run shared\tools\fetch_monocypher.ps1 first. Player keys (docs/04).
set(MONOCYPHER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher" CACHE PATH "Monocypher root (contains monocypher.h)")
if(NOT EXISTS "${MONOCYPHER_DIR}/monocypher.h")
  message(FATAL_ERROR "Monocypher not found at ${MONOCYPHER_DIR}. Run shared/tools/fetch_monocypher.ps1.")
endif()
add_library(monocypher STATIC ${MONOCYPHER_DIR}/monocypher.c)
target_include_directories(monocypher PUBLIC "${MONOCYPHER_DIR}")

# Luau (client plugins, docs/18 "Client plugins"): run shared\tools\fetch_luau.ps1 first. Only the VM and the compiler; the
# server builds the same sources. No LuaBridge here: the client API is plain C functions (core/plugins/api.cpp).
set(LUAU_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/luau" CACHE PATH "Luau root (contains VM/, Compiler/)")
if(NOT EXISTS "${LUAU_DIR}/VM/include/lua.h")
  message(FATAL_ERROR "Luau not found at ${LUAU_DIR}. Run shared/tools/fetch_luau.ps1.")
endif()
file(GLOB LUAU_SOURCES ${LUAU_DIR}/Common/src/*.cpp ${LUAU_DIR}/Ast/src/*.cpp ${LUAU_DIR}/Bytecode/src/*.cpp ${LUAU_DIR}/Compiler/src/*.cpp ${LUAU_DIR}/VM/src/*.cpp)
add_library(luau STATIC ${LUAU_SOURCES})
target_include_directories(luau PUBLIC "${LUAU_DIR}/Common/include" "${LUAU_DIR}/Ast/include" "${LUAU_DIR}/Bytecode/include" "${LUAU_DIR}/Compiler/include"
                                       "${LUAU_DIR}/VM/include")
if(MSVC)
  target_compile_options(luau PRIVATE /W0 /bigobj)
endif()

# Build id for the logs (OT_GIT_REV in ot_rev.h): git describe of the repo, checked on every build (shared/cmake/git_rev.cmake).
set(OT_REV_DIR "${CMAKE_BINARY_DIR}/generated")
add_custom_target(ot_rev
  COMMAND ${CMAKE_COMMAND} -DREPO=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${OT_REV_DIR}/ot_rev.h
          -P ${CMAKE_CURRENT_SOURCE_DIR}/shared/cmake/git_rev.cmake
  BYPRODUCTS ${OT_REV_DIR}/ot_rev.h VERBATIM)

# Loaded by ATS from bin\win_x64\plugins\.
add_library(opentruck SHARED src/host/host.cpp src/host/devtools.cpp src/host/opentruck.def src/common/otupd.cpp)
target_include_directories(opentruck PRIVATE "${SCS_SDK_DIR}/include" "${OT_REV_DIR}")
target_link_libraries(opentruck PRIVATE imgui d3d11 dxgi dxguid windowscodecs ole32 oleaut32 winhttp bcrypt monocypher)
add_dependencies(opentruck ot_rev ot_core_sha)

# Hot-reloaded by the host from %LOCALAPPDATA%\opentruck\core\.
add_library(opentruck_core SHARED src/core/core.cpp src/core/net/identity.cpp src/core/net/device_key.cpp src/core/net/recovery_key.cpp src/core/devcmd.cpp src/core/addrmap/addrmap.cpp src/core/commands.cpp src/core/persist.cpp src/core/config.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp src/core/world/world.cpp src/core/world/sky.cpp src/core/world/gps.cpp src/core/world/fatigue.cpp src/core/world/rules.cpp src/core/world/money.cpp src/core/world/props.cpp src/core/world/traffic.cpp src/core/world/traffic_send.cpp src/core/world/traffic_recv.cpp src/core/world/traffic_ai.cpp src/core/world/traffic_ai_cmd.cpp src/core/world/traffic_ai_trailer.cpp src/core/world/traffic_ai_lane.cpp src/core/world/traffic_ai_step.cpp src/core/world/traffic_ai_trailer_info.cpp src/core/world/traffic_gate.cpp src/core/world/traffic_handover.cpp src/core/world/traffic_cleanup.cpp src/core/world/traffic_tags.cpp src/core/world/teardown.cpp src/core/world/jobs.cpp src/core/world/job_events.cpp src/core/world/job_market.cpp src/core/world/job_cancel.cpp src/core/world/camera_mode.cpp src/core/vehicle/vehicle.cpp src/core/vehicle/trailer.cpp src/core/vehicle/remotes.cpp src/core/vehicle/rv.cpp src/core/vehicle/rv_trailer.cpp src/core/vehicle/rv_steer.cpp src/core/vehicle/warp.cpp src/core/vehicle/damage.cpp src/core/vehicle/trace.cpp src/core/ui/nametags.cpp src/core/ui/mapdots.cpp src/core/ui/mapzones.cpp src/core/ui/chat_ui.cpp src/core/net/chat.cpp src/core/ui/ui.cpp src/core/ui/menu.cpp src/core/ui/menu_pages.cpp src/core/net/server_menu.cpp src/core/ui/logo.cpp src/core/ui/logo.rc src/core/ui/servers.cpp src/core/net/update.cpp src/core/net/logpack.cpp src/core/net/logsend.cpp src/core/net/stats.cpp src/common/otupd.cpp
               src/core/plugins/session.cpp src/core/plugins/runtime.cpp src/core/plugins/api.cpp src/core/plugins/hud.cpp
               src/core/plugins/api_world.cpp src/core/plugins/api_input.cpp src/core/plugins/api_net.cpp src/core/plugins/api_camera.cpp src/core/plugins/api_fatigue.cpp)
target_include_directories(opentruck_core PRIVATE "${OT_REV_DIR}")
target_link_libraries(opentruck_core PRIVATE ws2_32 winhttp bcrypt shell32 ole32 imgui monocypher luau)
add_dependencies(opentruck_core ot_rev)

# Release public key for the self-updater (docs/16): the first line of 64 hex digits in update_pubkey.txt. Missing or empty =
# the updater stays off. Make a key pair with `ot_sign keygen` (tools/make_alpha.ps1 explains).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/update_pubkey.txt")
set(OT_UPDATE_PUBKEY "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/update_pubkey.txt")
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/update_pubkey.txt" OT_UPDATE_PUBKEY REGEX "^[0-9a-fA-F]+$" LIMIT_COUNT 1)
endif()
target_compile_definitions(opentruck_core PRIVATE OT_UPDATE_PUBKEY="${OT_UPDATE_PUBKEY}")
target_compile_definitions(opentruck PRIVATE OT_UPDATE_PUBKEY="${OT_UPDATE_PUBKEY}")

# The plugin knows the hash of the core built with it, so it can install one that an older updater downloaded (docs/16).
add_custom_target(ot_core_sha
  COMMAND ${CMAKE_COMMAND} -DDLL=$<TARGET_FILE:opentruck_core> -DOUT=${OT_REV_DIR}/ot_core_sha.h
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/core_sha.cmake
  BYPRODUCTS ${OT_REV_DIR}/ot_core_sha.h VERBATIM)
add_dependencies(ot_core_sha opentruck_core)

# Release signing tool (not deployed): build\client\<Config>\ot_sign.exe keygen|sign|verify (docs/16)
add_executable(ot_sign tools/ot_sign.cpp)
target_link_libraries(ot_sign PRIVATE monocypher)

# Offline updater test against a served update folder (docs/16): build\client\<Config>\update_selftest.exe
add_executable(update_selftest test/update_selftest.cpp src/core/net/update.cpp src/common/otupd.cpp)
target_include_directories(update_selftest PRIVATE "${OT_REV_DIR}")
# -DOT_UPDATE_TEST_PUBKEY=<hex>: a throwaway key for this test only (test/update_test.py makes one)
set(OT_UPDATE_TEST_PUBKEY "" CACHE STRING "Public key for update_selftest instead of update_pubkey.txt")
if(NOT OT_UPDATE_TEST_PUBKEY)
  set(OT_UPDATE_TEST_PUBKEY "${OT_UPDATE_PUBKEY}")
endif()
target_compile_definitions(update_selftest PRIVATE OT_UPDATE_PUBKEY="${OT_UPDATE_TEST_PUBKEY}" OT_UPDATE_ALLOW_DIRTY)
target_link_libraries(update_selftest PRIVATE winhttp bcrypt monocypher)
add_dependencies(update_selftest ot_rev)

# Runs the plugin and core without the game, for update tests across restarts (test/update_restart.py): plugin_run.exe
add_executable(plugin_run test/plugin_run.cpp)
target_include_directories(plugin_run PRIVATE "${SCS_SDK_DIR}/include")

# Offline test of the log bundle and uploads (docs/17): build\client\<Config>\logs_selftest.exe zip|report|live ...
add_executable(logs_selftest test/logs_selftest.cpp src/core/net/logpack.cpp src/core/net/logsend.cpp src/core/net/update.cpp src/common/otupd.cpp)
target_include_directories(logs_selftest PRIVATE "${OT_REV_DIR}")
target_compile_definitions(logs_selftest PRIVATE OT_UPDATE_PUBKEY="${OT_UPDATE_PUBKEY}" OT_LOGS_SELFTEST)
target_link_libraries(logs_selftest PRIVATE winhttp bcrypt shell32 ole32 monocypher)
add_dependencies(logs_selftest ot_rev)

# Offline tests of what the server's rules and zone lists do (world/rules_state.h, ui/zones_state.h)
add_executable(rules_selftest test/rules_selftest.cpp)
add_executable(zones_selftest test/zones_selftest.cpp)
# Filling in chat commands (ui/chat_complete.h)
add_executable(complete_selftest test/complete_selftest.cpp)
# Server plugins' F2 pages: the bytes (shared/menu_page.h) and what stays in the fields (ui/menu_fields.h)
add_executable(menu_selftest test/menu_selftest.cpp)
# What the server browser reads from a server's answer (ui/server_info.h)
add_executable(servers_selftest test/servers_selftest.cpp)
# The SRV lookup (net/srv.h): build\client\<Config>\srv_selftest.exe [full record name to ask DNS for]
add_executable(srv_selftest test/srv_selftest.cpp src/core/net/srv.cpp)
target_link_libraries(srv_selftest PRIVATE ws2_32)

# Offline test of the player count and job reports (net/stats.h), run by test/stats_test.py
add_executable(stats_selftest test/stats_selftest.cpp src/core/net/stats.cpp src/common/otupd.cpp)
target_include_directories(stats_selftest PRIVATE "${OT_REV_DIR}")
add_dependencies(stats_selftest ot_rev)
target_compile_definitions(stats_selftest PRIVATE OT_UPDATE_PUBKEY="${OT_UPDATE_PUBKEY}" OT_STATS_SELFTEST)
target_link_libraries(stats_selftest PRIVATE winhttp bcrypt monocypher)

add_executable(job_rows_selftest test/job_rows_selftest.cpp)
add_executable(job_events_selftest test/job_events_selftest.cpp src/core/world/job_events.cpp)
target_include_directories(job_events_selftest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Setup exe with both DLLs and a config.ini template built in; checks the update server before installing (docs/16).
# The payload folder gets fresh copies of the DLLs on every build; tools\make_alpha.ps1 writes config.ini there (server,
# update URL) before building it. Without that, a blank template from setup/config.ini is used.
set(OT_SETUP_PAYLOAD "${CMAKE_BINARY_DIR}/setup_payload")
if(NOT EXISTS "${OT_SETUP_PAYLOAD}/config.ini")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/setup/config.ini" OT_SETUP_CFG)
  string(REPLACE "SERVER_ADDRESS" "" OT_SETUP_CFG "${OT_SETUP_CFG}")
  string(REPLACE "SERVER_PORT" "42870" OT_SETUP_CFG "${OT_SETUP_CFG}")
  string(REPLACE "UPDATE_URL" "https://client.opentruck.xyz/" OT_SETUP_CFG "${OT_SETUP_CFG}")
  file(WRITE "${OT_SETUP_PAYLOAD}/config.ini" "${OT_SETUP_CFG}")
endif()
add_custom_command(OUTPUT "${OT_SETUP_PAYLOAD}/opentruck.dll" "${OT_SETUP_PAYLOAD}/opentruck_core.dll"
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:opentruck> $<TARGET_FILE:opentruck_core> "${OT_SETUP_PAYLOAD}/"
  DEPENDS opentruck opentruck_core VERBATIM)
configure_file(setup/setup.rc.in "${CMAKE_BINARY_DIR}/setup.rc" @ONLY)
set_source_files_properties("${CMAKE_BINARY_DIR}/setup.rc" PROPERTIES OBJECT_DEPENDS
  "${OT_SETUP_PAYLOAD}/opentruck.dll;${OT_SETUP_PAYLOAD}/opentruck_core.dll;${OT_SETUP_PAYLOAD}/config.ini")
add_executable(opentruck_setup setup/setup.cpp src/common/otupd.cpp "${CMAKE_BINARY_DIR}/setup.rc"
  "${OT_SETUP_PAYLOAD}/opentruck.dll" "${OT_SETUP_PAYLOAD}/opentruck_core.dll")
target_include_directories(opentruck_setup PRIVATE "${OT_REV_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/setup")
target_compile_definitions(opentruck_setup PRIVATE OT_UPDATE_PUBKEY="${OT_UPDATE_PUBKEY}")
target_link_libraries(opentruck_setup PRIVATE winhttp bcrypt monocypher)
add_dependencies(opentruck_setup ot_rev)

# Offline test of the network module against a running server (not deployed): build\client\<Config>\net_selftest.exe
add_executable(net_selftest test/net_selftest.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(net_selftest PRIVATE ws2_32 monocypher)

# The same over a bad connection: test/loss_test.py runs it
add_executable(loss_selftest test/loss_selftest.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(loss_selftest PRIVATE ws2_32 monocypher)
add_executable(menu_client test/menu_client.cpp src/core/net/server_menu.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)  # test/menu_client_test.py
target_link_libraries(menu_client PRIVATE ws2_32 monocypher luau)
add_executable(long_list test/long_list.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)  # test/long_list_test.py
target_link_libraries(long_list PRIVATE ws2_32 monocypher)

# Which server the client believes: test/secure_client_test.py runs it
add_executable(secure_client test/secure_client.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(secure_client PRIVATE ws2_32 monocypher)
target_compile_definitions(secure_client PRIVATE OT_SRV_TEST)
# A bad server with the secure login wants another server's challenge signed: relay_selftest.exe <empty scratch dir>
add_executable(relay_selftest test/relay_selftest.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(relay_selftest PRIVATE ws2_32 monocypher)
# The recovery code, with test/recovery_client_test.py
add_executable(recovery_client test/recovery_client.cpp src/core/net/identity.cpp src/core/net/device_key.cpp src/core/net/recovery_key.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(recovery_client PRIVATE ws2_32 monocypher shell32)

# Offline test of player key export and import: build\client\<Config>\identity_selftest.exe <empty scratch dir>
add_executable(identity_selftest test/identity_selftest.cpp src/core/net/identity.cpp src/core/net/recovery_key.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(identity_selftest PRIVATE ws2_32 monocypher shell32)

# Input validation rules (docs/04 "Input validation"), no game or server needed: build\client\<Config>\otvalid_selftest.exe [files]
add_executable(otvalid_selftest test/otvalid_selftest.cpp)

# AI traffic playback, old against new (docs/09 "Jumpy copies"), no game needed: build\client\<Config>\traffic_play_test.exe
add_executable(traffic_play_test test/traffic_play_test.cpp)

# TRAFFIC_CREATE through a real server: traffic_wire_test.exe recv|send [ip] [port]
add_executable(traffic_wire_test test/traffic_wire_test.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(traffic_wire_test PRIVATE ws2_32 monocypher)

# Sync quality A/B (docs/04 "Sync quality"): build\client\<Config>\sync_test.exe
add_executable(sync_test test/sync_test.cpp src/core/net/net.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp)
target_link_libraries(sync_test PRIVATE ws2_32 monocypher winmm)

# Offline render of the in-game UI to a PNG (docs/14 "Preview"): build\client\<Config>\ui_preview.exe out.png [page] ...
add_executable(ui_preview test/ui_preview.cpp src/core/net/identity.cpp src/core/net/recovery_key.cpp src/core/net/secure_session.cpp src/core/net/server_password.cpp src/core/net/srv.cpp src/core/net/keyfile.cpp src/core/ui/ui.cpp src/core/ui/chat_ui.cpp src/core/net/chat.cpp src/core/ui/menu.cpp src/core/ui/menu_pages.cpp src/core/net/server_menu.cpp src/core/ui/logo.cpp src/core/ui/logo.rc src/core/ui/servers.cpp src/core/net/update.cpp src/core/net/logpack.cpp src/core/net/logsend.cpp src/common/otupd.cpp)
target_include_directories(ui_preview PRIVATE "${OT_REV_DIR}")
target_sources(ui_preview PRIVATE src/common/otupd.cpp)
target_link_libraries(ui_preview PRIVATE imgui luau monocypher d3d11 ws2_32 winhttp bcrypt windowscodecs ole32 shell32)
add_dependencies(ui_preview ot_rev)
