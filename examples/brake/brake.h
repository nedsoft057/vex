/* examples/brake: wire protocol shared by the actuator and the controller. */
#ifndef BRAKE_H
#define BRAKE_H
#include <stdint.h>

#define BRAKE_SERVICE   "vex_brake"
#define BRAKE_HW      "/vex_brake_hw"
#define BRAKE_JOURNAL   "/vex_brake_journal"
#define BRAKE_MAX_REQ   4096
#define BRAKE_MSG_APPLY 0x5601      /* above the _IO_* range */

enum { BRAKE_APPLIED = 0, BRAKE_DUPLICATE = 1 };

typedef struct {
    uint16_t type;
    uint16_t pad;
    uint32_t req_id;      /* stays the same when retried */
    int32_t  pressure;
} brake_msg_t;

typedef struct {
    int32_t  status;
    uint32_t req_id;
    int32_t  total;
} brake_reply_t;

#endif
