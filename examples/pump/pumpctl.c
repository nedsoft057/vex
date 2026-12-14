/*
 * examples/pump/pumpctl.c: a dosing controller (the client).
 *
 * Opens /dev/vexpump and sends N doses with devctl(). If the driver dies
 * mid-dose it reopens the device once the driver is back and re-sends the
 * same dose id.
 *
 *   pumpctl [-n doses] [-u microliters]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>

#include "vex.h"
#include "pump.h"

static int open_pump(void)
{
    for (int tries = 0; tries < 5000; tries++) {
        int fd = open(PUMP_PATH, O_RDWR);
        if (fd != -1) return fd;
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
    return -1;
}

int main(int argc, char **argv)
{
    int count = 10, ul = 250, opt;
    while ((opt = getopt(argc, argv, "n:u:")) != -1) {
        if (opt == 'n') count = atoi(optarg);
        if (opt == 'u') ul = atoi(optarg);
    }
    if (count <= 0 || count >= PUMP_MAX_REQ || ul <= 0) { fprintf(stderr, "pumpctl: bad arguments\n"); return 2; }
    vex_init(VEX_ROLE_CLIENT);

    int fd = open_pump();
    if (fd == -1) { fprintf(stderr, "pumpctl: %s not found\n", PUMP_PATH); return 1; }

    for (uint32_t id = 1; id <= (uint32_t)count; id++) {
        pump_dose_t d = { .dose_id = id, .microliters = ul };
        vex_request(id);
        for (int attempt = 0;; attempt++) {
            int rc = devctl(fd, DCMD_PUMP_DOSE, &d, sizeof(d), NULL);
            if (rc == EOK) break;
            if (attempt >= 5) { fprintf(stderr, "pumpctl: dose %u failed: %s\n", id, strerror(rc)); vex_done(id, 0); return 1; }
            close(fd);                                   /* the driver is gone */
            fd = open_pump();
            if (fd == -1) { fprintf(stderr, "pumpctl: driver did not come back\n"); vex_done(id, 0); return 1; }
        }
        vex_done(id, 1);
    }
    close(fd);
    return 0;
}
