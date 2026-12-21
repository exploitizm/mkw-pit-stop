/* GLSL generation state belongs to one translation call. */
#ifndef SM86_NATIVE_BUILDER_H
#define SM86_NATIVE_BUILDER_H
#include "flow.h"
#include "program.h"
#include "translate.h"
#include <string.h>
typedef struct {
    int a, b;
    const char *text;
    int number;
} StEntry;
typedef struct {
    StEntry *v;
    size_t n, capacity;
} StMap;
typedef struct {
    int kind;
    const char *text;
} StFold;
typedef struct {
    StContext *c;
    const StProgram *p;
    const char *stage;
    unsigned char regs[512], uregs[128], cbufs[32], cbufs_w[32], in_attrs[64], out_attrs[64], fold_new[512];
    StFold fold[512];
    int ur_ssbo[128], ur_derived[128], reg_ssbo[512];
    StMap textures, images, txq_tex, txq_levels, txq_guess, ssbos, ssbos_written, spec;
    unsigned uses_lop3 : 1, uses_subgroup : 1, uses_shfl : 1, uses_shared : 1, uses_prmt : 1, uses_arith : 1,
        uses_nminmax : 1;
    unsigned uses_shadow_lod : 1, uses_demote : 1, task : 1, mesh : 1, zombie : 1, predicated : 1, uses_ldsm : 1,
        uses_hmma : 1, uses_movm : 1;
    unsigned gsearch_load : 1, gsearch_store : 1, ipa_dyn : 1, specialize : 1;
    int lmem_bytes, clip;
    const char *reflection;
} StBuilder;
typedef struct {
    int at, start, ret;
} StCall;
typedef struct {
    StCall *v;
    size_t n;
} StCalls;
int st_pc_index(const StProgram *, int64_t);
void st_inline_single(StContext *, StProgram *);
StCalls st_calls(StBuilder *);
int st_returns(StBuilder *, const StLines *, StCalls);
void st_splice(StBuilder *, StFlow *, StCalls);
void st_mark_modes(StBuilder *);
void st_clear_writes(StBuilder *, const char *);
void st_builder_init(StBuilder *, StContext *, const StProgram *);
StEntry *st_map_find(StMap *, int, int);
StEntry *st_map_set(StContext *, StMap *, int, int, const char *, int);
void st_map_delete(StMap *, int, int);
char *st_join(StContext *, const StLines *, const char *);
char *st_replace(StContext *, const char *, const char *, const char *);
const char *st_reg(StBuilder *, long long);
const char *st_pred(StBuilder *, long long, long long, int);
const char *st_const(StBuilder *, int, int, int);
const char *st_src(StBuilder *, const StInsn *, char);
const char *st_src_hi(StBuilder *, const StInsn *, char);
const char *st_operand(StBuilder *, const StInsn *, char);
const char *st_src_f(StBuilder *, const StInsn *, char);
const char *st_src_cmp(StBuilder *, const StInsn *, char);
const char *st_neg_u(StBuilder *, const StInsn *, char);
const char *st_dst(StBuilder *, const StInsn *, const char *);
const char *st_dst_f(StBuilder *, const StInsn *, const char *);
const char *st_multi_load(StBuilder *, const int *, const char **, size_t);
const char *st_fcmp(StBuilder *, const char *, const char *, const char *);
const char *st_alu(StBuilder *, const StInsn *);
StLines st_first_store(StBuilder *, StLines, int *);
const char *st_int_hints(StBuilder *, const char *, const char *);
StLines st_declarations(StBuilder *);
/* A mesh program's declared outputs as the compute wrapper stores them (head.py mesh_output_cs). */
typedef struct {
    unsigned words, vertices, primitives, stride; /* mv's words; records, triangles and words a record of a group */
    const char *tail;
} StMeshOutput;
int st_mesh_output(StBuilder *, const Sm86Input *, StMeshOutput *); /* 0: no layout, the 32/64 wrapper */
StLines st_wrap_head(StBuilder *, StLines, int, const StMeshOutput *);
const char *st_json_add(StBuilder *, const char *, const char *, const char *);
const char *st_texture(StBuilder *, const StInsn *);
const char *st_thread(StBuilder *, const StInsn *);
const char *st_memory(StBuilder *, const StInsn *);
void st_track_ssbo(StBuilder *, const StInsn *);
int st_global_addr(StBuilder *, const StInsn *, int *, const char **);
StMap st_map_sorted(StBuilder *, const StMap *);
StLines st_memory_functions(StBuilder *);
const char *st_insn(StBuilder *, const StInsn *);
#define EQ(a, b) (!strcmp((a), (b)))
#define F(...) st_fmt(b->c, __VA_ARGS__)
#define V(name) ((long long)st_v(b->c, i, (name)))
#define D(name, def) ((long long)st_vd(i, (name), (def)))
#define S(name) st_sym(b->c, i, (name))
#define H(name) (st_field(i, (name)) != NULL)
#endif
