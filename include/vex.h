/*
 * vex.h: the Vex probe API for QNX 8.0 programs.
 *
 * Add these calls to the programs you want to test. When a program is not
 * started by the `vex` runner (no VEX_SHM in its environment), every call is
 * a cheap no-op, so the probes can stay in production builds.
 *
 * Server side (the program that acts on requests):
 *
 *     vex_init(VEX_ROLE_SERVER);
 *     ... name_attach() / resmgr_attach() ...
 *     vex_ready();                              // you can take requests now
 *     for (;;) {
 *         rcvid = MsgReceive(...);
 *         vex_point(VEX_PRE_EFFECT, req_id);    // B: holding the request, nothing done
 *         do_the_thing();                       // the side effect
 *         vex_effect(req_id, value);            // record it: Vex audits these
 *         vex_point(VEX_POST_EFFECT, req_id);   // C: acted, client still waiting
 *         MsgReply(...);
 *         vex_point(VEX_PRE_RECEIVE, req_id+1); // A: between requests
 *     }
 *
 * Client side (the program that sends requests and retries):
 *
 *     vex_init(VEX_ROLE_CLIENT);
 *     vex_request(req_id);                      // about to send this request
 *     ... MsgSend() / devctl(), reconnect and retry on failure ...
 *     vex_done(req_id, ok);                     // got a reply
 *
 * A request id must stay the same when the client retries it.
 */
#ifndef VEX_PUBLIC_H
#define VEX_PUBLIC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum vex_role { VEX_ROLE_SERVER = 1, VEX_ROLE_CLIENT = 2 };

enum vex_point_id {
    VEX_PRE_RECEIVE = 1,   /* A: client has sent, server has not received   */
    VEX_PRE_EFFECT  = 2,   /* B: server holds the request, has not acted    */
    VEX_POST_EFFECT = 3,   /* C: server acted, has not replied              */
};

/* Returns 1 when running under the vex runner, 0 otherwise (all calls no-op). */
int  vex_init(enum vex_role role);
void vex_ready(void);
void vex_point(enum vex_point_id point, uint32_t req_id);
void vex_effect(uint32_t req_id, int32_t value);
void vex_request(uint32_t req_id);
void vex_done(uint32_t req_id, int ok);

/* Server generation as counted by the runner (1 for the first start). */
uint32_t vex_generation(void);

#ifdef __cplusplus
}
#endif
#endif
