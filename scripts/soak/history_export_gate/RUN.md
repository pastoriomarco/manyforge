# History export verification gate

Use a dedicated running workbench with a small retained History and the
release checkout's Python environment. Keep the workbench quiet during each
check. Stop other clients from issuing commands or exports so the retained
pages form a stable view. The gate uses the REST API and writes bounded
`summary.txt` and `summary.json` evidence.

## Exercise and check

1. Complete a small Program run and leave its History in place. Record its
   numeric `program_run_id` and its `application_start_id` with the release
   build and cell. Both IDs are available on the run's History rows. If the exercise
   deliberately produced a known retention gap or a loss marker, record
   what produced it. The gate does not need to create either condition.
2. Run the gate from the checkout. Use a new output directory and the base
   URL of the running workbench's API.

   ```bash
   python3 scripts/soak/history_export_gate/gate.py \
     --base http://127.0.0.1:9010 --out NEW_DIR \
     --application-start-id START_ID --program-run-id RUN_ID
   ```

   The default row cap is 1,024. Choose `--max-rows N` for a larger retained
   set, up to 10,000. Keep the entire check within that cap. The first export
   page records an export audit event. Account for that event when
   comparing views.
3. Stop the workbench cleanly and restart it with the same retained state.
   Wait for it to be ready and quiet again. If checking a known prune, keep
   a record of the retention change and preserve the first summary. Repeat
   the gate into a second new directory. `--prior` reuses the first check's
   Program identity, even if a newer application start has reused its run ID.

   ```bash
   python3 scripts/soak/history_export_gate/gate.py \
     --base http://127.0.0.1:9010 --out RESTART_DIR \
     --prior NEW_DIR/summary.json
   ```

## Read the evidence

Read each criterion's **PASS**, **FAIL** or **UNJUDGED** in the summaries.
Keep both output directories and the exercise notes for a restart check.

- The snapshot check traverses retained export pages and compares the rows
  with History summaries and detail reads. It checks row identity,
  payload agreement, retention-hole accounting and any visible loss or
  cut markers. It uses the production `ChainCheck` and
  `write_oldest_first` implementations for integrity and output-cap probes.
- The restart check uses the prior summary to compare hashes for retained
  rows shared across the two observations. A row's hash leaves out its
  `wall_clock_regressed` flag, which the summary lists separately: History
  may flag a retained row later, when a late record proves its wall time
  uncertain, so a flag may appear on a shared row but never disappear.
  A prior summary without that list (from an older gate) is refused. It also checks the previous
  session report, which must be filed after the first snapshot and say the
  previous session shut down `clean`. A report that says `unknown` or has no
  shutdown field leaves the restart check **UNJUDGED**; any other value fails it. Rows removed by retention need the accompanying gap
  evidence. The standalone snapshot cannot establish restart retention.
- Read a criterion marked **UNJUDGED** as a limit on the evidence. A row cap
  that prevents a complete scan or an exercise that never produces a
  criterion's required condition cannot establish that criterion.

The gate checks what the running REST service exports. It does not prove a
saved file was retained, compare against raw database bytes, or qualify
power-loss durability. The restart procedure covers a clean restart only.

Require both snapshots to pass for clean restart evidence. Program evidence
must come from the specified start and run. A retained finished attempt
suffices. A positive `program_node_counts` row also suffices when retention
shows no pruning. If only counts remain after pruning, Program evidence is
**UNJUDGED**. The gate still walks all rows for the chain and retention checks.
A separate pruning claim
needs a positive removed count and a matching pruning delta. The gate
compares one sequence at a time and keeps only row hashes in its report.
Existing loss counts describe the source History. A faithful export can
pass with losses, so review `lost_records` against the exercise notes.
If the asynchronous export audit is absent at the final read, the gate
leaves audit unjudged. Each new invocation creates another audit record.

The two-row probe checks oldest-first JSONL and stopped_at for row and byte
limits. The page walk checks the 32-row ceiling and exclusive cursors.
The native 1 MiB budget applies before REST time conversion. It cannot be
certified from response size. Capture-specific selection, offline digest
recomputation and forced-crash recovery require separate evidence.
Exit status is zero only for PASS.
