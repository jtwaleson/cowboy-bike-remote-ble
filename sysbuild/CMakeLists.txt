# Sysbuild (the default with west) resolves the board before it reads our
# CMakeLists.txt, so the fob's board root has to be added here as well.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

find_package(Sysbuild REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(sysbuild LANGUAGES)
