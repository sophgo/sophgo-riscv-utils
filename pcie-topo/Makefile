# pcie-topo build rules.
#
# Host build (this is the everyday loop):
#   make            -> ./pcie-topo (host cc)
# Cross build (riscv64 static binary for the SG2042 target):
#   make cross      -> build-riscv64/pcie-topo
#                      (CC/CFLAGS may be overridden, e.g. as the RPM spec does)

CC       ?= cc
CFLAGS   ?= -std=c11 -Wall -Wextra -O2 -g

SRC       := pcie-topo.c
BIN       := pcie-topo
CROSS_DIR := build-riscv64
CROSS_BIN := $(CROSS_DIR)/pcie-topo

.PHONY: all cross clean

all: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $@ $<

# Default to the apt riscv64 cross toolchain and a static link. These are
# target-specific, so a command-line override (`make CC=... CFLAGS=... cross`)
# still wins -- that is how the RPM spec drives this target.
cross: CC := riscv64-linux-gnu-gcc
cross: CFLAGS := -std=c11 -Wall -Wextra -O2 -static
cross: $(CROSS_BIN)

$(CROSS_BIN): $(SRC) | $(CROSS_DIR)
	$(CC) $(CFLAGS) -o $@ $<

$(CROSS_DIR):
	mkdir -p $@

clean:
	rm -f $(BIN)
	rm -rf $(CROSS_DIR)
