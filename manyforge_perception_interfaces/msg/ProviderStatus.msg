# Copyright 2026 Marco Pastorio
# SPDX-License-Identifier: Apache-2.0
# The provider's status echo, latched on `<ns>/status`:
# what the provider applied of the host's latched `<ns>/enabled` flag, or that
# its configuration is invalid. A provider that finds its configuration
# invalid (a graph node that did not load, a decoder whose engine outputs do
# not fit the configured model) keeps running, rejects every goal and reports
# CONFIGURATION_INVALID until it is restarted; the host fails Prepare or Enable with
# `perception_configuration_invalid`.
uint8 NOT_ACCEPTING=0
uint8 ACCEPTING=1
uint8 CONFIGURATION_INVALID=2
# Prepare or Recover is waiting on the camera stream before composing the graph.
uint8 AWAITING_CAMERA=3
uint8 state
# Why the configuration is invalid (display text); empty for the other states.
string reason
