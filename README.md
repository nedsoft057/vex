# Vex

**Your retry just fired the brake twice. Vex proves it.**

Vex is a fault injection tool for QNX 8.0 message passing. It crashes a server at an exact IPC state, lets your supervisor restart it and your client retry, then audits whether the request's side effect happened **once or twice**.

Built by Favour for the QNX Global Hackathon 2026, category **Developer Tooling & Host Tools**.

```
  point         dedup    runs  duplicates    lost  client at fault  max recov (us)
  pre_receive   off         7           0       0  SEND-blocked            13122.6
  pre_effect    off         8           0       0  REPLY-blocked           12438.4
  post_effect   off         8           8       0  REPLY-blocked           15873.8
  pre_receive   on          7           0       0  SEND-blocked            18219.1
  pre_effect    on          8           0       0  REPLY-blocked           14880.0
  post_effect   on          8           0       0  REPLY-blocked           15472.2
```
*46 crashes on QNX 8.0.0 (x86_64, QEMU), each one aimed at a single IPC state. Every crash after the side effect produced a duplicate until the actuator kept a dedup record. Raw output: [`results/`](results/).*

---

## The problem

Resilient QNX systems all follow the same recipe: put each service in its own process, supervise it, restart it when it dies, and have clients retry. The microkernel makes this work. A driver crash is a restarted process, not a kernel panic.

But "restart and retry" hides a question nobody tests: **did the request that was in flight when the server died already do its job?**

A client that sends `apply brake +5%` blocks in `MsgSend()`. If the server dies before it applies the brake, a retry is correct. If it dies *after* applying it but *before* `MsgReply()`, the client sees the exact same error, retries the exact same request, and the brake moves twice. From the client's side the two cases are identical.

Every supervisor and watchdog demo shows the restart. None of them show what the retry did to the actuator.

## What Vex does

Vex names three IPC states a server can die in and hits each one on purpose:

| Point | Name | Server state | Client state (read from the kernel) | Correct outcome of a retry |
|---|---|---|---|---|
| A | `pre_receive` | has not taken the message | **SEND-blocked** | applied once |
| B | `pre_effect` | holds the message, has not acted | **REPLY-blocked** | applied once |
| C | `post_effect` | acted, has not replied | **REPLY-blocked** | **applied twice** unless the server is idempotent |

For each run, Vex:

1. **Arms one fault**: "crash the actuator the 3rd time it reaches point C".
2. **Fires it from inside the server.** A `vex_probe()` call at each point checks the plan in shared memory and sends `SIGKILL` to its own process at the exact instant. No timers, no polling, no guessing when the message is in flight.
3. **Proves where it landed.** Just before the kill, the probe reads the client thread's state from the kernel through `/proc` (`DCMD_PROC_TIDSTATUS`). Point A waits until the kernel reports the client SEND-blocked on the server's channel before firing.
4. **Lets the system recover.** The supervisor (`posix_spawn` + `waitpid`) starts a new actuator generation. The client's `MsgSend()` fails with `ESRCH`, it reconnects with `name_open()` and resends the same request id.
5. **Audits the ledger.** Every side effect is recorded in POSIX shared memory, which the QNX process manager keeps alive when the actuator dies. Vex counts how many times each request moved the brake and prints the timeline with `ClockCycles()` timestamps.

`vex matrix` repeats this for every point at every message index, with and without the actuator's dedup record, and prints the table above.

### A real run (point C, dedup off)

```
vex run  fault: crash actuator at post_effect (hit 3)   dedup: off   requests: 6

      t (us)  req    event                   detail
     16598.3  3      send
     16638.2  3      received
     16640.3  3      BRAKE APPLIED           gen 1, pressure +5
     17444.3  3      client state            controller is REPLY-blocked
     17484.7  3      VEX: SIGKILL            at post_effect, hit 3
     17906.4  3      MsgSend failed          errno 3 (No such process)
     20541.2  0      actuator died           gen 1, signal 9
     28698.9  0      actuator started        gen 2, pid 2609175
     35796.8  3      reconnected             after 8 tries
     35849.1  3      retry
     36389.3  3      received
     36394.9  3      BRAKE APPLIED           gen 2, pressure +5   <-- SECOND TIME
     36439.8  3      reply received          applied, from gen 2

  DUPLICATE  request 3 moved the brake 2 times (total pressure 35, expected 30)
  controller at fault: REPLY-blocked   recovery: 18955.1 us
```

With `-d` the same fault gives:

```
     29803.7  3      duplicate suppressed    gen 2 answered from the record
  PASS  every request moved the brake exactly once (total pressure 30)
```

## Why this needs QNX

* **Synchronous message passing makes the in-flight state well defined.** A QNX client is SEND-blocked or REPLY-blocked on one specific server, and the kernel will tell you which. On Linux, "the request was in flight" is spread across socket buffers and there is no single kernel state to aim a fault at or verify it against.
* **The kernel tells the client the server died.** When the actuator is killed, the kernel unblocks the REPLY-blocked client with `ESRCH`. The ambiguity Vex tests is the ambiguity every QNX client faces at that moment.
* **The microkernel keeps the evidence.** The actuator dies, but its shared memory object, the supervisor and the client all survive in their own address spaces, so the audit trail is intact after the crash.
* **QNX already sells restartability.** Restart is the easy half. Vex tests the half that decides whether a restart is safe for an actuator.

## Build and run

**Requirements:** QNX SDP 8.0 (free [QNX Everywhere](https://www.qnx.com/getqnx) licence), a Linux host, `qemu-system-x86_64` and `sshpass`. KVM helps but is not required. Vex was built and measured with QEMU's software emulation.

| | |
|---|---|
| QNX version | QNX OS 8.0.0 (SDP 8.0, baseline `com.qnx.qnx800`) |
| Target | QEMU x86_64, image built with `mkqnximage --type=qemu --arch=x86_64` |
| Toolchain | `qcc -Vgcc_ntox86_64` (also builds for `aarch64le`, e.g. Raspberry Pi 4/5) |

```sh
source ~/qnx800/qnxsdp-env.sh
make                          # builds build/x86_64/{vex,actuator,supervisor,controller}
./scripts/boot-qemu.sh        # builds a QNX 8.0 image, boots it, copies Vex over
```

Then on the target (`sshpass -p root ssh -p 2222 root@localhost`):

```sh
cd /data/home/root/vex
./vex run -P post_effect -a 3          # one fault, full timeline
./vex run -P post_effect -a 3 -d       # same fault, actuator keeps a dedup record
./vex matrix -n 8 -j /tmp/matrix.json  # every point x every message, JSON export
```

| Option | Meaning |
|---|---|
| `-P pre_receive\|pre_effect\|post_effect` (or `A`/`B`/`C`) | where to crash |
| `-a N` | on the Nth time the point is reached |
| `-d` | actuator remembers request ids across restarts |
| `-n N` | requests the controller sends |
| `-B dir` | where the binaries are |

Booting QEMU without KVM needs `-cpu max`. With QEMU's default CPU model, QNX 8.0 never reaches the serial console. `scripts/boot-qemu.sh` handles this.

## Where QNX is used (for reviewers)

| File | QNX-specific code |
|---|---|
| `src/libvex.c` | `vex_probe()`: in-process `SIGKILL` at an IPC point. `vex_thread_state()`: `devctl(DCMD_PROC_TIDSTATUS)` on `/proc/<pid>/ctl` to read `STATE_SEND` / `STATE_REPLY`. `ClockCycles()` and `SYSPAGE_ENTRY(qtime)->cycles_per_sec` for timestamps. `atomic_add_value()` for a lock-free shared event log. `shm_open` state that outlives the crashed process. |
| `src/actuator.c` | `name_attach()`, `MsgReceive()`, `MsgReply()`, `MsgError()`, `_IO_CONNECT` handling, `_PULSE_CODE_DISCONNECT`. Probe points A, B and C in the receive loop. |
| `src/controller.c` | `name_open()`, `MsgSend()`, `ConnectDetach()`; reconnect-and-retry on `ESRCH` with a stable request id. |
| `src/supervisor.c` | `posix_spawn()` + `waitpid()` restart loop with generations. |
| `src/vex.c` | Runner: arms faults, runs the stack, audits the ledger, prints the timeline and matrix, exports JSON. |
| `scripts/boot-qemu.sh` | `mkqnximage` QEMU image, boot, deploy. |
| `results/` | Output captured on the QNX 8.0 target (`target.txt` shows `uname`/`pidin info`). |

## Limitations

* **Timings are from QEMU software emulation, not real hardware.** The 12 to 19 ms recovery times are dominated by process start-up under emulation and are not real-time measurements. The fault *placement* is deterministic (a message index plus an IPC state). The latency numbers are only indicative.
* **The demo actuator is simulated.** The side effect is a write to a shared ledger, not a real brake controller.
* **The dedup fix here is simplified.** The actuator marks a request as seen in the same step that it applies the effect, both in shared memory. A real actuator needs the effect and the record to be committed together (for example, a sequence number checked by the hardware controller), otherwise a crash between the two reopens the window. Vex's point C is exactly the probe you would use to test that.
* **One client thread, one server thread, one fault per run.** Multi-threaded servers and multiple faults per run are next.
* **Tested on x86_64 under QEMU only.** The code builds for `aarch64le`; it has not been run on a Raspberry Pi.

## Licence

MIT. See [LICENSE](LICENSE).
