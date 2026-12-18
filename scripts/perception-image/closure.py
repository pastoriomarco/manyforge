#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Stage the runtime file closure of the slim Isaac ROS perception image.

Runs inside the full perception image (stage 1). Reads closure.conf, copies
the selected trees/files/packages into OUT (canonical paths, symlink chains
kept), then adds the recursive `ldd` closure of every staged ELF file until
nothing new appears. Unresolved libraries must match a `hostlib` pattern
(driver libraries injected by the NVIDIA container runtime), else it fails.

Writes OUT/usr/share/isaac-ros-perception-slim/manifest.tsv (path, bytes)
and prints a size breakdown. Version neutral: Isaac ROS 5.1 regenerates the
list mechanically by rebuilding with the new PERCEPTION_IMAGE.
"""

import argparse
import concurrent.futures
import fnmatch
import glob
import os
import re
import shutil
import subprocess
import sys

LDD_LINE = re.compile(r'^\s*(\S+)\s*(?:=>\s*(\S+|not found))?\s*(?:\(0x[0-9a-f]+\))?\s*$')


def parse_conf(path, variables):
    entries = []
    with open(path, encoding='utf-8') as handle:
        for number, raw in enumerate(handle, 1):
            line = raw.split('#', 1)[0].strip()
            if not line:
                continue
            kind, _, value = line.partition(' ')
            value = value.strip()
            # A variable holding several words expands the line once per word.
            expansions = [value]
            for name, words in variables.items():
                token = '${%s}' % name
                if any(token in item for item in expansions):
                    expansions = [item.replace(token, word)
                                  for item in expansions for word in words.split()]
            if any('${' in item for item in expansions):
                sys.exit(f'{path}:{number}: undefined variable in {value!r}')
            entries.extend((kind, item) for item in expansions)
    return entries


class Stager:
    def __init__(self, out, excludes):
        self.out = out
        self.excludes = excludes
        self.staged = set()

    def excluded(self, path):
        return any(fnmatch.fnmatchcase(path, pattern) for pattern in self.excludes)

    @staticmethod
    def canonical(path):
        """Resolve directory symlinks (e.g. /lib) but keep the final component."""
        return os.path.join(os.path.realpath(os.path.dirname(path)), os.path.basename(path))

    def stage(self, path, follow=True):
        """Copy one file, or a symlink chain and its final target file."""
        path = self.canonical(os.path.normpath(path))
        while True:
            if path in self.staged:
                return
            if not os.path.lexists(path):
                sys.exit(f'missing: {path}')
            dest = self.out + path
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            self.staged.add(path)
            if os.path.islink(path):
                target = os.readlink(path)
                if os.path.lexists(dest):
                    os.unlink(dest)
                os.symlink(target, dest)
                if not follow:
                    return
                path = self.canonical(os.path.normpath(
                    os.path.join(os.path.dirname(path), target)))
                continue
            if os.path.isdir(path):
                os.makedirs(dest, exist_ok=True)
                return
            shutil.copy2(path, dest)
            return

    def tree(self, root):
        root = self.canonical(root)
        if not os.path.isdir(root):
            sys.exit(f'missing tree: {root}')
        for directory, dirs, files in os.walk(root):
            keep = []
            for name in dirs:
                full = os.path.join(directory, name)
                if self.excluded(full) or self.excluded(full + '/'):
                    continue
                if os.path.islink(full):
                    self.stage(full)
                else:
                    keep.append(name)
            dirs[:] = keep
            os.makedirs(self.out + directory, exist_ok=True)
            for name in files:
                full = os.path.join(directory, name)
                if not self.excluded(full):
                    self.stage(full)


def is_elf(path):
    try:
        with open(path, 'rb') as handle:
            return handle.read(4) == b'\x7fELF'
    except OSError:
        return False


def ldd(path, env):
    result = subprocess.run(['ldd', path], capture_output=True, text=True, env=env)
    found, missing = [], []
    for line in result.stdout.splitlines():
        match = LDD_LINE.match(line)
        if not match:
            continue
        name, target = match.group(1), match.group(2)
        if target == 'not found':
            missing.append(name)
        elif target and target.startswith('/'):
            found.append(target)
        elif name.startswith('/'):
            found.append(name)
    return path, found, missing


def ament_plugin_library(plugin, prefixes):
    for prefix in prefixes:
        index = os.path.join(prefix, 'share/ament_index/resource_index/rclcpp_components')
        for resource in sorted(glob.glob(os.path.join(index, '*'))):
            with open(resource, encoding='utf-8') as handle:
                for line in handle:
                    name, _, library = line.strip().partition(';')
                    if name == plugin:
                        return os.path.join(prefix, library)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--conf', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--var', action='append', default=[], help='NAME=words')
    args = parser.parse_args()
    variables = dict(item.split('=', 1) for item in args.var)
    entries = parse_conf(args.conf, variables)

    excludes = [value for kind, value in entries if kind == 'exclude']
    hostlibs = [value for kind, value in entries if kind == 'hostlib']
    ldpaths = [value for kind, value in entries if kind == 'ldpath']
    prefixes = [value for kind, value in entries if kind == 'ament_prefix']
    stager = Stager(os.path.abspath(args.out), excludes)

    for kind, value in entries:
        if kind == 'tree':
            stager.tree(value)
        elif kind in ('file', 'link'):
            matches = sorted(glob.glob(value))
            if not matches:
                sys.exit(f'no match: {kind} {value}')
            for match in matches:
                if not stager.excluded(match):
                    stager.stage(match, follow=(kind == 'file'))
        elif kind == 'deb':
            listing = subprocess.run(['dpkg-query', '-L', value], check=True,
                                     capture_output=True, text=True).stdout.split()
            for item in listing:
                if (os.path.lexists(item) and not os.path.isdir(item)
                        and not stager.excluded(item)):
                    stager.stage(item)
        elif kind == 'plugin':
            library = ament_plugin_library(value, prefixes)
            if library is None or not os.path.isfile(library):
                sys.exit(f'plugin not resolvable: {value} -> {library}')
            stager.stage(library)
        elif kind not in ('exclude', 'hostlib', 'ldpath', 'ament_prefix'):
            sys.exit(f'unknown kind: {kind}')

    env = dict(os.environ, LD_LIBRARY_PATH=':'.join(ldpaths))
    checked, unresolved = set(), {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        while True:
            todo = sorted(path for path in stager.staged if path not in checked
                          and not os.path.islink(path) and is_elf(path))
            if not todo:
                break
            checked.update(todo)
            for path, found, missing in pool.map(lambda p: ldd(p, env), todo):
                for library in found:
                    stager.stage(library)
                for name in missing:
                    unresolved.setdefault(name, set()).add(path)

    fatal = {name: users for name, users in unresolved.items()
             if not any(fnmatch.fnmatchcase(name, pattern) for pattern in hostlibs)}
    for name, users in sorted(unresolved.items()):
        tag = 'MISSING' if name in fatal else 'host'
        print(f'[{tag}] {name} <- {len(users)} file(s), e.g. {sorted(users)[0]}')
    if fatal:
        sys.exit('unresolved libraries not provided by the host runtime')

    manifest_dir = os.path.join(stager.out, 'usr/share/isaac-ros-perception-slim')
    os.makedirs(manifest_dir, exist_ok=True)
    totals = {}
    with open(os.path.join(manifest_dir, 'manifest.tsv'), 'w', encoding='utf-8') as manifest:
        for path in sorted(stager.staged):
            size = 0 if os.path.islink(path) or os.path.isdir(path) else os.path.getsize(path)
            manifest.write(f'{path}\t{size}\n')
            key = bucket(path)
            totals[key] = totals.get(key, 0) + size
    print(f'staged {len(stager.staged)} paths, {sum(totals.values()) / 2**30:.2f} GiB')
    for key, size in sorted(totals.items(), key=lambda item: -item[1]):
        print(f'  {size / 2**20:9.1f} MiB  {key}')


BUCKETS = [
    ('/opt/ros/', 'ROS (/opt/ros)'),
    ('/opt/manyforge', 'ManyForge provider (/opt/manyforge)'),
    ('/usr/lib/aarch64-linux-gnu/libnvinfer_builder_resource', 'TensorRT builder resources'),
    ('/usr/lib/aarch64-linux-gnu/libnvinfer', 'TensorRT runtime/builder/plugins'),
    ('/usr/lib/aarch64-linux-gnu/libnvonnxparser', 'TensorRT runtime/builder/plugins'),
    ('/usr/local/cuda', 'CUDA toolkit libs (/usr/local/cuda*)'),
    ('/opt/nvidia/vpi', 'VPI'),
    ('/opt/nvidia/cvcuda', 'CV-CUDA'),
    ('/usr/lib/python3', 'Python (stdlib + dist-packages)'),
    ('/usr/lib/aarch64-linux-gnu/libopencv', 'OpenCV'),
    ('/usr/lib/aarch64-linux-gnu/', 'other system libraries'),
]


def bucket(path):
    for prefix, name in BUCKETS:
        if path.startswith(prefix):
            return name
    return 'other'


if __name__ == '__main__':
    main()
