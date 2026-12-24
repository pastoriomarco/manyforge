# Third-party notices: hand-eye calibration image

This file lists the third-party software that the hand-eye calibration image adds to the reference ROS image: the
image built from `manyforge_handeye/Dockerfile` (`manyforge-handeye`). Everything
[THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md) lists for the reference ROS image applies to it unchanged (NumPy,
SciPy, FastAPI, pydantic, uvicorn and websockets come from there); this file covers only what it adds. The
`manyforge_handeye` package itself is ManyForge, licensed under Apache-2.0 (see `LICENSE` and `NOTICE`).

This is a factual inventory, not legal advice.

| Software | Version | Licence | Where in the image |
| --- | --- | --- | --- |
| OpenCV (`opencv-python-headless` wheel) | 4.12.0.88 | Apache-2.0 | the application venv (`cv2`) |
| Libraries bundled in that wheel: **FFmpeg** (libavcodec, libavformat, libavutil, libswscale, libswresample), and (x86_64 wheel, read 2026-12-03) libaom, libavif, libvpx, libpng, OpenBLAS, libgfortran, libquadmath, OpenSSL 1.1 | as built by the wheel | FFmpeg: **LGPL-2.1-or-later**, dynamically linked shared libraries; the others as the wheel's `LICENSE-3RD-PARTY.txt` states (the aarch64 wheel's list is in its own copy) | `opencv_python_headless.libs/` beside `cv2` |

## Licence files in the image

`/usr/share/licenses/manyforge-handeye/`:

| Path | Contents | Taken from |
| --- | --- | --- |
| `manyforge/` | ManyForge's `LICENSE`, `NOTICE` and this file | this repository |
| `opencv/` | the wheel's own `LICENSE*` files (OpenCV's licence and `LICENSE-3RD-PARTY.txt`, which names every bundled library, FFmpeg included, with its licence text), verbatim | the wheel as pip installed it at image build time |

The bundled FFmpeg is the opencv-python project's build for that release (https://github.com/opencv/opencv-python),
shipped unmodified as separate shared libraries.
