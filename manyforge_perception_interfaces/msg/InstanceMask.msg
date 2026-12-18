# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
# One detector instance (the RF-DETR-Seg decoder's output), source pixels.
uint32 class_id            # index into the workpiece model's class_names
float32 score              # detection score, [0, 1]
float64[4] bbox            # x, y, width, height (clamped to the image)
uint32[4] mask_roi         # x, y, width, height of `mask`: the tight rectangle around the foreground
uint8[] mask               # mono8, mask_roi width x height, row-major, 255 = instance; empty when nothing is foreground
