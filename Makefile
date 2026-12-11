# healthd + healthctl for QNX 8.0 (x86_64 QEMU target).
# Requires the QNX SDP environment:  source ~/qnx800/qnxsdp-env.sh
QCC ?= qcc
CFLAGS ?= -Vgcc_ntox86_64 -Wall -Wextra -O2

all: healthd healthctl

healthd: healthd.c health.h
	$(QCC) $(CFLAGS) -o $@ healthd.c

healthctl: healthctl.c health.h
	$(QCC) $(CFLAGS) -o $@ healthctl.c

clean:
	rm -f healthd healthctl

.PHONY: all clean
