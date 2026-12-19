cmake_minimum_required(VERSION 3.20.0)

# The key fob itself (Fanstel BC805M on the custom PCB) is defined in ./boards.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_LIST_DIR})

# Your bike's Bluetooth address and passkey live in secrets.conf, which is not
# in git. Copy secrets.conf.example to get started.
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/secrets.conf)
  list(APPEND EXTRA_CONF_FILE ${CMAKE_CURRENT_LIST_DIR}/secrets.conf)
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cowboy_fob)

target_sources(app PRIVATE src/main.c)
