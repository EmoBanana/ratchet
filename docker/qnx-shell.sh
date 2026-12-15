#!/bin/sh
# Open a shell in the QNX build box with the QNX environment loaded.
# Run from the repository root on the Mac:
#   docker/qnx-shell.sh            (builds the image the first time)
# Needs Docker Desktop. QNX SDP 8.0 goes in ~/qnx800; if it isn't there
# yet, the box still opens so you can install it with docker/qsc-install.sh.
# SPDX-License-Identifier: MIT
set -e

IMAGE=ratchet-qnx
SDP="${QNX_SDP:-$HOME/qnx800}"

if [ ! -f "$SDP/qnxsdp-env.sh" ]; then
    echo "No QNX SDP at $SDP yet (set QNX_SDP=/path/to/qnx800 if it is elsewhere)." >&2
    echo "Opening the box anyway: run docker/qsc-install.sh in it to install the SDP." >&2
    mkdir -p "$SDP"
fi

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    docker build --platform linux/amd64 -t "$IMAGE" -f docker/Dockerfile.qnx docker
fi

mkdir -p "$HOME/.qnx" "$HOME/.ssh"

# --privileged lets mkqnximage set up QEMU's network inside the box. The box
# runs QNX's net.sh itself at start (bridge br0 plus dnsmasq for DHCP), because
# mkqnximage's own check calls net.sh without its arguments when run as root.
# The SDP is mounted at the same path as on the Mac, so its scripts find
# themselves. Your SSH keys come in read-only, for logging in to the target.
# The Linux QNX Software Center (docker/qsc-install.sh) is kept in the
# ratchet-qsc volume, and the QEMU target in ratchet-qnxvm.
exec docker run --rm -it --platform linux/amd64 --privileged \
    --name ratchet-qnx --hostname ratchet-qnx \
    -v "$SDP:$SDP" \
    -v "$HOME/.qnx:/root/.qnx" \
    -v "$HOME/.ssh:/root/.ssh-mac:ro" \
    -v "$PWD:/work" \
    -v ratchet-qnxvm:/root/qnxvm \
    -v ratchet-qsc:/root/qnxinstall \
    -e ANTHROPIC_API_KEY \
    -e GEMINI_API_KEY \
    -e RATCHET_PROVIDER \
    -e RATCHET_MODEL \
    -e RATCHET_SDP="$SDP" \
    -w /work \
    "$IMAGE" \
    bash -c "mkdir -p /root/.ssh && cp -n /root/.ssh-mac/id_* /root/.ssh/ 2>/dev/null; chmod 600 /root/.ssh/id_* 2>/dev/null; if [ -f '$SDP/qnxsdp-env.sh' ]; then . '$SDP/qnxsdp-env.sh' >/dev/null; '$SDP/host/common/mkqnximage/qemu/net.sh' /usr/lib/qemu/qemu-bridge-helper /etc/qemu/bridge.conf nat >/dev/null 2>&1 || echo 'note: could not set up the network for mkqnximage'; echo 'QNX environment loaded. Repository is /work.'; else echo 'No QNX SDP yet: run docker/qsc-install.sh. Repository is /work.'; fi; exec bash"
