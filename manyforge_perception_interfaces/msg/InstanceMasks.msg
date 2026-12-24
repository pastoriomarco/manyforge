# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
# One detector pass on one image, descending score.
std_msgs/Header header     # the detector input's header (the sequencer's processing stamp)
uint32 width               # the image the masks are in
uint32 height
InstanceMask[] instances
uint8 failure_reason  # 0: the masks are valid. Otherwise the EstimateInstances REASON_* code (today only REASON_GPU_FAILURE = 11); instances is then empty.
