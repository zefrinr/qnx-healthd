# healthd — a self-healing health monitor for QNX 8.0

`healthd` is a QNX Neutrino **resource manager** that publishes a health
monitor as a device, `/dev/health`. Any process can inspect and control
it with plain POSIX file operations — no client library, no socket, no
protocol to version:

```sh
cat /dev/health                    # status report
echo "stall temp" > /dev/health    # inject a fault
echo "restart temp" > /dev/health  # restart a sensor
echo "reset" > /dev/health         # zero the counters
```

Inside healthd, three simulated sensors (`temp`, `pressure`,
`vibration`) publish a heartbeat once a second. A watchdog driven by a
Neutrino **pulse timer** checks heartbeat freshness once a second. A
sensor silent for more than 3 seconds is marked `STALE`; after 2 more
seconds the watchdog restarts it (`RESTARTING`, then `OK` again) and
increments its restart counter. `healthctl` is a small CLI that reads
the same state in structured form via `devctl()`.

```
$ healthctl stall temp
fault injected: temp will stop beating
$ healthctl watch 12
...
healthd uptime: 6s
sensor       state        age  beats  restarts  value
temp         STALE         4s      2         0     42
pressure     OK            0s      6         0   1012
vibration    OK            0s      6         0      6
...
healthd uptime: 8s
sensor       state        age  beats  restarts  value
temp         RESTARTING    0s      3         1     43
...
healthd uptime: 10s
sensor       state        age  beats  restarts  value
temp         OK            0s      5         1     40
```

## Why a resource manager?

On Neutrino, a resource manager is an ordinary process that receives
messages on a channel and answers them. Drivers and services are the
same thing, and the pathname space (`/dev/...`) is the service
registry. That makes healthd a natural fit for device supervision on
QNX systems — medical devices, automotive controllers, industrial
gateways — where "is this subsystem alive, and if not, restart it" is
a core requirement, and where operators already know how to `cat` a
device.

healthd uses, specifically:

- `resmgr_attach()` to publish `/dev/health` in the pathname space
- the dispatch loop (`dispatch_block` / `dispatch_handler`) as its
  single-threaded message pump
- `iofunc` defaults for open/close/stat, with custom `io_read`,
  `io_write`, and `io_devctl` handlers
- a `timer_create` + `SIGEV_PULSE` watchdog delivered as pulses to the
  dispatch channel (`pulse_attach`)
- `devctl()` commands (`DCMD_HEALTH_GET_STATUS`, `DCMD_HEALTH_RESTART`)
  for structured access from `healthctl`

## Build

Requirements: QNX Software Development Platform 8.0, x86_64 target.

```sh
source ~/qnx800/qnxsdp-env.sh   # sets QNX_HOST / QNX_TARGET, PATH
make                            # qcc -Vgcc_ntox86_64 -Wall -Wextra -O2
```

This produces `healthd` and `healthctl` (ELF 64-bit, interpreter
`/usr/lib/ldqnx-64.so.2`).

## Run

Target used for development and testing: **QNX 8.0.0 x86_64 in QEMU**
(image built with `mkqnximage --type=qemu --arch=x86_64`, guest reached
over SSH with QEMU user networking, `hostfwd=tcp::2222-:22`).

```sh
scp -P 2222 healthd healthctl root@localhost:/data/
ssh -p 2222 root@localhost
/data/healthd &                 # registers /dev/health (run as root)
cat /dev/health
/data/healthctl status
/data/healthctl stall temp      # fault injection
/data/healthctl watch 12        # OK -> STALE -> RESTARTING -> OK
/data/healthctl restart temp
/data/healthctl reset
```

`healthctl` commands: `status`, `watch [seconds]`, `restart <sensor>`,
`stall <sensor>`, `reset`.

For a full walkthrough — SDP install, QEMU image, sshd fixes, the
resource-manager code step by step, and baking healthd into the
system image so it starts at boot — see the
[codelab](docs/codelab.md).

## Boot integration

healthd is baked into the mkqnximage system partition
(`system_files.custom`: `bin/healthd`, `bin/healthctl`) and started
from `post_start.custom`, so `/dev/health` exists from a clean boot
with no manual deploy. Verified: after an image rebuild (which wipes
guest `/data`), `cat /dev/health` answers and the
stall → STALE → RESTARTING → OK cycle works via
`/system/bin/healthctl`.

## Files

| File         | What it is                                              |
|--------------|---------------------------------------------------------|
| `healthd.c`  | The resource manager: sensors, watchdog, /dev/health    |
| `healthctl.c`| CLI client using devctl() and write()                   |
| `health.h`   | Shared status struct and devctl command definitions     |
| `Makefile`   | qcc build                                               |

## Notes

- Timing is deliberately coarse (1-second heartbeats, second-granular
  thresholds) so behaviour is deterministic even under QEMU software
  emulation. On hardware the same design supports much finer periods.
- Sensors are simulated threads so the demo is self-contained; in a
  product they would be replaced by real drivers/processes publishing
  heartbeats, and "restart" would respawn the supervised process.

## License

MIT — see [LICENSE](LICENSE).
