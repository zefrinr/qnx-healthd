/*
 * healthd - a self-healing health monitor as a QNX resource manager.
 *
 * healthd registers /dev/health in the pathname space. Any process can
 * then talk to it with plain POSIX file operations:
 *
 *	cat /dev/health                 status report (read)
 *	echo "stall temp" > /dev/health inject a fault (write)
 *	echo "restart temp" > /dev/health
 *	echo "reset" > /dev/health      zero the counters
 *
 * and healthctl uses devctl() for the same data in structured form.
 *
 * Inside healthd, three simulated sensors (temp, pressure, vibration)
 * run as threads and publish a heartbeat once a second. A watchdog,
 * driven by a Neutrino pulse timer, checks heartbeat freshness once a
 * second: a sensor silent for more than STALE_AFTER seconds is marked
 * STALE, and after RESTART_AFTER more seconds the watchdog restarts it
 * (RESTARTING, then OK again) and bumps its restart counter.
 *
 * This is the canonical Neutrino pattern: a resource manager is just a
 * process that receives messages on a channel and answers them, so
 * "device drivers" and "services" are the same thing, and clients need
 * no special API beyond open/read/write/devctl.
 *
 * Build:  make            (qcc -Vgcc_ntox86_64)
 * Run:    ./healthd &     (needs privilege to attach /dev/health;
 *                          run as root in the QEMU image)
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/resmgr.h>
#include <time.h>
#include <unistd.h>

#include "health.h"

/* Watchdog tuning, in seconds. Deliberately coarse: the demo must be
 * deterministic even under QEMU software emulation (TCG), so nothing
 * here depends on sub-second timing. */
#define BEAT_PERIOD_S	1	/* sensor heartbeat period        */
#define STALE_AFTER_S	3	/* silence longer than this = STALE */
#define RESTART_AFTER_S	2	/* STALE this long -> restart     */
#define RESTARTING_S	2	/* time spent in RESTARTING state */
#define WATCHDOG_CODE	(_PULSE_CODE_MINAVAIL + 1)	/* watchdog pulse */

struct sensor {
	char		name[HEALTH_NAME_LEN];
	int		base_value;	/* centre of the simulated reading */
	bool		stalled;	/* fault injection: stop beating   */
	uint32_t	state;		/* enum health_state               */
	uint32_t	beats;
	uint32_t	restarts;
	int32_t		value;
	time_t		last_beat;
	time_t		state_since;	/* when the current state began    */
	pthread_t	tid;
};

static struct sensor sensors[] = {
	{ .name = "temp",      .base_value = 42   },
	{ .name = "pressure",  .base_value = 1013 },
	{ .name = "vibration", .base_value = 7    },
};
#define NSENSORS (sizeof(sensors) / sizeof(sensors[0]))

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static time_t start_time;

static const char *state_name(uint32_t state)
{
	switch (state) {
	case HEALTH_OK:		return "OK";
	case HEALTH_STALE:	return "STALE";
	case HEALTH_RESTARTING:	return "RESTARTING";
	default:		return "?";
	}
}

static struct sensor *find_sensor(const char *name)
{
	size_t i;

	for (i = 0; i < NSENSORS; i++)
		if (strcmp(sensors[i].name, name) == 0)
			return &sensors[i];
	return NULL;
}

/* Caller must hold lock. */
static void set_state(struct sensor *s, uint32_t state, time_t now)
{
	if (s->state != state) {
		s->state = state;
		s->state_since = now;
	}
}

/* Caller must hold lock. Restart = clear the fault, count it, and sit
 * in RESTARTING briefly so the transition is observable. */
static void restart_sensor(struct sensor *s, time_t now)
{
	s->stalled = false;
	s->restarts++;
	s->last_beat = now;
	set_state(s, HEALTH_RESTARTING, now);
}

/*
 * Simulated sensor: publish a heartbeat and a slightly wobbling value
 * once a second, unless a fault has been injected ("stall"). The
 * wobble is a deterministic function of the beat count, so demo output
 * is reproducible.
 */
static void *sensor_thread(void *arg)
{
	struct sensor *s = arg;

	for (;;) {
		sleep(BEAT_PERIOD_S);
		pthread_mutex_lock(&lock);
		if (!s->stalled) {
			s->beats++;
			s->last_beat = time(NULL);
			s->value = s->base_value +
			    (int)(s->beats % 5) - 2;
		}
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

/*
 * Watchdog: runs on every pulse from the 1-second timer. This is the
 * self-healing state machine: OK -> STALE -> RESTARTING -> OK.
 */
static int watchdog_pulse(message_context_t *ctp, int code,
    unsigned flags, void *handle)
{
	time_t now = time(NULL);
	size_t i;

	(void)ctp; (void)code; (void)flags; (void)handle;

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

/* Fill a structured status snapshot. Caller must hold lock. */
static void fill_status(struct health_status *st, time_t now)
{
	size_t i;

	memset(st, 0, sizeof(*st));
	st->uptime_s = (uint32_t)(now - start_time);
	st->nsensors = NSENSORS;
	for (i = 0; i < NSENSORS; i++) {
		struct sensor *s = &sensors[i];
		struct health_sensor_status *o = &st->sensors[i];

		strlcpy(o->name, s->name, sizeof(o->name));
		o->state = s->state;
		o->age_s = (uint32_t)(now - s->last_beat);
		o->beats = s->beats;
		o->restarts = s->restarts;
		o->value = s->value;
	}
}

/*
 * io_read: serve the human-readable report. The report is rebuilt on
 * every call and the client's file offset (ocb->offset) selects the
 * slice to return, which is all cat(1) and friends need.
 */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
	char report[1024];
	int len, nbytes, status;
	time_t now = time(NULL);
	size_t i;

	if ((status = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK)
		return status;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;	/* no pread() support, keep it simple */

	pthread_mutex_lock(&lock);
	len = snprintf(report, sizeof(report),
	    "healthd uptime: %ds\n"
	    "%-12s %-11s %4s %6s %9s %6s\n",
	    (int)(now - start_time),
	    "sensor", "state", "age", "beats", "restarts", "value");
	for (i = 0; i < NSENSORS && len < (int)sizeof(report); i++) {
		struct sensor *s = &sensors[i];

		len += snprintf(report + len, sizeof(report) - len,
		    "%-12s %-11s %3ds %6u %9u %6d\n",
		    s->name, state_name(s->state),
		    (int)(now - s->last_beat), s->beats, s->restarts,
		    s->value);
	}
	pthread_mutex_unlock(&lock);
	if (len > (int)sizeof(report))
		len = sizeof(report);

	/* Serve report[ocb->offset .. ] up to the client's buffer size. */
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

/*
 * io_write: text commands, one per write:
 *	stall <sensor>		stop its heartbeats (fault injection)
 *	restart <sensor>	restart it now
 *	reset			zero beat/restart counters
 * Unknown commands fail with EINVAL so scripts notice.
 */
static int io_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
	char buf[128], cmd[32], arg[HEALTH_NAME_LEN];
	int status, n;
	struct sensor *s = NULL;
	time_t now = time(NULL);

	if ((status = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK)
		return status;
	if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
		return ENOSYS;

	/* The command text follows the io_write header in the message;
	 * resmgr_msgget copies it out of the client's address space. */
	n = msg->i.nbytes;
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	if (resmgr_msgget(ctp, buf, n, sizeof(msg->i)) < 0)
		return errno;
	buf[n] = '\0';
	buf[strcspn(buf, "\r\n")] = '\0';	/* echo adds a newline */

	arg[0] = '\0';
	if (sscanf(buf, "%31s %15s", cmd, arg) < 1)
		return EINVAL;

	pthread_mutex_lock(&lock);
	if (strcmp(cmd, "reset") == 0) {
		size_t i;
		for (i = 0; i < NSENSORS; i++) {
			sensors[i].beats = 0;
			sensors[i].restarts = 0;
		}
		status = EOK;
	} else if ((s = find_sensor(arg)) == NULL) {
		status = ENOENT;
	} else if (strcmp(cmd, "stall") == 0) {
		s->stalled = true;
		status = EOK;
	} else if (strcmp(cmd, "restart") == 0) {
		restart_sensor(s, now);
		status = EOK;
	} else {
		status = EINVAL;
	}
	pthread_mutex_unlock(&lock);

	if (status != EOK)
		return status;
	_IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
	return _RESMGR_NPARTS(0);
}

/*
 * io_devctl: the structured API healthctl uses. Data travels inline in
 * the message (see _DEVCTL_DATA); the reply is the io_devctl header
 * plus, for GET_STATUS, the status struct.
 */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
	int nbytes = 0;

	switch (msg->i.dcmd) {
	case DCMD_HEALTH_GET_STATUS: {
		struct health_status *st = _DEVCTL_DATA(msg->o);

		pthread_mutex_lock(&lock);
		fill_status(st, time(NULL));
		pthread_mutex_unlock(&lock);
		nbytes = sizeof(*st);
		break;
	}
	case DCMD_HEALTH_RESTART: {
		struct health_cmd *cmd = _DEVCTL_DATA(msg->i);
		struct sensor *s;

		cmd->name[HEALTH_NAME_LEN - 1] = '\0';
		pthread_mutex_lock(&lock);
		s = find_sensor(cmd->name);
		if (s != NULL)
			restart_sensor(s, time(NULL));
		pthread_mutex_unlock(&lock);
		if (s == NULL)
			return ENOENT;
		break;
	}
	default:
		/* Let the iofunc layer answer standard commands
		 * (DCMD_ALL_*) and reject the rest with ENOSYS. */
		return iofunc_devctl_default(ctp, msg, ocb);
	}

	msg->o.ret_val = EOK;
	msg->o.nbytes = nbytes;
	SETIOV(ctp->iov, &msg->o, sizeof(msg->o) + nbytes);
	return _RESMGR_NPARTS(1);
}

int main(void)
{
	dispatch_t *dpp;
	dispatch_context_t *ctp;
	resmgr_attr_t rattr;
	resmgr_connect_funcs_t connect_funcs;
	resmgr_io_funcs_t io_funcs;
	iofunc_attr_t attr;
	struct sigevent event;
	struct itimerspec itime;
	timer_t timer;
	size_t i;

	start_time = time(NULL);

	/* Start the simulated sensors. */
	for (i = 0; i < NSENSORS; i++) {
		sensors[i].state = HEALTH_OK;
		sensors[i].state_since = start_time;
		sensors[i].last_beat = start_time;
		sensors[i].value = sensors[i].base_value;
		if (pthread_create(&sensors[i].tid, NULL,
		    sensor_thread, &sensors[i]) != 0) {
			perror("pthread_create");
			return EXIT_FAILURE;
		}
	}

	/* A dispatch handle owns the channel all messages arrive on.
	 * We create the channel ourselves so the watchdog timer can
	 * connect back to it below. */
	{
		int chid = ChannelCreate(0);

		if (chid == -1 ||
		    (dpp = dispatch_create_channel(chid, 0)) == NULL) {
			perror("dispatch_create_channel");
			return EXIT_FAILURE;
		}
		/* Watchdog: a 1-second timer delivering pulses to our
		 * channel, handled by watchdog_pulse() in the dispatch
		 * loop below. */
		/* flags must be 0 here: MSG_FLAG_ALLOC_PULSE would make
		 * pulse_attach allocate a different code than the one
		 * the timer sends, and the watchdog would never fire. */
		if (pulse_attach(dpp, 0, WATCHDOG_CODE,
		    watchdog_pulse, NULL) == -1) {
			perror("pulse_attach");
			return EXIT_FAILURE;
		}
		{
			int coid = ConnectAttach(0, getpid(), chid,
			    _NTO_SIDE_CHANNEL, 0);

			if (coid == -1) {
				perror("ConnectAttach");
				return EXIT_FAILURE;
			}
			SIGEV_PULSE_INIT(&event, coid,
			    SIGEV_PULSE_PRIO_INHERIT, WATCHDOG_CODE, 0);
		}
	}
	if (timer_create(CLOCK_MONOTONIC, &event, &timer) == -1) {
		perror("timer_create");
		return EXIT_FAILURE;
	}
	itime.it_value.tv_sec = 1;
	itime.it_value.tv_nsec = 0;
	itime.it_interval = itime.it_value;
	if (timer_settime(timer, 0, &itime, NULL) == -1) {
		perror("timer_settime");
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

	printf("healthd: /dev/health ready (%zu sensors)\n", NSENSORS);
	fflush(stdout);

	/* The dispatch loop: block for a message, handle it, repeat.
	 * Sensor threads and the watchdog pulse share this process;
	 * the mutex keeps the shared sensor table consistent. */
	ctp = dispatch_context_alloc(dpp);
	for (;;) {
		if ((ctp = dispatch_block(ctp)) == NULL) {
			perror("dispatch_block");
			return EXIT_FAILURE;
		}
		dispatch_handler(ctp);
	}
}
