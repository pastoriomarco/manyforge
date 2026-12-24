# Giotto in Isaac Sim

Simulation qualification only. These are authored inputs. Stage loading, camera synchronization, detector output, motion and grasp behavior need live verification. The dimensions and poses below describe a synthetic cell.

## Stage the dependencies

Open giotto.usda as a stage on the simulator host. Preserve these relative paths beside it.

- isaac_sim_custom_examples/lite6_grf_ros2.usda provides the Lite6, gripper and physics scene.
- isaac_sim_custom_examples/test_scene_realsense_foundationpose_trocar.usda supplies only ROS_Camera, ROS_JointStates and ROS_Clock under /Graph. Do not start the trocar perception pipeline or an additional TF graph.
- giotto_markers_v1/usd/yellow_capped.usda and its sibling marker_atlas.png supply the visible part. The v1 set has matching USD and OBJ geometry. No v2 conversion is needed. This choice makes no assumption about which version trained the detector.

On the workbench host keep the Scenario folders under qualification/isaac in the workspace so their relative model paths resolve. Stage giotto_markers_v1/obj/yellow_uncapped.obj and cap.obj under that same isaac directory before Load. Use a Composer allowed root containing the workspace and those assets. Check that the provider can load the captured OBJ geometry without external materials. The included capped collision model matches the v1 yellow capped vertices and faces. The detector's 25 labels share three shapes (capped, uncapped and cap). Only the capped shape has grasps.

Provide rfdetr-seg-medium.onnx, refine_model.onnx and score_model.onnx in /var/lib/manyforge/models visible at the same path to the model starter and provider. For the development launcher set MANYFORGE_DEV_MODEL_ROOTS=/var/lib/manyforge/models before startup. Use the 720 square RF-DETR segmentation model with the Deployment's exact label order. Record model digests, engine identities and camera stream properties. The 0.5 threshold is a trial setting. No models or engines are distributed here.

## Check the stage before motion

- Coordinate the existing Isaac command guard with the host. See isaac_sim_custom_examples/docs/COMMAND_GUARD_STARTUP.md. The matching path is /World/lite6_grf_ros2/root_joint as in config/command_guard/test_scene_realsense_foundationpose_trocar.toml. The supplied template is disabled and lacks the route-specific command age. Motion requires the approved route settings and one arm writer. Confirm /isaac_joint_commands, /isaac_joint_commands_gripper, /isaac_joint_states, /clock and agreement with initial joint feedback.
- The robot base is at the cell origin. Table top z is 0 m. The bin interior measures 0.40 m along y by 0.30 m along x, centered at (0.30, 0). Floor and walls are 0.01 m thick. The walls rise 0.15 m from the floor top to z = 0.16 m. A single yellow capped marker starts along x at (0.30, 0, 0.018) m. Allow it to settle and record its actual pose. The Program declares the six static boxes. Observation supplies the part.
- Start playback before preparing perception. Confirm the aligned 1280 × 720 synthetic view from /World/OverheadCamera, at (0.30, 0, 0.65) m looking down with optical x along cell x and optical y along negative cell y. The Deployment offsets the D435 root to x = 0.315 m to account for the URDF color frame. Check one ManyForge TF source for camera_color_optical_frame, no duplicate Isaac TF, valid depth in metres and matching system stamps on /image_rect, /depth and /camera_info. Both streams use the same calibration. Verify exact-time transform availability. Do not treat this synthetic projection as measured D435 intrinsics.

## Observe and test a stale stream

Load giotto-stale.scenario and Prepare, Enable and Execute. This Program commands no robot motion. Once wait_for_observe is active, write boolean true to the run key observe_now. Require a successful Observe with bin_pick.observation equal to observed and check the returned class and pose against the settled part.

Reset and run again with fresh streams. While waiting at the same node, switch inputs:enabled off on RGBPublish, DepthPublish and CameraInfoPublish under /Graph/ROS_Camera. These are existing helper inputs. Whether a running simulator honors changes is unverified. Keep playback and the provider enabled. Require actual camera silence, stale component streams and advancing clock and joint feedback. If this fails, record the test as uncovered. Pausing the whole stage or disabling the provider does not exercise this case.

Write observe_now = true. Expect observation_failed with failed outcome and provider_reason 5 (NO_FRESH_CAPTURE), without a provider_not_answering fault. Save History, component status, last capture stamps and node result. Re-enable all three helpers, verify fresh frames and repeat the fresh trial.

## One pick and place

Only after the stage, feedback, camera and collision checks, Load giotto.scenario. Prepare, Enable, Execute and release the ready motion group. The Program opens the gripper, observes and selects once. A selected class other than yellow_capped fails the condition before picking. Verify the downward approach and lift clear the rim. Verify actual motion of the marker with the fingers in Isaac independently of logical Attach. The release TCP is (0.18, −0.30, 0.10) m. The marker may fall after release. Record both the final simulated pose and logical detach pose. This trial ends after one transfer. Restore the stage before repeating.
