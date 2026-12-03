"""``python -m manyforge_model_receiver``: the model receiver process.

Started by the Manager after the baseline (role ``model``), which appends
``--application-start-id``. Any exit ends the application (OD-122); a
refused start is one typed line on stderr and exit status 1.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import signal
import sys
from threading import Event

from .audit import ManagerModelAttemptAuditSink
from .receiver import ModelReceiver, serve_in_thread
from .scene import ManagerProgramSceneSource
from .service import ModelNodeService
from .snapshot_source import ComposerProgramSnapshotSource


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="manyforge_model_receiver", description=__doc__)
    # model-receiver.sock (L3), manager-history.sock (M5) and the scene
    # owner's manager-command.sock (M3) live here.
    parser.add_argument("--manager-run-root", type=Path, required=True)
    # Composer's snapshot render for the snapshot image attachment.
    parser.add_argument("--snapshot-url")
    parser.add_argument("--application-start-id", required=True)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    import manyforge_headless_py  # type: ignore[import-not-found]
    from manyforge_headless_api.program_model_transport import (
        OpenAICompatibleProgramModelTransport,
    )

    stop = Event()
    for signum in (signal.SIGTERM, signal.SIGINT):
        signal.signal(signum, lambda *_: stop.set())
    try:
        link = manyforge_headless_py.ModelReceiverLink(
            str(args.manager_run_root), args.application_start_id
        )
    except manyforge_headless_py.GatewayError as error:
        print(f"{error.args[0]}: {error.args[1]}", file=sys.stderr)
        return 1
    snapshot = (
        ComposerProgramSnapshotSource(args.snapshot_url) if args.snapshot_url else None
    )
    transport = OpenAICompatibleProgramModelTransport()
    # The scene owner (no Headless on the run path, S1.10, OD-416 D2).
    gateway = manyforge_headless_py.Gateway(None, str(args.manager_run_root))
    service = ModelNodeService(
        transport,
        ManagerProgramSceneSource(gateway),
        ManagerModelAttemptAuditSink(args.manager_run_root),
        application_start_id=args.application_start_id,
        snapshot_source=snapshot,
    )
    receiver = ModelReceiver(link, service)
    serve_in_thread(receiver)
    stop.wait()
    receiver.close()
    transport.close()
    if snapshot is not None:
        snapshot.close()
    return 0
