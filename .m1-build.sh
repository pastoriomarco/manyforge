set +u; source /opt/ros/lyrical/setup.bash; source /opt/manyforge/topic_based_ros2_control/install/setup.bash
source /opt/manyforge/xarm_description/install/setup.bash; source /opt/manyforge/xarm_ws/install/setup.bash; source /opt/manyforge/venv/bin/activate
pc=$(python3 -c "import pathlib,site,sys
roots=[pathlib.Path('/usr'),pathlib.Path('/usr/local')]+[pathlib.Path(p) for p in site.getsitepackages()]
for r in roots:
  for c in (r.glob('**/pinocchioConfig.cmake') if r.exists() else []): print(c.parent); sys.exit(0)")
pp=$(dirname $(dirname $(dirname $pc)))
export CMAKE_PREFIX_PATH=/usr/local:$pp:${CMAKE_PREFIX_PATH:-}
for t in ${TREES:-roboplan program_engine headless xarm_control ros2_control_execution}; do
  mkdir -p /build/$t; cd /build/$t
  if [ ! -f build.ninja ]; then
    extra=""; [ $t = program_engine ] && extra="-DMANYFORGE_PROGRAM_ENGINE_BUILD_TESTING=ON"
    [ $t = roboplan ] && extra="-DMANYFORGE_BUILD_ROS2_CONTROL_RUNTIME=ON"
    [ $t = headless ] && extra="-DMANYFORGE_CORE_BUILD_SQLITE_OPERATION_JOURNAL=ON -DMANYFORGE_HEADLESS_BUILD_PYTHON=ON -Dpybind11_DIR=$(python3 -c 'import pybind11; print(pybind11.get_cmake_dir())')"
    cmake /workspace/manyforge_$t -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON $extra >/build/cfg-$t.log 2>&1 || { echo "CONFIGURE FAILED $t"; tail -30 /build/cfg-$t.log; continue; }
  fi
  ninja -j${J:-6} -k 0 >/build/ninja-$t.log 2>&1; echo "TREE $t exit $?"; ctest -j6 --output-on-failure --timeout 600 >/build/ctest-$t.log 2>&1; echo "CTEST $t exit $? $(grep -E "tests passed|tests failed" /build/ctest-$t.log | tail -1)"
done
python3 -m compileall -q /workspace/manyforge_ros >/build/py-ros.log 2>&1; echo "PY manyforge_ros exit $?"
