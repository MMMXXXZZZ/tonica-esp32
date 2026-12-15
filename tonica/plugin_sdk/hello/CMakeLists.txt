# A minimal loadable Tónica plugin: proves the build and load path (built separately from the firmware).
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(hello)
include(elf_loader)
project_elf(hello)
