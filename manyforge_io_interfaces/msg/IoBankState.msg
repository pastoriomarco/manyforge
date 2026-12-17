# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
# One I/O bank's state, device to ManyForge, periodic (docs/authoring/IO_BANKS.md, "Topics and messages").
# +1 per refresh; wraps; going back = device restart.
uint32 cycle
# seq of the last command the device applied.
uint16 applied_seq
# +1 per rejected command (seq not the expected one); wraps.
uint16 seq_errors
# The latest rejection: the seq the device expects.
uint16 seq_error_expected
# The latest rejection: the seq it received.
uint16 seq_error_received
# Index = signal index.
bool[64] inputs
# The physical output values (read-back).
bool[64] outputs
# Per output: refused by the latest command that wrote it (OD-486).
bool[64] refused
# Per output: the device's own reason for that refusal, 0 = none; set and
# cleared together with refused[i] (OD-494).
uint16[64] device_code
