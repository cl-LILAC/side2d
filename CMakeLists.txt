cmake_minimum_required(VERSION 3.24)
project(SIDE2 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(SIDE2_STATIC_DEPS "Statically link third-party libraries from SIDE2_STATIC_PREFIX" OFF)
set(SIDE2_STATIC_PREFIX "/opt/side2-static" CACHE PATH "Prefix for statically built dependencies")

include(FetchContent)
set(GHOSTTY_ZIG_BUILD_FLAGS "-j4;-Dcpu=baseline" CACHE STRING "Limit Zig build workers and target portable CPU baseline" FORCE)
if(NOT FETCHCONTENT_SOURCE_DIR_GHOSTTY AND EXISTS "${CMAKE_SOURCE_DIR}/.tools/src/ghostty/build.zig")
  set(FETCHCONTENT_SOURCE_DIR_GHOSTTY "${CMAKE_SOURCE_DIR}/.tools/src/ghostty")
endif()
FetchContent_Declare(ghostty
  URL https://codeload.github.com/ghostty-org/ghostty/tar.gz/83fb95624b0439ee660c2679b43b38c8b63769cd
  URL_HASH SHA256=7759929eadaddf602d6fd5ad6b3403d854b91b7083975cd984bb525bc8275187
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(ghostty)

# Use header-only dependencies without enabling upstream sample projects or tests.
function(side2_source name repo tag digest)
  set(url "https://codeload.github.com/${repo}/tar.gz/refs/tags/${tag}")
  if(EXISTS "${PROJECT_SOURCE_DIR}/.tools/downloads/${name}.tar.gz")
    set(url "${PROJECT_SOURCE_DIR}/.tools/downloads/${name}.tar.gz")
  endif()
  FetchContent_Declare(${name} URL "${url}" URL_HASH SHA256=${digest}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE SOURCE_SUBDIR unused)
  FetchContent_MakeAvailable(${name})
  set(${name}_SOURCE_DIR "${${name}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()
include(daemon/grammars.cmake)
side2_source(jsonlib nlohmann/json v3.11.3 0d8ef5af7f9794e3263480193c491549b2ba6cc74bb018906202ada498a79406)
add_library(side2_json INTERFACE)
target_include_directories(side2_json SYSTEM INTERFACE "${jsonlib_SOURCE_DIR}/single_include")

add_library(side2_shared STATIC shared/protocol.cpp shared/io.cpp shared/fleet_config.cpp)
target_include_directories(side2_shared PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${ghostty_SOURCE_DIR}/include")

add_executable(side2d
  tools/side2_unified.cpp
  daemon/server.cpp daemon/store.cpp daemon/workspace_store.cpp
  daemon/config_store.cpp daemon/image_fetch.cpp daemon/image_upload.cpp daemon/reaper.cpp
  daemon/reboot_recovery.cpp
  daemon/terminal.cpp daemon/agent_status.cpp daemon/agent_directory.cpp
  daemon/agent_api.cpp daemon/agent_store.cpp
  daemon/holder.cpp daemon/syntax.cpp daemon/search.cpp daemon/watcher.cpp
  daemon/transcript_watch.cpp daemon/transcript_parser.cpp daemon/fleet.cpp daemon/activity.cpp
  daemon/lsp.cpp daemon/mcp.cpp
  daemon/ops.cpp daemon/ws_v2.cpp daemon/auth.cpp daemon/audit.cpp daemon/crypto.cpp
  daemon/mesh_server.cpp daemon/mesh_config.cpp daemon/release.cpp daemon/self_check.cpp
  tools/side2ctl.cpp tools/mcp_bridge.cpp tools/ws_bridge.cpp tools/tui.cpp tools/updater.cpp)
target_compile_definitions(side2d PRIVATE SIDE2_UNIFIED_BINARY=1)

find_package(PkgConfig REQUIRED)
add_library(side2_openssl_deps INTERFACE)
if(SIDE2_STATIC_DEPS)
  target_include_directories(side2_openssl_deps SYSTEM INTERFACE "${SIDE2_STATIC_PREFIX}/include")
  target_link_libraries(side2_openssl_deps INTERFACE
    "${SIDE2_STATIC_PREFIX}/lib/libssl.a"
    "${SIDE2_STATIC_PREFIX}/lib/libcrypto.a"
    dl pthread)
else()
  pkg_check_modules(side2_openssl REQUIRED IMPORTED_TARGET openssl)
  target_link_libraries(side2_openssl_deps INTERFACE PkgConfig::side2_openssl)
endif()

if(SIDE2_STATIC_DEPS)
  find_library(SIDE2_PNG_STATIC NAMES libpng16.a REQUIRED)
  find_library(SIDE2_Z_STATIC NAMES libz.a REQUIRED)
  target_link_libraries(side2d PRIVATE "${SIDE2_PNG_STATIC}" "${SIDE2_Z_STATIC}")
else()
  find_package(PNG 1.6 REQUIRED)
  target_link_libraries(side2d PRIVATE PNG::PNG)
endif()

target_link_libraries(side2d PRIVATE side2_shared side2_grammars side2_json side2_openssl_deps ghostty-vt-static util)

# Convenience symlinks so side2ctl / side2 resolve directly to the unified side2d binary.
add_custom_command(TARGET side2d POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E create_symlink side2d "${PROJECT_BINARY_DIR}/side2ctl"
  COMMAND ${CMAKE_COMMAND} -E create_symlink side2d "${PROJECT_BINARY_DIR}/side2"
  VERBATIM)

include(CTest)
if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  foreach(suite activity mcp_server mcp_benchmark mcp_failover_test cli_and_resume phone_ws_test tui_test install_release_test ws_v2_test image_upload_test ws_tls_test event_pressure_test phase3_auth_mesh_test reboot_recovery_test)
    add_test(NAME ${suite} COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/${suite}.py" $<TARGET_FILE:side2d>)
    set_tests_properties(${suite} PROPERTIES TIMEOUT 40 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  endforeach()
  add_executable(wire_golden tests/wire_golden.cpp)
  target_link_libraries(wire_golden PRIVATE side2_shared)
  add_test(NAME wire_golden COMMAND wire_golden)
  set_tests_properties(wire_golden PROPERTIES TIMEOUT 15)
  add_executable(transcript_stream_tests tests/transcript_stream_tests.cpp daemon/transcript_parser.cpp daemon/transcript_watch.cpp)
  target_link_libraries(transcript_stream_tests PRIVATE side2_shared side2_json)
  add_test(NAME transcript_stream_tests COMMAND transcript_stream_tests "${PROJECT_SOURCE_DIR}/tests/fixtures/transcripts")
  set_tests_properties(transcript_stream_tests PROPERTIES TIMEOUT 20)
  add_executable(agent_pty_fixture tests/agent_pty_fixture.cpp)
  add_test(NAME agent_ws_test COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/agent_ws_test.py"
           $<TARGET_FILE:side2d> $<TARGET_FILE:agent_pty_fixture>)
  set_tests_properties(agent_ws_test PROPERTIES TIMEOUT 45 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  add_executable(agent_api_tests tests/agent_api_tests.cpp daemon/ops.cpp
    daemon/agent_directory.cpp daemon/agent_status.cpp daemon/agent_api.cpp
    daemon/agent_store.cpp daemon/config_store.cpp)
  target_link_libraries(agent_api_tests PRIVATE side2_shared side2_json)
  add_test(NAME agent_api_tests COMMAND agent_api_tests)
  set_tests_properties(agent_api_tests PROPERTIES TIMEOUT 20)
  add_executable(auth_audit_tests tests/auth_audit_tests.cpp daemon/auth.cpp daemon/audit.cpp daemon/ops.cpp daemon/config_store.cpp)
  target_link_libraries(auth_audit_tests PRIVATE side2_shared side2_json)
  add_test(NAME auth_audit_tests COMMAND auth_audit_tests)
  set_tests_properties(auth_audit_tests PROPERTIES TIMEOUT 15)
  add_executable(terminal_timestamps_tests tests/terminal_timestamps_tests.cpp daemon/terminal.cpp daemon/agent_status.cpp)
  target_link_libraries(terminal_timestamps_tests PRIVATE side2_shared ghostty-vt-static util)
  add_test(NAME terminal_timestamps_tests COMMAND terminal_timestamps_tests)
  set_tests_properties(terminal_timestamps_tests PROPERTIES TIMEOUT 15)
  add_executable(mesh_crypto_tests tests/mesh_crypto_tests.cpp daemon/crypto.cpp)
  target_link_libraries(mesh_crypto_tests PRIVATE side2_shared side2_json side2_openssl_deps)
  add_test(NAME mesh_crypto_tests COMMAND mesh_crypto_tests)
  set_tests_properties(mesh_crypto_tests PROPERTIES TIMEOUT 20)
  add_executable(mesh_config_tests tests/mesh_config_tests.cpp daemon/mesh_config.cpp daemon/crypto.cpp)
  target_link_libraries(mesh_config_tests PRIVATE side2_shared side2_json side2_openssl_deps)
  add_test(NAME mesh_config_tests COMMAND mesh_config_tests)
  set_tests_properties(mesh_config_tests PROPERTIES TIMEOUT 20)
  add_executable(release_selfcheck_tests tests/release_selfcheck_tests.cpp daemon/release.cpp daemon/self_check.cpp daemon/crypto.cpp)
  target_link_libraries(release_selfcheck_tests PRIVATE side2_shared side2_json side2_openssl_deps)
  add_test(NAME release_selfcheck_tests COMMAND release_selfcheck_tests)
  set_tests_properties(release_selfcheck_tests PROPERTIES TIMEOUT 20)
  add_executable(side2_updater_harness tests/updater_harness.cpp tools/updater.cpp)
  target_link_libraries(side2_updater_harness PRIVATE side2_shared side2_json side2_openssl_deps)
  add_test(NAME updater_test COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/updater_test.py" $<TARGET_FILE:side2d> $<TARGET_FILE:side2_updater_harness>)
  set_tests_properties(updater_test PROPERTIES TIMEOUT 90 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  add_test(NAME mesh_update_test COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/mesh_update_test.py" $<TARGET_FILE:side2d>)
  set_tests_properties(mesh_update_test PROPERTIES TIMEOUT 120 ENVIRONMENT "PYTHONDONTWRITEBYTECODE=1")
  add_executable(side2_daemon_tests tests/daemon_tests.cpp daemon/agent_status.cpp)
  target_link_libraries(side2_daemon_tests PRIVATE side2_shared)
  add_dependencies(side2_daemon_tests side2d)
  foreach(suite lsp proposals_and_disk search codec terminal buffers reconnect lag undo_redo syntax spaces pass_a agent_status indicators_and_resume holder_survives_restart holder_self_rebuild holder_auto_reconnect holder_recovery_nondestructive holder_write_no_replay dead_terminal_reap wire_v5)
    add_test(NAME ${suite} COMMAND side2_daemon_tests ${suite} $<TARGET_FILE:side2d>)
    set_tests_properties(${suite} PROPERTIES TIMEOUT 30)
  endforeach()
  set_tests_properties(lsp PROPERTIES ENVIRONMENT "SIDE2_LSP_MAP=cpp=${PROJECT_SOURCE_DIR}/tests/mock_lsp.py")
endif()
