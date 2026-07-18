#!/bin/sh
# Build and test fwupd in an Ubuntu Docker container.
# Run from the repo root: ./scripts/build-docker.sh [meson options...]
# Example: ./scripts/build-docker.sh -Dfloss=enabled
set -e

exec "$(dirname "$0")/docker-shell.sh" \
    "[ -f venv/bin/activate ] || ./contrib/setup && source venv/bin/activate && build-fwupd $* && test-fwupd"
