/*
 * doc_links_tex.c — LaTeX / TeX references -> MENTIONS edges, via "latex"
 * (the resolving half of internal/cbm/doc_tex.c).
 *
 * Resolves:
 *   include    \input / \include / \import / \verbatiminput -> file node (doc dir,
 *              then repo root; tries exact path, then appends ".tex")
 *   package    \usepackage / \RequirePackage -> local .sty file node only (missing
 *              system TeX Live packages stay LOCAL, never unresolved)
 *   bib        \bibliography / \addbibresource -> .bib file node (exact, then ".bib")
 *   listing    \lstinputlisting -> file node or innermost code definition
 *              for [firstline, lastline] via cbm_doclink_md_segment
 *   ref        \ref / \nameref / \cref / \hyperref / 1-arg wrapper macros
 *              -> Section (or File) owning \label{key}
 *   code_path, \texttt / \verb -> Markdown resolver's code-span rules (doc_links_md.c)
 *   code_name
 */
#include "pipeline/doc_links.h"

#include "cbm.h"
#include "doclink.h"
#include "foundation/arena.h"
#include "foundation/constants.h"
#include "foundation/hash_table.h"
#include "foundation/mem_core.h"
#include "foundation/str_util.h"
#include "graph_buffer/graph_buffer.h"
#include "pipeline/pipeline_internal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    RT_PATH_CAP = CBM_SZ_1K,
    RT_LABELS_INIT = CBM_SZ_64,
    RT_WRAPPERS_INIT = CBM_SZ_16,
    RT_WRAPPER_NAME_CAP = CBM_SZ_64,
    RT_LINE_NUM_CAP = CBM_SZ_32,
};

typedef struct {
    const char *file_path;
    const char *target_qn;
    bool ambiguous;
} rt_label_t;

typedef struct {
    const char *project;
    void *md;
    const char **run_paths;
    int run_count;
    CBMArena arena;
    CBMHashTable *labels;
    CBMHashTable *wrappers;
} rt_index_t;

static int rt_wrapper_sentinel;

static void rt_destroy(void *index) {
    rt_index_t *x = (rt_index_t *)index;
    if (!x) {
        return;
    }
    if (x->md) {
        cbm_doclink_md_resolver.destroy(x->md);
    }
    if (x->labels) {
        cbm_ht_free(x->labels);
    }
    if (x->wrappers) {
        cbm_ht_free(x->wrappers);
    }
    cbm_arena_destroy(&x->arena);
    cbm_free(CBM_MEM_CLASS_OTHER, x->run_paths);
    cbm_free(CBM_MEM_CLASS_OTHER, x);
}

static bool rt_record_label(rt_index_t *x, const char *rel_path, char *key) {
    char *tab = strchr(key, '\t');
    if (!tab || tab == key) {
        return true;
    }
    *tab = '\0';
    const char *qn = tab + SKIP_ONE;
    rt_label_t *existing = (rt_label_t *)cbm_ht_get(x->labels, key);
    if (existing) {
        existing->ambiguous = true;
        return true;
    }
    rt_label_t *entry = (rt_label_t *)cbm_arena_alloc(&x->arena, sizeof(*entry));
    if (!entry) {
        return false;
    }
    entry->file_path = rel_path;
    entry->target_qn = qn;
    entry->ambiguous = false;
    cbm_ht_set(x->labels, key, entry);
    return true;
}

static bool rt_read_scope(rt_index_t *x, const char *rel_path, const char *scope) {
    char *copy = cbm_arena_strdup(&x->arena, scope);
    if (!copy) {
        return false;
    }
    char *save = NULL;
    (void)strtok_r(copy, "\n", &save); /* tag line */
    for (char *line = strtok_r(NULL, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (line[0] == 'W' && line[SKIP_ONE] == '\t' && line[PAIR_LEN]) {
            cbm_ht_set(x->wrappers, line + PAIR_LEN, &rt_wrapper_sentinel);
            continue;
        }
        if (line[0] == 'L' && line[SKIP_ONE] == '\t' &&
            !rt_record_label(x, rel_path, line + PAIR_LEN)) {
            return false;
        }
    }
    return true;
}

static void *rt_build(const cbm_doclink_build_in_t *in) {
    rt_index_t *x = (rt_index_t *)cbm_calloc(CBM_MEM_CLASS_OTHER, sizeof(*x));
    if (!x) {
        return NULL;
    }
    cbm_arena_init(&x->arena);
    x->project = in->ctx ? in->ctx->project_name : NULL;
    x->run_count = in->run_file_count;
    x->run_paths = in->run_file_count > 0
                       ? (const char **)cbm_calloc(CBM_MEM_CLASS_OTHER,
                                                   (size_t)in->run_file_count * sizeof(char *))
                       : NULL;
    x->md = cbm_doclink_md_resolver.build(in);
    x->labels = cbm_ht_create(RT_LABELS_INIT);
    x->wrappers = cbm_ht_create(RT_WRAPPERS_INIT);
    if ((in->run_file_count > 0 && !x->run_paths) || !x->md || !x->labels || !x->wrappers ||
        !x->project) {
        rt_destroy(x);
        return NULL;
    }
    size_t tag_len = sizeof(CBM_DOCLINK_TEX_SCOPE_TAG "\n") - SKIP_ONE;
    for (int i = 0; i < in->file_count; i++) {
        const cbm_doclink_file_t *f = &in->files[i];
        if (x->run_paths && f->run_file >= 0 && f->run_file < x->run_count) {
            x->run_paths[f->run_file] = f->rel_path;
        }
        if (f->scope && strncmp(f->scope, CBM_DOCLINK_TEX_SCOPE_TAG "\n", tag_len) == 0 &&
            !rt_read_scope(x, f->rel_path, f->scope)) {
            rt_destroy(x);
            return NULL;
        }
    }
    return x;
}

static bool rt_join_seg(const char *s, size_t n, char *out, size_t cap, size_t *w) {
    if (n == 0 || (n == SKIP_ONE && s[0] == '.')) {
        return true;
    }
    if (n == PAIR_LEN && s[0] == '.' && s[SKIP_ONE] == '.') {
        if (*w == 0) {
            return false;
        }
        while (*w > 0 && out[*w - SKIP_ONE] != '/') {
            (*w)--;
        }
        if (*w > 0) {
            (*w)--;
        }
        return true;
    }
    if (*w + n + PAIR_LEN > cap) {
        return false;
    }
    if (*w > 0) {
        out[(*w)++] = '/';
    }
    memcpy(out + *w, s, n);
    *w += n;
    return true;
}

/* Join base and rel, collapsing `.` and `..`. False on root escape, overflow, or empty result. */
static bool rt_join(const char *base, const char *rel, char *out, size_t cap) {
    size_t w = 0;
    const char *parts[PAIR_LEN] = {base, rel};
    for (int k = 0; k < PAIR_LEN; k++) {
        const char *s = parts[k];
        while (s && *s) {
            const char *e = strchr(s, '/');
            size_t n = e ? (size_t)(e - s) : strlen(s);
            if (!rt_join_seg(s, n, out, cap, &w)) {
                return false;
            }
            s = e ? e + SKIP_ONE : NULL;
        }
    }
    out[w] = '\0';
    return w > 0;
}

static const cbm_gbuf_node_t *rt_find_with_ext(const rt_index_t *x, const cbm_gbuf_t *graph,
                                               const char *dir, const char *target,
                                               const char *default_ext, char *matched, size_t cap) {
    char local[RT_PATH_CAP];
    char *dst = matched ? matched : local;
    size_t dcap = matched ? cap : sizeof(local);
    if (rt_join(dir, target, dst, dcap)) {
        const cbm_gbuf_node_t *node = cbm_pipeline_file_node(graph, x->project, dst);
        if (node) {
            return node;
        }
    }
    if (default_ext && !cbm_str_ends_with(target, default_ext)) {
        char with_ext[RT_PATH_CAP];
        int n = snprintf(with_ext, sizeof(with_ext), "%s%s", target, default_ext);
        if (n > 0 && (size_t)n < sizeof(with_ext) && rt_join(dir, with_ext, dst, dcap)) {
            return cbm_pipeline_file_node(graph, x->project, dst);
        }
    }
    return NULL;
}

/* Look up target relative to doc's directory first, then repo root. */
static const cbm_gbuf_node_t *rt_lookup_file(const rt_index_t *x, const cbm_gbuf_t *graph,
                                             const char *doc, const char *target,
                                             const char *default_ext, char *matched, size_t cap) {
    char dir[RT_PATH_CAP];
    const char *slash = strrchr(doc, '/');
    (void)snprintf(dir, sizeof(dir), "%.*s", slash ? (int)(slash - doc) : 0, doc);
    const cbm_gbuf_node_t *node =
        rt_find_with_ext(x, graph, dir, target, default_ext, matched, cap);
    if (node || !dir[0]) {
        return node;
    }
    return rt_find_with_ext(x, graph, "", target, default_ext, matched, cap);
}

static void rt_edge(cbm_doclink_outcome_t *out, const cbm_gbuf_node_t *target, uint32_t first,
                    uint32_t last) {
    out->kind = CBM_DOCLINK_EDGE;
    out->target = target;
    out->exact = true;
    out->target_first = first;
    out->target_last = last;
}

static void rt_unresolved(cbm_doclink_outcome_t *out, int reason) {
    out->kind = CBM_DOCLINK_UNRESOLVED;
    out->reason = reason;
}

static uint32_t rt_parse_u32(const char *s) {
    if (!s || s[0] < '0' || s[0] > '9') {
        return 0;
    }
    char *end = NULL;
    unsigned long v = strtoul(s, &end, CBM_DECIMAL_BASE);
    if (!end || *end != '\0' || v == 0 || v > UINT32_MAX) {
        return 0;
    }
    return (uint32_t)v;
}

static void rt_resolve_listing(const rt_index_t *x, const cbm_gbuf_t *graph, const char *doc,
                               const char *raw, cbm_doclink_outcome_t *out) {
    char path_in[RT_PATH_CAP];
    const char *t1 = strchr(raw, '\t');
    const char *t2 = t1 ? strchr(t1 + SKIP_ONE, '\t') : NULL;
    if (!t1 || !t2 || (size_t)(t1 - raw) >= sizeof(path_in)) {
        rt_unresolved(out, CBM_DOCLINK_REASON_UNPARSEABLE);
        return;
    }
    memcpy(path_in, raw, (size_t)(t1 - raw));
    path_in[t1 - raw] = '\0';

    char first_s[RT_LINE_NUM_CAP] = {0};
    size_t flen = (size_t)(t2 - (t1 + SKIP_ONE));
    if (flen < sizeof(first_s)) {
        memcpy(first_s, t1 + SKIP_ONE, flen);
    }
    uint32_t first = rt_parse_u32(first_s);
    uint32_t last = rt_parse_u32(t2 + SKIP_ONE);
    if (first > 0 && last < first) {
        last = first;
    }

    char matched[RT_PATH_CAP];
    const cbm_gbuf_node_t *file =
        rt_lookup_file(x, graph, doc, path_in, NULL, matched, sizeof(matched));
    if (!file) {
        rt_unresolved(out, CBM_DOCLINK_REASON_MISSING);
        return;
    }
    if (first > 0) {
        const cbm_gbuf_node_t *sym = cbm_doclink_md_segment(x->md, matched, first, last, NULL);
        rt_edge(out, sym ? sym : file, first, last);
        return;
    }
    rt_edge(out, file, 0, 0);
}

static void rt_resolve_ref(const rt_index_t *x, const cbm_gbuf_t *graph, const char *raw,
                           cbm_doclink_outcome_t *out) {
    const char *key = raw;
    const char *tab = strchr(raw, '\t');
    if (tab) {
        char cmd[RT_WRAPPER_NAME_CAP];
        size_t cl = (size_t)(tab - raw);
        if (cl == 0 || cl >= sizeof(cmd)) {
            return;
        }
        memcpy(cmd, raw, cl);
        cmd[cl] = '\0';
        if (!cbm_ht_get(x->wrappers, cmd)) {
            return;
        }
        key = tab + SKIP_ONE;
    }
    const rt_label_t *lbl = (const rt_label_t *)cbm_ht_get(x->labels, key);
    if (!lbl) {
        rt_unresolved(out, CBM_DOCLINK_REASON_MISSING);
        return;
    }
    if (lbl->ambiguous) {
        rt_unresolved(out, CBM_DOCLINK_REASON_AMBIGUOUS);
        return;
    }
    const cbm_gbuf_node_t *target =
        lbl->target_qn[0] ? cbm_gbuf_find_by_qn(graph, lbl->target_qn) : NULL;
    if (!target) {
        target = cbm_pipeline_file_node(graph, x->project, lbl->file_path);
    }
    if (!target) {
        rt_unresolved(out, CBM_DOCLINK_REASON_GRAPH_GAP);
        return;
    }
    rt_edge(out, target, 0, 0);
}

static void rt_resolve(const void *index, void *state, int run_file, const CBMDocLink *link,
                       const cbm_gbuf_t *graph, cbm_doclink_outcome_t *out) {
    (void)state;
    const rt_index_t *x = (const rt_index_t *)index;
    out->kind = CBM_DOCLINK_LOCAL;
    const char *doc =
        (x->run_paths && run_file >= 0 && run_file < x->run_count) ? x->run_paths[run_file] : NULL;
    if (!doc || !link->raw) {
        rt_unresolved(out, CBM_DOCLINK_REASON_UNPARSEABLE);
        return;
    }
    if (link->syntax == CBM_DOCLINK_TEX_CODE_PATH || link->syntax == CBM_DOCLINK_TEX_CODE_NAME) {
        CBMDocLink md = *link;
        md.syntax = link->syntax == CBM_DOCLINK_TEX_CODE_PATH ? CBM_DOCLINK_MD_CODE_PATH
                                                              : CBM_DOCLINK_MD_CODE_NAME;
        cbm_doclink_md_resolver.resolve(x->md, NULL, run_file, &md, graph, out);
        return;
    }
    if (link->syntax == CBM_DOCLINK_TEX_INCLUDE || link->syntax == CBM_DOCLINK_TEX_BIB) {
        const char *ext = link->syntax == CBM_DOCLINK_TEX_INCLUDE ? ".tex" : ".bib";
        const cbm_gbuf_node_t *node = rt_lookup_file(x, graph, doc, link->raw, ext, NULL, 0);
        if (node) {
            rt_edge(out, node, 0, 0);
        } else {
            rt_unresolved(out, CBM_DOCLINK_REASON_MISSING);
        }
        return;
    }
    if (link->syntax == CBM_DOCLINK_TEX_PACKAGE) {
        const cbm_gbuf_node_t *node = rt_lookup_file(x, graph, doc, link->raw, ".sty", NULL, 0);
        if (node) {
            rt_edge(out, node, 0, 0);
        }
        return;
    }
    if (link->syntax == CBM_DOCLINK_TEX_LISTING) {
        rt_resolve_listing(x, graph, doc, link->raw, out);
        return;
    }
    if (link->syntax == CBM_DOCLINK_TEX_REF) {
        rt_resolve_ref(x, graph, link->raw, out);
    }
}

/* A LaTeX scope lists \label keys (often containing `:` or `-`, outside
 * doc_row_ident_byte) and ref-wrapper macros. An unchanged scope stays LOCAL;
 * any label or wrapper change re-resolves globally. */
static int rt_scope_delta(const char *stored, const char *fresh, cbm_doclink_name_fn removed,
                          void *ud) {
    (void)removed;
    (void)ud;
    return strcmp(stored, fresh) == 0 ? CBM_DOCLINK_DELTA_LOCAL : CBM_DOCLINK_DELTA_GLOBAL;
}

const cbm_doclink_resolver_t cbm_doclink_tex_resolver = {
    .langs = {CBM_LANG_LATEX},
    .lang_count = SKIP_ONE,
    .scope_tag = CBM_DOCLINK_TEX_SCOPE_TAG,
    .build = rt_build,
    .destroy = rt_destroy,
    .resolve = rt_resolve,
    .scope_delta = rt_scope_delta,
    .via = "latex",
};
