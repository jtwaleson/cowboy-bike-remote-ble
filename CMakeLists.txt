cmake_minimum_required(VERSION 3.20.0)

# The key fob itself (Fanstel BC805M on the custom PCB) is defined in ./boards.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_LIST_DIR})

# The bike's address and passkey aren't built in: the remote learns them in
# setup mode, from the page in web-key-programming/.

# The flash layout with room for MCUboot and two firmware slots, on every board.
# First, so that an overlay given when building can change it.
list(PREPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_LIST_DIR}/boards/flash_layout.overlay)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cowboy_fob)

target_sources(app PRIVATE src/main.c)
