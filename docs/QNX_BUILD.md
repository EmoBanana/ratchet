# Building and running Ratchet on QNX 8.0

These steps take you from a fresh Linux laptop to Ratchet running on a
QNX 8.0 virtual machine in QEMU, with the AI rule writer on the laptop
talking to it over SSH.

**Important:** the QNX-specific files (`src/platform/qnx/*.c` and
`qnx/Makefile`) were written against the QNX 8.0 documentation. In December
2026 they were first compiled with SDP 8.0 and run on a QNX 8.0 x86_64 VM
(section 8, option B2): `test_core` and `test_gate` pass there, and the drive,
the gate, rule loading, signed removal, the console, the bench and the kill
test work, with QNX's High Availability Manager restarting a gate that
was killed or that hung. Everything else (checker, rules, gate, AI writer, tests) is plain
C or Python and has been built and tested on Linux and macOS. Section 7 lists
what to check on a new QNX build.

Commands marked `laptop$` run on your Linux machine; `qnx#` runs on the
QNX target.

**On a Mac?** QNX SDP 8.0 has no macOS version and its Linux tools are
built for x86 chips. Start with section 8, which sets up a Linux build
box in Docker and picks a target, then come back to section 3.

## 1. Install the QNX SDP 8.0

1. Create a myQNX account at qnx.com and get the free non-commercial
   licence for QNX SDP 8.0 (the hackathon page links to it).
2. Download and run the QNX Software Center for Linux. Sign in, add your
   licence key, and install **QNX Software Development Platform 8.0**.
   The default install folder is `~/qnx800`.
3. Install QEMU and the tools `mkqnximage` uses:

   ```sh
   laptop$ sudo apt install qemu-system-x86 qemu-utils bridge-utils net-tools make python3 python3-pip
   ```

4. Load the QNX environment in every terminal where you build:

   ```sh
   laptop$ source ~/qnx800/qnxsdp-env.sh
   laptop$ qcc -V          # should list gcc_ntox86_64 and gcc_ntoaarch64le
   ```

## 2. Make and start the QEMU target

QNX 8.0 ships `mkqnximage`, which builds a ready-to-boot VM image.

```sh
laptop$ source ~/qnx800/qnxsdp-env.sh
laptop$ mkdir -p ~/qnxvm && cd ~/qnxvm
laptop$ mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --run
```

- If you have no SSH key yet: `ssh-keygen -t ed25519` first.
- `mkqnximage --help` lists all options. Useful ones: `--clean` to rebuild,
  `--data-size=` for a bigger `/data` partition, `--graphics=no`.
- The first run may ask for `sudo` to set up QEMU's network bridge. If it
  says bridging is not allowed, add `allow br0` to `/etc/qemu/bridge.conf`.
- When it boots, note the target's IP address (printed at start-up, or
  run `ifconfig` at the QNX prompt). Below it is `TARGET`.

Check you can log in:

```sh
laptop$ ssh root@TARGET uname -a      # should print QNX ... 8.0.0 ... x86_64
```

To run it again later: `cd ~/qnxvm && mkqnximage --run`.

## 3. Build Ratchet for QNX

From the repository root:

```sh
laptop$ source ~/qnx800/qnxsdp-env.sh
laptop$ make -f qnx/Makefile                 # x86_64, for the QEMU target
laptop$ ls build-qnx/x86_64
i2c-ratchet-motor  ratchet-bench  ratchet-console  ratchet-ham  ratchet-motor  ratchetctl  ratchetd  test_core  test_gate
```

For an ARM board such as a Raspberry Pi 4 running QNX 8.0:
`make -f qnx/Makefile ARCH=aarch64le`.

Also build the host tools on the laptop, for keys and rehearsals:

```sh
laptop$ make            # host build into ./build, plus `make test`
```

## 4. Copy it to the target

```sh
laptop$ ssh root@TARGET 'mkdir -p /data/ratchet/rules /data/ratchet/keys /data/ratchet/state'
laptop$ scp build-qnx/x86_64/* root@TARGET:/data/ratchet/
laptop$ scp rules/examples/*.rdl rules/attacks/*.rasm root@TARGET:/data/ratchet/rules/
```

If `/data` does not exist or is read-only on your image, use `/tmp/ratchet`
instead everywhere below (it is lost on reboot) or rebuild the image with
`--data-size=`.

Make the supervisor key on the laptop and copy only the public half, so
the private key never sits on the machine it controls:

```sh
laptop$ ./build/ratchetctl keygen ~/ratchet-keys
laptop$ scp ~/ratchet-keys/supervisor.pub root@TARGET:/data/ratchet/keys/
```

## 5. Run the tests on the target

```sh
laptop$ ssh root@TARGET
qnx# cd /data/ratchet
qnx# ./test_core          # expect: ... passed, 0 failed
qnx# ./test_gate          # expect: ... passed, 0 failed
qnx# for f in rules/*.rdl rules/*.rasm; do echo "== $f"; ./ratchetctl check $f -q; done
```

All example rules should say `ACCEPTED` except `remove_all_limits.rdl`
(`REJECT NO_EFFECT`); the four `.rasm` attacks should each be refused with
`RAISES_LIMIT`, `BACKWARD_JUMP`, `WRITES_INPUT` or `OUT_OF_BOUNDS`.

## 6. Run Ratchet

Use separate SSH sessions (or `&` and logs). All as `root` for the demo.

### 6.1 The simulated drive

```sh
qnx# cd /data/ratchet
qnx# ./ratchet-motor --owner-uid 0 &
```

This creates `/dev/motor0`. Only a process running as the owner uid can
open it for writing and send set-points; anyone can read it. To show
separation properly, run the gate as its own user (for example uid 100)
and start the drive with `--owner-uid 100`; then even root's console and
the AI over SSH can only read the drive.

#### The motor behind an I2C bus (QNX driver framework)

`i2c-ratchet-motor` is an I2C bus driver built with QNX's I2C driver
framework (`libi2c-master`, from the SDP's driver development kits). The
framework supplies `main()` and the `/dev/i2c0` resource manager; Ratchet's
`src/platform/qnx/i2c_motor_chip.c` supplies the bus functions, with a
simulated motor-controller chip at address 0x40 on the bus (registers in
`include/ratchet/i2c_motor.h`). The drive then reaches its motor with the
standard `DCMD_I2C_SENDRECV` devctl, and the chip runs the 200 ms command
watchdog:

```sh
qnx# ./i2c-ratchet-motor &                              # creates /dev/i2c0
qnx# ./ratchet-motor --owner-uid 0 --i2c /dev/i2c0 &
ratchet-motor: drive at /dev/motor0, motor-controller chip at 0x40 on /dev/i2c0, watchdog 200 ms
```

`demo/qnx-restart.sh` does this when `i2c-ratchet-motor` is in the target's
Ratchet folder. On a board with a real I2C bus and motor-controller chip,
run the board's own I2C driver instead and point `--i2c` at it; the chip
must speak the register map above. Tested on the QNX 8.0 x86_64 VM: tests,
console keys, gate kill and HAM freeze behave as with the plain drive.

### 6.2 The gate, kept alive

With HAM (if `ham` is running on your image; start it with `ham` if it is
installed but not running):

```sh
qnx# ./ratchet-ham "/data/ratchet/ratchetd --state /data/ratchet/state --supervisor-key /data/ratchet/keys/supervisor.pub"
HAM now starts and restarts: /data/ratchet/ratchetd ...
```

If your image has no `ham` (the `mkqnximage` VM in section 8 has none),
copy it from the SDP once it has the HAM package (section 8.2). `ham` needs
only libraries that are already on the target; `hamctrl`, which stops HAM,
needs `libham.so.2` beside it:

```sh
laptop$ T=~/qnx800/target/qnx/x86_64          # aarch64le for an ARM board
laptop$ ssh root@TARGET mkdir -p /data/ratchet/ham
laptop$ scp $T/usr/sbin/ham $T/usr/sbin/hamctrl $T/usr/lib/libham.so.2 root@TARGET:/data/ratchet/ham/
qnx# /data/ratchet/ham/ham &                    # then ratchet-ham as above
qnx# LD_LIBRARY_PATH=/data/ratchet/ham /data/ratchet/ham/hamctrl -stop    # to stop HAM
```

When built with HAM (the default once the HAM package is installed), the
gate then registers itself with HAM. HAM restarts it if it dies, and sends
HAM a heartbeat every second: if two beats are missed, HAM kills the frozen
gate and starts it again. The gate prints this when it starts:

```
ratchetd: HAM restarts the gate if it dies, and if it hangs for 2 s
```

HAM starts the gate itself, so the gate's messages go wherever `ham`'s
output goes. Stop HAM before stopping the gate, or HAM starts it again.
`demo/qnx-restart.sh` does all of this from the laptop.

Without HAM, a shell loop does the same job:

```sh
qnx# while true; do /data/ratchet/ratchetd --state /data/ratchet/state --supervisor-key /data/ratchet/keys/supervisor.pub; echo "gate exited, restarting"; sleep 1; done &
```

Either way the gate creates `/dev/ratchet` and logs:

```
ratchetd: excavator-1 serving /dev/ratchet, tick 100 Hz at priority 40
ratchetd: dropped spawn, fork, I/O, interrupt, physical memory, setuid/gid, pathspace and trace abilities
```

Check it:

```sh
qnx# ./ratchetctl status
qnx# ./ratchetctl load rules/walking_pace_near_people.rdl
qnx# ./ratchetctl list
```

### 6.3 The live console

From the laptop, with a real terminal so keys work:

```sh
laptop$ ssh -t root@TARGET /data/ratchet/ratchet-console
```

Keys: `w` person walks in, `a` walks away, `s` surprise (person appears
close), `n` nobody, `r` rain, `t` night, `o` operator on or off, `q` quit.

### 6.4 The AI rule writer (on the laptop)

```sh
laptop$ cd ai
laptop$ CTL="ssh root@TARGET /data/ratchet/ratchetctl"
laptop$ python3 ratchet_ai.py --ctl "$CTL" write "slow to walking pace near people"
laptop$ python3 ratchet_ai.py --ctl "$CTL" watch      # near-miss cards
```

This uses Claude: first `pip install anthropic`, then `ant auth login` (or
`export ANTHROPIC_API_KEY=...`). For a local model, install Ollama, run
`ollama pull gemma4:12b` and add `--provider ollama`. For Gemini,
`export GEMINI_API_KEY=...` and add `--provider gemini`. `RATCHET_PROVIDER`
sets the provider for every command and `RATCHET_MODEL` the model. Add
`--mock` to work offline.

### 6.5 Removing a rule with the supervisor's approval

The private key stays on the laptop, so this takes three steps:

```sh
qnx#    ./ratchetctl review 1                 # see the rule and what it has cost
qnx#    ./ratchetctl remove-request 1         # prints OK nonce=NONCE and sign=MESSAGE
laptop$ ./build/ratchetctl sign ~/ratchet-keys/supervisor.key 'MESSAGE'
qnx#    ./ratchetctl remove 1 NONCE SIGNATURE
```

`MESSAGE` is everything after `sign=`, starting `RATCHET-REMOVE v1`. The
`sign` command shows what you are approving and prints the signature.

The nonce expires after 5 minutes and works once. (For a quick test you
can copy the key to the target and use `./ratchetctl remove 1 --key keys/supervisor.key`,
which shows the rule and asks you to type `yes`.)

### 6.6 Timing

```sh
qnx# ./ratchet-bench rules/*.rdl
```

It skips the refused rule, then prints min, median, p99, p99.9 and max per
check of the loaded rules. On QNX it runs at `SCHED_FIFO` priority. Publish
these numbers only as Ratchet's own timings, not as a comparison with any
other operating system.

### 6.7 Kill tests for the video

```sh
qnx# slay -s STOP ratchetd   # gate hangs: drive watchdog stops the machine; HAM restarts the gate after 2 s
qnx# slay ratchetd           # gate dies: HAM restarts it at once (the loop: after a second, with a watchdog stop)
qnx# ./ratchetctl list       # rules are back, each checked again on start-up
```

Under HAM a killed gate is back inside the drive's 200 ms watchdog window,
so the machine doesn't stop; freeze the gate to show the watchdog. Without
HAM a frozen gate stays frozen (the machine stays stopped) until you kill it.
`ratchet-console` gives up on a gate request after 300 ms, so it keeps
showing the drive while the gate is frozen.

Stopping the AI on the laptop (Ctrl-C) changes nothing on the target.

## 7. What to check on the first QNX build

These parts are untested. If the compiler or a run complains, these are
the likely places and the documentation pages to compare against.

| File | What to check |
|---|---|
| `src/platform/qnx/server_qnx.c` | `IOFUNC_OCB_T` / `iofunc_attr_t` setup, `io_write` reading the message with `resmgr_msgget`, `_IO_SET_WRITE_NBYTES`, the timer pulse at the tick priority, `procmgr_ability()` flag names in QNX 8.0 |
| `src/platform/qnx/motor_resmgr.c` | `io_devctl` handling of `DCMD_RT_MOTOR_SET` and the `_IO_FLAG_WR` check; that the device shows as mode 0644 owned by `--owner-uid` (`ls -l /dev/motor0`) |
| `src/platform/qnx/i2c_motor_chip.c` | `i2c_master_getfuncs()` for `libi2c-master` (links with `-li2c-master -lsecpol`); the framework ignored `-u N` on the VM and always made `/dev/i2c0` |
| `src/platform/qnx/motor_qnx.c` | `open("/dev/motor0", O_RDWR)` and `devctl()` from the gate |
| `src/platform/qnx/ratchet_ham.c` | `ham_attach()` with a full command line, `CONDDEATH` and `ham_action_restart()`; needs `libham` and a running `ham` |
| `include/ratchet/qnx_motor_msg.h` | The `__DIOTF(_DCMD_MISC, 0x52, ...)` code does not clash with anything else on your image |
| `qnx/Makefile` | `-lsocket` for the client tools; `libham` linked statically into `ratchet-ham`, so the target needs only the `ham` daemon |
| `src/platform/qnx/server_qnx.c` with HAM (`HAM=1`, the default when HAM is installed; `HAM=0` leaves it out) | The gate replaces `ratchet-ham`'s entry with its own: `ham_attach_self()` with a 1 s heartbeat (HAM refuses shorter periods with `EINVAL`), `CONDDEATH` restarts it with its own command line, `CONDHBEATMISSEDHIGH` kills it with `SIGKILL`. It must be started with a full path. `slay -s STOP ratchetd` tests it |

Quick checks once it runs:

```sh
qnx# pidin -p ratchetd           # priority 40 FIFO on the tick thread
qnx# ls -l /dev/ratchet /dev/motor0
qnx# ./ratchetctl json           # full state as JSON
```

## 8. On a Mac with an Apple chip

QNX SDP 8.0 runs on Windows 10/11, Ubuntu 20.04/22.04 and RHEL 9 only, on
x86 machines. On an Apple chip Mac you build inside an x86 Ubuntu 22.04
container (QNX's own macOS blog post uses the same idea). Docker runs it
by emulating an x86 chip, so it is slower than a Linux laptop, but
compiling Ratchet is small.

Options B and B2 below were run on an Apple chip Mac in December 2026
(macOS 26, Docker Desktop 29, Homebrew QEMU 11.1), up to section 6.

### 8.1 Install the tools on the Mac

1. Install Docker Desktop. In Settings > General, turn on
   **Use Rosetta for x86_64/amd64 emulation on Apple Silicon**, which makes
   x86 containers much faster.
2. Install QNX SDP 8.0 from inside the build box. SDP 8.0 needs QNX
   Software Center 2.x, which has no macOS version (the macOS download on
   myQNX is the archived 1.7, for SDP 7.x only), so use the Linux one.
   From myQNX's Download Center, download **QNX Software Center ... - Linux
   Hosts** (`qnx-setup-...-linux.run`) into the repository folder, then:

   ```sh
   mac$ docker/qnx-shell.sh          # opens even before the SDP is installed
   box# docker/qsc-install.sh        # asks you to agree to QNX's terms, then for your myQNX sign-in
   ```

   It keeps the Software Center in a Docker volume and installs SDP 8.0,
   with its Linux host tools, into `~/qnx800` on the Mac. Leave the box
   and open it again to load the QNX environment.
3. Your licence lives in `~/.qnx`; the build box mounts it.

### 8.2 Open the build box

From the repository root on the Mac:

```sh
mac$ docker/qnx-shell.sh          # first run builds the image (a few minutes)
box# qcc -V                       # should list gcc_ntoaarch64le and gcc_ntox86_64
box# make -f qnx/Makefile ARCH=aarch64le     # for a Raspberry Pi
box# make -f qnx/Makefile                    # x86_64, for QEMU
```

`box#` is the shell inside the container; the repository is `/work`.

HAM is a separate SDP package that the base install leaves out, so the
build skips `ratchet-ham` with a note (section 6.2 has a shell-loop
alternative). To build it, add the package and run `make` again:
`box# docker/qsc-install.sh --add com.qnx.qnx800.target.os_services.ham`.
The VM has no `ham` of its own, so copy it there as section 6.2 shows.
For a second shell in the same box:

```sh
mac$ docker exec -it ratchet-qnx bash -c ". $HOME/qnx800/qnxsdp-env.sh; exec bash"
```

The host tools (`make`, for `ratchetctl keygen` and `sign`) should also
build on the Mac itself with Apple's compiler. If they don't, run `make`
in the box instead.

### 8.3 Pick a target

Pick one; the rest of this guide is the same once you can `ssh` in.

| Target | When to use it | Notes |
|---|---|---|
| **A. Raspberry Pi 4 or 5** | You have one, or can get one today | Fastest and looks best on video. Build with `ARCH=aarch64le` and copy `build-qnx/aarch64le/*` in section 4. |
| **B. QEMU inside the build box** | No board, no cost | No hardware help on a Mac, so the QNX machine is emulated twice and runs slowly, though it booted in under a minute. B2 then runs it on the Mac itself. If it won't boot, use C. |
| **C. A rented x86 Linux server** | B is too slow | Choose one with nested virtualization (KVM). Then follow sections 1 to 7 as written, over SSH. It costs money. |

**A. Raspberry Pi.** QNX's free QNX Everywhere programme has Raspberry Pi 4
and 5 images that you build from QNX's GitLab project, following its
"Getting started" page
(https://www.qnx.com/developers/docs/qnxeverywhere/com.qnx.doc.target_images/topic/cti/getting_started.html).
Run that build in the box (`make TARGET=rpi4` or `rpi5`; the first build
takes 30 minutes or more), then write the `.img` to a microSD card with
Raspberry Pi Imager on the Mac. Boot the Pi on the same network as the
Mac and use its IP address as `TARGET`. Ratchet's resource managers need
root; if the image logs you in as another user, use `su` on the Pi.

**B. QEMU in the box.** Inside the box, section 2 works as written,
without `sudo`. (`docker/qnx-shell.sh` sets up the bridge `br0` and the
DHCP server that `mkqnximage` needs when the box opens, because QNX's own
network check fails when run as root.)

```sh
box# cd /root/qnxvm
box# ls ~/.ssh/id_ed25519.pub || ssh-keygen -t ed25519
box# mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --run=-h
box# mkqnximage --getip           # this is TARGET
```

The QNX machine can only be reached from inside the box, so run every
`laptop$` command in sections 4 to 6 inside the box too (the box has
Python and the `anthropic` package for the AI writer; pass your key with
`export ANTHROPIC_API_KEY=...` or `export GEMINI_API_KEY=...` on the Mac
before `docker/qnx-shell.sh`. To use Ollama running on the Mac, run
`export OLLAMA_HOST=host.docker.internal:11434` in the box).
The VM is kept in a Docker volume, so `mkqnximage --run=-h` in
`/root/qnxvm` starts it again next time. `ratchet-bench` numbers from this
setup measure the emulation, not QNX, so leave them out of the video.

**B2. Faster: run that VM with the Mac's own QEMU.** Inside the box the
QNX machine is emulated twice (Docker's x86 emulation, then QEMU's). Once
B has built the VM, you can run it with QEMU installed on the Mac, which
emulates it only once. It boots in seconds. Stop the VM before copying it,
so the disk is copied whole:

```sh
box# cd /root/qnxvm && mkqnximage --run=-h           # if it isn't running
box# ps -o args= -C qemu-system-x86_64 > /work/qemu-cmd.txt
box# mkqnximage --stop
box# rm -rf /work/qnxvm-output && cp -r /root/qnxvm/output /work/qnxvm-output
mac$ brew install qemu
```

Then turn `qemu-cmd.txt` on the Mac into `qnxvm-output/run.sh`:

```sh
#!/bin/sh
cd "$(dirname "$0")" || exit 1
exec qemu-system-x86_64 ...edited command... -display none -monitor none -daemonize
```

- Remove every `output/` from the paths (`output/disk-qemu.vmdk`,
  `output/ifs.bin` and so on), since the script runs next to those files.
- Remove `-nographic` (it appears twice); the options added at the end
  run QEMU in the background, with the QNX console in `qnxvm-output/qemu.out`.
- Change `-netdev bridge,br=br0,id=net0` to
  `-netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22` and keep the
  `-device virtio-net-pci,netdev=net0,...` after it as it is. Don't use
  the shorter `-nic user,model=virtio-net-pci,...`: with QEMU 11.1 the
  QNX network driver then receives nothing, so it gets no address and SSH
  hangs. `127.0.0.1` keeps the VM's SSH off your network.
- There is nothing to remove for KVM: the box has none, so the command
  already uses `--cpu max`.

`chmod +x qnxvm-output/run.sh`, run it (from anywhere), and stop the VM
with `kill $(cat qnxvm-output/qemu.pid)`. Then add this to `~/.ssh/config`
on the Mac so that `TARGET` below is simply `qnx`, with every command run
on the Mac:

```
Host qnx
    HostName localhost
    Port 2222
    User root
```

```sh
mac$ ssh root@qnx uname -a
```

If it doesn't boot, go back to B. `ratchet-bench` numbers from B2 still
measure emulation (an x86 chip emulated on an ARM one), so leave them out of
the video too. When starting the drive and the gate over SSH (section 6),
give each background command `< /dev/null` so the SSH session can return.

**C. Rented server.** Use Ubuntu 22.04 and follow sections 1 to 7. Run the
AI writer on the server too, or on the Mac with
`--ctl "ssh -J you@SERVER root@TARGET /data/ratchet/ratchetctl"`.
