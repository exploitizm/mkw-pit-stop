/* core.translate and the text/reflection part of tools/shaders/translate.py.
 * The Python reference remains unchanged. Instruction pcs retain their identity through inlining.
 */
#include "translate.h"
#include "builder.h"
#include "constants.h"
#include <stdio.h>
#include <stdlib.h>
static char *copy(const char *s) {
    if (!s)
        return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}
void sm86_output_free(Sm86Output *r) {
    free(r->glsl);
    free(r->reflection);
    free(r->compute_glsl);
    free(r->error);
    memset(r, 0, sizeof(*r));
}
const char *sm86_mesh_vertex_source(void) { return st_MESH_CS_VS; }
const char *sm86_mesh_vertex_key(void) { return st_MESH_CS_VS_KEY; }
static const char *guard(StBuilder *b, const StInsn *i, int uniform) {
    const char *p = uniform ? "UPg" : "Pg";
    return st_pred(b, V(p), V(F("%s@not", p)), uniform);
}
static int zombie_skip(const char *op) {
    return EQ(op, "STG") || EQ(op, "STS") || EQ(op, "ATOMG") || EQ(op, "ATOMS") || EQ(op, "ATOM") || EQ(op, "RED") ||
           EQ(op, "SUST") || EQ(op, "SURED") || EQ(op, "SUATOM");
}
static int lookup(const int *index, size_t n, int64_t pc) {
    return pc >= 0 && !(pc & 15) && (uint64_t)pc / 16 < n ? index[(size_t)pc / 16] : -1;
}
static void target(unsigned char *targets, size_t n, int64_t pc) {
    if (pc >= 0 && !(pc & 15) && (uint64_t)pc / 16 < n)
        targets[(size_t)pc / 16] = 1;
}
static void brx_targets(StBuilder *b, unsigned char *targets, const int *index, size_t n, const void *constants,
                        size_t cn) {
    const StProgram *p = b->p;
    unsigned char *found = st_alloc(b->c, n);
    int any = 0;
    for (size_t k = 0; k < p->count; k++) {
        const StInsn *i = &p->insns[k];
        if (!EQ(i->op, "BRX") && !EQ(i->op, "BRXU"))
            continue;
        int ra = (int)V(EQ(i->op, "BRXU") ? "URa" : "Ra");
        int64_t off = st_sv(b->c, i, EQ(i->op, "BRXU") ? "UR_offset" : "Ra_offset");
        const StInsn *src = NULL;
        if (EQ(i->op, "BRX"))
            for (size_t j = k; j > 0; j--) {
                const StInsn *q = &p->insns[j - 1];
                if (st_field(q, "Rd") && st_v(b->c, q, "Rd") == ra) {
                    src = q;
                    break;
                }
            }
        const StField *f = NULL;
        if (src && EQ(src->op, "LDC"))
            for (size_t j = 0; j < src->count; j++)
                if (!strncmp(src->fields[j].name, "ConstBankAddress", 16)) {
                    f = &src->fields[j];
                    break;
                }
        if (!f || f->value[0] != 1) {
            for (size_t j = 0; j < p->count; j++)
                target(targets, n, (int64_t)p->insns[j].pc);
            return;
        }
        int hit = 0;
        uint32_t base = (uint32_t)((int64_t)i->pc + 16 + 4 * off);
        for (size_t j = 0; j + 4 <= cn; j += 4) {
            uint32_t pc = st_u32((const unsigned char *)constants + j) + base;
            if (lookup(index, n, pc) >= 0) {
                found[pc / 16] = 1;
                hit = 1;
                any = 1;
            }
        }
        if (!hit) {
            for (size_t j = 0; j < p->count; j++)
                target(targets, n, (int64_t)p->insns[j].pc);
            return;
        }
    }
    if (any)
        for (size_t k = 0; k < n; k++)
            targets[k] |= found[k];
}
static void assemble(StBuilder *b, const Sm86Input *input, const char **source, const char **reflection,
                     const char **compute) {
    if (!EQ(b->stage, "ps") && !EQ(b->stage, "vs") && !EQ(b->stage, "cs") && !EQ(b->stage, "tes?"))
        st_fail(b->c, "stage %s", b->stage);
    StProgram *program = (StProgram *)b->p;
    st_inline_single(b->c, program);
    st_mark_modes(b);
    if (EQ(b->stage, "tes?") && !b->mesh)
        st_fail(b->c, "stage %s", b->stage);
    size_t n = program->count, ni = program->trim_size / 16 + 2;
    int *index = st_alloc(b->c, ni * sizeof(*index));
    for (size_t k = 0; k < ni; k++)
        index[k] = -1;
    for (size_t k = 0; k < n; k++)
        index[program->insns[k].pc / 16] = (int)k;
    unsigned char *targets = st_alloc(b->c, ni);
    targets[0] = 1;
    int call_jumps = 1, has_brx = 0;
    for (size_t k = 0; k < n; k++) {
        const StInsn *i = &program->insns[k];
        if (EQ(i->op, "BRA") || EQ(i->op, "CALL")) {
            target(targets, ni, (int64_t)i->pc + 16 + 4 * st_sv(b->c, i, EQ(i->op, "BRA") ? "sImm" : "Sa"));
            target(targets, ni, (int64_t)i->pc + 16);
        } else if (EQ(i->op, "RET") || EQ(i->op, "EXIT"))
            target(targets, ni, (int64_t)i->pc + 16);
        if (EQ(i->op, "RET"))
            call_jumps = 0;
        if (EQ(i->op, "BRX") || EQ(i->op, "BRXU"))
            has_brx = 1;
    }
    if (has_brx)
        brx_targets(b, targets, index, ni, input->constants, input->constants_size);
    StCalls calls = st_calls(b);
    unsigned char *is_call = st_alloc(b->c, n), *is_ret = st_alloc(b->c, n);
    for (size_t k = 0; k < calls.n; k++) {
        is_call[calls.v[k].at] = 1;
        is_ret[calls.v[k].ret] = 1;
    }
    int structurable = 1;
    for (size_t k = 0; k < n; k++) {
        const StInsn *i = &program->insns[k];
        if (EQ(i->op, "BRX") || EQ(i->op, "BRXU") || (EQ(i->op, "RET") && !is_ret[k]) ||
            (EQ(i->op, "CALL") && !call_jumps && !is_call[k]))
            structurable = 0;
    }
    StLines body = {0}, stmts = {0};
    StBranch *branches = st_alloc(b->c, n * sizeof(*branches));
    size_t nb = 0;
    for (size_t k = 0; k < n; k++) {
        const StInsn *i = &program->insns[k];
        if (targets[i->pc / 16]) {
            st_line(b->c, &body, F("    case %zuu:", i->pc));
            if (i->pc)
                memset(b->fold, 0, sizeof(b->fold));
        }
        b->predicated = D("Pg", 7) != 7 || D("Pg@not", 0) || D("UPg", 7) != 7;
        const char *stmt;
        int branch = 0;
        if (EQ(i->op, "CALL")) {
            if (!EQ(S("depth"), "NOINC"))
                st_fail(b->c, "CALL.%s", S("depth"));
            int64_t dest = (int64_t)i->pc + 16 + 4 * st_sv(b->c, i, "Sa");
            stmt = F("{ pc = %lldu; continue; }", (long long)dest);
            if (call_jumps) {
                memset(b->fold, 0, sizeof(b->fold));
                const char *cond = D("Pg", 7) != 7 || D("Pg@not", 0) ? guard(b, i, 0) : NULL;
                int at = lookup(index, ni, dest);
                branches[nb++] = (StBranch){(int)k, at < 0 ? (int)n : at, cond};
                branch = 1;
                if (at < 0 && n && dest < (int64_t)program->insns[n - 1].pc + 16)
                    structurable = 0;
            }
        } else if (EQ(i->op, "RET")) {
            if (!EQ(S("depth"), "NODEC") || !EQ(S("addr"), "REL"))
                st_fail(b->c, "RET.%s.%s", S("addr"), S("depth"));
            long long ra = V("Ra");
            b->regs[ra] = 1;
            uint32_t off = (uint32_t)((int64_t)i->pc + 16 + 4 * st_sv(b->c, i, "Ra_offset"));
            stmt = F("{ pc = %s + %uu; continue; }", st_reg(b, ra), off);
        } else if (EQ(i->op, "BRX") || EQ(i->op, "BRXU")) {
            const char *base;
            if (H("URa")) {
                long long r = V("URa");
                if (r != 63)
                    b->uregs[r] = 1;
                base = r != 63 ? F("ur%lld", r) : "0u";
            } else {
                long long r = V("Ra");
                b->regs[r] = 1;
                base = st_reg(b, r);
            }
            int64_t off = st_sv(b->c, i, H("URa") ? "UR_offset" : "Ra_offset");
            stmt = F("{ pc = %s + %uu; continue; }", base, (uint32_t)((int64_t)i->pc + 16 + 4 * off));
        } else if (EQ(i->op, "BRA")) {
            memset(b->fold, 0, sizeof(b->fold));
            int64_t dest = (int64_t)i->pc + 16 + 4 * st_sv(b->c, i, "sImm");
            stmt = dest == (int64_t)i->pc ? "return;" : F("{ pc = %lldu; continue; }", (long long)dest);
            const char *pp =
                H("Pp") && (D("Pp", 7) != 7 || D("Pp@not", 0)) ? st_pred(b, V("Pp"), V("Pp@not"), 0) : NULL;
            if (pp && dest != (int64_t)i->pc)
                stmt = F("if (%s) %s", pp, stmt);
            if (dest != (int64_t)i->pc) {
                const char *cond = NULL;
                if (D("Pg", 7) != 7 || D("Pg@not", 0))
                    cond = guard(b, i, 0);
                else if (D("UPg", 7) != 7 || D("UPg@not", 0))
                    cond = guard(b, i, 1);
                if (pp)
                    cond = cond ? F("(%s) && (%s)", cond, pp) : pp;
                int at = lookup(index, ni, dest);
                branches[nb++] = (StBranch){(int)k, at < 0 ? (int)n : at, cond};
                branch = 1;
                if (at < 0 && n && dest < (int64_t)program->insns[n - 1].pc + 16)
                    structurable = 0;
            }
        } else {
            memset(b->fold_new, 0, sizeof(b->fold_new));
            stmt = st_insn(b, i);
            if (!stmt)
                st_fail(b->c, "%s", i->cls);
            st_track_ssbo(b, i);
            st_clear_writes(b, stmt);
        }
        if (*stmt) {
            if (b->zombie && zombie_skip(i->op))
                stmt = F("if (!exited) { %s }", stmt);
            if (D("Pg", 7) != 7 || D("Pg@not", 0))
                stmt = F("if (%s) { %s }", guard(b, i, 0), stmt);
            else if (D("UPg", 7) != 7 || D("UPg@not", 0))
                stmt = F("if (%s) { %s }", guard(b, i, 1), stmt);
            st_line(b->c, &body, F("        %s", stmt));
        }
        st_line(b->c, &stmts, branch ? "" : stmt);
    }
    StFlow f = {(const char **)stmts.v, stmts.n, branches, nb};
    if (structurable && calls.n) {
        if (st_returns(b, &stmts, calls))
            st_splice(b, &f, calls);
        else
            structurable = 0;
    }
    StLines structured = {0};
    int has_structure = 0;
    if (structurable && f.branch_count)
        has_structure = st_structure(b->c, &f, &structured);
    else if (structurable) {
        has_structure = 1;
        for (size_t k = 0; k < f.count; k++)
            if (*f.statements[k])
                st_line(b->c, &structured, F("        %s", f.statements[k]));
    }
    int first_form = 0;
    if (has_structure && EQ(b->stage, "cs")) {
        int atomic = 0;
        for (size_t k = 0; k < structured.n; k++)
            if (strstr(structured.v[k], "atomic"))
                atomic = 1;
        if (atomic)
            structured = st_first_store(b, structured, &first_form);
    }
    StLines search = st_memory_functions(b), head = st_declarations(b);
    if (first_form) {
        st_line(b->c, &head, "layout(constant_id = 32752) const uint FIRST_STORE = 0u;");
        b->reflection = st_json_add(b, b->reflection, "first_store", F("%d", first_form));
    }
    StLines regs = {0}, preds = {0};
    for (int k = 0; k < 512; k++)
        if (b->regs[k])
            st_line(b->c, &regs, F("r%d = 0u", k));
    for (int k = 0; k < 128; k++)
        if (b->uregs[k])
            st_line(b->c, &regs, F("ur%d = 0u", k));
    for (int k = 0; k < 7; k++)
        st_line(b->c, &preds, F("p%d = false", k));
    for (int k = 0; k < 7; k++)
        st_line(b->c, &preds, F("up%d = false", k));
    StLines decl = {0};
    st_line(b->c, &decl, F("    precise uint %s;", regs.n ? st_join(b->c, &regs, ", ") : "rdummy = 0u"));
    st_line(b->c, &decl, F("    bool %s;", st_join(b->c, &preds, ", ")));
    st_line(b->c, &decl, "    uint loops = 0u;");
    if (b->zombie)
        st_line(b->c, &decl, "    bool exited = false;");
    if (EQ(b->stage, "vs") && !(b->task || b->mesh)) {
        st_line(b->c, &decl, "    gl_PointSize = support.point_size;");
        st_line(b->c, &decl, "    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);");
    }
    StLines head_cs = {0};
    const char *tail = "", *tail_cs = NULL;
    if (b->task || b->mesh) {
        StMeshOutput mesh = {0};
        int layout = !b->task && st_mesh_output(b, input, &mesh);
        head_cs = st_wrap_head(b, head, 1, layout ? &mesh : NULL);
        head = st_wrap_head(b, head, 0, NULL);
        tail = b->task ? st_TASK_MAIN : st_MESH_MAIN;
        tail_cs = b->task ? st_TASK_MAIN_CS : layout ? mesh.tail : st_MESH_MAIN_CS;
        if (layout)
            b->reflection = st_json_add(b, b->reflection, "mesh_output",
                                        F("\"%u,%u,%u\"", mesh.vertices, mesh.primitives, mesh.stride));
    }
    for (size_t k = 0; k < search.n; k++) {
        st_line(b->c, &head, search.v[k]);
        if (tail_cs)
            st_line(b->c, &head_cs, search.v[k]);
    }
    StLines prog = {0};
    st_line(b->c, &prog, b->task || b->mesh ? "void sm_main() {" : "void main() {");
    for (size_t k = 0; k < decl.n; k++)
        st_line(b->c, &prog, decl.v[k]);
    if (has_structure) {
        for (size_t k = 0; k < structured.n; k++)
            st_line(b->c, &prog, structured.v[k]);
    } else {
        st_line(b->c, &prog, "    uint pc = 0u;");
        st_line(b->c, &prog, "    for (; loops < LOOP_CAP; loops++) {");
        st_line(b->c, &prog, "    switch (pc) {");
        for (size_t k = 0; k < body.n; k++)
            st_line(b->c, &prog, body.v[k]);
        st_line(b->c, &prog, "    default: return;");
        st_line(b->c, &prog, "    }");
        st_line(b->c, &prog, "    }");
    }
    st_line(b->c, &prog, "}");
    for (size_t k = 0; k < prog.n; k++) {
        st_line(b->c, &head, prog.v[k]);
        if (tail_cs)
            st_line(b->c, &head_cs, prog.v[k]);
    }
    st_line(b->c, &head, tail);
    *source = st_join(b->c, &head, "\n");
    *compute = NULL;
    if (tail_cs) {
        st_line(b->c, &head_cs, tail_cs);
        *compute = st_join(b->c, &head_cs, "\n");
    }
    const char *refl = b->reflection;
    if (input->flags & SM86_TRANSLATE_DRIVER) {
        refl = st_int_hints(b, *source, refl);
        if (EQ(b->stage, "cs")) {
            if (input->control_size < 0xb7)
                st_fail(b->c, "control section too short for cs_table");
            const unsigned char *ctl = input->control;
            refl = st_json_add(b, refl, "cs_table",
                               F("\"%u,%u,%u,%u,%u\"", ctl[0xb1], ctl[0xb2], ctl[0xb3], ctl[0xb6], ctl[0xa9]));
        }
    } else if (*compute) {
        StString quoted = {0};
        st_json_string(b->c, &quoted, *compute);
        refl = st_json_add(b, refl, "cs_glsl", st_string_finish(b->c, &quoted));
    }
    *reflection = refl;
}
int sm86_translate(const Sm86Input *in, Sm86Output *out) {
    if (!out)
        return 0;
    memset(out, 0, sizeof(*out));
    StContext *c = calloc(1, sizeof(*c));
    if (!c)
        return 0;
    if (setjmp(c->escape)) {
        out->error = copy(c->error);
        out->arena_bytes = c->peak;
        st_destroy(c);
        free(c);
        return 0;
    }
    if (!in || (in->code_size && !in->code) || (in->control_size && !in->control) ||
        (in->constants_size && !in->constants) || (in->primitive_header_size && !in->primitive_header))
        st_fail(c, "invalid input buffers");
    StProgram p;
    st_program_load(c, &p, in->code, in->code_size, in->control, in->control_size, in->stage);
    StBuilder b;
    st_builder_init(&b, c, &p);
    b.specialize = (in->flags & SM86_TRANSLATE_SPECIALIZE) != 0;
    const char *src, *refl, *compute;
    assemble(&b, in, &src, &refl, &compute);
    out->glsl = copy(src);
    out->reflection = copy(refl);
    out->compute_glsl = copy(compute);
    out->arena_bytes = c->peak;
    int has_compute = compute != NULL;
    st_destroy(c);
    free(c);
    if (!out->glsl || !out->reflection || (has_compute && !out->compute_glsl)) {
        sm86_output_free(out);
        out->error = copy("out of memory");
        return 0;
    }
    return 1;
}

/* The reflection as translate.py writes <key>.res.json: json.dumps(refl, indent=1) of the compact JSON this
   library returns (moved here from main.c, so the console build writes the same bytes). */
char *sm86_reflection_json(const char *s) {
    size_t n = strlen(s), capacity = n * 8 + 4096;
    char *out = malloc(capacity);
    if (!out)
        return NULL;
    size_t at = 0;
    int depth = 0, quoted = 0;
    char previous = 0;
    for (size_t k = 0; k < n; k++) {
        char ch = s[k];
        if (quoted) {
            out[at++] = ch;
            if (ch == '\\' && k + 1 < n)
                out[at++] = s[++k];
            else if (ch == '"')
                quoted = 0;
            continue;
        }
        if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t')
            continue;
        if (ch == '"') {
            quoted = 1;
            out[at++] = ch;
            previous = ch;
            continue;
        }
        if (ch == '{' || ch == '[') {
            out[at++] = ch;
            depth++;
            size_t next = k + 1;
            while (s[next] == ' ')
                next++;
            if (s[next] != '}' && s[next] != ']') {
                out[at++] = '\n';
                for (int j = 0; j < depth; j++)
                    out[at++] = ' ';
            }
        } else if (ch == '}' || ch == ']') {
            depth--;
            if (previous != '{' && previous != '[') {
                out[at++] = '\n';
                for (int j = 0; j < depth; j++)
                    out[at++] = ' ';
            }
            out[at++] = ch;
        } else if (ch == ',') {
            out[at++] = ch;
            out[at++] = '\n';
            for (int j = 0; j < depth; j++)
                out[at++] = ' ';
        } else if (ch == ':') {
            out[at++] = ch;
            out[at++] = ' ';
        } else
            out[at++] = ch;
        previous = ch;
    }
    out[at] = 0;
    return out;
}
