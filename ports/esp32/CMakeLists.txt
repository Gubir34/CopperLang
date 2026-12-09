# CopperLang for the ESP32: the full virtual machine with a REPL on the serial console.
#   idf.py set-target esp32 && idf.py build flash monitor
# With -DCOPPER_MAIN=path/to/main.cppr the firmware runs that program at boot, then the REPL.
cmake_minimum_required(VERSION 3.16)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(copper)
