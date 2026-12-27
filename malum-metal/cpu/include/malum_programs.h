#pragma once
/* CPU-only build (../build_cpu_plugin.py): no V3D programs. The full build generates this file (shaders/link.py). */
static const uint64_t malum_code[1];
static const MalumUpload malum_uploads[1];
static const MalumUniform malum_bindings[1];
enum {
    MALUM_QUAD_SOLID,
    MALUM_QUAD_BGRA,
    MALUM_QUAD_HALF,
    MALUM_QUAD_XR,
    MALUM_QUAD_MASK,
    MALUM_MESH_SAMPLER,
    MALUM_MESH_LIT,
    MALUM_MESH_TEXTURE,
    MALUM_PIPELINE_COUNT
};
static const MalumPipeline malum_pipelines[MALUM_PIPELINE_COUNT];
static const MalumProgram malum_cs_saxpy_f32;
static const MalumProgram malum_cs_fill_u32;
