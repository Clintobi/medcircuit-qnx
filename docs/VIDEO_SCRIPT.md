# Demo video script (about 2:30, 337 words)

Read by Clinton in his own voice. Each part is recorded as its own
take. The screen footage comes from the QEMU run in `RUN_SHEET.md`.

| # | Voice | On screen |
|---|---|---|
| 1 | I'm Clinton, a final-year medical student. The dose error that scares me most is the one a machine lets through. From 2005 to 2009, the FDA received about 56,000 adverse event reports on infusion pumps, and pumps were recalled 87 times. | Title card, then QNX boot text scrolling |
| 2 | MedCircuit puts a guardian beside the pump. The pump proposes a dose. The guardian, its own process on QNX 8.0, checks it against twelve clinical rules and answers allow or block before anything reaches the patient. | Architecture diagram (`docs/architecture.svg`) |
| 3 | These rules are not hand-written if statements. Each one is compiled into a logic circuit and proven with Z3. The C code on the device matches the proven reference on 478,467 test cases, with zero mismatches. | Circuit and proof stills, `make test` result |
| 4 | This is a real QNX 8.0 boot. QNX's System Launch and Monitor starts the guardian first, then the pump. A QNX security policy locks the guardian down to its own channel, its own device and its log. Watch a fake guardian try to steal its name. QNX refuses. | Boot lines, `pidin arg`, `mc-fake-guardian.sh` REFUSED |
| 5 | Now the pump. Insulin with glucose at 3.1: blocked. Six grams of paracetamol in a day: blocked. Methotrexate set daily instead of weekly: blocked. Morphine on top of a benzodiazepine: blocked. The safe versions pass, in microseconds. | `pumpctl run`, red and green lines |
| 6 | Devices crash, so I crash the pump on purpose, with a dose check still in flight. The QNX kernel trace catches the exact moment it dies. The guardian never stops. The launcher restarts the pump, and its first unsafe dose is still blocked. | `mc-trace-crash.sh 5` |
| 7 | Then I kill the guardian itself. The launcher brings it back, and while it's down, the pump changes nothing. No verdict, no dose. | `slay` during `pumpctl watch 10`, HOLD then restored |
| 8 | I load the CPU to the limit and run the benchmark again. The guardian runs at real-time priority, so its answers stay on time. Every decision lands in an audit log on the device, even the one in flight when the pump died. | Two bench runs side by side, log tail |
| 9 | Smart pumps today use drug libraries with limits that staff can override. MedCircuit's rules are proven before they ship, and QNX keeps them running. The pump proposes. The circuit disposes. | Impact table still, end card with repo link |

Parts 4, 6, 7 and 8 describe features first run on the real SDP in the
recorded take. If that run shows something different, those parts get
re-worded and re-recorded.
