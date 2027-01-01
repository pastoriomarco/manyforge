# Contributing to ManyForge

This is the public contribution entrypoint. Development policy and detailed
implementation procedures are reached through [AGENTS.md](AGENTS.md);
they are not duplicated in this deployment repository.

## Contributions and branches

- `dev` is the integration branch; `main` contains releases.
- Only the maintainer pushes to upstream `dev`. External contributors use a
  fork and submit a pull request targeting upstream `dev`.
- Keep existing work when updating a checkout. Do not reset away local changes.
- Use descriptive commit prefixes such as `fix:`, `feat:`, `docs:`,
  `refactor:` and `test:`.
- Include the behavior changed, relevant checks and their results, and any
  known limitations in the contribution.
- Maintainer development follows the authoritative instruction chain linked
  from AGENTS.md. Contributors without access can report issues and submit
  bounded fixes; contract or architecture changes need maintainer review.
- Public issues and PRs describe behavior without exposing private document
  contents or paths.

## Developer Certificate of Origin

Every commit in a contribution must carry a DCO sign-off: a
`Signed-off-by: Your Name <your.email@example.com>` line, added by
`git commit -s`. With it you certify the
[Developer Certificate of Origin 1.1](https://developercertificate.org/):
you wrote the change, or have the right to submit it under the project's
licence. Use your real name and an email you can be reached at. Pull requests
with a commit that lacks the sign-off are not merged; add it with
`git commit --amend -s` or `git rebase --signoff dev` and force-push the branch.
Maintainer commits are also signed off, and are cryptographically signed.

## Validation and review

Use the repository's checked-in CI and build/test scripts for affected checks.
Implementation builds and tests run in the matching development container;
host-only results are not qualification evidence. Detailed commands, lane
selection and checkpoint requirements belong in the development workflow
linked from AGENTS.md.

Keep these public documents current with your change. `THIRD_PARTY_NOTICES.md`
(and `NOTICE`) must match what the published ROS image redistributes: when you
add, remove or re-pin anything `Dockerfile.ros-lyrical-full` installs, update
them, quoting each licence as its owner declares it.
`THIRD_PARTY_NOTICES_MANYFORGE_IMAGE.md` must match what the ManyForge image
adds to it: update it when `Dockerfile.manyforge` adds third-party software
other than the frontend's npm packages, or changes where their licence files
go. The README overview cards
must stay accurate: when a change affects what they state, edit
`docs/media/src/overview_cards.py`, run `docs/media/src/render.sh` (needs
Firefox) and commit the regenerated SVGs and PNGs.

Behavior changes need focused regression coverage. Report checks that were
not run and why. Review substantial changes before submission, resolve findings
or document their disposition, and meet applicable CI requirements before merge.
Any temporary maintainer-only exception is defined in the development workflow,
not by an old public recipe.

## CI tiers

GitHub Actions runs in two tiers. Superseded runs on the same ref are cancelled.

- **Fast tier**, on every pull request and push to `dev`/`main`, with path
  filters so unrelated changes skip jobs, about 10–12 min per job:
  `bash-syntax`, `version-sync`, `private-spec-boundary`, `generated-checks`
  (error catalog, `scripts/regen.py --check`), `frontend-build`
  (`scripts/frontend-check.sh` in the reference ROS image: generated link
  TypeScript, `tsc -b --force`, vitest, bundle), `python-tests` (one parallel job per
  package, `pytest -n auto` where tests are independent) and `cpp-unit`
  (ROS-free C++ packages, Release; `manyforge_core` is built once and its
  tests run in four shards). `python-tests` and `cpp-unit` also run nightly on
  `dev`, which refreshes their compiler cache for pushes and pull requests.
- **Heavy tier**, nightly on `dev`, on release tags `v*` and on demand:
  `cpp-asan`, `cpp-tsan`, `cpp-stability-gate` and `python-nightly` (core
  compiler bindings and the Python tests marked `@pytest.mark.slow`). Mark a
  test `slow` to move it from pull requests to the nightly run; every test
  still runs somewhere. Start a heavy workflow by hand with
  `gh workflow run <name>.yml --ref dev` or from the Actions tab.
- **Nightly runs only after a change:** every scheduled workflow first calls
  `nightly-dev-changed`, and skips its jobs unless `dev` was pushed after that
  workflow's previous scheduled run started. A failure is therefore reported
  once, not every night. Manual, tag, push and pull-request runs always run.
- **ROS tier**, after each release image and on demand: `ros-image` builds and
  publishes the reference ROS image, `ghcr.io/pastoriomarco/manyforge-ros`, for
  amd64 and arm64, on every `v*` tag push (also tagging it with the release
  version) and by hand (`gh workflow run ros-image.yml --ref <ref>`); a run
  whose image inputs are already published builds nothing. When it succeeds,
  `ros-integration` runs the ROS integration and ros2_control Mock-lane suites
  (`test-all.sh ros` and `ros-e2e`) in that image on the same commit. Four
  runners first compile a quarter of the code each (`test-all.sh ros-compile`),
  starting from the compiler cache the last run published as the image tag
  `manyforge-ros:ccache-amd64`; the test runners reuse their objects. `cpp-asan`
  and `cpp-tsan` keep their own caches the same way (`ccache-asan-amd64`,
  `ccache-tsan-amd64`). Only runs on `dev` and `main` publish a cache.
  `ros-integration` never builds the image. A push to `dev` or `main` runs a short selection of suites;
  the nightly run on `dev`, a release tag and a manual run do all of them.
- **Release candidate image:** `manyforge-image` also runs by hand on `dev`
  (`gh workflow run manyforge-image.yml --ref dev`) and publishes
  `manyforge:dev-<12-char sha>`; see [Release candidate image](#release-candidate-image).
- **`local-ci`** runs every lane, including the ROS integration and e2e
  suites, in the development containers on a self-hosted runner labelled
  `manyforge-local`. It starts on release tags and on demand only, never on
  pull requests.

The ROS-backed TSan job in `local-ci` is staged with an explicit hold; a later
release removes it after one manual run on the local runner. It runs the ROS execution backend,
gripper backend, kernel-stop integration and retained-runtime-handle binaries
once each in separate processes, without suppressions. For each TSan report,
the first relevant frame in each conflicting access and allocation stack is
checked after sanitizer/interceptor, allocation, and standard-library
allocator/container frames are skipped. A ManyForge frame there, or a
ManyForge global location, fails the job. Other reports, including truncated
stacks, appear as **“SDK race, to
classify”** warnings; retain their complete logs and assess them for the
upstream findings. A deeper ManyForge caller alone does not establish that an
SDK access or allocation is ManyForge-owned. Test failures and TSan runtime
failures also fail the job. The staged job has not yet qualified the release.

## Agent authorization

Agents must read [AGENTS.md](AGENTS.md). A code-change request does not authorize
committing, pushing, creating a PR or releasing: each needs an explicit request.
Never push directly to `main`.

## Releases

Releases are maintainer-driven. Agents must not perform release actions
without explicit authorization.

1. Set the root `VERSION` and every package version;
   `scripts/ci/verify-version-sync.sh` must pass. Regenerate the committed
   outputs (`python3 scripts/regen.py --update`, then `--check`).
2. Give the release its section in `CHANGELOG.md` (version and date).
3. Check the companion pins: the xArm driver fork commit
   (`XARM_SOURCE_COMMIT` in `Dockerfile.ros-lyrical-full`, the same commit in
   `manyforge_xarm_control/vendor/driver.yaml`) is on the fork's
   `lyrical-no-gazebo` branch. For `v0.5.3`:
   `3654c9afef9c51c3bd6723d65ccecca166bc38b0`.
4. Build a release candidate and run the gates on it (below), then merge `dev`
   into `main` with a merge commit (never a squash, which would cut the link
   between the two branches) and tag
   `vX.Y.Z` (for this release `v0.5.3`; `v0.5.2` is `main` at `5edded78`,
   `v0.5.1` is `main` at `90655009`,
   `v0.5.0` is `main` at `463a7d02`,
   `v0.4.2` is `main` at `c901004b`,
   `v0.4.1` is `main` at `15609ff5`,
   `v0.4.0` is `main` at `805df228`,
   `v0.3.1` is `main` at `9e7f528f`,
   `v0.3.0` is `main` at `3fc751bc`,
   `v0.2.1` is `main` at `34bb5f4a`, `v0.2.0` is `main` at `3cc3e5d5`,
   `v0.1.0` is `main` at `8ae05265`).
   The release tag is set only after the gates pass.
5. Pushing the tag publishes the images; there is no manual image step. The
   `ros-image` workflow runs on the tag and publishes
   `ghcr.io/pastoriomarco/manyforge-ros:<VERSION>`, the image
   `./scripts/compose-dev.sh pull` fetches (when its inputs are unchanged it
   builds nothing and only adds the version tag). When it succeeds, the
   `manyforge-image` workflow builds ManyForge from the tagged commit on that
   ROS image (by digest) and publishes
   `ghcr.io/pastoriomarco/manyforge:<VERSION>`, the image `./manyforge run`
   starts. Check both runs. To run either again by hand:
   `gh workflow run ros-image.yml --ref vX.Y.Z` (its success starts
   `manyforge-image` again) or `gh workflow run manyforge-image.yml --ref vX.Y.Z`.
   When `manyforge-image` succeeds, the `site` workflow builds the landing page
   (`site/template.html`, filled from `docs/media/src/overview_data.py` and
   `VERSION`) and deploys it to GitHub Pages (manyforge.org); rerun it on `main`
   with `gh workflow run site.yml --ref main`.
6. Tag the maintainer's private specification repository with the same `vX.Y.Z`
   at the commit that matches the release.

### Release candidate image

Gates that need the complete image (x86 acceptance, the IPC jitter test) run on
a candidate built from `dev`, before any release tag exists:

1. Push the commit to `dev` and wait for `ros-image` to publish the reference
   ROS image for it (`manyforge-ros:inputs-<hash>`; a commit that leaves the
   ROS image inputs unchanged reuses the existing one).
2. Start the build: `gh workflow run manyforge-image.yml --ref dev`. It builds
   the dispatched `dev` commit on amd64 and arm64, FROM that commit's ROS image
   (it fails with a message if that image is not published yet; it never builds
   ROS). Only `dev` and release tags are accepted; any other branch is refused.
3. It publishes `ghcr.io/pastoriomarco/manyforge:dev-<12-char commit sha>` and
   `ghcr.io/pastoriomarco/manyforge-handeye:dev-<12-char commit sha>` as runtime
   image tags, never `<VERSION>` or `latest` (it also refreshes the shared
   `ccache-v1-<arch>` compiler cache tags). The run summary shows the exact
   tag and digest.
4. Pull it on the test machine, on x86 or arm64 (Docker picks the platform):
   `docker pull ghcr.io/pastoriomarco/manyforge:dev-<12-char sha>`.
5. Run the gates on that image. When they pass, merge `dev` into `main` with a
   merge commit and put the release tag on the `main` commit whose tree matches the tested
   candidate (compare trees, not commit SHAs: `git rev-parse <commit>^{tree}`);
   the tag build publishes `<VERSION>`.

## Reporting issues

- Bugs: use the issue template and include the version, deployment/scenario,
  reproduction steps and relevant logs.
- Security: follow [SECURITY.md](SECURITY.md); do not disclose vulnerabilities
  in public issues.
- Broad feature or architecture proposals: discuss scope with the maintainer
  before implementation.

By contributing, you agree that contributions are licensed under the
[Apache License 2.0](LICENSE).
