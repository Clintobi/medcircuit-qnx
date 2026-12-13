# MedCircuit boot image — mkqnximage project (QEMU x86_64)

A complete, bootable QNX 8.0 disk image with MedCircuit baked in —
not a snippet to paste into someone else's buildfile. Booting it is
the whole demo setup: the guardian starts itself during system
startup; the pump is run from the shell when you are ready.

## What is in the image

- `local/snippets/system_files.custom` adds three files to the
  **system partition** (mounted at `/system` in the running image):
  `bin/medcircuit_guardian`, `bin/medcircuit_pump`, `bin/run_demo.sh`
  — taken from `../build/x86_64/` and `../run_demo.sh`, so run
  `make qnx` in `qnx/` first.
- `local/snippets/post_start.custom` appends one block to
  `post_startup.sh`: at the end of system startup it launches
  `/system/bin/medcircuit_guardian --log /data/decision_log.jsonl
  --rt-prio 20 serve-native` in the background. The guardian applies
  SCHED_FIFO priority 20 itself (via `--rt-prio`) and writes its
  decision log to the writable data partition, as a product image
  would.

Everything else in the image is the stock SDP 8.0 QEMU reference
image (x86_64) that `mkqnximage` generates.

## What starts at boot

`post_start.custom` runs `medcircuit-start.sh`, which writes an SLM
configuration and starts `slm`:

1. **guardian** (`--rt-prio 20 serve-native`, log on `/data`). SLM
   waits for `/dev/name/local/medcircuit/guardian` before going on, and
   restarts the guardian if it exits.
2. **pump** in service mode (`--service --console /data/pump.log`),
   started only after the guardian is up, restarted if it exits.
   Drive it with `pumpctl run | watch N | crash-at N | crash-mid N |
   reset | log`. If the guardian is gone the pump prints HOLD and
   changes nothing.

If `slm` is missing from the image, the script falls back to shell
restart loops and says so.

## Build

One script does it, from a shell with the SDP environment sourced:

```sh
source /path/to/qnx800/qnxsdp-env.sh
cd image/
./build.sh plain     # SLM launch, no security policy
./build.sh open      # secpol policy generation (see below)
./build.sh secure    # enforce medcircuit.policy.txt
```

It builds the binaries, bundles `slm`, `on`, `tracelogger` and
`traceprinter` from the SDP target if they are not already in the
stock image, writes the snippets, and runs `mkqnximage --clean`.
Output: `output/ifs.bin` and `output/disk-qemu.vmdk`.

### secpol in two passes

1. `./build.sh open`, then `./run_qemu.sh`, and run the whole demo once
   (`pumpctl run`, `pumpctl watch 5`, `mc-trace-crash.sh 5`, the bench
   commands). **Do not** run `mc-fake-guardian.sh` in this pass, or the
   policy would learn to allow it.
2. At the QNX shell:
   `echo ==MC-POLICY-BEGIN==; cat /dev/secpolgenerate/policy; echo ==MC-POLICY-END==`
   then quit QEMU (Ctrl-A X) and run
   `./extract_policy.sh console.log medcircuit.policy.txt`.
3. `./build.sh secure` and boot again. Now
   `mc-fake-guardian.sh` should be refused.

These steps are host-tested only. The first real run is the recorded
demo run.

## Boot (headless, serial console)

```sh
./run_qemu.sh      # the qemu command below, console saved to console.log
# or by hand:
qemu-system-x86_64 -machine pc -smp 2 --cpu max -m 1024 \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -kernel output/ifs.bin \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -vga none -nographic -serial mon:stdio
```

Watch for `---> Starting MedCircuit guardian (autostart)` and the
guardian's `serving natively as 'medcircuit/guardian'` banner before
`Startup complete`. Then, at the shell:

```sh
medcircuit_pump                       # served by the autostarted guardian
medcircuit_guardian --log /data/decision_log.jsonl selftest   # 55/55
tail /data/decision_log.jsonl         # the audit trail, on /data
```

The stock image's sshd faults when no NIC is configured, and its
networking reports no valid interface; both are reference-image
traits with no network device attached, unrelated to MedCircuit.
