# Makefile for smol-socket-reproduction
#
# Builds the minimal setsockopt reproducer for the smolvm guest-kernel
# NULL-deref in tsi_stream_setsockopt.
#
# Targets:
#   make / make repro  — build the binary
#   make clean         — remove build artifacts

CC      ?= cc
CFLAGS  ?= -O0 -g -Wall -Wextra -std=c11

.PHONY: all clean

all: repro

repro: repro.c
	$(CC) $(CFLAGS) -o repro repro.c -lpthread

clean:
	rm -f repro
