cmake_minimum_required(VERSION 3.13)
project(CopperLang C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

file(GLOB CORE_SOURCES src/*.c)
list(REMOVE_ITEM CORE_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/main.c)
set(MODULE_SOURCES src/modules/stdlib.c src/modules/tui.c src/modules/stubs.c)

add_library(copper_core STATIC ${CORE_SOURCES} ${MODULE_SOURCES})
target_include_directories(copper_core PUBLIC src)

if(MSVC)
  target_compile_options(copper_core PRIVATE /W3 /utf-8)
  target_compile_definitions(copper_core PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(copper_core PRIVATE -Wall -Wextra -Wno-unused-parameter)
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    # out-parameters set only on success paths confuse GCC's flow analysis
    target_compile_options(copper_core PRIVATE -Wno-maybe-uninitialized -Wno-stringop-overflow)
  endif()
  target_link_libraries(copper_core PUBLIC m)
endif()

# ---------------------------------------------------------------- GUI (libui-ng)
option(COPPER_GUI "Build the gui module (libui-ng; needs GTK3 on Linux)" ON)
set(COPPER_HAS_GUI OFF)
if(COPPER_GUI)
  if(WIN32 OR APPLE)
    set(COPPER_HAS_GUI ON)
  else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(GTK3_CHECK QUIET gtk+-3.0>=3.10)
    endif()
    if(GTK3_CHECK_FOUND)
      set(COPPER_HAS_GUI ON)
    else()
      message(WARNING "GTK3 development files not found: building without the gui module "
                      "(install libgtk-3-dev / gtk3-devel, or pass -DCOPPER_GUI=OFF to silence this)")
    endif()
  endif()
endif()

set(COPPER_GUI_PLUGIN OFF)
if(COPPER_HAS_GUI)
  # libui-ng is C++ on Windows and Objective-C on macOS; enable them here so the
  # executable can be linked with them too
  if(WIN32)
    enable_language(CXX)
  elseif(APPLE)
    enable_language(OBJC)
  endif()
  add_subdirectory(third_party/libui-ng)
  if(WIN32 OR APPLE)
    # the native toolkit is always present: link the gui module in
    target_sources(copper_core PRIVATE src/modules/gui.c)
    target_compile_definitions(copper_core PRIVATE COPPER_HAS_GUI)
    target_link_libraries(copper_core PUBLIC libui)
  else()
    # Linux & co: gui is a plugin (libcopper_gui.so) loaded on `import gui`,
    # so copper and the programs it builds only need GTK when they use it
    set(COPPER_GUI_PLUGIN ON)
    set_target_properties(libui PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_library(copper_gui MODULE src/modules/gui.c)
    set_target_properties(copper_gui PROPERTIES PREFIX "lib" OUTPUT_NAME copper_gui
                          LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    target_include_directories(copper_gui PRIVATE src)
    target_compile_definitions(copper_gui PRIVATE COPPER_GUI_PLUGIN)
    target_compile_options(copper_gui PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized)
    target_link_libraries(copper_gui PRIVATE libui)
    target_sources(copper_core PRIVATE src/modules/gui_loader.c)
    target_compile_definitions(copper_core PRIVATE COPPER_GUI_PLUGIN)
    target_link_libraries(copper_core PUBLIC ${CMAKE_DL_LIBS})
  endif()
endif()
message(STATUS "CopperLang gui module: ${COPPER_HAS_GUI} (plugin: ${COPPER_GUI_PLUGIN})")

add_executable(copper src/main.c)
if(COPPER_GUI_PLUGIN)
  # the plugin resolves the VM's symbols from the executable: export all of them
  set_target_properties(copper PROPERTIES ENABLE_EXPORTS ON)
  target_link_libraries(copper PRIVATE -Wl,--whole-archive copper_core -Wl,--no-whole-archive m ${CMAKE_DL_LIBS})
  add_dependencies(copper copper_gui)
else()
  target_link_libraries(copper PRIVATE copper_core)
endif()
if(MSVC)
  target_compile_options(copper PRIVATE /utf-8)
endif()
if(WIN32 AND COPPER_HAS_GUI)
  # libui-ng is C++ on Windows: link with the C++ driver
  set_target_properties(copper PROPERTIES LINKER_LANGUAGE CXX)
endif()
if(MINGW)
  # don't require shipping the MinGW runtime DLLs next to copper.exe
  target_link_options(copper PRIVATE -static -static-libgcc -static-libstdc++)
endif()
if(WIN32)
  # Common Controls v6 manifest, required by libui-ng's static build
  target_sources(copper PRIVATE src/copper.rc)
  if(MSVC)
    target_link_options(copper PRIVATE /MANIFEST:NO)
  endif()
endif()

# ---------------------------------------------------------------- install
install(TARGETS copper RUNTIME DESTINATION bin)
if(COPPER_GUI_PLUGIN)
  install(TARGETS copper_gui LIBRARY DESTINATION lib/copper)
endif()

# ---------------------------------------------------------------- tests
enable_testing()
file(GLOB TEST_FILES ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cppr)
foreach(test_file ${TEST_FILES})
  get_filename_component(test_name ${test_file} NAME_WE)
  if(test_name MATCHES "^gui_" AND NOT COPPER_HAS_GUI)
    continue()
  endif()
  add_test(NAME ${test_name}
           COMMAND ${CMAKE_COMMAND} -DCOPPER=$<TARGET_FILE:copper> -DTEST=${test_file}
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_test.cmake)
endforeach()
