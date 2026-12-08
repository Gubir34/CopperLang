# Runs one .cppr test and compares stdout(+stderr) with the matching .out file.
get_filename_component(dir ${TEST} DIRECTORY)
get_filename_component(name ${TEST} NAME_WE)
execute_process(COMMAND ${COPPER} ${TEST}
                WORKING_DIRECTORY ${dir}
                OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE code)
set(actual "${out}${err}")
string(REPLACE "${dir}/" "" actual "${actual}")
string(REPLACE "\r\n" "\n" actual "${actual}")   # Windows text-mode stdout
file(READ ${dir}/${name}.out expected)
string(REPLACE "\r\n" "\n" expected "${expected}")
if(NOT actual STREQUAL expected)
  file(WRITE ${dir}/${name}.actual "${actual}")
  message(FATAL_ERROR "output mismatch for ${name} (see ${name}.actual)")
endif()
