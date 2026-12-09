# Runs one .cppr test and compares stdout(+stderr) with the matching .out file.
# With -DMODE=native or -DMODE=vm the test is first built into a standalone program
# (`copper build --native` / `--vm`, written to OUTDIR) and that program is run instead.
get_filename_component(dir ${TEST} DIRECTORY)
get_filename_component(name ${TEST} NAME_WE)

if(MODE)
  set(exe ${OUTDIR}/${name}${EXE_SUFFIX})
  file(MAKE_DIRECTORY ${OUTDIR})
  execute_process(COMMAND ${COPPER} build --${MODE} ${name}.cppr -o ${exe}
                  WORKING_DIRECTORY ${dir}
                  OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE code)
  if(NOT code EQUAL 0)
    message(FATAL_ERROR "copper build --${MODE} failed for ${name} (${code}):\n${out}${err}")
  endif()
  set(command ${exe})
else()
  set(command ${COPPER} ${TEST})
endif()

# tests that start a second CopperLang process (a server) find copper here
set(ENV{COPPER_EXE} ${COPPER})
execute_process(COMMAND ${command}
                WORKING_DIRECTORY ${dir}
                OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE code)
set(actual "${out}${err}")
string(REPLACE "${dir}/" "" actual "${actual}")
string(REPLACE "\r\n" "\n" actual "${actual}")   # Windows text-mode stdout
file(READ ${dir}/${name}.out expected)
string(REPLACE "\r\n" "\n" expected "${expected}")
if(NOT actual STREQUAL expected)
  set(suffix "")
  if(MODE)
    set(suffix ".${MODE}")
  endif()
  file(WRITE ${dir}/${name}${suffix}.actual "${actual}")
  message(FATAL_ERROR "output mismatch for ${name} (see ${name}${suffix}.actual); the output was:\n${actual}")
endif()
