"""The model receiver: serves the Program engine's model nodes (S2.6).

A separate Python process (application role ``model``, OD-416 D1) on
``model-receiver.sock`` (L3), speaking the engine link through the C++ link
library's binding (``manyforge_headless_py.ModelReceiverLink``). Stateless:
each request carries what the model port bound per run. Off the timing
path: Python never runs inside the engine.
"""
