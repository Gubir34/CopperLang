# the CopperLang sources come from the repository: src/ and src/modules/, minus what needs an
# operating system (processes, shared libraries, Python, the GUI, the native code generators)
set(COPPER_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../..")
file(GLOB core "${COPPER_ROOT}/src/*.c")
list(FILTER core EXCLUDE REGEX "/(main|bundle|native|llvm|dynlib)\\.c$")
set(modules stdlib re hashing system binary tensor)
set(module_sources "")
foreach(m ${modules})
  list(APPEND module_sources "${COPPER_ROOT}/src/modules/${m}.c")
endforeach()

# the standard library written in CopperLang, as C arrays (as for the desktop build), and the
# program to run at boot (idf.py -DCOPPER_MAIN=app.cppr build), if any; ESP-IDF reads this file
# once in script mode (CMAKE_BUILD_EARLY_EXPANSION), where build rules are not allowed
set(stdlib_c "${CMAKE_CURRENT_BINARY_DIR}/stdlib_embedded.c")
set(main_c "${CMAKE_CURRENT_BINARY_DIR}/main_script.c")
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
  file(GLOB stdlib_sources "${COPPER_ROOT}/src/stdlib/*.cppr")
  add_custom_command(OUTPUT "${stdlib_c}"
    COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${COPPER_ROOT}/src/stdlib -DOUT=${stdlib_c}
            -P ${COPPER_ROOT}/cmake/embed_stdlib.cmake
    DEPENDS ${stdlib_sources} ${COPPER_ROOT}/cmake/embed_stdlib.cmake VERBATIM)
  set(main_path "")
  set(main_deps "")
  if(DEFINED COPPER_MAIN)
    get_filename_component(main_path "${COPPER_MAIN}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    set(main_deps "${main_path}")
  endif()
  add_custom_command(OUTPUT "${main_c}"
    COMMAND ${CMAKE_COMMAND} -DIN=${main_path} -DOUT=${main_c} -P ${CMAKE_CURRENT_LIST_DIR}/embed_main.cmake
    DEPENDS ${CMAKE_CURRENT_LIST_DIR}/embed_main.cmake ${main_deps} VERBATIM)
endif()

idf_component_register(
  SRCS "main.c" "board.c" ${core} ${module_sources} "${stdlib_c}" "${main_c}"
  INCLUDE_DIRS "." "posix" "${COPPER_ROOT}/src"
  PRIV_REQUIRES driver esp_adc esp_timer esp_driver_uart vfs fatfs spi_flash esp_partition wear_levelling esp_psram)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
  COPPER_EMBEDDED FRAMES_MAX=192 STACK_MAX=4096 HANDLERS_MAX=64 GC_MIN_HEAP=copper_gc_min_heap)
# the C sources were written for desktop compilers: keep their warnings out of the board build
target_compile_options(${COMPONENT_LIB} PRIVATE
  -include "${CMAKE_CURRENT_LIST_DIR}/esp_posix.h"
  -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-format-truncation
  -Wno-char-subscripts -Wno-maybe-uninitialized -Wno-format -Wno-implicit-fallthrough
  -Wno-sign-compare -Wno-missing-field-initializers -Wno-stringop-overflow -Wno-error)
