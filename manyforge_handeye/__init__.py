"""Hand-eye calibration of a camera component.

An offline tool in its own container, off the execution path: it detects a
ChArUco board in the camera's colour image, reads the robot pose from the
cell TF at the image stamp, generates the robot poses as a Program subtree
(run by an ordinary Program run), solves with OpenCV's hand-eye methods,
validates on held-out poses and returns the camera's mount pose (the
attachment pose of the camera on its parent interface: on the D435 bracket the
bracket's camera seat) with a bounded evidence record, including
the touch test's board corners and, once touched, the gripper TCP residual.

``geometry`` and ``board`` are ROS-free helpers, ``planning`` builds the
poses and the Program subtree, ``solve`` the solution, its validation and the
record, ``session`` the bounded in-memory session, ``service`` the HTTP API,
``ros_capture`` the ROS node feeding the session.
"""

__all__ = ["board", "geometry", "models", "planning", "service", "session", "solve"]
