#!/bin/sh
# Run west inside the nRF Connect SDK toolchain, e.g.
#   ./west.sh build -b cowboy_fob -d build-fob
#   ./west.sh flash -d build-fob
NCS_VERSION=${NCS_VERSION:-v3.4.3}
export ZEPHYR_BASE="${ZEPHYR_BASE:-$HOME/ncs/$NCS_VERSION/zephyr}"
exec nrfutil sdk-manager toolchain launch --ncs-version "$NCS_VERSION" -- west "$@"
