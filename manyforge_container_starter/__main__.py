"""`python -m manyforge_container_starter --socket <path> ...`: serve the starter's socket until stopped.

Started by the launcher next to the execution host, in its own container: the only ManyForge container with the Docker
socket, without a network of its own (spec 100 §6.7). Its arguments are machine facts; the allowed images and the
templates are fixed in starter.py.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import signal
import stat
import sys
import threading

from .docker_api import DOCKER_SOCKET, DockerEngine
from .server import serve
from .starter import Starter, StarterConfig


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="manyforge_container_starter")
    parser.add_argument("--socket", required=True, help="the Unix socket the execution host connects to")
    parser.add_argument("--docker-socket", default=DOCKER_SOCKET)
    parser.add_argument("--engine-root", required=True, help="host path of the TensorRT engine cache")
    parser.add_argument("--configuration-root", required=True, help="host path of the provider configuration files")
    parser.add_argument("--model-root", action="append", default=[], help="host model folder (read-only); repeatable")
    parser.add_argument("--mesh-store", required=True,
                        help="host path of the activation's raw artifact store (read-only in perception containers)")
    parser.add_argument("--ros-discovery", required=True,
                        help="host path of the session's ROS folder (read-only; the same path in the starter)")
    parser.add_argument("--container-user", default="", help="uid:gid every container runs as")
    parser.add_argument("--usb-access", choices=("device_node", "usb_class"), default="device_node")
    return parser


def main(argv: list[str] | None = None) -> int:
    arguments = _parser().parse_args(argv)
    for path in (arguments.engine_root, arguments.configuration_root, arguments.mesh_store,
                 arguments.ros_discovery, *arguments.model_root):
        if not os.path.isabs(path) or os.path.normpath(path) != path:
            print(f"container starter: not a normalised absolute path: {path}", file=sys.stderr)
            return 64
    docker = DockerEngine(arguments.docker_socket)
    config = StarterConfig(
        model_roots=tuple(arguments.model_root),
        mesh_store=arguments.mesh_store,
        handeye_scope=hashlib.sha256(os.fsencode(os.path.abspath(arguments.socket))).hexdigest()[:24],
        engine_root=arguments.engine_root,
        configuration_root=arguments.configuration_root,
        ros_discovery=arguments.ros_discovery,
        container_user=arguments.container_user,
        # Thor and Orin: nvidia; a CPU-only container then asks for runc.
        default_runtime_is_nvidia=docker.default_runtime() == "nvidia",
        usb_access=arguments.usb_access,
    )
    # The starter's own socket file from an earlier run (never a container: no start-up clean-up, OD-116).
    try:
        if stat.S_ISSOCK(os.lstat(arguments.socket).st_mode):
            os.unlink(arguments.socket)
    except FileNotFoundError:
        pass
    os.umask(0o077)     # the socket: its owner only (the execution host runs as the same user)
    server = serve(arguments.socket, Starter(config, docker))
    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    # compose-dev follows this occurrence's output after Docker starts it.
    print("manyforge_container_starter ready", flush=True)
    stop.wait()
    # Shutdown admits no new connections. Python drains already accepted
    # stop/remove work; it does not stop any other containers (OD-344).
    server.shutdown()
    server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
