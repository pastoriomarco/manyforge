# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
# One command of output writes, ManyForge to device (docs/authoring/IO_BANKS.md, "Topics and messages").
# The device applies it only if seq is the one it expects (applied_seq + 1);
# any other seq is rejected whole and counted in IoBankState.seq_errors. A seq
# equal to applied_seq is the last command again and is ignored.
# +1 per command; wraps 65535 -> 0.
uint16 seq
# Index = signal index.
bool[64] value
# true: set this output to value; false: leave it.
bool[64] mask
