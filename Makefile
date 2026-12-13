# MedCircuit guardian — QNX 8.0 port.
#
# Host build (reference build + full test harness):
#     make            # builds build/host/medcircuit_guardian, medcircuit_pump
#     make test       # equivalence cross-check vs the Python reference
#
# QNX build (requires QNX SDP 8.0 — QNX Everywhere, see RUN_ON_QNX.md):
#     source $QNX_SDP/qnxsdp-env.sh
#     make qnx        # builds build/x86_64/... with qcc for QNX 8.0 x86_64
#
# The same C99/POSIX sources compile both ways. The only QNX-only code is
# the native message-passing transport (guardian serve-native mode and
# the pump's name_open/MsgSend path), selected by __QNX__.

CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter
LDLIBS  ?= -lm -lpthread

HOSTDIR := build/host
QNXDIR  := build/x86_64

COMMON_SRC := tap02.c
GUARDIAN_SRC := guardian.c $(COMMON_SRC)
PUMP_SRC := pump.c

.PHONY: all host qnx test clean

all: host

# rules_data.h is generated from the MedCircuit rule artefacts and is
# committed, so a fresh clone of this repository builds as is. The
# regeneration rule only applies inside the full MedCircuit tree,
# where the artefacts exist one level up.
ifneq ($(wildcard ../build/rule01_paracetamol_cap.json),)
rules_data.h: gen_rules.py ../build/rule01_paracetamol_cap.json ../compiler/examples/rule01_paracetamol_cap.json
	python3 gen_rules.py
endif

$(HOSTDIR)/medcircuit_guardian: $(GUARDIAN_SRC) tap02.h rules_data.h
	mkdir -p $(HOSTDIR)
	$(CC) $(CFLAGS) -o $@ $(GUARDIAN_SRC) $(LDLIBS)

$(HOSTDIR)/medcircuit_pump: $(PUMP_SRC)
	mkdir -p $(HOSTDIR)
	$(CC) $(CFLAGS) -o $@ $(PUMP_SRC) $(LDLIBS)

host: $(HOSTDIR)/medcircuit_guardian $(HOSTDIR)/medcircuit_pump

# --- QNX SDP 8.0 -----------------------------------------------------
# qcc and the target sysroot come from the SDP environment
# (QNX_HOST / QNX_TARGET, set by qnxsdp-env.sh).

QCC := $(QNX_HOST)/usr/bin/qcc
QNX_CFLAGS := -Vgcc_ntox86_64 -std=c99 -O2 -Wall -Wextra -Wno-unused-parameter

$(QNXDIR)/medcircuit_guardian: $(GUARDIAN_SRC) tap02.h rules_data.h
	mkdir -p $(QNXDIR)
	$(QCC) $(QNX_CFLAGS) -o $@ $(GUARDIAN_SRC) -lm -lsocket

$(QNXDIR)/medcircuit_pump: $(PUMP_SRC)
	mkdir -p $(QNXDIR)
	$(QCC) $(QNX_CFLAGS) -o $@ $(PUMP_SRC)

qnx: $(QNXDIR)/medcircuit_guardian $(QNXDIR)/medcircuit_pump
	@echo "QNX 8.0 x86_64 binaries in $(QNXDIR)/ — see RUN_ON_QNX.md"

test: host
	python3 tests/crosscheck.py

clean:
	rm -rf build
