#version 460
// The vertex shader that draws what mc_window.comp wrote, as tools/mesh_compute_vs.py's shaders draw a translated
// mesh shader's slots: three vertices per slot (one primitive), read from the output address in the set-1 tail block.
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(set = 1, binding = 0) uniform Tail {
    uvec2 heap_base;
    uvec2 code_base;
    uvec2 mesh_out;
} tail;

struct Vertex {
    vec4 position;
    uvec4 words;
    uvec4 where_;
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Slot {
    uvec4 header;
    uvec4 primitive;
    Vertex vertices[3];
};

layout(location = 0) flat out uvec4 words;
layout(location = 1) flat out uvec4 where_;

void main() {
    const uint vertex = uint(gl_VertexIndex);
    Slot slot = Slot(packUint2x32(tail.mesh_out) + uint64_t(vertex / 3u) * 176ul);
    if (slot.header.y == 0u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        words = where_ = uvec4(0u);
        return;
    }
    const uint index = min(slot.primitive[vertex % 3u], 2u);
    gl_Position = slot.vertices[index].position;
    words = slot.vertices[index].words;
    where_ = slot.vertices[index].where_;
}
