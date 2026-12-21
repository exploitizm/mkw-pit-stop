/* Game-free constants from glsl/common.py and head.py; regenerate with emit_constants.py. */
#include "constants.h"
const char st_HMMA_FN[] =
"void hmma(uint a0, uint a1, uint a2, uint a3, uint b0, uint b1, uint c0, uint c1, out uint d0, out uint d1) {\n"
"    uint lane = gl_SubgroupInvocationID & 31u, g = lane >> 2, t = lane & 3u;\n"
"    vec2 lo = unpackHalf2x16(c0), hi = unpackHalf2x16(c1);\n"
"    for (uint s = 0u; s < 4u; s++) {\n"
"        uint from = g * 4u + s;\n"
"        vec2 ar0 = unpackHalf2x16(warp_shuffle(a0, from)), ar1 = unpackHalf2x16(warp_shuffle(a1, from));\n"
"        vec2 ar2 = unpackHalf2x16(warp_shuffle(a2, from)), ar3 = unpackHalf2x16(warp_shuffle(a3, from));\n"
"        for (uint j = 0u; j < 2u; j++) {\n"
"            uint col = (2u * t + j) * 4u + s;\n"
"            vec2 bk0 = unpackHalf2x16(warp_shuffle(b0, col)), bk1 = unpackHalf2x16(warp_shuffle(b1, col));\n"
"            lo[j] += dot(ar0, bk0) + dot(ar2, bk1);\n"
"            hi[j] += dot(ar1, bk0) + dot(ar3, bk1);\n"
"        }\n"
"    }\n"
"    d0 = packHalf2x16(lo);\n"
"    d1 = packHalf2x16(hi);\n"
"}";
const char st_LDSM_FN[] =
"uint smem16(uint b) { return (SMEM(b >> 2) >> ((b & 2u) * 8u)) & 0xffffu; }\n"
"uint ldsm(uint a, uint i, bool trans) {\n"
"    uint lane = gl_SubgroupInvocationID & 31u, r = lane >> 2, q = lane & 3u;\n"
"    uint p = warp_shuffle(a, i * 8u + r), c0 = warp_shuffle(a, i * 8u + 2u * q),\n"
"         c1 = warp_shuffle(a, i * 8u + 2u * q + 1u);\n"
"    return trans ? smem16(c0 + 2u * r) | (smem16(c1 + 2u * r) << 16) : SMEM((p >> 2) + q);\n"
"}";
const char st_LOP3_FN[] =
"uint lop3(uint a, uint b, uint c, uint l) {\n"
"    uint r = 0u;\n"
"    if ((l & 1u) != 0u) r |= ~a & ~b & ~c;\n"
"    if ((l & 2u) != 0u) r |= ~a & ~b & c;\n"
"    if ((l & 4u) != 0u) r |= ~a & b & ~c;\n"
"    if ((l & 8u) != 0u) r |= ~a & b & c;\n"
"    if ((l & 16u) != 0u) r |= a & ~b & ~c;\n"
"    if ((l & 32u) != 0u) r |= a & ~b & c;\n"
"    if ((l & 64u) != 0u) r |= a & b & ~c;\n"
"    if ((l & 128u) != 0u) r |= a & b & c;\n"
"    return r;\n"
"}";
const char st_MESH_CS_VS[] =
"#version 460\n"
"layout(location = 0) in vec4 v0;\n"
"layout(location = 1) in vec4 v1;\n"
"layout(location = 2) in vec4 v2;\n"
"layout(location = 3) in vec4 v3;\n"
"layout(location = 4) in vec4 v4;\n"
"layout(location = 5) in vec4 v5;\n"
"layout(location = 6) in vec4 v6;\n"
"layout(location = 7) in vec4 v7;\n"
"layout(location = 8) in vec4 v8;\n"
"layout(location = 9) in vec4 v9;\n"
"layout(location = 10) in vec4 v10;\n"
"layout(location = 11) in vec4 v11;\n"
"layout(location = 12) in vec4 v12;\n"
"layout(location = 13) in vec4 v13;\n"
"layout(location = 14) in vec4 v14;\n"
"layout(location = 15) in vec4 v15;\n"
"layout(location = 16) in vec4 v16;\n"
"layout(location = 0) out vec4 out_attr0;\n"
"layout(location = 1) out vec4 out_attr1;\n"
"layout(location = 2) out vec4 out_attr2;\n"
"layout(location = 3) out vec4 out_attr3;\n"
"layout(location = 4) out vec4 out_attr4;\n"
"layout(location = 5) out vec4 out_attr5;\n"
"layout(location = 6) out vec4 out_attr6;\n"
"layout(location = 7) out vec4 out_attr7;\n"
"layout(location = 8) out vec4 out_attr8;\n"
"layout(location = 9) out vec4 out_attr9;\n"
"layout(location = 10) out vec4 out_attr10;\n"
"layout(location = 11) out vec4 out_attr11;\n"
"layout(location = 12) out vec4 out_attr12;\n"
"layout(location = 13) out vec4 out_attr13;\n"
"layout(location = 14) out vec4 out_attr14;\n"
"layout(location = 15) out vec4 out_attr15;\n"
"void main() {\n"
"    gl_Position = v0;\n"
"    out_attr0 = v1;\n"
"    out_attr1 = v2;\n"
"    out_attr2 = v3;\n"
"    out_attr3 = v4;\n"
"    out_attr4 = v5;\n"
"    out_attr5 = v6;\n"
"    out_attr6 = v7;\n"
"    out_attr7 = v8;\n"
"    out_attr8 = v9;\n"
"    out_attr9 = v10;\n"
"    out_attr10 = v11;\n"
"    out_attr11 = v12;\n"
"    out_attr12 = v13;\n"
"    out_attr13 = v14;\n"
"    out_attr14 = v15;\n"
"    out_attr15 = v16;\n"
"}\n";
const char st_MESH_CS_VS_KEY[] =
"6d6b772d6d6573682d63732d76732d316d6b772d6d6573682d63732d76732d31";
const char st_MESH_MAIN[] =
"void main() {\n"
"    if (gl_LocalInvocationIndex == 0u) mprims = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MV_WORDS; k += 32u) mv[k] = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MESH_PRIMS * 3u; k += 32u) mib[k] = 0u;\n"
"    barrier();\n"
"    sm_main();\n"
"    barrier();\n"
"    uint np = min(mprims, MESH_PRIMS), v = gl_LocalInvocationIndex;\n"
"    SetMeshOutputsEXT(32u, np);\n"
"    gl_MeshVerticesEXT[v].gl_Position = uintBitsToFloat(uvec4(mv[v], mv[32u + v], mv[64u + v], mv[96u + v]));\n"
"    out_attr0[v] = uintBitsToFloat(uvec4(mv[128u + v], mv[160u + v], mv[192u + v], mv[224u + v]));\n"
"    out_attr1[v] = uintBitsToFloat(uvec4(mv[256u + v], mv[288u + v], mv[320u + v], mv[352u + v]));\n"
"    out_attr2[v] = uintBitsToFloat(uvec4(mv[384u + v], mv[416u + v], mv[448u + v], mv[480u + v]));\n"
"    out_attr3[v] = uintBitsToFloat(uvec4(mv[512u + v], mv[544u + v], mv[576u + v], mv[608u + v]));\n"
"    out_attr4[v] = uintBitsToFloat(uvec4(mv[640u + v], mv[672u + v], mv[704u + v], mv[736u + v]));\n"
"    out_attr5[v] = uintBitsToFloat(uvec4(mv[768u + v], mv[800u + v], mv[832u + v], mv[864u + v]));\n"
"    out_attr6[v] = uintBitsToFloat(uvec4(mv[896u + v], mv[928u + v], mv[960u + v], mv[992u + v]));\n"
"    out_attr7[v] = uintBitsToFloat(uvec4(mv[1024u + v], mv[1056u + v], mv[1088u + v], mv[1120u + v]));\n"
"    out_attr8[v] = uintBitsToFloat(uvec4(mv[1152u + v], mv[1184u + v], mv[1216u + v], mv[1248u + v]));\n"
"    out_attr9[v] = uintBitsToFloat(uvec4(mv[1280u + v], mv[1312u + v], mv[1344u + v], mv[1376u + v]));\n"
"    out_attr10[v] = uintBitsToFloat(uvec4(mv[1408u + v], mv[1440u + v], mv[1472u + v], mv[1504u + v]));\n"
"    out_attr11[v] = uintBitsToFloat(uvec4(mv[1536u + v], mv[1568u + v], mv[1600u + v], mv[1632u + v]));\n"
"    out_attr12[v] = uintBitsToFloat(uvec4(mv[1664u + v], mv[1696u + v], mv[1728u + v], mv[1760u + v]));\n"
"    out_attr13[v] = uintBitsToFloat(uvec4(mv[1792u + v], mv[1824u + v], mv[1856u + v], mv[1888u + v]));\n"
"    out_attr14[v] = uintBitsToFloat(uvec4(mv[1920u + v], mv[1952u + v], mv[1984u + v], mv[2016u + v]));\n"
"    out_attr15[v] = uintBitsToFloat(uvec4(mv[2048u + v], mv[2080u + v], mv[2112u + v], mv[2144u + v]));\n"
"    for (uint p = v; p < np; p += 32u) gl_PrimitiveTriangleIndicesEXT[p] = uvec3(mib[3u * p], mib[3u * p + 1u], mib[3u * p + 2u]);\n"
"}\n";
const char st_MESH_MAIN_CS[] =
"void main() {\n"
"    // with a task: the packed workgroup's task and index (runtime/shaders/mesh/mesh_compact.comp), launched only as many\n"
"    // as the tasks asked for\n"
"    uint g = gl_WorkGroupID.x, t = HAS_TASK ? mmap.d[g] >> 5 : 0u, v = gl_LocalInvocationIndex;\n"
"    bool live = true;\n"
"    if (v == 0u) mprims = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MV_WORDS; k += 32u) mv[k] = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MESH_PRIMS * 3u; k += 32u) mib[k] = 0u;\n"
"    if (HAS_TASK) for (uint k = v; k < 1024u; k += 32u) tp[k] = trec.d[t * 1025u + k];\n"
"    barrier();\n"
"    if (live) sm_main();\n"
"    barrier();\n"
"    uint np = live ? min(mprims, MESH_PRIMS) : 0u, vb = (g * 32u + v) * 68u;\n"
"    for (uint k = 0u; k < 68u; k++) mvo.d[vb + k] = mv[k * 32u + v];\n"
"    for (uint p = v; p < MESH_PRIMS; p += 32u)\n"
"        for (uint k = 0u; k < 3u; k++) mto.d[(g * MESH_PRIMS + p) * 3u + k] = g * 32u + (p < np ? mib[3u * p + k] : 0u);\n"
"}\n";
const char st_MESH_OUTPUT_MAIN[] =
"void store_vertex(uint dst, uint v, uint p) {\n"
"    if (v >= @VERTS@u) v = 0u;\n"
"@STORE@\n"
"}\n"
"void main() {\n"
"    uint g = gl_WorkGroupID.x, lane = gl_LocalInvocationIndex;\n"
"    if (lane == 0u) mprims = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MV_WORDS; k += 32u) mv[k] = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MESH_PRIMS * 3u; k += 32u) mib[k] = 0u;\n"
"    if (HAS_TASK) {\n"
"        uint task = mmap.d[g] >> 5u;\n"
"        for (uint k = lane; k < 1024u; k += 32u) tp[k] = trec.d[task * 1025u + k];\n"
"    }\n"
"    barrier();\n"
"    if (lane < @THREADS@u) sm_main();\n"
"    barrier();\n"
"    // The previous host sent zero in the padding word and allocated 32 vertices and 64 triangles.\n"
"    bool current = mp.output_layout == 1u;\n"
"    uint nv = current ? @OUTVERTS@u : 32u, nprim = current ? @PRIMS@u : 64u;\n"
"    uint stride = current ? @STRIDE@u : 68u, np = min(mprims, MESH_PRIMS);\n"
"    @WRITE@\n"
"}\n";
const char st_MESH_WRITE_PRIMITIVE[] =
"for (uint p = lane; p < nprim; p += 32u) {\n"
"        for (uint k = 0u; k < 3u; k++) {\n"
"            uint corner = 3u * p + k, index = 0u;\n"
"            if (p < np && corner < nv) {\n"
"                index = corner;\n"
"                store_vertex((g * nv + corner) * stride, mib[corner], p);\n"
"            }\n"
"            mto.d[g * nprim * 3u + corner] = g * nv + index;\n"
"        }\n"
"    }";
const char st_MESH_WRITE_VERTEX[] =
"for (uint v = lane; v < nv; v += 32u) store_vertex((g * nv + v) * stride, v, 0u);\n"
"    for (uint p = lane; p < nprim; p += 32u)\n"
"        for (uint k = 0u; k < 3u; k++) {\n"
"            uint i = 3u * p + k;\n"
"            mto.d[g * nprim * 3u + i] = g * nv + (p < np && mib[i] < nv ? mib[i] : 0u);\n"
"        }";
const char st_MESH_ZERO[] =
"    for (uint k = gl_LocalInvocationIndex; k < MV_WORDS; k += 32u) mv[k] = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < MESH_PRIMS * 3u; k += 32u) mib[k] = 0u;\n";
const char st_MOVM_FN[] =
"uint movm(uint v) {\n"
"    uint lane = gl_SubgroupInvocationID & 31u, r = lane >> 2, q = lane & 3u, sh = (r & 1u) * 16u;\n"
"    uint lo = warp_shuffle(v, 2u * q * 4u + (r >> 1)), hi = warp_shuffle(v, (2u * q + 1u) * 4u + (r >> 1));\n"
"    return ((lo >> sh) & 0xffffu) | (((hi >> sh) & 0xffffu) << 16);\n"
"}";
const char st_NMINMAX_FN[] =
"spirv_instruction(set = \"GLSL.std.450\", id = 79) float nmin(float a, float b);\n"
"spirv_instruction(set = \"GLSL.std.450\", id = 80) float nmax(float a, float b);\n"
"spirv_instruction(set = \"GLSL.std.450\", id = 81) float nclamp(float x, float lo, float hi);\n"
"spirv_instruction(set = \"GLSL.std.450\", id = 81) vec2 nclamp(vec2 x, vec2 lo, vec2 hi);";
const char st_PRMT_FN[] =
"uint prmt(uint a, uint sel, uint b) {\n"
"    uint r = 0u;\n"
"    for (int k = 0; k < 4; k++) {\n"
"        uint n = (sel >> (4 * k)) & 15u, src = (n & 4u) != 0u ? b : a;\n"
"        uint byte = (src >> (8u * (n & 3u))) & 255u;\n"
"        if ((n & 8u) != 0u) byte = (byte & 128u) != 0u ? 255u : 0u;\n"
"        r |= byte << (8 * k);\n"
"    }\n"
"    return r;\n"
"}";
const char st_SHFL_FN[] =
"uint shfl(uint v, uint src, uint c, uint mode, out bool ok) {\n"
"    uint lane = gl_SubgroupInvocationID & 31u, seg = (c >> 8) & 31u, lo = lane & seg, hi = (c & 31u & ~seg) | lo;\n"
"    uint s;\n"
"    if (mode == 0u) { s = (src & ~seg) | lo; ok = s <= hi; }\n"
"    else if (mode == 1u) { s = lane - src; ok = int(s) >= int(lo); }\n"
"    else if (mode == 2u) { s = lane + src; ok = s <= hi; }\n"
"    else { s = lane ^ src; ok = s <= hi; }\n"
"    uint r = warp_shuffle(v, s & 31u);\n"
"    return ok ? r : v;\n"
"}";
const char st_TASK_MAIN[] =
"void main() {\n"
"    if (gl_LocalInvocationIndex == 0u) task_count = 0u;\n"
"    barrier();\n"
"    sm_main();\n"
"    barrier();\n"
"    EmitMeshTasksEXT(task_count, 1u, 1u);\n"
"}\n";
const char st_TASK_MAIN_CS[] =
"void main() {\n"
"    if (gl_LocalInvocationIndex == 0u) task_count = 0u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < 1024u; k += 32u) tp[k] = 0u;\n"
"    barrier();\n"
"    sm_main();\n"
"    barrier();\n"
"    uint base = gl_WorkGroupID.x * 1025u;\n"
"    for (uint k = gl_LocalInvocationIndex; k < 1024u; k += 32u) trec.d[base + k] = tp[k];\n"
"    if (gl_LocalInvocationIndex == 0u) trec.d[base + 1024u] = min(task_count, 32u);\n"
"}\n";
const char st_WARP_FN[] =
"uint warp_shuffle(uint v, uint lane) {\n"
"    return subgroupShuffle(v, (gl_SubgroupInvocationID & ~31u) | (lane & 31u));\n"
"}\n"
"uvec2 warp_shuffle(uvec2 v, uint lane) {\n"
"    return subgroupShuffle(v, (gl_SubgroupInvocationID & ~31u) | (lane & 31u));\n"
"}\n"
"uint warp_ballot(bool p) {\n"
"    uvec4 votes = subgroupBallot(p);\n"
"    return votes[gl_SubgroupInvocationID >> 5u];\n"
"}\n"
"bool warp_all(bool p) {\n"
"    uint yes = warp_ballot(p), wmask = warp_ballot(true);\n"
"    return yes == wmask;\n"
"}\n"
"bool warp_any(bool p) { return warp_ballot(p) != 0u; }\n"
"bool warp_equal(bool p) {\n"
"    uint yes = warp_ballot(p), wmask = warp_ballot(true);\n"
"    return yes == 0u || yes == wmask;\n"
"}";
const char *const st_lop3_forms[256] = {
"0u",
"((~{a} & ~{b}) & ~{c})",
"(({c} & ~{a}) & ~{b})",
"(~{a} & ~{b})",
"(({b} & ~{a}) & ~{c})",
"(~{a} & ~{c})",
"(({b} ^ {c}) & ~{a})",
"((~{b} | ~{c}) & ~{a})",
"(({b} & {c}) & ~{a})",
"(({b} ^ ~{c}) & ~{a})",
"({c} & ~{a})",
"(({c} | ~{b}) & ~{a})",
"({b} & ~{a})",
"(({b} | ~{c}) & ~{a})",
"(({b} | {c}) & ~{a})",
"~{a}",
"(({a} & ~{b}) & ~{c})",
"(~{b} & ~{c})",
"(({a} ^ {c}) & ~{b})",
"((~{a} | ~{c}) & ~{b})",
"(({a} ^ {b}) & ~{c})",
"((~{a} | ~{b}) & ~{c})",
0,
0,
0,
"((({a} & {b}) | ~{c}) ^ {b})",
"((({a} & {b}) | {c}) ^ {a})",
"((({a} ^ {b}) & {c}) ^ ~{b})",
"((({a} & {c}) | {b}) ^ {a})",
"((({a} ^ {c}) & {b}) ^ ~{c})",
"(({b} | {c}) ^ {a})",
"((~{b} & ~{c}) | ~{a})",
"(({a} & {c}) & ~{b})",
"(({a} ^ ~{c}) & ~{b})",
"({c} & ~{b})",
"(({c} | ~{a}) & ~{b})",
0,
"((({a} & {b}) | ~{c}) ^ {a})",
"((({a} & {b}) | {c}) ^ {b})",
"((({a} ^ {b}) & {c}) ^ ~{a})",
"(({a} ^ {b}) & {c})",
0,
"((~{a} | ~{b}) & {c})",
0,
"((({a} & ~{c}) | {b}) ^ {a})",
"(({b} | ~{c}) ^ {a})",
"((({a} ^ {c}) | {b}) ^ {a})",
"(({c} & ~{b}) | ~{a})",
"({a} & ~{b})",
"(({a} | ~{c}) & ~{b})",
"(({a} | {c}) & ~{b})",
"~{b}",
"((({a} | ~{c}) & {b}) ^ {a})",
"((({b} ^ {c}) & {a}) ^ ~{c})",
"(({a} | {c}) ^ {b})",
"((~{a} & ~{c}) | ~{b})",
"((({a} | {c}) & {b}) ^ {a})",
"(({a} | ~{c}) ^ {b})",
"((({b} ^ {c}) | {a}) ^ {b})",
"(({c} & ~{a}) | ~{b})",
"({a} ^ {b})",
"((({a} | {c}) & ~{b}) ^ ~{a})",
"((({a} | ~{c}) & ~{b}) ^ ~{a})",
"(~{a} | ~{b})",
"(({a} & {b}) & ~{c})",
"(({a} ^ ~{b}) & ~{c})",
0,
"((({a} & {c}) | ~{b}) ^ {a})",
"({b} & ~{c})",
"(({b} | ~{a}) & ~{c})",
"((({a} & {c}) | {b}) ^ {c})",
"((({a} ^ {c}) & {b}) ^ ~{a})",
"(({a} ^ {c}) & {b})",
0,
"((({a} & ~{b}) | {c}) ^ {a})",
"(({b} & ~{c}) ^ ~{a})",
"((~{a} | ~{c}) & {b})",
0,
"((({a} ^ {b}) | {c}) ^ {a})",
"(({b} & ~{c}) | ~{a})",
"({a} & ~{c})",
"(({a} | ~{b}) & ~{c})",
"((({a} | ~{b}) & {c}) ^ {a})",
"((({b} ^ {c}) & {a}) ^ ~{b})",
"(({a} | {b}) & ~{c})",
"~{c}",
"(({a} | {b}) ^ {c})",
"((~{a} & ~{b}) | ~{c})",
"((({a} | {b}) & {c}) ^ {a})",
"(({a} | ~{b}) ^ {c})",
"({a} ^ {c})",
"((({a} | {b}) & ~{c}) ^ ~{a})",
"((({b} ^ {c}) | {a}) ^ {c})",
"(({b} & ~{a}) | ~{c})",
"((({a} | ~{b}) & ~{c}) ^ ~{a})",
"(~{a} | ~{c})",
"(({b} ^ {c}) & {a})",
0,
"((({a} | {c}) & {b}) ^ {c})",
"(({a} & ~{c}) ^ ~{b})",
"((({a} | {b}) & {c}) ^ {b})",
"(({a} & ~{b}) ^ ~{c})",
"({b} ^ {c})",
"((({a} | {b}) & ~{c}) ^ ~{b})",
0,
"(({a} ^ {b}) ^ ~{c})",
"(({a} & {b}) ^ {c})",
0,
"(({a} & {c}) ^ {b})",
0,
"((({a} | ~{b}) & {c}) ^ {b})",
"(({b} ^ {c}) | ~{a})",
"((~{b} | ~{c}) & {a})",
0,
"((({a} ^ {b}) | {c}) ^ {b})",
"(({a} & ~{c}) | ~{b})",
"((({a} ^ {c}) | {b}) ^ {c})",
"(({a} & ~{b}) | ~{c})",
"((({a} & ~{b}) | {c}) ^ {b})",
"(~{b} | ~{c})",
"(({b} & {c}) ^ {a})",
0,
"((({a} & ~{b}) | ~{c}) ^ ~{a})",
"(({a} ^ {c}) | ~{b})",
"((({a} & ~{c}) | ~{b}) ^ ~{a})",
"(({a} ^ {b}) | ~{c})",
0,
"((~{a} | ~{b}) | ~{c})",
"(({a} & {b}) & {c})",
0,
"(({a} ^ ~{b}) & {c})",
"((({a} & ~{c}) | ~{b}) ^ {a})",
"(({a} ^ ~{c}) & {b})",
"((({a} & ~{b}) | ~{c}) ^ {a})",
0,
"(({b} & {c}) ^ ~{a})",
"({b} & {c})",
"((({a} & ~{b}) | {c}) ^ ~{b})",
"(({b} | ~{a}) & {c})",
"((({a} ^ {c}) | {b}) ^ ~{c})",
"(({c} | ~{a}) & {b})",
"((({a} ^ {b}) | {c}) ^ ~{b})",
0,
"(({b} & {c}) | ~{a})",
"(({b} ^ ~{c}) & {a})",
"((({a} | ~{b}) & {c}) ^ ~{b})",
0,
"(({a} & {c}) ^ ~{b})",
0,
"(({a} & {b}) ^ ~{c})",
"(({a} ^ {b}) ^ {c})",
0,
"((({a} | {b}) & ~{c}) ^ {b})",
"({b} ^ ~{c})",
"(({a} & ~{b}) ^ {c})",
"((({a} | {b}) & {c}) ^ ~{b})",
"(({a} & ~{c}) ^ {b})",
"((({a} | {c}) & {b}) ^ ~{c})",
0,
"(({b} ^ ~{c}) | ~{a})",
"({a} & {c})",
"((({a} | ~{b}) & ~{c}) ^ {a})",
"(({a} | ~{b}) & {c})",
"((({b} ^ {c}) | {a}) ^ ~{c})",
"((({a} | {b}) & ~{c}) ^ {a})",
"({a} ^ ~{c})",
"(({a} | ~{b}) ^ ~{c})",
"((({a} | {b}) & {c}) ^ ~{a})",
"(({a} | {b}) & {c})",
"(({a} | {b}) ^ ~{c})",
"{c}",
"((~{a} & ~{b}) | {c})",
"((({b} ^ {c}) & {a}) ^ {b})",
"((({a} | ~{b}) & {c}) ^ ~{a})",
"(({b} & ~{a}) | {c})",
"({c} | ~{a})",
"(({c} | ~{b}) & {a})",
"((({a} ^ {b}) | {c}) ^ ~{a})",
0,
"(({a} & {c}) | ~{b})",
"(({b} & ~{c}) ^ {a})",
"((({a} & ~{b}) | {c}) ^ ~{a})",
0,
"(({a} ^ ~{c}) | ~{b})",
"((({a} ^ {c}) & {b}) ^ {a})",
"((({a} & {c}) | {b}) ^ ~{c})",
"(({a} & ~{b}) | {c})",
"({c} | ~{b})",
"((({a} & {c}) | ~{b}) ^ ~{a})",
0,
"(({a} ^ {b}) | {c})",
"(({c} | ~{a}) | ~{b})",
"({a} & {b})",
"((({a} | ~{c}) & ~{b}) ^ {a})",
"((({a} | {c}) & ~{b}) ^ {a})",
"({a} ^ ~{b})",
"(({a} | ~{c}) & {b})",
"((({b} ^ {c}) | {a}) ^ ~{b})",
"(({a} | ~{c}) ^ ~{b})",
"((({a} | {c}) & {b}) ^ ~{a})",
"(({a} | {c}) & {b})",
"(({a} | {c}) ^ ~{b})",
"((({b} ^ {c}) & {a}) ^ {c})",
"((({a} | ~{c}) & {b}) ^ ~{a})",
"{b}",
"((~{a} & ~{c}) | {b})",
"(({c} & ~{a}) | {b})",
"({b} | ~{a})",
"(({b} | ~{c}) & {a})",
"((({a} ^ {c}) | {b}) ^ ~{a})",
"(({b} | ~{c}) ^ ~{a})",
"((({a} & ~{c}) | {b}) ^ ~{a})",
0,
"(({a} & {b}) | ~{c})",
0,
"(({a} ^ ~{b}) | ~{c})",
"((({a} ^ {b}) & {c}) ^ {a})",
"((({a} & {b}) | {c}) ^ ~{b})",
"((({a} & {b}) | ~{c}) ^ ~{a})",
0,
"(({a} & ~{c}) | {b})",
"({b} | ~{c})",
"(({a} ^ {c}) | {b})",
"(({b} | ~{a}) | ~{c})",
"(({b} | {c}) & {a})",
"(({b} | {c}) ^ ~{a})",
"((({a} ^ {c}) & {b}) ^ {c})",
"((({a} & {c}) | {b}) ^ ~{a})",
"((({a} ^ {b}) & {c}) ^ {b})",
"((({a} & {b}) | {c}) ^ ~{a})",
"((({a} & {b}) | ~{c}) ^ ~{b})",
0,
0,
0,
"(({a} & {b}) | {c})",
"(({a} ^ ~{b}) | {c})",
"(({a} & {c}) | {b})",
"(({a} ^ ~{c}) | {b})",
"({b} | {c})",
"(({b} | {c}) | ~{a})",
"{a}",
"((~{b} & ~{c}) | {a})",
"(({c} & ~{b}) | {a})",
"({a} | ~{b})",
"(({b} & ~{c}) | {a})",
"({a} | ~{c})",
"(({b} ^ {c}) | {a})",
"(({a} | ~{b}) | ~{c})",
"(({b} & {c}) | {a})",
"(({b} ^ ~{c}) | {a})",
"({a} | {c})",
"(({a} | {c}) | ~{b})",
"({a} | {b})",
"(({a} | {b}) | ~{c})",
"(({a} | {b}) | {c})",
"0xffffffffu",
};
