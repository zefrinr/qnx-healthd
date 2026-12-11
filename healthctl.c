/*
 * healthctl - command-line client for the /dev/health resource manager.
 *
 *	healthctl status		structured status via devctl()
 *	healthctl watch [seconds]	status once a second (default 10)
 *	healthctl restart <sensor>	restart via devctl()
 *	healthctl stall <sensor>	inject a fault via write()
 *	healthctl reset			zero counters via write()
 *
 * Note what is NOT here: no QNX-specific client library, no socket, no
 * protocol to version. /dev/health is a device like any other, so
 * open/devctl/write are the whole API. (cat /dev/health works too.)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "health.h"

static const char *state_name(uint32_t state)
{
	switch (state) {
	case HEALTH_OK:		return "OK";
	case HEALTH_STALE:	return "STALE";
	case HEALTH_RESTARTING:	return "RESTARTING";
	default:		return "?";
	}
}

static int open_health(void)
{
	int fd = open("/dev/health", O_RDWR);

	if (fd == -1)
		perror("open /dev/health (is healthd running?)");
	return fd;
}

static int print_status(int fd)
{
	struct health_status st;
	uint32_t i;

	if (devctl(fd, DCMD_HEALTH_GET_STATUS, &st, sizeof(st), NULL) != EOK) {
		perror("devctl DCMD_HEALTH_GET_STATUS");
		return -1;
	}
	printf("healthd uptime: %us\n", st.uptime_s);
	printf("%-12s %-11s %4s %6s %9s %6s\n",
	    "sensor", "state", "age", "beats", "restarts", "value");
	for (i = 0; i < st.nsensors; i++) {
		struct health_sensor_status *s = &st.sensors[i];

		printf("%-12s %-11s %3us %6u %9u %6d\n",
		    s->name, state_name(s->state), s->age_s, s->beats,
		    s->restarts, s->value);
	}
	return 0;
}

/* Send a text command through write(), e.g. "stall temp". */
static int send_command(int fd, const char *cmd, const char *arg)
{
	char buf[64];
	int len = snprintf(buf, sizeof(buf), "%s %s", cmd, arg ? arg : "");

	if (write(fd, buf, len) != len) {
		perror("write /dev/health");
		return -1;
	}
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
	    "usage: %s status | watch [seconds] | restart <sensor> |"
	    " stall <sensor> | reset\n", prog);
}

int main(int argc, char *argv[])
{
	int fd, rc = EXIT_SUCCESS;

	if (argc < 2) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}
	if ((fd = open_health()) == -1)
		return EXIT_FAILURE;

	if (strcmp(argv[1], "status") == 0) {
		if (print_status(fd) != 0)
			rc = EXIT_FAILURE;
	} else if (strcmp(argv[1], "watch") == 0) {
		int seconds = argc > 2 ? atoi(argv[2]) : 10;
		int i;

		for (i = 0; i < seconds; i++) {
			if (print_status(fd) != 0) {
				rc = EXIT_FAILURE;
				break;
			}
			if (i + 1 < seconds) {
				printf("\n");
				fflush(stdout);
				sleep(1);
			}
		}
	} else if (strcmp(argv[1], "restart") == 0 && argc > 2) {
		struct health_cmd cmd;

		memset(&cmd, 0, sizeof(cmd));
		strlcpy(cmd.name, argv[2], sizeof(cmd.name));
		if (devctl(fd, DCMD_HEALTH_RESTART, &cmd, sizeof(cmd),
		    NULL) != EOK) {
			perror("devctl DCMD_HEALTH_RESTART");
			rc = EXIT_FAILURE;
		} else {
			printf("restart requested: %s\n", argv[2]);
		}
	} else if (strcmp(argv[1], "stall") == 0 && argc > 2) {
		if (send_command(fd, "stall", argv[2]) != 0)
			rc = EXIT_FAILURE;
		else
			printf("fault injected: %s will stop beating\n",
			    argv[2]);
	} else if (strcmp(argv[1], "reset") == 0) {
		if (send_command(fd, "reset", NULL) != 0)
			rc = EXIT_FAILURE;
		else
			printf("counters reset\n");
	} else {
		usage(argv[0]);
		rc = EXIT_FAILURE;
	}

	close(fd);
	return rc;
}
