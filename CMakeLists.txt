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

add_executable(copper src/main.c)
target_link_libraries(copper PRIVATE copper_core)
if(MSVC)
  target_compile_options(copper PRIVATE /utf-8)
endif()

# ---------------------------------------------------------------- tests
enable_testing()
file(GLOB TEST_FILES ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cppr)
foreach(test_file ${TEST_FILES})
  get_filename_component(test_name ${test_file} NAME_WE)
  add_test(NAME ${test_name}
           COMMAND ${CMAKE_COMMAND} -DCOPPER=$<TARGET_FILE:copper> -DTEST=${test_file}
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_test.cmake)
endforeach()
