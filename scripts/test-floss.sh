#!/bin/sh
# Rebuild and run the Floss self-tests inside the fwupd-ubuntu Docker
# container. Assumes the venv has already been set up with floss enabled,
# e.g.: ./scripts/build-docker.sh -Dfloss=enabled
# Run from the repo root:
#   ./scripts/test-floss.sh [gtest options...]
# Example:
#   ./scripts/test-floss.sh -p '/fwupd/floss-device{json}'
set -e

exec "$(dirname "$0")/docker-shell.sh" \
    "ninja -C venv/build libfwupdplugin/fwupdplugin-floss-device-test &&
     ./venv/build/libfwupdplugin/fwupdplugin-floss-device-test $*"
