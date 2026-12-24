<!--
Thank you for opening a pull request to ManyForge!

This PR should target `dev` (never `main`). Releases happen via a
maintainer-driven squash-merge from `dev → main`.

If you're an LLM agent: confirm you have explicit human authorization
for the commit(s) on this branch. See AGENTS.md and CONTRIBUTING.md.
-->

## Summary

<!-- One or two sentences. What does this PR do and why? -->

## Type of change

- [ ] Bug fix (non-breaking change that fixes an issue)
- [ ] New feature (non-breaking change that adds functionality)
- [ ] Breaking change (fix or feature that would cause existing functionality not to work as expected)
- [ ] Documentation only
- [ ] Refactor / internal cleanup (no user-visible change)
- [ ] CI / tooling

## Checklist

- [ ] PR targets `dev` (not `main`); topic branch name `feature/<x>`, `fix/<x>`, or `docs/<x>` if using one
- [ ] Every commit carries a DCO sign-off (`git commit -s`; see CONTRIBUTING.md)
- [ ] Tests added or updated for the behavior change
- [ ] `CHANGELOG.md` updated under the upcoming release section if user-visible
- [ ] `./scripts/ci/verify-version-sync.sh` passes locally
- [ ] Bash files I touched pass `bash -n`
- [ ] Frontend changes pass `scripts/frontend-check.sh` (in the Lyrical image)
- [ ] AGENTS.md / CONTRIBUTING.md / README updated if workflow changed
- [ ] **Workbench behavior change** (`scripts/compose-dev.sh`, `scripts/dev-workbench.py`, `scripts/lib/workbench_session.py`, `scripts/lib/export_retention.py`): `docs/operations/DEVELOPMENT_WORKBENCH.md` updated in this PR
- [ ] For non-trivial diffs: `/codex:review` run and findings addressed
- [ ] Spec-governed behavior checked against `manyforge_specs`, or the PR clearly states that maintainer spec audit is still required
- [ ] No links to private spec paths (`manyforge_specs/`) introduced

## Test plan

<!-- How you verified this works end-to-end. Reproduction steps,
     scenarios run, lanes exercised (Mock / Isaac / Real). -->

## Related issues / PRs

<!-- "Fixes #N", "Refs #N", or a link to a NemoClaw-Thor PR if this
     change crosses the repo boundary. -->
