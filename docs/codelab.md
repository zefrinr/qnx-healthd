# Build a QNX resource manager: a self-healing health monitor at /dev/health

In this codelab you will build **healthd**, a health monitor for
QNX 8.0 that publishes itself as a device, `/dev/health`, and heals
itself when a monitored sensor stops reporting. When you are done,
this works on the target:

```sh
cat /dev/health                    # status report
echo "stall temp" > /dev/health    # inject a fault
echo "restart temp" > /dev/health  # restart a sensor
echo "reset" > /dev/health         # zero the counters
```

No client library, no socket, no protocol to version — just POSIX
file operations. That is the point of the exercise.

## Why a resource manager?

On QNX Neutrino, a resource manager is an ordinary process that
receives messages on a channel and answers them. Drivers and services
are the same thing, and the pathname space (`/dev/...`) is the
service registry. If you can write a server loop, you can write a
driver — and every tool that speaks `open`/`read`/`write`/`devctl`
can talk to it for free, including `cat` and `echo`.

Health supervision — "is this subsystem alive, and if not, restart
it" — is a core requirement in the markets QNX serves (medical
devices, automotive controllers, industrial gateways), so it makes a
good vehicle for learning the pattern. healthd supervises three
simulated sensors (`temp`, `pressure`, `vibration`) that publish a
heartbeat once a second. A watchdog driven by a Neutrino **pulse
timer** checks freshness once a second: a sensor silent for more than
3 seconds is marked `STALE`; after 2 more seconds the watchdog
restarts it (`RESTARTING`, then `OK` again) and increments its
restart counter. A small CLI, `healthctl`, reads the same state in
structured form via `devctl()`.

Everything below was run and verified on QNX 8.0.0 x86_64 in QEMU
(software emulation, no KVM) from an Ubuntu 24.04 host. Timing in
healthd is deliberately coarse — 1-second heartbeats, second-granular
thresholds — so behaviour is deterministic even under emulation. The
few places where your machine may differ are called out.

## What you will learn

- Installing QNX SDP 8.0 headlessly with the Software Center
  command-line client (no GUI, no 20 GB Quick Start image)
- Building a bootable QEMU image with `mkqnximage` and reaching it
  over SSH — including the three sshd failures you will hit on the
  way and how to fix them
- Cross-compiling with `qcc` and deploying to the guest
- The resource manager skeleton: dispatch channel, `resmgr_attach`,
  `iofunc` defaults, and custom `io_read` / `io_write` / `io_devctl`
  handlers
- Delivering timer pulses into a dispatch loop (`pulse_attach`,
  `SIGEV_PULSE`) — and the one flag that silently breaks it
- Baking your service into the system image so it starts at boot

## Prerequisites

- A Linux host (this codelab used Ubuntu 24.04 x86_64; QNX documents
  Ubuntu 22.04/24.04 for the QEMU workflow). Budget ~10 GB of disk:
  the SDP is ~3.6 GB installed and the guest image ~160 MB.
- QEMU: `sudo apt install -y qemu-system-x86`
- A free myQNX account and a QNX SDP 8.0 non-commercial licence
  (next step).
- Basic C. No prior QNX experience assumed; POSIX file I/O is enough.

The finished source is in this repository (`healthd.c`, `healthctl.c`,
`health.h`, `Makefile`). The codelab walks through it in build order;
clone the repo and read along, or type the code as you go.

## Step 1: Get the licence and install SDP 8.0

1. Create a myQNX account at <https://www.qnx.com/account/>.
2. Request the free non-commercial licence at
   <https://www.qnx.com/getqnx> (QNX Everywhere programme).
3. In the myQNX License Manager, **accept and deploy** the licence to
   your email address. Accepting alone is the common failure — the
   licence must show as *Deployed* before downloads and activation
   work. Entitlement can take up to ~30 minutes to appear.
4. Note the licence key from the licence's Summary tab. There is no
   licence-file download; the key is text, and you will paste it into
   the command-line client below.
5. Download **QNX Software Center 2.0.4 – Linux Hosts** (~100 MB
   `.run` file) from the myQNX download area. SDP 8.0 packages are
   only delivered through Software Center — there is no direct
   offline installer to grab instead.

Install Software Center and then the SDP, all headless:

```sh
# Software Center (extracts and installs to ~/qnx/qnxsoftwarecenter)
chmod +x qnx-setup-2.0.4-*-linux.run
./qnx-setup-2.0.4-*-linux.run   # or extract and run start.sh -y -d -t ~/qnx

CLT=~/qnx/qnxsoftwarecenter/qnxsoftwarecenter_clt

# Activate the licence on this host
$CLT -addLicenseKey <YOUR-LICENCE-KEY>
$CLT -activateAll
# -> [<key>] - Activated - QNX Software Development Platform 8.0 ...

# Download and install the SDP 8.0 baseline (~3.6 GB)
$CLT -myqnx.user <your-email> -myqnx.password '<your-password>' \
    -cleanInstall -mirrorBaseline qnx800 \
    -installBaseline com.qnx.qnx800 -destination ~/qnx800
```

Notes from doing this for real:

- The mirror step needs your myQNX credentials; licence activation
  alone does not authorise package downloads. Without credentials
  the mirror fails with `Server synchronization failed: Request
  requires authorization`.
- Do **not** install the Quick Start QEMU package
  (`com.qnx.qnx800.quickstart.qemu`, ~20 GB). Step 2 builds a ~160 MB
  image instead.
- If `qcc` later says `You don't have a valid license for this
  product`, check where the licence file landed. The CLT writes it
  under the *effective* user's `~/.qnx/license/`; if you ran the CLT
  as a different user (e.g. root) than you compile as, copy the
  `licenses` file into your own `~/.qnx/license/`.

**Checkpoint:** the SDP environment loads and the compiler lists its
targets.

```sh
source ~/qnx800/qnxsdp-env.sh   # sets QNX_HOST/QNX_TARGET, PATH; every shell
which qcc mkqnximage
qcc -V
```

```
cc: targets available in .../host/linux/x86_64/etc/qcc:
	12.2.0,gcc_ntox86_64_cxx
	12.2.0,gcc_ntoaarch64le
	12.2.0,gcc_ntox86_64_gpp
	12.2.0,gcc_ntox86_64	(default)
	...
```

Licence activation is host-side; nothing activates inside the guest.

## Step 2: Build a QEMU image and boot QNX

```sh
ssh-keygen -t ed25519 -f ~/.ssh/id_ed25519   # if you don't have a key yet
source ~/qnx800/qnxsdp-env.sh
mkdir -p ~/qnxvm && cd ~/qnxvm
mkqnximage --type=qemu --arch=x86_64 \
  --ssh-ident=$HOME/.ssh/id_ed25519.pub \
  --hostname=qnx-health --noprompt --build
```

The build takes seconds and produces `output/disk-qemu` (~157 MB raw
disk), `output/ifs.bin` (~11 MB boot image) and a `.vmdk` wrapper.
Options persist in `local/options`, so later rebuilds are just
`mkqnximage --noprompt --build` in the same directory. Note that a
rebuild regenerates the data partition — anything you wrote to the
guest's `/data` at runtime is lost.

Boot it with explicit QEMU user networking (SSH port-forward). Do not
use `mkqnximage --run`: it sets up libvirt bridge networking and
commonly leaves the guest unreachable.

```sh
qemu-system-x86_64 \
  -accel tcg -cpu Skylake-Client -m 768 -smp 2 \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu,format=raw,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp::2222-:22 \
  -device virtio-net-pci,netdev=net0,mac=52:54:00:b6:c2:f9 \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -display none -monitor none \
  -chardev socket,id=ser0,path=qemu-serial.sock,server=on,wait=off,logfile=qemu-serial.log \
  -serial chardev:ser0 \
  -pidfile qemu.pid
```

Three details in that command are load-bearing, each found the hard
way:

- **No `-machine q35`.** With q35 the IFS disk driver finds no IDE
  interface (`xpt_configure: No eide interfaces found`, `/dev/hd0`
  missing, mounts fail). The default i440fx machine matches
  mkqnximage's own run script.
- **`-cpu Skylake-Client`** (or `max`). `-cpu qemu64` and
  `-cpu SandyBridge` hang early in boot under TCG.
- **`-kernel output/ifs.bin` is required**; the disk alone does not
  boot this image.

Guest RAM of 768 MiB and 2 vCPUs is plenty. Without `/dev/kvm` on the
host you get TCG software emulation: boot to login takes ~25–45 s.
The serial console (root shell, no login) is on the unix socket —
keep `qemu-serial.log` in mind, it is your best debugging tool when
networking or sshd is down. Stop the guest with
`kill $(cat qemu.pid)`.

**Checkpoint:** the serial log ends with `Startup complete` and

```
QNX qnx-health 8.0.0 ... x86pc x86_64
```

You will also see `Memory fault (core dumped)` right after
`---> Starting sshd`. That is the stock sshd dying — expected, and
the next step fixes it.

## Step 3: Fix sshd in the image

Out of the box, SSH to the guest resets during key exchange
(`kex_exchange_identification: read: Connection reset by peer`).
Bisecting the stock `sshd_config` in the guest isolated three
independent causes in this SDP 8.0 / QEMU combination:

1. **The RSA host key.** `sshd -t` with only
   `HostKey /data/var/ssh/ssh_host_rsa_key` segfaults (exit 139),
   even with a freshly generated RSA-3072 key. The ed25519 host key
   alone is fine.
2. **`UsePAM yes`.** With an ed25519-only config, the sshd child
   dies on connect (`recv_rexec_state: ssh_msg_recv failed`).
   `UsePAM no` reaches authentication.
3. **Daemonizing.** Even with a fixed config, plain `sshd -f cfg`
   forks a child that dies the same way, and the listener exits
   after the first connection. Foreground `sshd -D -f cfg` works and
   survives multiple connections.

(The `sshd-auth`/`sshd-session` binaries *are* present in
`/system/bin/`; older write-ups about a missing `sshd-auth` did not
apply here. Note `/usr` is a read-only union, so the config's
`SshdSessionPath /system/bin/sshd-session` line is required — the
default `/usr/libexec/sshd-session` does not exist.)

mkqnximage images are customised through snippet files in
`local/snippets/`. `post_start.custom` runs at the end of system
startup. Append a working sshd to it:

```sh
cat >> ~/qnxvm/local/snippets/post_start.custom <<'EOF'

# Working sshd: stock sshd segfaults on the RSA host key, with
# UsePAM yes, and when daemonizing. ed25519 + UsePAM no + -D works.
grep -v ssh_host_rsa_key /system/etc/ssh/sshd_config | sed 's/UsePAM yes/UsePAM no/' > /data/sshd_config
(while true; do /system/bin/sshd -D -f /data/sshd_config -E /data/sshd.log; sleep 2; done) &
EOF
cd ~/qnxvm && mkqnximage --noprompt --build
```

Reboot the guest (kill QEMU, start it again with the Step 2 command).
The stock sshd still memory-faults in the boot log — harmless; ours
starts from `post_start`.

**Checkpoint:** SSH works from a clean boot. Note the explicit
identity: plain `ssh -p 2222 root@localhost` is denied even though
`~/.ssh/id_ed25519` is a default identity name, so always pass
`-o IdentitiesOnly=yes -i ~/.ssh/id_ed25519` (same for `scp`, with
`-P 2222`). After an image rebuild the host key changes; clear it
with `ssh-keygen -R '[localhost]:2222'`.

```sh
ssh -p 2222 -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519 root@localhost 'uname -a; id'
# QNX qnx-health 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
# uid=0(root) gid=0(root) groups=0(root)
```

Guest facts worth knowing: there is no `ps` (use `pidin` /
`pidin ar`), `slog2info` shows the system log, `/data` is the
writable partition, and the guest gets `10.0.2.15` by DHCP from
QEMU's user networking.

## Step 4: Cross-compile and deploy a smoke test

Prove the toolchain end to end before writing the real code:

```c
/* hello.c */
#include <stdio.h>
#include <sys/utsname.h>

int main(void)
{
	struct utsname u;
	uname(&u);
	printf("hello from QNX: %s %s %s %s\n",
	    u.sysname, u.nodename, u.release, u.machine);
	return 0;
}
```

```sh
source ~/qnx800/qnxsdp-env.sh
qcc -Vgcc_ntox86_64 -o hello hello.c
scp -P 2222 -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519 hello root@localhost:/data/
ssh -p 2222 -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519 root@localhost '/data/hello'
# hello from QNX: QNX qnx-health 8.0.0 x86pc
```

`file hello` on the host shows an ELF 64-bit executable with
interpreter `/usr/lib/ldqnx-64.so.2` — a QNX binary, not a Linux one.
This edit → `qcc` → `scp` → run loop is the whole development cycle
for the rest of the codelab.

## Step 5: The resource manager skeleton

A resource manager needs four things: a dispatch channel to receive
messages on, a pathname to publish, handler tables, and a message
loop. Here is `main()` from `healthd.c`, reduced to the skeleton
(sensor threads and the watchdog arrive in Step 7):

```c
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>

int main(void)
{
	dispatch_t *dpp;
	dispatch_context_t *ctp;
	resmgr_attr_t rattr;
	resmgr_connect_funcs_t connect_funcs;
	resmgr_io_funcs_t io_funcs;
	iofunc_attr_t attr;

	/* A dispatch handle owns the channel all messages arrive on.
	 * We create the channel ourselves so the watchdog timer can
	 * connect back to it later. */
	int chid = ChannelCreate(0);
	if (chid == -1 ||
	    (dpp = dispatch_create_channel(chid, 0)) == NULL) {
		perror("dispatch_create_channel");
		return EXIT_FAILURE;
	}

	/* iofunc provides the default connect/io handlers (open, close,
	 * stat, ...); we override only read, write and devctl. */
	iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
	    _RESMGR_IO_NFUNCS, &io_funcs);
	io_funcs.read = (void *)io_read;
	io_funcs.write = (void *)io_write;
	io_funcs.devctl = (void *)io_devctl;

	iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

	memset(&rattr, 0, sizeof(rattr));
	rattr.nparts_max = 1;
	rattr.msg_max_size = 2048;

	/* Publish /dev/health in the pathname space. From here on,
	 * open("/dev/health") anywhere on the system reaches us. */
	if (resmgr_attach(dpp, &rattr, "/dev/health", _FTYPE_ANY, 0,
	    &connect_funcs, &io_funcs, &attr) == -1) {
		perror("resmgr_attach /dev/health");
		return EXIT_FAILURE;
	}

	printf("healthd: /dev/health ready\n");
	fflush(stdout);

	/* The dispatch loop: block for a message, handle it, repeat. */
	ctp = dispatch_context_alloc(dpp);
	for (;;) {
		if ((ctp = dispatch_block(ctp)) == NULL) {
			perror("dispatch_block");
			return EXIT_FAILURE;
		}
		dispatch_handler(ctp);
	}
}
```

Things to notice:

- **`dispatch_t` is opaque in QNX 8.** There is no `dpp->chid` to
  peek at and no `dispatch_connect()`. If anything else (like our
  watchdog timer) needs to send messages to the dispatch channel,
  create the channel yourself with `ChannelCreate()` and hand it to
  `dispatch_create_channel()`, as above.
- **`iofunc` does the boring parts.** Open, close, stat and the
  other connect/io messages get correct default behaviour; you
  override only the handlers that make your device *yours*. The
  casts on assignment are needed because the QNX 8 headers type the
  OCB parameter as `void *` in the handler table.
- **`resmgr_attach` is the publish step.** The pathname is the API.
  Attaching under `/dev` needs privilege, so healthd runs as root in
  the QEMU image. (On a security-policy image, mkqnximage's
  `post_start.custom` comments show the `START(healthd_t)` form for
  running resource managers under secpol; our image has security
  off, so plain execution works.)
- **The loop is single-threaded.** Messages are handled one at a
  time, which keeps the shared sensor table easy to reason about;
  sensor threads and the watchdog synchronise with one mutex.

## Step 6: read, write, devctl — the device interface

The shared header defines the structured interface first
(`health.h`):

```c
#define HEALTH_MAX_SENSORS	4
#define HEALTH_NAME_LEN		16

enum health_state {
	HEALTH_OK = 0,
	HEALTH_STALE,
	HEALTH_RESTARTING
};

struct health_sensor_status {
	char		name[HEALTH_NAME_LEN];
	uint32_t	state;
	uint32_t	age_s;		/* seconds since last heartbeat */
	uint32_t	beats;
	uint32_t	restarts;
	int32_t		value;
};

struct health_status {
	uint32_t	uptime_s;
	uint32_t	nsensors;
	struct health_sensor_status sensors[HEALTH_MAX_SENSORS];
};

struct health_cmd {
	char		name[HEALTH_NAME_LEN];
};

/* _DCMD_MISC is the class QNX reserves for application-defined
 * commands. __DIOF = data flows From the driver, __DIOT = To it. */
#define DCMD_HEALTH_GET_STATUS \
	__DIOF(_DCMD_MISC, 1, struct health_status)
#define DCMD_HEALTH_RESTART \
	__DIOT(_DCMD_MISC, 2, struct health_cmd)
```

### io_read: serve the report

`cat /dev/health` is just a client calling `read()` until it returns
0. The handler rebuilds the report on every call and uses the
client's file offset (`ocb->offset`, maintained by iofunc) to serve
the right slice:

```c
static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
	char report[1024];
	int len, nbytes, status;
	/* ... build the text report into report[], len bytes ... */

	if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK)
		return status;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;	/* no pread() support, keep it simple */

	/* ... snprintf the header and one line per sensor ... */

	if (ocb->offset >= len)
		nbytes = 0;
	else {
		nbytes = len - (int)ocb->offset;
		if (nbytes > (int)msg->i.nbytes)
			nbytes = msg->i.nbytes;
	}
	if (nbytes > 0) {
		SETIOV(ctp->iov, report + ocb->offset, nbytes);
		ocb->offset += nbytes;
		ocb->attr->flags |= IOFUNC_ATTR_ATIME;
	}
	/* QNX 8: the byte count goes back as the MsgReply status. */
	_IO_SET_READ_NBYTES(ctp, nbytes);
	return _RESMGR_NPARTS(nbytes > 0 ? 1 : 0);
}
```

> **QNX 8 gotcha:** `io_read_t`/`io_write_t` have no reply struct.
> QNX 6 style code that sets `msg->o.nbytes` does not compile — the
> unions contain only the request structs, and the byte count is
> returned with the `MsgReply` status via `_IO_SET_READ_NBYTES()` /
> `_IO_SET_WRITE_NBYTES()` (from `<sys/iomsg.h>`) before returning
> `_RESMGR_NPARTS(...)`.

### io_write: text commands

`echo "stall temp" > /dev/health` delivers the command text after
the `io_write` header in the message; `resmgr_msgget()` copies it
out of the client's address space:

```c
	n = msg->i.nbytes;
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	if (resmgr_msgget(ctp, buf, n, sizeof(msg->i)) < 0)
		return errno;
	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';	/* echo adds a newline */
```

Parsing is deliberately small: `stall <sensor>`,
`restart <sensor>`, `reset`. Unknown sensors fail with `ENOENT` and
unknown commands with `EINVAL`, so shell scripts notice mistakes
instead of silently succeeding.

### io_devctl: the structured API

`devctl()` data travels inline in the message; `_DEVCTL_DATA()`
points at it. For `GET_STATUS` the reply is the `io_devctl` header
plus the status struct; anything unrecognised falls through to
`iofunc_devctl_default()`, which answers the standard `DCMD_ALL_*`
commands and rejects the rest:

```c
	switch (msg->i.dcmd) {
	case DCMD_HEALTH_GET_STATUS: {
		struct health_status *st = _DEVCTL_DATA(msg->o);
		pthread_mutex_lock(&lock);
		fill_status(st, time(NULL));
		pthread_mutex_unlock(&lock);
		nbytes = sizeof(*st);
		break;
	}
	case DCMD_HEALTH_RESTART:
		/* ... find sensor by name, restart it, or ENOENT ... */
		break;
	default:
		return iofunc_devctl_default(ctp, msg, ocb);
	}
	msg->o.ret_val = EOK;
	msg->o.nbytes = nbytes;
	SETIOV(ctp->iov, &msg->o, sizeof(msg->o) + nbytes);
	return _RESMGR_NPARTS(1);
```

## Step 7: Sensors and the pulse watchdog

The sensors are simulated threads so the demo is self-contained. In
a product they would be real drivers or processes publishing
heartbeats, and "restart" would respawn the supervised process; the
supervision logic would not change.

```c
#define BEAT_PERIOD_S	1	/* sensor heartbeat period        */
#define STALE_AFTER_S	3	/* silence longer than this = STALE */
#define RESTART_AFTER_S	2	/* STALE this long -> restart     */
#define RESTARTING_S	2	/* time spent in RESTARTING state */
#define WATCHDOG_CODE	(_PULSE_CODE_MINAVAIL + 1)

static void *sensor_thread(void *arg)
{
	struct sensor *s = arg;

	for (;;) {
		sleep(BEAT_PERIOD_S);
		pthread_mutex_lock(&lock);
		if (!s->stalled) {	/* fault injection flips this */
			s->beats++;
			s->last_beat = time(NULL);
			s->value = s->base_value +
			    (int)(s->beats % 5) - 2;
		}
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}
```

The value wobble is a deterministic function of the beat count, so
demo output is reproducible run after run.

The watchdog is a 1-second POSIX timer that delivers a Neutrino
**pulse** — a small, non-blocking message — to the dispatch channel,
where `pulse_attach` routes it to a handler inside the same dispatch
loop that serves clients. No extra thread, no signal-handler
restrictions:

```c
	/* flags must be 0 here: MSG_FLAG_ALLOC_PULSE would make
	 * pulse_attach allocate a different code than the one
	 * the timer sends, and the watchdog would never fire. */
	if (pulse_attach(dpp, 0, WATCHDOG_CODE,
	    watchdog_pulse, NULL) == -1) { /* ... */ }

	int coid = ConnectAttach(0, getpid(), chid,
	    _NTO_SIDE_CHANNEL, 0);
	SIGEV_PULSE_INIT(&event, coid,
	    SIGEV_PULSE_PRIO_INHERIT, WATCHDOG_CODE, 0);
	timer_create(CLOCK_MONOTONIC, &event, &timer);
	itime.it_value.tv_sec = 1;
	itime.it_interval = itime.it_value;
	timer_settime(timer, 0, &itime, NULL);
```

> **The flag that silently breaks everything:** passing
> `MSG_FLAG_ALLOC_PULSE` to `pulse_attach` makes it allocate its own
> pulse code and ignore the one you pass. The timer keeps sending
> your code, no handler matches, the watchdog never fires — and
> nothing returns an error. The symptom is a sensor whose age grows
> forever while its state stays `OK`, with read/write/devctl all
> working, which is exactly how we isolated it. Pass `0`.

The handler is the self-healing state machine,
`OK -> STALE -> RESTARTING -> OK`:

```c
static int watchdog_pulse(message_context_t *ctp, int code,
    unsigned flags, void *handle)
{
	time_t now = time(NULL);

	pthread_mutex_lock(&lock);
	for (i = 0; i < NSENSORS; i++) {
		struct sensor *s = &sensors[i];
		time_t age = now - s->last_beat;

		switch (s->state) {
		case HEALTH_OK:
			if (age > STALE_AFTER_S)
				set_state(s, HEALTH_STALE, now);
			break;
		case HEALTH_STALE:
			if (age <= STALE_AFTER_S)
				set_state(s, HEALTH_OK, now);
			else if (now - s->state_since >= RESTART_AFTER_S)
				restart_sensor(s, now);
			break;
		case HEALTH_RESTARTING:
			if (now - s->state_since >= RESTARTING_S)
				set_state(s, HEALTH_OK, now);
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return 0;
}
```

`restart_sensor()` clears the fault, increments the restart counter,
refreshes `last_beat`, and parks the sensor in `RESTARTING` for two
seconds so the transition is observable instead of instantaneous.

## Step 8: Build, deploy, inject a fault

```sh
source ~/qnx800/qnxsdp-env.sh
make
# qcc -Vgcc_ntox86_64 -Wall -Wextra -O2 -o healthd healthd.c
# qcc -Vgcc_ntox86_64 -Wall -Wextra -O2 -o healthctl healthctl.c
scp -P 2222 -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519 \
    healthd healthctl root@localhost:/data/
ssh -p 2222 -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519 root@localhost
```

In the guest:

```sh
chmod +x /data/healthd /data/healthctl
/data/healthd > /data/healthd.log 2>&1 &
sleep 3; cat /data/healthd.log
# healthd: /dev/health ready (3 sensors)
ls -l /dev/health
# crw-rw-rw-  1 root root 0,   1 ... /dev/health
cat /dev/health
# healthd uptime: 3s
# sensor       state        age  beats  restarts  value
# temp         OK            0s      3         0     43
# pressure     OK            0s      3         0   1014
# vibration    OK            0s      3         0      8
/data/healthctl status        # identical table, via devctl
```

**Checkpoint:** `/dev/health` exists as a character device and both
`cat` (read) and `healthctl status` (devctl) report three `OK`
sensors with advancing beat counts.

Now the fault-injection demo — stall a sensor and watch the watchdog
heal it:

```sh
/data/healthctl stall temp
# fault injected: temp will stop beating
/data/healthctl watch 12
```

```
healthd uptime: 6s
sensor       state        age  beats  restarts  value
temp         STALE         4s      2         0     42
pressure     OK            0s      6         0   1012
vibration    OK            0s      6         0      6

healthd uptime: 8s
sensor       state        age  beats  restarts  value
temp         RESTARTING    0s      3         1     43
...

healthd uptime: 10s
sensor       state        age  beats  restarts  value
temp         OK            0s      5         1     40
```

(Exact uptimes depend on when you stall; the sequence
`OK -> STALE -> RESTARTING -> OK` and `restarts` incrementing to 1
are the invariant. The other sensors stay `OK` throughout.)

Exercise the remaining paths:

```sh
echo "restart pressure" > /dev/health     # write() command
/data/healthctl status                    # pressure RESTARTING, restarts 1
/data/healthctl restart vibration         # devctl() command
# restart requested: vibration
/data/healthctl stall nosuch              # unknown sensor
# write /dev/health: No such file or directory   (exit=1)
/data/healthctl reset
# counters reset
pidin ar | grep healthd                   # find the pid (no ps in guest)
```

Redeploying while healthd runs: `scp` to `/data/healthd.new`, kill
the old pid, `mv` it into place, restart. Copying directly over a
running binary is asking for trouble.

## Step 9: Bake it into the image so it starts at boot

A service you have to `scp` in after every boot is a demo, not a
product. mkqnximage snippet files control image contents:
`local/snippets/system_files.custom` is a list of mkifs buildfile
lines for the system partition (mounted at `/system` in the guest),
and `post_start.custom` already runs our sshd fix. Add healthd to
both:

```sh
cat >> ~/qnxvm/local/snippets/system_files.custom <<'EOF'

# healthd: self-healing health monitor at /dev/health
[perms=555] bin/healthd=/home/you/qnx-healthd/healthd
[perms=555] bin/healthctl=/home/you/qnx-healthd/healthctl
EOF

cat >> ~/qnxvm/local/snippets/post_start.custom <<'EOF'

# Start the health monitor at boot
/system/bin/healthd > /data/healthd.log 2>&1 &
EOF

cd ~/qnxvm && mkqnximage --noprompt --build
```

(Adjust the binary paths to where you built them; they are absolute
host paths in the buildfile.) Reboot the guest and verify from a
clean boot — no `scp`, nothing copied by hand. Remember the rebuild
wiped `/data`, so if `/dev/health` answers now, it came from the
image:

```sh
ssh -p 2222 -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519 root@localhost
ls -l /system/bin/healthd /system/bin/healthctl /dev/health
# crw-rw-rw-  1 root root 0,   1 ... /dev/health
# -r-xr-xr-x  1 root root 13920 ... /system/bin/healthctl
# -r-xr-xr-x  1 root root 19128 ... /system/bin/healthd
cat /data/healthd.log
# healthd: /dev/health ready (3 sensors)
pidin ar | grep healthd
#  299027 /system/bin/healthd
cat /dev/health
# healthd uptime: 14s
# sensor       state        age  beats  restarts  value
# temp         OK            1s     13         0     43
# pressure     OK            1s     13         0   1014
# vibration    OK            1s     13         0      8
```

**Checkpoint:** the fault cycle still works from the baked-in
service:

```sh
/system/bin/healthctl stall temp
/system/bin/healthctl watch 12
# temp: OK (age growing, beats frozen) -> STALE -> RESTARTING
#       (restarts 1) -> OK, other sensors OK throughout
```

That is the whole product: QNX boots, healthd registers
`/dev/health`, and supervision runs without anyone logging in.

## Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| Mirror/install: `Request requires authorization` | Package download needs myQNX credentials; licence activation alone is not enough | Pass `-myqnx.user` / `-myqnx.password` to the CLT install command (Step 1) |
| `qcc`: `You don't have a valid license` | Licence file under a different user's `~/.qnx/license/` than you compile as | Copy the `licenses` file into your `~/.qnx/license/` |
| Guest: `No eide interfaces found`, `/dev/hd0` missing | QEMU `-machine q35` hides the IDE disk from the IFS driver | Use the default i440fx machine (Step 2) |
| Guest hangs early in boot under TCG | `-cpu qemu64` / `SandyBridge` | `-cpu Skylake-Client` (or `max`) |
| Boot log: `Memory fault` after `Starting sshd`; SSH resets in key exchange | Stock sshd segfaults on RSA host key, `UsePAM yes`, and daemonizing | ed25519-only config + `UsePAM no` + foreground `sshd -D` from `post_start.custom` (Step 3) |
| SSH: `Permission denied (publickey,...)` with the right key in `~/.ssh` | Guest sshd wants the identity offered explicitly | Always `ssh -o IdentitiesOnly=yes -i ~/.ssh/id_ed25519` (scp: `-P 2222` plus the same options) |
| SSH host key mismatch after image rebuild | Rebuild regenerates the data partition and host keys | `ssh-keygen -R '[localhost]:2222'` |
| `msg->o.nbytes` does not compile in io_read/io_write | QNX 8 removed the reply struct; byte count rides the MsgReply status | `_IO_SET_READ_NBYTES` / `_IO_SET_WRITE_NBYTES` before `_RESMGR_NPARTS` (Step 6) |
| `dpp->chid` incomplete-type error | `dispatch_t` is opaque in QNX 8 | `ChannelCreate()` + `dispatch_create_channel()` (Step 5) |
| Sensor age grows forever, state stays `OK`, no errors | `MSG_FLAG_ALLOC_PULSE` made `pulse_attach` allocate a different code than the timer sends | `pulse_attach(dpp, 0, code, func, NULL)` (Step 7) |
| No `ps` in guest | Minimal image | `pidin` / `pidin ar`; logs via `slog2info` |
| Files vanished from guest `/data` | Image rebuild regenerates the data partition | Bake files into the image (Step 9) or re-`scp` after rebuild |

## Where to go next

- **Supervise real processes.** Replace the sensor threads with
  heartbeat messages from actual drivers/services (a second resource
  manager, or `MsgSend` to a channel healthd owns), and make
  "restart" respawn the supervised process. The state machine and
  device interface stay as they are.
- **Finer timing on hardware.** The 1-second granularity is for
  deterministic demos under emulation. On a real target, drop the
  pulse period to milliseconds and use `clock_gettime` ages; the
  design does not change.
- **More of the pathname space.** Publish per-sensor devices
  (`/dev/health/temp`) with `resmgr_attach` per sensor, or add
  `io_notify` so clients can `select()`/`poll()` for state changes
  instead of polling `read()`.
- **Structured events.** Add a devctl that returns the restart
  history, or write state transitions to `slog2` so `slog2info`
  shows the healing timeline.
- **Security policy.** On a secpol image, run healthd under its own
  type via the `START(healthd_t)` form documented in
  `post_start.custom`, and drop root after attaching.

## Summary

You installed QNX SDP 8.0 headlessly, built and booted a QEMU image
(fixing its sshd along the way), and wrote a resource manager that
publishes `/dev/health`, serves status over `read()`, takes commands
over `write()`, exposes a structured `devctl()` API, and heals a
stalled sensor using a pulse-timer watchdog — then baked it into the
system image so it starts at boot. That is the canonical Neutrino
pattern end to end: a process, a channel, a pathname, and clients
that need nothing but POSIX.

Source: this repository (`healthd.c`, `healthctl.c`, `health.h`),
MIT licensed. Built and verified on QNX 8.0.0 x86_64 in QEMU with
the SDP 8.0 `qcc` toolchain (GCC 12.2.0, `gcc_ntox86_64`).
