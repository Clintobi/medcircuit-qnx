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

## What autostart does — and does not — do

- **Does:** the safety process is running before any device process
  exists; no shell command starts it. `pidin arg` right after boot
  shows it, and a plain `medcircuit_pump` run is served by it
  (evidence: `evidence/08_boot_image.txt`).
- **Does not:** start the pump (it is the interactive demo driver),
  start the resource-manager front-end (start `serve-resmgr` by hand
  if you want `/dev/medcircuit`), or supervise the guardian — there
  is no ham policy in this image, so if the guardian exits it stays
  down until reboot. Supervision and a secpol policy are
  productisation steps, named as such in `DESIGN.md`.

## Build

```sh
source /path/to/qnx800/qnxsdp-env.sh
cd qnx/ && make qnx            # binaries in build/x86_64/
cd image/
mkqnximage --type=qemu --noprompt          # first build (scaffolds local/)
# (the local/snippets/*.custom files in this repo are already written;
#  on a fresh scaffold, copy them in before building)
mkqnximage --type=qemu --noprompt --clean  # rebuild after changes
```

Output: `output/ifs.bin` (boot image) and `output/disk-qemu.vmdk`
(disk image; a small descriptor pointing at `output/disk-qemu`).

## Boot (headless, serial console)

```sh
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
