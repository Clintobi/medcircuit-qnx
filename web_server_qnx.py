#!/usr/bin/env python3
"""Clinician UI backed by the native guardian daemon (the QNX deployment).

Loads the stock web/server.py unchanged, then swaps its Guardian for a
RemoteGuardian: every check the UI issues is evaluated by the daemon
process (on QNX, the process serving native message passing; in the
host rehearsal, the same daemon over TCP). The UI badge reads the
daemon's mode: "qnx".

    medcircuit_guardian serve 9777            # or serve-native on QNX
    QNX_GUARDIAN_ADDR=127.0.0.1:9777 \
        python3 qnx/web_server_qnx.py --port 8787
"""
from __future__ import annotations

import importlib.util
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO))
sys.path.insert(0, str(HERE))
os.environ.setdefault("GUARDIAN_MODE", "simulation")  # placeholder only

from remote_guardian import RemoteGuardian  # noqa: E402

_spec = importlib.util.spec_from_file_location(
    "medcircuit_web_server", REPO / "web" / "server.py")
_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_mod)

_mod.GUARDIAN = RemoteGuardian(os.environ.get("QNX_GUARDIAN_ADDR",
                                              "127.0.0.1:9777"))

if __name__ == "__main__":
    raise SystemExit(_mod.main())
