# Hand-eye calibration container. The release workflow supplies the pinned ROS
# base and publishes the companion image with the repository's VERSION tag.
# The development launcher supplies its local ROS image as the base.
# Tests (synthetic, no ROS; the Program test reads the node catalog of the checkout):
#   docker run --rm -v "$PWD":/src:ro -w /src/manyforge_handeye "manyforge-handeye:$(cat VERSION)" \
#     python3 -m pytest -q -p no:cacheprovider tests
ARG MANYFORGE_ROS_IMAGE
FROM ${MANYFORGE_ROS_IMAGE}
USER root
# OpenCV (Apache-2.0) with the ArUco/ChArUco module, into the application venv
# (its NumPy 2 must match the cv2 build). The wheel bundles FFmpeg (LGPL-2.1,
# dynamically linked): listed in manyforge_handeye/THIRD_PARTY_NOTICES.md; the
# wheel's own licence files are copied verbatim (the build fails without them).
RUN python -m pip install --no-cache-dir opencv-python-headless==4.12.0.88 "websockets==16.0" \
    && python -c "import cv2; assert hasattr(cv2.aruco, 'CharucoDetector'); print('OpenCV', cv2.__version__)" \
    && site=$(python -c "import site; print(site.getsitepackages()[0])") \
    && install -d /usr/share/licenses/manyforge-handeye/opencv /usr/share/licenses/manyforge-handeye/manyforge \
    && find "$site"/opencv_python_headless-*.dist-info -maxdepth 2 -iname 'LICENSE*' \
        -exec cp -t /usr/share/licenses/manyforge-handeye/opencv {} + \
    && ls /usr/share/licenses/manyforge-handeye/opencv | grep -qi '3RD-PARTY'
COPY LICENSE NOTICE manyforge_handeye/THIRD_PARTY_NOTICES.md /usr/share/licenses/manyforge-handeye/manyforge/
COPY manyforge_handeye /workspace/manyforge_handeye
USER 1000:1000
ENV MANYFORGE_HANDEYE_HOST=127.0.0.1 MANYFORGE_HANDEYE_PORT=0 \
    MANYFORGE_HANDEYE_CONTROL_URL=ws://127.0.0.1:9010/ws/control
CMD ["python3", "-m", "manyforge_handeye"]
