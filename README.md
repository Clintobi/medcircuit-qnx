# MedCircuit Guardian — QNX 8.0 port

**An embedded clinical safety monitor for medical devices, built for the
QNX Global Hackathon (Robotics & Medical).**

MedCircuit compiles clinician-reviewed prescribing rules into formally
verified logic circuits (the full story lives in the repository root).
This directory ports the *guardian* — the component that enforces those
rules — into a native safety process for QNX 8.0, and reframes it the
way it would ship in a real device: a simulated **infusion pump**
proposes dose and schedule changes; before any proposal takes effect it
must clear the guardian, a separate process on the microkernel. Unsafe
proposals are blocked in microseconds, on-device, offline, and every
decision is written to an on-device audit log.

An LLM or a phone app can be patched, prompted or talked out of a rule.
A verified rule engine in its own process on a certified RTOS cannot:
its entire behaviour is a compiled circuit whose correctness was proven
before it ever reached the device.

## Architecture

```
 [infusion pump process]        [guardian process]         [clinician UI]
  medcircuit_pump                medcircuit_guardian         web_server_qnx.py
        |                              ^                            |
        |  QNX native message passing  |                            | TCP
        |  (name_open / MsgSend,       |  same protocol             | (verdicts
        |   global name                |  over TCP                  |  from the
        |   "medcircuit/guardian")     |                            |  daemon)
        +-------- check request ------>+                            |
        <-------- verdict -------------+----------- logtail --------+
                                       |
                              decision_log.jsonl (on-device audit trail)
```

- **Guardian daemon** (`guardian.c` + `tap02.c`): C99, POSIX, no
  dynamic allocation in the evaluation path. Holds the 12
  clinician-reviewed rules as compiled TAP-02 netlists (718 gates),
  baked in at build time by `gen_rules.py` from the same artefacts the
  Python reference uses. Modes: `check`, `selftest` (55-case boundary
  battery), `bench` (latency distribution), `serve` (TCP), and on QNX
  `serve-native` (native message passing), plus `--rt-prio N`
  (SCHED_FIFO) for the real-time run.
- **Infusion pump** (`pump.c`): the device process. Ten scripted
  proposals (insulin, IV paracetamol — adult and paediatric,
  methotrexate, opioid/sedation), each checked before "delivery".
  `--crash-at N` / `--crash-mid N` inject device faults; `--supervise`
  restarts the pump after a crash. **The guardian is never restarted** —
  fault isolation is the microkernel's process model, demonstrated, not
  asserted. Fail-closed: no verdict, no dose change.
- **AI dosing assistant** (`pump_ai.c`): a *learned* proposer — three
  ensembles of three small MLPs each (4 inputs → 8 tanh hidden → 1
  output; insulin rate, paracetamol mg/24h, metformin mg/day), trained
  offline on synthetic ward data (`train_ai.py`), inference pure C99
  on-device. It reads patient features (glucose, weight, age, eGFR) and
  puts every proposed dose to the guardian over the same message-passing
  channel. Its training data is skewed the way real deployments are —
  sliding-scale insulin charting, weight-only paracetamol charting,
  metformin tapered but never withheld — so on edge cases it proposes
  confidently and wrongly (insulin at glucose 3.1 mmol/L, paracetamol
  above the tightened cap, metformin at eGFR 22), and the guardian
  vetoes it. The AI's ensemble confidence is printed beside each
  proposal; it is not an input to the verdict (evidence
  `09_ai_proposer.txt`).
- **Security policy** (`secpol/medcircuit.secpol`): a QNX secpol policy,
  compiled with `secpolcompile`, that confines *who may talk to the
  guardian at all*. The guardian runs as type `guardian_t`; only
  `pump_t` and `ai_t` are granted channel-connect. `rogue.c` — a
  prober whose only code is `name_open` + one `MsgSend` — receives a
  verdict before the policy is pushed and is refused by the kernel
  (`EPERM`) after it (evidence `10_secpol.txt`). The policy is pushed
  manually in the demo (`secpolpush`), never at boot.
- **SLM supervision** (`slm/medcircuit_slm.xml`): a QNX System Launch
  and Monitor configuration that manages the *pump* as a component
  with repair action `restart` — SLM's console reports each injected
  crash and relaunches the device process, while the guardian (not an
  SLM component) keeps its boot pid and keeps serving (evidence
  `11_slm.txt`).
- **Clinician UI bridge** (`remote_guardian.py`, `web_server_qnx.py`):
  the existing web UI, unmodified, with its Guardian object swapped for
  one whose verdicts come from the daemon. The UI is an observer; it is
  not in the safety path, and if it dies nothing about enforcement
  changes.

## Why C, not Python, on the device

QNX native message passing (`MsgSend`/`MsgReceive`, global names) is a
C API; there is no clean Python binding, and the safety process should
not depend on an interpreter being present in the target image. The C
engine is proven equivalent to the verified Python reference — see
Verification. The Python guardian still runs unchanged anywhere Python
exists, including on QNX targets that ship it.

## Verification

`make test` (host) runs `tests/crosscheck.py`:

- every artefact test vector for the 12 rules replayed through the C
  engine;
- exhaustive input sweeps for every rule with ≤ 17 input bits, against
  both the DSL reference evaluator and the gate-level simulator;
- the two wide rules (20–21 bits): full dose range × boundary
  weights/flags + 50,000 random combinations each, against the DSL
  evaluator;
- the native `selftest` boundary battery (55/55) and the repository's
  Python guardian suite as baseline.

Latest host run: **478,467 vectors, zero mismatches** (see
`tests/crosscheck-results.txt`). The rules themselves carry the
repository's stronger guarantees: exhaustive DSL-vs-netlist enumeration
(3,817,968 combinations, 0 disagreements) and Z3 proofs for all 52
circuits in the library, of which the 12 clinician-reviewed ones are
enforced here.

Host benchmark (shared Linux VM, indicative only): average evaluation
0.05 µs (3-gate rules) to 1.5 µs (543-gate paediatric rule). The binding
determinism numbers come from the QNX run at fixed SCHED_FIFO priority —
`RUN_ON_QNX.md` lists exactly how to capture them.

## Build & run

Host (reference build + full test harness):

```sh
make            # build/host/medcircuit_guardian, medcircuit_pump
make test       # equivalence cross-check
./run_demo.sh   # guardian + pump + crash test + bench + log tail
```

QNX 8.0 (SDP required — free for non-commercial use via QNX
Everywhere):

```sh
source $QNX_SDP/qnxsdp-env.sh
make qnx        # build/x86_64/... via qcc, gcc_ntox86_64
```

Then follow **RUN_ON_QNX.md** — it is the step-by-step runbook for the
QEMU x86_64 target, including the one step only the entrant can do
(myQNX account + licence) and the evidence-capture checklist for the
submission.

## Verification status (honest)

- Host build of the identical sources: **built, demoed, and verified**
  (equivalence harness above; pump scenarios incl. both crash modes;
  UI bridge smoke-tested).
- On-QNX run: **done** — SDP 8.0 installed, binaries cross-compiled
  with qcc, and the full evidence sequence run on QNX 8.0 under QEMU
  (identity, selftest 55/55, bench, both crash modes, resource-manager
  run), plus a full `mkqnximage` boot image whose guardian autostarts
  on boot. Captures are in the published repo's `evidence/` directory
  (`08_boot_image.txt` is the boot-image run). Three further runs
  followed on 14 Dec: the AI dosing proposer vetoed live by the
  guardian (`09_ai_proposer.txt`: 15 proposals, 5 BLOCK, selftest
  re-passed in the same boot), the secpol policy enforced with a
  captured kernel denial (`10_secpol.txt`), and SLM restarting the
  crashed pump while the guardian's pid never changed
  (`11_slm.txt`).

## Files

| File | What |
|---|---|
| `guardian.c` | The safety daemon (engine host, protocol, native QNX server) |
| `tap02.c/.h` | Portable C99 TAP-02 netlist evaluator |
| `rules_data.h` | Generated: the 12 rules' netlists + field tables (718 gates) |
| `gen_rules.py` | Generator for `rules_data.h` from repo artefacts |
| `pump.c` | Simulated infusion pump (device process) + supervisor |
| `pump_ai.c` | AI dosing assistant: pure-C MLP ensembles proposing doses to the guardian |
| `train_ai.py` | Offline training of the AI proposer's MLPs on synthetic data → `pump_ai_weights.h` |
| `rogue.c` | Unprivileged prober used to demonstrate the secpol policy (before: served; after: EPERM) |
| `secpol/` | QNX security policy for the guardian (`medcircuit.secpol` + compiled `secpol.bin`) |
| `slm/` | SLM configuration supervising the pump component (`medcircuit_slm.xml`) |
| `remote_guardian.py` | Guardian-interface client for the daemon |
| `web_server_qnx.py` | Stock clinician UI backed by the daemon |
| `run_demo.sh` | The demo sequence (host or QNX) |
| `medcircuit.build` | How MedCircuit ships as a QNX image (spec) |
| `image/` | Full `mkqnximage` boot-image project: guardian + pump baked in, guardian autostarts on boot |
| `tests/crosscheck.py` | C-vs-Python equivalence harness |
| `DESIGN.md` | Design rationale, judging-criteria map, claim discipline |
| `RUN_ON_QNX.md` | On-QNX runbook + evidence checklist |
