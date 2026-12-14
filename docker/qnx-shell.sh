#!/bin/sh
# Open a shell in the QNX build box with the QNX environment loaded.
# Run from the repository root on the Mac:
#   docker/qnx-shell.sh            (builds the image the first time)
# Needs Docker Desktop and QNX SDP 8.0 installed in ~/qnx800.
# SPDX-License-Identifier: MIT
set -e

IMAGE=ratchet-qnx
SDP="${QNX_SDP:-$HOME/qnx800}"

if [ ! -f "$SDP/qnxsdp-env.sh" ]; then
    echo "No QNX SDP at $SDP (set QNX_SDP=/path/to/qnx800)" >&2
    exit 1
fi

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    docker build --platform linux/amd64 -t "$IMAGE" -f docker/Dockerfile.qnx docker
fi

mkdir -p "$HOME/.qnx" "$HOME/.ssh"

# --privileged lets mkqnximage set up QEMU's network inside the box.
# The SDP is mounted at the same path as on the Mac, so its scripts find
# themselves. Your SSH keys come in read-only, for logging in to the target.
exec docker run --rm -it --platform linux/amd64 --privileged \
    --name ratchet-qnx \
    -v "$SDP:$SDP" \
    -v "$HOME/.qnx:/root/.qnx" \
    -v "$HOME/.ssh:/root/.ssh-mac:ro" \
    -v "$PWD:/work" \
    -v ratchet-qnxvm:/root/qnxvm \
    -e ANTHROPIC_API_KEY \
    -e RATCHET_MODEL \
    -w /work \
    "$IMAGE" \
    bash -c "mkdir -p /root/.ssh && cp -n /root/.ssh-mac/id_* /root/.ssh/ 2>/dev/null; chmod 600 /root/.ssh/id_* 2>/dev/null; . '$SDP/qnxsdp-env.sh' >/dev/null; echo 'QNX environment loaded. Repository is /work.'; exec bash"
