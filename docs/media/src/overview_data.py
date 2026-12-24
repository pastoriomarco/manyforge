"""ManyForge overview content and palette, shared by every renderer.

overview_cards.py draws the README cards (SVG) from it and overview_html.py
builds the website's overview sections (HTML) from it, so both stay in step.
Edit content here, then run render.sh (cards) and the site build (HTML).
"""

# Palette
TXT, SUB, DIM = "#f5f7fa", "#bcc5d0", "#8592a3"
CARD, CARD_HI = "#18202b", "#1d2734"
BG = "#0f151e"
INK = "#0b0f14"
CYAN, MAG, LIGHT, MINT = "#1fc6e8", "#e0218a", "#c3c9d1", "#8ee8b0"
NV = "#76b900"
SANS = "'Ubuntu Sans','Noto Sans','Segoe UI',Helvetica,Arial,sans-serif"

# Icons on a 24x24 grid: "|"-separated SVG path data, "cX,Y,R" circles, "rX,Y,W,H" rects.
ICONS = {
    "tree": "M12 4v5M12 9L6 15M12 9l6 6|c12,4,2|c6,17,2|c18,17,2",
    "layers": "M12 3l9 5-9 5-9-5zM3 13l9 5 9-5",
    "cube": "M12 3l8 4.5v9L12 21l-8-4.5v-9zM12 12l8-4.5M12 12v9M12 12L4 7.5",
    "apply": "M5 12.5l4.5 4.5L19 7.5",
    "runstop": "M4 5l8 7-8 7z|r14,5,6,14",
    "clock": "M12 7v5l3.5 2|c12,12,9",
    "chat": "M4 5h16v11H10l-5 4v-4H4zM9 10.5h.01M12 10.5h.01M15 10.5h.01",
    "motion": "M4 18C6 8 14 5 20 6M16 3l4 3-3 4",
    "pick": "M12 3v10M8 9l4 4 4-4M5 15v5h14v-5",
    "gripper": "M6 4v8h12V4M6 12l2 8M18 12l-2 8M12 12V9",
    "signal": "M3 12h4l2-6 4 12 2-6h6",
    "axes": "M5 19V5M5 19h14M5 19l9-9|c5,19,1.5",
    "target": "M12 2v4M12 18v4M2 12h4M18 12h4|c12,12,6|c12,12,1.5",
    "spark": "M12 3l2 6 6 2-6 2-2 6-2-6-6-2 6-2z",
    "logic": "M6 4v16M6 8h6a4 4 0 014 4v8M16 20l-3-3M16 20l3-3",
    "retry": "M20 12a8 8 0 11-2.4-5.7M20 4v5h-5",
    "sim": "M3 5h18v12H3zM8 21h8M10 9l5 2.5-5 2.5z",
    "chip": "M7 7h10v10H7zM10 3v4M14 3v4M10 17v4M14 17v4M3 10h4M3 14h4M17 10h4M17 14h4",
    "path": "M4 18c4 0 4-12 8-12s4 12 8 12|c4,18,1.5|c20,18,1.5",
    "collide": "M4 8h9v9H4zM11 4h9v9h-9z",
    "swap": "M4 8h14l-4-4M20 16H6l4 4",
    "stop": "M8 3h8l5 5v8l-5 5H8l-5-5V8zM9 12h6",
    "journal": "M6 3h12v18H6zM9 8h6M9 12h6M9 16h4",
    "program": "M5 3h10l4 4v14H5zM14 3v5h5M9 13l-2 2 2 2M15 13l2 2-2 2",
    "data": "M4 6c0-1.7 3.6-3 8-3s8 1.3 8 3-3.6 3-8 3-8-1.3-8-3zM4 6v12c0 1.7 3.6 3 8 3s8-1.3 8-3V6M4 12c0 1.7 3.6 3 8 3s8-1.3 8-3",
    "bbox": "M4 8V4h4M16 4h4v4M20 16v4h-4M8 20H4v-4|r9,9,6,6",
    "arm": "M4 21h9M8.5 21v-4l4.5-6 5 2.5M13 11l-1.5-5|c8.5,17,1.6|c13,11,1.6|c18,13.5,1.6",
    "exchange": "M3 5h7v6H3zM14 13h7v6h-7zM14 8h4v2M10 16H6v-2",
    "blend": "M4 20v-6a8 8 0 018-8h8|c4,20,1.5|c20,6,1.5",
    "network": "M12 7v5M5 17v-5h14v5|r9,3,6,4|r2,17,6,4|r16,17,6,4",
    "camera": "M3 8h4l2-3h6l2 3h4v11H3z|c12,13,3.5",
}

HEADER = {
    "name": "ManyForge",
    "tagline": "Program robot arms visually.",
    "subline": "Run the same Program in simulation and on the real robot.",
    "pills": [
        ("Apache 2.0", MINT, INK),
        ("ROS 2 Lyrical", LIGHT, INK),
        ("Free & open source", MAG, "#ffffff"),
    ],
}

AUTHOR = {
    "num": "01",
    "title": "Author & operate in the browser",
    "color": MAG,
    "items": [
        ("tree", "Behaviour-tree editor", "Sequence, fallback, parallel"),
        ("layers", "Scenes & Deployments", "A cell built from components"),
        ("cube", "Live 3D cell view", "Robots, scene, planned motion"),
        ("apply", "Draft → Apply", "Edit safely, apply on demand"),
        ("runstop", "Run · Stop · Recovery", "Per motion group"),
        ("clock", "History & alarms", "Every outcome recorded"),
    ],
    "highlight": (
        "chat",
        "AI assistant",
        "Edits the Draft with Composer's tools: you review, then Apply",
    ),
}

BLOCKS = {
    "num": "02",
    "title": "Program building blocks",
    "color": CYAN,
    "items": [
        ("motion", "Motion", "Move, move-until-signal, probe"),
        ("pick", "Pick & place planning", "Pick and place sequences, validated"),
        ("camera", "Bin picking", "Observe parts, select the next one"),
        ("gripper", "Grippers", "Position and pneumatic"),
        ("signal", "I/O & signals", "Read, wait, set, rules"),
        ("exchange", "Data exchange", "Requests to external devices"),
        ("axes", "Geometry & poses", "Offsets, bounds, distances"),
        ("spark", "Model query (AI)", "Call AI models from a Program"),
        ("logic", "Logic & flow", "Blackboard, timers, repeat"),
        ("retry", "Recovery", "Retry, fallback, operator choice"),
    ],
}

RUNTIME = {
    "num": "03",
    "title": "Runtime",
    "color": CYAN,
    "tag": ("Containerized", CYAN, INK),
    "items": [
        ("chip", "Execution kernel", "ROS-free; owns Stop and outcome"),
        ("path", "RoboPlan planning", "Candidates in a worker process"),
        ("collide", "Collision checking", "Before and during motion; contact tolerances"),
        ("blend", "Motion blending", "Smooth corners, no stop between moves"),
        ("swap", "Trajectory preemption", "Replace a motion in flight"),
        ("stop", "Stop profiles & rules", "Soft or spring-back; light curtain, part lost, …"),
        ("journal", "Manager & historian", "Apply, supervision, journal"),
        ("network", "ROS network settings", "Middleware, domain and discovery scope"),
    ],
}

LANES = {
    "num": "04",
    "title": "One Program, three lanes",
    "color": LIGHT,
    "program": ("tree", "Your Program"),
    "lanes": [
        ("Mock", "chip", "Simulated hardware", "Authoring, offline checks, CI", CYAN),
        ("Isaac Sim", "sim", "Physics and perception", "Full-cell rehearsal", NV),
        ("Real", "arm", "The robot through its", "unmodified vendor driver", MAG),
    ],
    "layer": "ros2_control + stock joint trajectory controller · vendor adapters",
}

POSE = {
    "num": "05",
    "title": ("6D pose with ", "NVIDIA Isaac"),
    "color": NV,
    "tag": ("Isaac Sim camera", NV, INK),
    "groups": [
        (0, 0, "Isaac Sim", NV),
        (1, 2, "Isaac ROS · Jetson Thor / Orin", NV),
        (3, 4, "ManyForge", LIGHT),
    ],
    "steps": [
        ("data", "Synthetic data", "SDG"),
        ("bbox", "Detection", "YOLOv8/RF-DETR-Seg"),
        ("target", "6D pose", "FoundationPose"),
        ("axes", "Pose source", "Into the scene"),
        ("pick", "Pick", "In your Program"),
    ],
    "focus": 2,
}

HARDWARE = {
    "num": "06",
    "title": "Supported hardware",
    "color": MAG,
    "vendors": [
        ("UFACTORY", ["Lite 6 · UF850", "xArm 5 / 6 / 7", "Lite & xArm grippers"], False),
        ("Universal Robots", ["UR5e · UR10e"], False),
        ("Robotiq", ["2F-85 · 2F-140"], False),
        ("More to come", ["Pneumatic via I/O", "Add your robot"], True),
    ],
}

INTERFACES = (
    "Interfaces",
    ["REST & WebSocket API", "MCP for AI agents", "OpenAI-compatible models"],
)

FOOTNOTE = "Not safety-rated: the cell's own safety system (e-stops, safety-rated controls) stays in charge."
REPO = "github.com/pastoriomarco/manyforge"
