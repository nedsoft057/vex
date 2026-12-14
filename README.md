# Vex

**Your retry just fired the brake twice. Vex proves it.**

Vex is a fault injection tool for QNX 8.0 message passing. You point it at **your** server and **your** client. It crashes the server at an exact IPC state, restarts it, lets your client retry, and then checks whether any request's side effect happened **twice** (or never).

Built by Favour for the QNX Global Hackathon 2026, category **Developer Tooling & Host Tools**.

```
$ vex matrix -s ./actuator -c "./controller -n 8"

vex matrix  baseline: 8 requests, points reached A=8 B=8 C=8

  point          runs   pass  duplicates   lost  errors  client at fault  max recov (us)
  pre_receive       7      7           0      0       0  SEND-blocked            12949.5
  pre_effect        8      8           0      0       0  REPLY-blocked           14655.3
  post_effect       8      0           8      0       0  REPLY-blocked           15620.8

  23 crash runs in 1.0 s.  FAIL  a retry applied a side effect twice (or lost one).
```
*A brake actuator that applies the brake a second time whenever it dies after acting and before replying. Every row is real `SIGKILL`s on QNX 8.0.0. Run it against `./actuator -d` (which keeps a journal) and all 23 runs pass. Raw output: [`results/`](results/).*

---

## Who should use Vex, and why

Anyone who writes a QNX server that **does something that must not happen twice**: moves an actuator, doses a drug, opens a valve, debits an account, writes a record, sends a CAN frame.

QNX systems survive crashes with "restart and retry": a supervisor restarts the dead server and the client sends its request again. That works, but it leaves a question nobody tests:

> When the server died, had it **already done** the thing?

If it died before acting, the retry is correct. If it died **after acting but before `MsgReply()`**, the client gets the same error, sends the same request, and the action happens twice. From the client's side both cases look identical. Normal tests never hit this window because it is a few microseconds wide. Vex hits it on purpose, every time, at every request.

## The three crash points

| Point | Name | The server... | The client is (read from the kernel) | A naive retry... |
|---|---|---|---|---|
| A | `pre_receive` | has not taken the message yet | **SEND-blocked** | is safe |
| B | `pre_effect` | holds the message, has not acted | **REPLY-blocked** | is safe |
| C | `post_effect` | has acted, has not replied | **REPLY-blocked** | **does it twice** unless the server is idempotent |

For every run Vex arms one fault ("kill the server the 3rd time it reaches C"), fires it from inside the server at that exact instant, confirms the client's kernel state through `/proc`, restarts the server, lets the client retry, and audits a ledger of side effects that lives in shared memory and survives the crash.

## Use Vex on your own server

### 1. Add five lines to your server

```c
#include <vex.h>

int main(void) {
    vex_init(VEX_ROLE_SERVER);
    /* ... name_attach() / resmgr_attach() ... */
    vex_ready();                                   /* you can take requests now */

    for (;;) {
        rcvid = MsgReceive(chid, &msg, sizeof msg, NULL);
        vex_point(VEX_PRE_EFFECT, msg.id);         /* B */
        do_the_thing(&msg);
        vex_effect(msg.id, msg.amount);            /* record that it happened */
        vex_point(VEX_POST_EFFECT, msg.id);        /* C */
        MsgReply(rcvid, EOK, &reply, sizeof reply);
        vex_point(VEX_PRE_RECEIVE, msg.id + 1);    /* A, before the next request */
    }
}
```

`msg.id` is whatever identifies a request in your protocol (a sequence number, a transaction id). The client must resend the same id when it retries.

### 2. Add two lines to your client

```c
vex_init(VEX_ROLE_CLIENT);
...
vex_request(id);                 /* about to send request id */
/* MsgSend / devctl / write, reconnect and retry as your client normally does */
vex_done(id, ok);                /* the request finished (ok = 1) or gave up (ok = 0) */
```

### 3. Link and run

```sh
qcc -Vgcc_ntox86_64 -I vex/include -o myserver myserver.c vex/build/x86_64/libvex.a
vex matrix -s ./myserver -c "./myclient --count 20"
```

**The probes cost nothing in production.** If the program is not started by Vex (no `VEX_SHM` in its environment), every `vex_*` call returns immediately. You can ship the binary with the probes compiled in. The test suite checks this.

### Commands

```
vex run    -s "<server cmd>" -c "<client cmd>" -P A|B|C -a <hit>   one crash, full timeline
vex matrix -s "<server cmd>" -c "<client cmd>" [-P A,B,C]          every point x every request
```

| Option | Meaning |
|---|---|
| `-s, --server CMD` | your server, with arguments |
| `-c, --client CMD` | your client, with arguments |
| `-P, --point` | `A`/`B`/`C` (or `pre_receive`/`pre_effect`/`post_effect`); matrix takes a comma list |
| `-a, --hit N` | crash on the Nth time the point is reached |
| `-m, --max-hits N` | matrix: cap runs per point |
| `-t, --timeout MS` | per run (default 10000) |
| `-r, --restarts N` | restart budget per run (default 5) |
| `-j FILE` / `-J FILE` | JSON / JUnit XML report, for CI |
| `-q` | one-line summary |

| Exit code | Meaning |
|---|---|
| 0 | every request applied exactly once |
| 1 | a request was applied twice, or reported done but never applied |
| 2 | error: bad arguments, a program would not start, never called `vex_ready()`, client failed, timeout |
| 3 | the armed crash never happened (the point was not reached that many times) |
| 130 | interrupted; Vex stopped the server and client and removed its shared memory |

## The two example systems

Both live in `examples/` and are built by `make`. They are deliberately different, to show Vex is not tied to one protocol.

| | `examples/brake` | `examples/pump` |
|---|---|---|
| QNX interface | raw message passing: `name_attach`, `MsgReceive`, `MsgReply`, `name_open`, `MsgSend` | a **resource manager**: `/dev/vexpump`, `resmgr_attach`, `io_devctl`, client uses `open` + `devctl` |
| Side effect | brake pressure +N | deliver N µL of drug |
| Naive server | `./actuator` | `./pumpd` |
| Fixed server (`-d`) | keeps a journal of applied request ids in shared memory, answers a retry from the journal | same, per dose id |

```
$ vex run -s ./actuator -c "./controller -n 6" -P C -a 3

      t (us)  req    event               detail
     10076.8  3      request
     10098.8  3      received            gen 1
     10099.6  3      EFFECT APPLIED      gen 1, value 5
     11365.7  3      client state        client is REPLY-blocked
     11397.3  3      VEX: SIGKILL        at post_effect, hit 3
     13151.9  0      server died         gen 1, signal 9
     16613.3  0      server started      gen 2, pid 708630
     20208.1  0      server ready        gen 2
     22156.4  3      received            gen 2
     22160.4  3      EFFECT APPLIED      gen 2, value 5   <-- AGAIN
     22192.1  3      reply received

  DUPLICATE  request 3 was applied 2 times
  client at fault: REPLY-blocked   recovery: 10794.9 us
  FAIL
```

The same crash against `./actuator -d` passes.

The pump's matrix has no point A runs: in a resource manager the QNX `resmgr` library owns `MsgReceive()`, so there is no "before receive" line in the driver's own code to put the probe on. B and C cover the dose. See [`results/matrix-pump.txt`](results/matrix-pump.txt).

## Tests

`tests/run_tests.sh` runs **on the QNX target** and prints TAP. Every crash it causes is a real `SIGKILL` of a real QNX process.

| Group | What it proves |
|---|---|
| Single runs | Clean runs pass. A crash at C against a naive server is reported as exactly one duplicate, at B and A it is not. The kernel reports the client REPLY-blocked at B/C and SEND-blocked at A. A hit that never happens is NOFIRE. Both examples. |
| Matrices, n = 6, 20, 50 | Naive server: **every** C run catches a duplicate, **no** A/B run reports one, nothing lost, no errors, client state correct on every run. Fixed server: every run passes. JUnit output matches. Both examples. |
| Soak | Repeated matrices on both examples; every verdict must be identical every round. |
| Bad input | Missing `--client`, unknown point, `--hit 0`, unknown command, missing server or client binary, a server that never calls `vex_ready()`, a server that exits at once, a failing client, a hung client (timeout), a client rejecting its arguments: each gives exit 2 with the reason in the report. |
| Interrupt | `SIGTERM` in the middle of a matrix: exit 130, no processes left, no shared memory left. |
| Production mode | Both servers and clients run normally with the probes compiled in and no Vex runner. |
| Hygiene | After everything: no test processes running, no `/dev/shmem/vex.*` left. |

**11,541 injected crashes, 0 failures.** Latest results on QNX 8.0.0 (x86_64, QEMU):**

| Run | Tests | Failed | Crashes injected | Time |
|---|---|---|---|---|
| `sh run_tests.sh full` | 98 | 0 | 1,741 | 81 s |
| `sh run_tests.sh soak` (100 rounds, 400 matrices) | 3 | 0 | 9,800 | 370 s |

Raw output: [`results/tests-full.txt`](results/tests-full.txt), [`results/tests-soak.txt`](results/tests-soak.txt).

The suite caught real problems while it was being written: a report could become invalid JSON if an error message contained a quote, and an interrupted Vex left shared memory objects behind. Both are fixed and both have tests.

## Build and run

**Requirements:** QNX SDP 8.0 (free [QNX Everywhere](https://www.qnx.com/getqnx) licence), a Linux host, `qemu-system-x86_64` and `sshpass`. KVM helps but is not required: Vex was built and tested with QEMU's software emulation.

| | |
|---|---|
| QNX version | QNX OS 8.0.0 (SDP 8.0, baseline `com.qnx.qnx800`) |
| Target | QEMU x86_64, image built with `mkqnximage --type=qemu --arch=x86_64` |
| Toolchain | `qcc -Vgcc_ntox86_64` (`make ARCH=aarch64le` for Raspberry Pi 4/5, untested on hardware) |

```sh
source ~/qnx800/qnxsdp-env.sh
make                          # build/x86_64/{libvex.a, vex, actuator, controller, pumpd, pumpctl}
./scripts/boot-qemu.sh        # builds a QNX 8.0 image, boots it, copies Vex and the tests over
```

On the target (`sshpass -p root ssh -p 2222 root@localhost`):

```sh
cd /data/home/root/vex
./vex matrix -s ./actuator    -c "./controller -n 8"     # naive: duplicates at C
./vex matrix -s "./actuator -d" -c "./controller -n 8"   # fixed: PASS
./vex matrix -s ./pumpd       -c "./pumpctl -n 8" -j /tmp/pump.json -J /tmp/pump.xml
sh run_tests.sh                                          # the full suite
```

Booting QEMU without KVM needs `-cpu max`. With QEMU's default CPU model QNX 8.0 never reaches the serial console. `scripts/boot-qemu.sh` handles this.

## Why this needs QNX

* **Synchronous message passing makes "in flight" a kernel state.** A QNX client is SEND-blocked or REPLY-blocked on one specific server, and the kernel will say which. Vex reads it and proves each crash landed where it was aimed. On Linux, "in flight" is spread across socket buffers.
* **The kernel tells the client the server died.** A REPLY-blocked client is unblocked with `ESRCH`. That is exactly the ambiguous moment Vex tests.
* **The microkernel keeps the evidence.** The server dies, but the runner, the client and the shared memory ledger live in their own address spaces and survive.
* **Resource managers are just servers.** The pump example shows the same test works for a `/dev` driver behind `open`/`devctl`.

## Where QNX is used (for reviewers)

| File | QNX-specific code |
|---|---|
| `include/vex.h`, `src/libvex.c` | The probe library. `vex_point()` kills its own process at an IPC point. Reads the client thread's state with `devctl(DCMD_PROC_TIDSTATUS)` on `/proc/<pid>/ctl` (`STATE_SEND` / `STATE_REPLY`). `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` timestamps. `atomic_add_value()` lock-free event log. `shm_open` ledger that outlives the crashed process. |
| `src/vex.c` | The runner: `posix_spawnp` + `waitpid` supervision, restart with generations, audit, timeline, matrix, JSON/JUnit, signal-safe cleanup. |
| `examples/brake/` | `name_attach`, `MsgReceive`, `MsgReply`, `MsgError`, `_IO_CONNECT`, `_PULSE_CODE_DISCONNECT`; client `name_open`, `MsgSend`, `ConnectDetach`, reconnect and retry on `ESRCH`. |
| `examples/pump/` | Resource manager: `resmgr_attach`, `iofunc_*`, `io_devctl` with a `__DIOTF` command; client `open` + `devctl` with retry. |
| `tests/run_tests.sh` | The on-target suite (uses `pidin`, `/dev/shmem`). |
| `scripts/boot-qemu.sh` | `mkqnximage` QEMU image, boot, deploy. |
| `results/` | Output captured on the QNX 8.0 target. |

## Limitations

* **Timings are from QEMU software emulation, not real hardware.** Recovery times of 10 to 20 ms are dominated by process start-up under emulation. Crash *placement* is exact (a request index plus an IPC state); the latency numbers are only indicative.
* **One server thread, one client, one crash per run.** Multi-threaded servers, several clients and double faults are next.
* **Runs on one target must not overlap if your server uses a fixed name.** Two Vex runs of the brake example at once both try to `name_attach("vex_brake")`.
* **The server has to call the probes.** Vex does not patch binaries; you add the five lines.
* **The example fix is simplified.** The journal entry and the effect are both written to shared memory in one step. A real actuator must commit the effect and the record together, or a crash between them reopens the window. Point C is the probe that tests that.
* **Tested on x86_64 under QEMU only.** The code builds for `aarch64le`; it has not been run on a Raspberry Pi.

## Licence

MIT. See [LICENSE](LICENSE).
