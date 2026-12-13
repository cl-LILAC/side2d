find_package(PkgConfig REQUIRED)
side2_source(vkheaders KhronosGroup/Vulkan-Headers v1.4.304 5e1a06b3f27e7581b55d1dea176fd97ee0a2f299406db2f437c1d2f297ceba5b)
side2_source(volk zeux/volk vulkan-sdk-1.4.304.0 2a563c9dd926c804d91d7b84c59516678ccb32d039038049fc20eb22547c88fb)
side2_source(vma GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator v3.2.1 5e7749504cb802427ffb7bec38a0b6a15db46ae253f00560acb3e624d9fe695c)
find_program(GLSLC glslc REQUIRED)

foreach(shader IN ITEMS quad.vert quad.frag effect.vert copy.frag)
  string(REPLACE "." "_" symbol ${shader})
  set(header "${CMAKE_CURRENT_BINARY_DIR}/${symbol}.inc")
  add_custom_command(OUTPUT "${header}" COMMAND "${GLSLC}" -mfmt=c
    "${PROJECT_SOURCE_DIR}/shaders/${shader}" -o "${header}"
    DEPENDS "${PROJECT_SOURCE_DIR}/shaders/${shader}" VERBATIM)
  list(APPEND shader_headers "${header}")
endforeach()
add_custom_target(side2_shaders DEPENDS ${shader_headers})
add_dependencies(side2d side2_shaders)

target_sources(side2d PRIVATE
  main.cpp windows.cpp workspace.cpp hosts.cpp panes.cpp lua/ui.cpp
  gfx/font.cpp gfx/backend.cpp gfx/image_cache.cpp gfx/shader_cache.cpp gfx/allocator.cpp
  "${volk_SOURCE_DIR}/volk.c" ${shader_headers})
target_include_directories(side2d SYSTEM PRIVATE
  "${volk_SOURCE_DIR}" "${vma_SOURCE_DIR}/include" "${vkheaders_SOURCE_DIR}/include"
  "${ghostty_SOURCE_DIR}/src/stb")
target_include_directories(side2d PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(side2d PRIVATE
  SIDE2_BUILD_CLIENT=1
  VK_NO_PROTOTYPES
  VMA_STATIC_VULKAN_FUNCTIONS=0
  VMA_DYNAMIC_VULKAN_FUNCTIONS=1)

if(SIDE2_STATIC_DEPS)
  target_include_directories(side2d SYSTEM PRIVATE
    "${SIDE2_STATIC_PREFIX}/include"
    "${SIDE2_STATIC_PREFIX}/include/freetype2"
    "${SIDE2_STATIC_PREFIX}/include/harfbuzz")
  pkg_check_modules(fontconfig REQUIRED IMPORTED_TARGET fontconfig)
  set(_static_search "${SIDE2_STATIC_PREFIX}/lib64" "${SIDE2_STATIC_PREFIX}/lib")
  find_library(SIDE2_LIB_SDL3 NAMES libSDL3.a PATHS ${_static_search} NO_DEFAULT_PATH REQUIRED)
  find_library(SIDE2_LIB_HB NAMES libharfbuzz.a PATHS ${_static_search} NO_DEFAULT_PATH REQUIRED)
  find_library(SIDE2_LIB_FT NAMES libfreetype.a PATHS ${_static_search} NO_DEFAULT_PATH REQUIRED)
  find_library(SIDE2_LIB_SHADERC NAMES libshaderc_combined.a PATHS ${_static_search} NO_DEFAULT_PATH REQUIRED)
  set(_static_libs "${SIDE2_LIB_SDL3}" "${SIDE2_LIB_HB}" "${SIDE2_LIB_FT}" "${SIDE2_LIB_SHADERC}")
  foreach(_opt_lib libpng16.a libpng.a libz.a libbz2.a libbrotlidec.a libbrotlicommon.a)
    foreach(_dir IN LISTS _static_search)
      if(EXISTS "${_dir}/${_opt_lib}")
        list(APPEND _static_libs "${_dir}/${_opt_lib}")
        break()
      endif()
    endforeach()
  endforeach()
  target_link_libraries(side2d PRIVATE
    ${_static_libs}
    -Wl,--as-needed
    fontconfig
    ${CMAKE_DL_LIBS}
    pthread m)
  target_compile_definitions(side2d PRIVATE SIDE2_SHADERC=1)
else()
  foreach(dep IN ITEMS sdl3 freetype2 harfbuzz luajit fontconfig)
    pkg_check_modules(${dep} REQUIRED IMPORTED_TARGET ${dep})
  endforeach()
  target_link_libraries(side2d PRIVATE
    PkgConfig::sdl3 PkgConfig::freetype2 PkgConfig::harfbuzz
    PkgConfig::luajit PkgConfig::fontconfig ${CMAKE_DL_LIBS})
  pkg_check_modules(shaderc QUIET IMPORTED_TARGET shaderc)
  if(shaderc_FOUND)
    target_link_libraries(side2d PRIVATE PkgConfig::shaderc)
    target_compile_definitions(side2d PRIVATE SIDE2_SHADERC=1)
  else()
    target_compile_definitions(side2d PRIVATE SIDE2_GLSLC="${GLSLC}")
  endif()
endif()

foreach(effect crt phosphor focus_glow vignette)
  configure_file("${PROJECT_SOURCE_DIR}/shaders/effects/${effect}.frag" "${PROJECT_BINARY_DIR}/shaders/effects/${effect}.frag" COPYONLY)
endforeach()
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/lua/ui")
file(GLOB_RECURSE ui_files CONFIGURE_DEPENDS RELATIVE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/lua/ui/*.lua")
foreach(path IN LISTS ui_files)
  configure_file("${PROJECT_SOURCE_DIR}/${path}" "${PROJECT_BINARY_DIR}/${path}" COPYONLY)
endforeach()

if(BUILD_TESTING)
  target_sources(side2_daemon_tests PRIVATE workspace.cpp)
  target_compile_definitions(side2_daemon_tests PRIVATE SIDE2_TEST_DESKTOP)
  add_test(NAME client_input COMMAND side2_daemon_tests client_input $<TARGET_FILE:side2d>)
  set_tests_properties(client_input PROPERTIES TIMEOUT 30)
  add_test(NAME client_hydration COMMAND side2_daemon_tests client_hydration
    $<TARGET_FILE:side2d> "${PROJECT_BINARY_DIR}/side2" "${PROJECT_SOURCE_DIR}/lua/ui/init.lua")
  set_tests_properties(client_hydration PROPERTIES TIMEOUT 30)

  function(desktop_gate name)
    add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/desktop_gate.py"
      "${name}" "${PROJECT_BINARY_DIR}/side2" $<TARGET_FILE:side2d> "${PROJECT_SOURCE_DIR}")
    set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  endfunction()
  desktop_gate(fuzzy_picker)
  desktop_gate(inline_diff)
  desktop_gate(lsp_ui)
  desktop_gate(mcp_ui)
  desktop_gate(multi_window)
  desktop_gate(pane_modules)
  desktop_gate(shader_effects)
  desktop_gate(terminal_overlays)
  desktop_gate(modal_editor)
  desktop_gate(syntax_render)
  desktop_gate(multi_view)
  desktop_gate(dogfood_shell)
  desktop_gate(multi_host)
  desktop_gate(vim_grammar)
  desktop_gate(active_tab_resume)
  desktop_gate(pane_navigation)
  desktop_gate(editor_playtest)
  desktop_gate(theme_playtest)
  desktop_gate(folding_playtest)
  desktop_gate(pane_windows)
  desktop_gate(pane_actions)
  desktop_gate(hints_and_views)
  desktop_gate(harness_view)
endif()
