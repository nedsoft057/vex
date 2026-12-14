/* examples/pump: devctl interface of the infusion pump resource manager. */
#ifndef PUMP_H
#define PUMP_H
#include <stdint.h>
#include <devctl.h>

#define PUMP_PATH     "/dev/vexpump"
#define PUMP_JOURNAL  "/vex_pump_journal"
#define PUMP_MAX_REQ  4096

typedef struct {
    uint32_t dose_id;      /* stays the same when retried */
    int32_t  microliters;  /* in */
    int32_t  delivered;    /* out: total delivered so far */
    int32_t  duplicate;    /* out: 1 if answered from the journal */
} pump_dose_t;

#define DCMD_PUMP_DOSE __DIOTF(_DCMD_MISC, 0x51, pump_dose_t)

#endif
