# Spoken Notifications as a loadable file (sources in tonica/main/plugins/spoken).
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(spoken)
include(elf_loader)
project_elf(spoken)
