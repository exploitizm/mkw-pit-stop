/* glsl/head.py: declarations and reflection are emitted only after all instruction effects are known. */
#include "builder.h"
#include "constants.h"
static void insert(StBuilder *b, StLines *v, size_t at, const char *s) {
    st_line(b->c, v, "");
    memmove(v->v + at + 1, v->v + at, (v->n - at - 1) * sizeof(*v->v));
    v->v[at] = (char *)s;
}
static const char *interp(StBuilder *b, int attr) {
    if (!EQ(b->stage, "ps") || !b->p->has_sph)
        return "";
    unsigned byte = (b->p->sph[6 + (attr >> 2)] >> ((attr & 3) * 8)) & 255;
    unsigned modes = 0;
    for (int k = 0; k < 4; k++) {
        unsigned t = (byte >> (k * 2)) & 3;
        if (t)
            modes |= 1u << t;
    }
    return modes == 2 ? "flat " : modes == 8 ? "noperspective " : "";
}
static int sampler_type(StBuilder *b, const char *s) {
    int code = 0;
    const char *p = s;
    if (!strncmp(p, "sampler", 7))
        p += 7;
    if (*p == 'u')
        p++;
    if (!strncmp(p, "image", 5))
        p += 5;
    const char *plain = st_replace(b->c, p, "Shadow", "");
    plain = st_replace(b->c, plain, "Array", "");
    plain = st_replace(b->c, plain, "MS", "");
    code = EQ(plain, "1D") ? 1 : EQ(plain, "2D") ? 3 : EQ(plain, "3D") ? 4 : EQ(plain, "Cube") ? 5 : 0;
    if (!code)
        st_fail(b->c, "unknown sampler %s", s);
    return code | (strstr(p, "Array") ? 256 : 0) | (strstr(p, "MS") ? 512 : 0) | (strstr(p, "Shadow") ? 1024 : 0);
}
static char *array_json(StBuilder *b, StLines *values) { return F("[%s]", st_join(b->c, values, ",")); }
StLines st_declarations(StBuilder *b) {
    StLines head = {0};
    st_line(b->c, &head, "#version 460");
    st_line(b->c, &head, "#extension GL_ARB_gpu_shader_int64 : require");
    st_line(b->c, &head, F("#define LOOP_CAP %s", EQ(b->stage, "cs") ? "0x10000u" : "0x1000u"));
    if (b->uses_subgroup) {
        st_line(b->c, &head, "#extension GL_KHR_shader_subgroup_basic : require");
        st_line(b->c, &head, "#extension GL_KHR_shader_subgroup_ballot : require");
        st_line(b->c, &head, "#extension GL_KHR_shader_subgroup_vote : require");
        st_line(b->c, &head, "#extension GL_KHR_shader_subgroup_shuffle : require");
        if (b->uses_arith)
            st_line(b->c, &head, "#extension GL_KHR_shader_subgroup_arithmetic : require");
        st_line(b->c, &head, st_WARP_FN);
    }
    if (EQ(b->stage, "cs"))
        st_line(b->c, &head,
                F("layout(local_size_x = %u, local_size_y = %u, local_size_z = %u) in;", b->p->shape[0], b->p->shape[1],
                  b->p->shape[2]));
    if (b->uses_shared) {
        unsigned words = EQ(b->stage, "cs") && b->p->shape[3] ? (b->p->shape[3] + 3) / 4 : 16384;
        st_line(b->c, &head, F("const uint SMEM_WORDS = %uu;", words));
        st_line(b->c, &head, "shared uint smem[SMEM_WORDS];");
        if (words > 8192) {
            st_line(b->c, &head, "const uint SMEM_WRAP = 0x7ffe5a3bu;");
            st_line(b->c, &head, "#define SMEM(i) smem[(i) % SMEM_WRAP]");
        } else
            st_line(b->c, &head, "#define SMEM(i) smem[i]");
        if (b->uses_ldsm)
            st_line(b->c, &head, st_LDSM_FN);
    }
    if (b->uses_hmma)
        st_line(b->c, &head, st_HMMA_FN);
    if (b->uses_movm)
        st_line(b->c, &head, st_MOVM_FN);
    if (b->lmem_bytes) {
        unsigned bytes = b->p->has_sph ? b->p->sph[1] & 0xffffff : 0;
        if (bytes < (unsigned)b->lmem_bytes)
            bytes = (unsigned)b->lmem_bytes;
        st_line(b->c, &head, F("const uint LMEM_WORDS = %uu;", (bytes + 3) / 4));
        st_line(b->c, &head, "uint lmem[LMEM_WORDS];");
    }
    if (b->uses_lop3)
        st_line(b->c, &head, st_LOP3_FN);
    if (b->uses_shfl)
        st_line(b->c, &head, st_SHFL_FN);
    if (b->uses_prmt)
        st_line(b->c, &head, st_PRMT_FN);
    if (b->uses_nminmax) {
        insert(b, &head, 2, "#extension GL_EXT_spirv_intrinsics : require");
        st_line(b->c, &head, st_NMINMAX_FN);
    }
    if (b->images.n)
        insert(b, &head, 2, "#extension GL_EXT_shader_image_load_formatted : require");
    if (b->uses_shadow_lod)
        insert(b, &head, 2, "#extension GL_EXT_texture_shadow_lod : require");
    if (b->uses_demote)
        insert(b, &head, 2, "#extension GL_EXT_demote_to_helper_invocation : require");
    for (int a = 0; a < 64; a++)
        if (b->in_attrs[a])
            st_line(b->c, &head, F("layout(location = %d) %sin vec4 in_attr%d;", a, interp(b, a), a));
    for (int a = 0; a < 64; a++)
        if (b->out_attrs[a])
            st_line(b->c, &head,
                    F("layout(location = %d) out vec4 %s%d;", a, EQ(b->stage, "ps") ? "out_color" : "out_attr", a));
    if (!EQ(b->stage, "ps")) {
        if (b->clip)
            st_line(b->c, &head, F("out float gl_ClipDistance[%d];", b->clip));
        if (EQ(b->stage, "vs") && !(b->task || b->mesh))
            st_line(b->c, &head,
                    "layout(std140, binding = 0) uniform Support { vec4 pad[87]; float point_size; } support;");
    }
    StLines cbufs = {0}, sbufs = {0}, textures = {0}, images = {0}, spec = {0};
    int nb = 1;
    for (int n = 0; n < 32; n++)
        if (b->cbufs[n]) {
            st_line(b->c, &head, F("layout(std140, binding = %d) uniform CB%d { uvec4 d[4096]; } cb%d;", nb, n, n));
            st_line(b->c, &cbufs, F("{\"binding\":%d,\"slot\":%d}", nb++, n));
            if (b->cbufs_w[n]) {
                st_line(b->c, &head,
                        F("layout(std430, binding = %d) readonly buffer CB%dW { uint w[]; } cb%dw;", nb, n, n));
                st_line(b->c, &head,
                        F("uint cb%dw_at(uint i) { return i < uint(cb%dw.w.length()) ? cb%dw.w[i] : 0u; }", n, n, n));
                st_line(b->c, &cbufs, F("{\"binding\":%d,\"slot\":%d,\"flags\":2}", nb++, n));
            }
        }
    StMap ss = st_map_sorted(b, &b->ssbos);
    for (size_t k = 0; k < ss.n; k++) {
        int o = ss.v[k].a;
        st_line(b->c, &head, F("layout(std430, binding = %d) buffer SB%x { uint d[]; } sb%x;", nb, o, o));
        st_line(b->c, &sbufs,
                F("{\"binding\":%d,\"slot\":%zu,\"cb_slot\":0,\"cb_offset\":%d,\"flags\":%d}", nb++, k, o / 4,
                  st_map_find(&b->ssbos_written, o, 0) ? 1 : 0));
    }
    StMap ts = st_map_sorted(b, &b->textures);
    for (size_t k = 0; k < ts.n; k++) {
        StEntry e = ts.v[k];
        st_line(b->c, &head, F("layout(binding = %d) uniform %s t%d_%d;", nb, e.text, e.a, e.b));
        st_line(b->c, &textures,
                F("{\"binding\":%d,\"type\":%d,\"format\":\"Unknown\",\"cbuf_slot\":%d,\"handle\":%d,\"array\":1,"
                  "\"separate\":false,\"flags\":0}",
                  nb++, sampler_type(b, e.text), e.a, e.b));
    }
    StMap is = st_map_sorted(b, &b->images);
    for (size_t k = 0; k < is.n; k++) {
        StEntry e = is.v[k];
        int integer = !strncmp(e.text, "uimage", 6);
        st_line(b->c, &head,
                F("layout(%sbinding = %d) uniform %s i%d_%d;", integer ? "r32ui, " : "", nb, e.text, e.a, e.b));
        st_line(b->c, &images,
                F("{\"binding\":%d,\"type\":%d,\"format\":\"%s\",\"cbuf_slot\":%d,\"handle\":%d,\"array\":1,"
                  "\"separate\":false,\"flags\":4}",
                  nb++, sampler_type(b, e.text), integer ? "R32Uint" : "Unknown", e.a, e.b));
    }
    StMap qs = st_map_sorted(b, &b->txq_tex);
    for (size_t k = 0; k < qs.n; k++) {
        StEntry e = qs.v[k];
        StEntry *texture = st_map_find(&b->textures, e.a, e.b);
        const char *kind = st_replace(b->c, texture->text, "Shadow", "");
        int n = EQ(kind, "sampler1D") ? 1
                : EQ(kind, "sampler3D") || EQ(kind, "sampler2DArray") || EQ(kind, "samplerCubeArray") ||
                        EQ(kind, "sampler2DMSArray")
                    ? 3
                    : 2,
            ms = strstr(kind, "MS") != NULL;
        const char *sz = ms ? F("textureSize(t%d_%d)", e.a, e.b) : F("textureSize(t%d_%d, l)", e.a, e.b);
        const char *v = n == 3 ? sz : n == 2 ? F("ivec3(%s, 1)", sz) : F("ivec3(%s, 1, 1)", sz);
        st_line(b->c, &head, F("ivec3 txqsz_%d_%d(int l) { return %s; }", e.a, e.b, v));
        if (st_map_find(&b->txq_levels, e.a, e.b))
            st_line(
                b->c, &head,
                F("int txqlv_%d_%d() { return %s; }", e.a, e.b, ms ? "1" : F("textureQueryLevels(t%d_%d)", e.a, e.b)));
    }
    /* head.py:150 deliberately uses insertion order for spec declarations and allocated identifiers. */
    for (size_t k = 0; k < b->spec.n; k++) {
        StEntry e = b->spec.v[k];
        st_line(b->c, &head, F("layout(constant_id = %d) const bool SCU%d = false;", e.number * 2, e.number));
        st_line(b->c, &head, F("layout(constant_id = %d) const uint SCV%d = 0u;", e.number * 2 + 1, e.number));
        st_line(b->c, &spec, F("[%d,%d]", e.a, e.b));
    }
    b->reflection = F("{\"stage\":\"%s\",\"cbufs\":%s,\"sbufs\":%s,\"textures\":%s,\"images\":%s,\"spec\":%s}",
                      b->task   ? "task"
                      : b->mesh ? "mesh"
                                : b->stage,
                      array_json(b, &cbufs), array_json(b, &sbufs), array_json(b, &textures), array_json(b, &images),
                      array_json(b, &spec));
    return head;
}
static void buffers(StBuilder *b, StLines *v) {
    static const char *const lines[] = {
        "#extension GL_EXT_buffer_reference : require",
        "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require",
        "layout(buffer_reference, std430, buffer_reference_align = 4) buffer U32s { uint d[]; };",
        "layout(push_constant) uniform MeshPass { U32s trec, mvo, mto, map; uint has_task, output_layout; } mp;",
        "#define trec mp.trec",
        "#define mvo mp.mvo",
        "#define mto mp.mto",
        "#define mmap mp.map"};
    for (size_t k = 0; k < sizeof(lines) / sizeof(*lines); k++)
        st_line(b->c, v, lines[k]);
}
/* head.py mesh_output_cs: the ISBE output attributes in tiles of 32 (Mesa NVK ISBE layout), the per-primitive
 * components of the passthrough GS header after all vertex tiles. */
static uint32_t word_at(const unsigned char *p, size_t at) {
    return p[at] | (uint32_t)p[at + 1] << 8 | (uint32_t)p[at + 2] << 16 | (uint32_t)p[at + 3] << 24;
}
static int mask_bit(const uint32_t *m, unsigned k) { return m[k / 32] >> (k % 32) & 1; }
static unsigned mask_count(const uint32_t *m, unsigned below) {
    unsigned n = 0;
    for (unsigned k = 0; k < below; k++)
        n += (unsigned)mask_bit(m, k);
    return n;
}
int st_mesh_output(StBuilder *b, const Sm86Input *in, StMeshOutput *out) {
    const unsigned char *ctl = in->control, *gs = in->primitive_header;
    if (in->control_size < 0x68 || ctl[0x56] != 7 || !b->p->has_sph)
        return 0;
    int per_primitive = word_at(ctl, 0x64) != 0;
    if (per_primitive && !in->primitive_header_size)
        return 0; /* an older extraction without the header keeps the legacy wrapper (extract.py mesh_control) */
    unsigned threads = ctl[0x58] | ctl[0x59] << 8, verts = ctl[0x60] | ctl[0x61] << 8,
             prims = ctl[0x62] | ctl[0x63] << 8;
    if (threads < 1 || threads > 32 || verts < 1 || verts > 256 || prims < 1 || prims > 256 || ctl[0x5f] != 3)
        st_fail(b->c, "mesh output shape %u/%u/%u, topology %u", threads, verts, prims, ctl[0x5f]);
    if (per_primitive && in->primitive_header_size < 80)
        st_fail(b->c, "missing per-primitive mesh header; extract the shader archive again");
    uint32_t vm[5], pm[5] = {0};
    unsigned top = 0;
    int any_pm = 0;
    for (unsigned k = 0; k < 5; k++) {
        vm[k] = b->p->sph[13 + k];
        if (in->primitive_header_size >= 80)
            pm[k] = word_at(gs, 52 + 4 * k);
        any_pm |= pm[k] != 0;
    }
    for (unsigned k = 0; k < 160; k++)
        if (mask_bit(vm, k) || mask_bit(pm, k))
            top = k + 1;
    if ((vm[0] >> 12 & 15) != 15 || top > 16 + 4 * 16)
        st_fail(b->c, "mesh output outside position and supported generics");
    unsigned vn = mask_count(vm, 160), pn = mask_count(pm, 160), vwords = (verts + 31) / 32 * 32 * vn;
    out->stride = (top - 12 + 3) / 4 * 4;
    out->words = vwords + (prims + 31) / 32 * 32 * pn;
    out->vertices = any_pm ? 3 * prims : verts;
    out->primitives = prims;
    StLines stores = {0};
    for (unsigned k = 0; k < out->stride; k++) {
        int p = mask_bit(pm, 12 + k);
        const uint32_t *mask = p ? pm : vm;
        const char *idx = p ? "p" : "v", *value = "0u";
        if (mask_bit(mask, 12 + k))
            value = F("mv[%uu + (%s >> 5u) * %uu + (%s & 31u)]", (p ? vwords : 0) + 32 * mask_count(mask, 12 + k), idx,
                      32 * (p ? pn : vn), idx);
        st_line(b->c, &stores, F("    mvo.d[dst + %uu] = %s;", k, value));
    }
    const char *write = any_pm ? st_MESH_WRITE_PRIMITIVE : st_MESH_WRITE_VERTEX, *tail = st_MESH_OUTPUT_MAIN;
    const struct {
        const char *name, *value;
    } fill[] = {{"@STORE@", st_join(b->c, &stores, "\n")}, {"@WRITE@", write},
                {"@VERTS@", F("%u", verts)},               {"@THREADS@", F("%u", threads)},
                {"@OUTVERTS@", F("%u", out->vertices)},    {"@PRIMS@", F("%u", prims)},
                {"@STRIDE@", F("%u", out->stride)}};
    for (size_t k = 0; k < sizeof(fill) / sizeof(*fill); k++)
        tail = st_replace(b->c, tail, fill[k].name, fill[k].value);
    out->tail = tail;
    return 1;
}
StLines st_wrap_head(StBuilder *b, StLines head, int compute, const StMeshOutput *mesh) {
    StLines out = {0};
    for (size_t k = 0; k < head.n; k++) {
        st_line(b->c, &out, head.v[k]);
        if (k == 0 && !compute)
            st_line(b->c, &out, "#extension GL_EXT_mesh_shader : require");
    }
    st_line(b->c, &out, "layout(local_size_x = 32) in;");
    if (b->task) {
        st_line(b->c, &out, compute ? "shared uint tp[1024];" : "taskPayloadSharedEXT uint tp[1024];");
        st_line(b->c, &out, "shared uint task_count;");
        st_line(b->c, &out, "#define WG_INDEX gl_WorkGroupID.x");
        if (compute)
            buffers(b, &out);
    } else if (compute) {
        st_line(b->c, &out, F("const uint MESH_PRIMS = %uu;", mesh ? mesh->primitives : 64u));
        st_line(b->c, &out, F("const uint MV_WORDS = %uu;", mesh ? mesh->words : 2176u));
        st_line(b->c, &out, "#define HAS_TASK (mp.has_task != 0u)");
        st_line(b->c, &out, "#define WG_INDEX (HAS_TASK ? mmap.d[gl_WorkGroupID.x] & 31u : gl_WorkGroupID.x)");
        st_line(b->c, &out, "shared uint tp[1024];");
        st_line(b->c, &out, "shared uint mv[MV_WORDS];");
        st_line(b->c, &out, "shared uint mib[MESH_PRIMS * 3u];");
        st_line(b->c, &out, "shared uint mprims;");
        buffers(b, &out);
    } else {
        st_line(b->c, &out, "layout(triangles, max_vertices = 32, max_primitives = 64) out;");
        st_line(b->c, &out, "#define WG_INDEX gl_WorkGroupID.x");
        st_line(b->c, &out, "const uint MESH_PRIMS = 64u;");
        st_line(b->c, &out, "const uint MV_WORDS = 2176u;");
        st_line(b->c, &out, "taskPayloadSharedEXT uint tp[1024];");
        st_line(b->c, &out, "shared uint mv[MV_WORDS];");
        st_line(b->c, &out, "shared uint mib[MESH_PRIMS * 3u];");
        st_line(b->c, &out, "shared uint mprims;");
    }
    StLines filtered = {0};
    for (size_t k = 0; k < out.n; k++)
        if (strncmp(out.v[k], "layout(location", 15) && !strstr(out.v[k], "gl_ClipDistance"))
            st_line(b->c, &filtered, out.v[k]);
    /* core.py gives task precedence when both task and mesh flags are set. */
    if (b->mesh && !b->task && !compute)
        for (int g = 0; g < 16; g++)
            st_line(b->c, &filtered, F("layout(location = %d) out vec4 out_attr%d[];", g, g));
    return filtered;
}
const char *st_json_add(StBuilder *b, const char *json, const char *key, const char *value) {
    size_t n = strlen(json);
    return F("%.*s,\"%s\":%s}", (int)n - 1, json, key, value);
}
