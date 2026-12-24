#!/usr/bin/env bash
# Copy the licence files of the npm packages the Composer frontend's
# production bundle can contain (its production dependencies and theirs, as
# installed by `npm ci`) verbatim into a directory, one folder per package at
# its node_modules location, with packages.txt listing every package, its
# version and its declared licence. Dockerfile.manyforge runs it; the files are
# the owners', never written here. The bundle also compiles packages that npm
# does not install: the FlatBuffers TypeScript runtime, compiled by
# scripts/frontend-check.sh from the Lyrical image's pinned sources
# (OD-562 (3)). They are listed the same way, from their source folder and
# package.json, at its path.
#
# Usage: scripts/ci/frontend-bundle-licences.sh <frontend-dir> <destination>
set -euo pipefail
(($# == 2)) || { echo "Usage: $0 <frontend-dir> <destination>" >&2; exit 64; }
destination=$(realpath -m "$2")
mkdir -p "$destination"
source_packages=(/opt/manyforge/flatbuffers-25.12.19/ts)
cd "$1"
npm query .prod | node -e '
const fs = require("fs");
const path = require("path");
const [destination, ...sourcePackages] = process.argv.slice(1);
const licence = /^(licen[cs]e|copying|notice)/i;
const rows = [];
const installed = JSON.parse(fs.readFileSync(0, "utf8")).filter((row) => row.location);
if (!installed.length) throw new Error("no production npm packages found; run npm ci first");
const fromSource = sourcePackages.map((folder) => {
  const manifest = JSON.parse(fs.readFileSync(path.join(folder, "package.json"), "utf8"));
  return { ...manifest, location: folder.replace(/^\//, ""), path: folder };
});
for (const row of [...installed, ...fromSource]) {
  const files = fs.readdirSync(row.path).filter(
    (name) => licence.test(name) && fs.statSync(path.join(row.path, name)).isFile());
  const target = path.join(destination, row.location);
  fs.mkdirSync(target, { recursive: true });
  for (const name of files) fs.copyFileSync(path.join(row.path, name), path.join(target, name));
  const declared = typeof row.license === "string" ? row.license : JSON.stringify(row.license ?? null);
  rows.push(`${row.location} ${row.name}@${row.version} ${declared}` +
    (files.length ? "" : " (the package ships no licence file)"));
}
fs.writeFileSync(path.join(destination, "packages.txt"), rows.sort().join("\n") + "\n");
' "$destination" "${source_packages[@]}"
