# Sysbuild (the default with west) resolves the board before it reads our
# CMakeLists.txt, so the fob's board root has to be added here as well.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

# Firmware updates are signed with your own key, kept outside the repository
# in ~/vault/cowboy-remote-signing-keys/ (see the README). To use another,
# build with -DSB_CONFIG_BOOT_SIGNATURE_KEY_FILE=\"<path>\".
if(NOT DEFINED SB_CONFIG_BOOT_SIGNATURE_KEY_FILE)
  set(signing_key $ENV{HOME}/vault/cowboy-remote-signing-keys/mcuboot-key.pem)
  if(NOT EXISTS ${signing_key})
    message(FATAL_ERROR "No signing key at ${signing_key}: see \"Building and flashing\" in the README.")
  endif()
  set(SB_CONFIG_BOOT_SIGNATURE_KEY_FILE "\"${signing_key}\"" CACHE STRING "Key that firmware updates are signed with")
endif()

find_package(Sysbuild REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(sysbuild LANGUAGES)
