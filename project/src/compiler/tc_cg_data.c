/**
 * tc_cg_data.c - Data: literals (numbers, strings, structs, arrays), identifiers and globals, member / index reads,
 * assignment to every target (locals, fields, elements, statics) under the one slot rule (value against
 * the slot type, copy with a definite null bit), struct field positions, and the
 * optional-chaining (`?.`) re-entry every access kind shares.
 */
#include "tc_cg.h"

/* field/attr index within a struct or class type (for struct_get/set, class_get/set); -1 if unknown. */
int field_index(tc_sem *t, const char *name, int len) {
    if (!t) return -1;
    if (t->kind == TCS_NULLABLE) t = t->elem;
    if (t->kind == TCS_STRUCT && t->fnames) {
        for (int i = 0; i < t->nmembers; i++)
            if (t->fnamelens[i] == len && memcmp(t->fnames[i], name, (size_t)len) == 0) return i;
        return -1;
    }
    if (t->kind == TCS_NOMINAL) {
        const tc_decl *d = (const tc_decl *)t->decl;
        if (d && d->kind == TC_D_TYPE && d->aliased) {
            const tc_type *b = d->aliased;
            for (int i = 0; i < b->nfields; i++)    /* struct alias */
                if (b->fields[i].namelen == len && memcmp(b->fields[i].name, name, (size_t)len) == 0) return i;
            for (int i = 0; i < b->nattrs; i++)     /* class/impl attribute */
                if (b->attrs[i].namelen == len && memcmp(b->attrs[i].name, name, (size_t)len) == 0) return i;
        }
    }
    return -1;
}

/* number of declared fields of a struct type (structural or nominal alias) */
int struct_field_count(tc_sem *st) {
    if (!st) return 0;
    if (st->kind == TCS_NULLABLE) st = st->elem;
    if (st && st->kind == TCS_STRUCT) return st->nmembers;
    if (st && st->kind == TCS_NOMINAL) { const tc_decl *d = (const tc_decl *)st->decl; if (d && d->kind == TC_D_TYPE && d->aliased) return d->aliased->nfields; }
    return 0;
}

/* name of a struct's i-th field by position */
const char *struct_field_name_at(tc_sem *st, int i, int *len) {
    if (!st) return NULL;
    if (st->kind == TCS_NULLABLE) st = st->elem;
    if (st && st->kind == TCS_STRUCT && st->fnames && i < st->nmembers) { *len = st->fnamelens[i]; return st->fnames[i]; }
    if (st && st->kind == TCS_NOMINAL) { const tc_decl *d = (const tc_decl *)st->decl;
        if (d && d->kind == TC_D_TYPE && d->aliased && i < d->aliased->nfields) { *len = d->aliased->fields[i].namelen; return d->aliased->fields[i].name; } }
    return NULL;
}

/* declared sem type of a nominal struct's field, its type parameters bound to the instance's
 * arguments (`W<int?>`'s `value: T` is `int?`) and to the active instantiation */
static tc_sem *nominal_field_sem(cg_ctx *cg, tc_sem *st, const tc_type *ft) {
    tc_sem *r = cg_decl_type(cg, st && st->kind == TCS_NOMINAL ? (const tc_decl *)st->decl : NULL, ft);
    tc_gbind cb[16]; int ncb = recv_class_binds(st, cb, 16);
    if (r && ncb > 0) r = tc_subst(cg->cc->sem, r, cb, ncb);
    if (r && cg->ngbinds > 0) r = tc_subst(cg->cc->sem, r, cg->gbinds, cg->ngbinds);
    return r;
}

/* declared sem type of a struct's i-th field */
tc_sem *struct_field_sem_at(cg_ctx *cg, tc_sem *st, int i) {
    if (!st) return NULL;
    if (st->kind == TCS_NULLABLE) st = st->elem;
    if (st && st->kind == TCS_STRUCT && st->fnames && i < st->nmembers) return st->members[i];
    if (st && st->kind == TCS_NOMINAL) {
        const tc_decl *d = (const tc_decl *)st->decl;
        if (d && d->kind == TC_D_TYPE && d->aliased && i < d->aliased->nfields)
            return nominal_field_sem(cg, st, d->aliased->fields[i].type);
    }
    return NULL;
}

/* Does this sem actually describe a struct SHAPE we can take field names from? A generic
 * parameter (`v: V`) does not: it is a type variable. */
static int sem_is_struct_shape(tc_sem *st) {
    if (!st) return 0;
    if (st->kind == TCS_NULLABLE) st = st->elem;
    if (!st) return 0;
    if (st->kind == TCS_STRUCT && st->fnames) return 1;
    if (st->kind == TCS_NOMINAL) {
        const tc_decl *d = (const tc_decl *)st->decl;
        return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRUCT;
    }
    return 0;
}

/* The slot of struct field `nm` of `st`: its position there. A prefix view has the same position,
 * so a field that does not resolve is a compiler bug and stops the build. */
int struct_slot_of(cg_ctx *cg, tc_sem *st, const char *nm, int nl) {
    int slot = field_index(st, nm, nl);
    if (slot < 0) {
        tc_diag_print(TC_RULE_TCE900, "internal: struct field '%.*s' has no slot\n", nl, nm);
        if (cg->fn) cg->fn->errors++;
        return 0;
    }
    return slot;
}

/* Index of field `nm` within struct type `st`, or -1. A named literal may list its fields in
 * ANY order, so the slot a value is stored at has to come from the TARGET type, not from the
 * literal's ordinal — `{n: 7u, b: 2.5, a: 1.5}` against `{a, b, n}` wrote n's bits into a
 * (symptom b). */
static int struct_field_index(cg_ctx *cg, tc_sem *st, const char *nm, int nl) {
    if (!st) return -1;
    if (st->kind == TCS_NULLABLE) st = st->elem;
    if (st && st->kind == TCS_STRUCT && st->fnames) {
        for (int i = 0; i < st->nmembers; i++)
            if (st->fnamelens[i] == nl && memcmp(st->fnames[i], nm, (size_t)nl) == 0) return i;
    }
    if (st && st->kind == TCS_NOMINAL) {
        const tc_decl *d = (const tc_decl *)st->decl;
        if (d && d->kind == TC_D_TYPE && d->aliased)
            for (int i = 0; i < d->aliased->nfields; i++)
                if (d->aliased->fields[i].namelen == nl && memcmp(d->aliased->fields[i].name, nm, (size_t)nl) == 0)
                    return i;
    }
    (void)cg;
    return -1;
}

/* declared sem type of a struct field by name (structural or nominal alias); NULL if unknown */
tc_sem *struct_field_sem(cg_ctx *cg, tc_sem *st, const char *nm, int nl) {
    if (!st) return NULL;
    if (st->kind == TCS_NULLABLE) st = st->elem;
    if (st && st->kind == TCS_STRUCT && st->fnames) {
        for (int i = 0; i < st->nmembers; i++)
            if (st->fnamelens[i] == nl && memcmp(st->fnames[i], nm, (size_t)nl) == 0) return st->members[i];
    }
    if (st && st->kind == TCS_NOMINAL) {
        const tc_decl *d = (const tc_decl *)st->decl;
        if (d && d->kind == TC_D_TYPE && d->aliased) {
            for (int i = 0; i < d->aliased->nfields; i++)
                if (d->aliased->fields[i].namelen == nl && memcmp(d->aliased->fields[i].name, nm, (size_t)nl) == 0)
                    return nominal_field_sem(cg, st, d->aliased->fields[i].type);
        }
    }
    return NULL;
}

/* Array index: a syntactic `-i` in index position is REVERSE indexing —
 * `arr[-i]` ≡ `arr[arr.length - i]`. Others lower normally. */
static tc_vreg lower_array_index(cg_ctx *cg, tc_vreg arr, tc_expr *ix) {
    tc_ir_func *f = cg->fn;
    if (ix && ix->kind == TC_E_UNARY && ix->op == TC_TOK_MINUS) {
        tc_vreg off = lower_expr(cg, ix->a);
        if (off == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type u64 = tc_ir_scalar_t(TC_IRS_U64);
        tc_vreg len = tc_ir_new_reg(f);
        tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); ln->dest = len; ln->a = arr; ln->type = u64;
        {   /* spec 2.9.14.1: a distance of 0 or past the length is a bounds error before any subtraction */
            tc_vreg zero = tc_ir_new_reg(f), isz = tc_ir_new_reg(f), big = tc_ir_new_reg(f), bad = tc_ir_new_reg(f);
            tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_INT); c0->dest = zero; c0->imm = 0; c0->type = u64;
            tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = isz; eq->a = off; eq->b = zero; eq->type = u64;
            tc_ir_instr *gt = tc_ir_emit(f, TC_IROP_CMP_GT); gt->dest = big; gt->a = off; gt->b = len; gt->type = u64;
            tc_ir_instr *or = tc_ir_emit(f, TC_IROP_BOR); or->dest = bad; or->a = isz; or->b = big; or->type = u64;
            emit_trap_if(cg, bad, "index out of bounds (reverse distance)", TV_TRAP_BOUNDS);
        }
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *sb = tc_ir_emit(f, TC_IROP_SUB); sb->dest = d; sb->a = len; sb->b = off; sb->type = u64;
        return d;
    }
    return lower_expr(cg, ix);
}

/* UTF-8 encode one code point into `out`; returns the byte count */
static int utf8_put(char *out, uint32_t cp) {
    if (cp < 0x80)     { out[0] = (char)cp; return 1; }
    if (cp < 0x800)    { out[0] = (char)(0xC0 | (cp >> 6));  out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000)  { out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                         out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F)); return 4;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode the escapes of a literal body the parser has already validated (spec 2.9.9.4, 2.9.9.5):
 * `\" \\ \n \r \t`, `\u{cp}` as the UTF-8 bytes of the code point, and in a binary literal
 * (`raw`) `\xNN` as the byte NN itself. */
static const char *unescape_lit_raw(tc_arena *a, const char *s, int len, int *outlen, int raw) {
    int has = 0;
    for (int i = 0; i < len; i++) if (s[i] == '\\') { has = 1; break; }
    if (!has) { *outlen = len; return s; }                 /* common case: share the source bytes */
    char *out = (char *)tc_arena_alloc(a, (size_t)len * 4 + 4); int n = 0;
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (c != '\\') { out[n++] = c; continue; }
        if (++i >= len) { out[n++] = '\\'; break; }
        char c1 = s[i];
        if (c1 == 'u' && i + 1 < len && s[i + 1] == '{') {
            int close = -1;
            for (int j = i + 2; j < len; j++) if (s[j] == '}') { close = j; break; }
            uint32_t cp = 0; int ok = close > i + 2 && close - (i + 2) <= 6;
            for (int j = i + 2; ok && j < close; j++) { int h = hexval(s[j]); if (h < 0) ok = 0; else cp = cp * 16 + (uint32_t)h; }
            if (ok && cp <= 0x10FFFF) { n += utf8_put(out + n, cp); i = close; }
            else out[n++] = c1;
        } else if (c1 == 'x' && raw) {
            int h1 = i + 1 < len ? hexval(s[i + 1]) : -1, h2 = i + 2 < len ? hexval(s[i + 2]) : -1;
            if (h1 >= 0 && h2 >= 0) { out[n++] = (char)(h1 * 16 + h2); i += 2; }
            else out[n++] = c1;
        } else switch (c1) {
            case 'n': out[n++] = '\n'; break;   case 'r': out[n++] = '\r'; break;
            case 't': out[n++] = '\t'; break;
            default:  out[n++] = c1;   break;   /* `\\` and `\"` */
        }
    }
    *outlen = n;
    return out;
}

static const char *unescape_lit(tc_arena *a, const char *s, int len, int *outlen) { return unescape_lit_raw(a, s, len, outlen, 0); }

#define COMPOUND_OP_OR_FAIL(cg, e, opvar) \
    tc_ir_op opvar = compound_binop((e)->op); \
    if (opvar == TC_IROP_KIND_COUNT) { \
        tc_diag_print(TC_RULE_TCE900, "internal: compound assignment operator has no lowering\n"); \
        (cg)->fn->errors++; return TC_VREG_NONE; }

/* THE value of an assignment `target <op>= rhs`: for `=` the RHS lowered AGAINST the target's
 * type (`null` → a BNT null, a struct/array literal takes the slot's shape, a `do` marshals its
 * returns into it) then a literal is adapted to the slot (`obj.f: f64 = 1`); for a compound form
 * `cur <op> rhs` over the target's current value `cur` (loaded by the caller). Ends at the store
 * boundary: a bool is 0/1. TC_VREG_NONE on failure. */
static tc_vreg lower_assign_rhs(cg_ctx *cg, tc_expr *e, tc_sem *slot, tc_ir_type ty, tc_vreg cur) {
    tc_ir_func *f = cg->fn;
    tc_vreg val;
    if (e->op == TC_TOK_ASSIGN)
        val = coerce_scalar(cg, lower_expr_as(cg, e->b, slot), lowered_irtype(cg, e->b, slot), ty);
    else if (e->c && e->c->kind == TC_E_BINARY &&       /* the checker's `target op rhs`: an operator method of a class, interface,
                                                          * prototype'd struct or bounded type parameter, or a string concatenation,
                                                          * over the loaded target */
             ((val = binary_operator_on(cg, e->c, cur)) != CG_UNHANDLED ||
              (val = string_concat_on(cg, e->c, cur)) != CG_UNHANDLED)) {
        if (val == TC_VREG_NONE) return TC_VREG_NONE;
    } else {
        COMPOUND_OP_OR_FAIL(cg, e, op);
        tc_vreg rhs = coerce_scalar(cg, lower_expr(cg, e->b), expr_irtype(cg, e->b), ty);
        if (rhs == TC_VREG_NONE || cur == TC_VREG_NONE) return TC_VREG_NONE;
        val = tc_ir_new_reg(f);
        tc_ir_instr *o = tc_ir_emit(f, op); o->dest = val; o->a = cur; o->b = rhs; o->type = ty; o->imm = tc_ir_is_signed_int(ty);
        val = byte_wrap(cg, val, op, ty);
    }
    if (val == TC_VREG_NONE) return TC_VREG_NONE;
    return bool_norm2(cg, val, ty);                            /* bool store boundary: 0/1 */
}

/* THE field store `obj.f <op>= rhs` (also the bare `f = v` inside a method, whose receiver is
 * `this`): field slot by position (impl bundles remap their attr names), the value
 * by lower_assign_rhs against the FIELD's type, the null bit by set_nb_store. Returns the stored
 * value's register (the assignment's value). */
static tc_vreg lower_field_store(cg_ctx *cg, tc_expr *e, tc_vreg obj, tc_sem *rt, const char *fname, int flen) {
    tc_ir_func *f = cg->fn;
    tc_ir_type rty = tc_codegen_irtype(rt);
    int is_class = rty.tag == TC_IRT_PTR && rty.u.ptr == TC_IRP_CLASS;
    const char *sfnm = fname; int sfnl = flen;
    impl_remap_field(cg, &sfnm, &sfnl);
    int fidx = field_index(rt, sfnm, sfnl);
    if (fidx < 0) return TC_VREG_NONE;
    tc_ir_type fty = expr_irtype(cg, e->a);
    tc_sem *fsem = expr_sem(cg, e->a);
    tc_vreg cur = TC_VREG_NONE;
    if (e->op != TC_TOK_ASSIGN) {   /* compound: load field, op, store */
        cur = tc_ir_new_reg(f);
        tc_ir_instr *g = tc_ir_emit(f, is_class ? TC_IROP_CLASS_GET : TC_IROP_STRUCT_GET);
        g->dest = cur; g->a = obj; g->imm = fidx; g->type = fty; g->name = sfnm; g->namelen = sfnl;
    }
    tc_vreg val = lower_assign_rhs(cg, e, fsem, fty, cur);
    if (val == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg bits = is_class || sem_scalar_nullable(fsem) ? val : f32_slot(cg, val, fty);
    tc_ir_instr *st = tc_ir_emit(f, is_class ? TC_IROP_CLASS_SET : TC_IROP_STRUCT_SET);
    st->a = obj; st->b = bits; st->imm = fidx; st->type = fty; st->name = sfnm; st->namelen = sfnl;
    set_nb_store(cg, st, val, fsem);
    return val;
}

/* `TC_E_INT` */
tc_vreg lower_e_int(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CONST_INT);
    in->dest = d; in->type = expr_irtype(cg, e);
    in->imm = (int64_t)tc_int_literal(e->tok.start);      /* bit pattern; unsigned across the full u64 range */
    return d;
}

/* `TC_E_FLOAT, TC_E_DOUBLE` */
tc_vreg lower_e_float(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CONST_FLOAT);
    in->dest = d; in->type = expr_irtype(cg, e);
    in->fimm = tc_float_literal(e->tok.start, e->tok.len);
    return d;
}

/* `TC_E_BOOL` */
tc_vreg lower_e_bool(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CONST_BOOL);
    in->dest = d; in->type = tc_ir_scalar_t(TC_IRS_BOOL);
    in->imm = (e->tok.len == 4 && memcmp(e->tok.start, "true", 4) == 0) ? 1 : 0;
    return d;
}

/* `TC_E_IDENT` */
tc_vreg lower_e_ident(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    cg_nested *nested = e->rdecl ? nested_find(cg, (tc_decl *)e->rdecl) : NULL;
    if (nested && !(nested = nested_of_use(cg, nested, e))) return TC_VREG_NONE;
    if (nested) return nested_value(cg, nested);
    tc_vreg r = cg_lookup(cg, e->name, e->namelen);       /* param / local register */
    if (r != TC_VREG_NONE) return cg_held_read(cg, r, expr_irtype(cg, e));
    {   /* a namespace member through the enclosing chain: a fn used as a value (its dotted name); a
         * const is a global like any other (global_of_ident) */
        tc_vardecl *nv = NULL; tc_decl *nsm = cg_ns_lookup(cg, e->name, e->namelen, &nv, NULL);
        if (nsm && nsm->kind == TC_D_FN) {
            tc_decl *picked = (tc_decl *)e->rfn;              /* the overload the checker took for this value */
            if (picked && picked->kind == TC_D_FN && picked->parent_ns == nsm->parent_ns && picked->name &&
                picked->namelen == nsm->namelen && memcmp(picked->name, nsm->name, (size_t)nsm->namelen) == 0) nsm = picked;
            int dl; const char *dn = fn_value_name(cg, e, nsm, &dl);
            if (!dn) return TC_VREG_NONE;
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FUNC_REF); in->dest = d; in->name = dn; in->namelen = dl; in->type = tc_ir_ptr_t(TC_IRP_CLOSURE);
            return d;
        }
    }
    {   int gi = global_of_ident(cg, e->name, e->namelen);   /* module-level / namespace const → GLOBAL_GET */
        if (gi >= 0) {
            return cg_global_load(cg, gi);
        }
    }
    {   /* a function name used as a value → its index (the checker's symbol for THIS file, so two
         * files' same-name fns and `import f as g` aliases resolve to the right declaration) */
        tc_sym *fy = (cg->cc && cg->cc->scope) ? tc_scope_lookup(cg->cc->scope, e->name, e->namelen) : NULL;
        tc_decl *fd = (fy && fy->kind == TC_SYM_FN) ? (e->rfn ? e->rfn : fy->decl ? fy->decl : (fy->noverloads > 0 ? fy->overloads[0] : NULL)) : NULL;
        if (fd) {
            int dl; const char *dn = fn_value_name(cg, e, fd, &dl);
            if (!dn) return TC_VREG_NONE;
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FUNC_REF); in->dest = d; in->name = dn; in->namelen = dl; in->type = tc_ir_ptr_t(TC_IRP_CLOSURE);
            return d;
        }
    }
    /* A bare name inside a method IS `this.<name>` — `value` means `this.value`.
     * The checker already resolved it and stamped this node with the
     * attribute's type, so lower it exactly as the member path does. Verified against
     * the reference, which emits the identical shape for the same source:
     *     fn[1] Box.get  0: CLASS_GET_I r1 r0 #0   1: FS_RET r1
     * Falls through to the error below when there is no `this`, no class sem, or no
     * such field, so nothing that used to work can start silently succeeding. */
    {
        tc_sem *recv = cg->this_sem ? cg->this_sem : cg->self_sem;
        tc_vreg self = recv ? cg_lookup(cg, "this", 4) : TC_VREG_NONE;
        const char *fnm = e->name; int fnl = e->namelen;
        impl_remap_field(cg, &fnm, &fnl);
        int fidx = self != TC_VREG_NONE ? field_index(recv, fnm, fnl) : -1;
        if (fidx >= 0) {
            tc_ir_type ity = tc_codegen_irtype(recv);
            int is_class = ity.tag == TC_IRT_PTR && ity.u.ptr == TC_IRP_CLASS;
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, is_class ? TC_IROP_CLASS_GET : TC_IROP_STRUCT_GET);
            in->dest = d; in->a = self;
            in->imm = fidx;   /* bare name = this.<name> */
            in->type = expr_irtype(cg, e);
            in->name = fnm; in->namelen = fnl;
            if (sem_scalar_nullable(expr_sem(cg, e))) { mark_nb_read(cg, in, d); }
            return d;
        }
    }
    tc_diag_print(TC_RULE_TCE900, "identifier '%.*s' resolved to no register, global, or function at lowering (in '%.*s')\n",
            e->namelen, e->name, f->namelen, f->name);
    f->errors++;                                          /* silent skips become undefined registers */
    return TC_VREG_NONE;
}

/* `TC_E_THIS` */
tc_vreg lower_e_this(cg_ctx *cg, tc_expr *e) {
    return cg_lookup(cg, "this", 4);                      /* the method's implicit receiver (param 0) */
}

/* `TC_E_NULL`: pointer null → 0; scalar null → BNT null-bit */
tc_vreg lower_e_null(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_type it = expr_irtype(cg, e);
    if (it.tag == TC_IRT_SCALAR) {
        tc_ir_instr *cn = tc_ir_emit(f, TC_IROP_CONST_NULL); cn->dest = d; cn->type = it;
        f->has_bnt = 1; cg_mark_snull(cg, d);
    } else {
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CONST_INT); in->dest = d; in->imm = 0; in->type = it;
    }
    return d;
}

/* `TC_E_DENULL`: `a!` — CHECKED denull: null → throw "Null dereference" */
tc_vreg lower_e_denull(cg_ctx *cg, tc_expr *e) {
    tc_expr *q = chain_qdot(cg, e);
    if (q && q->a) return lower_optional(cg, e, q, q->a);
    tc_vreg v = lower_expr(cg, e->a);
    if (v == TC_VREG_NONE) return TC_VREG_NONE;
    tc_sem *as = expr_sem(cg, e->a);
    if (as && (as->kind == TCS_NULLABLE || sem_scalar_nullable(as)))
        emit_trap_if(cg, emit_null_test(cg, v, expr_irtype(cg, e->a)), "Null dereference", TV_TRAP_NULL);
    return v;
}

static int narrowed_ctor_field(cg_ctx *cg, tc_expr *mem, tc_expr *recv, const char *field, int flen, int *slot, tc_ir_type *fty);

/* `TC_E_ASSIGN`: `x = v` / `x += v` to a local or `obj.f = v` */
tc_vreg lower_e_assign(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a) {   /* `C.field = v` static-attr store → GLOBAL_SET */
        int gi = static_attr_global(cg, e->a->a, e->a->name, e->a->namelen);
        if (gi >= 0) {
            tc_ir_type gty = cg->prog->globals[gi].type;
            tc_vreg cur = TC_VREG_NONE;
            if (e->op != TC_TOK_ASSIGN) {   /* compound: read-modify-write */
                cur = cg_global_load(cg, gi);
            }
            tc_vreg val = lower_assign_rhs(cg, e, expr_sem(cg, e->a), gty, cur);
            if (val == TC_VREG_NONE) return TC_VREG_NONE;
            cg_global_store(cg, gi, val);
            return val;
        }
    }
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a) {   /* member store → struct_set / class_set */
        tc_vreg obj = lower_expr(cg, e->a->a);
        if (obj == TC_VREG_NONE) return TC_VREG_NONE;
        int nslot; tc_ir_type nfty;                       /* `w.value = 9` through a narrowed constructor view → payload slot 1+j */
        if (narrowed_ctor_field(cg, e->a, e->a->a, e->a->name, e->a->namelen, &nslot, &nfty)) {
            tc_sem *fsem = expr_sem(cg, e->a);
            tc_vreg cur = TC_VREG_NONE;
            if (e->op != TC_TOK_ASSIGN) {
                cur = tc_ir_new_reg(f);
                tc_ir_instr *g = tc_ir_emit(f, TC_IROP_STRUCT_GET); g->dest = cur; g->a = obj; g->imm = nslot; g->type = nfty;
            }
            tc_vreg val = lower_assign_rhs(cg, e, fsem, nfty, cur);
            if (val == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg bits = sem_scalar_nullable(fsem) ? val : f32_slot(cg, val, nfty);
            tc_ir_instr *st = tc_ir_emit(f, TC_IROP_STRUCT_SET); st->a = obj; st->b = bits; st->imm = nslot; st->type = nfty;
            set_nb_store(cg, st, val, fsem);
            return val;
        }
        return lower_field_store(cg, e, obj, expr_sem(cg, e->a->a), e->a->name, e->a->namelen);
    }
    if (e->a && e->a->kind == TC_E_INDEX && e->a->a && e->a->nlist >= 1 && e->op != TC_TOK_ASSIGN) {
        /* `v[i, j] op= x` on a class/struct-proto/interface: base and indices once, "[]"(v, i, j), the operator, "[]="(v, i, j, r) */
        int n = e->a->nlist;
        int rev = n == 1 && e->a->list[0]->kind == TC_E_UNARY && e->a->list[0]->op == TC_TOK_MINUS;
        int wnl = 0; const char *wnm = NULL; const char *wop = "[-]="; int wol = 4;
        int wkind = rev ? op_dispatch(cg, e, expr_sem(cg, e->a->a), wop, wol, 2, &wnm, &wnl) : 0;
        if (!wkind) { wop = "[]="; wol = 3; wkind = op_dispatch(cg, e, expr_sem(cg, e->a->a), wop, wol, n + 1, &wnm, &wnl); }
        int rnl = 0; const char *rnm = NULL; const char *rop = wol == 4 ? "[-]" : "[]"; int rol = wol - 1;
        int rkind = wkind ? op_dispatch(cg, e->a, expr_sem(cg, e->a->a), rop, rol, wol == 4 ? 1 : n, &rnm, &rnl) : 0;
        if (wkind && rkind) {
            tc_sem *rsem = expr_sem(cg, e->a->a);
            int rarity = wol == 4 ? 1 : n, warity = wol == 4 ? 2 : n + 1;
            int rcap = operator_param_count(cg, e->a, rsem, rop, rol, rarity) + 1;
            int wcap = operator_param_count(cg, e, rsem, wop, wol, warity) + 1;
            if (rcap < n + 1) rcap = n + 1;
            if (wcap < n + 2) wcap = n + 2;
            tc_vreg rv = lower_expr(cg, e->a->a);
            if (rv == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg *rargs = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)rcap);
            tc_vreg *wargs = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)wcap);
            rargs[0] = rv; wargs[0] = rv;
            for (int i = 0; i < n; i++) {
                tc_expr *ixe = wol == 4 ? e->a->list[i]->a : e->a->list[i];
                if ((rargs[i + 1] = lower_expr_as(cg, ixe, operator_param_sem(cg, e->a, rsem, rop, rol, rarity, i))) == TC_VREG_NONE) return TC_VREG_NONE;
                wargs[i + 1] = rargs[i + 1];
            }
            int rn = fill_operator_defaults(cg, e->a, rsem, rop, rol, rarity, rargs, n + 1, rcap, 0);
            tc_ir_type ety = expr_irtype(cg, e->a);
            tc_sem *esem = expr_sem(cg, e->a);
            tc_vreg cur = op_call_result(cg, emit_op_call(cg, e->a, rsem, rkind, rnm, rnl, rop, rol, rargs, rn, ety), e->a);
            tc_vreg val = lower_assign_rhs(cg, e, esem, ety, cur);
            if (val == TC_VREG_NONE) return TC_VREG_NONE;
            int wn = fill_operator_defaults(cg, e, rsem, wop, wol, warity, wargs, n + 1, wcap - 1, 1);
            wargs[wn++] = val;
            emit_op_call(cg, e, rsem, wkind, wnm, wnl, wop, wol, wargs, wn, tc_ir_void_t());
            return val;
        }
    }
    if (e->a && e->a->kind == TC_E_INDEX && e->a->a && e->a->nlist >= 1 && e->op == TC_TOK_ASSIGN) {
        int n = e->a->nlist;
        int rev = n == 1 && e->a->list[0]->kind == TC_E_UNARY && e->a->list[0]->op == TC_TOK_MINUS;
        int onl = 0; const char *onm = NULL; const char *opn = "[-]="; int opl = 4;
        int okind = rev ? op_dispatch(cg, e->a, expr_sem(cg, e->a->a), opn, opl, 2, &onm, &onl) : 0;
        if (!okind) { opn = "[]="; opl = 3; okind = op_dispatch(cg, e->a, expr_sem(cg, e->a->a), opn, opl, n + 1, &onm, &onl); }
        if (okind) {                                      /* `v[i, j] = x` on a class/struct-proto/interface → "[]="(v, i, j, x) */
            tc_sem *rsem = expr_sem(cg, e->a->a);
            int arity = opl == 4 ? 2 : n + 1;
            int cap = operator_param_count(cg, e->a, rsem, opn, opl, arity) + 1;
            if (cap < n + 2) cap = n + 2;
            tc_vreg rv = lower_expr(cg, e->a->a);
            if (rv == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg *oargs = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)cap);
            oargs[0] = rv;
            for (int i = 0; i < n; i++) {
                tc_expr *ixe = opl == 4 ? e->a->list[i]->a : e->a->list[i];
                if ((oargs[i + 1] = lower_expr_as(cg, ixe, operator_param_sem(cg, e->a, rsem, opn, opl, arity, i))) == TC_VREG_NONE) return TC_VREG_NONE;
            }
            tc_vreg xv = lower_expr_as(cg, e->b, operator_value_param_sem(cg, e->a, rsem, opn, opl, arity));
            if (xv == TC_VREG_NONE) return TC_VREG_NONE;
            int na = fill_operator_defaults(cg, e->a, rsem, opn, opl, arity, oargs, n + 1, cap - 1, 1);
            oargs[na++] = xv;
            emit_op_call(cg, e->a, rsem, okind, onm, onl, opn, opl, oargs, na, tc_ir_void_t());
            return xv;
        }
    }
    if (e->a && e->a->kind == TC_E_INDEX && e->a->a && e->a->nlist == 1) {   /* `a[i] = v` / `a[i] += v` → array_set */
        tc_vreg arr = lower_expr(cg, e->a->a);
        if (arr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg idx = lower_array_index(cg, arr, e->a->list[0]);
        if (idx == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type ety = expr_irtype(cg, e->a);
        tc_sem *esem = expr_sem(cg, e->a);
        tc_vreg cur = TC_VREG_NONE;
        if (e->op != TC_TOK_ASSIGN) {                     /* compound: load elem, op, store */
            cur = tc_ir_new_reg(f);
            tc_ir_instr *g = tc_ir_emit(f, TC_IROP_ARRAY_GET); g->dest = cur; g->a = arr; g->b = idx; g->type = ety;
        }
        tc_vreg val = lower_assign_rhs(cg, e, esem, ety, cur);
        if (val == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *st = tc_ir_emit(f, TC_IROP_ARRAY_SET); st->a = arr; st->b = idx; st->c = val; st->type = ety;
        set_nb_store(cg, st, val, esem);
        return val;
    }
    if (!e->a || e->a->kind != TC_E_IDENT) return TC_VREG_NONE;   /* other lvalues: unsupported */
    tc_vreg dst = cg_lookup(cg, e->a->name, e->a->namelen);
    if (dst == TC_VREG_NONE) {
        /* Not a local — inside a method a bare name is `this.<name>`, so this is a
         * FIELD store: the same store rule as `this.<name> = v`. It used to
         * `return TC_VREG_NONE` here, dropping the write with no diagnostic at all. */
        tc_sem *recv = cg->this_sem ? cg->this_sem : cg->self_sem;
        tc_vreg self = recv ? cg_lookup(cg, "this", 4) : TC_VREG_NONE;
        if (self == TC_VREG_NONE) return TC_VREG_NONE;
        return lower_field_store(cg, e, self, recv, e->a->name, e->a->namelen);
    }
    tc_ir_type ty = expr_irtype(cg, e->a);
    tc_sem *slot = expr_sem(cg, e->a);
    tc_vreg cur = dst;
    if (e->op != TC_TOK_ASSIGN && expr_writes_local(e->b)) {
        cur = tc_ir_new_reg(f);
        emit_mov(cg, cur, dst, ty);
    }
    tc_vreg val = lower_assign_rhs(cg, e, slot, ty, cur);
    if (val == TC_VREG_NONE) return TC_VREG_NONE;
    emit_mov_into(cg, dst, val, ty, slot);                /* THE copy-into-slot rule (a nullable scalar keeps a definite bit) */
    return cg_held_read(cg, dst, ty);
}

/* `TC_E_STR` */
tc_vreg lower_e_str(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_STR_CONST);
    in->dest = d; in->type = tc_ir_ptr_t(TC_IRP_STRING);
    const char *raw = e->tok.len >= 2 ? e->tok.start + 1 : e->tok.start;   /* strip surrounding quotes */
    int rawlen = e->tok.len >= 2 ? (int)e->tok.len - 2 : 0;
    in->name = unescape_lit(cg->arena, raw, rawlen, &in->namelen);
    return d;
}

/* `TC_E_BINSTR`: b"…" → byte[] of the decoded bytes */
tc_vreg lower_e_binstr(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    const char *raw = e->tok.start; int rawlen = (int)e->tok.len;
    if (rawlen >= 1 && (raw[0] == 'b' || raw[0] == 'B')) { raw++; rawlen--; }   /* strip the b prefix */
    if (rawlen >= 2) { raw++; rawlen -= 2; }                                    /* strip the quotes */
    int blen; const char *bytes = unescape_lit_raw(cg->arena, raw, rawlen, &blen, 1);   /* raw bytes, not UTF-8 */
    tc_ir_type ety = tc_ir_scalar_t(TC_IRS_U8);
    tc_vreg sz = tc_ir_new_reg(f);
    tc_ir_instr *cs = tc_ir_emit(f, TC_IROP_CONST_INT); cs->dest = sz; cs->imm = blen; cs->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg arr = tc_ir_new_reg(f);
    tc_ir_instr *aa = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC); aa->dest = arr; aa->a = sz; aa->type = ety;
    for (int i = 0; i < blen; i++) {
        tc_vreg v = tc_ir_new_reg(f);
        tc_ir_instr *cv = tc_ir_emit(f, TC_IROP_CONST_INT); cv->dest = v; cv->imm = (unsigned char)bytes[i]; cv->type = ety;
        tc_vreg idx = tc_ir_new_reg(f);
        tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_CONST_INT); ci->dest = idx; ci->imm = i; ci->type = tc_ir_scalar_t(TC_IRS_U64);
        v = bool_norm2(cg, v, ety);   /* bool store boundary: 0/1 */
        tc_ir_instr *as2 = tc_ir_emit(f, TC_IROP_ARRAY_SET); as2->a = arr; as2->b = idx; as2->c = v; as2->type = ety;
    }
    return arr;
}

/* An element of a rest call's component array, lowered against the component type. */
static tc_vreg lower_rest_elem(cg_ctx *cg, tc_expr *el, tc_sem *esem, tc_ir_type ety) {
    return coerce_scalar(cg, lower_expr_as(cg, el, esem), lowered_irtype(cg, el, esem), ety);
}

/* The arguments a rest call regrouped (spec 2.5.2.1) are evaluated in source order: when the first
 * component array is lowered, every group's arguments are evaluated group by group and kept for the
 * component arrays that hold them. */
static void rest_prelower(cg_ctx *cg, tc_expr *e, tc_sem *esem0, tc_ir_type ety0) {
    if (e->rest_comp != 1 || e->rest_k < 2 || !e->rest_group || e->rest_group[0] != e) return;
    for (int g = 0; g < e->nlist; g++)
        for (int j = 0; j < e->rest_k; j++) {
            tc_expr *sib = e->rest_group[j];
            if (!sib || sib->rest_comp != j + 1 || g >= sib->nlist) continue;
            tc_sem *esem = esem0; tc_ir_type ety = ety0;
            if (j > 0) {
                tc_sem *st = expr_sem(cg, sib);
                if (st && st->kind == TCS_NULLABLE) st = st->elem;
                esem = st && st->kind == TCS_ARRAY ? st->elem : NULL;
                ety = esem ? tc_codegen_irtype(esem) : tc_ir_void_t();
            }
            tc_vreg v = lower_rest_elem(cg, sib->list[g], esem, ety);
            if (cg->npre == cg->pre_cap) {
                int cap = cg->pre_cap ? cg->pre_cap * 2 : 16;
                void *grown = realloc(cg->pre, sizeof(*cg->pre) * (size_t)cap);
                if (!grown) abort();
                cg->pre = grown; cg->pre_cap = cap;
            }
            cg->pre[cg->npre].e = sib->list[g]; cg->pre[cg->npre].v = v; cg->npre++;
        }
}

/* The register an element was evaluated into ahead of its array, taken out of the waiting list. */
static int rest_pretaken(cg_ctx *cg, tc_expr *el, tc_vreg *out) {
    for (int i = 0; i < cg->npre; i++)
        if (cg->pre[i].e == el) {
            *out = cg->pre[i].v;
            cg->pre[i] = cg->pre[--cg->npre];
            return 1;
        }
    return 0;
}

/* `TC_E_ARRAY` */
tc_vreg lower_e_array(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *at = cg->struct_hint ? cg->struct_hint : expr_sem(cg, e);   /* prefer the expected (target) type */
    cg->struct_hint = NULL;
    if (at && at->kind == TCS_NULLABLE) at = at->elem;
    tc_sem *esem = at && at->kind == TCS_ARRAY ? at->elem : NULL;   /* the ELEMENT type every literal element is lowered against */
    int enull = sem_scalar_nullable(esem);                /* int?[] → nullbm */
    tc_ir_type ety = esem ? tc_codegen_irtype(esem) : tc_ir_void_t();
    if (e->rest_comp) rest_prelower(cg, e, esem, ety);
    int has_spread = 0, n = e->nlist;
    for (int i = 0; i < e->nlist; i++)
        if (e->list[i]->kind == TC_E_UNARY && e->list[i]->op == TC_TOK_ELLIPSIS) has_spread = 1;
    if (esem && esem->kind == TCS_VOID) {
        for (int i = 0; i < e->nlist; i++)
            lower_expr(cg, e->list[i]->kind == TC_E_UNARY && e->list[i]->op == TC_TOK_ELLIPSIS ? e->list[i]->a : e->list[i]);
        has_spread = n = 0;
    }
    if (has_spread) {                                     /* `[...a, x, ...b]`: runtime-sized alloc + copy loops */
        tc_ir_type u64 = tc_ir_scalar_t(TC_IRS_U64);
        tc_vreg *ev = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)(e->nlist ? e->nlist : 1));
        tc_vreg *elen = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)(e->nlist ? e->nlist : 1));
        int nlit = 0;
        for (int i = 0; i < e->nlist; i++) {              /* pass 1: evaluate in source order */
            tc_expr *el = e->list[i];
            if (el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS) {
                ev[i] = lower_expr(cg, el->a);
                if (ev[i] == TC_VREG_NONE) return TC_VREG_NONE;
                elen[i] = tc_ir_new_reg(f);
                tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); ln->dest = elen[i]; ln->a = ev[i]; ln->type = u64;
            } else {                                      /* literal element: `null` into an int?[] is a BNT null */
                ev[i] = coerce_scalar(cg, lower_expr_as(cg, el, esem), lowered_irtype(cg, el, esem), ety);
                if (ev[i] == TC_VREG_NONE) return TC_VREG_NONE;
                elen[i] = TC_VREG_NONE; nlit++;
            }
        }
        tc_vreg total = tc_ir_new_reg(f);
        tc_ir_instr *tz = tc_ir_emit(f, TC_IROP_CONST_INT); tz->dest = total; tz->imm = nlit; tz->type = u64;
        for (int i = 0; i < e->nlist; i++)
            if (elen[i] != TC_VREG_NONE) { tc_ir_instr *ad = tc_ir_emit(f, TC_IROP_ADD); ad->dest = total; ad->a = total; ad->b = elen[i]; ad->type = u64; }
        tc_vreg arr = tc_ir_new_reg(f);
        tc_ir_instr *aa = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC); aa->dest = arr; aa->a = total; aa->type = ety;
        if (enull) { aa->nb = 1; f->has_bnt = 1; }
        tc_vreg pos = tc_ir_new_reg(f);
        tc_ir_instr *pz = tc_ir_emit(f, TC_IROP_CONST_INT); pz->dest = pos; pz->imm = 0; pz->type = u64;
        tc_vreg one = tc_ir_new_reg(f);
        tc_ir_instr *o1 = tc_ir_emit(f, TC_IROP_CONST_INT); o1->dest = one; o1->imm = 1; o1->type = u64;
        for (int i = 0; i < e->nlist; i++) {
            if (elen[i] == TC_VREG_NONE) {                /* literal: arr[pos] = v; pos++ */
                ev[i] = bool_norm2(cg, ev[i], ety);   /* bool store boundary: 0/1 */
                tc_ir_instr *st = tc_ir_emit(f, TC_IROP_ARRAY_SET); st->a = arr; st->b = pos; st->c = ev[i]; st->type = ety;
                if (enull) set_nb_bits(cg, st, ev[i]);
                tc_ir_instr *pp = tc_ir_emit(f, TC_IROP_ADD); pp->dest = pos; pp->a = pos; pp->b = one; pp->type = u64;
            } else {                                      /* spread: for (j = 0; j < len; j++) arr[pos++] = src[j] */
                tc_vreg j = tc_ir_new_reg(f);
                tc_ir_instr *jz = tc_ir_emit(f, TC_IROP_CONST_INT); jz->dest = j; jz->imm = 0; jz->type = u64;
                int Lc = tc_ir_new_label(f), Lb = tc_ir_new_label(f), Le = tc_ir_new_label(f);
                emit_label(cg, Lc);
                tc_vreg cnd = tc_ir_new_reg(f);
                tc_ir_instr *lt = tc_ir_emit(f, TC_IROP_CMP_LT); lt->dest = cnd; lt->a = j; lt->b = elen[i]; lt->type = u64;
                emit_br(cg, cnd, Lb, Le);
                emit_label(cg, Lb);
                tc_vreg v = tc_ir_new_reg(f);
                tc_ir_instr *gg = tc_ir_emit(f, TC_IROP_ARRAY_GET); gg->dest = v; gg->a = ev[i]; gg->b = j; gg->type = ety;
                if (enull) { gg->nb = 1; f->has_bnt = 1; cg_mark_snull(cg, v); }
                v = bool_norm2(cg, v, ety);   /* bool store boundary: 0/1 */
                tc_ir_instr *st = tc_ir_emit(f, TC_IROP_ARRAY_SET); st->a = arr; st->b = pos; st->c = v; st->type = ety;
                if (enull) st->nb = 1 | 2;                /* copy the source element's null bit */
                tc_ir_instr *pp = tc_ir_emit(f, TC_IROP_ADD); pp->dest = pos; pp->a = pos; pp->b = one; pp->type = u64;
                tc_ir_instr *jp = tc_ir_emit(f, TC_IROP_ADD); jp->dest = j; jp->a = j; jp->b = one; jp->type = u64;
                emit_jmp(cg, Lc);
                emit_label(cg, Le);
            }
        }
        return arr;
    }
    tc_vreg sz = tc_ir_new_reg(f);
    tc_ir_instr *cs = tc_ir_emit(f, TC_IROP_CONST_INT); cs->dest = sz; cs->imm = n; cs->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg arr = tc_ir_new_reg(f);
    tc_ir_instr *aa = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC); aa->dest = arr; aa->a = sz; aa->type = ety;
    if (enull) { aa->nb = 1; f->has_bnt = 1; }
    for (int i = 0; i < n; i++) {
        /* every element against the ARRAY's element type: a `null` into an int?[] is a BNT null, and a
         * nested struct/array literal takes its field/element types from it — else `[{v: null}]` stored
         * a plain 0 for a `bool?` */
        tc_vreg v;
        if (!(e->rest_comp && rest_pretaken(cg, e->list[i], &v)))
            v = coerce_scalar(cg, lower_expr_as(cg, e->list[i], esem), lowered_irtype(cg, e->list[i], esem), ety);   /* [1, 2] into f64[] */
        if (v == TC_VREG_NONE) continue;
        tc_vreg idx = tc_ir_new_reg(f);
        tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_CONST_INT); ci->dest = idx; ci->imm = i; ci->type = tc_ir_scalar_t(TC_IRS_U64);
        v = bool_norm2(cg, v, ety);   /* bool store boundary: 0/1 */
        tc_ir_instr *as = tc_ir_emit(f, TC_IROP_ARRAY_SET); as->a = arr; as->b = idx; as->c = v; as->type = ety;
        if (enull) set_nb_bits(cg, as, v);
    }
    return arr;
}

/* `TC_E_INDEX` */
tc_vreg lower_e_index(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    { tc_expr *q = chain_qdot(cg, e);                 /* `c?.arr[i]` — short-circuit the whole chain */
      if (q && q->a) return lower_optional(cg, e, q, q->a); }
    {   /* strings: bounds of spec 2.9.14.2, then the `at` sub-op or the __str.slice2 FFI */
        tc_ir_type sit = expr_irtype(cg, e->a);
        if (sit.tag == TC_IRT_PTR && sit.u.ptr == TC_IRP_STRING && (e->nlist == 1 || e->nlist == 2)) {
            tc_vreg sv = lower_expr(cg, e->a);
            if (sv == TC_VREG_NONE) return TC_VREG_NONE;
            tc_ir_type u64 = tc_ir_scalar_t(TC_IRS_U64);
            int rev = e->nlist == 1 && e->list[0]->kind == TC_E_UNARY && e->list[0]->op == TC_TOK_MINUS;
            tc_vreg ix[2];
            for (int i = 0; i < e->nlist; i++)
                if ((ix[i] = lower_expr(cg, rev ? e->list[i]->a : e->list[i])) == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg len = tc_ir_new_reg(f), bad = tc_ir_new_reg(f);
            tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_STR_OP); ln->dest = len; ln->a = sv; ln->imm = TC_STR_LENGTH; ln->type = u64;
            if (e->nlist == 2) {
                tc_vreg past = tc_ir_new_reg(f), order = tc_ir_new_reg(f);
                tc_ir_instr *gt = tc_ir_emit(f, TC_IROP_CMP_GT); gt->dest = past; gt->a = ix[1]; gt->b = len; gt->type = u64;
                tc_ir_instr *go = tc_ir_emit(f, TC_IROP_CMP_GT); go->dest = order; go->a = ix[0]; go->b = ix[1]; go->type = u64;
                tc_ir_instr *or = tc_ir_emit(f, TC_IROP_BOR); or->dest = bad; or->a = past; or->b = order; or->type = u64;
                emit_trap_if(cg, bad, "string slice out of bounds", TV_TRAP_BOUNDS);
            } else if (rev) {
                tc_vreg zero = tc_ir_new_reg(f), isz = tc_ir_new_reg(f), big = tc_ir_new_reg(f), fwd = tc_ir_new_reg(f);
                tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_INT); c0->dest = zero; c0->imm = 0; c0->type = u64;
                tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = isz; eq->a = ix[0]; eq->b = zero; eq->type = u64;
                tc_ir_instr *gt = tc_ir_emit(f, TC_IROP_CMP_GT); gt->dest = big; gt->a = ix[0]; gt->b = len; gt->type = u64;
                tc_ir_instr *or = tc_ir_emit(f, TC_IROP_BOR); or->dest = bad; or->a = isz; or->b = big; or->type = u64;
                emit_trap_if(cg, bad, "string index out of bounds (reverse distance)", TV_TRAP_BOUNDS);
                tc_ir_instr *sb = tc_ir_emit(f, TC_IROP_SUB); sb->dest = fwd; sb->a = len; sb->b = ix[0]; sb->type = u64;
                ix[0] = fwd;
            } else {
                tc_ir_instr *ge = tc_ir_emit(f, TC_IROP_CMP_GE); ge->dest = bad; ge->a = ix[0]; ge->b = len; ge->type = u64;
                emit_trap_if(cg, bad, "string index out of bounds", TV_TRAP_BOUNDS);
            }
            if (e->nlist == 1) {
                tc_vreg d = tc_ir_new_reg(f);
                tc_ir_instr *so = tc_ir_emit(f, TC_IROP_STR_OP);
                so->dest = d; so->a = sv; so->b = ix[0]; so->imm = (1 << 6) | 0x02; so->type = tc_ir_ptr_t(TC_IRP_STRING);
                return d;
            }
            tc_decl *ext = tc_builtin_extern(cg->cc, "__str", 5);   /* slice ordinal by NAME (extern block is editable) */
            int ord = -1;
            for (int mi = 0; ext && mi < ext->nmethods; mi++)
                if (ext->methods[mi].namelen == 6 && memcmp(ext->methods[mi].name, "slice2", 6) == 0) { ord = mi; break; }
            if (ord < 0) return TC_VREG_NONE;
            tc_vreg *args = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * 3);
            args[0] = sv; args[1] = ix[0]; args[2] = ix[1];
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FFI_CALL);
            in->name = ext->import_path; in->namelen = ext->import_pathlen; in->imm = ord;
            in->ffi_method = ext->methods[ord].name; in->ffi_methodlen = ext->methods[ord].namelen;
            in->vals = args; in->nvals = 3; in->type = tc_ir_ptr_t(TC_IRP_STRING);
            tc_vreg d = tc_ir_new_reg(f);
            in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); in->dests[0] = d; in->ndests = 1;
            return d;
        }
    }
    if (e->nlist < 1) return TC_VREG_NONE;
    {   /* `v[i, j]` on a class/struct-proto with `fn [](…)` → CALL "<n>.[]"(v, i, j);
         * `v[-i]` prefers a `fn [-](…)` reverse-index overload (index passed positive) */
        int n = e->nlist;
        int rev = n == 1 && e->list[0]->kind == TC_E_UNARY && e->list[0]->op == TC_TOK_MINUS;
        int onl = 0; const char *onm = NULL; const char *opn = "[-]"; int opl = 3;
        int okind = rev ? op_dispatch(cg, e, expr_sem(cg, e->a), opn, opl, 1, &onm, &onl) : 0;
        if (!okind) { opn = "[]"; opl = 2; okind = op_dispatch(cg, e, expr_sem(cg, e->a), opn, opl, n, &onm, &onl); }
        if (okind) {
            tc_sem *rsem = expr_sem(cg, e->a);
            int cap = operator_param_count(cg, e, rsem, opn, opl, n) + 1;
            if (cap < n + 1) cap = n + 1;
            tc_vreg rv = lower_expr(cg, e->a);
            if (rv == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg *oargs = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)cap);
            oargs[0] = rv;
            for (int i = 0; i < n; i++) {
                tc_expr *ixe = opl == 3 ? e->list[i]->a : e->list[i];
                if ((oargs[i + 1] = lower_expr_as(cg, ixe, operator_param_sem(cg, e, rsem, opn, opl, n, i))) == TC_VREG_NONE) return TC_VREG_NONE;
            }
            int na = fill_operator_defaults(cg, e, rsem, opn, opl, n, oargs, n + 1, cap, 0);
            return op_call_result(cg, emit_op_call(cg, e, rsem, okind, onm, onl, opn, opl, oargs, na, expr_irtype(cg, e)), e);
        }
    }
    if (e->nlist != 1) return TC_VREG_NONE;
    tc_vreg arr = lower_expr(cg, e->a);
    if (arr == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg idx = lower_array_index(cg, arr, e->list[0]);
    if (idx == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_GET); in->dest = d; in->a = arr; in->b = idx; in->type = expr_irtype(cg, e);
    if (sem_scalar_nullable(expr_sem(cg, e))) { mark_nb_read(cg, in, d); }   /* nullable element → GET_NB */
    return d;
}

/* `TC_E_STRUCT` */
tc_vreg lower_e_struct(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    int has_spread = 0;
    if (e->fspread) for (int i = 0; i < e->nlist; i++) if (e->fspread[i]) { has_spread = 1; break; }
    if (has_spread) {                                     /* `{ ...a, ...b, x: v }`: fields from the sources, LATER entries win */
        tc_sem *stype = cg->struct_hint ? cg->struct_hint : expr_sem(cg, e);
        if (!sem_is_struct_shape(stype)) stype = expr_sem(cg, e);
        cg->struct_hint = NULL;
        /* items and spreads run in written order (spec 3.11.1). The later of two entries providing
         * a field wins, so the value it stores is the last one written; an earlier explicit value
         * still runs for its effects. A spread snapshots its fields when it is reached, and a
         * nullable-scalar field carries its null bit across the copy. */
        int nf = struct_field_count(stype);
        tc_vreg s = tc_ir_new_reg(f);
        tc_ir_instr *sa = tc_ir_emit(f, TC_IROP_STRUCT_ALLOC); sa->dest = s; sa->imm = nf; sa->type = tc_ir_ptr_t(TC_IRP_STRUCT);
        sa->field_types = alloc_field_array(cg, nf);
        sa->field_null = (signed char *)tc_arena_alloc(cg->arena, (size_t)(nf > 0 ? nf : 1));
        for (int fi = 0; fi < nf; fi++) {
            tc_sem *fsem = struct_field_sem_at(cg, stype, fi);
            if (sa->field_types) sa->field_types[fi] = fsem ? tc_codegen_irtype(fsem) : tc_ir_scalar_t(TC_IRS_I64);
            sa->field_null[fi] = sem_scalar_nullable(fsem);
        }
        for (int i = 0; i < e->nlist; i++) {
            if (e->fspread[i]) {
                tc_vreg src = lower_expr(cg, e->list[i]);
                if (src == TC_VREG_NONE) return TC_VREG_NONE;
                tc_sem *srcsem = expr_sem(cg, e->list[i]);
                tc_ir_type srt = expr_irtype(cg, e->list[i]);
                int src_class = srt.tag == TC_IRT_PTR && srt.u.ptr == TC_IRP_CLASS;
                for (int fi = 0; fi < nf; fi++) {
                    int flen = 0; const char *fname = struct_field_name_at(stype, fi, &flen);
                    int from = fname ? field_index(srcsem, fname, flen) : -1;
                    if (from < 0) continue;
                    tc_ir_type fty = sa->field_types ? sa->field_types[fi] : tc_ir_scalar_t(TC_IRS_I64);
                    tc_vreg val = tc_ir_new_reg(f);
                    tc_ir_instr *g = tc_ir_emit(f, src_class ? TC_IROP_CLASS_GET : TC_IROP_STRUCT_GET);
                    g->dest = val; g->a = src; g->imm = from; g->type = fty; g->name = fname; g->namelen = flen;
                    if (sa->field_null[fi]) { mark_nb_read(cg, g, val); }
                    val = bool_norm2(cg, val, fty);   /* bool store boundary: 0/1 */
                    tc_ir_instr *ss = tc_ir_emit(f, TC_IROP_STRUCT_SET); ss->a = s; ss->b = val;
                    ss->imm = fi; ss->type = fty; ss->name = fname; ss->namelen = flen;
                    if (sa->field_null[fi]) set_nb_bits(cg, ss, val);
                }
                continue;
            }
            int fi = e->fnames && e->fnames[i] ? field_index(stype, e->fnames[i], e->fnamelens[i]) : -1;
            if (fi < 0) continue;
            tc_sem *fsem = struct_field_sem_at(cg, stype, fi);
            tc_ir_type fty = sa->field_types ? sa->field_types[fi] : tc_ir_scalar_t(TC_IRS_I64);
            tc_vreg val = lower_expr_as(cg, e->list[i], fsem);   /* `x: v` (a `null` into an int? field is a BNT null) */
            if (val == TC_VREG_NONE) continue;
            val = bool_norm2(cg, val, fty);
            if (!sa->field_null[fi]) val = f32_slot(cg, val, fty);
            tc_ir_instr *ss = tc_ir_emit(f, TC_IROP_STRUCT_SET); ss->a = s; ss->b = val;
            ss->imm = fi; ss->type = fty; ss->name = e->fnames[i]; ss->namelen = e->fnamelens[i];
            if (sa->field_null[fi]) set_nb_bits(cg, ss, val);
        }
        return s;
    }
    tc_sem *own = expr_sem(cg, e);
    tc_sem *hint = cg->struct_hint ? cg->struct_hint : own;   /* prefer the expected (target) type */
    if (!sem_is_struct_shape(hint)) hint = own;           /* a generic param is no shape — use the literal's own */
    cg->struct_hint = NULL;                                /* consume; nested literals resolve their own */
    /* The SHAPE is the literal's own type whenever it is WIDER than the target — depth-0 width
     * subtyping keeps every field of `{x, y, z, w}` passed as a `Vec2`; the target only tells us
     * the declared TYPE of the fields it shares (nullability). Building the wider literal against
     * the narrower shape put its extra fields on colliding slots (layered sst_wider_to_fn_param,
     * sst_array_of_supertype, sst_anon_only_extra_field). */
    tc_sem *stype = hint;
    if (hint != own)
        for (int i = 0; i < e->nlist; i++)
            if (struct_field_index(cg, hint, e->fnames[i], e->fnamelens[i]) < 0) { stype = own; break; }
    tc_vreg s = tc_ir_new_reg(f);
    tc_ir_instr *sa = tc_ir_emit(f, TC_IROP_STRUCT_ALLOC); sa->dest = s; sa->imm = e->nlist; sa->type = tc_ir_ptr_t(TC_IRP_STRUCT);
    sa->field_types = alloc_field_array(cg, e->nlist);
    sa->field_null = (signed char *)tc_arena_alloc(cg->arena, (size_t)(e->nlist > 0 ? e->nlist : 1));
    for (int i = 0; i < e->nlist; i++) {
        tc_sem *fsem = struct_field_sem(cg, hint, e->fnames[i], e->fnamelens[i]);    /* the target's declaration when it has the field, */
        if (!fsem) fsem = struct_field_sem(cg, stype, e->fnames[i], e->fnamelens[i]);   /* else the literal's own */
        /* Slot = the field's index in the TARGET type. A literal may be written in
         * any order, and its ordinal is not the layout position. */
        int ti = i;
        int k = struct_field_index(cg, stype, e->fnames[i], e->fnamelens[i]);
        if (k >= 0 && k < e->nlist) ti = k;
        int fnull = sem_scalar_nullable(fsem);
        sa->field_null[ti] = fnull;
        if (sa->field_types) sa->field_types[ti] = fsem ? tc_codegen_irtype(fsem) : expr_irtype(cg, e->list[i]);   /* declared field type */
        tc_vreg v;
        if (fnull && e->list[i]->kind == TC_E_NULL) {      /* `{ x: null }` into a nullable field */
            v = tc_ir_new_reg(f); tc_ir_emit(f, TC_IROP_CONST_NULL)->dest = v; cg_mark_snull(cg, v);
        } else {
            /* a NESTED literal needs its own expected type, else its nullable fields
             * lower generically */
            if (fsem && (e->list[i]->kind == TC_E_STRUCT || e->list[i]->kind == TC_E_ARRAY))
                cg->struct_hint = fsem;
            v = lower_expr_as(cg, e->list[i], fsem);              /* `{x: 3}` into an f64 field: the literal adapts */
        }
        if (v == TC_VREG_NONE) continue;
        if (sa->field_types) v = bool_norm2(cg, v, sa->field_types[ti]);   /* bool store boundary: 0/1 */
        if (sa->field_types && !fnull) v = f32_slot(cg, v, sa->field_types[ti]);
        tc_ir_instr *ss = tc_ir_emit(f, TC_IROP_STRUCT_SET);
        ss->a = s; ss->b = v; ss->imm = ti;
        ss->type = lowered_irtype(cg, e->list[i], fsem);
        if (fnull) set_nb_bits(cg, ss, v);
    }
    return s;
}

/* `(x as? V.Ctor)!.field` / `(x as! V.Ctor).field`: type-lowering drops the ctor identity (the narrowed
 * receiver is nominally the whole variant `V`), so field access must recover the ctor + payload slot from
 * the cast's AST. On a match, sets *slot = 1 + param-position (tag is slot 0) and *fty, and returns 1. */
static int narrowed_ctor_field(cg_ctx *cg, tc_expr *mem, tc_expr *recv, const char *field, int flen,
                               int *slot, tc_ir_type *fty) {
    if (mem && mem->nctor) {                                  /* checker-stamped stored narrow: `let r = x as? V.Ctor; r!.f` */
        tc_expr *r2 = recv && recv->kind == TC_E_DENULL ? recv->a : recv;
        tc_sem *rs = r2 ? expr_sem(cg, r2) : NULL;
        if (rs && rs->kind == TCS_NULLABLE) rs = rs->elem;
        const tc_type *svt = variant_type_of(rs);
        int sci = variant_ctor_index(svt, mem->nctor, mem->nctorlen, NULL);
        if (sci >= 0)
            for (int j = 0; j < svt->ctors[sci].nparams; j++)
                if (svt->ctors[sci].params[j].namelen == flen && memcmp(svt->ctors[sci].params[j].name, field, (size_t)flen) == 0) {
                    *slot = 1 + j;
                    *fty = svt->ctors[sci].params[j].type ? lower_irtype(cg, svt->ctors[sci].params[j].type) : tc_ir_scalar_t(TC_IRS_I64);
                    return 1;
                }
    }
    if (recv && recv->kind == TC_E_DENULL) recv = recv->a;   /* peel `!` */
    if (!recv || recv->kind != TC_E_CAST || !recv->type || recv->type->kind != TC_T_NAME) return 0;
    if (recv->cast_op != TC_CAST_AS_QUESTION) return 0;
    const char *nm = recv->type->name; int nl = recv->type->namelen, dot = -1;
    for (int i = 0; i < nl; i++) if (nm[i] == '.') { dot = i; break; }
    if (dot < 0) return 0;                                    /* not a dotted `V.Ctor` */
    const tc_type *vt = variant_type_of(expr_sem(cg, recv->a));
    int ci = variant_ctor_index(vt, nm + dot + 1, nl - dot - 1, NULL);
    if (ci < 0) return 0;
    for (int j = 0; j < vt->ctors[ci].nparams; j++)
        if (vt->ctors[ci].params[j].namelen == flen && memcmp(vt->ctors[ci].params[j].name, field, (size_t)flen) == 0) {
            *slot = 1 + j;
            *fty = vt->ctors[ci].params[j].type ? lower_irtype(cg, vt->ctors[ci].params[j].type) : tc_ir_scalar_t(TC_IRS_I64);
            return 1;
        }
    return 0;
}

/* The outermost unguarded `?.` or `?(` in a postfix chain (`c?.f().g()` / `c?.a.b` / `c?.a[i]` / `f?(x).g`),
 * or NULL. The whole chain short-circuits on it via lower_optional's re-entry. */
tc_expr *chain_qdot(cg_ctx *cg, tc_expr *e) {
    for (tc_expr *x = e; x && x != cg->prelowered_expr; ) {   /* at/below the prelowered receiver = already lowered */
        if (x != e && x->paren) break;
        if (x->kind == TC_E_MEMBER) { if (x->op == TC_TOK_QDOT && cg->qdot_done != x) return x; x = x->a; }
        else if (x->kind == TC_E_CALL) { if (x->op == TC_TOK_QUESTION && cg->qdot_done != x) return x; x = x->a; }
        else if (x->kind == TC_E_INDEX || x->kind == TC_E_DENULL) x = x->a;
        else break;
    }
    return NULL;
}

/* Optional chaining (`?.`), one implementation for every access kind: evaluate the receiver ONCE,
 * short-circuit to null when it is null, otherwise re-enter the normal (non-optional) lowering with
 * the receiver pre-supplied. `reenter` is the expression to lower on the non-null path, `qdot` is the
 * node whose `?.` must be suppressed on re-entry, `recv` is the receiver to test.
 * Null has two representations: a nullable *reference* is a 0 pointer; a nullable *scalar* carries the
 * BNT null bit — so the test and the null result must match the type. On the value path a non-nullable
 * result CLEARS the bit (no stale null from a prior iteration); a genuinely nullable one propagates. */
tc_vreg lower_optional(cg_ctx *cg, tc_expr *reenter, tc_expr *qdot, tc_expr *recv_e) {
    tc_ir_func *f = cg->fn;
    tc_ir_type vty = expr_irtype(cg, reenter);
    int vptr = vty.tag == TC_IRT_PTR;
    tc_vreg res = tc_ir_new_reg(f);
    {   /* a receiver the checker narrowed to `null` itself (`if x != null { return }  x?.m()`): the chain
         * is null by construction — nothing to enter, and the member has no receiver type to dispatch on */
        tc_sem *rs0 = expr_sem(cg, recv_e);
        if (rs0 && rs0->kind == TCS_NULL) {
            if (vptr) { tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = res; z->imm = 0; z->type = vty; }
            else      { tc_ir_emit(f, TC_IROP_CONST_NULL)->dest = res; cg_mark_snull(cg, res); f->has_bnt = 1; }
            return res;
        }
    }
    tc_vreg recv = lower_expr(cg, recv_e);
    if (recv == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg isn = emit_null_test(cg, recv, expr_irtype(cg, recv_e));
    int Lnull = tc_ir_new_label(f), Lval = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
    emit_br(cg, isn, Lnull, Lval);
    emit_label(cg, Lnull);
    if (vptr) { tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = res; z->imm = 0; z->type = vty; }
    else      { tc_ir_emit(f, TC_IROP_CONST_NULL)->dest = res; }
    emit_jmp(cg, Lend);
    emit_label(cg, Lval);
    tc_expr *sq = cg->qdot_done; cg->qdot_done = qdot;             /* suppress the `?.` on re-entry */
    tc_expr *sp = cg->prelowered_expr; tc_vreg spr = cg->prelowered_reg;
    cg->prelowered_expr = recv_e; cg->prelowered_reg = recv;
    tc_vreg tmp = lower_expr(cg, reenter);
    cg->qdot_done = sq; cg->prelowered_expr = sp; cg->prelowered_reg = spr;
    if (tmp != TC_VREG_NONE) {
        tc_ir_instr *mv = tc_ir_emit(f, TC_IROP_MOV); mv->dest = res; mv->a = tmp; mv->type = vty;
        if (!vptr) {
            int genuine = cg_is_snull(cg, tmp);                    /* nullable result ⇒ propagate its real null */
            mv->imm = genuine ? 1 : 0;
            if (!genuine) tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = res;
        }
    }
    emit_label(cg, Lend);
    if (!vptr) { cg_mark_snull(cg, res); f->has_bnt = 1; }
    return res;
}

/* `TC_E_MEMBER` */
/* An extern member used as a value (spec 2.7.1): a lifted function that makes the call. */
static tc_vreg lower_extern_value(cg_ctx *cg, tc_expr *e) {
    tc_sem *sig = expr_sem(cg, e);
    int n = sig->nmembers;
    tc_param *params = n ? (tc_param *)tc_arena_alloc(cg->arena, sizeof(tc_param) * (size_t)n) : NULL;
    tc_expr **args = n ? (tc_expr **)tc_arena_alloc(cg->arena, sizeof(tc_expr *) * (size_t)n) : NULL;
    for (int i = 0; i < n; i++) {
        char *name = (char *)tc_arena_alloc(cg->arena, 16);
        memset(&params[i], 0, sizeof params[i]);
        params[i].name = name; params[i].namelen = snprintf(name, 16, "$%d", i); params[i].sem = sig->members[i];
        args[i] = (tc_expr *)tc_arena_alloc(cg->arena, sizeof(tc_expr));
        memset(args[i], 0, sizeof(tc_expr));
        args[i]->kind = TC_E_IDENT; args[i]->name = name; args[i]->namelen = params[i].namelen;
        args[i]->sem = sig->members[i]; args[i]->line = e->line; args[i]->col = e->col;
    }
    tc_expr call; memset(&call, 0, sizeof call);
    call.kind = TC_E_CALL; call.a = e; call.list = args; call.nlist = n;
    call.sem = sig->elem; call.line = e->line; call.col = e->col;
    tc_expr lambda; memset(&lambda, 0, sizeof lambda);
    lambda.kind = TC_E_LAMBDA; lambda.line = e->line; lambda.col = e->col;
    lambda.params = params; lambda.nparams = n; lambda.a = &call; lambda.sem = sig;
    return lower_e_lambda(cg, &lambda);
}

tc_vreg lower_e_member(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->rextern) return lower_extern_value(cg, e);
    if (e->a && (e->a->kind == TC_E_IDENT || e->a->kind == TC_E_MEMBER)) {   /* `Enum.Case` / `NS.Enum.Case` → integer constant */
        const tc_type *et = e->enum_case ? e->enum_case->aliased : enum_type_of_path(cg, e->a);
        int64_t ev = et ? enum_case_value(et, e->name, e->namelen) : INT64_MIN;
        if (ev != INT64_MIN) {
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CONST_INT); in->dest = d; in->imm = ev; in->type = tc_ir_scalar_t(TC_IRS_I64);
            return d;
        }
    }
    {   /* `C.field` static-attr read → the "C.field" global */
        int gi = static_attr_global(cg, e->a, e->name, e->namelen);
        if (gi >= 0) {
            return cg_global_load(cg, gi);
        }
    }
    if (e->a && cg->prog) {                                /* `ns.CONST` / `Outer.Inner.CONST` → its global; `ns.fn` as a value */
        tc_vardecl *nv = NULL;
        tc_decl *nsm = tc_namespace_child(cg_namespace_of_path(cg, e->a), e->name, e->namelen, &nv);
        if (nsm && nv) {
            int gi = global_of_decl(cg, nv);
            if (gi < 0) { tc_diag_print(TC_RULE_TCE900, "namespace const '%.*s' has no global slot\n", e->namelen, e->name); f->errors++; return TC_VREG_NONE; }
            return cg_global_load(cg, gi);
        }
        if (nsm && nsm->kind == TC_D_FN) {
            tc_decl *picked = (tc_decl *)e->rfn;
            if (picked && picked->kind == TC_D_FN && picked->parent_ns == nsm->parent_ns) nsm = picked;
            int dl; const char *dn = fn_value_name(cg, e, nsm, &dl);
            if (!dn) return TC_VREG_NONE;
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FUNC_REF);
            in->dest = d; in->name = dn; in->namelen = dl; in->type = tc_ir_ptr_t(TC_IRP_CLOSURE);
            return d;
        }
    }
    tc_sem *rt = expr_sem(cg, e->a);
    if (rt && sem_is_array(rt) && e->namelen == 6 && memcmp(e->name, "length", 6) == 0) {
        tc_vreg arr = lower_expr(cg, e->a);
        if (arr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); in->dest = d; in->a = arr; in->type = tc_ir_scalar_t(TC_IRS_U64);
        return d;
    }
    {   /* the coroutine property (builtins/coroutine.tc): `co.alive` */
        tc_ir_type crt = expr_irtype(cg, e->a);
        if (crt.tag == TC_IRT_PTR && crt.u.ptr == TC_IRP_COROUTINE &&
            e->namelen == 5 && memcmp(e->name, "alive", 5) == 0) {
            tc_vreg co = lower_expr(cg, e->a);
            if (co == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg st = tc_ir_new_reg(f);
            tc_ir_instr *si = tc_ir_emit(f, TC_IROP_CORO_STATE); si->dest = st; si->a = co; si->type = tc_ir_scalar_t(TC_IRS_U64);
            tc_vreg three = tc_ir_new_reg(f);             /* alive: state != Completed(3) */
            tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_CONST_INT); ci->dest = three; ci->imm = 3; ci->type = tc_ir_scalar_t(TC_IRS_U64);
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *ne = tc_ir_emit(f, TC_IROP_CMP_NE); ne->dest = d; ne->a = st; ne->b = three; ne->type = tc_ir_scalar_t(TC_IRS_U64);
            return d;
        }
    }
    { tc_expr *q = chain_qdot(cg, e);                     /* `x?.field` or a chain around it */
      if (q && q->a) return lower_optional(cg, e, q, q->a); }
    int nslot; tc_ir_type nfty;                          /* `(x as? V.Ctor)!.field` → payload slot 1+j */
    if (narrowed_ctor_field(cg, e, e->a, e->name, e->namelen, &nslot, &nfty)) {
        tc_vreg vobj = lower_expr(cg, e->a);
        if (vobj == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg vd = tc_ir_new_reg(f);
        tc_ir_instr *vg = tc_ir_emit(f, TC_IROP_STRUCT_GET); vg->dest = vd; vg->a = vobj; vg->imm = nslot; vg->type = nfty;
        if (sem_scalar_nullable(expr_sem(cg, e))) mark_nb_read(cg, vg, vd);
        return vd;
    }
    tc_vreg obj = lower_expr(cg, e->a);
    if (obj == TC_VREG_NONE) return TC_VREG_NONE;
    tc_ir_type ity = tc_codegen_irtype(rt);
    int is_class = ity.tag == TC_IRT_PTR && ity.u.ptr == TC_IRP_CLASS;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, is_class ? TC_IROP_CLASS_GET : TC_IROP_STRUCT_GET);
    { const char *fnm = e->name; int fnl = e->namelen;
      impl_remap_field(cg, &fnm, &fnl);
      in->dest = d; in->a = obj; in->imm = is_class ? field_index(rt, fnm, fnl) : struct_slot_of(cg, rt, fnm, fnl); in->type = expr_irtype(cg, e);
      in->name = fnm; in->namelen = fnl; }
    in->name = e->name; in->namelen = e->namelen;
    /* GET_NB only when the FIELD itself is a nullable scalar. The expression's type is
     * not the same question: inside `c?.crit` the member node already types as `f64?`
     * because the CHAIN can produce null, while `crit` is a plain `f64` whose slot has
     * no null bit — the shape then has no null bitmap at all and the read picked up
     * garbage. */
    { tc_sem *fsem_ = struct_field_sem(cg, rt, e->name, e->namelen);
      if (sem_scalar_nullable(fsem_ ? fsem_ : expr_sem(cg, e))) { mark_nb_read(cg, in, d); } }
    return d;
}
