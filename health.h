/*
 * health.h - shared interface between healthd (the /dev/health resource
 * manager) and healthctl (its command-line client).
 *
 * healthd publishes one device, /dev/health, in the QNX pathname space.
 * Clients use ordinary POSIX operations on it:
 *
 *   read()    -> human-readable status report (try: cat /dev/health)
 *   write()   -> text commands: "stall <sensor>", "restart <sensor>",
 *                "reset"
 *   devctl()  -> structured status / restart, defined below
 */
#ifndef HEALTH_H
#define HEALTH_H

#include <stdint.h>
#include <devctl.h>		/* __DIOF / __DIOT, _DCMD_MISC */

#define HEALTH_MAX_SENSORS	4
#define HEALTH_NAME_LEN		16

/* Sensor states reported by healthd. */
enum health_state {
	HEALTH_OK = 0,		/* heartbeats arriving on schedule   */
	HEALTH_STALE,		/* no heartbeat for too long         */
	HEALTH_RESTARTING	/* watchdog is restarting the sensor */
};

struct health_sensor_status {
	char		name[HEALTH_NAME_LEN];
	uint32_t	state;		/* enum health_state          */
	uint32_t	age_s;		/* seconds since last heartbeat */
	uint32_t	beats;		/* heartbeats received        */
	uint32_t	restarts;	/* watchdog/manual restarts   */
	int32_t		value;		/* latest simulated reading   */
};

struct health_status {
	uint32_t	uptime_s;	/* healthd uptime, seconds    */
	uint32_t	nsensors;
	struct health_sensor_status sensors[HEALTH_MAX_SENSORS];
};

/* Argument for DCMD_HEALTH_RESTART: which sensor to restart. */
struct health_cmd {
	char		name[HEALTH_NAME_LEN];
};

/*
 * devctl() commands. _DCMD_MISC is the class QNX reserves for
 * application-defined commands that don't fit a standard class.
 * __DIOF = data flows From the driver, __DIOT = data flows To it.
 */
#define DCMD_HEALTH_GET_STATUS \
	__DIOF(_DCMD_MISC, 1, struct health_status)
#define DCMD_HEALTH_RESTART \
	__DIOT(_DCMD_MISC, 2, struct health_cmd)

#endif /* HEALTH_H */
