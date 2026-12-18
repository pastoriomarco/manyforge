#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""List libraries loaded at runtime (smoke.sh loaded_libs.txt) that the slim
manifest lacks. Run inside the closure stage without GPU mounts: files that do
not exist there were injected by the NVIDIA container runtime and are skipped.
Every printed path belongs in closure.conf (dlopen section)."""
import os
import sys

loaded, manifest = sys.argv[1], sys.argv[2]
staged = {line.split('\t', 1)[0] for line in open(manifest, encoding='utf-8')}
staged_real = {os.path.realpath(path) for path in staged}
missing = []
for path in (line.strip() for line in open(loaded, encoding='utf-8')):
    if path and os.path.exists(path) and path not in staged and \
            os.path.realpath(path) not in staged_real:
        missing.append(path)
print('\n'.join(missing) if missing else 'all runtime-loaded libraries are staged')
sys.exit(1 if missing else 0)
