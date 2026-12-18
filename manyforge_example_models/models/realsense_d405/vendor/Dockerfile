# The RealSense driver image of ManyForge cameras (OD-345): librealsense 2.59.2
# (RSUSB backend, no kernel patches, CUDA off) and realsense-ros 4.59.2 built on
# ManyForge's Lyrical, in its own container (Fast DDS shared memory to
# perception, `--ipc host`). Recipe proven in worktrees/rs-camera/Dockerfile
# (test B, OD-345) plus an entrypoint, so the OD-344 starter passes the driver
# command as argv without a shell, and the driver parameters of each camera
# model under /opt/manyforge/realsense/ (D405, D435).
#
# Build (context: the camera model folders):
#   docker build -t manyforge-realsense:2.59.2 \
#     -f manyforge_example_models/models/realsense_d405/vendor/Dockerfile \
#     manyforge_example_models/models
ARG BASE_IMAGE=ghcr.io/pastoriomarco/manyforge-ros:0.4.2
FROM ${BASE_IMAGE}
USER root
SHELL ["/bin/bash", "-c"]
ARG LIBREALSENSE_VERSION=v2.59.2
ARG REALSENSE_ROS_VERSION=4.59.2

RUN apt-get update && apt-get install -y --no-install-recommends \
      libssl-dev libusb-1.0-0-dev pkg-config git ca-certificates usbutils libopencv-dev \
      python3-numpy libboost-python-dev \
    && rm -rf /var/lib/apt/lists/*

RUN git clone --depth 1 -b ${LIBREALSENSE_VERSION} https://github.com/realsenseai/librealsense.git /tmp/librealsense \
    && cmake -S /tmp/librealsense -B /tmp/librealsense/build -DCMAKE_BUILD_TYPE=Release \
         -DFORCE_RSUSB_BACKEND=ON -DBUILD_WITH_CUDA=OFF -DBUILD_EXAMPLES=OFF -DBUILD_GRAPHICAL_EXAMPLES=OFF \
         -DBUILD_TOOLS=ON -DCHECK_FOR_UPDATES=OFF -DBUILD_PYTHON_BINDINGS=OFF -DBUILD_UNIT_TESTS=OFF \
    && cmake --build /tmp/librealsense/build -j"$(nproc)" \
    && cmake --install /tmp/librealsense/build \
    && ldconfig && rm -rf /tmp/librealsense

RUN mkdir -p /opt/rs_ws/src && cd /opt/rs_ws/src \
    && git clone --depth 1 -b rolling https://github.com/ros-perception/vision_opencv.git \
    && git clone --depth 1 -b lyrical https://github.com/ros-perception/image_common.git \
    && git clone --depth 1 -b ${REALSENSE_ROS_VERSION} https://github.com/realsenseai/realsense-ros.git \
    && source /opt/ros/lyrical/setup.bash && cd /opt/rs_ws \
    && colcon build --merge-install --packages-up-to realsense2_camera \
         --cmake-args -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF \
    && rm -rf build log

COPY realsense_d405/vendor/d405.params.yaml /opt/manyforge/realsense/d405.params.yaml
COPY realsense_d435/vendor/d435.params.yaml /opt/manyforge/realsense/d435.params.yaml
RUN printf '#!/bin/bash\nsource /opt/ros/lyrical/setup.bash\nsource /opt/rs_ws/install/setup.bash\nexec "$@"\n' \
      > /usr/local/bin/manyforge-realsense-entrypoint \
    && chmod 0755 /usr/local/bin/manyforge-realsense-entrypoint
ENTRYPOINT ["/usr/local/bin/manyforge-realsense-entrypoint"]
