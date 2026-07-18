#!/bin/sh
# Run a command inside the fwupd-ubuntu Docker container, starting Docker
# Desktop first if needed. With no arguments an interactive shell is opened.
# Run from the repo root:
#   ./scripts/docker-shell.sh [command...]
# Example:
#   ./scripts/docker-shell.sh ninja -C venv/build
set -e

if ! docker info > /dev/null 2>&1; then
    open -a Docker
    echo "Waiting for Docker to start..."
    until docker info > /dev/null 2>&1; do
        sleep 2
    done
fi

if ! docker image inspect fwupd-ubuntu > /dev/null 2>&1; then
    echo "Building fwupd-ubuntu image..."
    docker build -t fwupd-ubuntu .
fi

if [ $# -eq 0 ]; then
    exec docker run -it --rm -v "$(pwd):/github/workspace" fwupd-ubuntu bash
fi
exec docker run --rm -v "$(pwd):/github/workspace" fwupd-ubuntu bash -c "$*"
