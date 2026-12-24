# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
uint32 index
float32 detection_score
# The detector's class: an index into the perception component's workpiece
# model `class_names`.
uint32 class_id
# Source pixels, x/y/width/height; not the encoder's letterboxed box.
float64[4] bbox
bool selected
