"""Attach Program validation: exactly one carrier selector."""


def test_program_requires_exactly_one_carrier_selector():
    import pytest
    from manyforge_behavior.program import Program, ProgramValidationError
    from .test_grasp_lost_response import _attach, _catalog, _program
    from .test_program_cutover import _identified

    catalog = _catalog()
    document = _program().to_dict()
    attach = _attach(document)
    carrier_frame_ref = attach["parameters"].pop("carrier_frame_ref")
    attach["parameters"]["carrier_frame"] = {"kind": "active_tcp"}
    Program.from_dict(_identified(document), catalog)
    attach["parameters"]["carrier_frame_ref"] = carrier_frame_ref
    with pytest.raises(ProgramValidationError, match="exactly one carrier"):
        Program.from_dict(_identified(document), catalog)
    del attach["parameters"]["carrier_frame"]
    del attach["parameters"]["carrier_frame_ref"]
    with pytest.raises(ProgramValidationError, match="exactly one carrier"):
        Program.from_dict(_identified(document), catalog)
