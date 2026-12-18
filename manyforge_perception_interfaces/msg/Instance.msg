# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
uint32 index
uint8 POSED=0
uint8 FAILED=1
uint8 NOT_ATTEMPTED=2
uint8 status
uint8 ESTIMATED=0
uint8 REFINED=1
uint8 REUSED=2
uint8 method
string reason
# Model pose in the source capture optical frame. Header is real source time.
geometry_msgs/PoseStamped pose
float64 estimate_ms
# For POSED instances, the render-and-compare score when available, otherwise
# the current detector confidence (including reused poses). Mock uses the
# configured stand-in score. FAILED and NOT_ATTEMPTED carry zero.
float32 score
