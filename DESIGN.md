# Design — MedCircuit Guardian as an embedded safety monitor on QNX

## The repositioning

The first design was "the guardian service, ported to QNX" — a server
that happens to run on a new OS. This design starts from what QNX *is*:
the safety-critical embedded RTOS inside medical devices, cars and
robots, where the software architecture is separate processes on a
microkernel, communicating by message passing, with hard real-time
behaviour. The entry is therefore built as a **device safety
component**:

- A medical device (here, a simulated infusion pump) proposes dose and
  schedule changes from its own process.
- The guardian — the verified clinical rule engine — lives in its own
  process and must approve every proposal before it takes effect.
- The two talk over QNX native message passing. The guardian holds no
  per-client state, so a device fault cannot corrupt or wedge it.
- The clinician UI is an observer on the network, not part of the
  safety path.

The clinical content is unchanged: the same 12 clinician-reviewed
rules, the same compiled circuits, the same verification evidence. What
changed is the embodiment — from "service" to "safety component in a
device" — because that is the shape QNX systems actually take, and the
shape the hackathon's criteria reward.

## Judging-criteria map (Devpost Official Rules §6)

Stage 2 criteria are equally weighted; there is also a judged bonus for
"Best use of QNX-specific Technologies", whose listed features include
native message passing, resource managers, microkernel architecture,
real-time services and security policies.

| Criterion | Design answer | Evidence produced |
|---|---|---|
| Technological Implementation | Native C99 engine compiled with qcc for QNX 8.0; guardian as its own process serving QNX native message passing (`name_attach`/`MsgReceive`/`MsgReply` server, `name_open`/`MsgSend` client); SCHED_FIFO priority option; a full `mkqnximage` boot image (QEMU x86_64) with both binaries baked into the system partition and the guardian autostarting at system startup | Repo builds for QNX from the Makefile's `qnx` target; the boot image builds from `image/`; demo runs on the QEMU target; code paths are in `guardian.c`/`pump.c` under `__QNX__` |
| Design | A clinician-readable story on screen: device proposes → guardian answers → log grows. The stock clinician UI runs against the daemon unchanged, badge showing mode `qnx` | Demo video sequence; UI screenshots |
| Potential Impact | Medication errors are a leading cause of preventable patient harm; infusion devices are exactly where dose errors reach the patient. A verified, offline, on-device veto is deployable where cloud checks are not (wards with poor connectivity, low-resource settings) | The scenario set is drawn from real high-alert medication classes: insulin, opioids, methotrexate, paracetamol |
| Innovation & AI Creativity | The rules are not hand-written C: they are compiled from a clinical DSL into logic circuits and *proven* (exhaustive enumeration + Z3). The same circuit artefact runs in simulation, in this native engine, and as a silicon tape-out design. AI-era framing: apps and LLM agents can be patched or talked out of a rule; a proven circuit in an isolated RTOS process cannot | Verification chain documented in the repo; crosscheck harness in `tests/` |
| Bonus: QNX-specific technologies | Native message passing (primary IPC) ✓; microkernel process isolation, demonstrated by killing the device process mid-scenario and mid-request ✓; real-time services via SCHED_FIFO + measured latency distribution ✓; boot integration ✓ — a full `mkqnximage` disk image that boots with the guardian already running (SLM starts the guardian, waits for its name, then starts the pump, and restarts either on exit; decision log on the data partition); resource manager ✓ — the guardian also serves as a QNX resource manager at `/dev/medcircuit` (`resmgr_attach`, iofunc layer, per-client OCB state), so any process — or a shell — can check a proposal with plain open/write/read; it is a front-end over the same engine and the same decision log, not a second implementation. secpol ✓ built: `image/build.sh open` generates a policy from a full demo run, `build.sh secure` enforces it; guardian and pump run as their own types and a process of the pump's type is refused the guardian's name; kernel trace ✓ built: `tracelogger` captures the pump crash with a check in flight. SLM, secpol and the trace are host-tested only; their first run on the real SDP is the recorded demo run (evidence 09 onward) | `serve-native` and `serve-resmgr` modes; crash tests in `pump.c`; `bench` output; `medcircuit.build` + `image/` (the boot-image spec and project); boot capture in `evidence/08_boot_image.txt`; resmgr run in `evidence/07_resmgr.txt` |

## Architecture decisions (and the evidence for each)

1. **C engine, not Python, for the safety process.** QNX's native IPC
   is a C API; a Python process would need ctypes heroics to call
   `MsgSend` and would still depend on an interpreter in the target
   image. The evaluator is small (the netlists are data), so the C
   port is a few hundred lines — and it is *proven* equivalent to the
   Python reference on 478,467 test vectors (exhaustive where the
   input space allows), so the port does not dilute the verification
   story; it extends it to a third independent implementation.
2. **Same protocol on every transport.** Requests are one-line text
   (`check <rule> field=value...`), replies are one-line JSON. On QNX
   the lines travel in native messages or through the `/dev/medcircuit`
   resource manager (write the request line, read the verdict line);
   on a host they travel over TCP. Identical payloads mean the host
   rehearsal exercises the same logic the QNX run demos — the
   transport is the only difference, and the QNX transports are
   selected at compile time by `__QNX__`.
3. **Fail-closed.** A proposal proceeds only on an explicit PASS /
   NOT TRIGGERED verdict. No reply (guardian down, link broken) means
   no dose change; the pump reports the failure instead of proceeding.
4. **Saturation, never truncation.** Out-of-range inputs are clamped
   to the field's bit width and the clamping is reported in the reply
   and the log — inherited from the reference semantics, because in a
   safety component a wrapped dose value is a silent killer.
5. **The log is the audit trail.** Every check appends one JSON line
   (timestamp, rule, inputs as supplied and as stored, encoding,
   verdict, evaluation latency) on the device. It survives the device
   process, the UI, and the network.

## What is implemented vs. what is productisation

Implemented and verified on QNX (evidence in `evidence/`): the C
engine, all three transports (TCP, native message passing, and the
`/dev/medcircuit` resource manager), the pump scenarios (over message
passing and over the resource manager), both crash modes with
supervisor restart, the benchmark, the UI bridge, and the full
`mkqnximage` boot image — guardian and pump baked into the system
partition, guardian autostarting on boot (evidence
`08_boot_image.txt`: autostart banner before "Startup complete", the
autostarted guardian serving a full pump run, decision log written to
`/data`).

Built on the `qnx-slm-secpol-trace` branch and host-tested, with the
first QNX run still to capture: SLM launch and restart of guardian and
pump (replacing the shell supervisor in the image), the open and
secure secpol image modes and the policy, the kernel trace of the pump
crash, the fail-closed hold when the guardian is gone, and the
benchmark under CPU load. Until that run is in `evidence/`, these are
"built", not "shown on QNX".

Named honestly as *not* implemented: adaptive partitioning, and any
hardware target beyond QEMU x86_64. The legacy `--supervise` path in
`pump.c` remains for host demos.

## The significant update (for the submission form)

MedCircuit's core — the rule compiler, the guardian service and the
clinician UI — was created between 4 and 7 December 2026, inside the
hackathon's Submission Period (2 Nov – 15 Dec 2026). The QNX work in
this directory is a further substantial update inside the same period:
a new native C implementation of the guardian as an embedded safety
process, a QNX-native message-passing transport, a simulated medical
device to exercise it, fault-isolation demonstrations, and a real-time
benchmark mode. Nothing in the entry predates the Submission Period.
