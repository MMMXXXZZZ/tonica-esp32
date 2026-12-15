# The JVC Compu Link plugin as a loadable file (same sources as the built-in copy in tonica/main/plugins).
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(compulink)
include(elf_loader)
project_elf(compulink)
