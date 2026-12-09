#!/usr/bin/env python3
"""Equivalence harness for the native QNX-port engine.

Proves the C engine in qnx/guardian.c computes EXACTLY what the verified
Python reference computes, three ways:

  1. Artefact vectors: every (input, output) pair baked into the 12
     clinician-reviewed build artefacts is replayed through the C
     engine's evalbatch mode.
  2. Exhaustive sweeps: for every rule with <= 17 input bits, ALL input
     combinations are checked against both the DSL reference evaluator
     and the TAP-02 gate-level simulator. For the two wide rules
     (rule01: 21 bits, rule12: 20 bits) the sweep is the full dose range
     crossed with boundary weights/flags plus 50,000 random combinations
     each, checked against the DSL evaluator (DSL-vs-netlist equivalence
     for these rules is already proven exhaustively by
     tests/test_rules.py, so C-vs-DSL + C-vs-artefact closes the
     triangle).
  3. The boundary battery: the binary's own `selftest` mode must pass
     55/55, and the repo's Python guardian suite (tests/test_guardian.py)
     must still pass unchanged.

    python3 qnx/tests/crosscheck.py
"""
from __future__ import annotations

import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
QNX = HERE.parent
REPO = QNX.parent
sys.path.insert(0, str(REPO))

from compiler import tap02  # noqa: E402
from compiler.dsl import load_rule  # noqa: E402

BIN = QNX / "build" / "host" / "medcircuit_guardian"
RULES = [
    "rule01_paracetamol_cap", "rule02_metformin_egfr",
    "rule03_nsaid_anticoagulant", "rule04_penicillin_anaphylaxis",
    "rule05_methotrexate_weekly", "rule06_insulin_hypoglycaemia",
    "rule07_shock_triage", "rule08_ace_pregnancy",
    "rule09_warfarin_tmpsmx", "rule10_opioid_benzodiazepine",
    "rule11_qt_amiodarone_ciprofloxacin", "rule12_paediatric_paracetamol",
]

failures: list[str] = []
report: list[str] = []


def note(msg: str) -> None:
    report.append(msg)
    print(msg)


class Engine:
    """The C binary in evalbatch mode, driven over pipes in chunks."""

    def __init__(self) -> None:
        self.proc = subprocess.Popen(
            [str(BIN), "evalbatch"], stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, text=True)

    def eval_many(self, rule: str, packed_list: list[bytes]) -> list[int]:
        out: list[int] = []
        chunk = 20000
        for i in range(0, len(packed_list), chunk):
            part = packed_list[i:i + chunk]
            self.proc.stdin.write(
                "".join(f"{rule} 0x{p.hex()}\n" for p in part))
            self.proc.stdin.flush()
            for _ in part:
                line = self.proc.stdout.readline()
                out.append(int(line.strip()))
        return out

    def close(self) -> None:
        self.proc.stdin.close()
        self.proc.wait(timeout=30)


def packed_of_combo(combo: int, total_bits: int) -> bytes:
    return tap02.pack([(combo >> p) & 1 for p in range(total_bits)])


def main() -> int:
    if not BIN.exists():
        print(f"missing {BIN} — run `make` in qnx/ first")
        return 1
    eng = Engine()
    total_checked = 0
    try:
        for name in RULES:
            rule = load_rule(REPO / "compiler" / "examples" / f"{name}.json")
            art = json.loads((REPO / "build" / f"{name}.json").read_text())
            circuit = tap02.load(bytes.fromhex(art["netlist"][2:]),
                                 art["nIn"], art["nOut"])
            tb = rule.total_bits

            # 1) artefact vectors
            packed = [bytes.fromhex(x[2:]) for x in art["inputs"]]
            want = [int(y, 16) & 1 for y in art["outputs"]]
            got = eng.eval_many(name, packed)
            bad = sum(1 for a, b in zip(got, want) if a != b)
            total_checked += len(packed)
            if bad:
                failures.append(f"{name}: {bad}/{len(packed)} artefact vectors wrong")
            note(f"{name}: artefact vectors {len(packed) - bad}/{len(packed)} ok")

            # 2) sweeps
            combos: list[int] = []
            if tb <= 17:
                combos = list(range(1 << tb))
                mode = "exhaustive"
            elif name == "rule01_paracetamol_cap":
                weights = [0, 1, 4, 5, 49, 50, 51, 99, 127]
                for dose in range(8192):
                    for w in weights:
                        for liver in (0, 1):
                            combos.append(dose | (w << 13) | (liver << 20))
                rng = random.Random(42)
                combos += [rng.randrange(1 << tb) for _ in range(50000)]
                mode = "dose-full x boundary weights + 50k random"
            else:  # rule12
                weights = [0, 1, 4, 5, 9, 10, 14, 15, 19, 20,
                           24, 25, 44, 45, 49, 50, 59, 60, 61, 127]
                for dose in range(8192):
                    for w in weights:
                        combos.append(dose | (w << 13))
                rng = random.Random(43)
                combos += [rng.randrange(1 << tb) for _ in range(50000)]
                mode = "dose-full x boundary weights + 50k random"
            packed = [packed_of_combo(c, tb) for c in combos]
            got = eng.eval_many(name, packed)
            bad = 0
            for c, g in zip(combos, got):
                values = rule.decode_combo(c)
                want_bit = rule.evaluate(values)
                if tb <= 17:
                    sim_bit = tap02.evaluate(
                        circuit, [(c >> p) & 1 for p in range(tb)])[0]
                    if sim_bit != want_bit:
                        failures.append(
                            f"{name}: reference disagreement at combo {c}")
                        bad += 1
                        continue
                if g != want_bit:
                    bad += 1
            total_checked += len(combos)
            if bad:
                failures.append(f"{name}: {bad}/{len(combos)} sweep vectors wrong ({mode})")
            note(f"{name}: sweep {len(combos) - bad}/{len(combos)} ok ({mode})")
    finally:
        eng.close()

    # 3) boundary battery + Python baseline
    with tempfile.TemporaryDirectory() as td:
        r = subprocess.run([str(BIN), "--log", str(Path(td) / "log.jsonl"),
                            "selftest"], capture_output=True, text=True)
        ok = r.returncode == 0 and "55/55" in r.stdout
        note(f"native selftest: {'ok' if ok else 'FAILED'}")
        if not ok:
            failures.append("native selftest failed")
            report.append(r.stdout[-2000:])
    r = subprocess.run([sys.executable, str(REPO / "tests" / "test_guardian.py")],
                       capture_output=True, text=True, cwd=REPO)
    ok = r.returncode == 0 and "ALL GUARDIAN TESTS PASSED" in r.stdout
    note(f"python guardian suite (baseline): {'ok' if ok else 'FAILED'}")
    if not ok:
        failures.append("python guardian suite failed")
        report.append(r.stdout[-2000:] + r.stderr[-1000:])

    note(f"\nTOTAL vectors checked against the C engine: {total_checked:,}")
    note("RESULT: " + ("ALL EQUIVALENCE CHECKS PASSED" if not failures
                        else "FAILURES: " + "; ".join(failures)))
    (HERE / "crosscheck-results.txt").write_text("\n".join(report) + "\n")
    return 0 if not failures else 1


if __name__ == "__main__":
    raise SystemExit(main())
