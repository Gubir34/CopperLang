cmake_minimum_required(VERSION 3.16)
project(CopperLang C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

file(GLOB CORE_SOURCES src/*.c)
list(REMOVE_ITEM CORE_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/main.c)
set(MODULE_SOURCES src/modules/stdlib.c src/modules/tui.c src/modules/stubs.c src/modules/re.c
                   src/modules/hashing.c src/modules/system.c src/modules/ffi.c src/modules/python.c src/modules/binary.c src/modules/serial.c src/modules/net.c src/modules/tensor.c)

# the standard library modules written in CopperLang are compiled into the executable
file(GLOB STDLIB_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/stdlib/*.cppr)
set(STDLIB_EMBEDDED ${CMAKE_BINARY_DIR}/stdlib_embedded.c)
add_custom_command(
  OUTPUT ${STDLIB_EMBEDDED}
  COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src/stdlib -DOUT=${STDLIB_EMBEDDED}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_stdlib.cmake
  DEPENDS ${STDLIB_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_stdlib.cmake
  COMMENT "Embedding the CopperLang standard library")

add_library(copper_core STATIC ${CORE_SOURCES} ${MODULE_SOURCES} ${STDLIB_EMBEDDED})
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
  target_link_libraries(copper_core PUBLIC m ${CMAKE_DL_LIBS})
endif()
if(WIN32)
  target_link_libraries(copper_core PUBLIC ws2_32)   # the socket module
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
# same 8 MB main-thread stack as Linux and macOS (Windows defaults to 1-2 MB), so deep
# recursion behaves alike everywhere; built programs are copies of copper and inherit it
if(MSVC)
  target_link_options(copper PRIVATE /STACK:8388608)
elseif(MINGW)
  target_link_options(copper PRIVATE -Wl,--stack,8388608)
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
# every test also runs as a program made by `copper build --vm` and `copper build --native`;
# the native variants need a C compiler when the tests run (cc/gcc/clang on PATH, or cl
# in a Visual Studio developer prompt)
set(COPPER_NATIVE_TESTS_DEFAULT ON)
if(MSVC AND NOT DEFINED ENV{VCINSTALLDIR})
  set(COPPER_NATIVE_TESTS_DEFAULT OFF)
endif()
option(COPPER_NATIVE_TESTS "Also test programs built with copper build --native" ${COPPER_NATIVE_TESTS_DEFAULT})
# --llvm needs clang (15+); on Windows its linker needs a Visual Studio developer prompt
find_program(COPPER_CLANG NAMES clang clang-21 clang-20 clang-19 clang-18 clang-17 clang-16 clang-15)
set(COPPER_LLVM_TESTS_DEFAULT OFF)
if(COPPER_CLANG AND (NOT WIN32 OR DEFINED ENV{VCINSTALLDIR}))
  set(COPPER_LLVM_TESTS_DEFAULT ON)
endif()
option(COPPER_LLVM_TESTS "Also test programs built with copper build --llvm" ${COPPER_LLVM_TESTS_DEFAULT})
set(TEST_MODES "" vm)
if(COPPER_NATIVE_TESTS)
  list(APPEND TEST_MODES native)
endif()
if(COPPER_LLVM_TESTS)
  list(APPEND TEST_MODES llvm)
endif()

file(GLOB TEST_FILES ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cppr)
foreach(test_file ${TEST_FILES})
  get_filename_component(test_name ${test_file} NAME_WE)
  if(test_name MATCHES "^gui_" AND NOT COPPER_HAS_GUI)
    continue()
  endif()
  foreach(mode IN LISTS TEST_MODES)
    if(mode)
      set(name ${test_name}.${mode})
    else()
      set(name ${test_name})
    endif()
    add_test(NAME ${name}
             COMMAND ${CMAKE_COMMAND} -DCOPPER=$<TARGET_FILE:copper> -DTEST=${test_file} -DMODE=${mode}
                     -DOUTDIR=${CMAKE_BINARY_DIR}/test_programs/${mode} -DEXE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX}
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_test.cmake)
    # a test that prints "SKIPPED: reason" (e.g. no Python installed) counts as skipped
    set_tests_properties(${name} PROPERTIES SKIP_REGULAR_EXPRESSION "SKIPPED: ")
  endforeach()
endforeach()
