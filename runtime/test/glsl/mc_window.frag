#version 460
// The pixel shader of d3d12_mesh_compute_test: what the mesh pass wrote, one UINT target each.
layout(location = 0) flat in uvec4 words;
layout(location = 1) flat in uvec4 where_;
layout(location = 0) out uvec4 words_target;
layout(location = 1) out uvec4 where_target;

void main() {
    words_target = words;
    where_target = where_;
}
