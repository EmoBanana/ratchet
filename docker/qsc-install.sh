#!/bin/bash
# Install QNX SDP 8.0, with its Linux host tools, from inside the build box,
# using the Linux QNX Software Center's command line. This is for a Mac,
# where QNX Software Center 2.x (needed for SDP 8.0) has no macOS version.
#
#   1. On myQNX (qnx.com > Download Center), download
#      "QNX Software Center ... - Linux Hosts" (qnx-setup-...-linux.run)
#      and put it in the repository folder.
#   2. On the Mac:   docker/qnx-shell.sh
#   3. In the box:   docker/qsc-install.sh
#
# It asks you to agree to QNX's licence terms, then for your myQNX email and
# password. Those go in a private temporary file only while it runs, because
# the Software Center logs passwords given on its command line.
#
# Other uses, in the box:
#   docker/qsc-install.sh --list WORD        search the packages you can install
#   docker/qsc-install.sh --add ID[,ID...]   add packages to the installed SDP
# QNX_BASELINE=... overrides the SDP baseline id (default com.qnx.qnx800).
# SPDX-License-Identifier: MIT
set -euo pipefail

SDP="${RATCHET_SDP:-}"
QSC_DIR=/root/qnxinstall
BASELINE="${QNX_BASELINE:-com.qnx.qnx800}"

die() { echo "qsc-install: $*" >&2; exit 1; }
find_clt() { find "$QSC_DIR" -maxdepth 4 -name qnxsoftwarecenter_clt -type f 2>/dev/null | head -1; }
clt() { ( cd "$(dirname "$CLT")" && ./qnxsoftwarecenter_clt "$@" ); }

[ -n "$SDP" ] || die "run this inside the box opened by docker/qnx-shell.sh"

# The Software Center writes its arguments, password included, to its logs
# (even ones read from an @file), so blank it out of them when we finish.
scrub_logs() {
    local f pw
    pw=$(sed -n 's/^-myqnx\.password=//p' "$OPTS" 2>/dev/null || true)
    for f in /root/.qnx/swupdate/*.log /root/.qnx/swupdate/.metadata/.log; do
        [ -f "$f" ] || continue
        PW="$pw" perl -pi -e 's/\Q$ENV{PW}\E/********/g if length $ENV{PW}; s/(-myqnx\.password)=\S*/$1=********/g' "$f"
    done
}

# Ask for the myQNX sign-in and keep it in a file only this run can read.
ask_signin() {
    tmp=$(mktemp -d /dev/shm/qsc.XXXXXX 2>/dev/null || mktemp -d)
    trap 'scrub_logs; rm -rf "$tmp"' EXIT
    OPTS="$tmp/myqnx"
    read -r -p "myQNX email: " user
    read -r -s -p "myQNX password: " pass; echo
    ( umask 077; printf -- '-myqnx.user=%s\n-myqnx.password=%s\n' "$user" "$pass" > "$OPTS" )
    unset pass
}

# --- the Software Center itself -------------------------------------------
CLT=$(find_clt)
if [ -z "$CLT" ]; then
    run=$(ls -t /work/qnx-setup*.run 2>/dev/null | head -1 || true)
    [ -n "$run" ] || die "no Software Center installer: download 'QNX Software Center ... - Linux Hosts' from myQNX and put the qnx-setup-...-linux.run file in the repository folder"
    echo "Installing QNX Software Center from $(basename "$run") into $QSC_DIR."
    echo "This accepts the QNX Software Center licence agreement (its agree-to-license-terms option)."
    read -r -p "Type yes to agree and continue: " ok
    [ "$ok" = yes ] || die "stopped; nothing installed"
    cp "$run" /tmp/qnx-setup-lin.run
    chmod +x /tmp/qnx-setup-lin.run
    /tmp/qnx-setup-lin.run force-override disable-auto-start agree-to-license-terms "$QSC_DIR"
    rm -f /tmp/qnx-setup-lin.run
    CLT=$(find_clt)
    [ -n "$CLT" ] || die "the installer ran, but qnxsoftwarecenter_clt is not under $QSC_DIR"
    echo "Software Center installed: $CLT"
fi

# qnx.com can take more than the Software Center's default 30 s to start
# sending a download; give it longer (in ms) so downloads don't time out.
ini="$(dirname "$CLT")/qnxsoftwarecenter.ini"
if [ -f "$ini" ]; then
    sed -i -E "s/(retrieve\.(read|close)Timeout=)[0-9]+/\1${QSC_READ_TIMEOUT:-300000}/" "$ini"
fi

case "${1:-}" in
--list)
    [ -n "${2:-}" ] || die "usage: --list WORD"
    clt -listAccessible | grep -i -- "$2" || echo "nothing matches '$2' (run docker/qsc-install.sh first, so the package list is downloaded)"
    exit 0 ;;
--add)
    [ -n "${2:-}" ] || die "usage: --add ID[,ID...]"
    [ -f "$SDP/qnxsdp-env.sh" ] || die "no SDP at $SDP yet; run docker/qsc-install.sh with no options first"
    ask_signin
    clt @"$OPTS" -destination "$SDP" -installPackage "$2"
    exit 0 ;;
"") ;;
*) die "unknown option $1" ;;
esac

# --- QNX SDP 8.0 -----------------------------------------------------------
[ -f "$SDP/qnxsdp-env.sh" ] && die "$SDP already has an SDP; use --add to add packages"
if [ -n "$(ls -A "$SDP" 2>/dev/null | grep -v '^\.DS_Store$' || true)" ]; then
    die "$SDP is not empty; a clean install would delete what is in it. Move it aside first."
fi

ask_signin
read -r -p "Licence key to add (press Enter to use the licences already on your myQNX account): " key

echo "== Licences"
add=()
[ -n "$key" ] && add=(-addLicenseKey "$key")
lic=$(clt @"$OPTS" -syncLicenseKeys "${add[@]}" -listLicenseKeys)
echo "$lic"
printf '%s\n' "$lic" | grep -q 'Software Development Platform 8\.0' \
    || die "no QNX SDP 8.0 licence: either the myQNX sign-in failed (check the password) or the licence is not on this account (run again and enter its key when asked)"
# A synced licence starts out Disabled; the install needs it activated.
for k in $(printf '%s\n' "$lic" | sed -n 's/^\[\([A-Z0-9-]*\)\] - Disabled - QNX Software Development Platform 8\.0.*/\1/p'); do
    echo "== Activating licence $k"
    clt @"$OPTS" -activateLicenseKey "$k"
done
clt -listLicenseKeys

echo "== Downloading the package list"
if ! clt @"$OPTS" -mirrorBaseline "${BASELINE#com.qnx.}"; then
    echo "-mirrorBaseline failed; trying the older -mirror" >&2
    if ! clt @"$OPTS" -mirror; then
        if ls -d /root/.qnx/swupdate/server-cache/all-q2-repo-* >/dev/null 2>&1; then
            echo "Could not refresh the package list from qnx.com; going on with the copy downloaded earlier." >&2
        else
            die "could not download the package list from qnx.com (its server returned an error); try again later"
        fi
    fi
fi

echo "== Installing $BASELINE into $SDP (this downloads a few GB)"
# -cleanInstall first deletes the destination. It can't delete $SDP, which is
# shared in from the Mac: that only matters when an interrupted earlier
# install left its record behind, and then the failed attempt removes the
# record, so one retry gets through.
profiles=/root/.qnx/swupdate/swupdate_profiles/org.eclipse.equinox.p2.engine/profileRegistry
stale=$(ls -A "$profiles" 2>/dev/null || true)
install_sdp() { clt @"$OPTS" -cleanInstall -destination "$SDP" -installBaseline "$BASELINE"; }
fail_install() {
    die "install failed; see the errors above. Run again to resume. (QNX_BASELINE=<id> picks another baseline; docker/qsc-install.sh --list qnx800 lists them.)"
}
if ! install_sdp; then
    if [ -n "$stale" ] && [ -z "$(ls -A "$profiles" 2>/dev/null || true)" ]; then
        echo "An earlier install had been interrupted; its record is cleared now, so trying again." >&2
        install_sdp || fail_install
    else
        fail_install
    fi
fi

if [ -x "$SDP/host/linux/x86_64/usr/bin/qcc" ]; then
    . "$SDP/qnxsdp-env.sh" >/dev/null
    qcc -V 2>&1 | head -20
    echo "Done. QNX SDP 8.0 is in $SDP. Leave the box and open it again with docker/qnx-shell.sh."
else
    echo "The SDP is installed, but without Linux host tools. Packages that look like them:"
    clt -listAccessible | grep -i host | grep -i -E 'linux|x86_64' | head -20 || true
    echo "Add one with: docker/qsc-install.sh --add <package id>"
    exit 1
fi
