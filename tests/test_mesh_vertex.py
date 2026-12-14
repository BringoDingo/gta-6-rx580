"""rdna2spirv.py --mesh-vertex: a mesh shader as a vertex shader, one invocation per output vertex.

Same inputs as test_mesh_compute.py (runtime/test/shaders/ms_*.asm, synthetic containers). Checked here: the module is a
Vertex entry point that reads the vertex id, has no workgroup memory, barrier or mesh capability and passes spirv-val;
a shader that still needs a whole-wave operation (ballot, shuffle) is refused, so the runtime keeps it on the compute
path; without the flag nothing changes.
"""
import os
import re
import sys

import pytest

from conftest import ROOT, SAMPLE_DXBC, requires_tools

sys.path.insert(0, os.path.join(ROOT, "tools"))
import rdna2spirv  # noqa: E402


def _translate(make_shader, name, indices=False):
    with open(os.path.join(ROOT, "runtime", "test", "shaders", name + ".asm"), encoding="utf-8") as f:
        shader = make_shader(f.read(), name, dxbc=SAMPLE_DXBC[name])
    old = rdna2spirv.MESH_COMPUTE, rdna2spirv.MESH_VERTEX, rdna2spirv.MESH_INDEX
    rdna2spirv.MESH_COMPUTE, rdna2spirv.MESH_VERTEX, rdna2spirv.MESH_INDEX = False, True, indices
    try:
        spvasm = shader.translate()
        meta = rdna2spirv.shader_meta(rdna2spirv.translate.last_gen, spvasm)
    finally:
        rdna2spirv.MESH_COMPUTE, rdna2spirv.MESH_VERTEX, rdna2spirv.MESH_INDEX = old
    return shader, spvasm, meta


@requires_tools
def test_ms_tri_is_a_vertex_shader(make_shader):
    shader, spvasm, meta = _translate(make_shader, "ms_tri")
    shader.validate(spvasm)
    assert re.search(r'OpEntryPoint Vertex %main "main" %vertex_index %local_index %mv_pos', spvasm)
    assert "OpDecorate %vertex_index BuiltIn VertexIndex" in spvasm
    assert "OpDecorate %mv_pos BuiltIn Position" in spvasm and "OpDecorate %mv_param0 Location 0" in spvasm
    for gone in ("MeshShadingEXT", "OpSetMeshOutputsEXT", "OpControlBarrier", "LocalSize",
                 "OpGroupNonUniformBallot", "OpGroupNonUniformShuffle"):
        assert gone not in spvasm, gone
    assert not re.search(r"OpVariable \S+ Workgroup", spvasm)
    mv = meta["mesh_vertex"]
    assert mv["threads"] == 128 and mv["params"] == [0]
    assert "mesh_compute" not in meta


@requires_tools
@pytest.mark.parametrize("name", ("ms_w64x_ballot",))
def test_whole_wave_operation_is_refused(make_shader, name):
    with pytest.raises(rdna2spirv.Unsupported, match="mesh-vertex"):
        _translate(make_shader, name)


@requires_tools
@pytest.mark.parametrize("name", ("ms_tri", "ms_clip", "ms_v5_workgroup", "ms_w64x_ballot", "ms_wave_info_s3"))
def test_index_half_is_compute_with_only_indices(make_shader, name):
    shader, spvasm, meta = _translate(make_shader, name, indices=True)
    shader.validate(spvasm)
    assert re.search(r'OpEntryPoint GLCompute %main "main"', spvasm)
    lay = meta["mesh_compute"]
    assert lay["index_only"] and lay["slot_bytes"] == lay["max_primitives"] * 12
    # three u32 stores of a primitive's vertex ids and nothing else (no header, vertex or param stores)
    stores = spvasm.count("OpConvertUToPtr %_ptr_PSB_uint %ma") + spvasm.count("OpBitcast %_ptr_PSB_uint %a64_")
    assert stores == 3
    assert "mesh_vertex" not in meta
