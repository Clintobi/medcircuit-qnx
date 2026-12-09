#!/usr/bin/env python3
"""RemoteGuardian: a Guardian-compatible client for the native daemon.

The clinician UI (web/server.py) talks to a Guardian object. In the QNX
deployment that object must not evaluate anything itself — evaluation
happens in the guardian process on the device. RemoteGuardian keeps the
exact interface (check_rule -> CheckResult, rule_metadata, log_entries,
mode/rules/config/log_path attributes) but sends every check to the
native daemon over its line protocol and builds genuine CheckResult
objects from the replies, so services/guardian/actions.py and the web
UI work unmodified.

Rule metadata (titles, field specs, spec text) is descriptive data,
loaded locally from the same registry the daemon was compiled from;
verdicts, encodings, saturation and latencies all come from the daemon.

    QNX_GUARDIAN_ADDR=127.0.0.1:9777 (default)
"""
from __future__ import annotations

import json
import socket
import sys
import threading
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO))

from services.guardian.guardian import CheckResult, Guardian  # noqa: E402


def _fmt(value) -> str:
    if isinstance(value, bool):
        return "1" if value else "0"
    if isinstance(value, float) and value.is_integer():
        return str(int(value))
    return str(value)


class RemoteGuardian:
    def __init__(self, addr: str = "127.0.0.1:9777"):
        host, _, port = addr.rpartition(":")
        self.host = host or "127.0.0.1"
        self.port = int(port or 9777)
        self.mode = "qnx"
        self.config: dict = {}
        self._lock = threading.Lock()
        # Metadata only — this local Guardian is never asked for a verdict.
        self._meta = Guardian(mode="simulation")
        self.rules = self._meta.rules
        self._info = self._request("info")
        if "error" in self._info:
            raise RuntimeError(f"guardian daemon: {self._info['error']}")
        self.log_path = Path(self._info.get("log_path", "decision_log.jsonl"))

    # -- transport -----------------------------------------------------
    def _request(self, line: str) -> dict:
        with self._lock:
            with socket.create_connection((self.host, self.port),
                                          timeout=10) as sock:
                sock.sendall((line + "\n").encode())
                with sock.makefile("r", encoding="utf-8") as fh:
                    return json.loads(fh.readline())

    # -- Guardian interface --------------------------------------------
    def check_rule(self, rule_name: str, values: dict,
                   action: dict | None = None, log: bool = True) -> CheckResult:
        # `action`/`log` are accepted for exact interface compatibility
        # with Guardian.check_rule (the agent layer passes action=).
        # The daemon protocol carries no action field — the daemon logs
        # every check server-side and records action as null, so there
        # is nothing to forward; verdicts are unaffected.
        tokens = " ".join(f"{k}={_fmt(v)}" for k, v in values.items())
        reply = self._request(f"check {rule_name} {tokens}".strip())
        if "error" in reply:
            raise ValueError(reply["error"])
        rule = self._meta.rules[rule_name]
        return CheckResult(
            rule=rule_name,
            title=reply["title"],
            output_meaning=rule.output_meaning,
            circuit_output=reply["circuit_output"],
            verdict=reply["verdict"],
            mode="qnx",
            inputs_human=reply["inputs_human"],
            inputs_stored=reply["inputs_stored"],
            saturated=reply.get("saturated", []),
            encoded_input=reply["encoded_input"],
            spec_text=rule.spec_text,
            circuit_id=None,  # the daemon is not the onchain processor
            processor=None,
            gates=reply.get("gates"),
            latency_ms=reply.get("latency_us", 0) / 1000.0,
        )

    def rule_metadata(self) -> list[dict]:
        return self._meta.rule_metadata()

    def log_entries(self, limit: int = 50) -> list[dict]:
        reply = self._request(f"logtail {int(limit)}")
        entries = reply.get("log", [])
        return list(reversed(entries))  # UI shows newest first

    def server_info(self) -> dict:
        return self._info
