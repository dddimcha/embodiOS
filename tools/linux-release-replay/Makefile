# Linux release replay: the kernel probe's record, DSP, classifier and report
# on a Linux thread. Simulation only. See README.md.

CC ?= cc
# -ffp-contract=off keeps the float math free of fused multiply-add, so two
# hosts give the same decisions.
CFLAGS ?= -O2 -Wall -Wextra -ffp-contract=off

K = ../../kernel
# -idirafter, not -I: kernel/include also holds linux/types.h, a driver shim
# that must not shadow the system header of the same name.
SRCS = release_replay.c $(K)/core/emg/replay.c $(K)/core/emg/dsp.c $(K)/core/emg/classify.c
HDRS = shim/embodios/types.h $(K)/include/embodios/emg_replay.h \
       $(K)/include/embodios/emg_core.h $(K)/include/embodios/emg.h $(K)/include/embodios/actuator.h

release_replay: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -std=gnu11 -DEMG_REPLAY_HOSTED -Ishim -idirafter $(K)/include $(SRCS) \
		-o $@ -lpthread -lm

# Short run with the built-in CPU burner, checked by the same script that
# checks the kernel log.
check: release_replay
	./release_replay --tokens 8 --pause-ms 2000 > release_replay.log
	python3 ../../scripts/emg_release_probe.py --from-log release_replay.log --hosted \
		--tokens 8 --pause-ms 2000

clean:
	rm -f release_replay release_replay.log

.PHONY: check clean
